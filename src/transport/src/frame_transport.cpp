#include "fyxcam/transport/frame_transport.hpp"

#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"

#include <atomic>
#include <cstring>
#include <system_error>
#include <thread>

#include <sddl.h>
#include <windows.h>

namespace fyxcam::transport {
namespace {

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return {};
    }
    std::string output(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), length, nullptr, nullptr);
    return output;
}

std::wstring api_error(std::wstring_view api_name, DWORD error) {
    return hresult_message(HRESULT_FROM_WIN32(error), api_name);
}

// Reader-side atomic loads. These must NOT use InterlockedCompareExchange64:
// CMPXCHG writes back to memory even when the comparison fails, which faults
// on the reader's read-only file mapping. Aligned volatile 64-bit loads are
// atomic with acquire semantics under MSVC on x64, which is what the seqlock
// reader side needs.
std::uint64_t read_sequence(const FrameHeader* header) {
    const std::uint64_t value = header->sequence;
    std::atomic_thread_fence(std::memory_order_acquire);
    return value;
}

std::uint64_t read_frame_index(const FrameHeader* header) {
    const std::uint64_t value = header->frame_index;
    std::atomic_thread_fence(std::memory_order_acquire);
    return value;
}

void write_instance_id(FrameHeader* header, const std::wstring& instance_id) {
    const std::string utf8 = utf8_from_wide(instance_id);
    std::memset(header->instance_id_utf8, 0, sizeof(header->instance_id_utf8));
    std::memcpy(header->instance_id_utf8, utf8.data(), (std::min)(utf8.size(), sizeof(header->instance_id_utf8) - 1));
}

bool instance_id_matches(const FrameHeader* header, const std::wstring& instance_id) {
    const std::string utf8 = utf8_from_wide(instance_id);
    if (utf8.size() >= sizeof(header->instance_id_utf8)) {
        return false;
    }
    return std::memcmp(header->instance_id_utf8, utf8.data(), utf8.size() + 1) == 0;
}

struct ScopedSecurityAttributes {
    SECURITY_ATTRIBUTES attributes{};
    PSECURITY_DESCRIPTOR descriptor = nullptr;

    explicit ScopedSecurityAttributes(const std::wstring& user_sid) {
        if (user_sid.empty() || user_sid == L"unknown-user" || user_sid.front() != L'S') {
            return;
        }

        // Owner user: full control. LOCAL SERVICE: read only. SYSTEM and
        // administrators: full control. Inheritance is disabled for this file.
        const std::wstring sddl =
            L"D:PAI(A;;FA;;;" + user_sid + L")(A;;FR;;;LS)(A;;FA;;;SY)(A;;FA;;;BA)";
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(),
                SDDL_REVISION_1,
                &descriptor,
                nullptr)) {
            attributes.nLength = sizeof(attributes);
            attributes.lpSecurityDescriptor = descriptor;
            attributes.bInheritHandle = FALSE;
        }
    }

    ~ScopedSecurityAttributes() {
        if (descriptor != nullptr) {
            LocalFree(descriptor);
        }
    }

    SECURITY_ATTRIBUTES* get() {
        return descriptor == nullptr ? nullptr : &attributes;
    }
};

class FileBackedWriter final : public IFrameTransportWriter {
public:
    FileBackedWriter() = default;
    FileBackedWriter(const FileBackedWriter&) = delete;
    FileBackedWriter& operator=(const FileBackedWriter&) = delete;

    ~FileBackedWriter() override {
        if (header_ != nullptr) {
            set_state(TransportState::stopped);
        }
        if (view_ != nullptr) {
            UnmapViewOfFile(view_);
        }
        if (mapping_ != nullptr) {
            CloseHandle(mapping_);
        }
        if (file_ != nullptr && file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
        }
    }

