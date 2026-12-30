// xcrdapi.dll / dstorage_xs.dll: the console's DirectStorage (DStorageGetFactory).
//
// The retail 1.0.2.1 executable imports DStorageGetFactory from XCRDAPI.dll and asks it for the Xbox factory
// interface (62959d11-d45f-4884-a0a3-f7862ea243ae), then calls SetStagingBufferSize (vtable slot 8) with 32 MiB and
// asserts when the factory is null or the HRESULT fails.
//
// The console DirectStorage interfaces (dstorage_xs.h) are laid out differently from the PC dstorage.h ones the
// public headers document. The factory slots and call shapes below are measured at the title's own call sites (see
// docs/retail_boot_chain.md and sibling HLE work for the same title, victory-hle dstorage.rs and rosa's
// directstorage.md):
//
//   IDStorageFactoryX (16 slots): 3 reserved, 4 OpenFile(path, riid, out),
//       5 CreateStatusArray(capacity, name, riid, out), 8 SetStagingBufferSize(size),
//       10 CreateQueue(const DSTORAGE_QUEUE_DESC*, riid, out); 6, 7, 9, 11..15 reserved.
//   IDStorageFileX: 3 Close, 4 GetHandle, 5 GetFileInformation; 6.. reserved.
//   IDStorageStatusArrayX: 3 IsComplete(index) -> bool, 4 GetHResult(index) -> HRESULT; 5.. reserved.
//   IDStorageQueueX: 3 EnqueueRequest(const DSTORAGE_REQUEST*), 4 EnqueueStatus(array, index),
//       5 EnqueueSignal(fence, value), 6 Submit, 7 CancelRequestsWithTag(mask, value), 8 Close,
//       9 GetErrorEvent, 10 RetrieveErrorRecord, 11 Query.
//
// The title's storage device (fiDeviceDirectStorage) creates a status array (capacity 1) and a queue per instance
// (17 of them at boot), enqueues requests with EnqueueRequest, one EnqueueStatus, and calls Submit; a polling loop
// then waits on IsComplete(0). The 0x48-byte request layout is the console DSTORAGE_REQUEST declared in dstorage_xs.h:
//
//   +0x00 Options (u64: bit 0 ZlibDecompress, bits 1..4 BcpackMode, bits 5..20 SwizzleMode,
//         bit 21 DestinationIsPhysicalPages, bit 22 SourceType (1 = memory), bit 23 SourceIsPhysicalPages)
//   +0x08 Destination (or DestinationPageArray, with the page offset in the low 16 bits at +0x10)
//   +0x18 DestinationSize (u32)
//   +0x20 Source / File (or SourcePageArray, page offset in the low 16 bits at +0x28)
//   +0x28 FileOffset (u64)
//   +0x30 SourceSize (u32), +0x34 IntermediateSize (u32)
//   +0x38 CancellationTag (u64), +0x40 Name
//
// The requests run synchronously inside Submit: each one reads its source (memory, 64 KiB physical pages, or a file
// from OpenFile), inflates zlib when asked, and writes the destination (memory or 64 KiB physical pages through
// rt::xmem). A status entry receives the first failure since the previous status entry, or S_OK. BCPack and swizzle
// modes are not decoded yet: a request that asks for them fails its status with E_NOTIMPL and is logged, since the
// title only polls completion and would otherwise read whatever the destination held before.
//
// The console interface IIDs are not public. The title creates a status array with 52d766cd-8627-44f7-9070-e2a6fdad3f1b
// and a queue with 0ccb023c-c050-4195-99a1-a1ce94ba33c5 (from the executable's .rdata at the create call sites);
// every object accepts the IID it was created with (and IUnknown) and refuses anything else.

#include <windows.h>
#include <unknwn.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "../src/shader_library.h"  // recity::zlib_inflate
#include "shims.h"
#include "xmem.h"

