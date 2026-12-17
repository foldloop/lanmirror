#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "decoder.h"
#include "keymap.h"
#include "net.h"
#include "protocol.h"
#include "renderer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <mfapi.h>
#include <objbase.h>
#include <windows.h>

namespace lanmirror {

namespace {

constexpr UINT WM_APP_CONNECTED = WM_APP + 1;
constexpr UINT WM_APP_DISCONNECTED = WM_APP + 2;

constexpr int IDC_IP_EDIT = 1001;
constexpr int IDC_CODE_EDIT = 1002;
constexpr int IDC_CONNECT_BTN = 1003;
constexpr int IDC_STATUS_LABEL = 1004;

constexpr UINT_PTR IDT_STATS_1S = 1;
constexpr UINT_PTR IDT_MOVE_FLUSH_BASE = 10; // 10..19 for stroke ids 0..9

constexpr int kConnectClientW = 420;
constexpr int kConnectClientH = 260;

inline int GetXLParam(LPARAM lp) {
    return static_cast<int>(static_cast<short>(LOWORD(lp)));
}
inline int GetYLParam(LPARAM lp) {
    return static_cast<int>(static_cast<short>(HIWORD(lp)));
}
inline int GetWheelDelta(WPARAM wp) {
    return static_cast<int>(static_cast<short>(HIWORD(wp)));
}

void EnableDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using FnSetDpiCtx = BOOL(WINAPI*)(HANDLE);
        auto fn_ctx = reinterpret_cast<FnSetDpiCtx>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn_ctx) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (HANDLE)-4
            if (fn_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)))) {
                return;
            }
        }
        using FnSetDpiAware = BOOL(WINAPI*)();
        auto fn_aware = reinterpret_cast<FnSetDpiAware>(
            GetProcAddress(user32, "SetProcessDPIAware"));
        if (fn_aware) {
            fn_aware();
        }
    }
}

std::vector<std::wstring> ParseCmdLineArgs(const wchar_t* cmdline) {
    std::vector<std::wstring> args;
    if (!cmdline) return args;

    const wchar_t* p = cmdline;
    while (*p) {
        while (*p == L' ' || *p == L'\t') ++p;
        if (!*p) break;

        std::wstring arg;
        bool in_quotes = false;
        while (*p) {
            if (*p == L'"') {
                in_quotes = !in_quotes;
                ++p;
            } else if (!in_quotes && (*p == L' ' || *p == L'\t')) {
                break;
            } else {
                arg.push_back(*p++);
            }
        }
        args.push_back(std::move(arg));
    }
    return args;
}

std::wstring GetExeDirFilePath(const wchar_t* filename) {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return filename;
    }
    std::wstring path(buf, n);
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path.resize(slash + 1);
    } else {
        path.clear();
    }
    path += filename;
    return path;
}

int WasdKeyIndex(UINT vk) {
    switch (vk) {
        case 'W': return 0;
        case 'A': return 1;
        case 'S': return 2;
        case 'D': return 3;
        default: return -1;
    }
}

std::wstring TrimWide(std::wstring s) {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n')) {
        s.pop_back();
    }
    return s;
}

void PopLastUtf8Codepoint(std::string& s) {
    while (!s.empty()) {
        unsigned char b = static_cast<unsigned char>(s.back());
        s.pop_back();
        if ((b & 0xC0u) != 0x80u) {
            break;
        }
    }
}

class FrameMailbox {
public:
    FrameMailbox() {
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~FrameMailbox() {
        if (event_) {
            CloseHandle(event_);
            event_ = nullptr;
        }
    }

    FrameMailbox(const FrameMailbox&) = delete;
    FrameMailbox& operator=(const FrameMailbox&) = delete;

    HANDLE EventHandle() const { return event_; }

    void Push(DecodedFrame&& frame) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            latest_ = std::move(frame);
            has_new_ = true;
        }
        if (event_) {
            SetEvent(event_);
        }
    }

    bool Pop(DecodedFrame& out) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!has_new_) return false;
        out = std::move(latest_);
        has_new_ = false;
        return true;
    }

    void Clear() {
        std::lock_guard<std::mutex> lk(mu_);
        latest_ = DecodedFrame{};
        has_new_ = false;
    }

private:
    std::mutex mu_;
    DecodedFrame latest_;
    bool has_new_ = false;
    HANDLE event_ = nullptr;
};

class AccessUnitMailbox {
public:
    struct WorkItem {
        bool stop = false;
        bool reset = false;
        bool has_config = false;
        std::vector<uint8_t> config;
        bool dropped_au = false;
        bool has_au = false;
        std::vector<uint8_t> au_data;
        bool is_keyframe = false;
        uint64_t timestamp_us = 0;
    };

    void Reset() {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = false;
        reset_requested_ = false;
        has_config_ = false;
        pending_config_.clear();
        dropped_au_ = false;
        has_au_ = false;
        latest_au_.data.clear();
        latest_au_.is_keyframe = false;
        latest_au_.timestamp_us = 0;
    }

    void PushConfig(const uint8_t* data, size_t len) {
        if (!data || len == 0) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) return;
            pending_config_.assign(data, data + len);
            has_config_ = true;
        }
        cv_.notify_one();
    }

    void PushFrame(const uint8_t* data, size_t len, bool is_keyframe, uint64_t ts_us) {
        if (!data || len == 0) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) return;
            if (has_au_ && latest_au_.is_keyframe && !is_keyframe) {
                // Keep an unconsumed keyframe so startup/recovery does not stall on a P-frame.
                return;
            }
            if (has_au_ && !is_keyframe) {
                dropped_au_ = true;
            } else {
                dropped_au_ = false;
            }
            latest_au_.data.assign(data, data + len);
            latest_au_.is_keyframe = is_keyframe;
            latest_au_.timestamp_us = ts_us;
            has_au_ = true;
        }
        cv_.notify_one();
    }

    void RequestReset() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            reset_requested_ = true;
        }
        cv_.notify_one();
    }

    void SignalStop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
    }

    WorkItem WaitAndPop() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&]() {
            return stop_ || reset_requested_ || has_config_ || has_au_;
        });
        WorkItem item;
        if (stop_) {
            item.stop = true;
            return item;
        }
        if (reset_requested_) {
            item.reset = true;
            reset_requested_ = false;
        }
        if (has_config_) {
            item.has_config = true;
            item.config = std::move(pending_config_);
            has_config_ = false;
        }
        if (dropped_au_) {
            item.dropped_au = true;
            dropped_au_ = false;
        }
        if (has_au_) {
            item.has_au = true;
            item.au_data = std::move(latest_au_.data);
            item.is_keyframe = latest_au_.is_keyframe;
            item.timestamp_us = latest_au_.timestamp_us;
            has_au_ = false;
        }
        return item;
    }

