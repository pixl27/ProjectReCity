// Graphics pipelines with a shader stage over 512 KiB are built on first bind instead of at creation; a failed
// deferred compile is remembered and later binds fail without retrying (logged once). GPU test, fixture SPIR-V
// padded with OpNop (no game data).
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "shader_fixture_path.h"
#include "../shims/d3d12_com.h"

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#if !defined(RECITY_TEST_PS_SPV) || !defined(RECITY_TEST_VS_FULLSCREEN_SPV)
#error "Test shader SPIR-V paths must be defined"
#endif

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

template <class T>
struct Ref {
    T* p = nullptr;
    ~Ref() { if (p) p->Release(); }
    T** put() {
        if (p) {
            p->Release();
            p = nullptr;
        }
        return &p;
    }
    T* get() const { return p; }
    T* operator->() const { return p; }
};

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Inner>
struct alignas(void*) Subobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Inner inner;
};
using RootSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*>;
using VsSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE>;
using PsSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE>;
using TopologySubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE>;
using TargetsSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY>;

struct Stream {
    std::vector<std::uint8_t> bytes;
    template <typename S>
    Stream& add(const S& subobject) {
        const std::size_t at = bytes.size();
        bytes.resize(at + sizeof(S));
        std::memcpy(bytes.data() + at, &subobject, sizeof(S));
        return *this;
    }
    D3D12_PIPELINE_STATE_STREAM_DESC desc() { return {bytes.size(), bytes.data()}; }
};

D3D12_RT_FORMAT_ARRAY one_target() {
    D3D12_RT_FORMAT_ARRAY formats{};
    formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    formats.NumRenderTargets = 1;
    return formats;
}

std::vector<std::uint32_t> read_words(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), {});
    std::vector<std::uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    return words;
}

// Pads a fixture module with OpNop inside its block to at least `min_words`; `entry` renames the entry point.
std::vector<std::uint32_t> padded(std::vector<std::uint32_t> words, std::size_t min_words, bool rename_entry) {
    const auto entry_point = [&]() -> std::size_t {
        std::size_t i = 5;
        while (i < words.size()) {
            const std::uint32_t wc = words[i] >> 16, op = words[i] & 0xffff;
            if (!wc) return words.size();
            if (op == 15) return i;
            i += wc;
        }
        return words.size();
    }();
    if (rename_entry && entry_point + 4 < words.size()) {
        // "main" -> "other" (two literal words, null-terminated in the second).
        words[entry_point + 3] = 0x6568746fu;
        words[entry_point + 4] = 0x00000072u;
    }
    const auto ret = std::find(words.begin(), words.end(), 0x000100fdu);  // OpReturn
    if (ret == words.end() || words.size() >= min_words) return words;
    words.insert(ret, min_words - words.size(), 0x00010000u);  // OpNop
    return words;
}

bool write_words(const std::filesystem::path& path, const std::vector<std::uint32_t>& words) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
    return static_cast<bool>(out);
}

