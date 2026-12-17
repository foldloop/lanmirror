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
#include <cstdio>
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
inline constexpr int kMaxKeyBindings = kMaxKeyStrokeId - kFirstKeyStrokeId + 1; // 8 keys (ids 2..9)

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
    double mouse_sensitivity = 1.0;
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

inline UINT NormalizeBindVk(UINT vk) {
    switch (vk) {
        case VK_LSHIFT:
        case VK_RSHIFT:
            return VK_SHIFT;
        case VK_LCONTROL:
        case VK_RCONTROL:
            return VK_CONTROL;
        case VK_LMENU:
        case VK_RMENU:
            return VK_MENU;
        default:
            return vk;
    }
}

inline bool IsReservedBindKey(UINT vk) {
    vk = NormalizeBindVk(vk);
    return vk == 'W' || vk == 'A' || vk == 'S' || vk == 'D' ||
           vk == VK_F8 || vk == VK_F9 || vk == VK_F10 || vk == VK_F11 || vk == VK_ESCAPE;
}

inline std::string FormatKeyName(UINT vk) {
    vk = NormalizeBindVk(vk);
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= '0' && vk <= '9') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F12) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return "Num" + std::to_string(vk - VK_NUMPAD0);
    }

    switch (vk) {
        case VK_SPACE:      return "Space";
        case VK_SHIFT:      return "Shift";
        case VK_CONTROL:    return "Ctrl";
        case VK_MENU:       return "Alt";
        case VK_TAB:        return "Tab";
        case VK_RETURN:     return "Enter";
        case VK_BACK:       return "Backspace";
        case VK_ESCAPE:     return "Esc";
        case VK_UP:         return "Up";
        case VK_DOWN:       return "Down";
        case VK_LEFT:       return "Left";
        case VK_RIGHT:      return "Right";
        case VK_INSERT:     return "Insert";
        case VK_DELETE:     return "Delete";
        case VK_HOME:       return "Home";
        case VK_END:        return "End";
        case VK_PRIOR:      return "PageUp";
        case VK_NEXT:       return "PageDown";
        case VK_CAPITAL:    return "CapsLock";
        case VK_SCROLL:     return "Scroll";
        case VK_PAUSE:      return "Pause";
        case VK_XBUTTON1:   return "XButton1";
        case VK_XBUTTON2:   return "XButton2";
        case VK_MULTIPLY:   return "NumMul";
        case VK_ADD:        return "NumAdd";
        case VK_SUBTRACT:   return "NumSub";
        case VK_DECIMAL:    return "NumDot";
        case VK_DIVIDE:     return "NumDiv";
        case VK_OEM_MINUS:  return "-";
        case VK_OEM_PLUS:   return "Equals";
        case VK_OEM_4:      return "[";
        case VK_OEM_6:      return "]";
        case VK_OEM_COMMA:  return ",";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_2:      return "/";
        case VK_OEM_5:      return "\\";
        case VK_OEM_3:      return "`";
        case VK_OEM_7:      return "'";
        case VK_OEM_1:      return "Semicolon";
        case VK_OEM_8:      return "Oem8";
        case VK_OEM_102:    return "Oem102";
        default:            return {};
    }
}

inline std::string FormatKeyLabel(UINT vk) {
    vk = NormalizeBindVk(vk);
    switch (vk) {
        case VK_OEM_PLUS:  return "=";
        case VK_OEM_1:     return ";";
        case VK_BACK:      return "Bksp";
        case VK_INSERT:    return "Ins";
        case VK_DELETE:    return "Del";
        case VK_PRIOR:     return "PgUp";
        case VK_NEXT:      return "PgDn";
        case VK_CAPITAL:   return "Caps";
        case VK_XBUTTON1:  return "XBtn1";
        case VK_XBUTTON2:  return "XBtn2";
        default:           return FormatKeyName(vk);
    }
}