    HRESULT initialize(const TransportIdentity& identity, const VideoFormat& format, std::wstring& error_message) {
        if (!format.valid() || format.payload_bytes() == 0 || format.payload_bytes() > 0xFFFFFFFFu) {
            error_message = L"FyxCam transport format is invalid or too large";
            return E_INVALIDARG;
        }

        try {
            std::filesystem::create_directories(identity.backing_file.parent_path());
        } catch (const std::filesystem::filesystem_error& error) {
            error_message = L"Unable to create FyxCam transport directory: " + std::wstring(error.what(), error.what() + std::strlen(error.what()));
            return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
        }

        ScopedSecurityAttributes security(identity.user_sid);
        file_ = CreateFileW(
            identity.backing_file.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ,
            security.get(),
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            error_message = api_error(L"CreateFileW(FyxCam transport)", error);
            return HRESULT_FROM_WIN32(error);
        }

        const std::uint64_t payload_capacity = format.payload_bytes();
        const std::uint64_t mapping_size = frame_transport_payload_offset + payload_capacity;
        mapping_ = CreateFileMappingW(
            file_,
            nullptr,
            PAGE_READWRITE,
            static_cast<DWORD>(mapping_size >> 32),
            static_cast<DWORD>(mapping_size & 0xFFFFFFFFu),
            nullptr);
        if (mapping_ == nullptr) {
            const DWORD error = GetLastError();
            error_message = api_error(L"CreateFileMappingW(FyxCam transport)", error);
            return HRESULT_FROM_WIN32(error);
        }

        view_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(mapping_size));
        if (view_ == nullptr) {
            const DWORD error = GetLastError();
            error_message = api_error(L"MapViewOfFile(FyxCam transport writer)", error);
            return HRESULT_FROM_WIN32(error);
        }

        header_ = static_cast<FrameHeader*>(view_);
        std::memset(view_, 0, static_cast<std::size_t>(mapping_size));

        header_->abi_version = frame_transport_abi_version;
        header_->header_size = frame_transport_header_size;
        header_->payload_offset = frame_transport_payload_offset;
        header_->payload_capacity_bytes = static_cast<std::uint32_t>(payload_capacity);
        header_->width = format.width;
        header_->height = format.height;
        header_->stride_bytes = format.default_stride();
        header_->pixel_format = static_cast<std::uint32_t>(format.pixel_format);
        header_->fps_numerator = format.fps_numerator;
        header_->fps_denominator = format.fps_denominator;
        header_->state = static_cast<std::uint32_t>(TransportState::starting);
        header_->writer_process_id = GetCurrentProcessId();
        header_->payload_size_bytes = 0;
        write_instance_id(header_, identity.instance_id);
        update_heartbeat();

        auto* sequence = reinterpret_cast<volatile LONG64*>(&header_->sequence);
        InterlockedExchange64(sequence, 0);
        std::atomic_thread_fence(std::memory_order_release);
        header_->magic = frame_transport_magic;

        return S_OK;
    }

    HRESULT write_frame(const FrameView& frame) override {
        if (header_ == nullptr || view_ == nullptr) {
            return E_UNEXPECTED;
        }
        if (frame.payload == nullptr || frame.payload_bytes == 0 ||
            frame.payload_bytes > header_->payload_capacity_bytes ||
            frame.width == 0 || frame.height == 0 || frame.stride_bytes == 0 ||
            frame.pixel_format == PixelFormat::unknown) {
            return E_INVALIDARG;
        }

        auto* sequence = reinterpret_cast<volatile LONG64*>(&header_->sequence);
        InterlockedIncrement64(sequence); // even -> odd: readers must retry

        header_->width = frame.width;
        header_->height = frame.height;
        header_->stride_bytes = frame.stride_bytes;
        header_->pixel_format = static_cast<std::uint32_t>(frame.pixel_format);
        header_->payload_size_bytes = static_cast<std::uint32_t>(frame.payload_bytes);

        auto* frame_index = reinterpret_cast<volatile LONG64*>(&header_->frame_index);
        InterlockedIncrement64(frame_index);

        auto* timestamp = reinterpret_cast<volatile LONG64*>(&header_->frame_timestamp_100ns);
        InterlockedExchange64(timestamp, frame.frame_timestamp_100ns);
        auto* source_timestamp = reinterpret_cast<volatile LONG64*>(&header_->source_timestamp_100ns);
        InterlockedExchange64(source_timestamp, frame.source_timestamp_100ns);
        set_state(TransportState::live);
        update_heartbeat();

        std::memcpy(
            static_cast<std::uint8_t*>(view_) + header_->payload_offset,
            frame.payload,
            frame.payload_bytes);

        std::atomic_thread_fence(std::memory_order_release);
        InterlockedIncrement64(sequence); // odd -> even: publication complete
        return S_OK;
    }

    void set_camera_registered(bool registered) override {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&header_->camera_registered), registered ? 1 : 0);
    }

    void set_state(TransportState state) override {
        if (header_ == nullptr) {
            return;
        }
        auto* state_storage = reinterpret_cast<volatile LONG*>(&header_->state);
        InterlockedExchange(state_storage, static_cast<LONG>(state));
    }

    void update_heartbeat() override {
        if (header_ == nullptr) {
            return;
        }
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        auto* heartbeat = reinterpret_cast<volatile LONG64*>(&header_->writer_heartbeat_qpc);
        InterlockedExchange64(heartbeat, counter.QuadPart);
    }

