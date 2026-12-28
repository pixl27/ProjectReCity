// Large compute shader modules (over 2 MiB) are built on first bind instead of at pipeline creation, one at a
// time; a deferred compile that fails is remembered and later binds return the failure without retrying (logged
// once). GPU test, synthetic SPIR-V only (a minimal void main() padded with OpNop); no game data.
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "../shims/d3d12_com.h"

#include <fcntl.h>
#include <io.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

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

// A valid SPIR-V 1.0 compute module (void main() {}) padded with OpNop inside its block; `valid` false names its
// entry point "other", so the driver rejects a pipeline asking for "main".
std::vector<std::uint32_t> compute_module(std::uint32_t nops, bool valid) {
    std::vector<std::uint32_t> words = {
        0x07230203u, 0x00010000u, 0u, 5u, 0u,
        0x00020011u, 1u,                       // OpCapability Shader
        0x0003000eu, 0u, 1u,                   // OpMemoryModel Logical GLSL450
        0x0005000fu, 5u, 1u, 0x6e69616du, 0u,  // OpEntryPoint GLCompute %1 "main"
        0x00060010u, 1u, 17u, 1u, 1u, 1u,      // OpExecutionMode %1 LocalSize 1 1 1
        0x00020013u, 2u,                       // %void = OpTypeVoid
        0x00030021u, 3u, 2u,                   // %3 = OpTypeFunction %void
        0x00050036u, 2u, 1u, 0u, 3u,           // %1 = OpFunction %void None %3
        0x000200f8u, 4u,                       // %4 = OpLabel
    };
    if (!valid) {
        // A valid module whose entry point is not "main": the driver refuses the compute pipeline for it.
        words[13] = 0x6568746fu;  // "othe"
        words[14] = 0x00000072u;  // "r\0\0\0"
    }
    words.insert(words.end(), nops, 0x00010000u);  // OpNop
    words.push_back(0x000100fdu);                       // OpReturn
    words.push_back(0x00010038u);                       // OpFunctionEnd
    return words;
}

bool write_words(const std::filesystem::path& path, const std::vector<std::uint32_t>& words) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
    return static_cast<bool>(out);
}

