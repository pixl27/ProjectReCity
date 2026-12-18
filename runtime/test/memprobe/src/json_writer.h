#pragma once

// Écriture JSON minimale (sortie des enfants, rapport du parent). Sans Windows ni Vulkan.
// Les entiers sont écrits exacts sur 64 bits, comme report_json.h les relit.

#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace recity::memprobe {

class JsonWriter {
public:
    JsonWriter& begin_object() { open('{'); return *this; }
    JsonWriter& end_object() { close('}'); return *this; }
    JsonWriter& begin_array() { open('['); return *this; }
    JsonWriter& end_array() { close(']'); return *this; }

    JsonWriter& key(std::string_view k) {
        separator();
        string(k);
        out_ += ':';
        after_key_ = true;
        return *this;
    }

    JsonWriter& value(std::string_view s) { separator(); string(s); return *this; }
    JsonWriter& value(const char* s) { return value(std::string_view(s)); }
    JsonWriter& value(const std::string& s) { return value(std::string_view(s)); }
    JsonWriter& value(bool b) { separator(); out_ += b ? "true" : "false"; return *this; }
    JsonWriter& value(double d) {
        separator();
        if (!std::isfinite(d)) { out_ += "null"; return *this; }
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%.17g", d);
        out_ += buf;
        return *this;
    }
    template <std::integral T>
        requires(!std::same_as<T, bool>)
    JsonWriter& value(T v) {
        separator();
        if constexpr (std::is_signed_v<T>) out_ += std::to_string(static_cast<long long>(v));
        else out_ += std::to_string(static_cast<unsigned long long>(v));
        return *this;
    }
    JsonWriter& null() { separator(); out_ += "null"; return *this; }
    // Un fragment JSON déjà valide (par exemple l'objet `values` d'un enfant, recopié tel quel).
    JsonWriter& raw(std::string_view json) { separator(); out_ += json; return *this; }

    template <class T>
    JsonWriter& field(std::string_view k, const T& v) { key(k); return value(v); }

    const std::string& str() const noexcept { return out_; }

private:
    void separator() {
        if (after_key_) { after_key_ = false; return; }
        if (!first_.empty()) {
            if (!first_.back()) out_ += ',';
            first_.back() = false;
        }
    }
    void open(char c) {
        separator();
        out_ += c;
        first_.push_back(true);
    }
    void close(char c) {
        out_ += c;
        if (!first_.empty()) first_.pop_back();
    }
    void string(std::string_view s) {
        out_ += '"';
        for (const char ch : s) {
            const auto c = static_cast<unsigned char>(ch);
            switch (c) {
            case '"': out_ += "\\\""; break;
            case '\\': out_ += "\\\\"; break;
            case '\n': out_ += "\\n"; break;
            case '\r': out_ += "\\r"; break;
            case '\t': out_ += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out_ += buf;
                } else {
                    out_ += ch;
                }
            }
        }
        out_ += '"';
    }

    std::string out_;
    std::vector<bool> first_;
    bool after_key_ = false;
};

}  // namespace recity::memprobe
