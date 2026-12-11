// In-process activation test for the media source DLL. Exercises the same
// COM path Frame Server uses and validates that NV12 samples are produced.

#include "fyxcam/camera/camera_ids.h"
#include "fyxcam/common/config.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_transport.hpp"

#include <iostream>
#include <string>

#include <mfapi.h>
#include <mfidl.h>
#include <windows.h>

int run_source_test(const fyxcam::InstanceConfig& config, const fyxcam::AppPaths& paths, const std::wstring& instance_id) {
    std::wcout << std::unitbuf;
    std::wcerr << std::unitbuf;
    std::wcout << L"[test] starting in-process activation" << std::endl;
    fyxcam::process_logger().info(L"[test] starting");
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::wcerr << L"CoInitializeEx failed\n";
        return 5;
    }
    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        std::wcerr << L"MFStartup failed\n";
        return 5;
    }

    const fyxcam::transport::TransportIdentity identity =
        fyxcam::transport::make_transport_identity(paths, instance_id);

    // Verify the DLL beside this executable rather than whichever copy is
    // machine-registered. Production activation still uses COM registration.
    IClassFactory* factory = nullptr;
    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    std::wstring source_dll_path = module_path;
    const std::size_t slash = source_dll_path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        source_dll_path.resize(slash + 1);
    }
    source_dll_path += L"FyxCams.MFSource.dll";
    HMODULE source_module = LoadLibraryW(source_dll_path.c_str());
    if (source_module != nullptr) {
        using DllGetClassObjectFn = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
        const auto dll_get_class_object = reinterpret_cast<DllGetClassObjectFn>(
            GetProcAddress(source_module, "DllGetClassObject"));
        if (dll_get_class_object != nullptr) {
            hr = dll_get_class_object(CLSID_FyxCamMediaSourceActivate, IID_PPV_ARGS(&factory));
        }
    }
    if (factory == nullptr) {
        hr = CoGetClassObject(CLSID_FyxCamMediaSourceActivate, CLSCTX_INPROC_SERVER, nullptr, IID_PPV_ARGS(&factory));
    }
    if (FAILED(hr) || factory == nullptr) {
        std::wcerr << L"Could not activate FyxCams.MFSource 0x" << std::hex << hr << std::dec << L"\n";
        return 5;
    }

    fyxcam::process_logger().info(L"[test] before createinstance");
    IMFActivate* activate = nullptr;
    hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&activate));
    factory->Release();
    fyxcam::process_logger().info(L"[test] createinstance returned");
    if (FAILED(hr)) {
        std::wcerr << L"CreateInstance(IMFActivate) failed 0x" << std::hex << hr << std::dec << L"\n";
        return 5;
    }

    fyxcam::process_logger().info(L"[test] before setstring");
    activate->SetString(FYXCAM_ATTR_TRANSPORT_PATH, identity.backing_file.c_str());
    fyxcam::process_logger().info(L"[test] setstring done");
    activate->SetString(FYXCAM_ATTR_INSTANCE_ID, instance_id.c_str());
    activate->SetUINT32(FYXCAM_ATTR_WIDTH, config.output.width);
    activate->SetUINT32(FYXCAM_ATTR_HEIGHT, config.output.height);
    activate->SetUINT32(FYXCAM_ATTR_FPS, config.output.fps);

    fyxcam::process_logger().info(L"[test] before activateobject");
    IMFMediaSource* source = nullptr;
    hr = activate->ActivateObject(IID_PPV_ARGS(&source));
    fyxcam::process_logger().info(L"[test] activateobject returned");
    if (FAILED(hr)) {
        std::wcerr << L"ActivateObject failed 0x" << std::hex << hr << std::dec << L"\n";
        activate->Release();
        return 5;
    }
    std::wcout << L"activate ok\n";

    IMFMediaSourceEx* source_ex = nullptr;
    hr = source->QueryInterface(IID_PPV_ARGS(&source_ex));
    if (FAILED(hr)) {
        std::wcerr << L"IMFMediaSourceEx missing 0x" << std::hex << hr << std::dec << L"\n";
        return 5;
    }
    IMFAttributes* source_attrs = nullptr;
    if (FAILED(source_ex->GetSourceAttributes(&source_attrs))) {
        std::wcerr << L"GetSourceAttributes failed\n";
        return 5;
    }
    source_attrs->Release();
    IMFAttributes* stream_attrs = nullptr;
    if (FAILED(source_ex->GetStreamAttributes(0, &stream_attrs))) {
        std::wcerr << L"GetStreamAttributes failed\n";
        return 5;
    }
    UINT32 fs_type = 0;
    if (FAILED(stream_attrs->GetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, &fs_type)) || fs_type != 1) {
        std::wcerr << L"stream frame source type attribute wrong\n";
        return 5;
    }
    stream_attrs->Release();
    source_ex->Release();
    std::wcout << L"attributes ok\n";

    IMFPresentationDescriptor* pd = nullptr;
    hr = source->CreatePresentationDescriptor(&pd);
    if (FAILED(hr)) {
        std::wcerr << L"CreatePresentationDescriptor failed 0x" << std::hex << hr << std::dec << L"\n";
        return 5;
    }
    IMFStreamDescriptor* sd = nullptr;
    BOOL selected = FALSE;
    pd->GetStreamDescriptorByIndex(0, &selected, &sd);
    if (!selected || sd == nullptr) {
        std::wcerr << L"stream 0 not selected in presentation descriptor\n";
        return 5;
    }
    std::wcout << L"presentation descriptor ok\n";

    PROPVARIANT pos;
    PropVariantInit(&pos);
    hr = source->Start(pd, nullptr, &pos);
    if (FAILED(hr)) {
        std::wcerr << L"Start failed 0x" << std::hex << hr << std::dec << L"\n";
        return 5;
    }
    std::wcout << L"start ok\n";

    // Drive the stream manually. The stream object is published through the
    // source-level MENewStream event; IMFStreamDescriptor is only a descriptor
    // and does not itself implement IMFMediaStream.
    IMFMediaStream* stream = nullptr;
    sd->Release();
    for (int attempt = 0; attempt < 20 && stream == nullptr; ++attempt) {
        IMFMediaEvent* source_event = nullptr;
        hr = source->GetEvent(MF_EVENT_FLAG_NO_WAIT, &source_event);
        if (FAILED(hr) || source_event == nullptr) {
            Sleep(50);
            continue;
        }
        MediaEventType type;
        source_event->GetType(&type);
        if (type == MENewStream) {
            PROPVARIANT value;
            PropVariantInit(&value);
            source_event->GetValue(&value);
            if (value.vt == VT_UNKNOWN && value.punkVal != nullptr) {
                value.punkVal->QueryInterface(IID_PPV_ARGS(&stream));
            }
            PropVariantClear(&value);
        }
        source_event->Release();
    }
    if (stream == nullptr) {
        std::wcerr << L"MENewStream did not provide IMFMediaStream\n";
        return 5;
    }

    bool got_sample = false;
    if (stream != nullptr) {
        hr = stream->RequestSample(nullptr);
        std::wcout << L"[test] RequestSample hr=0x" << std::hex << hr << std::dec << std::endl;
        if (FAILED(hr)) {
            std::wcerr << L"RequestSample failed 0x" << std::hex << hr << std::dec << L"\n";
            return 5;
        }
        IMFMediaEvent* event = nullptr;
        for (int attempt = 0; attempt < 20 && event == nullptr; ++attempt) {
            hr = stream->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
            if (event == nullptr) {
                Sleep(50);
            }
        }
        std::wcout << L"[test] GetEvent hr=0x" << std::hex << hr << std::dec << L" got_event=" << (event != nullptr) << std::endl;
        for (int drain = 0; event != nullptr && drain < 8; ++drain) {
            MediaEventType type;
            event->GetType(&type);
            if (type != MEMediaSample) {
                event->Release();
                event = nullptr;
                hr = stream->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
                continue;
            }
            if (type == MEMediaSample) {
                PROPVARIANT value;
                PropVariantInit(&value);
                event->GetValue(&value);
                if (value.vt == VT_UNKNOWN && value.punkVal != nullptr) {
                    IMFSample* sample = nullptr;
                    if (SUCCEEDED(value.punkVal->QueryInterface(IID_PPV_ARGS(&sample))) && sample != nullptr) {
                        DWORD buffer_count = 0;
                        sample->GetBufferCount(&buffer_count);
                        IMFMediaBuffer* buffer = nullptr;
                        if (buffer_count > 0 && SUCCEEDED(sample->GetBufferByIndex(0, &buffer))) {
                            DWORD length = 0;
                            buffer->GetCurrentLength(&length);
                            const DWORD expected = config.output.width * config.output.height * 3 / 2;
                            if (length == expected) {
                                got_sample = true;
                                std::wcout << L"NV12 sample ok: " << length << L" bytes\n";
                            } else {
                                std::wcerr << L"sample size wrong: " << length << L" expected " << expected << L"\n";
                            }
                            buffer->Release();
                        }
                        sample->Release();
                    }
                }
                PropVariantClear(&value);
            } else {
                std::wcerr << L"first stream event was not MEMediaSample (type " << type << L")\n";
            }
            event->Release();
        }
        stream->Release();
    }

    source->Stop();
    source->Shutdown();
    source->Release();
    activate->ShutdownObject();
    activate->Release();
    pd->Release();
    MFShutdown();
    CoUninitialize();

    if (!got_sample) {
        std::wcerr << L"test FAILED: no valid sample produced\n";
        return 6;
    }
    std::wcout << L"FyxCam media source in-process test PASSED\n";
    return 0;
}