inline bool IsBindableVk(UINT vk) {
    vk = NormalizeBindVk(vk);
    if (IsReservedBindKey(vk)) return false;
    return !FormatKeyName(vk).empty();
}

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
            case ';': return VK_OEM_1;
            default: return 0;
        }
    }

    if (lower == "space" || lower == "spacebar") return VK_SPACE;
    if (lower == "shift" || lower == "lshift" || lower == "rshift") return VK_SHIFT;
    if (lower == "ctrl" || lower == "control" || lower == "lctrl" || lower == "rctrl") return VK_CONTROL;
    if (lower == "alt" || lower == "lalt" || lower == "ralt" || lower == "menu") return VK_MENU;
    if (lower == "tab") return VK_TAB;
    if (lower == "enter" || lower == "return") return VK_RETURN;
    if (lower == "backspace" || lower == "back" || lower == "bksp") return VK_BACK;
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
    if (lower == "scroll" || lower == "scrolllock") return VK_SCROLL;
    if (lower == "pause") return VK_PAUSE;
    if (lower == "xbutton1" || lower == "xbtn1" || lower == "x1" || lower == "mouse4" || lower == "mb4") return VK_XBUTTON1;
    if (lower == "xbutton2" || lower == "xbtn2" || lower == "x2" || lower == "mouse5" || lower == "mb5") return VK_XBUTTON2;
    if (lower == "comma") return VK_OEM_COMMA;
    if (lower == "period") return VK_OEM_PERIOD;
    if (lower == "semicolon") return VK_OEM_1;
    if (lower == "slash") return VK_OEM_2;
    if (lower == "backslash") return VK_OEM_5;
    if (lower == "grave") return VK_OEM_3;
    if (lower == "quote") return VK_OEM_7;
    if (lower == "minus") return VK_OEM_MINUS;
    if (lower == "plus" || lower == "equals") return VK_OEM_PLUS;
    if (lower == "oem8") return VK_OEM_8;
    if (lower == "oem102") return VK_OEM_102;
    if (lower == "nummul") return VK_MULTIPLY;
    if (lower == "numadd") return VK_ADD;
    if (lower == "numsub") return VK_SUBTRACT;
    if (lower == "numdot") return VK_DECIMAL;
    if (lower == "numdiv") return VK_DIVIDE;

    if ((lower.rfind("num", 0) == 0 && lower.size() == 4) ||
        (lower.rfind("numpad", 0) == 0 && lower.size() == 7)) {
        char d = lower.back();
        if (d >= '0' && d <= '9') {
            return static_cast<UINT>(VK_NUMPAD0 + (d - '0'));
        }
    }

    if (lower[0] == 'f' && lower.size() >= 2 && lower.size() <= 3) {
        int fn = 0;
        for (size_t i = 1; i < lower.size(); ++i) {
            if (lower[i] < '0' || lower[i] > '9') {
                fn = 0;
                break;
            }
            fn = fn * 10 + (lower[i] - '0');
        }
        // F8 (pointer lock), F9 (game mode), F10 (key editor), and F11 (fullscreen) are reserved.
        if (fn >= 1 && fn <= 12 && fn != 8 && fn != 9 && fn != 10 && fn != 11) {
            return static_cast<UINT>(VK_F1 + (fn - 1));
        }
    }

    return 0;
}

