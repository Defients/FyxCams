#include <iostream>
#include <string>

namespace {

void print_usage() {
    std::wcout << L"FyxCam Installer (Phase 1 skeleton)\n"
               << L"Usage: FyxCam.Install.exe <install|uninstall|status>\n\n"
               << L"Windows 11 Media Foundation virtual cameras require a one-time elevated\n"
               << L"COM registration because Windows Frame Server loads FyxCam.MFSource.dll.\n"
               << L"The installer is implemented in Phase 3; runtime instances remain per-user.\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        print_usage();
        return 0;
    }

    const std::wstring command = argv[1];
    if (command == L"--help" || command == L"-h" || command == L"/?") {
        print_usage();
        return 0;
    }
    if (command == L"install" || command == L"uninstall" || command == L"status") {
        std::wcerr << L"FyxCam installer command '" << command << L"' is implemented in Phase 3\n";
        return 3;
    }

    std::wcerr << L"FyxCam installer error: unknown command '" << command << L"'\n";
    print_usage();
    return 2;
}