std::string capture_stderr(const std::function<void()>& fn) {
    const auto path = std::filesystem::temp_directory_path() / "recity_large_module_deferral_test.log";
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

    constexpr std::uint32_t kBigNops = 524285;  // 35 + 524285 words = 2,097,280 bytes > 2 MiB
    const auto small_ok = compute_module(0, true);
    const auto small_bad = compute_module(0, false);
    const auto big_ok = compute_module(kBigNops, true);
    const auto big_bad = compute_module(kBigNops, false);
    EXPECT(big_ok.size() * 4 > (2u << 20));

    struct Module {
        const char* name;
        std::vector<std::uint32_t> words;
        std::vector<std::uint8_t> container;
    };
    std::vector<Module> modules;
    for (const auto& [name, words] : std::initializer_list<std::pair<const char*, const std::vector<std::uint32_t>*>>{
             {"small_ok", &small_ok}, {"small_bad", &small_bad}, {"big_ok", &big_ok}, {"big_bad", &big_bad}}) {
        Module m{name, *words, {}};
        const auto fssm = d3d12test::fssm_program({0x43510000u + std::uint32_t(modules.size()), 0xbf810000u});
        m.container = d3d12test::shader_container(fssm);
        modules.push_back(std::move(m));
    }
    const auto library = std::filesystem::temp_directory_path() / "recity_large_module_deferral_test";
    std::filesystem::create_directories(library);
    {
        std::ofstream index(library / "index.json", std::ios::binary);
        index << "{";
        for (std::size_t i = 0; i < modules.size(); ++i) {
            const auto& m = modules[i];
            EXPECT(write_words(library / (std::string(m.name) + ".spv"), m.words));
            const auto fssm = d3d12test::fssm_program({0x43510000u + std::uint32_t(i), 0xbf810000u});
            if (i) index << ",\n ";
            index << "\"" << m.name << "\": {\"stage\": \"cs\", \"fssm_sha256\": \"" << recity::sha256_hex(fssm)
                  << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"local_size\": [1, 1, 1], "
                     "\"uses_code_base\": false}";
        }
        index << "}";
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

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rs_desc.Desc_1_0 = {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto blob = d3d12test::serialize_root_signature(rs_desc);
    EXPECT(!blob.empty());
    Ref<ID3D12RootSignature> root;
    EXPECT(SUCCEEDED(device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root.p))));

    const auto create = [&](std::size_t module, Ref<ID3D12PipelineState>& pso) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.get();
        desc.CS = {modules[module].container.data(), modules[module].container.size()};
        return device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso.p));
    };

    // A small valid module is compiled at creation; ensure_compute_pipeline_ready is a true no-op.
    Ref<ID3D12PipelineState> small_ok_pso;
    EXPECT(SUCCEEDED(create(0, small_ok_pso)) && small_ok_pso.get());
    EXPECT(rt::d3d12::compute_pipeline_id(small_ok_pso.get()) != 0);
    EXPECT(rt::d3d12::ensure_compute_pipeline_ready(small_ok_pso.get()));

    // A small invalid module fails at creation: the driver compile runs eagerly below the threshold.
    {
        Ref<ID3D12PipelineState> pso;
        EXPECT(FAILED(create(1, pso)) && !pso.get());
    }

    // A module over 2 MiB is deferred: creation returns S_OK without compiling; the first ensure compiles it.
    Ref<ID3D12PipelineState> big_ok_pso;
    EXPECT(SUCCEEDED(create(2, big_ok_pso)) && big_ok_pso.get());
    EXPECT(rt::d3d12::ensure_compute_pipeline_ready(big_ok_pso.get()));
    EXPECT(rt::d3d12::ensure_compute_pipeline_ready(big_ok_pso.get()));  // already compiled: true fast path

    // A big invalid module is also accepted at creation (not compiled yet); the first ensure fails and the failure
    // is cached: the second ensure returns false immediately and the failure is logged only once.
    Ref<ID3D12PipelineState> big_bad_pso;
    EXPECT(SUCCEEDED(create(3, big_bad_pso)) && big_bad_pso.get());
    bool first_bad = true, second_bad = true;
    const std::string log = capture_stderr([&] {
        first_bad = rt::d3d12::ensure_compute_pipeline_ready(big_bad_pso.get());
        second_bad = rt::d3d12::ensure_compute_pipeline_ready(big_bad_pso.get());
    });
    EXPECT(!first_bad && !second_bad);
    const std::string message = "deferred compute pipeline big_bad failed to compile";
    std::size_t count = 0, pos = 0;
    while ((pos = log.find(message, pos)) != std::string::npos) {
        ++count;
        pos += message.size();
    }
    if (count != 1) {
        std::fprintf(stderr, "deferred failure logged %zu times:\n%s\n", count, log.c_str());
        return 1;
    }

    // A command list binding a deferred PSO runs the ensure: the compiled pipeline is recorded, a failed one is
    // dropped without failing the list (the dispatch is skipped).
    {
        Ref<ID3D12PipelineState> list_big;
        EXPECT(SUCCEEDED(create(2, list_big)) && list_big.get());
        Ref<ID3D12CommandAllocator> allocator;
        Ref<ID3D12GraphicsCommandList> list;
        EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&allocator.p))));
        EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator.get(), nullptr,
                                                   IID_PPV_ARGS(&list.p))));
        list->SetPipelineState(list_big.get());
        list->SetPipelineState(big_bad_pso.get());
        EXPECT(SUCCEEDED(list->Close()));
    }

    std::filesystem::remove_all(library);
    std::fprintf(stderr, "ok\n");
    return 0;
}
