// Read the compact stage/digest/size/module index generated beside the translated SPIR-V.
#pragma once

#include <windows.h>
#include <bcrypt.h>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace rt::d3d12 {

class OfflineShaderLookup {
    using Path = std::filesystem::path;
    static constexpr HRESULT missing = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    struct Entry { size_t bytes; Path module; };
    std::map<std::pair<std::string, std::string>, Entry> entries_;
    Path index_;
    std::once_flag once_;
    HRESULT status_ = E_FAIL;

    static Path utf8_path(const std::string& text) {
        return Path(std::u8string(text.begin(), text.end()));
    }

    HRESULT locate() {
        std::wstring override_path(32768, L'\0');
        DWORD count = GetEnvironmentVariableW(L"RECITY_SHADER_INDEX", override_path.data(),
                                              static_cast<DWORD>(override_path.size()));
        if (count >= override_path.size()) return E_INVALIDARG;
        if (count) {
            override_path.resize(count);
            index_ = std::filesystem::absolute(override_path);
            return S_OK;
        }
        std::wstring exe(32768, L'\0');
        DWORD n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (!n || n >= exe.size()) return E_FAIL;
        exe.resize(n);
        Path dir = Path(exe).parent_path();
        Path sidecar = dir / L"shader_path.txt";
        if (std::filesystem::exists(sidecar)) {
            std::ifstream config(sidecar);
            std::string line;
            if (!std::getline(config, line) || line.empty()) return E_INVALIDARG;
            dir /= utf8_path(line);
        } else {
            dir /= L"shaders";
        }
        index_ = dir / L"lookup.tsv";
        return S_OK;
    }

    HRESULT load() {
        HRESULT hr = locate();
        if (FAILED(hr)) return hr;
        std::ifstream input(index_);
        if (!input) return missing;
        std::string line;
        while (std::getline(input, line)) {
            auto a = line.find('\t');
            auto b = line.find('\t', a + 1);
            auto c = line.find('\t', b + 1);
            if (a != 2 || b != a + 65 || c == std::string::npos) return E_INVALIDARG;
            std::string stage = line.substr(0, a), hash = line.substr(a + 1, 64), name = line.substr(c + 1);
            size_t size = 0;
            auto parsed = std::from_chars(line.data() + b + 1, line.data() + c, size);
            if ((stage != "vs" && stage != "ps") || hash.find_first_not_of("0123456789abcdef") != hash.npos ||
                parsed.ec != std::errc{} || parsed.ptr != line.data() + c || !size ||
                name.find_first_of("/\\:\t") != name.npos || name.find('\0') != name.npos)
                return E_INVALIDARG;
            Path module = utf8_path(name);
            if (module.extension() != L".spv") return E_INVALIDARG;
            auto [it, added] = entries_.emplace(std::make_pair(stage, hash), Entry{size, module});
            if (!added && (it->second.bytes != size || it->second.module != module))
                it->second.bytes = 0; // Conflicting translations for this key cannot be selected.
        }
        return input.bad() ? E_FAIL : S_OK;
    }

public:
    HRESULT resolve(const char* stage, const void* bytes, size_t size, std::vector<uint32_t>& words) {
        if (size > (std::numeric_limits<ULONG>::max)()) return E_INVALIDARG;
        UCHAR digest[32];
        if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                       static_cast<PUCHAR>(const_cast<void*>(bytes)), static_cast<ULONG>(size),
                       digest, sizeof(digest)) < 0) return E_FAIL;
        constexpr char hex[] = "0123456789abcdef";
        std::string hash;
        for (auto byte : digest) {
            hash.push_back(hex[byte >> 4]);
            hash.push_back(hex[byte & 15]);
        }
        try {
            std::call_once(once_, [this] { status_ = load(); });
            auto fail = [&](HRESULT hr, const char* reason) {
                std::fprintf(stderr, "[rt] d3d12 shader %s sha256=%s bytes=%zu: %s\n",
                             stage, hash.c_str(), size, reason);
                return hr;
            };
            if (FAILED(status_)) return fail(status_, "offline index unavailable or malformed");
            auto it = entries_.find({stage, hash});
            if (it == entries_.end()) return fail(missing, "unknown shader");
            if (it->second.bytes != size) return fail(E_INVALIDARG, "ambiguous key or inconsistent size");
            std::ifstream module(index_.parent_path() / it->second.module, std::ios::binary | std::ios::ate);
            if (!module) return fail(missing, "module unavailable");
            std::streamoff length = module.tellg();
            if (length < 20 || length % 4 || length > 64 * 1024 * 1024)
                return fail(E_INVALIDARG, "invalid SPIR-V module length");
            words.resize(static_cast<size_t>(length / 4));
            module.seekg(0);
            if (!module.read(reinterpret_cast<char*>(words.data()), length)) return fail(E_FAIL, "module read failed");
            return S_OK;
        } catch (const std::filesystem::filesystem_error&) {
            return E_INVALIDARG;
        }
    }
};
} // namespace rt::d3d12