std::string capture_stderr(const std::function<void()>& fn) {
    const auto path = std::filesystem::temp_directory_path() / "recity_large_graphics_deferral_test.log";
    std::fflush(stderr);
    const int saved = _dup(_fileno(stderr));
    const int fd = _open(path.string().c_str(), _O_CREAT | _O_TRUNC | _O_RDWR, _S_IREAD | _S_IWRITE);
    _dup2(fd, _fileno(stderr));
    _close(fd);
    fn();
    std::fflush(stderr);
    _dup2(saved, _fileno(stderr));
    _close(saved);
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace

int main() {
    vktest::Device vk;
    vk.request_buffer_device_address = true;
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    EXPECT(status == vktest::DeviceStatus::ready);
    if (!vk.buffer_device_address) return 77;

    constexpr std::size_t kBigWords = 131200;  // > 512 KiB
    const auto vs_words = read_words(vktest::shader_fixture_path(RECITY_TEST_VS_FULLSCREEN_SPV));
    const auto ps_words = read_words(vktest::shader_fixture_path(RECITY_TEST_PS_SPV));
    const auto ps_big_ok = padded(ps_words, kBigWords, false);
    const auto ps_big_bad = padded(ps_words, kBigWords, true);
    const auto ps_small_bad = padded(ps_words, 0, true);
    EXPECT(ps_big_ok.size() >= kBigWords && ps_big_ok.size() * 4 > (512u << 10));
    EXPECT(ps_big_bad.size() >= kBigWords && ps_small_bad.size() < kBigWords);

    const auto vs_fssm = d3d12test::fssm_program({0x56531002u, 0xbf810000u});
    const auto ps_small_fssm = d3d12test::fssm_program({0x50531001u, 0xbf810000u});
    const auto ps_big_ok_fssm = d3d12test::fssm_program({0x50531002u, 0xbf810000u});
    const auto ps_big_bad_fssm = d3d12test::fssm_program({0x50531003u, 0xbf810000u});
    const auto ps_small_bad_fssm = d3d12test::fssm_program({0x50531004u, 0xbf810000u});
    const auto vs_container = d3d12test::shader_container(vs_fssm);
    const auto ps_small_container = d3d12test::shader_container(ps_small_fssm);
    const auto ps_big_ok_container = d3d12test::shader_container(ps_big_ok_fssm);
    const auto ps_big_bad_container = d3d12test::shader_container(ps_big_bad_fssm);
    const auto ps_small_bad_container = d3d12test::shader_container(ps_small_bad_fssm);

    const auto library = std::filesystem::temp_directory_path() / "recity_large_graphics_deferral_test";
    std::filesystem::create_directories(library);
    EXPECT(write_words(library / "vs_fullscreen.spv", vs_words));
    EXPECT(write_words(library / "ps_small.spv", ps_words));
    EXPECT(write_words(library / "ps_big_ok.spv", ps_big_ok));
    EXPECT(write_words(library / "ps_big_bad.spv", ps_big_bad));
    EXPECT(write_words(library / "ps_small_bad.spv", ps_small_bad));
    {
        std::ofstream index(library / "index.json", std::ios::binary);
        index << "{\"vs_fullscreen\": {\"stage\": \"vs\", \"fssm_sha256\": \"" << recity::sha256_hex(vs_fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"input_signature\": []},\n"
                 " \"ps_small\": {\"stage\": \"ps\", \"fssm_sha256\": \"" << recity::sha256_hex(ps_small_fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"outputs\": [0]},\n"
                 " \"ps_big_ok\": {\"stage\": \"ps\", \"fssm_sha256\": \"" << recity::sha256_hex(ps_big_ok_fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"outputs\": [0]},\n"
                 " \"ps_big_bad\": {\"stage\": \"ps\", \"fssm_sha256\": \"" << recity::sha256_hex(ps_big_bad_fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"outputs\": [0]},\n"
                 " \"ps_small_bad\": {\"stage\": \"ps\", \"fssm_sha256\": \"" << recity::sha256_hex(ps_small_bad_fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"outputs\": [0]}}";
    }

    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = vk.instance_proc;
    info.instance = vk.instance;
    info.physical = vk.physical;
    info.device = vk.device;
    info.queue = vk.queue;
    info.queue_family = vk.family;
    info.buffer_device_address = vk.buffer_device_address;
    info.shader_dir = library.string();
    info.subgroup = vk.subgroup;
    Ref<ID3D12Device> device;
    EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(device.put()))) && device.get());
    Ref<ID3D12Device2> device2;
    EXPECT(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device2.p))));

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rs_desc.Desc_1_0 = {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto blob = d3d12test::serialize_root_signature(rs_desc);
    EXPECT(!blob.empty());
    Ref<ID3D12RootSignature> root;
    EXPECT(SUCCEEDED(device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root.p))));

    const D3D12_SHADER_BYTECODE vs{vs_container.data(), vs_container.size()};
    const auto make_pso = [&](const std::vector<std::uint8_t>& ps_container, Ref<ID3D12PipelineState>& pso) {
        Stream stream;
        stream.add(RootSubobject{.inner = root.get()}).add(VsSubobject{.inner = vs});
        stream.add(PsSubobject{.inner = D3D12_SHADER_BYTECODE{ps_container.data(), ps_container.size()}});
        stream.add(TopologySubobject{.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE});
        stream.add(TargetsSubobject{.inner = one_target()});
        D3D12_PIPELINE_STATE_STREAM_DESC desc = stream.desc();
        return device2->CreatePipelineState(&desc, IID_PPV_ARGS(&pso.p));
    };

    // A small stage builds at creation; ensure_graphics_pipeline_ready is a true no-op.
    Ref<ID3D12PipelineState> small_ok;
    EXPECT(SUCCEEDED(make_pso(ps_small_container, small_ok)) && small_ok.get());
    EXPECT(rt::d3d12::graphics_pipeline_id(small_ok.get()) != 0);
    EXPECT(rt::d3d12::ensure_graphics_pipeline_ready(small_ok.get()));

    // A small stage whose shader cannot be compiled fails at creation.
    {
        Ref<ID3D12PipelineState> pso;
        EXPECT(FAILED(make_pso(ps_small_bad_container, pso)) && !pso.get());
    }

    // A stage over 512 KiB is deferred: creation returns S_OK; the first ensure builds the pipeline.
    Ref<ID3D12PipelineState> big_ok;
    EXPECT(SUCCEEDED(make_pso(ps_big_ok_container, big_ok)) && big_ok.get());
    EXPECT(rt::d3d12::ensure_graphics_pipeline_ready(big_ok.get()));
    EXPECT(rt::d3d12::ensure_graphics_pipeline_ready(big_ok.get()));

    // A big stage that cannot be compiled is accepted at creation; the first ensure fails and is logged once; the
    // second ensure returns false immediately without retrying.
    Ref<ID3D12PipelineState> big_bad;
    EXPECT(SUCCEEDED(make_pso(ps_big_bad_container, big_bad)) && big_bad.get());
    bool first_bad = true, second_bad = true;
    const std::string log = capture_stderr([&] {
        first_bad = rt::d3d12::ensure_graphics_pipeline_ready(big_bad.get());
        second_bad = rt::d3d12::ensure_graphics_pipeline_ready(big_bad.get());
    });
    EXPECT(!first_bad && !second_bad);
    const std::string message = "deferred graphics pipeline";
    std::size_t count = 0, pos = 0;
    while ((pos = log.find(message, pos)) != std::string::npos) {
        ++count;
        pos += message.size();
    }
    if (count != 1) {
        std::fprintf(stderr, "deferred graphics failure logged %zu times:\n%s\n", count, log.c_str());
        return 1;
    }

    // Binding deferred PSOs on a command list runs the ensure: the compiled pipeline is recorded, the failed one is
    // dropped without failing the list.
    {
        Ref<ID3D12PipelineState> list_big;
        EXPECT(SUCCEEDED(make_pso(ps_big_ok_container, list_big)) && list_big.get());
        Ref<ID3D12CommandAllocator> allocator;
        Ref<ID3D12GraphicsCommandList> list;
        EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p))));
        EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr,
                                                   IID_PPV_ARGS(&list.p))));
        list->SetPipelineState(list_big.get());
        list->SetPipelineState(big_bad.get());
        EXPECT(SUCCEEDED(list->Close()));
    }

    std::filesystem::remove_all(library);
    std::fprintf(stderr, "ok\n");
    return 0;
}