private:
    struct AccessUnit {
        std::vector<uint8_t> data;
        bool is_keyframe = false;
        uint64_t timestamp_us = 0;
    };

    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool reset_requested_ = false;
    bool has_config_ = false;
    std::vector<uint8_t> pending_config_;
    bool dropped_au_ = false;
    bool has_au_ = false;
    AccessUnit latest_au_;
};

class LanMirrorApp {
public:
    enum class Mode { Connect, Video };

    bool Create(HINSTANCE hinst, const std::wstring& init_ip, const std::wstring& init_code, bool auto_connect);
    int Run();

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void CreateConnectControls();
    void LayoutConnectControls(int client_w, int client_h);
    void ShowConnectControls(bool show);
    void SetStatusText(const std::wstring& text);
    void ResizeWindowForClient(int client_w, int client_h);
    void ResizeWindowForVideoAspect(int aspect_w, int aspect_h);

    void StartConnect(const std::wstring& ip_w, const std::wstring& code_w);
    void OnConnectedUi();
    void OnDisconnectedUi();
    void StartDecodeThread();
    void StopDecodeThread();
    void DecodeThreadLoop();
    bool RecreateRenderer();
    void HandleIncomingFrame();
    void ToggleFullscreen();
    void ExitFullscreen();
    void EnterGameMode();
    void ExitGameMode();
    void ReleaseAllActiveStrokes();
    void UpdateTitleBar();

    void StartStroke(int id, double nx, double ny);
    void MoveStroke(int id, double nx, double ny);
    void EndStroke(int id, double nx, double ny);
    void UpdateJoystickFromWasd();
    void HandleGameKeyDown(UINT vk);
    void HandleGameKeyUp(UINT vk);

    void SendStroke(const char* action, int id, double nx, double ny);
    void SendSwipe(double x1, double y1, double x2, double y2, int duration_ms);
    void SendGlobalAction(const char* name);
    void SendTextAction(const std::string& text);
    void SendKeyAction(const char* name);
    void SendClipboardText();

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    HFONT ui_font_ = nullptr;
    HFONT title_font_ = nullptr;
    HBRUSH bg_brush_ = nullptr;

    HWND lbl_heading_ = nullptr;
    HWND lbl_ip_ = nullptr;
    HWND edit_ip_ = nullptr;
    HWND lbl_code_ = nullptr;
    HWND edit_code_ = nullptr;
    HWND btn_connect_ = nullptr;
    HWND lbl_status_ = nullptr;

    Mode mode_ = Mode::Connect;
    bool connecting_ = false;
    std::wstring ini_path_;
    std::wstring keys_ini_path_;
    GameKeyConfig game_cfg_;
    bool game_mode_ = false;
    bool wasd_down_[4]{};

    // Shared with network/decoder thread.
    std::mutex state_mu_;
    HelloInfo pending_hello_;
    std::string pending_disconnect_reason_;

    NetClient net_;
    H264Decoder decoder_;
    AccessUnitMailbox au_mailbox_;
    std::thread decode_thread_;
    FrameMailbox mailbox_;
    D3D11Renderer renderer_;

    // Video session state (UI thread only).
    std::string device_name_;
    int phone_w_ = 1080;
    int phone_h_ = 1920;
    int video_w_ = 0;
    int video_h_ = 0;

    // Stats (UI thread only).
    uint32_t fps_counter_ = 0;
    double current_fps_ = 0.0;
    double current_mbps_ = 0.0;
    std::chrono::steady_clock::time_point last_stat_tick_{};

    // Fullscreen state.
    bool fullscreen_ = false;
    LONG_PTR saved_style_ = 0;
    LONG_PTR saved_ex_style_ = 0;
    RECT saved_rect_{};

    // Per-id stroke drag / 60 Hz move throttle state (ids 0..9).
    struct StrokeState {
        bool active = false;
        double last_x = 0.5;
        double last_y = 0.5;
        bool has_pending_move = false;
        double pending_x = 0.0;
        double pending_y = 0.0;
        std::chrono::steady_clock::time_point last_sent{};
    };
    std::array<StrokeState, kMaxTouchIds> strokes_{};

    // Keyboard text buffering.
    std::string text_buffer_;
    wchar_t high_surrogate_ = 0;
};

bool LanMirrorApp::Create(HINSTANCE hinst, const std::wstring& init_ip,
                          const std::wstring& init_code, bool auto_connect) {
    hinst_ = hinst;
    ini_path_ = GetExeDirFilePath(L"lanmirror.ini");
    keys_ini_path_ = GetExeDirFilePath(L"lanmirror-keys.ini");
    game_cfg_ = LoadGameKeyConfig(keys_ini_path_);
    bg_brush_ = GetSysColorBrush(COLOR_BTNFACE);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &LanMirrorApp::WndProcStatic;
    wc.hInstance = hinst_;
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
    wc.hbrBackground = bg_brush_;
    wc.lpszClassName = L"LanMirrorMainWnd";

    if (!RegisterClassExW(&wc)) {
        return false;
    }

    RECT wr{0, 0, kConnectClientW, kConnectClientH};
    DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRectEx(&wr, style, FALSE, 0);

    int win_w = wr.right - wr.left;
    int win_h = wr.bottom - wr.top;
    int screen_w = GetSystemMetrics(SM_CXSCREEN);
    int screen_h = GetSystemMetrics(SM_CYSCREEN);
    int win_x = std::max(0, (screen_w - win_w) / 2);
    int win_y = std::max(0, (screen_h - win_h) / 2);

    hwnd_ = CreateWindowExW(
        0, wc.lpszClassName, L"LanMirror", style,
        win_x, win_y, win_w, win_h,
        nullptr, nullptr, hinst_, this);
    if (!hwnd_) {
        return false;
    }

    std::wstring ip_to_fill = init_ip;
    if (ip_to_fill.empty()) {
        wchar_t saved_ip[256]{};
        GetPrivateProfileStringW(L"Connection", L"LastIP", L"", saved_ip, 256, ini_path_.c_str());
        ip_to_fill = saved_ip;
    }
    SetWindowTextW(edit_ip_, ip_to_fill.c_str());

    if (!init_code.empty()) {
        SetWindowTextW(edit_code_, init_code.c_str());
    }

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);

    if (auto_connect && !ip_to_fill.empty() && !init_code.empty()) {
        StartConnect(ip_to_fill, init_code);
    } else if (!ip_to_fill.empty()) {
        SetFocus(edit_code_);
    } else {
        SetFocus(edit_ip_);
    }

    return true;
}

