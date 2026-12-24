// Tests for the xcrdapi.dll / dstorage_xs.dll DirectStorage shim through the console vtable slots the title calls
// (factory 4/5/8/10, file 3/4/5, status array 3/4, queue 3/4/6/8), resolved with rt::shims::find.

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "shims.h"
#include "xmem.h"

namespace {

const GUID kIidFactoryX1 = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
const GUID kIidIUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
// The IIDs the title asks for (observed in the executable's .rdata at the create call sites).
const GUID kIidStatusArray = {0x52d766cd, 0x8627, 0x44f7, {0x90, 0x70, 0xe2, 0xa6, 0xfd, 0xad, 0x3f, 0x1b}};
const GUID kIidQueue = {0x0ccb023c, 0xc050, 0x4195, {0x99, 0xa1, 0xa1, 0xce, 0x94, 0xba, 0x33, 0xc5}};
const GUID kIidFile = {0x43704f9f, 0x27c6, 0x4a9f, {0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4}};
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

template <typename Fn>
Fn slot(void* object, unsigned index) {
    auto* const vtable = *reinterpret_cast<void***>(object);
    return reinterpret_cast<Fn>(vtable[index]);
}

using QIFn = HRESULT(STDMETHODCALLTYPE*)(void*, REFIID, void**);
using RefFn = ULONG(STDMETHODCALLTYPE*)(void*);
using ReserveFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using OpenFileFn = HRESULT(STDMETHODCALLTYPE*)(void*, const wchar_t*, REFIID, void**);
using CreateStatusArrayFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, const char*, REFIID, void**);
using SetStagingFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32);

struct QueueDesc {
    std::uint64_t source_type;
    std::uint16_t capacity;
    std::int8_t priority;
    std::uint8_t pad[5];
    const char* name;
    std::uint64_t unknown;
};
static_assert(sizeof(QueueDesc) == 0x20, "the console DSTORAGE_QUEUE_DESC is 0x20 bytes");

using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDesc*, REFIID, void**);
using IsCompleteFn = bool(STDMETHODCALLTYPE*)(void*, UINT32);
using GetHResultFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32);

// The console DSTORAGE_REQUEST (0x48 bytes): see runtime/shims/dstorage.cpp for the field layout.
struct Request {
    std::uint64_t options;
    std::uint64_t destination;
    std::uint64_t destination_offset;
    std::uint32_t destination_size;
    std::uint32_t pad;
    std::uint64_t source;
    std::uint64_t source_offset;
    std::uint32_t source_size;
    std::uint32_t intermediate_size;
    std::uint64_t cancellation_tag;
    const char* name;
};
static_assert(sizeof(Request) == 0x48, "the console DSTORAGE_REQUEST is 0x48 bytes");

using EnqueueRequestFn = void(STDMETHODCALLTYPE*)(void*, const Request*);
using EnqueueStatusFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT32);
using SubmitFn = void(STDMETHODCALLTYPE*)(void*);
using CloseFn = void(STDMETHODCALLTYPE*)(void*);
using GetHandleFn = HANDLE(STDMETHODCALLTYPE*)(void*);
using GetFileInfoFn = HRESULT(STDMETHODCALLTYPE*)(void*, BY_HANDLE_FILE_INFORMATION*);

constexpr std::uint64_t kZlib = 1ull;
constexpr std::uint64_t kDestinationPages = 1ull << 21;
constexpr std::uint64_t kSourceMemory = 1ull << 22;

// "dstorage zlib test payload 0123456789" x4, zlib-compressed (148 bytes to 48).
constexpr unsigned char kPacked[] = {
    0x78, 0xda, 0x4b, 0x29, 0x2e, 0xc9, 0x2f, 0x4a, 0x4c, 0x4f, 0x55, 0xa8, 0xca, 0xc9, 0x4c, 0x52,
    0x28, 0x49, 0x2d, 0x2e, 0x51, 0x28, 0x48, 0xac, 0xcc, 0xc9, 0x4f, 0x4c, 0x51, 0x30, 0x30, 0x34,
    0x32, 0x36, 0x31, 0x35, 0x33, 0xb7, 0xb0, 0x4c, 0xa1, 0xaf, 0x22, 0x00, 0xb2, 0x58, 0x31, 0x05,
};
constexpr char kPlain[] = "dstorage zlib test payload 0123456789dstorage zlib test payload 0123456789"
                          "dstorage zlib test payload 0123456789dstorage zlib test payload 0123456789";