namespace {

constexpr HRESULT kNotImpl = static_cast<HRESULT>(0x80004001u);
constexpr HRESULT kNoInterface = static_cast<HRESULT>(0x80004002u);
constexpr HRESULT kPointer = static_cast<HRESULT>(0x80004003u);
constexpr HRESULT kFail = static_cast<HRESULT>(0x80004005u);
constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT kPending = static_cast<HRESULT>(0x8000000Au);

const GUID kIidIUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kIidFactoryX1 = {0x62959d11, 0xd45f, 0x4884, {0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae}};
const GUID kIidFactoryPc = {0x6924ea0c, 0xc3cd, 0x4826, {0xb1, 0x0a, 0xf6, 0x4f, 0x4e, 0xd9, 0x27, 0xc1}};

bool same_guid(const GUID& a, const GUID& b) { return std::memcmp(&a, &b, sizeof(GUID)) == 0; }
bool null_guid(const GUID& g) { return g.Data1 == 0 && g.Data2 == 0 && g.Data3 == 0 && g.Data4[0] == 0 && g.Data4[7] == 0; }

GUID read_guid(REFIID riid) {
    GUID g{};
    std::memcpy(&g, &riid, sizeof(GUID));
    return g;
}

// Whether QueryInterface on an object created with `own` serves `asked`: IUnknown, or the IID it was created with.
bool serves_iid(const GUID& own, REFIID asked) {
    if (same_guid(asked, kIidIUnknown)) return true;
    return !null_guid(own) && same_guid(own, asked);
}

// ---- DSTORAGE_REQUEST, as dstorage_xs.h declares it (0x48 bytes) -----------------------------------------------

struct ConsoleRequest {
    std::uint64_t options;              // +0x00
    std::uint64_t destination;          // +0x08 (address, or page array when DestinationIsPhysicalPages)
    std::uint64_t destination_offset;   // +0x10 (page offset in the low 16 bits)
    std::uint32_t destination_size;     // +0x18
    std::uint32_t pad_1c;               // +0x1c
    std::uint64_t source;               // +0x20 (address, page array, or IDStorageFileX*)
    std::uint64_t source_offset;        // +0x28 (file offset, or page offset in the low 16 bits)
    std::uint32_t source_size;          // +0x30
    std::uint32_t intermediate_size;    // +0x34
    std::uint64_t cancellation_tag;     // +0x38
    const char* name;                   // +0x40
};
static_assert(sizeof(ConsoleRequest) == 0x48, "the console DSTORAGE_REQUEST is 0x48 bytes");
static_assert(offsetof(ConsoleRequest, destination) == 0x08 && offsetof(ConsoleRequest, destination_offset) == 0x10);
static_assert(offsetof(ConsoleRequest, destination_size) == 0x18 && offsetof(ConsoleRequest, source) == 0x20);
static_assert(offsetof(ConsoleRequest, source_offset) == 0x28 && offsetof(ConsoleRequest, source_size) == 0x30);
static_assert(offsetof(ConsoleRequest, intermediate_size) == 0x34);
static_assert(offsetof(ConsoleRequest, cancellation_tag) == 0x38 && offsetof(ConsoleRequest, name) == 0x40);

constexpr std::uint64_t kOptionZlib = 1ull << 0;
constexpr std::uint64_t kBcpackShift = 1;
constexpr std::uint64_t kBcpackMask = 0xfull << kBcpackShift;
constexpr std::uint64_t kSwizzleShift = 5;
constexpr std::uint64_t kSwizzleMask = 0xffffull << kSwizzleShift;
constexpr std::uint64_t kOptionDestinationPages = 1ull << 21;
constexpr std::uint64_t kOptionSourceMemory = 1ull << 22;
constexpr std::uint64_t kOptionSourcePages = 1ull << 23;
constexpr std::uint64_t kReservedOptions = ~((1ull << 24) - 1);

// DSTORAGE_QUEUE_DESC as the title fills it: source type, capacity, priority, name, one word it sets to 1.
struct ConsoleQueueDesc {
    std::uint64_t source_type;  // +0x00
    std::uint16_t capacity;     // +0x08
    std::int8_t priority;       // +0x0a
    std::uint8_t pad[5];        // +0x0b
    const char* name;           // +0x10
    std::uint64_t unknown18;    // +0x18
};
static_assert(sizeof(ConsoleQueueDesc) == 0x20, "the console DSTORAGE_QUEUE_DESC is 0x20 bytes");

// One log line per distinct request options word: which request kinds the title uses, with the first sizes seen.
void note_request_options(const ConsoleRequest& req, std::uint32_t used_source_size) {
    static std::mutex mutex;
    static std::set<std::uint64_t> seen;
    {
        const std::lock_guard lock(mutex);
        if (!seen.insert(req.options).second) return;
    }
    std::fprintf(stderr,
                 "[rt] dstorage: request options=0x%llX zlib=%u bcpack=%llu swizzle=%llu dest_pages=%u source=%s "
                 "source_pages=%u destination_size=%u source_size=%u used_source_size=%u\n",
                 static_cast<unsigned long long>(req.options), (req.options & kOptionZlib) ? 1u : 0u,
                 static_cast<unsigned long long>((req.options & kBcpackMask) >> kBcpackShift),
                 static_cast<unsigned long long>((req.options & kSwizzleMask) >> kSwizzleShift),
                 (req.options & kOptionDestinationPages) ? 1u : 0u,
                 (req.options & kOptionSourceMemory) ? "memory" : "file",
                 (req.options & kOptionSourcePages) ? 1u : 0u, req.destination_size, req.source_size,
                 used_source_size);
}

void log_request_failure(const char* why, const ConsoleRequest& req, HRESULT hr) {
    static std::atomic<unsigned> count{0};
    if (count.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    std::fprintf(stderr,
                 "[rt] dstorage: request failed (hr=0x%08X, %s): options=0x%llX destination=0x%llX+0x%llX size=%u "
                 "source=0x%llX offset=0x%llX source_size=%u intermediate=%u tag=0x%llX\n",
                 static_cast<unsigned>(hr), why, static_cast<unsigned long long>(req.options),
                 static_cast<unsigned long long>(req.destination),
                 static_cast<unsigned long long>(req.destination_offset & 0xffffu), req.destination_size,
                 static_cast<unsigned long long>(req.source), static_cast<unsigned long long>(req.source_offset),
                 req.source_size, req.intermediate_size, static_cast<unsigned long long>(req.cancellation_tag));
}

// ---- IDStorageFileX --------------------------------------------------------------------------------------------

struct File : IUnknown {
    std::atomic<ULONG> refs{1};
    GUID iid{};
    std::mutex mutex;
    HANDLE handle = INVALID_HANDLE_VALUE;

    File(const GUID& id, HANDLE h) : iid(id), handle(h) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return kPointer;
        if (serves_iid(iid, riid)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return kNoInterface;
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

    // Console IDStorageFileX slots: 3 Close, 4 GetHandle, 5 GetFileInformation; 6.. reserved.
    virtual void STDMETHODCALLTYPE Close() {
        const std::lock_guard lock(mutex);
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
    virtual HANDLE STDMETHODCALLTYPE GetHandle() {
        const std::lock_guard lock(mutex);
        if (handle == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        HANDLE dup = INVALID_HANDLE_VALUE;
        if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return INVALID_HANDLE_VALUE;
        return dup;
    }
    virtual HRESULT STDMETHODCALLTYPE GetFileInformation(BY_HANDLE_FILE_INFORMATION* info) {
        if (!info) return kPointer;
        const std::lock_guard lock(mutex);
        if (handle == INVALID_HANDLE_VALUE) return static_cast<HRESULT>(0x80070006u);  // ERROR_INVALID_HANDLE
        if (!GetFileInformationByHandle(handle, info)) return HRESULT_FROM_WIN32(GetLastError());
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE Reserved6() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved7() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved8() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved9() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved10() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved11() { return kNotImpl; }

    // Reads `size` bytes at `offset` into `out` for a file-sourced request. False on any I/O error.
    bool read_at(std::uint64_t offset, std::uint32_t size, std::uint8_t* out) {
        const std::lock_guard lock(mutex);
        if (handle == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) return false;
        std::uint32_t done = 0;
        while (done < size) {
            DWORD got = 0;
            if (!ReadFile(handle, out + done, size - done, &got, nullptr) || got == 0) return false;
            done += got;
        }
        return true;
    }
};

// ---- IDStorageStatusArrayX -------------------------------------------------------------------------------------

struct StatusArray : IUnknown {
    std::atomic<ULONG> refs{1};
    GUID iid{};
    std::mutex mutex;
    std::vector<std::int32_t> entries;

    StatusArray(const GUID& id, std::uint32_t capacity) : iid(id), entries(capacity, kPending) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return kPointer;
        if (serves_iid(iid, riid)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return kNoInterface;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs.fetch_sub(1, std::memory_order_relaxed) - 1;
        if (n == 0) delete this;
        return n;
    }

    // Console IDStorageStatusArrayX slots: 3 IsComplete, 4 GetHResult; 5.. reserved.
    virtual bool STDMETHODCALLTYPE IsComplete(UINT32 index) {
        const std::lock_guard lock(mutex);
        return index < entries.size() && entries[index] != kPending;
    }
    virtual HRESULT STDMETHODCALLTYPE GetHResult(UINT32 index) {
        const std::lock_guard lock(mutex);
        if (index >= entries.size()) return kInvalidArg;
        return entries[index];
    }
    virtual HRESULT STDMETHODCALLTYPE Reserved5() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved6() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved7() { return kNotImpl; }

    bool has(std::uint32_t index) {
        const std::lock_guard lock(mutex);
        return index < entries.size();
    }
    void mark_pending(std::uint32_t index) {
        const std::lock_guard lock(mutex);
        if (index < entries.size()) entries[index] = kPending;
    }
    void complete(std::uint32_t index, std::int32_t value) {
        const std::lock_guard lock(mutex);
        if (index < entries.size()) entries[index] = value;
    }
};

// ---- Request execution -----------------------------------------------------------------------------------------

// Reads the request's source bytes into a buffer for compressed or physical-page sources (or a file); returns a
// pointer to the source bytes and their length. Plain memory sources borrow the title's buffer.
HRESULT load_source(const ConsoleRequest& req, std::uint32_t source_size, std::vector<std::uint8_t>& buffer,
                    const std::uint8_t*& data) {
    const bool source_memory = (req.options & kOptionSourceMemory) != 0;
    const bool source_pages = (req.options & kOptionSourcePages) != 0;
    if (source_size != 0 && !source_memory) {
        if (!req.source) return kInvalidArg;
        buffer.resize(source_size);
        auto* const file = reinterpret_cast<File*>(static_cast<std::uintptr_t>(req.source));
        if (!file->read_at(req.source_offset, source_size, buffer.data())) return kFail;
        data = buffer.data();
        return S_OK;
    }
    if (source_memory && source_pages) {
        if (!req.source) return kInvalidArg;
        const auto offset = static_cast<std::size_t>(req.source_offset & 0xffffu);
        const std::size_t pages = (offset + source_size + 0xffffu) / 0x10000u;
        buffer.resize(source_size);
        const auto* const page_array = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(req.source));
        if (source_size && !rt::xmem::read_physical_pages(page_array, pages, offset, buffer.data(), source_size))
            return kInvalidArg;
        data = buffer.data();
        return S_OK;
    }
    if (source_size && !req.source) return kInvalidArg;
    data = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(req.source));
    return S_OK;
}

HRESULT write_destination(const ConsoleRequest& req, const std::uint8_t* data, std::uint32_t size) {
    if ((req.options & kOptionDestinationPages) != 0) {
        if (!req.destination) return kInvalidArg;
        const auto offset = static_cast<std::size_t>(req.destination_offset & 0xffffu);
        const std::size_t pages = (offset + size + 0xffffu) / 0x10000u;
        const auto* const page_array = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(req.destination));
        if (size && !rt::xmem::write_physical_pages(page_array, pages, offset, data, size)) return kInvalidArg;
        return S_OK;
    }
    if (!req.destination && size) return kInvalidArg;
    if (size) std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(req.destination)), data, size);
    return S_OK;
}

// BCPack requests have no decoder yet: fill their destination with zeros. The destination size comes from the
// request (up to 4 GiB), so no allocation is sized from it: a plain destination is memset, and a page-array
// destination is filled one 64 KiB page chunk at a time with a static zero block.
HRESULT zero_destination(const ConsoleRequest& req) {
    if ((req.options & kOptionDestinationPages) == 0) {
        if (!req.destination && req.destination_size) return kInvalidArg;
        if (req.destination_size)
            std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(req.destination)), 0, req.destination_size);
        return S_OK;
    }
    if (!req.destination) return kInvalidArg;
    constexpr std::uint32_t kChunk = 0x10000;
    static const std::uint8_t zeros[kChunk] = {};
    const std::uint64_t pages = req.destination;
    const std::size_t first = static_cast<std::size_t>(req.destination_offset & 0xffffu);
    for (std::uint32_t done = 0; done < req.destination_size;) {
        const std::size_t at = first + done;
        const std::size_t in_page = at % kChunk;
        ConsoleRequest part = req;
        part.destination = pages + (at / kChunk) * sizeof(std::uint64_t);
        part.destination_offset = in_page;
        part.destination_size =
            std::min<std::uint32_t>(req.destination_size - done, kChunk - static_cast<std::uint32_t>(in_page));
        const HRESULT hr = write_destination(part, zeros, part.destination_size);
        if (FAILED(hr)) return hr;
        done += part.destination_size;
    }
    return S_OK;
}