void LanMirrorApp::CreateConnectControls() {
    ui_font_ = CreateFontW(
        -15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    title_font_ = CreateFontW(
        -20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    lbl_heading_ = CreateWindowExW(0, L"STATIC", L"LanMirror",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   0, 0, 100, 28, hwnd_, nullptr, hinst_, nullptr);
    lbl_ip_ = CreateWindowExW(0, L"STATIC", L"Phone IP Address:",
                              WS_CHILD | WS_VISIBLE | SS_LEFT,
                              0, 0, 100, 20, hwnd_, nullptr, hinst_, nullptr);
    edit_ip_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                               0, 0, 100, 26, hwnd_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_IP_EDIT)),
                               hinst_, nullptr);
    lbl_code_ = CreateWindowExW(0, L"STATIC", L"Pairing Code:",
                                WS_CHILD | WS_VISIBLE | SS_LEFT,
                                0, 0, 100, 20, hwnd_, nullptr, hinst_, nullptr);
    edit_code_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                 0, 0, 100, 26, hwnd_,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CODE_EDIT)),
                                 hinst_, nullptr);
    btn_connect_ = CreateWindowExW(0, L"BUTTON", L"Connect",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   0, 0, 100, 32, hwnd_,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CONNECT_BTN)),
                                   hinst_, nullptr);
    lbl_status_ = CreateWindowExW(0, L"STATIC", L"Enter phone IP and 6-digit pairing code.",
                                  WS_CHILD | WS_VISIBLE | SS_LEFT,
                                  0, 0, 100, 36, hwnd_,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS_LABEL)),
                                  hinst_, nullptr);

    SendMessageW(lbl_heading_, WM_SETFONT, reinterpret_cast<WPARAM>(title_font_), TRUE);
    for (HWND h : {lbl_ip_, edit_ip_, lbl_code_, edit_code_, btn_connect_, lbl_status_}) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
    }

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    LayoutConnectControls(rc.right - rc.left, rc.bottom - rc.top);
}

void LanMirrorApp::LayoutConnectControls(int client_w, int client_h) {
    int pad_x = 28;
    int field_w = std::max(180, std::min(380, client_w - pad_x * 2));
    int start_x = std::max(12, (client_w - field_w) / 2);
    int y = std::max(16, (client_h - 220) / 2);

    MoveWindow(lbl_heading_, start_x, y, field_w, 28, TRUE);
    y += 38;
    MoveWindow(lbl_ip_, start_x, y, field_w, 20, TRUE);
    y += 22;
    MoveWindow(edit_ip_, start_x, y, field_w, 28, TRUE);
    y += 38;
    MoveWindow(lbl_code_, start_x, y, field_w, 20, TRUE);
    y += 22;
    MoveWindow(edit_code_, start_x, y, field_w, 28, TRUE);
    y += 38;
    MoveWindow(btn_connect_, start_x, y, field_w, 32, TRUE);
    y += 40;
    MoveWindow(lbl_status_, start_x, y, field_w, 38, TRUE);
}

void LanMirrorApp::ShowConnectControls(bool show) {
    int cmd = show ? SW_SHOW : SW_HIDE;
    for (HWND h : {lbl_heading_, lbl_ip_, edit_ip_, lbl_code_, edit_code_, btn_connect_, lbl_status_}) {
        if (h) ShowWindow(h, cmd);
    }
}

void LanMirrorApp::SetStatusText(const std::wstring& text) {
    if (lbl_status_) {
        SetWindowTextW(lbl_status_, text.c_str());
    }
}

void LanMirrorApp::ResizeWindowForClient(int client_w, int client_h) {
    if (!hwnd_ || fullscreen_ || IsZoomed(hwnd_)) return;

    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE));
    RECT wr{0, 0, client_w, client_h};
    AdjustWindowRectEx(&wr, style, FALSE, ex_style);

    int win_w = wr.right - wr.left;
    int win_h = wr.bottom - wr.top;

    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    int work_w = mi.rcWork.right - mi.rcWork.left;
    int work_h = mi.rcWork.bottom - mi.rcWork.top;
    win_w = std::min(win_w, work_w);
    win_h = std::min(win_h, work_h);

    int x = mi.rcWork.left + std::max(0, (work_w - win_w) / 2);
    int y = mi.rcWork.top + std::max(0, (work_h - win_h) / 2);

    SetWindowPos(hwnd_, nullptr, x, y, win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void LanMirrorApp::ResizeWindowForVideoAspect(int aspect_w, int aspect_h) {
    if (!hwnd_ || fullscreen_ || IsZoomed(hwnd_) || aspect_w <= 0 || aspect_h <= 0) return;

    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    int work_w = mi.rcWork.right - mi.rcWork.left;
    int work_h = mi.rcWork.bottom - mi.rcWork.top;

    int max_cw = static_cast<int>(work_w * 0.85);
    int max_ch = static_cast<int>(work_h * 0.85);

    int cw = 0;
    int ch = 0;
    if (aspect_h >= aspect_w) {
        ch = std::min(max_ch, 900);
        cw = std::max(240, static_cast<int>(static_cast<int64_t>(ch) * aspect_w / aspect_h));
        if (cw > max_cw) {
            cw = max_cw;
            ch = std::max(240, static_cast<int>(static_cast<int64_t>(cw) * aspect_h / aspect_w));
        }
    } else {
        cw = std::min(max_cw, 1100);
        ch = std::max(240, static_cast<int>(static_cast<int64_t>(cw) * aspect_h / aspect_w));
        if (ch > max_ch) {
            ch = max_ch;
            cw = std::max(240, static_cast<int>(static_cast<int64_t>(ch) * aspect_w / aspect_h));
        }
    }

    ResizeWindowForClient(cw, ch);
}

void LanMirrorApp::StartConnect(const std::wstring& ip_w, const std::wstring& code_w) {
    if (connecting_ || mode_ == Mode::Video) return;

    std::wstring trimmed_ip = TrimWide(ip_w);
    std::wstring trimmed_code = TrimWide(code_w);
    if (trimmed_ip.empty() || trimmed_code.empty()) {
        SetStatusText(L"Please enter both IP address and pairing code.");
        return;
    }

    connecting_ = true;
    EnableWindow(btn_connect_, FALSE);
    EnableWindow(edit_ip_, FALSE);
    EnableWindow(edit_code_, FALSE);
    SetStatusText(L"Connecting to " + trimmed_ip + L"...");

    WritePrivateProfileStringW(L"Connection", L"LastIP", trimmed_ip.c_str(), ini_path_.c_str());

    au_mailbox_.Reset();
    mailbox_.Clear();

    std::string ip_utf8 = Utf16ToUtf8(trimmed_ip.c_str());
    std::string code_utf8 = Utf16ToUtf8(trimmed_code.c_str());

    NetCallbacks cb;
    cb.on_connected = [this](const HelloInfo& info) {
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            pending_hello_ = info;
        }
        PostMessageW(hwnd_, WM_APP_CONNECTED, 0, 0);
    };
    cb.on_disconnected = [this](const std::string& reason) {
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            pending_disconnect_reason_ = reason;
        }
        PostMessageW(hwnd_, WM_APP_DISCONNECTED, 0, 0);
    };
    cb.on_video_config = [this](const uint8_t* data, size_t len) {
        au_mailbox_.PushConfig(data, len);
    };
    cb.on_video_frame = [this](const uint8_t* data, size_t len, bool is_key, uint64_t ts_us) {
        au_mailbox_.PushFrame(data, len, is_key, ts_us);
    };

    net_.Start(ip_utf8, code_utf8, std::move(cb));
}

