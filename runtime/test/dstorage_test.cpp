// Tests for the minimal xcrdapi.dll DStorageGetFactory shim through rt::shims::find.

#include <windows.h>

#include <cstdio>

#include "shims.h"

namespace {

const GUID kIidFactoryX1 = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
const GUID kIidUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kIidOther = {0x11111111, 0x2222, 0x3333, {0x44, 0x44, 0x55, 0x55, 0x66, 0x66, 0x77, 0x77}};

int g_checks = 0, g_failures = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL %s\n", what);
    } else {
        std::printf("PASS %s\n", what);
    }
}

struct FactoryVtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
    ULONG (STDMETHODCALLTYPE* AddRef)(void*);
    ULONG (STDMETHODCALLTYPE* Release)(void*);
    HRESULT (STDMETHODCALLTYPE* CreateQueue)(void*, const void*, REFIID, void**);
    HRESULT (STDMETHODCALLTYPE* OpenFile)(void*, const wchar_t*, REFIID, void**);
    HRESULT (STDMETHODCALLTYPE* CreateStatusArray)(void*, UINT32, const char*, REFIID, void**);
    HRESULT (STDMETHODCALLTYPE* SetCpuAffinity)(void*, UINT64);
    void (STDMETHODCALLTYPE* SetDebugFlags)(void*, UINT32);
    HRESULT (STDMETHODCALLTYPE* SetStagingBufferSize)(void*, UINT32);
};

}  // namespace

int main() {
    using GetFactoryFn = HRESULT (WINAPI*)(REFIID, void**);
    auto get_factory = reinterpret_cast<GetFactoryFn>(rt::shims::find("xcrdapi.dll", "DStorageGetFactory"));
    check(get_factory != nullptr, "xcrdapi.dll!DStorageGetFactory is registered");
    check(rt::shims::find("dstorage_xs.dll", "DStorageGetFactory") == reinterpret_cast<void*>(get_factory),
          "dstorage_xs.dll!DStorageGetFactory is the same function");
    if (!get_factory) return 1;

    void* obj = nullptr;
    check(get_factory(kIidFactoryX1, &obj) == S_OK && obj != nullptr, "DStorageGetFactory(IID_FACTORY_X1) returns an object");
    if (!obj) return 1;
    auto* vt = *reinterpret_cast<FactoryVtbl**>(obj);
    void* q = nullptr;
    check(vt->QueryInterface(obj, kIidUnknown, &q) == S_OK && q == obj, "QueryInterface(IUnknown) succeeds");
    void* other = reinterpret_cast<void*>(1);
    check(vt->QueryInterface(obj, kIidOther, &other) == E_NOINTERFACE && other == nullptr,
          "QueryInterface(other) fails with E_NOINTERFACE");
    check(vt->SetStagingBufferSize(obj, 0x2000000) == S_OK, "SetStagingBufferSize returns S_OK");
    void* out = reinterpret_cast<void*>(1);
    check(vt->CreateQueue(obj, nullptr, kIidOther, &out) == E_NOTIMPL && out == nullptr,
          "CreateQueue is E_NOTIMPL with a cleared out pointer");
    check(get_factory(kIidFactoryX1, nullptr) == E_POINTER, "DStorageGetFactory(nullptr) is E_POINTER");
    vt->Release(obj);
    std::printf("dstorage_test: %d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