private:
    HANDLE file_ = nullptr;
    HANDLE mapping_ = nullptr;
    void* view_ = nullptr;
    FrameHeader* header_ = nullptr;
};

class FileBackedReader final : public IFrameTransportReader {
public:
    FileBackedReader() = default;
    FileBackedReader(const FileBackedReader&) = delete;
    FileBackedReader& operator=(const FileBackedReader&) = delete;

    ~FileBackedReader() override {
        if (view_ != nullptr) {
            UnmapViewOfFile(view_);
        }
        if (mapping_ != nullptr) {
            CloseHandle(mapping_);
        }
        if (file_ != nullptr && file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
        }
    }

    HRESULT initialize(const TransportIdentity& identity, std::wstring& error_message) {
        file_ = CreateFileW(
            identity.backing_file.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            error_message = api_error(L"CreateFileW(FyxCam transport reader)", error);
            return HRESULT_FROM_WIN32(error);
        }

        LARGE_INTEGER file_size{};
        if (!GetFileSizeEx(file_, &file_size) || file_size.QuadPart < frame_transport_payload_offset) {
            error_message = L"FyxCam transport file is missing or too small";
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping_ == nullptr) {
            const DWORD error = GetLastError();
            error_message = api_error(L"CreateFileMappingW(FyxCam transport reader)", error);
            return HRESULT_FROM_WIN32(error);
        }

        view_ = MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0);
        if (view_ == nullptr) {
            const DWORD error = GetLastError();
            error_message = api_error(L"MapViewOfFile(FyxCam transport reader)", error);
            return HRESULT_FROM_WIN32(error);
        }