void LanMirrorApp::OnConnectedUi() {
    HelloInfo info;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        info = pending_hello_;
    }

    connecting_ = false;
    mode_ = Mode::Video;
    device_name_ = info.device.empty() ? "Android" : info.device;
    phone_w_ = info.width > 0 ? info.width : 1080;
    phone_h_ = info.height > 0 ? info.height : 1920;
    video_w_ = 0;
    video_h_ = 0;
    text_buffer_.clear();
    high_surrogate_ = 0;

    ShowConnectControls(false);
    ResizeWindowForVideoAspect(phone_w_, phone_h_);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (!renderer_.Init(hwnd_, rc.right - rc.left, rc.bottom - rc.top)) {
        net_.Stop();
        StopDecodeThread();
        mailbox_.Clear();
        mode_ = Mode::Connect;
        ShowConnectControls(true);
        EnableWindow(btn_connect_, TRUE);
        EnableWindow(edit_ip_, TRUE);
        EnableWindow(edit_code_, TRUE);
        ResizeWindowForClient(kConnectClientW, kConnectClientH);
        SetStatusText(L"Failed to initialize D3D11 renderer.");
        MessageBoxW(hwnd_, L"Failed to initialize Direct3D 11 renderer.", L"LanMirror", MB_OK | MB_ICONERROR);
        return;
    }

    StartDecodeThread();
    renderer_.Render(phone_w_, phone_h_);

    fps_counter_ = 0;
    current_fps_ = 0.0;
    current_mbps_ = 0.0;
    net_.ExchangeRxBytes();
    last_stat_tick_ = std::chrono::steady_clock::now();

    SetTimer(hwnd_, IDT_STATS_1S, 1000, nullptr);
    net_.SendPing();
    UpdateTitleBar();
    SetFocus(hwnd_);
}

void LanMirrorApp::OnDisconnectedUi() {
    std::string reason;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        reason = pending_disconnect_reason_;
    }
    if (reason.empty()) {
        reason = "Disconnected.";
    }

    bool was_video = (mode_ == Mode::Video);

    KillTimer(hwnd_, IDT_STATS_1S);
    game_mode_ = false;
    ReleaseAllActiveStrokes();
    text_buffer_.clear();
    high_surrogate_ = 0;

    if (fullscreen_) {
        ExitFullscreen();
    }

    net_.Stop();
    StopDecodeThread();
    mailbox_.Clear();
    renderer_.Shutdown();

    connecting_ = false;
    mode_ = Mode::Connect;

    ResizeWindowForClient(kConnectClientW, kConnectClientH);
    ShowConnectControls(true);
    EnableWindow(btn_connect_, TRUE);
    EnableWindow(edit_ip_, TRUE);
    EnableWindow(edit_code_, TRUE);

    std::wstring reason_w = Utf8ToUtf16(reason);
    SetStatusText(reason_w);
    SetWindowTextW(hwnd_, L"LanMirror");
    InvalidateRect(hwnd_, nullptr, TRUE);

    if (was_video) {
        MessageBoxW(hwnd_, reason_w.c_str(), L"LanMirror - Disconnected", MB_OK | MB_ICONINFORMATION);
    }
    SetFocus(edit_code_);
}

void LanMirrorApp::StartDecodeThread() {
    StopDecodeThread();
    decoder_.Configure(
        [this]() { net_.SendRequestKeyframe(); },
        renderer_.DeviceManager(),
        renderer_.SupportsNv12Srv());
    decode_thread_ = std::thread(&LanMirrorApp::DecodeThreadLoop, this);
}

void LanMirrorApp::StopDecodeThread() {
    au_mailbox_.SignalStop();
    if (decode_thread_.joinable()) {
        decode_thread_.join();
    }
    decoder_.Shutdown();
    au_mailbox_.Reset();
}

void LanMirrorApp::DecodeThreadLoop() {
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_inited = SUCCEEDED(com_hr);

    for (;;) {
        AccessUnitMailbox::WorkItem item = au_mailbox_.WaitAndPop();
        if (item.stop) {
            break;
        }
        if (item.reset) {
            decoder_.ResetMft();
        }
        if (item.has_config) {
            decoder_.OnVideoConfig(item.config.data(), item.config.size());
        }
        if (item.dropped_au) {
            decoder_.NotifyFrameDropped();
        }
        if (item.has_au) {
            DecodedFrame frame;
            bool got = false;
            if (decoder_.OnVideoFrame(item.au_data.data(), item.au_data.size(),
                                      item.is_keyframe, item.timestamp_us, frame, got) && got) {
                mailbox_.Push(std::move(frame));
            }
        }
    }

    decoder_.Shutdown();
    if (com_inited) {
        CoUninitialize();
    }
}