HRESULT execute_request(const ConsoleRequest& req) {
    if ((req.options & kReservedOptions) != 0) {
        log_request_failure("reserved options bits set", req, kInvalidArg);
        return kInvalidArg;
    }
    if ((req.options & kSwizzleMask) != 0) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) {
            std::fprintf(stderr, "[rt] dstorage: swizzle modes are not implemented yet (request left unwritten)\n");
        }
        log_request_failure("swizzle not implemented", req, kNotImpl);
        return kNotImpl;
    }
    if ((req.options & kBcpackMask) != 0) {
        // BCPack (BCn block streams) has no decoder in the runtime yet. Return valid black blocks (a zeroed
        // destination) and complete the request with S_OK: the title's streaming layer otherwise leaves the
        // resource failed and stops loading the next first-time-setup screen (observed right after the account
        // picker's AccountSelected event at boot state 13).
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) {
            std::fprintf(stderr,
                         "[rt] dstorage: BCPack decompression is not implemented yet; filling the destination with "
                         "zeros (black blocks) so the title keeps loading\n");
        }
        const HRESULT zhr = zero_destination(req);
        if (FAILED(zhr)) {
            log_request_failure("BCPack zero fill could not write the destination", req, zhr);
            return zhr;
        }
        return S_OK;
    }

    const bool zlib = (req.options & kOptionZlib) != 0;
    // The title's builder leaves SourceSize 0 for an uncompressed read, where DestinationSize is the size to copy.
    const std::uint32_t source_size = req.source_size ? req.source_size : (zlib ? 0 : req.destination_size);
    note_request_options(req, source_size);

    std::vector<std::uint8_t> source_buffer;
    const std::uint8_t* source_data = nullptr;
    HRESULT hr = load_source(req, source_size, source_buffer, source_data);
    if (FAILED(hr)) {
        log_request_failure("source load failed", req, hr);
        return hr;
    }

    std::vector<std::uint8_t> inflated;
    const std::uint8_t* output = source_data;
    std::uint32_t output_size = source_size;
    if (zlib) {
        if (source_size == 0) {
            log_request_failure("zlib request with no source bytes", req, kInvalidArg);
            return kInvalidArg;
        }
        std::vector<std::uint8_t> unpacked;
        // A request may ask for fewer bytes than the stream inflates to (the title reads a 64 KiB chunk in
        // smaller pieces): stop cleanly at DestinationSize instead of failing.
        if (!recity::zlib_inflate(std::span<const std::uint8_t>(source_data, source_size), unpacked,
                                  req.destination_size, true)) {
            log_request_failure("zlib inflate failed", req, kFail);
            return kFail;
        }
        if (unpacked.size() != req.destination_size) {
            log_request_failure("zlib output size differs from DestinationSize", req, kFail);
            return kFail;
        }
        inflated = std::move(unpacked);
        output = inflated.data();
        output_size = static_cast<std::uint32_t>(inflated.size());
    } else if (output_size > req.destination_size) {
        log_request_failure("source is larger than the destination", req, kInvalidArg);
        return kInvalidArg;
    }

    hr = write_destination(req, output, output_size);
    if (FAILED(hr)) {
        log_request_failure("destination write failed", req, hr);
        return hr;
    }
    return S_OK;
}

