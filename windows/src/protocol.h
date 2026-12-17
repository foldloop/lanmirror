#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

namespace lanmirror {

inline constexpr uint16_t kDefaultPort = 27183;
inline constexpr uint32_t kFrameHeaderBytes = 16;
inline constexpr uint32_t kMaxPayloadBytes = 4u * 1024u * 1024u; // 4 MiB

enum class MsgType : uint8_t {
    Hello = 0x01,
    HelloOk = 0x02,
    Error = 0x03,
    VideoConfig = 0x10,
    VideoFrame = 0x11,
    AudioFrame = 0x12,
    Control = 0x20,
    SetProfile = 0x21,
    RequestKeyframe = 0x22,
    Ping = 0x30,
    Pong = 0x31,
};

inline constexpr uint8_t kFrameFlagKeyframe = 0x01;

struct FrameHeader {
    uint8_t type = 0;
    uint8_t flags = 0;
    uint16_t reserved = 0;
    uint32_t payload_len = 0;
    uint64_t timestamp_us = 0;
};

inline void WriteU16BE(uint8_t* dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[1] = static_cast<uint8_t>(v & 0xFF);
}

inline void WriteU32BE(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[3] = static_cast<uint8_t>(v & 0xFF);
}

inline void WriteU64BE(uint8_t* dst, uint64_t v) {
    dst[0] = static_cast<uint8_t>((v >> 56) & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 48) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 40) & 0xFF);
    dst[3] = static_cast<uint8_t>((v >> 32) & 0xFF);
    dst[4] = static_cast<uint8_t>((v >> 24) & 0xFF);
    dst[5] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[6] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[7] = static_cast<uint8_t>(v & 0xFF);
}