bool LanMirrorApp::RecreateRenderer() {
    if (mode_ != Mode::Video || !hwnd_) return false;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int cw = std::max(1, static_cast<int>(rc.right - rc.left));
    int ch = std::max(1, static_cast<int>(rc.bottom - rc.top));
    mailbox_.Clear();
    if (!renderer_.Recreate(hwnd_, cw, ch)) {
        return false;
    }
    au_mailbox_.RequestReset();
    return true;
}

void LanMirrorApp::HandleIncomingFrame() {
    if (mode_ != Mode::Video) return;

    DecodedFrame frame;
    if (!mailbox_.Pop(frame)) return;

    bool aspect_flipped = false;
    if (video_w_ > 0 && video_h_ > 0 && frame.width > 0 && frame.height > 0) {
        bool prev_port = video_h_ >= video_w_;
        bool curr_port = frame.height >= frame.width;
        aspect_flipped = (prev_port != curr_port);
    }

    video_w_ = frame.width;
    video_h_ = frame.height;
    if (aspect_flipped) {
        ResizeWindowForVideoAspect(video_w_, video_h_);
    }

    if (!renderer_.UploadFrame(frame)) {
        if (renderer_.IsDeviceLost() && RecreateRenderer()) {
            if (!frame.is_hw && renderer_.UploadFrame(frame)) {
                ++fps_counter_;
                renderer_.Render(phone_w_, phone_h_);
            }
        }
        return;
    }

    ++fps_counter_;
    if (!renderer_.Render(phone_w_, phone_h_) && renderer_.IsDeviceLost()) {
        if (RecreateRenderer() && !frame.is_hw && renderer_.UploadFrame(frame)) {
            renderer_.Render(phone_w_, phone_h_);
        }
    }
}

void LanMirrorApp::ToggleFullscreen() {
    if (mode_ != Mode::Video) return;
    if (fullscreen_) {
        ExitFullscreen();
    } else {
        saved_style_ = GetWindowLongPtrW(hwnd_, GWL_STYLE);
        saved_ex_style_ = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
        GetWindowRect(hwnd_, &saved_rect_);

        HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);

        fullscreen_ = true;
        SetWindowLongPtrW(hwnd_, GWL_STYLE,
                          (saved_style_ & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP | WS_VISIBLE);
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE,
                          saved_ex_style_ & ~static_cast<LONG_PTR>(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE));
        SetWindowPos(hwnd_, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    }
}

void LanMirrorApp::ExitFullscreen() {
    if (!fullscreen_) return;
    fullscreen_ = false;
    SetWindowLongPtrW(hwnd_, GWL_STYLE, saved_style_);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, saved_ex_style_);
    SetWindowPos(hwnd_, nullptr,
                 saved_rect_.left, saved_rect_.top,
                 saved_rect_.right - saved_rect_.left,
                 saved_rect_.bottom - saved_rect_.top,
                 SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
}

void LanMirrorApp::EnterGameMode() {
    if (mode_ != Mode::Video || game_mode_) return;
    WriteDefaultGameKeyConfigIfMissing(keys_ini_path_);
    game_mode_ = true;
    text_buffer_.clear();
    high_surrogate_ = 0;
    for (bool& d : wasd_down_) d = false;
    for (auto& kb : game_cfg_.keys) kb.pressed = false;
    UpdateTitleBar();
}

void LanMirrorApp::ExitGameMode() {
    if (!game_mode_) return;
    game_mode_ = false;
    ReleaseAllActiveStrokes();
    UpdateTitleBar();
}

void LanMirrorApp::ReleaseAllActiveStrokes() {
    if (strokes_[kMouseStrokeId].active && hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    for (bool& d : wasd_down_) d = false;
    for (auto& kb : game_cfg_.keys) kb.pressed = false;

    for (int id = 0; id < kMaxTouchIds; ++id) {
        if (strokes_[id].active) {
            if (id == kJoystickStrokeId) {
                EndStroke(id, game_cfg_.joy_cx, game_cfg_.joy_cy);
            } else {
                EndStroke(id, strokes_[id].last_x, strokes_[id].last_y);
            }
        } else {
            strokes_[id].has_pending_move = false;
            if (hwnd_) {
                KillTimer(hwnd_, IDT_MOVE_FLUSH_BASE + id);
            }
        }
    }
}

void LanMirrorApp::StartStroke(int id, double nx, double ny) {
    if (id < 0 || id >= kMaxTouchIds) return;
    StrokeState& st = strokes_[id];
    st.active = true;
    st.last_x = nx;
    st.last_y = ny;
    st.has_pending_move = false;
    if (hwnd_) {
        KillTimer(hwnd_, IDT_MOVE_FLUSH_BASE + id);
    }
    st.last_sent = std::chrono::steady_clock::now() - std::chrono::milliseconds(16);
    SendStroke("stroke_start", id, nx, ny);
}

void LanMirrorApp::MoveStroke(int id, double nx, double ny) {
    if (id < 0 || id >= kMaxTouchIds) return;
    StrokeState& st = strokes_[id];
    if (!st.active) return;

    st.last_x = nx;
    st.last_y = ny;
    auto now = std::chrono::steady_clock::now();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - st.last_sent).count();
    if (elapsed_ms >= 16) {
        st.has_pending_move = false;
        if (hwnd_) {
            KillTimer(hwnd_, IDT_MOVE_FLUSH_BASE + id);
        }
        SendStroke("stroke_move", id, nx, ny);
        st.last_sent = now;
    } else {
        st.pending_x = nx;
        st.pending_y = ny;
        if (!st.has_pending_move && hwnd_) {
            st.has_pending_move = true;
            SetTimer(hwnd_, IDT_MOVE_FLUSH_BASE + id, 16, nullptr);
        }
    }
}

void LanMirrorApp::EndStroke(int id, double nx, double ny) {
    if (id < 0 || id >= kMaxTouchIds) return;
    StrokeState& st = strokes_[id];
    if (!st.active) return;

    st.active = false;
    st.has_pending_move = false;
    if (hwnd_) {
        KillTimer(hwnd_, IDT_MOVE_FLUSH_BASE + id);
    }
    st.last_x = nx;
    st.last_y = ny;
    SendStroke("stroke_end", id, nx, ny);
}

