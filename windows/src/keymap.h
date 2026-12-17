#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

namespace lanmirror {

inline constexpr int kMaxTouchIds = 10; // Touch IDs 0..9 per protocol v0.2
inline constexpr int kMouseStrokeId = 0;
inline constexpr int kJoystickStrokeId = 1;
inline constexpr int kFirstKeyStrokeId = 2;
inline constexpr int kMaxKeyStrokeId = 9;

struct KeyBinding {
    UINT vk = 0;
    int id = 0;
    double x = 0.0;
    double y = 0.0;
    bool pressed = false;
};

struct GameKeyConfig {
    double joy_cx = 0.18;
    double joy_cy = 0.72;
    double joy_radius = 0.12;
    std::vector<KeyBinding> keys;
};

namespace detail {

inline std::string_view TrimAscii(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

inline std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

inline bool ParseFiniteDouble(std::string_view sv, double& out) {
    sv = TrimAscii(sv);
    if (sv.empty()) return false;
    std::string tmp(sv);
    char* endp = nullptr;
    double val = std::strtod(tmp.c_str(), &endp);
    if (endp == tmp.c_str() || *endp != '\0' || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

inline bool ParseCoordPair(std::string_view sv, double& x_out, double& y_out) {
    size_t comma = sv.find(',');
    if (comma == std::string_view::npos) return false;
    double x = 0.0;
    double y = 0.0;
    if (!ParseFiniteDouble(sv.substr(0, comma), x)) return false;
    if (!ParseFiniteDouble(sv.substr(comma + 1), y)) return false;
    x_out = std::clamp(x, 0.0, 1.0);
    y_out = std::clamp(y, 0.0, 1.0);
    return true;
}

inline std::string ReadFileUtf8Capped(const std::wstring& path, bool& ok_out) {
    ok_out = false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return {};
    }

    constexpr DWORD kMaxIniBytes = 256u * 1024u;
    std::string content;
    char buf[4096];
    DWORD bytes_read = 0;
    while (content.size() < kMaxIniBytes &&
           ReadFile(h, buf, sizeof(buf), &bytes_read, nullptr) &&
           bytes_read > 0) {
        size_t take = std::min<size_t>(bytes_read, kMaxIniBytes - content.size());
        content.append(buf, take);
    }
    CloseHandle(h);

    // Strip optional UTF-8 BOM.
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    ok_out = true;
    return content;
}

} // namespace detail

inline UINT ParseKeyName(std::string_view name) {
    std::string lower = detail::ToLowerAscii(detail::TrimAscii(name));
    if (lower.empty()) return 0;

    if (lower.size() == 1) {
        unsigned char c = static_cast<unsigned char>(lower[0]);
        if (c >= 'a' && c <= 'z') {
            if (c == 'w' || c == 'a' || c == 's' || c == 'd') {
                return 0; // Reserved for virtual joystick
            }
            return static_cast<UINT>(std::toupper(c));
        }
        if (c >= '0' && c <= '9') {
            return static_cast<UINT>(c);
        }
        switch (c) {
            case '-': return VK_OEM_MINUS;
            case '=': return VK_OEM_PLUS;
            case '[': return VK_OEM_4;
            case ']': return VK_OEM_6;
            case ',': return VK_OEM_COMMA;
            case '.': return VK_OEM_PERIOD;
            case '/': return VK_OEM_2;
            case '\\': return VK_OEM_5;
            case '`': return VK_OEM_3;
            case '\'': return VK_OEM_7;
            default: return 0;
        }
    }

    if (lower == "space" || lower == "spacebar") return VK_SPACE;
    if (lower == "shift" || lower == "lshift" || lower == "rshift") return VK_SHIFT;
    if (lower == "ctrl" || lower == "control" || lower == "lctrl" || lower == "rctrl") return VK_CONTROL;
    if (lower == "tab") return VK_TAB;
    if (lower == "enter" || lower == "return") return VK_RETURN;
    if (lower == "backspace" || lower == "back") return VK_BACK;
    if (lower == "up") return VK_UP;
    if (lower == "down") return VK_DOWN;
    if (lower == "left") return VK_LEFT;
    if (lower == "right") return VK_RIGHT;
    if (lower == "insert" || lower == "ins") return VK_INSERT;
    if (lower == "delete" || lower == "del") return VK_DELETE;
    if (lower == "home") return VK_HOME;
    if (lower == "end") return VK_END;
    if (lower == "pageup" || lower == "pgup") return VK_PRIOR;
    if (lower == "pagedown" || lower == "pgdn") return VK_NEXT;
    if (lower == "capslock" || lower == "caps") return VK_CAPITAL;
    if (lower == "comma") return VK_OEM_COMMA;
    if (lower == "period") return VK_OEM_PERIOD;
    if (lower == "semicolon") return VK_OEM_1;
    if (lower == "slash") return VK_OEM_2;
    if (lower == "backslash") return VK_OEM_5;
    if (lower == "grave") return VK_OEM_3;
    if (lower == "quote") return VK_OEM_7;
    if (lower == "minus") return VK_OEM_MINUS;
    if (lower == "plus" || lower == "equals") return VK_OEM_PLUS;

    if (lower[0] == 'f' && lower.size() >= 2 && lower.size() <= 3) {
        int fn = 0;
        for (size_t i = 1; i < lower.size(); ++i) {
            if (lower[i] < '0' || lower[i] > '9') {
                fn = 0;
                break;
            }
            fn = fn * 10 + (lower[i] - '0');
        }
        // F9 (game mode) and F11 (fullscreen) are reserved.
        if (fn >= 1 && fn <= 12 && fn != 9 && fn != 11) {
            return static_cast<UINT>(VK_F1 + (fn - 1));
        }
    }

    return 0;
}

inline std::vector<KeyBinding> MakeDefaultKeyBindings() {
    return {
        {VK_SPACE, 2, 0.85, 0.78, false},
        {'J',      3, 0.78, 0.68, false},
        {'K',      4, 0.88, 0.62, false},
        {'L',      5, 0.93, 0.74, false},
        {'U',      6, 0.72, 0.55, false},
        {'I',      7, 0.82, 0.48, false},
    };
}

inline GameKeyConfig MakeDefaultGameKeyConfig() {
    GameKeyConfig cfg;
    cfg.joy_cx = 0.18;
    cfg.joy_cy = 0.72;
    cfg.joy_radius = 0.12;
    cfg.keys = MakeDefaultKeyBindings();
    return cfg;
}

inline GameKeyConfig LoadGameKeyConfig(const std::wstring& path) {
    GameKeyConfig cfg = MakeDefaultGameKeyConfig();

    bool opened = false;
    std::string content = detail::ReadFileUtf8Capped(path, opened);
    if (!opened) {
        return cfg;
    }

    enum class Section { None, Joystick, Keys, Other };
    Section section = Section::None;
    bool saw_keys_section = false;
    std::vector<KeyBinding> parsed_keys;
    int next_id = kFirstKeyStrokeId;

    size_t pos = 0;
    while (pos < content.size()) {
        size_t eol = content.find('\n', pos);
        std::string_view line;
        if (eol == std::string::npos) {
            line = std::string_view(content).substr(pos);
            pos = content.size();
        } else {
            line = std::string_view(content).substr(pos, eol - pos);
            pos = eol + 1;
        }

        // Strip inline or full-line comments starting with ';' or '#'.
        size_t comment_pos = line.find_first_of(";#");
        if (comment_pos != std::string_view::npos) {
            line = line.substr(0, comment_pos);
        }
        line = detail::TrimAscii(line);
        if (line.empty()) continue;

        if (line.front() == '[') {
            if (line.back() != ']' || line.size() < 3) {
                continue; // Malformed section header
            }
            std::string sec = detail::ToLowerAscii(detail::TrimAscii(line.substr(1, line.size() - 2)));
            if (sec == "joystick") {
                section = Section::Joystick;
            } else if (sec == "keys") {
                section = Section::Keys;
                saw_keys_section = true;
            } else {
                section = Section::Other;
            }
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue; // Bad line without '='
        }

        std::string_view k_raw = detail::TrimAscii(line.substr(0, eq));
        std::string_view v_raw = detail::TrimAscii(line.substr(eq + 1));
        if (k_raw.empty() || v_raw.empty()) {
            continue;
        }

        if (section == Section::Joystick) {
            std::string k = detail::ToLowerAscii(k_raw);
            if (k == "center") {
                double cx = 0.0, cy = 0.0;
                if (detail::ParseCoordPair(v_raw, cx, cy)) {
                    cfg.joy_cx = cx;
                    cfg.joy_cy = cy;
                }
            } else if (k == "centerx") {
                double cx = 0.0;
                if (detail::ParseFiniteDouble(v_raw, cx)) {
                    cfg.joy_cx = std::clamp(cx, 0.0, 1.0);
                }
            } else if (k == "centery") {
                double cy = 0.0;
                if (detail::ParseFiniteDouble(v_raw, cy)) {
                    cfg.joy_cy = std::clamp(cy, 0.0, 1.0);
                }
            } else if (k == "radius") {
                double r = 0.0;
                if (detail::ParseFiniteDouble(v_raw, r) && r > 0.0) {
                    cfg.joy_radius = std::clamp(r, 0.01, 1.0);
                }
            }
        } else if (section == Section::Keys) {
            UINT vk = ParseKeyName(k_raw);
            if (vk == 0) {
                continue; // Unknown or reserved key
            }
            double x = 0.0, y = 0.0;
            if (!detail::ParseCoordPair(v_raw, x, y)) {
                continue; // Bad coordinates
            }
            bool duplicate = false;
            for (const auto& existing : parsed_keys) {
                if (existing.vk == vk) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            if (next_id > kMaxKeyStrokeId) {
                continue; // Exceeds max touch id (9); ignore extra keys
            }
            parsed_keys.push_back(KeyBinding{vk, next_id++, x, y, false});
        }
    }

    if (saw_keys_section) {
        cfg.keys = std::move(parsed_keys);
    }
    return cfg;
}

inline bool WriteDefaultGameKeyConfigIfMissing(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }

    static constexpr char kDefaultIniUtf8[] =
        "\xEF\xBB\xBF"
        "; LanMirror 游戏模式键鼠映射配置\r\n"
        "; 修改本文件后需重启 lanmirror.exe 生效，格式错误的行将被自动忽略。\r\n"
        "; 坐标为 0.0 ~ 1.0 归一化屏幕坐标（左上角 0,0，右下角 1,1）。\r\n"
        ";\r\n"
        "; 触控 id 分配规则（协议上限 id 0..9）：\r\n"
        ";   id 0     : 鼠标左键拖拽视角（与键盘并行）\r\n"
        ";   id 1     : WASD 虚拟摇杆（支持斜向组合）\r\n"
        ";   id 2..9  : [Keys] 下按顺序为每个映射键分配独立 id，最多支持 8 个键（上限 id 9）；\r\n"
        ";              超出 8 个的多余映射键将被忽略。\r\n"
        "; 保留键：W/A/S/D（摇杆）、F9（开关游戏模式）、F11（全屏）、Esc（退出游戏模式/全屏）不可映射。\r\n"
        "\r\n"
        "[Joystick]\r\n"
        "; 虚拟摇杆中心坐标 x,y 与拖拽半径（默认适配常见横屏游戏左下角摇杆）\r\n"
        "Center=0.18,0.72\r\n"
        "Radius=0.12\r\n"
        "\r\n"
        "[Keys]\r\n"
        "; 格式：键名=x,y（支持 A-Z, 0-9, Space, Shift, Ctrl, Tab, Enter, Up/Down/Left/Right 等）\r\n"
        "Space=0.85,0.78\r\n"
        "J=0.78,0.68\r\n"
        "K=0.88,0.62\r\n"
        "L=0.93,0.74\r\n"
        "U=0.72,0.55\r\n"
        "I=0.82,0.48\r\n";

    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD bytes_to_write = static_cast<DWORD>(sizeof(kDefaultIniUtf8) - 1);
    DWORD written = 0;
    BOOL ok = WriteFile(h, kDefaultIniUtf8, bytes_to_write, &written, nullptr);
    CloseHandle(h);
    return ok != FALSE && written == bytes_to_write;
}

} // namespace lanmirror
