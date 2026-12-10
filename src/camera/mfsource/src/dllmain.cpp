#include <windows.h>

namespace {

HMODULE g_module = nullptr;

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

extern "C" HRESULT STDMETHODCALLTYPE DllGetClassObject(REFCLSID, REFIID, LPVOID* output) {
    if (output == nullptr) {
        return E_POINTER;
    }
    *output = nullptr;

    // The IMFActivate implementation is added in Phase 3. Returning a precise
    // COM failure keeps accidental registrations diagnosable rather than
    // exposing a partially functional camera.
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT STDMETHODCALLTYPE DllCanUnloadNow() {
    return S_OK;
}

extern "C" HRESULT STDMETHODCALLTYPE DllRegisterServer() {
    return E_NOTIMPL;
}

extern "C" HRESULT STDMETHODCALLTYPE DllUnregisterServer() {
    return E_NOTIMPL;
}