void LanMirrorApp::UpdateJoystickFromWasd() {
    bool any_down = wasd_down_[0] || wasd_down_[1] || wasd_down_[2] || wasd_down_[3];
    if (!any_down) {
        if (strokes_[kJoystickStrokeId].active) {
            EndStroke(kJoystickStrokeId, game_cfg_.joy_cx, game_cfg_.joy_cy);
        }
        return;
    }

    int dx = (wasd_down_[3] ? 1 : 0) - (wasd_down_[1] ? 1 : 0);
    int dy = (wasd_down_[2] ? 1 : 0) - (wasd_down_[0] ? 1 : 0);

    double tx = game_cfg_.joy_cx;
    double ty = game_cfg_.joy_cy;
    if (dx != 0 || dy != 0) {
        double len = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
        tx = std::clamp(game_cfg_.joy_cx + (static_cast<double>(dx) / len) * game_cfg_.joy_radius, 0.0, 1.0);
        ty = std::clamp(game_cfg_.joy_cy + (static_cast<double>(dy) / len) * game_cfg_.joy_radius, 0.0, 1.0);
    }

    if (!strokes_[kJoystickStrokeId].active) {
        StartStroke(kJoystickStrokeId, game_cfg_.joy_cx, game_cfg_.joy_cy);
        if (tx != game_cfg_.joy_cx || ty != game_cfg_.joy_cy) {
            MoveStroke(kJoystickStrokeId, tx, ty);
        }
    } else if (tx != strokes_[kJoystickStrokeId].last_x || ty != strokes_[kJoystickStrokeId].last_y) {
        MoveStroke(kJoystickStrokeId, tx, ty);
    }
}

void LanMirrorApp::HandleGameKeyDown(UINT vk) {
    int widx = WasdKeyIndex(vk);
    if (widx >= 0) {
        if (!wasd_down_[widx]) {
            wasd_down_[widx] = true;
            UpdateJoystickFromWasd();
        }
        return;
    }
    for (auto& kb : game_cfg_.keys) {
        if (kb.vk == vk) {
            if (!kb.pressed) {
                kb.pressed = true;
                StartStroke(kb.id, kb.x, kb.y);
            }
            return;
        }
    }
}

void LanMirrorApp::HandleGameKeyUp(UINT vk) {
    int widx = WasdKeyIndex(vk);
    if (widx >= 0) {
        if (wasd_down_[widx]) {
            wasd_down_[widx] = false;
            UpdateJoystickFromWasd();
        }
        return;
    }
    for (auto& kb : game_cfg_.keys) {
        if (kb.vk == vk) {
            if (kb.pressed) {
                kb.pressed = false;
                EndStroke(kb.id, kb.x, kb.y);
            }
            return;
        }
    }
}

void LanMirrorApp::UpdateTitleBar() {
    if (mode_ != Mode::Video) {
        SetWindowTextW(hwnd_, L"LanMirror");
        return;
    }

    int disp_w = video_w_ > 0 ? video_w_ : phone_w_;
    int disp_h = video_h_ > 0 ? video_h_ : phone_h_;
    double rtt = net_.GetLastRttMs();
    const char* mode_tag = game_mode_ ? " [\xE6\xB8\xB8\xE6\x88\x8F\xE6\xA8\xA1\xE5\xBC\x8F]" : "";

    char buf[280];
    if (rtt >= 0.0) {
        std::snprintf(buf, sizeof(buf),
                      "LanMirror%s - %s | %dx%d | %.0f fps | %.2f Mbps | %.1f ms",
                      mode_tag, device_name_.c_str(), disp_w, disp_h,
                      current_fps_, current_mbps_, rtt);
    } else {
        std::snprintf(buf, sizeof(buf),
                      "LanMirror%s - %s | %dx%d | %.0f fps | %.2f Mbps | -- ms",
                      mode_tag, device_name_.c_str(), disp_w, disp_h,
                      current_fps_, current_mbps_);
    }

    std::string title = buf;
    if (!game_mode_ && !text_buffer_.empty()) {
        title += " | Input: " + text_buffer_;
    }
    SetWindowTextW(hwnd_, Utf8ToUtf16(title).c_str());
}

void LanMirrorApp::SendStroke(const char* action, int id, double nx, double ny) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "{\"action\":\"%s\",\"id\":%d,\"x\":%.4f,\"y\":%.4f}",
                  action, id, nx, ny);
    bool droppable = (std::strcmp(action, "stroke_move") == 0);
    net_.SendControlJson(buf, droppable, id);
}

void LanMirrorApp::SendSwipe(double x1, double y1, double x2, double y2, int duration_ms) {
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "{\"action\":\"swipe\",\"x1\":%.4f,\"y1\":%.4f,\"x2\":%.4f,\"y2\":%.4f,\"durationMs\":%d}",
                  x1, y1, x2, y2, duration_ms);
    net_.SendControlJson(buf);
}

void LanMirrorApp::SendGlobalAction(const char* name) {
    std::string json = std::string("{\"action\":\"global\",\"name\":\"") + name + "\"}";
    net_.SendControlJson(json);
}

void LanMirrorApp::SendTextAction(const std::string& text) {
    std::string json = "{\"action\":\"text\",\"text\":\"" + JsonEscape(text) + "\"}";
    net_.SendControlJson(json);
}

void LanMirrorApp::SendKeyAction(const char* name) {
    std::string json = std::string("{\"action\":\"key\",\"name\":\"") + name + "\"}";
    net_.SendControlJson(json);
}