inline uint16_t ReadU16BE(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

inline uint32_t ReadU32BE(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

inline uint64_t ReadU64BE(const uint8_t* src) {
    return (static_cast<uint64_t>(src[0]) << 56) |
           (static_cast<uint64_t>(src[1]) << 48) |
           (static_cast<uint64_t>(src[2]) << 40) |
           (static_cast<uint64_t>(src[3]) << 32) |
           (static_cast<uint64_t>(src[4]) << 24) |
           (static_cast<uint64_t>(src[5]) << 16) |
           (static_cast<uint64_t>(src[6]) << 8) |
           static_cast<uint64_t>(src[7]);
}

inline void EncodeFrameHeader(const FrameHeader& hdr, uint8_t out[kFrameHeaderBytes]) {
    out[0] = hdr.type;
    out[1] = hdr.flags;
    WriteU16BE(out + 2, hdr.reserved);
    WriteU32BE(out + 4, hdr.payload_len);
    WriteU64BE(out + 8, hdr.timestamp_us);
}

inline FrameHeader DecodeFrameHeader(const uint8_t in[kFrameHeaderBytes]) {
    FrameHeader hdr;
    hdr.type = in[0];
    hdr.flags = in[1];
    hdr.reserved = ReadU16BE(in + 2);
    hdr.payload_len = ReadU32BE(in + 4);
    hdr.timestamp_us = ReadU64BE(in + 8);
    return hdr;
}

inline std::string JsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

namespace detail {

inline void AppendUtf8(uint32_t cp, std::string& out) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

inline void SkipWs(std::string_view s, size_t& pos) {
    while (pos < s.size()) {
        char c = s[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++pos;
        } else {
            break;
        }
    }
}

inline bool ParseHex4(std::string_view s, size_t pos, uint32_t& out) {
    if (pos + 4 > s.size()) return false;
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        char c = s[pos + i];
        val <<= 4;
        if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
        else return false;
    }
    out = val;
    return true;
}

inline bool ParseJsonString(std::string_view s, size_t& pos, std::string& out) {
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') return true;
        if (c == '\\') {
            if (pos >= s.size()) return false;
            char e = s[pos++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(s, pos, cp)) return false;
                    pos += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= s.size() &&
                        s[pos] == '\\' && s[pos + 1] == 'u') {
                        uint32_t low = 0;
                        if (ParseHex4(s, pos + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                            pos += 6;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                    }
                    AppendUtf8(cp, out);
                    break;
                }
                default:
                    out.push_back(e);
                    break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

inline bool SkipJsonValue(std::string_view s, size_t& pos) {
    SkipWs(s, pos);
    if (pos >= s.size()) return false;
    char c = s[pos];
    if (c == '"') {
        std::string tmp;
        return ParseJsonString(s, pos, tmp);
    }
    if (c == '{' || c == '[') {
        int depth = 0;
        while (pos < s.size()) {
            char ch = s[pos];
            if (ch == '"') {
                std::string tmp;
                if (!ParseJsonString(s, pos, tmp)) return false;
                continue;
            }
            if (ch == '{' || ch == '[') ++depth;
            else if (ch == '}' || ch == ']') {
                --depth;
                ++pos;
                if (depth == 0) return true;
                continue;
            }
            ++pos;
        }
        return false;
    }
    while (pos < s.size()) {
        char ch = s[pos];
        if (ch == ',' || ch == '}' || ch == ']' ||
            ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            return true;
        }
        ++pos;
    }
    return true;
}

template <typename Fn>
inline bool VisitTopLevelJsonObject(std::string_view json, Fn&& on_kv) {
    size_t pos = 0;
    SkipWs(json, pos);
    if (pos >= json.size() || json[pos] != '{') return false;
    ++pos;
    SkipWs(json, pos);
    if (pos < json.size() && json[pos] == '}') return true;

    std::string k;
    while (pos < json.size()) {
        SkipWs(json, pos);
        if (!ParseJsonString(json, pos, k)) return false;
        SkipWs(json, pos);
        if (pos >= json.size() || json[pos] != ':') return false;
        ++pos;
        SkipWs(json, pos);
        size_t val_start = pos;
        if (!SkipJsonValue(json, pos)) return false;
        std::string_view raw_val = json.substr(val_start, pos - val_start);
        if (!on_kv(k, raw_val)) return true; // matched and handled
        SkipWs(json, pos);
        if (pos < json.size() && json[pos] == ',') {
            ++pos;
            continue;
        }
        if (pos < json.size() && json[pos] == '}') return true;
        return false;
    }
    return false;
}

} // namespace detail

inline bool JsonGetString(std::string_view json, std::string_view key, std::string& out) {
    bool found = false;
    detail::VisitTopLevelJsonObject(json, [&](std::string_view k, std::string_view raw_val) {
        if (k == key && !raw_val.empty() && raw_val.front() == '"') {
            size_t p = 0;
            if (detail::ParseJsonString(raw_val, p, out)) {
                found = true;
                return false;
            }
        }
        return true;
    });
    return found;
}

inline bool JsonGetInt(std::string_view json, std::string_view key, int& out) {
    bool found = false;
    detail::VisitTopLevelJsonObject(json, [&](std::string_view k, std::string_view raw_val) {
        if (k == key && !raw_val.empty() && raw_val.front() != '"') {
            std::string tmp(raw_val);
            char* endp = nullptr;
            long val = std::strtol(tmp.c_str(), &endp, 10);
            if (endp != tmp.c_str() && *endp == '\0') {
                out = static_cast<int>(val);
                found = true;
                return false;
            }
        }
        return true;
    });
    return found;
}

inline bool JsonGetBool(std::string_view json, std::string_view key, bool& out) {
    bool found = false;
    detail::VisitTopLevelJsonObject(json, [&](std::string_view k, std::string_view raw_val) {
        if (k == key) {
            if (raw_val == "true") {
                out = true;
                found = true;
                return false;
            }
            if (raw_val == "false") {
                out = false;
                found = true;
                return false;
            }
        }
        return true;
    });
    return found;
}

struct HelloInfo {
    std::string device;
    int width = 0;
    int height = 0;
    std::string codec;
    std::string profile;
    bool audio = false;
    std::string token;
};

#ifdef _WIN32

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(std::nullptr_t) {}
    ComPtr(const ComPtr& other) : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }
    ~ComPtr() { Reset(); }

    ComPtr& operator=(std::nullptr_t) {
        Reset();
        return *this;
    }
    ComPtr& operator=(const ComPtr& other) {
        if (this != std::addressof(other)) {
            if (other.ptr_) other.ptr_->AddRef();
            Reset();
            ptr_ = other.ptr_;
        }
        return *this;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != std::addressof(other)) {
            Reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    T* Get() const { return ptr_; }
    T** GetAddressOf() {
        Reset();
        return &ptr_;
    }
    T** operator&() { return GetAddressOf(); }
    T* operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }

    void Attach(T* p) {
        Reset();
        ptr_ = p;
    }
    T* Detach() {
        T* p = ptr_;
        ptr_ = nullptr;
        return p;
    }
    void Reset() {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_ = nullptr;
};

inline std::string Utf16ToUtf8(const wchar_t* wstr, int len = -1) {
    if (!wstr || len == 0) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, len, &out[0], needed, nullptr, nullptr);
    if (len == -1 && !out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

inline std::wstring Utf8ToUtf16(std::string_view str) {
    if (str.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), &out[0], needed);
    return out;
}

#endif // _WIN32

} // namespace lanmirror