// ---- IDStorageQueueX -------------------------------------------------------------------------------------------

struct Queue : IUnknown {
    enum class Kind { Request, Status, Signal };
    struct Command {
        Kind kind = Kind::Request;
        ConsoleRequest request{};
        StatusArray* array = nullptr;
        std::uint32_t index = 0;
    };

    std::atomic<ULONG> refs{1};
    GUID iid{};
    std::mutex mutex;
    ConsoleQueueDesc desc{};
    bool closed = false;
    HANDLE error_event = nullptr;
    std::vector<Command> pending;

    Queue(const GUID& id, const ConsoleQueueDesc& d) : iid(id), desc(d) {}
    ~Queue() {
        if (error_event) CloseHandle(error_event);
        for (auto& command : pending) {
            if (command.kind == Kind::Status && command.array) command.array->Release();
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return kPointer;
        if (serves_iid(iid, riid)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return kNoInterface;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs.fetch_sub(1, std::memory_order_relaxed) - 1;
        if (n == 0) delete this;
        return n;
    }

    // Console IDStorageQueueX slots: 3..11, in the pc dstorage.h order the console keeps.
    virtual void STDMETHODCALLTYPE EnqueueRequest(const ConsoleRequest* request) {
        if (!request) return;
        Command command;
        command.kind = Kind::Request;
        command.request = *request;
        enqueue(std::move(command));
    }
    virtual void STDMETHODCALLTYPE EnqueueStatus(StatusArray* array, UINT32 index) {
        if (!array || !array->has(index)) return;
        array->AddRef();
        array->mark_pending(index);
        Command command;
        command.kind = Kind::Status;
        command.array = array;
        command.index = index;
        enqueue(std::move(command));
    }
    virtual void STDMETHODCALLTYPE EnqueueSignal(void*, UINT64) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) std::fprintf(stderr, "[rt] dstorage: EnqueueSignal is not implemented yet\n");
    }
    virtual void STDMETHODCALLTYPE Submit() {
        std::vector<Command> commands;
        {
            const std::lock_guard lock(mutex);
            commands.swap(pending);
        }
        std::int32_t first_failure = S_OK;
        for (auto& command : commands) {
            if (command.kind == Kind::Request) {
                const HRESULT hr = execute_request(command.request);
                if (FAILED(hr) && first_failure == S_OK) first_failure = hr;
            } else if (command.kind == Kind::Status) {
                if (command.array) {
                    command.array->complete(command.index, first_failure);
                    first_failure = S_OK;
                    command.array->Release();
                }
            }
        }
    }
    virtual void STDMETHODCALLTYPE CancelRequestsWithTag(UINT64 mask, UINT64 value) {
        const std::lock_guard lock(mutex);
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->kind == Kind::Request && (it->request.cancellation_tag & mask) == value) {
                it = pending.erase(it);
            } else {
                ++it;
            }
        }
    }
    virtual void STDMETHODCALLTYPE Close() {
        const std::lock_guard lock(mutex);
        closed = true;
        for (auto& command : pending) {
            if (command.kind == Kind::Status && command.array) command.array->Release();
        }
        pending.clear();
    }
    virtual HANDLE STDMETHODCALLTYPE GetErrorEvent() {
        if (!error_event) error_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return error_event;
    }
    virtual void STDMETHODCALLTYPE RetrieveErrorRecord(void*) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) std::fprintf(stderr, "[rt] dstorage: RetrieveErrorRecord is not implemented yet\n");
    }
    virtual void STDMETHODCALLTYPE Query(void* info) {
        if (!info) return;
        auto* const bytes = static_cast<std::uint8_t*>(info);
        std::memset(bytes, 0, 0x20 + 4);  // ConsoleQueueDesc, EmptySlotCount, RequestCountUntilAutoSubmit
        std::memcpy(bytes, &desc, sizeof(desc));
    }

    void enqueue(Command&& command) {
        bool submit_now = false;
        {
            const std::lock_guard lock(mutex);
            if (closed) {
                if (command.kind == Kind::Status && command.array) command.array->Release();
                return;
            }
            pending.push_back(std::move(command));
            const std::size_t half = std::max<std::size_t>(1, desc.capacity / 2);
            submit_now = pending.size() >= half;
        }
        if (submit_now) Submit();
    }
};

