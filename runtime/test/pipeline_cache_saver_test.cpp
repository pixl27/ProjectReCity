// The running pipeline-cache saver: after a pipeline creation the device writes pipeline_cache.bin (beside the
// executable) within the saver's wake interval, removes stale .partial files left by a killed run (directories
// named like one are kept), and a failed write is logged once and leaves no cache. Two child processes run from
// their own temporary directories so no real pipeline_cache.bin is read or overwritten.
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "../shims/d3d12_com.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

namespace fs = std::filesystem;

// A minimal valid SPIR-V 1.0 compute module: void main() {} with LocalSize 1 1 1.
constexpr std::uint32_t kComputeSpirv[] = {
    0x07230203u, 0x00010000u, 0u, 5u, 0u,
    0x00020011u, 1u,                         // OpCapability Shader
    0x0003000eu, 0u, 1u,                     // OpMemoryModel Logical GLSL450
    0x0005000fu, 5u, 1u, 0x6e69616du, 0u,    // OpEntryPoint GLCompute %1 "main"
    0x00060010u, 1u, 17u, 1u, 1u, 1u,        // OpExecutionMode %1 LocalSize 1 1 1
    0x00020013u, 2u,                         // %void = OpTypeVoid
    0x00030021u, 3u, 2u,                     // %3 = OpTypeFunction %void
    0x00050036u, 2u, 1u, 0u, 3u,             // %1 = OpFunction %void None %3
    0x000200f8u, 4u,                         // %4 = OpLabel
    0x000100fdu,                             // OpReturn
    0x00010038u,                             // OpFunctionEnd
};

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

fs::path module_path() {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(length);
    return fs::path(buffer);
}

bool write_bytes(const fs::path& path, const void* data, std::size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(out);
}

int child_main(const char* mode) {
    const fs::path exe_dir = module_path().parent_path();
    const bool fail_mode = std::strcmp(mode, "writefail") == 0;
    std::error_code ec;
    if (fail_mode) {
        // A directory where the write's .partial file goes makes CreateFileW fail; the sweep keeps directories.
        EXPECT(fs::create_directory(exe_dir / ("pipeline_cache.bin.partial." + std::to_string(GetCurrentProcessId())),
                                    ec));
    } else {
        EXPECT(write_bytes(exe_dir / "pipeline_cache.bin.partial.4294967295", "stale", 5));
        EXPECT(fs::create_directory(exe_dir / "pipeline_cache.bin.partial.77", ec));
    }

    const fs::path lib = exe_dir / "shaders";
    fs::create_directories(lib, ec);
    EXPECT(write_bytes(lib / "saver_cs.spv", kComputeSpirv, sizeof(kComputeSpirv)));
    const auto fssm = d3d12test::fssm_program({0x43500001, 0xbf810000});
    const auto container = d3d12test::shader_container(fssm);
    {
        std::ofstream index(lib / "index.json", std::ios::binary);
        index << "{\"saver_cs\": {\"stage\": \"cs\", \"fssm_sha256\": \"" << recity::sha256_hex(fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"local_size\": [1, 1, 1], "
                 "\"uses_code_base\": false}}";
        EXPECT(static_cast<bool>(index));
    }

    vktest::Device vk;
    vk.request_buffer_device_address = true;
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    EXPECT(status == vktest::DeviceStatus::ready);
    if (!vk.buffer_device_address) return 77;

    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = vk.instance_proc;
    info.instance = vk.instance;
    info.physical = vk.physical;
    info.device = vk.device;
    info.queue = vk.queue;
    info.queue_family = vk.family;
    info.buffer_device_address = vk.buffer_device_address;
    info.shader_dir = lib.string();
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

    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.get();
    desc.CS = {container.data(), container.size()};
    desc.NodeMask = 0;
    Ref<ID3D12PipelineState> pso;
    const HRESULT pso_hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso.p));
    if (FAILED(pso_hr)) std::fprintf(stderr, "CreateComputePipelineState: 0x%08lx\n", static_cast<unsigned long>(pso_hr));
    EXPECT(SUCCEEDED(pso_hr) && pso.get());

    const fs::path cache = exe_dir / "pipeline_cache.bin";
    if (fail_mode) {
        // The saver wakes every 10 s; one wake is enough for the failed write and its single log line.
        std::this_thread::sleep_for(std::chrono::seconds(12));
        EXPECT(!fs::exists(cache, ec));
        return 0;
    }
    bool written = false;
    for (int i = 0; i < 200 && !written; ++i) {
        ec.clear();
        const auto size = fs::file_size(cache, ec);
        if (!ec && size >= 32) written = true;
        else std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    EXPECT(written);
    std::ifstream in(cache, std::ios::binary);
    std::uint32_t header[2] = {};
    in.read(reinterpret_cast<char*>(header), sizeof(header));
    EXPECT(in.gcount() == static_cast<std::streamsize>(sizeof(header)));
    EXPECT(header[0] == 32);  // VkPipelineCacheHeaderVersionOne::headerSize
    EXPECT(header[1] == 1);   // VK_PIPELINE_CACHE_HEADER_VERSION_ONE
    EXPECT(!fs::exists(exe_dir / "pipeline_cache.bin.partial.4294967295", ec));
    EXPECT(fs::is_directory(exe_dir / "pipeline_cache.bin.partial.77", ec));
    return 0;
}

int run_child(const fs::path& child_dir, const char* mode, const fs::path& log_file) {
    std::error_code ec;
    fs::create_directories(child_dir, ec);
    const fs::path child = child_dir / "pipeline_cache_saver_child.exe";
    fs::copy_file(module_path(), child, fs::copy_options::overwrite_existing, ec);
    if (ec) return -1;
    std::wstring command = L"\"" + child.wstring() + L"\" --child ";
    for (const char* p = mode; *p; ++p) command.push_back(static_cast<wchar_t>(*p));
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    const HANDLE log = CreateFileW(log_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) return -1;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = log;
    startup.hStdError = log;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    const BOOL ok = CreateProcessW(child.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                   child_dir.c_str(), &startup, &process);
    CloseHandle(log);
    if (!ok) return -1;
    WaitForSingleObject(process.hProcess, 120000);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--child") == 0) return child_main(argv[2]);
    const auto root = fs::temp_directory_path() / ("recity_pipeline_cache_saver_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    const int ok_rc = run_child(root / "success", "success", root / "success.log");
    if (ok_rc == 77) {
        fs::remove_all(root, ec);
        return 77;
    }
    if (ok_rc != 0) {
        std::fprintf(stderr, "success child exit %d:\n%s\n", ok_rc, read_text(root / "success.log").c_str());
        return 1;
    }
    const int fail_rc = run_child(root / "writefail", "writefail", root / "fail.log");
    if (fail_rc != 0) {
        std::fprintf(stderr, "write-failure child exit %d:\n%s\n", fail_rc, read_text(root / "fail.log").c_str());
        return 1;
    }
    const std::string log = read_text(root / "fail.log");
    const std::string message = "could not write pipeline_cache.bin";
    std::size_t count = 0, pos = 0;
    while ((pos = log.find(message, pos)) != std::string::npos) {
        ++count;
        pos += message.size();
    }
    if (count != 1) {
        std::fprintf(stderr, "write failure logged %zu times:\n%s\n", count, log.c_str());
        return 1;
    }
    fs::remove_all(root, ec);
    std::fprintf(stderr, "ok\n");
    return 0;
}
