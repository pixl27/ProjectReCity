// xcrdapi.dll / dstorage_xs.dll: the console's DStorageGetFactory.
//
// The retail 1.0.2.1 executable imports DStorageGetFactory from XCRDAPI.dll and asks
// DStorageGetFactory for the Xbox factory interface (62959d11-d45f-4884-a0a3-f7862ea243ae),
// then immediately calls the factory's SetStagingBufferSize (vtable slot 8) with 32 MiB.
// It asserts when the returned factory pointer is null or the HRESULT fails.
//
// This is a minimal factory: it returns a static object whose vtable follows the console
// DirectStorage factory order (IUnknown, CreateQueue, OpenFile, CreateStatusArray,
// SetCpuAffinity, SetDebugFlags, SetStagingBufferSize, plus reserved slots) and accepts
// the staging-buffer setting. Queue/file/status calls are not implemented yet and answer
// E_NOTIMPL; they log once so the next missing piece is visible in a boot run.

#include <windows.h>
#include <unknwn.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "shims.h"

namespace {

constexpr HRESULT kENotImpl = static_cast<HRESULT>(0x80004001u);
constexpr HRESULT kENoInterface = static_cast<HRESULT>(0x80004002u);
constexpr HRESULT kEPointer = static_cast<HRESULT>(0x80004003u);

const GUID kIidIUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kIidFactoryX1 = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
const GUID kIidFactoryPc = {0x6924ea0c, 0xc3cd, 0x4826, {0xb1, 0x0a, 0xf6, 0x4f, 0x4e, 0xd9, 0x27, 0xc1}};
const GUID kIidFile = {0x43704f9f, 0x27c6, 0x4a9f, {0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4}};

bool same_guid(const GUID& a, const GUID& b) { return std::memcmp(&a, &b, sizeof(GUID)) == 0; }

struct File : IUnknown {
    std::atomic<ULONG> refs{1};
    std::atomic<UINT32> id{0};
    HANDLE handle = INVALID_HANDLE_VALUE;

    File(HANDLE h, UINT32 file_id) : id(file_id), handle(h) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return kEPointer;
        if (same_guid(riid, kIidIUnknown) || same_guid(riid, kIidFile)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return kENoInterface;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs.fetch_sub(1, std::memory_order_relaxed) - 1;
        if (n == 0) {
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            delete this;
        }
        return n;
    }
    virtual void STDMETHODCALLTYPE Close() {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
    virtual HANDLE STDMETHODCALLTYPE GetHandle() {
        HANDLE dup = INVALID_HANDLE_VALUE;
        if (handle == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return INVALID_HANDLE_VALUE;
        return dup;
    }
    virtual HRESULT STDMETHODCALLTYPE Unknown5() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Unknown6() { return kENotImpl; }
    virtual UINT32 STDMETHODCALLTYPE GetId() { return handle != INVALID_HANDLE_VALUE ? id.load() : 0xFFFFFFFFu; }
    virtual HRESULT STDMETHODCALLTYPE Reserved8() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved9() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved10() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved11() { return kENotImpl; }
};

struct Factory : IUnknown {
    std::atomic<ULONG> refs{1};
    std::atomic<UINT32> staging{0};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return kEPointer;
        if (same_guid(riid, kIidIUnknown) || same_guid(riid, kIidFactoryX1) || same_guid(riid, kIidFactoryPc)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return kENoInterface;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs.fetch_sub(1, std::memory_order_relaxed) - 1;
        return n;
    }

    // IDStorageFactory / IDStorageFactoryX slots, in the console vtable order (slot 3 onward).
    virtual HRESULT STDMETHODCALLTYPE CreateQueue(const void*, REFIID, void** out) {
        if (out) *out = nullptr;
        std::fprintf(stderr, "[rt] dstorage: CreateQueue not implemented yet\n");
        return kENotImpl;
    }
    virtual HRESULT STDMETHODCALLTYPE OpenFile(const wchar_t* path, REFIID riid, void** out) {
        if (!out) return kEPointer;
        *out = nullptr;
        if (!path) return static_cast<HRESULT>(0x80070057u);
        using CreateFileWFn = HANDLE (WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
        static CreateFileWFn open = reinterpret_cast<CreateFileWFn>(rt::shims::find("kernel32.dll", "CreateFileW"));
        if (!open) open = &::CreateFileW;
        static std::atomic<UINT32> next_id{1};
        HANDLE h = open(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            std::fprintf(stderr, "[rt] dstorage: OpenFile failed (%lu)\n", static_cast<unsigned long>(err));
            return HRESULT_FROM_WIN32(err);
        }
        auto* f = new File(h, next_id.fetch_add(1, std::memory_order_relaxed));
        HRESULT hr = f->QueryInterface(riid, out);
        f->Release();  // QueryInterface added the caller's reference
        if (FAILED(hr)) std::fprintf(stderr, "[rt] dstorage: OpenFile interface not supported\n");
        return hr;
    }
    virtual HRESULT STDMETHODCALLTYPE CreateStatusArray(UINT32, const char*, REFIID, void** out) {
        if (out) *out = nullptr;
        std::fprintf(stderr, "[rt] dstorage: CreateStatusArray not implemented yet\n");
        return kENotImpl;
    }
    virtual HRESULT STDMETHODCALLTYPE SetCpuAffinity(UINT64) { return S_OK; }
    virtual void STDMETHODCALLTYPE SetDebugFlags(UINT32) {}
    virtual HRESULT STDMETHODCALLTYPE SetStagingBufferSize(UINT32 size) {
        staging.store(size, std::memory_order_relaxed);
        std::fprintf(stderr, "[rt] dstorage: SetStagingBufferSize(0x%X)\n", static_cast<unsigned>(size));
        return S_OK;
    }
    // Reserved trailing factory slots (the console interface has seven more): answer E_NOTIMPL.
    virtual HRESULT STDMETHODCALLTYPE Reserved() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved2() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved3() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved4() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved5() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved6() { return kENotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved7() { return kENotImpl; }
};

Factory& factory() {
    static Factory* f = new Factory();  // process lifetime; Release does not free the singleton
    return *f;
}

HRESULT WINAPI DStorageGetFactory(REFIID riid, void** out) {
    if (!out) return kEPointer;
    // The console factory is handed out under the interface the caller asks for; only
    // the known factory IIDs are accepted so an unrelated interface fails cleanly.
    if (!same_guid(riid, kIidIUnknown) && !same_guid(riid, kIidFactoryX1) && !same_guid(riid, kIidFactoryPc)) {
        *out = nullptr;
        return kENoInterface;
    }
    *out = static_cast<IUnknown*>(&factory());
    factory().AddRef();
    return S_OK;
}

}  // namespace

SHIM_TABLE(dstorage,
    {"xcrdapi.dll", "DStorageGetFactory", reinterpret_cast<void*>(&DStorageGetFactory)},
    {"dstorage_xs.dll", "DStorageGetFactory", reinterpret_cast<void*>(&DStorageGetFactory)},
);