void LanMirrorApp::SendClipboardText() {
    if (!OpenClipboard(hwnd_)) return;
    std::string utf8;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t* wstr = static_cast<const wchar_t*>(GlobalLock(h));
        if (wstr) {
            utf8 = Utf16ToUtf8(wstr);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();

    if (!utf8.empty()) {
        SendTextAction(utf8);
    }
}

LRESULT CALLBACK LanMirrorApp::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LanMirrorApp* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<LanMirrorApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<LanMirrorApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->WndProc(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT LanMirrorApp::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            CreateConnectControls();
            return 0;

        case WM_ERASEBKGND:
            if (mode_ == Mode::Video) {
                return 1;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(bg_brush_);
        }

        case WM_SIZE: {
            int cw = LOWORD(lp);
            int ch = HIWORD(lp);
            if (wp == SIZE_MINIMIZED) return 0;
            if (mode_ == Mode::Connect) {
                LayoutConnectControls(cw, ch);
            } else {
                if (!renderer_.Resize(cw, ch) && renderer_.IsDeviceLost()) {
                    RecreateRenderer();
                } else if (!renderer_.Render(phone_w_, phone_h_) && renderer_.IsDeviceLost()) {
                    RecreateRenderer();
                }
            }
            return 0;
        }

        case WM_PAINT: {
            if (mode_ == Mode::Video) {
                ValidateRect(hwnd, nullptr);
                if (!renderer_.Render(phone_w_, phone_h_) && renderer_.IsDeviceLost()) {
                    RecreateRenderer();
                }
                return 0;
            }
            break;
        }

        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            if (mode_ == Mode::Connect &&
                ((id == IDC_CONNECT_BTN && code == BN_CLICKED) || id == IDOK)) {
                wchar_t ip_buf[256]{};
                wchar_t code_buf[64]{};
                GetWindowTextW(edit_ip_, ip_buf, 256);
                GetWindowTextW(edit_code_, code_buf, 64);
                StartConnect(ip_buf, code_buf);
                return 0;
            }
            break;
        }

        case WM_APP_CONNECTED:
            OnConnectedUi();
            return 0;

        case WM_APP_DISCONNECTED:
            OnDisconnectedUi();
            return 0;

        case WM_TIMER: {
            if (wp == IDT_STATS_1S && mode_ == Mode::Video) {
                auto now = std::chrono::steady_clock::now();
                double secs = std::chrono::duration<double>(now - last_stat_tick_).count();
                if (secs <= 0.05) secs = 1.0;
                last_stat_tick_ = now;

                current_fps_ = static_cast<double>(fps_counter_) / secs;
                fps_counter_ = 0;

                uint64_t rx = net_.ExchangeRxBytes();
                current_mbps_ = (static_cast<double>(rx) * 8.0) / (secs * 1000000.0);

                net_.SendPing();
                UpdateTitleBar();
                return 0;
            }
            if (wp >= IDT_MOVE_FLUSH_BASE &&
                wp < IDT_MOVE_FLUSH_BASE + static_cast<UINT_PTR>(kMaxTouchIds) &&
                mode_ == Mode::Video) {
                int id = static_cast<int>(wp - IDT_MOVE_FLUSH_BASE);
                KillTimer(hwnd_, wp);
                StrokeState& st = strokes_[id];
                if (st.active && st.has_pending_move) {
                    st.has_pending_move = false;
                    SendStroke("stroke_move", id, st.pending_x, st.pending_y);
                    st.last_sent = std::chrono::steady_clock::now();
                }
                return 0;
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            if (mode_ == Mode::Video) {
                SetFocus(hwnd_);
                double nx = 0.0, ny = 0.0;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                if (ClientToNormalized(GetXLParam(lp), GetYLParam(lp), lb, false, nx, ny)) {
                    SetCapture(hwnd_);
                    StartStroke(kMouseStrokeId, nx, ny);
                }
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (mode_ == Mode::Video && strokes_[kMouseStrokeId].active) {
                double nx = 0.0, ny = 0.0;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                if (ClientToNormalized(GetXLParam(lp), GetYLParam(lp), lb, true, nx, ny)) {
                    if (nx != strokes_[kMouseStrokeId].last_x ||
                        ny != strokes_[kMouseStrokeId].last_y) {
                        MoveStroke(kMouseStrokeId, nx, ny);
                    }
                }
                return 0;
            }
            break;
        }

        case WM_LBUTTONUP: {
            if (mode_ == Mode::Video && strokes_[kMouseStrokeId].active) {
                double nx = strokes_[kMouseStrokeId].last_x;
                double ny = strokes_[kMouseStrokeId].last_y;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                ClientToNormalized(GetXLParam(lp), GetYLParam(lp), lb, true, nx, ny);
                EndStroke(kMouseStrokeId, nx, ny);
                if (GetCapture() == hwnd_) {
                    ReleaseCapture();
                }
                return 0;
            }
            break;
        }

        case WM_CAPTURECHANGED: {
            if (mode_ == Mode::Video && strokes_[kMouseStrokeId].active &&
                reinterpret_cast<HWND>(lp) != hwnd_) {
                EndStroke(kMouseStrokeId,
                          strokes_[kMouseStrokeId].last_x,
                          strokes_[kMouseStrokeId].last_y);
                return 0;
            }
            break;
        }

        case WM_KILLFOCUS: {
            if (mode_ == Mode::Video && game_mode_) {
                ReleaseAllActiveStrokes();
            }
            break;
        }

        case WM_RBUTTONDOWN: {
            if (mode_ == Mode::Video) {
                if (game_mode_) return 0;
                double nx = 0.0, ny = 0.0;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                if (ClientToNormalized(GetXLParam(lp), GetYLParam(lp), lb, false, nx, ny)) {
                    SendGlobalAction("back");
                }
                return 0;
            }
            break;
        }

        case WM_MBUTTONDOWN: {
            if (mode_ == Mode::Video) {
                if (game_mode_) return 0;
                double nx = 0.0, ny = 0.0;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                if (ClientToNormalized(GetXLParam(lp), GetYLParam(lp), lb, false, nx, ny)) {
                    SendGlobalAction("home");
                }
                return 0;
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            if (mode_ == Mode::Video) {
                if (game_mode_) return 0;
                POINT pt{GetXLParam(lp), GetYLParam(lp)};
                ScreenToClient(hwnd_, &pt);
                double nx = 0.0, ny = 0.0;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                if (ClientToNormalized(pt.x, pt.y, lb, false, nx, ny)) {
                    int delta = GetWheelDelta(wp);
                    if (delta != 0) {
                        double dy = (delta > 0) ? -0.25 : 0.25;
                        double y2 = std::clamp(ny + dy, 0.02, 0.98);
                        SendSwipe(nx, ny, nx, y2, 200);
                    }
                }
                return 0;
            }
            break;
        }

        case WM_KEYDOWN: {
            if (mode_ == Mode::Video) {
                bool is_repeat = (lp & (1LL << 30)) != 0;
                bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (wp == VK_F9) {
                    if (!is_repeat) {
                        if (game_mode_) {
                            ExitGameMode();
                        } else {
                            EnterGameMode();
                        }
                    }
                    return 0;
                }
                if (wp == VK_F11) {
                    if (!is_repeat) {
                        ToggleFullscreen();
                    }
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    if (!is_repeat) {
                        if (game_mode_) {
                            ExitGameMode();
                            return 0;
                        }
                        if (fullscreen_) {
                            ExitFullscreen();
                            return 0;
                        }
                    }
                    if (game_mode_ || fullscreen_) {
                        return 0;
                    }
                }
                if (ctrl) {
                    if (wp == '1' || wp == '2' || wp == '3') {
                        if (!is_repeat) {
                            if (wp == '1') net_.SendSetProfile("eco");
                            else if (wp == '2') net_.SendSetProfile("balanced");
                            else net_.SendSetProfile("smooth");
                        }
                        return 0;
                    }
                    if (!game_mode_) {
                        switch (wp) {
                            case 'B': SendGlobalAction("back"); return 0;
                            case 'H': SendGlobalAction("home"); return 0;
                            case 'R': SendGlobalAction("recents"); return 0;
                            case 'V': SendClipboardText(); return 0;
                            default: break;
                        }
                    }
                }
                if (game_mode_) {
                    if (!is_repeat) {
                        HandleGameKeyDown(static_cast<UINT>(wp));
                    }
                    return 0;
                }
            }
            break;
        }

        case WM_KEYUP: {
            if (mode_ == Mode::Video && game_mode_) {
                HandleGameKeyUp(static_cast<UINT>(wp));
                return 0;
            }
            break;
        }

        case WM_SYSKEYDOWN: {
            if (mode_ == Mode::Video && game_mode_ && (lp & (1LL << 29)) == 0) {
                bool is_repeat = (lp & (1LL << 30)) != 0;
                if (!is_repeat) {
                    HandleGameKeyDown(static_cast<UINT>(wp));
                }
                return 0;
            }
            break;
        }

        case WM_SYSKEYUP: {
            if (mode_ == Mode::Video && game_mode_) {
                HandleGameKeyUp(static_cast<UINT>(wp));
                return 0;
            }
            break;
        }

        case WM_CHAR: {
            if (mode_ == Mode::Video) {
                if (game_mode_) {
                    return 0;
                }
                if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    return 0;
                }
                wchar_t ch = static_cast<wchar_t>(wp);
                if (ch >= 0xD800 && ch <= 0xDBFF) {
                    high_surrogate_ = ch;
                    return 0;
                }
                if (ch >= 0xDC00 && ch <= 0xDFFF) {
                    if (high_surrogate_ != 0) {
                        wchar_t pair[2] = {high_surrogate_, ch};
                        text_buffer_ += Utf16ToUtf8(pair, 2);
                        high_surrogate_ = 0;
                        UpdateTitleBar();
                    }
                    return 0;
                }
                high_surrogate_ = 0;

                if (ch == L'\r') {
                    if (!text_buffer_.empty()) {
                        SendTextAction(text_buffer_);
                        text_buffer_.clear();
                        UpdateTitleBar();
                    } else {
                        SendKeyAction("enter");
                    }
                    return 0;
                }
                if (ch == L'\b') {
                    if (!text_buffer_.empty()) {
                        PopLastUtf8Codepoint(text_buffer_);
                        UpdateTitleBar();
                    } else {
                        SendKeyAction("backspace");
                    }
                    return 0;
                }
                if (ch >= 0x20 && ch != 0x7F) {
                    text_buffer_ += Utf16ToUtf8(&ch, 1);
                    UpdateTitleBar();
                }
                return 0;
            }
            break;
        }

        case WM_DESTROY:
            KillTimer(hwnd_, IDT_STATS_1S);
            game_mode_ = false;
            ReleaseAllActiveStrokes();
            net_.Stop();
            StopDecodeThread();
            mailbox_.Clear();
            renderer_.Shutdown();
            if (ui_font_) {
                DeleteObject(ui_font_);
                ui_font_ = nullptr;
            }
            if (title_font_) {
                DeleteObject(title_font_);
                title_font_ = nullptr;
            }
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int LanMirrorApp::Run() {
    HANDLE ev = mailbox_.EventHandle();
    MSG msg{};
    bool running = true;

    while (running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            if (mode_ == Mode::Connect && IsDialogMessageW(hwnd_, &msg)) {
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running) break;

        HandleIncomingFrame();

        if (ev) {
            DWORD wait_res = MsgWaitForMultipleObjects(1, &ev, FALSE, INFINITE, QS_ALLINPUT);
            if (wait_res == WAIT_OBJECT_0) {
                HandleIncomingFrame();
            }
        } else {
            WaitMessage();
        }
    }

    return static_cast<int>(msg.wParam);
}

} // namespace

} // namespace lanmirror

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    lanmirror::EnableDpiAwareness();

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        MessageBoxW(nullptr, L"WSAStartup failed.", L"LanMirror", MB_OK | MB_ICONERROR);
        return 1;
    }

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool com_ok = SUCCEEDED(com_hr);

    HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    bool mf_ok = SUCCEEDED(mf_hr);
    if (!mf_ok) {
        MessageBoxW(nullptr, L"MFStartup failed. Media Foundation is required.", L"LanMirror", MB_OK | MB_ICONERROR);
        if (com_ok) CoUninitialize();
        WSACleanup();
        return 1;
    }

    auto args = lanmirror::ParseCmdLineArgs(GetCommandLineW());
    std::wstring init_ip;
    std::wstring init_code;
    bool auto_connect = false;
    if (args.size() >= 3) {
        init_ip = args[1];
        init_code = args[2];
        auto_connect = true;
    }

    int exit_code = 0;
    {
        lanmirror::LanMirrorApp app;
        if (app.Create(hInstance, init_ip, init_code, auto_connect)) {
            exit_code = app.Run();
        } else {
            MessageBoxW(nullptr, L"Failed to create application window.", L"LanMirror", MB_OK | MB_ICONERROR);
            exit_code = 1;
        }
    }

    MFShutdown();
    if (com_ok) CoUninitialize();
    WSACleanup();
    return exit_code;
}