inline void ReassignKeyIds(GameKeyConfig& cfg) {
    if (static_cast<int>(cfg.keys.size()) > kMaxKeyBindings) {
        cfg.keys.resize(static_cast<size_t>(kMaxKeyBindings));
    }
    for (size_t i = 0; i < cfg.keys.size(); ++i) {
        cfg.keys[i].id = kFirstKeyStrokeId + static_cast<int>(i);
    }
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
    cfg.mouse_sensitivity = 1.0;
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

    enum class Section { None, Joystick, Mouse, Keys, Other };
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
            } else if (sec == "mouse") {
                section = Section::Mouse;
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

        if (section != Section::Keys && detail::ToLowerAscii(k_raw) == "mousesensitivity") {
            double sens = 0.0;
            if (detail::ParseFiniteDouble(v_raw, sens) && sens > 0.0) {
                cfg.mouse_sensitivity = std::clamp(sens, 0.1, 5.0);
            }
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

inline bool SaveGameKeyConfig(const std::wstring& path, const GameKeyConfig& cfg) {
    std::string out;
    out.reserve(1024);
    out += "\xEF\xBB\xBF";
    out += "; LanMirror 游戏模式键鼠映射配置（默认示例，按 F10 可视化自定义并实时生效）\r\n";
    out += "; 手动修改本文件后需重启 lanmirror.exe 生效，格式错误的行将被自动忽略。\r\n";
    out += "; 坐标为 0.0 ~ 1.0 归一化屏幕坐标（左上角 0,0，右下角 1,1）。\r\n";
    out += ";\r\n";
    out += "; 触控 id 分配规则（协议上限 id 0..9）：\r\n";
    out += ";   id 0     : 鼠标左键拖拽视角 / 视角锁定滑动（与键盘并行）\r\n";
    out += ";   id 1     : WASD 虚拟摇杆（支持斜向组合）\r\n";
    out += ";   id 2..9  : [Keys] 下按顺序为每个映射键分配独立 id，最多支持 8 个键（上限 id 9）；\r\n";
    out += ";              超出 8 个的多余映射键将被忽略。\r\n";
    out += "; 保留键：W/A/S/D（摇杆）、F8（视角锁定）、F9（开关游戏模式）、F10（按键编辑）、F11（全屏）、Esc 不可映射。\r\n";
    out += "\r\n";
    out += "[Mouse]\r\n";
    out += "; 视角锁定鼠标灵敏度（默认 1.00，范围 0.10 ~ 5.00；F10 编辑模式 Ctrl+滚轮 可调）\r\n";

    char line_buf[128];
    double sens = std::clamp(cfg.mouse_sensitivity, 0.1, 5.0);
    std::snprintf(line_buf, sizeof(line_buf), "MouseSensitivity=%.2f\r\n", sens);
    out += line_buf;

    out += "\r\n[Joystick]\r\n";
    out += "; 虚拟摇杆中心坐标 x,y 与拖拽半径（默认适配常见横屏游戏左下角摇杆）\r\n";

    double cx = std::clamp(cfg.joy_cx, 0.0, 1.0);
    double cy = std::clamp(cfg.joy_cy, 0.0, 1.0);
    double rad = std::clamp(cfg.joy_radius, 0.01, 1.0);
    std::snprintf(line_buf, sizeof(line_buf), "Center=%.4f,%.4f\r\n", cx, cy);
    out += line_buf;
    std::snprintf(line_buf, sizeof(line_buf), "Radius=%.4f\r\n", rad);
    out += line_buf;

    out += "\r\n[Keys]\r\n";
    out += "; 格式：键名=x,y（支持字母、数字、符号、Space/Shift/Ctrl/Alt、XButton1/XButton2 等）\r\n";

    int count = 0;
    for (const auto& kb : cfg.keys) {
        if (count >= kMaxKeyBindings) break;
        if (!IsBindableVk(kb.vk)) continue;
        std::string key_name = FormatKeyName(kb.vk);
        if (key_name.empty()) continue;
        double kx = std::clamp(kb.x, 0.0, 1.0);
        double ky = std::clamp(kb.y, 0.0, 1.0);
        std::snprintf(line_buf, sizeof(line_buf), "%s=%.4f,%.4f\r\n", key_name.c_str(), kx, ky);
        out += line_buf;
        ++count;
    }

    auto write_to = [&](const std::wstring& target_path) -> bool {
        HANDLE h = CreateFileW(target_path.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        DWORD bytes_to_write = static_cast<DWORD>(out.size());
        DWORD written = 0;
        BOOL ok = WriteFile(h, out.data(), bytes_to_write, &written, nullptr);
        CloseHandle(h);
        return ok != FALSE && written == bytes_to_write;
    };

    std::wstring tmp_path = path + L".tmp";
    if (write_to(tmp_path)) {
        if (MoveFileExW(tmp_path.c_str(), path.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
        DeleteFileW(tmp_path.c_str());
    }
    return write_to(path);
}

inline bool WriteDefaultGameKeyConfigIfMissing(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    return SaveGameKeyConfig(path, MakeDefaultGameKeyConfig());
}

} // namespace lanmirror