        header_ = static_cast<const FrameHeader*>(view_);
        if (header_->magic != frame_transport_magic) {
            error_message = L"FyxCam transport header is not initialized";
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        if (header_->abi_version != frame_transport_abi_version ||
            header_->header_size != frame_transport_header_size ||
            header_->payload_offset != frame_transport_payload_offset) {
            error_message = L"FyxCam transport ABI version is not supported";
            return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
        }
        if (!instance_id_matches(header_, identity.instance_id)) {
            error_message = L"FyxCam transport instance ID does not match";
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        const std::uint64_t required_size =
            static_cast<std::uint64_t>(header_->payload_offset) + header_->payload_capacity_bytes;
        if (header_->payload_capacity_bytes == 0 || static_cast<std::uint64_t>(file_size.QuadPart) < required_size) {
            error_message = L"FyxCam transport file size does not match its header";
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        payload_capacity_bytes_ = header_->payload_capacity_bytes;
        return S_OK;
    }

    HRESULT read_latest(FrameCopy& output) override {
        if (header_ == nullptr || view_ == nullptr) {
            return E_UNEXPECTED;
        }

        for (int attempt = 0; attempt < 200; ++attempt) {
            const std::uint64_t first_sequence = read_sequence(header_);
            if ((first_sequence & 1u) != 0) {
                std::this_thread::yield();
                continue;
            }

            std::atomic_thread_fence(std::memory_order_acquire);
            const std::uint32_t payload_size = header_->payload_size_bytes;
            if (payload_size == 0) {
                return HRESULT_FROM_WIN32(ERROR_NO_DATA);
            }
            if (payload_size > payload_capacity_bytes_) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }

            try {
                output.payload.resize(payload_size);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }

            output.width = header_->width;
            output.height = header_->height;
            output.stride_bytes = header_->stride_bytes;
            output.pixel_format = static_cast<PixelFormat>(header_->pixel_format);
            output.frame_index = read_frame_index(header_);
            output.frame_timestamp_100ns = header_->frame_timestamp_100ns;
            output.source_timestamp_100ns = header_->source_timestamp_100ns;
            output.state = static_cast<TransportState>(header_->state);

            std::memcpy(
                output.payload.data(),
                static_cast<const std::uint8_t*>(view_) + header_->payload_offset,
                payload_size);

            std::atomic_thread_fence(std::memory_order_acquire);
            const std::uint64_t second_sequence = read_sequence(header_);
            if (second_sequence == first_sequence && (second_sequence & 1u) == 0) {
                return S_OK;
            }
            std::this_thread::yield();
        }

        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }

    TransportState state() const override {
        if (header_ == nullptr) {
            return TransportState::offline;
        }
        return static_cast<TransportState>(header_->state);
    }

    std::uint64_t last_frame_index() const override {
        if (header_ == nullptr) {
            return 0;
        }
        return read_frame_index(header_);
    }

    CameraTransportStatus camera_status() const override {
        CameraTransportStatus status;
        status.writer_process_id = header_->writer_process_id;
        status.registered = header_->camera_registered == 1;
        status.format = {header_->width, header_->height, header_->fps_numerator,
                         header_->fps_denominator, static_cast<PixelFormat>(header_->pixel_format)};
        return status;
    }

    bool writer_alive() const override {
        if (header_ == nullptr) {
            return false;
        }
        LARGE_INTEGER freq{};
        LARGE_INTEGER now{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        // 64-bit volatile loads are atomic on x64; the heartbeat is
        // machine-global QPC ticks written by the writer process.
        const std::uint64_t beats = header_->writer_heartbeat_qpc;
        if (beats == 0) {
            return false;
        }
        const LONGLONG elapsed_ticks = now.QuadPart - static_cast<LONGLONG>(beats);
        // Two seconds of silence declares the writer dead.
        return elapsed_ticks >= 0 && elapsed_ticks < freq.QuadPart * 2;
    }

private:
    HANDLE file_ = nullptr;
    HANDLE mapping_ = nullptr;
    const void* view_ = nullptr;
    const FrameHeader* header_ = nullptr;
    std::uint32_t payload_capacity_bytes_ = 0;
};

} // namespace

TransportIdentity make_transport_identity(const AppPaths& paths, const std::wstring& instance_id) {
    require_valid_instance_id(instance_id);

    TransportIdentity identity;
    identity.instance_id = instance_id;
    identity.user_sid = current_user_sid_string();

    const std::wstring leaf_name = identity.user_sid + L"-" + instance_id + L".fxf";
    identity.backing_file = paths.transport_dir / leaf_name;
    identity.control_pipe_name = L"\\\\.\\pipe\\FyxCam.Control." + identity.user_sid + L"." + instance_id;
    return identity;
}

std::unique_ptr<IFrameTransportWriter> create_file_backed_writer(
    const TransportIdentity& identity,
    const VideoFormat& format,
    std::wstring& error_message) {
    auto writer = std::make_unique<FileBackedWriter>();
    if (FAILED(writer->initialize(identity, format, error_message))) {
        return nullptr;
    }
    return writer;
}

std::unique_ptr<IFrameTransportReader> open_file_backed_reader(
    const TransportIdentity& identity,
    std::wstring& error_message) {
    auto reader = std::make_unique<FileBackedReader>();
    if (FAILED(reader->initialize(identity, error_message))) {
        return nullptr;
    }
    return reader;
}

} // namespace fyxcam::transport