constexpr unsigned kPlainSize = sizeof(kPlain) - 1;

void fill_pattern(std::vector<std::uint8_t>& bytes, std::uint8_t seed = 0) {
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>(i * 7 + seed);
}

// Writes a temporary file with `bytes`; returns its path (empty on failure) and removes it in cleanup.
std::wstring make_temp_file(const std::vector<std::uint8_t>& bytes) {
    wchar_t directory[MAX_PATH]{};
    wchar_t path[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, directory) || !GetTempFileNameW(directory, L"dst", 0, path)) return {};
    const HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    DWORD written = 0;
    const bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                    written == bytes.size();
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(path);
        return {};
    }
    return path;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    using GetFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    auto get_factory = reinterpret_cast<GetFactoryFn>(rt::shims::find("xcrdapi.dll", "DStorageGetFactory"));
    check(get_factory != nullptr, "xcrdapi.dll!DStorageGetFactory is registered");
    check(rt::shims::find("dstorage_xs.dll", "DStorageGetFactory") == reinterpret_cast<void*>(get_factory),
          "dstorage_xs.dll!DStorageGetFactory is the same function");
    if (!get_factory) return 1;

    void* factory = nullptr;
    check(get_factory(kIidFactoryX1, &factory) == S_OK && factory != nullptr,
          "DStorageGetFactory(IID_FACTORY_X1) returns an object");
    if (!factory) return 1;
    check(get_factory(kIidFactoryX1, nullptr) == E_POINTER, "DStorageGetFactory(nullptr) is E_POINTER");
    void* refused = reinterpret_cast<void*>(1);
    check(get_factory(kIidOther, &refused) == E_NOINTERFACE && refused == nullptr,
          "DStorageGetFactory(other) is E_NOINTERFACE with a cleared out pointer");

    // ---- Factory vtable: console slots 3..15 (see runtime/shims/dstorage.cpp) ----
    auto factory_qi = slot<QIFn>(factory, 0);
    auto factory_release = slot<RefFn>(factory, 2);
    void* queried = nullptr;
    check(factory_qi(factory, kIidIUnknown, &queried) == S_OK && queried == factory, "factory QueryInterface(IUnknown)");
    check(factory_qi(factory, kIidOther, &refused) == E_NOINTERFACE && refused == nullptr,
          "factory QueryInterface(other) fails");
    factory_release(factory);  // the reference QueryInterface added
    bool reserved_ok = true;
    for (unsigned index : {3u, 6u, 7u, 9u, 11u, 12u, 13u, 14u, 15u}) {
        reserved_ok = reserved_ok && slot<ReserveFn>(factory, index)(factory) == E_NOTIMPL;
    }
    check(reserved_ok, "factory reserved slots 3/6/7/9/11..15 answer E_NOTIMPL");
    check(slot<SetStagingFn>(factory, 8)(factory, 0x2000000) == S_OK, "slot 8 SetStagingBufferSize returns S_OK");

    // ---- Status array: slot 5 creates, slots 3/4 poll ----
    auto create_status = slot<CreateStatusArrayFn>(factory, 5);
    void* status = nullptr;
    const HRESULT create_hr = create_status(factory, 2, "test-status", kIidStatusArray, &status);
    check(create_hr == S_OK && status != nullptr, "slot 5 CreateStatusArray returns an object");
    if (!status) return 1;
    check(create_status(factory, 1, "x", kIidStatusArray, nullptr) == E_POINTER,
          "CreateStatusArray(nullptr) is E_POINTER");
    auto status_qi = slot<QIFn>(status, 0);
    auto status_release = slot<RefFn>(status, 2);
    auto is_complete = slot<IsCompleteFn>(status, 3);
    auto get_hresult = slot<GetHResultFn>(status, 4);
    void* same = nullptr;
    check(status_qi(status, kIidStatusArray, &same) == S_OK && same == status,
          "status array QueryInterface(the IID it was created with)");
    check(status_qi(status, kIidOther, &refused) == E_NOINTERFACE && refused == nullptr,
          "status array QueryInterface(other) fails");
    status_release(status);  // the reference QueryInterface added
    check(!is_complete(status, 0) && get_hresult(status, 0) == static_cast<HRESULT>(0x8000000A),
          "a fresh status entry is pending");
    check(!is_complete(status, 5) && get_hresult(status, 5) == E_INVALIDARG,
          "an out-of-range status entry is invalid");

    // ---- Queue: slot 10 creates, slots 3/4/6/8 drive it ----
    const QueueDesc desc{1, 64, 0, {0, 0, 0, 0, 0}, "fiDeviceDirectStorage", 1};
    auto create_queue = slot<CreateQueueFn>(factory, 10);
    void* queue = nullptr;
    check(create_queue(factory, &desc, kIidQueue, &queue) == S_OK && queue != nullptr,
          "slot 10 CreateQueue returns an object");
    if (!queue) return 1;
    check(create_queue(factory, nullptr, kIidQueue, &refused) == E_INVALIDARG && refused == nullptr,
          "CreateQueue(nullptr desc) is E_INVALIDARG");
    auto queue_qi = slot<QIFn>(queue, 0);
    auto queue_release = slot<RefFn>(queue, 2);
    auto enqueue_request = slot<EnqueueRequestFn>(queue, 3);
    auto enqueue_status = slot<EnqueueStatusFn>(queue, 4);
    auto submit = slot<SubmitFn>(queue, 6);
    auto close = slot<CloseFn>(queue, 8);
    check(queue_qi(queue, kIidQueue, &same) == S_OK && same == queue, "queue QueryInterface(the IID it was created with)");
    queue_release(queue);  // the reference QueryInterface added

    // (a) Memory source to memory destination; SourceSize 0 copies DestinationSize bytes (the title's builder).
    std::vector<std::uint8_t> source(64), dest(64, 0xcc);
    fill_pattern(source);
    Request req{};
    req.options = kSourceMemory;
    req.destination = reinterpret_cast<std::uint64_t>(dest.data());
    req.destination_size = static_cast<std::uint32_t>(dest.size());
    req.source = reinterpret_cast<std::uint64_t>(source.data());
    req.source_size = 0;
    enqueue_request(queue, &req);
    enqueue_status(queue, status, 0);
    check(!is_complete(status, 0), "status stays pending until Submit");
    submit(queue);
    check(is_complete(status, 0) && get_hresult(status, 0) == S_OK, "memory copy completes with S_OK");
    check(dest == source, "memory copy writes the destination");

    // (b) zlib memory source: 48 packed bytes inflate to the 148-byte plain text.
    std::vector<std::uint8_t> inflated(kPlainSize, 0xcc);
    Request zreq{};
    zreq.options = kSourceMemory | kZlib;
    zreq.destination = reinterpret_cast<std::uint64_t>(inflated.data());
    zreq.destination_size = kPlainSize;
    zreq.source = reinterpret_cast<std::uint64_t>(kPacked);
    zreq.source_size = sizeof(kPacked);
    enqueue_request(queue, &zreq);
    enqueue_status(queue, status, 1);
    submit(queue);
    check(is_complete(status, 1) && get_hresult(status, 1) == S_OK, "zlib request completes with S_OK");
    check(std::memcmp(inflated.data(), kPlain, kPlainSize) == 0, "zlib request inflates the source");

    // (c) File source: OpenFile (slot 4) hands a file object whose slots 3/4/5 are Close/GetHandle/GetFileInformation.
    std::vector<std::uint8_t> file_bytes(512);
    fill_pattern(file_bytes, 3);
    const std::wstring path = make_temp_file(file_bytes);
    check(!path.empty(), "temporary file created");
    void* file = nullptr;
    auto open_file = slot<OpenFileFn>(factory, 4);
    const HRESULT open_hr = path.empty() ? E_FAIL : open_file(factory, path.c_str(), kIidFile, &file);
    check(open_hr == S_OK && file != nullptr, "slot 4 OpenFile returns a file object");
    if (file) {
        auto file_release = slot<RefFn>(file, 2);
        auto file_close = slot<CloseFn>(file, 3);
        auto file_handle = slot<GetHandleFn>(file, 4);
        auto file_info = slot<GetFileInfoFn>(file, 5);
        const HANDLE h = file_handle(file);
        check(h != INVALID_HANDLE_VALUE, "file slot 4 GetHandle returns a handle");
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        BY_HANDLE_FILE_INFORMATION info{};
        check(file_info(file, &info) == S_OK && info.nFileSizeLow == file_bytes.size(),
              "file slot 5 GetFileInformation reports the size");

        std::vector<std::uint8_t> from_file(128, 0);
        Request freq{};
        freq.options = 0;  // file source
        freq.destination = reinterpret_cast<std::uint64_t>(from_file.data());
        freq.destination_size = static_cast<std::uint32_t>(from_file.size());
        freq.source = reinterpret_cast<std::uint64_t>(file);
        freq.source_offset = 100;
        freq.source_size = static_cast<std::uint32_t>(from_file.size());
        enqueue_request(queue, &freq);
        enqueue_status(queue, status, 0);
        submit(queue);
        check(is_complete(status, 0) && get_hresult(status, 0) == S_OK, "file request completes with S_OK");
        check(from_file == std::vector<std::uint8_t>(file_bytes.begin() + 100, file_bytes.begin() + 228),
              "file request reads at the offset");

        file_close(file);
        check(file_info(file, &info) != S_OK, "a closed file refuses GetFileInformation");
        file_release(file);
    }
    if (!path.empty()) DeleteFileW(path.c_str());

    // (d) A failed request records the first failure for the next status and does not stop the following request.
    std::vector<std::uint8_t> untouched(16, 0xee), after(16, 0);
    std::vector<std::uint8_t> after_source(16);
    fill_pattern(after_source, 9);
    Request bad{};
    bad.options = kSourceMemory | (1ull << 1);  // BcpackMode 1: not implemented
    bad.destination = reinterpret_cast<std::uint64_t>(untouched.data());
    bad.destination_size = static_cast<std::uint32_t>(untouched.size());
    bad.source = reinterpret_cast<std::uint64_t>(source.data());
    bad.source_size = static_cast<std::uint32_t>(untouched.size());
    Request good{};
    good.options = kSourceMemory;
    good.destination = reinterpret_cast<std::uint64_t>(after.data());
    good.destination_size = static_cast<std::uint32_t>(after.size());
    good.source = reinterpret_cast<std::uint64_t>(after_source.data());
    good.source_size = static_cast<std::uint32_t>(after.size());
    enqueue_request(queue, &bad);
    enqueue_request(queue, &good);
    enqueue_status(queue, status, 1);
    submit(queue);
    check(get_hresult(status, 1) == E_NOTIMPL, "an unsupported request fails its status with E_NOTIMPL");
    check(untouched == std::vector<std::uint8_t>(16, 0xee), "the failed request leaves its destination unwritten");
    check(after == after_source, "the request after a failed one still runs");

    // (e) Physical-page destination: two 64 KiB pages, starting 0x1000 bytes into the first and spanning both.
    using AllocPagesFn = BOOL(WINAPI*)(std::uint64_t, std::uint64_t*, std::uint64_t*);
    using FreePagesFn = BOOL(WINAPI*)(std::uint64_t, const std::uint64_t*);
    auto alloc_pages =
        reinterpret_cast<AllocPagesFn>(rt::shims::find("xmem.dll", "XMemAllocatePhysicalPages"));
    auto free_pages = reinterpret_cast<FreePagesFn>(rt::shims::find("xmem.dll", "XMemFreePhysicalPages"));
    check(alloc_pages != nullptr && free_pages != nullptr, "physical page exports are registered");
    if (alloc_pages && free_pages) {
        std::uint64_t count = 2;
        std::uint64_t pages[2]{};
        check(alloc_pages(0x280, &count, pages) == TRUE && count == 2 && pages[0] && pages[1],
              "two 64 KiB physical pages allocated");
        constexpr std::size_t kOffset = 0x1000;
        constexpr std::size_t kSpan = 0x10000;
        std::vector<std::uint8_t> span_source(kSpan);
        fill_pattern(span_source, 5);
        Request preq{};
        preq.options = kSourceMemory | kDestinationPages;
        preq.destination = reinterpret_cast<std::uint64_t>(pages);
        preq.destination_offset = kOffset;
        preq.destination_size = static_cast<std::uint32_t>(kSpan);
        preq.source = reinterpret_cast<std::uint64_t>(span_source.data());
        preq.source_size = static_cast<std::uint32_t>(kSpan);
        enqueue_request(queue, &preq);
        enqueue_status(queue, status, 0);
        submit(queue);
        check(get_hresult(status, 0) == S_OK, "physical-page destination completes with S_OK");
        std::vector<std::uint8_t> back(kSpan, 0);
        check(rt::xmem::read_physical_pages(pages, 2, kOffset, back.data(), kSpan) && back == span_source,
              "the span lands across the two physical pages at the offset");
        check(free_pages(2, pages) == TRUE, "the physical pages are freed");
    }

    close(queue);
    check(queue_release(queue) == 0, "queue releases to zero");
    check(status_release(status) == 0, "status array releases to zero");
    check(factory_release(factory) == 1, "factory release leaves the singleton reference");

    std::printf("dstorage_test: %d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