// ---- IDStorageFactoryX -----------------------------------------------------------------------------------------

struct Factory : IUnknown {
    std::atomic<ULONG> refs{1};
    std::atomic<UINT32> staging{0};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return kPointer;
        if (same_guid(riid, kIidIUnknown) || same_guid(riid, kIidFactoryX1) || same_guid(riid, kIidFactoryPc)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return kNoInterface;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs.fetch_sub(1, std::memory_order_relaxed) - 1;
        return n;
    }

    // Console IDStorageFactoryX slots 3..15: 4 OpenFile, 5 CreateStatusArray, 8 SetStagingBufferSize, 10 CreateQueue.
    virtual HRESULT STDMETHODCALLTYPE Reserved3() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE OpenFile(const wchar_t* path, REFIID riid, void** out) {
        if (!out) return kPointer;
        *out = nullptr;
        if (!path) return kInvalidArg;
        using CreateFileWFn = HANDLE (WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
        static CreateFileWFn open = reinterpret_cast<CreateFileWFn>(rt::shims::find("kernel32.dll", "CreateFileW"));
        if (!open) open = &::CreateFileW;
        HANDLE h = open(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            std::fprintf(stderr, "[rt] dstorage: OpenFile failed (%lu)\n", static_cast<unsigned long>(err));
            return HRESULT_FROM_WIN32(err);
        }
        *out = static_cast<IUnknown*>(new File(read_guid(riid), h));
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE CreateStatusArray(UINT32 capacity, const char*, REFIID riid, void** out) {
        if (!out) return kPointer;
        *out = nullptr;
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[rt] dstorage: CreateStatusArray(capacity %u)\n", static_cast<unsigned>(capacity));
        }
        *out = static_cast<IUnknown*>(new StatusArray(read_guid(riid), capacity));
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE Reserved6() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved7() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE SetStagingBufferSize(UINT32 size) {
        staging.store(size, std::memory_order_relaxed);
        std::fprintf(stderr, "[rt] dstorage: SetStagingBufferSize(0x%X)\n", static_cast<unsigned>(size));
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE Reserved9() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE CreateQueue(const ConsoleQueueDesc* desc, REFIID riid, void** out) {
        if (!out) return kPointer;
        *out = nullptr;
        if (!desc) return kInvalidArg;
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[rt] dstorage: CreateQueue(source %llu, capacity %u, priority %d, name %s)\n",
                         static_cast<unsigned long long>(desc->source_type), static_cast<unsigned>(desc->capacity),
                         static_cast<int>(desc->priority), desc->name ? desc->name : "");
        }
        *out = static_cast<IUnknown*>(new Queue(read_guid(riid), *desc));
        return S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE Reserved11() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved12() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved13() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved14() { return kNotImpl; }
    virtual HRESULT STDMETHODCALLTYPE Reserved15() { return kNotImpl; }
};

Factory& factory() {
    static Factory* f = new Factory();  // process lifetime; Release does not free the singleton
    return *f;
}

HRESULT WINAPI DStorageGetFactory(REFIID riid, void** out) {
    if (!out) return kPointer;
    if (!same_guid(riid, kIidIUnknown) && !same_guid(riid, kIidFactoryX1) && !same_guid(riid, kIidFactoryPc)) {
        *out = nullptr;
        return kNoInterface;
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
