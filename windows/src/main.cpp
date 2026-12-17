#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "audio.h"
#include "decoder.h"
#include "keymap.h"
#include "mdns.h"
#include "net.h"
#include "protocol.h"
#include "renderer.h"
#include "updater.h"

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
#include <shellapi.h>

namespace lanmirror {

namespace {

constexpr UINT WM_APP_CONNECTED = WM_APP + 1;
constexpr UINT WM_APP_DISCONNECTED = WM_APP + 2;
constexpr UINT WM_APP_UPDATE_AVAILABLE = WM_APP + 3;
constexpr UINT WM_APP_DEVICES_UPDATED = WM_APP + 4;

constexpr int IDC_IP_EDIT = 1001;
constexpr int IDC_CODE_EDIT = 1002;
constexpr int IDC_CONNECT_BTN = 1003;
constexpr int IDC_STATUS_LABEL = 1004;
constexpr int IDC_UPDATE_LINK = 1005;
constexpr int IDC_DEVICE_LIST = 1006;
constexpr UINT IDM_OPEN_RELEASE = 0x0100;
constexpr UINT IDM_DISCONNECT = 0x0110;

constexpr UINT_PTR IDT_STATS_1S = 1;
constexpr UINT_PTR IDT_MOVE_FLUSH_BASE = 10; // 10..19 for stroke ids 0..9
constexpr UINT_PTR IDT_AIM_IDLE = 20;
constexpr UINT_PTR IDT_RECONNECT = 21;

constexpr UINT kAimIdleTimeoutMs = 150;
constexpr int kMaxReconnectAttempts = 20;
constexpr auto kMaxReconnectDuration = std::chrono::minutes(2);
constexpr auto kStableConnectionResetDuration = std::chrono::seconds(30);
constexpr double kAimOriginX = 0.65;
constexpr double kAimOriginY = 0.50;
constexpr double kAimClampMin = 0.05;
constexpr double kAimClampMax = 0.95;
constexpr double kLockedFireX = 0.50;
constexpr double kLockedFireY = 0.50;

constexpr int kConnectClientW = 420;
constexpr int kConnectClientH = 376;
constexpr int kConnectClientUpdateH = 406;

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
    void SetConnectUiBusy(bool busy, const wchar_t* btn_label);
    void RefreshDeviceListUi();
    void OnDeviceSelectedUi(bool auto_connect);
    int ConnectClientHeight() const { return update_available_ ? kConnectClientUpdateH : kConnectClientH; }
    void SetStatusText(const std::wstring& text);
    void ResizeWindowForClient(int client_w, int client_h);
    void ResizeWindowForVideoAspect(int aspect_w, int aspect_h);

    std::wstring ReadIniValue(const wchar_t* section, const wchar_t* key) const;
    void WriteIniValue(const wchar_t* section, const wchar_t* key, const wchar_t* value) const;
    std::string LoadSavedTokenForIp(const std::string& ip) const;
    void SaveConnectionCredential(const std::string& ip, const std::string& device, const std::string& token) const;
    void ClearSavedTokenForIp(const std::string& ip) const;

    void StartUpdateCheck();
    void OnUpdateAvailableUi();
    void OpenReleasePage();

    void StartConnect(const std::wstring& ip_w, const std::wstring& code_w, bool from_reconnect = false);
    void CancelConnectOrReconnect(const std::wstring& status_msg);
    void ManualDisconnectToUi();
    void TearDownVideoSession();
    void OnConnectedUi();
    void OnDisconnectedUi();
    void StartDecodeThread();
    void StopDecodeThread();
    void DecodeThreadLoop();
    bool RecreateRenderer();
    void HandleIncomingFrame();
    void EnterFullscreen();
    void ToggleFullscreen();
    void ExitFullscreen();
    void EnterGameMode();
    void ExitGameMode();
    void EnterPointerLock();
    void ExitPointerLock();
    void UpdatePointerLockClip();
    void HandleLockedMouseMove(int px, int py);
    int FindFreeFireStrokeId() const;
    void EnterEditMode();
    void ExitEditMode();
    void SyncEditOverlay();
    void SetEditNotice(const std::string& msg);
    bool SaveKeyConfigAndNotify(const std::string& ok_notice);
    int HitTestEditTarget(int px, int py, const LetterboxRect& lb, bool& out_is_joystick) const;
    enum class EditDragKind { None, KeyMarker, JoystickCenter };
    void HandleEditLeftDown(int px, int py);
    void HandleEditMouseMove(int px, int py);
    void HandleEditLeftUp(int px, int py);
    void SaveEditDragConfig(EditDragKind kind);
    void CommitInterruptedEditDrag();
    void HandleEditRightDown(int px, int py);
    void HandleEditWheel(int delta, bool ctrl);
    bool HandleEditBindKey(UINT vk);
    bool HandleKeyDownMessage(UINT wp, LPARAM lp, bool is_sys);
    bool HandleKeyUpMessage(UINT wp, LPARAM lp, bool is_sys);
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
    HFONT link_font_ = nullptr;
    HBRUSH bg_brush_ = nullptr;

    HWND lbl_heading_ = nullptr;
    HWND lbl_devices_ = nullptr;
    HWND list_devices_ = nullptr;
    HWND lbl_ip_ = nullptr;
    HWND edit_ip_ = nullptr;
    HWND lbl_code_ = nullptr;
    HWND edit_code_ = nullptr;
    HWND btn_connect_ = nullptr;
    HWND lbl_status_ = nullptr;
    HWND lbl_update_ = nullptr;

    std::shared_ptr<UpdateCheckContext> update_ctx_;
    bool update_available_ = false;
    bool update_menu_added_ = false;
    bool disconnect_menu_added_ = false;
    std::string update_version_;
    std::string update_url_;

    Mode mode_ = Mode::Connect;
    bool connecting_ = false;
    bool reconnecting_ = false;
    bool manual_disconnect_ = false;
    bool last_connect_used_token_ = false;
    int reconnect_attempt_ = 0;
    std::chrono::steady_clock::time_point reconnect_started_at_{};
    std::chrono::steady_clock::time_point connected_at_{};
    uint64_t session_gen_ = 0;
    std::string active_ip_;
    std::string active_token_;
    MdnsBrowser mdns_;
    std::vector<DiscoveredDevice> ui_devices_;

    std::wstring ini_path_;
    std::wstring keys_ini_path_;
    GameKeyConfig game_cfg_;
    bool game_mode_ = false;
    bool pointer_locked_ = false;
    bool cursor_hidden_ = false;
    bool aim_stroke_active_ = false;
    double aim_x_ = kAimOriginX;
    double aim_y_ = kAimOriginY;
    bool locked_fire_active_ = false;
    int locked_fire_id_ = -1;
    bool wasd_down_[4]{};

    bool edit_mode_ = false;
    bool pre_edit_game_mode_ = false;
    int edit_selected_idx_ = -1;
    bool edit_awaiting_new_ = false;
    double edit_pending_x_ = 0.5;
    double edit_pending_y_ = 0.5;
    EditDragKind edit_dragging_ = EditDragKind::None;
    int edit_drag_start_px_ = 0;
    int edit_drag_start_py_ = 0;
    bool edit_drag_moved_ = false;
    std::string edit_notice_;
    std::chrono::steady_clock::time_point edit_notice_until_{};

    // Shared with network/decoder thread.
    std::mutex state_mu_;
    uint64_t pending_connected_gen_ = 0;
    HelloInfo pending_hello_;
    uint64_t pending_disconnected_gen_ = 0;
    DisconnectKind pending_disconnect_kind_ = DisconnectKind::Normal;
    std::string pending_disconnect_reason_;

    NetClient net_;
    WasapiAudioPlayer audio_;
    bool audio_expected_ = false;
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
        ip_to_fill = ReadIniValue(L"Connection", L"LastIP");
    }
    SetWindowTextW(edit_ip_, ip_to_fill.c_str());

    if (!init_code.empty()) {
        SetWindowTextW(edit_code_, init_code.c_str());
    }

    HMENU sys_menu = GetSystemMenu(hwnd_, FALSE);
    if (sys_menu && !disconnect_menu_added_) {
        AppendMenuW(sys_menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(sys_menu, MF_STRING | MF_GRAYED, IDM_DISCONNECT,
                    Utf8ToUtf16("断开连接 (回到连接界面)").c_str());
        disconnect_menu_added_ = true;
    }

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    mdns_.Start(hwnd_, WM_APP_DEVICES_UPDATED);
    RefreshDeviceListUi();
    StartUpdateCheck();

    std::string saved_token;
    if (!ip_to_fill.empty() && init_code.empty()) {
        saved_token = LoadSavedTokenForIp(Utf16ToUtf8(ip_to_fill.c_str()));
    }

    if (auto_connect && !ip_to_fill.empty() && !init_code.empty()) {
        StartConnect(ip_to_fill, init_code);
    } else if (!auto_connect && !ip_to_fill.empty() && !saved_token.empty()) {
        SetStatusText(L"Saved device & token found, auto-connecting...");
        StartConnect(ip_to_fill, L"");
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
    link_font_ = CreateFontW(
        -14, 0, 0, 0, FW_NORMAL, FALSE, TRUE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    lbl_heading_ = CreateWindowExW(0, L"STATIC", L"LanMirror",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   0, 0, 100, 28, hwnd_, nullptr, hinst_, nullptr);
    lbl_devices_ = CreateWindowExW(0, L"STATIC",
                                   L"Discovered LAN Devices (click to fill IP):",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   0, 0, 100, 20, hwnd_, nullptr, hinst_, nullptr);
    list_devices_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                    0, 0, 100, 80, hwnd_,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DEVICE_LIST)),
                                    hinst_, nullptr);
    lbl_ip_ = CreateWindowExW(0, L"STATIC", L"Phone IP Address:",
                              WS_CHILD | WS_VISIBLE | SS_LEFT,
                              0, 0, 100, 20, hwnd_, nullptr, hinst_, nullptr);
    edit_ip_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                               0, 0, 100, 26, hwnd_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_IP_EDIT)),
                               hinst_, nullptr);
    lbl_code_ = CreateWindowExW(0, L"STATIC", L"Pairing Code (blank if paired):",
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
    lbl_update_ = CreateWindowExW(0, L"STATIC", L"",
                                  WS_CHILD | SS_LEFT | SS_NOTIFY,
                                  0, 0, 100, 22, hwnd_,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_UPDATE_LINK)),
                                  hinst_, nullptr);

    SendMessageW(lbl_heading_, WM_SETFONT, reinterpret_cast<WPARAM>(title_font_), TRUE);
    for (HWND h : {lbl_devices_, list_devices_, lbl_ip_, edit_ip_, lbl_code_, edit_code_, btn_connect_, lbl_status_}) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
    }
    SendMessageW(lbl_update_, WM_SETFONT, reinterpret_cast<WPARAM>(link_font_), TRUE);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    LayoutConnectControls(rc.right - rc.left, rc.bottom - rc.top);
}

void LanMirrorApp::LayoutConnectControls(int client_w, int client_h) {
    int pad_x = 28;
    int field_w = std::max(180, std::min(380, client_w - pad_x * 2));
    int start_x = std::max(12, (client_w - field_w) / 2);
    int content_h = update_available_ ? 364 : 336;
    int y = std::max(14, (client_h - content_h) / 2);

    MoveWindow(lbl_heading_, start_x, y, field_w, 28, TRUE);
    y += 36;
    MoveWindow(lbl_devices_, start_x, y, field_w, 20, TRUE);
    y += 22;
    MoveWindow(list_devices_, start_x, y, field_w, 82, TRUE);
    y += 92;
    MoveWindow(lbl_ip_, start_x, y, field_w, 20, TRUE);
    y += 22;
    MoveWindow(edit_ip_, start_x, y, field_w, 28, TRUE);
    y += 36;
    MoveWindow(lbl_code_, start_x, y, field_w, 20, TRUE);
    y += 22;
    MoveWindow(edit_code_, start_x, y, field_w, 28, TRUE);
    y += 36;
    MoveWindow(btn_connect_, start_x, y, field_w, 32, TRUE);
    y += 40;
    MoveWindow(lbl_status_, start_x, y, field_w, 36, TRUE);
    y += 38;
    if (lbl_update_) {
        MoveWindow(lbl_update_, start_x, y, field_w, 22, TRUE);
    }
}

void LanMirrorApp::ShowConnectControls(bool show) {
    int cmd = show ? SW_SHOW : SW_HIDE;
    for (HWND h : {lbl_heading_, lbl_devices_, list_devices_, lbl_ip_, edit_ip_, lbl_code_, edit_code_, btn_connect_, lbl_status_}) {
        if (h) ShowWindow(h, cmd);
    }
    if (lbl_update_) {
        ShowWindow(lbl_update_, (show && update_available_) ? SW_SHOW : SW_HIDE);
    }
}

void LanMirrorApp::SetConnectUiBusy(bool busy, const wchar_t* btn_label) {
    EnableWindow(list_devices_, busy ? FALSE : TRUE);
    EnableWindow(edit_ip_, busy ? FALSE : TRUE);
    EnableWindow(edit_code_, busy ? FALSE : TRUE);
    EnableWindow(btn_connect_, TRUE);
    SetWindowTextW(btn_connect_, btn_label);
}

void LanMirrorApp::RefreshDeviceListUi() {
    if (!list_devices_) return;
    ui_devices_ = mdns_.GetDevices();
    SendMessageW(list_devices_, LB_RESETCONTENT, 0, 0);

    if (ui_devices_.empty()) {
        const wchar_t* hint = mdns_.IsSupported()
                                  ? L"(Searching LAN devices via _lanmirror._tcp.local...)"
                                  : L"(DNS-SD unavailable on this Windows version)";
        SendMessageW(list_devices_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(hint));
        return;
    }

    for (const auto& dev : ui_devices_) {
        std::string label = dev.display_name + " (" + dev.ip + ")";
        std::wstring label_w = Utf8ToUtf16(label);
        SendMessageW(list_devices_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label_w.c_str()));
    }
}

void LanMirrorApp::OnDeviceSelectedUi(bool auto_connect) {
    if (!list_devices_ || connecting_ || reconnecting_ || ui_devices_.empty()) return;
    LRESULT sel = SendMessageW(list_devices_, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR) return;
    size_t idx = static_cast<size_t>(sel);
    if (idx >= ui_devices_.size()) return;

    const auto& dev = ui_devices_[idx];
    std::wstring ip_w = Utf8ToUtf16(dev.ip);
    SetWindowTextW(edit_ip_, ip_w.c_str());

    std::string tok = LoadSavedTokenForIp(dev.ip);
    if (auto_connect) {
        wchar_t code_buf[64]{};
        GetWindowTextW(edit_code_, code_buf, 64);
        std::wstring code_w = TrimWide(code_buf);
        if (!code_w.empty() || !tok.empty()) {
            StartConnect(ip_w, code_w);
            return;
        }
    }

    if (!tok.empty()) {
        SetStatusText(Utf8ToUtf16("Selected " + dev.display_name + " (" + dev.ip + ") - paired token saved."));
    } else {
        SetStatusText(Utf8ToUtf16("Selected " + dev.display_name + " (" + dev.ip + ") - enter pairing code."));
        SetFocus(edit_code_);
    }
}

std::wstring LanMirrorApp::ReadIniValue(const wchar_t* section, const wchar_t* key) const {
    wchar_t buf[512]{};
    GetPrivateProfileStringW(section, key, L"", buf, 512, ini_path_.c_str());
    return TrimWide(buf);
}

void LanMirrorApp::WriteIniValue(const wchar_t* section, const wchar_t* key, const wchar_t* value) const {
    WritePrivateProfileStringW(section, key, value, ini_path_.c_str());
}

std::string LanMirrorApp::LoadSavedTokenForIp(const std::string& ip) const {
    if (ip.empty()) return {};
    std::wstring ip_w = Utf8ToUtf16(ip);
    std::wstring tok_w = ReadIniValue(L"Tokens", ip_w.c_str());
    if (!tok_w.empty()) {
        return Utf16ToUtf8(tok_w.c_str());
    }
    std::wstring last_ip = ReadIniValue(L"Connection", L"LastIP");
    if (last_ip == ip_w) {
        tok_w = ReadIniValue(L"Connection", L"Token");
        if (!tok_w.empty()) {
            return Utf16ToUtf8(tok_w.c_str());
        }
    }
    return {};
}

void LanMirrorApp::SaveConnectionCredential(const std::string& ip, const std::string& device, const std::string& token) const {
    if (ip.empty()) return;
    std::wstring ip_w = Utf8ToUtf16(ip);
    WriteIniValue(L"Connection", L"LastIP", ip_w.c_str());
    if (!device.empty()) {
        WriteIniValue(L"Connection", L"LastDevice", Utf8ToUtf16(device).c_str());
    }
    if (!token.empty()) {
        std::wstring tok_w = Utf8ToUtf16(token);
        WriteIniValue(L"Connection", L"Token", tok_w.c_str());
        WriteIniValue(L"Tokens", ip_w.c_str(), tok_w.c_str());
    }
}

void LanMirrorApp::ClearSavedTokenForIp(const std::string& ip) const {
    if (ip.empty()) return;
    std::wstring ip_w = Utf8ToUtf16(ip);
    WriteIniValue(L"Tokens", ip_w.c_str(), nullptr);
    if (ReadIniValue(L"Connection", L"LastIP") == ip_w) {
        WriteIniValue(L"Connection", L"Token", nullptr);
    }
}

void LanMirrorApp::StartUpdateCheck() {
    if (!hwnd_) return;
    update_ctx_ = std::make_shared<UpdateCheckContext>();
    update_ctx_->hwnd = hwnd_;

    std::thread([ctx = update_ctx_]() {
        UpdateInfo info;
        if (!FetchLatestReleaseSync(info)) {
            return;
        }
        std::lock_guard<std::mutex> lk(ctx->mu);
        if (!ctx->cancelled && ctx->hwnd) {
            ctx->has_update = true;
            ctx->info = std::move(info);
            PostMessageW(ctx->hwnd, WM_APP_UPDATE_AVAILABLE, 0, 0);
        }
    }).detach();
}

void LanMirrorApp::OnUpdateAvailableUi() {
    if (!update_ctx_) return;
    UpdateInfo info;
    {
        std::lock_guard<std::mutex> lk(update_ctx_->mu);
        if (!update_ctx_->has_update) return;
        info = update_ctx_->info;
    }

    update_available_ = true;
    update_version_ = std::move(info.version);
    update_url_ = std::move(info.html_url);

    if (lbl_update_) {
        std::string text = "发现新版本 " + update_version_ + "（点击打开 Release 页）";
        SetWindowTextW(lbl_update_, Utf8ToUtf16(text).c_str());
        if (mode_ == Mode::Connect) {
            ResizeWindowForClient(kConnectClientW, ConnectClientHeight());
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            LayoutConnectControls(rc.right - rc.left, rc.bottom - rc.top);
            ShowWindow(lbl_update_, SW_SHOW);
        }
    }

    HMENU sys_menu = GetSystemMenu(hwnd_, FALSE);
    if (sys_menu && !update_menu_added_) {
        std::string menu_label = "打开新版本 Release 页 (" + update_version_ + ")";
        AppendMenuW(sys_menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(sys_menu, MF_STRING, IDM_OPEN_RELEASE, Utf8ToUtf16(menu_label).c_str());
        update_menu_added_ = true;
    }

    UpdateTitleBar();
}

void LanMirrorApp::OpenReleasePage() {
    if (!update_available_ || update_url_.empty()) return;
    std::wstring url_w = Utf8ToUtf16(update_url_);
    if (!url_w.empty()) {
        ShellExecuteW(hwnd_, L"open", url_w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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

void LanMirrorApp::StartConnect(const std::wstring& ip_w, const std::wstring& code_w, bool from_reconnect) {
    if (connecting_ || mode_ == Mode::Video) return;

    std::wstring trimmed_ip = TrimWide(ip_w);
    std::wstring trimmed_code = TrimWide(code_w);
    if (trimmed_ip.empty()) {
        SetStatusText(L"Please enter phone IP address.");
        SetFocus(edit_ip_);
        return;
    }

    std::string ip_utf8 = Utf16ToUtf8(trimmed_ip.c_str());
    std::string code_utf8 = Utf16ToUtf8(trimmed_code.c_str());
    std::string token_utf8;

    if (code_utf8.empty()) {
        if (from_reconnect && !active_token_.empty()) {
            token_utf8 = active_token_;
        } else {
            token_utf8 = LoadSavedTokenForIp(ip_utf8);
        }
        if (token_utf8.empty()) {
            SetStatusText(L"Please enter 6-digit pairing code.");
            SetFocus(edit_code_);
            return;
        }
    }

    if (!from_reconnect) {
        reconnecting_ = false;
        reconnect_attempt_ = 0;
        reconnect_started_at_ = std::chrono::steady_clock::time_point{};
        KillTimer(hwnd_, IDT_RECONNECT);
    }

    connecting_ = true;
    manual_disconnect_ = false;
    active_ip_ = ip_utf8;
    if (!token_utf8.empty()) {
        active_token_ = token_utf8;
    } else if (!from_reconnect) {
        active_token_.clear();
    }
    last_connect_used_token_ = !token_utf8.empty();

    SetConnectUiBusy(true, L"Cancel");
    if (from_reconnect) {
        SetStatusText(L"Reconnecting to " + trimmed_ip + L"...");
    } else if (last_connect_used_token_) {
        SetStatusText(L"Connecting to " + trimmed_ip + L" (using saved token)...");
    } else {
        SetStatusText(L"Connecting to " + trimmed_ip + L"...");
    }

    WriteIniValue(L"Connection", L"LastIP", trimmed_ip.c_str());

    au_mailbox_.Reset();
    mailbox_.Clear();
    audio_.Stop();
    audio_expected_ = false;

    uint64_t gen = ++session_gen_;

    NetCallbacks cb;
    cb.on_connected = [this, gen](const HelloInfo& info) {
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            pending_connected_gen_ = gen;
            pending_hello_ = info;
        }
        PostMessageW(hwnd_, WM_APP_CONNECTED, 0, 0);
    };
    cb.on_disconnected = [this, gen](DisconnectKind kind, const std::string& reason) {
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            pending_disconnected_gen_ = gen;
            pending_disconnect_kind_ = kind;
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
    cb.on_audio_frame = [this](const uint8_t* data, size_t len, uint64_t) {
        audio_.PushPcm(data, len);
    };

    net_.Start(ip_utf8, code_utf8, token_utf8, std::move(cb));
}

void LanMirrorApp::CancelConnectOrReconnect(const std::wstring& status_msg) {
    manual_disconnect_ = true;
    reconnecting_ = false;
    reconnect_attempt_ = 0;
    reconnect_started_at_ = std::chrono::steady_clock::time_point{};
    KillTimer(hwnd_, IDT_RECONNECT);
    ++session_gen_;

    net_.Stop();
    connecting_ = false;

    SetConnectUiBusy(false, L"Connect");
    SetStatusText(status_msg);
    SetFocus(edit_code_);
}

void LanMirrorApp::TearDownVideoSession() {
    KillTimer(hwnd_, IDT_STATS_1S);
    ExitPointerLock();
    edit_mode_ = false;
    pre_edit_game_mode_ = false;
    edit_selected_idx_ = -1;
    edit_awaiting_new_ = false;
    edit_dragging_ = EditDragKind::None;
    edit_notice_.clear();
    game_mode_ = false;
    ReleaseAllActiveStrokes();
    text_buffer_.clear();
    high_surrogate_ = 0;

    if (fullscreen_) {
        ExitFullscreen();
    }

    audio_.Stop();
    audio_expected_ = false;
    StopDecodeThread();
    mailbox_.Clear();
    renderer_.Shutdown();

    HMENU sys_menu = GetSystemMenu(hwnd_, FALSE);
    if (sys_menu) {
        EnableMenuItem(sys_menu, IDM_DISCONNECT, MF_BYCOMMAND | MF_GRAYED);
    }
}

void LanMirrorApp::ManualDisconnectToUi() {
    if (mode_ != Mode::Video && !connecting_ && !reconnecting_) return;
    manual_disconnect_ = true;
    reconnecting_ = false;
    reconnect_attempt_ = 0;
    reconnect_started_at_ = std::chrono::steady_clock::time_point{};
    KillTimer(hwnd_, IDT_RECONNECT);
    ++session_gen_;

    if (mode_ == Mode::Video) {
        TearDownVideoSession();
    }
    net_.Stop();
    connecting_ = false;
    mode_ = Mode::Connect;

    ResizeWindowForClient(kConnectClientW, ConnectClientHeight());
    ShowConnectControls(true);
    SetConnectUiBusy(false, L"Connect");
    mdns_.Start(hwnd_, WM_APP_DEVICES_UPDATED);
    RefreshDeviceListUi();
    SetStatusText(L"Disconnected.");
    UpdateTitleBar();
    InvalidateRect(hwnd_, nullptr, TRUE);
    SetFocus(edit_code_);
}

void LanMirrorApp::OnConnectedUi() {
    HelloInfo info;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        gen = pending_connected_gen_;
        info = pending_hello_;
    }
    if (gen != session_gen_) {
        return;
    }

    connecting_ = false;
    reconnecting_ = false;
    connected_at_ = std::chrono::steady_clock::now();
    KillTimer(hwnd_, IDT_RECONNECT);

    mode_ = Mode::Video;
    device_name_ = info.device.empty() ? "Android" : info.device;
    phone_w_ = info.width > 0 ? info.width : 1080;
    phone_h_ = info.height > 0 ? info.height : 1920;
    video_w_ = 0;
    video_h_ = 0;
    text_buffer_.clear();
    high_surrogate_ = 0;

    if (!info.token.empty()) {
        active_token_ = info.token;
        SaveConnectionCredential(active_ip_, device_name_, active_token_);
    } else {
        active_token_.clear();
        SaveConnectionCredential(active_ip_, device_name_, "");
    }
    SetWindowTextW(edit_code_, L"");
    mdns_.Stop();

    ShowConnectControls(false);
    ResizeWindowForVideoAspect(phone_w_, phone_h_);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (!renderer_.Init(hwnd_, rc.right - rc.left, rc.bottom - rc.top)) {
        net_.Stop();
        audio_.Stop();
        audio_expected_ = false;
        StopDecodeThread();
        mailbox_.Clear();
        mode_ = Mode::Connect;
        ResizeWindowForClient(kConnectClientW, ConnectClientHeight());
        ShowConnectControls(true);
        SetConnectUiBusy(false, L"Connect");
        mdns_.Start(hwnd_, WM_APP_DEVICES_UPDATED);
        RefreshDeviceListUi();
        SetStatusText(L"Failed to initialize D3D11 renderer.");
        MessageBoxW(hwnd_, L"Failed to initialize Direct3D 11 renderer.", L"LanMirror", MB_OK | MB_ICONERROR);
        return;
    }

    HMENU sys_menu = GetSystemMenu(hwnd_, FALSE);
    if (sys_menu) {
        EnableMenuItem(sys_menu, IDM_DISCONNECT, MF_BYCOMMAND | MF_ENABLED);
    }

    audio_expected_ = info.audio;
    if (info.audio) {
        audio_.Start();
    } else {
        audio_.Stop();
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
    uint64_t gen = 0;
    DisconnectKind kind = DisconnectKind::Normal;
    std::string reason;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        gen = pending_disconnected_gen_;
        kind = pending_disconnect_kind_;
        reason = pending_disconnect_reason_;
    }
    if (gen != session_gen_) {
        return;
    }
    if (reason.empty()) {
        reason = "Disconnected.";
    }

    bool was_video = (mode_ == Mode::Video);
    if (was_video) {
        TearDownVideoSession();
        if (reconnect_attempt_ > 0 &&
            (std::chrono::steady_clock::now() - connected_at_) >= kStableConnectionResetDuration) {
            reconnect_attempt_ = 0;
            reconnect_started_at_ = std::chrono::steady_clock::time_point{};
        }
    }

    net_.Stop();
    connecting_ = false;
    mode_ = Mode::Connect;

    ResizeWindowForClient(kConnectClientW, ConnectClientHeight());
    ShowConnectControls(true);
    mdns_.Start(hwnd_, WM_APP_DEVICES_UPDATED);
    RefreshDeviceListUi();

    if (manual_disconnect_) {
        reconnecting_ = false;
        reconnect_attempt_ = 0;
        reconnect_started_at_ = std::chrono::steady_clock::time_point{};
        SetConnectUiBusy(false, L"Connect");
        SetStatusText(L"Disconnected.");
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, TRUE);
        SetFocus(edit_code_);
        return;
    }

    if (kind == DisconnectKind::HandshakeRejected && last_connect_used_token_) {
        ClearSavedTokenForIp(active_ip_);
        active_token_.clear();
        reconnecting_ = false;
        reconnect_attempt_ = 0;
        reconnect_started_at_ = std::chrono::steady_clock::time_point{};
        KillTimer(hwnd_, IDT_RECONNECT);
        SetConnectUiBusy(false, L"Connect");
        SetStatusText(L"Saved token was rejected or expired. Please enter pairing code.");
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, TRUE);
        SetFocus(edit_code_);
        return;
    }

    bool should_reconnect = !active_token_.empty() &&
                            (kind == DisconnectKind::StreamLost ||
                             (reconnecting_ && kind == DisconnectKind::ConnectFailed));
    if (should_reconnect) {
        auto now = std::chrono::steady_clock::now();
        if (reconnect_attempt_ == 0 ||
            reconnect_started_at_ == std::chrono::steady_clock::time_point{}) {
            reconnect_started_at_ = now;
        }
        bool limit_reached = (reconnect_attempt_ >= kMaxReconnectAttempts) ||
                             ((now - reconnect_started_at_) >= kMaxReconnectDuration);
        if (!limit_reached) {
            static constexpr int kBackoffSecs[] = {1, 2, 4};
            int idx = std::min(reconnect_attempt_, 2);
            int wait_sec = kBackoffSecs[idx];
            ++reconnect_attempt_;
            reconnecting_ = true;

            SetConnectUiBusy(true, L"Cancel");
            std::wstring reason_w = Utf8ToUtf16(reason);
            SetStatusText(reason_w + L" Reconnecting in " + std::to_wstring(wait_sec) +
                          L"s (attempt " + std::to_wstring(reconnect_attempt_) +
                          L"/" + std::to_wstring(kMaxReconnectAttempts) + L")...");
            UpdateTitleBar();
            InvalidateRect(hwnd_, nullptr, TRUE);
            SetTimer(hwnd_, IDT_RECONNECT, static_cast<UINT>(wait_sec * 1000), nullptr);
            return;
        }

        reconnecting_ = false;
        reconnect_attempt_ = 0;
        reconnect_started_at_ = std::chrono::steady_clock::time_point{};
        KillTimer(hwnd_, IDT_RECONNECT);
        SetConnectUiBusy(false, L"Connect");

        std::wstring reason_w = Utf8ToUtf16(reason);
        std::wstring limit_msg = reason_w + L" Auto-reconnect stopped after reaching limit (" +
                                 std::to_wstring(kMaxReconnectAttempts) +
                                 L" attempts / 2 min). Click Connect to retry.";
        SetStatusText(limit_msg);
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, TRUE);
        if (was_video) {
            MessageBoxW(hwnd_, limit_msg.c_str(), L"LanMirror - Disconnected", MB_OK | MB_ICONINFORMATION);
        }
        SetFocus(edit_code_);
        return;
    }

    reconnecting_ = false;
    reconnect_attempt_ = 0;
    reconnect_started_at_ = std::chrono::steady_clock::time_point{};
    SetConnectUiBusy(false, L"Connect");

    std::wstring reason_w = Utf8ToUtf16(reason);
    SetStatusText(reason_w);
    UpdateTitleBar();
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

void LanMirrorApp::EnterFullscreen() {
    if (mode_ != Mode::Video || fullscreen_ || !hwnd_) return;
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
    if (pointer_locked_) {
        UpdatePointerLockClip();
    }
}

void LanMirrorApp::ToggleFullscreen() {
    if (mode_ != Mode::Video) return;
    if (fullscreen_) {
        ExitFullscreen();
    } else {
        EnterFullscreen();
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
    if (pointer_locked_) {
        UpdatePointerLockClip();
    }
}

void LanMirrorApp::EnterGameMode() {
    if (mode_ != Mode::Video || game_mode_ || edit_mode_) return;
    WriteDefaultGameKeyConfigIfMissing(keys_ini_path_);
    if (!fullscreen_) {
        EnterFullscreen();
    }
    game_mode_ = true;
    text_buffer_.clear();
    high_surrogate_ = 0;
    for (bool& d : wasd_down_) d = false;
    for (auto& kb : game_cfg_.keys) kb.pressed = false;
    EnterPointerLock();
    UpdateTitleBar();
}

void LanMirrorApp::ExitGameMode() {
    if (!game_mode_) return;
    ExitPointerLock();
    game_mode_ = false;
    ReleaseAllActiveStrokes();
    ExitFullscreen();
    UpdateTitleBar();
}

void LanMirrorApp::UpdatePointerLockClip() {
    if (!pointer_locked_ || !hwnd_) return;
    RECT rc{};
    if (!GetClientRect(hwnd_, &rc)) return;
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    if (cw < 4 || ch < 4) return;
    POINT tl{rc.left, rc.top};
    POINT br{rc.right, rc.bottom};
    ClientToScreen(hwnd_, &tl);
    ClientToScreen(hwnd_, &br);
    RECT clip{tl.x, tl.y, br.x, br.y};
    ClipCursor(&clip);
}

void LanMirrorApp::EnterPointerLock() {
    if (mode_ != Mode::Video || !game_mode_ || edit_mode_ || pointer_locked_ || !hwnd_) {
        return;
    }
    RECT rc{};
    if (!GetClientRect(hwnd_, &rc)) return;
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    if (cw < 4 || ch < 4) return;

    if (strokes_[kMouseStrokeId].active) {
        if (GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        EndStroke(kMouseStrokeId, strokes_[kMouseStrokeId].last_x, strokes_[kMouseStrokeId].last_y);
    }

    // Discard stale queued mouse moves prior to centering so lock entry does not jump.
    MSG stale{};
    while (PeekMessageW(&stale, hwnd_, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {}

    POINT center_scr{cw / 2, ch / 2};
    ClientToScreen(hwnd_, &center_scr);
    SetCursorPos(center_scr.x, center_scr.y);

    pointer_locked_ = true;
    aim_stroke_active_ = false;
    aim_x_ = kAimOriginX;
    aim_y_ = kAimOriginY;
    locked_fire_active_ = false;
    locked_fire_id_ = -1;

    UpdatePointerLockClip();
    if (!cursor_hidden_) {
        ShowCursor(FALSE);
        cursor_hidden_ = true;
    }
    UpdateTitleBar();
}

void LanMirrorApp::ExitPointerLock() {
    bool was_locked = pointer_locked_;
    pointer_locked_ = false;
    ClipCursor(nullptr);
    if (cursor_hidden_) {
        ShowCursor(TRUE);
        cursor_hidden_ = false;
    }
    if (hwnd_) {
        KillTimer(hwnd_, IDT_AIM_IDLE);
    }
    if (locked_fire_active_) {
        EndStroke(locked_fire_id_, kLockedFireX, kLockedFireY);
        locked_fire_active_ = false;
        locked_fire_id_ = -1;
    }
    if (aim_stroke_active_) {
        EndStroke(kMouseStrokeId, aim_x_, aim_y_);
        aim_stroke_active_ = false;
    }
    if (was_locked) {
        UpdateTitleBar();
    }
}

int LanMirrorApp::FindFreeFireStrokeId() const {
    for (int id = kMaxKeyStrokeId; id >= kFirstKeyStrokeId; --id) {
        bool used = false;
        for (const auto& kb : game_cfg_.keys) {
            if (kb.id == id) {
                used = true;
                break;
            }
        }
        if (!used) {
            return id;
        }
    }
    // All key slots 2..9 are occupied; fall back to short press on id 0.
    return kMouseStrokeId;
}

void LanMirrorApp::HandleLockedMouseMove(int px, int py) {
    if (!pointer_locked_ || !hwnd_) return;
    RECT rc{};
    if (!GetClientRect(hwnd_, &rc)) return;
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    if (cw < 4 || ch < 4) return;

    int cx = cw / 2;
    int cy = ch / 2;
    int dx = px - cx;
    int dy = py - cy;
    if (dx == 0 && dy == 0) {
        return;
    }

    POINT center_scr{cx, cy};
    ClientToScreen(hwnd_, &center_scr);
    SetCursorPos(center_scr.x, center_scr.y);

    // If left click fell back to id 0 and is currently held down, keep id 0 for firing.
    if (locked_fire_active_ && locked_fire_id_ == kMouseStrokeId) {
        return;
    }

    LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
    double scale_w = static_cast<double>(lb.w > 0 ? lb.w : cw);
    double scale_h = static_cast<double>(lb.h > 0 ? lb.h : ch);
    double dnx = (static_cast<double>(dx) / scale_w) * game_cfg_.mouse_sensitivity;
    double dny = (static_cast<double>(dy) / scale_h) * game_cfg_.mouse_sensitivity;

    if (!aim_stroke_active_) {
        aim_x_ = kAimOriginX;
        aim_y_ = kAimOriginY;
        StartStroke(kMouseStrokeId, aim_x_, aim_y_);
        aim_stroke_active_ = true;
    }

    double next_x = aim_x_ + dnx;
    double next_y = aim_y_ + dny;

    if (next_x <= kAimClampMin || next_x >= kAimClampMax ||
        next_y <= kAimClampMin || next_y >= kAimClampMax) {
        double edge_x = std::clamp(next_x, kAimClampMin, kAimClampMax);
        double edge_y = std::clamp(next_y, kAimClampMin, kAimClampMax);
        EndStroke(kMouseStrokeId, edge_x, edge_y);

        aim_x_ = kAimOriginX;
        aim_y_ = kAimOriginY;
        StartStroke(kMouseStrokeId, aim_x_, aim_y_);

        double over_x = next_x - edge_x;
        double over_y = next_y - edge_y;
        if (over_x != 0.0 || over_y != 0.0) {
            aim_x_ = std::clamp(kAimOriginX + over_x, kAimClampMin + 0.01, kAimClampMax - 0.01);
            aim_y_ = std::clamp(kAimOriginY + over_y, kAimClampMin + 0.01, kAimClampMax - 0.01);
            MoveStroke(kMouseStrokeId, aim_x_, aim_y_);
        }
    } else {
        aim_x_ = next_x;
        aim_y_ = next_y;
        MoveStroke(kMouseStrokeId, aim_x_, aim_y_);
    }

    SetTimer(hwnd_, IDT_AIM_IDLE, kAimIdleTimeoutMs, nullptr);
}

void LanMirrorApp::EnterEditMode() {
    if (mode_ != Mode::Video || edit_mode_) return;
    WriteDefaultGameKeyConfigIfMissing(keys_ini_path_);
    ExitPointerLock();

    pre_edit_game_mode_ = game_mode_;
    if (game_mode_) {
        game_mode_ = false;
        ReleaseAllActiveStrokes();
    } else if (strokes_[kMouseStrokeId].active) {
        if (hwnd_ && GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        EndStroke(kMouseStrokeId, strokes_[kMouseStrokeId].last_x, strokes_[kMouseStrokeId].last_y);
    }

    text_buffer_.clear();
    high_surrogate_ = 0;
    edit_mode_ = true;
    edit_selected_idx_ = -1;
    edit_awaiting_new_ = false;
    edit_dragging_ = EditDragKind::None;
    edit_drag_moved_ = false;
    edit_notice_.clear();
    edit_notice_until_ = std::chrono::steady_clock::time_point{};

    SyncEditOverlay();
    UpdateTitleBar();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LanMirrorApp::ExitEditMode() {
    if (!edit_mode_) return;
    CommitInterruptedEditDrag();
    edit_mode_ = false;
    edit_selected_idx_ = -1;
    edit_awaiting_new_ = false;
    edit_dragging_ = EditDragKind::None;
    edit_drag_moved_ = false;
    edit_notice_.clear();

    bool restore_game_mode = pre_edit_game_mode_;
    pre_edit_game_mode_ = false;
    if (restore_game_mode) {
        game_mode_ = true;
        for (bool& d : wasd_down_) d = false;
        for (auto& kb : game_cfg_.keys) kb.pressed = false;
    }

    renderer_.ClearOverlay();
    if (restore_game_mode) {
        EnterPointerLock();
    }
    UpdateTitleBar();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LanMirrorApp::SyncEditOverlay() {
    if (!edit_mode_) {
        renderer_.ClearOverlay();
        return;
    }
    OverlayState st;
    st.enabled = true;
    st.joy_cx = game_cfg_.joy_cx;
    st.joy_cy = game_cfg_.joy_cy;
    st.joy_radius = game_cfg_.joy_radius;
    st.markers.reserve(game_cfg_.keys.size() + (edit_awaiting_new_ ? 1 : 0));

    for (size_t i = 0; i < game_cfg_.keys.size(); ++i) {
        const auto& kb = game_cfg_.keys[i];
        OverlayMarker m;
        m.x = kb.x;
        m.y = kb.y;
        m.label = FormatKeyLabel(kb.vk);
        m.selected = (static_cast<int>(i) == edit_selected_idx_);
        m.pending = false;
        st.markers.push_back(std::move(m));
    }
    if (edit_awaiting_new_) {
        OverlayMarker pm;
        pm.x = edit_pending_x_;
        pm.y = edit_pending_y_;
        pm.label = "?";
        pm.pending = true;
        st.markers.push_back(std::move(pm));
    }
    renderer_.SetOverlay(std::move(st));
}

void LanMirrorApp::SetEditNotice(const std::string& msg) {
    edit_notice_ = msg;
    edit_notice_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
}

bool LanMirrorApp::SaveKeyConfigAndNotify(const std::string& ok_notice) {
    if (SaveGameKeyConfig(keys_ini_path_, game_cfg_)) {
        SetEditNotice(ok_notice);
        return true;
    }
    SetEditNotice("保存 lanmirror-keys.ini 失败");
    return false;
}

int LanMirrorApp::HitTestEditTarget(int px, int py, const LetterboxRect& lb, bool& out_is_joystick) const {
    out_is_joystick = false;
    if (lb.w <= 0 || lb.h <= 0) return -1;

    constexpr double kKeyHitRadius = 24.0;
    constexpr double kJoyHitRadius = 26.0;

    int best_idx = -1;
    double best_dist = kKeyHitRadius + 1.0;

    for (int i = static_cast<int>(game_cfg_.keys.size()) - 1; i >= 0; --i) {
        const auto& kb = game_cfg_.keys[static_cast<size_t>(i)];
        double kx = static_cast<double>(lb.x) + kb.x * static_cast<double>(lb.w);
        double ky = static_cast<double>(lb.y) + kb.y * static_cast<double>(lb.h);
        double d = std::hypot(static_cast<double>(px) - kx, static_cast<double>(py) - ky);
        if (d <= kKeyHitRadius && d < best_dist) {
            best_dist = d;
            best_idx = i;
        }
    }

    double jx = static_cast<double>(lb.x) + game_cfg_.joy_cx * static_cast<double>(lb.w);
    double jy = static_cast<double>(lb.y) + game_cfg_.joy_cy * static_cast<double>(lb.h);
    double jd = std::hypot(static_cast<double>(px) - jx, static_cast<double>(py) - jy);
    if (jd <= kJoyHitRadius && (best_idx < 0 || jd < best_dist)) {
        out_is_joystick = true;
        return -1;
    }
    return best_idx;
}

void LanMirrorApp::HandleEditLeftDown(int px, int py) {
    LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
    double nx = 0.0, ny = 0.0;
    if (!ClientToNormalized(px, py, lb, false, nx, ny)) {
        return;
    }

    bool is_joy = false;
    int hit_idx = HitTestEditTarget(px, py, lb, is_joy);
    if (is_joy) {
        edit_selected_idx_ = -1;
        edit_awaiting_new_ = false;
        edit_dragging_ = EditDragKind::JoystickCenter;
        edit_drag_start_px_ = px;
        edit_drag_start_py_ = py;
        edit_drag_moved_ = false;
        edit_notice_.clear();
        SetCapture(hwnd_);
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (hit_idx >= 0) {
        edit_selected_idx_ = hit_idx;
        edit_awaiting_new_ = false;
        edit_dragging_ = EditDragKind::KeyMarker;
        edit_drag_start_px_ = px;
        edit_drag_start_py_ = py;
        edit_drag_moved_ = false;
        edit_notice_.clear();
        SetCapture(hwnd_);
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // Clicked empty area -> create new binding at (nx, ny)
    edit_selected_idx_ = -1;
    edit_dragging_ = EditDragKind::None;
    if (static_cast<int>(game_cfg_.keys.size()) >= kMaxKeyBindings) {
        edit_awaiting_new_ = false;
        SetEditNotice("映射已达上限 8 个（id 2..9），请先右键删除一个");
    } else {
        edit_awaiting_new_ = true;
        edit_pending_x_ = nx;
        edit_pending_y_ = ny;
        edit_notice_.clear();
    }
    SyncEditOverlay();
    UpdateTitleBar();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LanMirrorApp::HandleEditMouseMove(int px, int py) {
    if (edit_dragging_ == EditDragKind::None) return;
    LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
    double nx = 0.0, ny = 0.0;
    if (!ClientToNormalized(px, py, lb, true, nx, ny)) return;

    if (!edit_drag_moved_) {
        if (std::abs(px - edit_drag_start_px_) <= 3 && std::abs(py - edit_drag_start_py_) <= 3) {
            return;
        }
        edit_drag_moved_ = true;
    }

    if (edit_dragging_ == EditDragKind::JoystickCenter) {
        game_cfg_.joy_cx = nx;
        game_cfg_.joy_cy = ny;
    } else if (edit_dragging_ == EditDragKind::KeyMarker &&
               edit_selected_idx_ >= 0 &&
               edit_selected_idx_ < static_cast<int>(game_cfg_.keys.size())) {
        game_cfg_.keys[static_cast<size_t>(edit_selected_idx_)].x = nx;
        game_cfg_.keys[static_cast<size_t>(edit_selected_idx_)].y = ny;
    }
    SyncEditOverlay();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LanMirrorApp::SaveEditDragConfig(EditDragKind kind) {
    if (kind == EditDragKind::JoystickCenter) {
        SaveKeyConfigAndNotify("已更新摇杆中心并保存");
    } else if (kind == EditDragKind::KeyMarker &&
               edit_selected_idx_ >= 0 &&
               edit_selected_idx_ < static_cast<int>(game_cfg_.keys.size())) {
        std::string kn = FormatKeyName(game_cfg_.keys[static_cast<size_t>(edit_selected_idx_)].vk);
        SaveKeyConfigAndNotify("已移动 [" + kn + "] 坐标并保存");
    }
}

void LanMirrorApp::CommitInterruptedEditDrag() {
    if (!edit_mode_ || edit_dragging_ == EditDragKind::None) return;
    EditDragKind kind = edit_dragging_;
    bool moved = edit_drag_moved_;
    edit_dragging_ = EditDragKind::None;
    edit_drag_moved_ = false;
    if (hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    if (moved) {
        SaveEditDragConfig(kind);
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void LanMirrorApp::HandleEditLeftUp(int px, int py) {
    if (edit_dragging_ == EditDragKind::None) return;
    EditDragKind kind = edit_dragging_;
    bool moved = edit_drag_moved_;
    edit_dragging_ = EditDragKind::None;
    edit_drag_moved_ = false;
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }

    if (moved) {
        LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
        double nx = 0.0, ny = 0.0;
        if (ClientToNormalized(px, py, lb, true, nx, ny)) {
            if (kind == EditDragKind::JoystickCenter) {
                game_cfg_.joy_cx = nx;
                game_cfg_.joy_cy = ny;
            } else if (kind == EditDragKind::KeyMarker &&
                       edit_selected_idx_ >= 0 &&
                       edit_selected_idx_ < static_cast<int>(game_cfg_.keys.size())) {
                game_cfg_.keys[static_cast<size_t>(edit_selected_idx_)].x = nx;
                game_cfg_.keys[static_cast<size_t>(edit_selected_idx_)].y = ny;
            }
        }
        SaveEditDragConfig(kind);
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void LanMirrorApp::HandleEditRightDown(int px, int py) {
    LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
    bool is_joy = false;
    int hit_idx = HitTestEditTarget(px, py, lb, is_joy);
    if (hit_idx >= 0 && !is_joy) {
        std::string kn = FormatKeyName(game_cfg_.keys[static_cast<size_t>(hit_idx)].vk);
        game_cfg_.keys.erase(game_cfg_.keys.begin() + hit_idx);
        ReassignKeyIds(game_cfg_);
        if (edit_selected_idx_ == hit_idx) {
            edit_selected_idx_ = -1;
        } else if (edit_selected_idx_ > hit_idx) {
            --edit_selected_idx_;
        }
        edit_awaiting_new_ = false;
        SaveKeyConfigAndNotify("已删除 [" + kn + "] 绑定");
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (edit_awaiting_new_ || edit_selected_idx_ >= 0) {
        edit_awaiting_new_ = false;
        edit_selected_idx_ = -1;
        edit_notice_.clear();
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void LanMirrorApp::HandleEditWheel(int delta, bool ctrl) {
    if (delta == 0) return;
    if (ctrl) {
        double step = 0.1 * (static_cast<double>(delta) / 120.0);
        double next = std::clamp(game_cfg_.mouse_sensitivity + step, 0.1, 5.0);
        game_cfg_.mouse_sensitivity = std::round(next * 100.0) / 100.0;
        char sbuf[64];
        std::snprintf(sbuf, sizeof(sbuf), "鼠标灵敏度已调为 %.2f 并保存", game_cfg_.mouse_sensitivity);
        SaveKeyConfigAndNotify(sbuf);
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    double step = 0.01 * (static_cast<double>(delta) / 120.0);
    game_cfg_.joy_radius = std::clamp(game_cfg_.joy_radius + step, 0.03, 0.45);
    char rbuf[64];
    std::snprintf(rbuf, sizeof(rbuf), "摇杆半径已调为 %.2f 并保存", game_cfg_.joy_radius);
    SaveKeyConfigAndNotify(rbuf);
    SyncEditOverlay();
    UpdateTitleBar();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool LanMirrorApp::HandleEditBindKey(UINT vk) {
    vk = NormalizeBindVk(vk);
    if (vk == VK_F10) {
        ExitEditMode();
        return true;
    }
    if (vk == VK_F11) {
        ToggleFullscreen();
        return true;
    }
    if (!edit_awaiting_new_ && edit_selected_idx_ < 0) {
        if (vk == VK_ESCAPE) {
            ExitEditMode();
        }
        return true;
    }

    if (vk == VK_ESCAPE) {
        edit_awaiting_new_ = false;
        edit_selected_idx_ = -1;
        edit_notice_.clear();
        SyncEditOverlay();
        UpdateTitleBar();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }

    if (IsReservedBindKey(vk)) {
        std::string kn = FormatKeyName(vk);
        if (kn.empty()) kn = "该键";
        SetEditNotice("保留键 " + kn + " 不可绑定");
        UpdateTitleBar();
        return true;
    }

    if (!IsBindableVk(vk)) {
        SetEditNotice("该按键不支持绑定，请按其他键");
        UpdateTitleBar();
        return true;
    }

    std::string kn = FormatKeyName(vk);
    if (edit_awaiting_new_) {
        int dup = -1;
        for (int i = 0; i < static_cast<int>(game_cfg_.keys.size()); ++i) {
            if (game_cfg_.keys[static_cast<size_t>(i)].vk == vk) {
                dup = i;
                break;
            }
        }
        if (dup >= 0) {
            game_cfg_.keys[static_cast<size_t>(dup)].x = edit_pending_x_;
            game_cfg_.keys[static_cast<size_t>(dup)].y = edit_pending_y_;
            edit_awaiting_new_ = false;
            edit_selected_idx_ = -1;
            SaveKeyConfigAndNotify("已替换 [" + kn + "] 绑定并保存");
        } else if (static_cast<int>(game_cfg_.keys.size()) >= kMaxKeyBindings) {
            edit_awaiting_new_ = false;
            SetEditNotice("映射已达上限 8 个（id 2..9），请先右键删除一个");
        } else {
            KeyBinding kb{};
            kb.vk = vk;
            kb.x = edit_pending_x_;
            kb.y = edit_pending_y_;
            game_cfg_.keys.push_back(kb);
            ReassignKeyIds(game_cfg_);
            edit_awaiting_new_ = false;
            edit_selected_idx_ = -1;
            SaveKeyConfigAndNotify("已绑定 [" + kn + "] 并保存");
        }
    } else if (edit_selected_idx_ >= 0 &&
               edit_selected_idx_ < static_cast<int>(game_cfg_.keys.size())) {
        size_t idx = static_cast<size_t>(edit_selected_idx_);
        if (game_cfg_.keys[idx].vk == vk) {
            edit_selected_idx_ = -1;
            SetEditNotice("保持 [" + kn + "] 绑定");
        } else {
            int dup = -1;
            for (int i = 0; i < static_cast<int>(game_cfg_.keys.size()); ++i) {
                if (static_cast<size_t>(i) != idx && game_cfg_.keys[static_cast<size_t>(i)].vk == vk) {
                    dup = i;
                    break;
                }
            }
            game_cfg_.keys[idx].vk = vk;
            if (dup >= 0) {
                game_cfg_.keys.erase(game_cfg_.keys.begin() + dup);
            }
            ReassignKeyIds(game_cfg_);
            edit_selected_idx_ = -1;
            if (dup >= 0) {
                SaveKeyConfigAndNotify("已改绑为 [" + kn + "]（旧绑定已替换）并保存");
            } else {
                SaveKeyConfigAndNotify("已改绑为 [" + kn + "] 并保存");
            }
        }
    }

    SyncEditOverlay();
    UpdateTitleBar();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

bool LanMirrorApp::HandleKeyDownMessage(UINT wp, LPARAM lp, bool is_sys) {
    if (mode_ != Mode::Video) return false;
    if (is_sys && wp == VK_F4 && (lp & (1LL << 29)) != 0) {
        return false; // Allow Alt+F4 to close window
    }

    bool is_repeat = (lp & (1LL << 30)) != 0;
    if (edit_mode_) {
        if (!is_repeat) {
            HandleEditBindKey(wp);
        }
        return true;
    }

    if (wp == VK_F10) {
        if (!is_repeat) {
            EnterEditMode();
        }
        return true;
    }
    if (wp == VK_F8 && game_mode_) {
        if (!is_repeat) {
            if (pointer_locked_) {
                ExitPointerLock();
            } else {
                EnterPointerLock();
            }
        }
        return true;
    }
    if (wp == VK_F9) {
        if (!is_repeat) {
            if (game_mode_) {
                ExitGameMode();
            } else {
                EnterGameMode();
            }
        }
        return true;
    }
    if (wp == VK_F11) {
        if (!is_repeat) {
            ToggleFullscreen();
        }
        return true;
    }
    if (wp == VK_ESCAPE) {
        if (!is_repeat) {
            if (game_mode_) {
                ExitGameMode();
                return true;
            }
            if (fullscreen_) {
                ExitFullscreen();
                return true;
            }
        }
        if (pointer_locked_ || game_mode_ || fullscreen_) {
            return true;
        }
    }

    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrl) {
        if (wp == '1' || wp == '2' || wp == '3') {
            if (!is_repeat) {
                if (wp == '1') net_.SendSetProfile("eco");
                else if (wp == '2') net_.SendSetProfile("balanced");
                else net_.SendSetProfile("smooth");
            }
            return true;
        }
        if (!game_mode_) {
            switch (wp) {
                case 'B': SendGlobalAction("back"); return true;
                case 'H': SendGlobalAction("home"); return true;
                case 'R': SendGlobalAction("recents"); return true;
                case 'V': SendClipboardText(); return true;
                default: break;
            }
        }
    }

    if (game_mode_) {
        if (!is_repeat) {
            HandleGameKeyDown(wp);
        }
        return true;
    }
    return false;
}

bool LanMirrorApp::HandleKeyUpMessage(UINT wp, LPARAM lp, bool is_sys) {
    if (mode_ != Mode::Video) return false;
    if (is_sys && wp == VK_F4 && (lp & (1LL << 29)) != 0) {
        return false;
    }
    if (edit_mode_ || wp == VK_F10) {
        return true;
    }
    if (game_mode_) {
        if (wp == VK_F8) {
            return true;
        }
        HandleGameKeyUp(wp);
        return true;
    }
    return false;
}

void LanMirrorApp::ReleaseAllActiveStrokes() {
    if (strokes_[kMouseStrokeId].active && hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    if (hwnd_) {
        KillTimer(hwnd_, IDT_AIM_IDLE);
    }
    aim_stroke_active_ = false;
    locked_fire_active_ = false;
    locked_fire_id_ = -1;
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
    vk = NormalizeBindVk(vk);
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
    vk = NormalizeBindVk(vk);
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
        std::string title = "LanMirror";
        if (update_available_ && !update_version_.empty()) {
            title += " - \xE5\x8F\x91\xE7\x8E\xB0\xE6\x96\xB0\xE7\x89\x88\xE6\x9C\xAC " + update_version_;
        }
        SetWindowTextW(hwnd_, Utf8ToUtf16(title).c_str());
        return;
    }

    if (edit_mode_) {
        if (!edit_notice_.empty() && std::chrono::steady_clock::now() > edit_notice_until_) {
            edit_notice_.clear();
        }
        std::string title = "LanMirror [按键编辑]";
        if (!edit_notice_.empty()) {
            title += " | " + edit_notice_;
        }
        if (edit_awaiting_new_) {
            title += " | 按下要绑定的键，Esc 取消";
        } else if (edit_selected_idx_ >= 0 &&
                   edit_selected_idx_ < static_cast<int>(game_cfg_.keys.size())) {
            std::string kn = FormatKeyName(game_cfg_.keys[static_cast<size_t>(edit_selected_idx_)].vk);
            title += " | 已选中 [" + kn + "]，按新键改绑 / 右键删除 / Esc 取消";
        } else {
            char count_buf[32];
            std::snprintf(count_buf, sizeof(count_buf), " (%d/%d)",
                          static_cast<int>(game_cfg_.keys.size()), kMaxKeyBindings);
            title += count_buf;
            title += " | 点空白新建 点标记改绑/拖拽 右键删 滚轮调半径 Ctrl+滚轮调灵敏度 F10退出";
        }
        SetWindowTextW(hwnd_, Utf8ToUtf16(title).c_str());
        return;
    }

    int disp_w = video_w_ > 0 ? video_w_ : phone_w_;
    int disp_h = video_h_ > 0 ? video_h_ : phone_h_;
    double rtt = net_.GetLastRttMs();
    const char* mode_tag = "";
    if (game_mode_) {
        mode_tag = pointer_locked_
                       ? " [\xE6\xB8\xB8\xE6\x88\x8F\xE6\xA8\xA1\xE5\xBC\x8F] [\xE8\xA7\x86\xE8\xA7\x92\xE9\x94\x81\xE5\xAE\x9A]"
                       : " [\xE6\xB8\xB8\xE6\x88\x8F\xE6\xA8\xA1\xE5\xBC\x8F]";
    }

    const char* audio_tag = "\xE9\x9F\xB3\xE9\xA2\x91: \xE6\x97\xA0"; // 音频: 无
    if (audio_expected_) {
        switch (audio_.GetStatus()) {
            case AudioStatus::Playing:
                audio_tag = "\xE9\x9F\xB3\xE9\xA2\x91: \xE6\x92\xAD\xE6\x94\xBE\xE4\xB8\xAD"; // 音频: 播放中
                break;
            case AudioStatus::Silent:
                audio_tag = "\xE9\x9F\xB3\xE9\xA2\x91: \xE9\x9D\x99\xE9\xBB\x98"; // 音频: 静默
                break;
            case AudioStatus::InitFailed:
                audio_tag = "\xE9\x9F\xB3\xE9\xA2\x91: \xE4\xB8\x8D\xE5\x8F\xAF\xE7\x94\xA8"; // 音频: 不可用
                break;
            case AudioStatus::Disabled:
            default:
                audio_tag = "\xE9\x9F\xB3\xE9\xA2\x91: \xE6\x97\xA0"; // 音频: 无
                break;
        }
    }

    char buf[448];
    if (rtt >= 0.0) {
        std::snprintf(buf, sizeof(buf),
                      "LanMirror%s - %s | %dx%d | %.0f fps | %.2f Mbps | %.1f ms | %s",
                      mode_tag, device_name_.c_str(), disp_w, disp_h,
                      current_fps_, current_mbps_, rtt, audio_tag);
    } else {
        std::snprintf(buf, sizeof(buf),
                      "LanMirror%s - %s | %dx%d | %.0f fps | %.2f Mbps | -- ms | %s",
                      mode_tag, device_name_.c_str(), disp_w, disp_h,
                      current_fps_, current_mbps_, audio_tag);
    }

    std::string title = buf;
    if (!game_mode_ && !text_buffer_.empty()) {
        title += " | Input: " + text_buffer_;
    }
    if (update_available_ && !update_version_.empty()) {
        title += " | \xE5\x8F\x91\xE7\x8E\xB0\xE6\x96\xB0\xE7\x89\x88\xE6\x9C\xAC " + update_version_;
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
            if (reinterpret_cast<HWND>(lp) == lbl_update_) {
                SetTextColor(hdc, RGB(0, 102, 204));
            }
            SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(bg_brush_);
        }

        case WM_SETCURSOR: {
            if (mode_ == Mode::Video && pointer_locked_ && LOWORD(lp) == HTCLIENT) {
                SetCursor(nullptr);
                return TRUE;
            }
            if (mode_ == Mode::Connect && update_available_ &&
                reinterpret_cast<HWND>(wp) == lbl_update_) {
                SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_HAND)));
                return TRUE;
            }
            break;
        }

        case WM_MOVE: {
            if (mode_ == Mode::Video && pointer_locked_) {
                UpdatePointerLockClip();
            }
            break;
        }

        case WM_SIZE: {
            int cw = LOWORD(lp);
            int ch = HIWORD(lp);
            if (wp == SIZE_MINIMIZED) return 0;
            if (mode_ == Mode::Connect) {
                LayoutConnectControls(cw, ch);
            } else {
                if (pointer_locked_) {
                    UpdatePointerLockClip();
                }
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
            if (mode_ == Mode::Connect && id == IDC_UPDATE_LINK && code == STN_CLICKED) {
                OpenReleasePage();
                return 0;
            }
            if (mode_ == Mode::Connect && id == IDC_DEVICE_LIST) {
                if (code == LBN_SELCHANGE) {
                    OnDeviceSelectedUi(false);
                    return 0;
                }
                if (code == LBN_DBLCLK) {
                    OnDeviceSelectedUi(true);
                    return 0;
                }
            }
            if (mode_ == Mode::Connect && id == IDC_CONNECT_BTN && code == BN_CLICKED) {
                if (connecting_ || reconnecting_) {
                    CancelConnectOrReconnect(L"Connection cancelled.");
                    return 0;
                }
                wchar_t ip_buf[256]{};
                wchar_t code_buf[64]{};
                GetWindowTextW(edit_ip_, ip_buf, 256);
                GetWindowTextW(edit_code_, code_buf, 64);
                StartConnect(ip_buf, code_buf);
                return 0;
            }
            if (mode_ == Mode::Connect && id == IDOK && !connecting_ && !reconnecting_) {
                wchar_t ip_buf[256]{};
                wchar_t code_buf[64]{};
                GetWindowTextW(edit_ip_, ip_buf, 256);
                GetWindowTextW(edit_code_, code_buf, 64);
                StartConnect(ip_buf, code_buf);
                return 0;
            }
            break;
        }

        case WM_SYSCOMMAND: {
            UINT cmd = static_cast<UINT>(wp) & 0xFFF0u;
            if (cmd == IDM_OPEN_RELEASE) {
                OpenReleasePage();
                return 0;
            }
            if (cmd == IDM_DISCONNECT) {
                ManualDisconnectToUi();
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

        case WM_APP_UPDATE_AVAILABLE:
            OnUpdateAvailableUi();
            return 0;

        case WM_APP_DEVICES_UPDATED:
            RefreshDeviceListUi();
            return 0;

        case WM_TIMER: {
            if (wp == IDT_RECONNECT) {
                KillTimer(hwnd_, IDT_RECONNECT);
                if (reconnecting_ && !connecting_ && mode_ == Mode::Connect && !active_ip_.empty()) {
                    StartConnect(Utf8ToUtf16(active_ip_), L"", true);
                }
                return 0;
            }
            if (wp == IDT_STATS_1S && mode_ == Mode::Video) {
                auto now = std::chrono::steady_clock::now();
                if (reconnect_attempt_ > 0 &&
                    (now - connected_at_) >= kStableConnectionResetDuration) {
                    reconnect_attempt_ = 0;
                    reconnect_started_at_ = std::chrono::steady_clock::time_point{};
                }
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
            if (wp == IDT_AIM_IDLE && mode_ == Mode::Video) {
                KillTimer(hwnd_, IDT_AIM_IDLE);
                if (aim_stroke_active_) {
                    EndStroke(kMouseStrokeId, aim_x_, aim_y_);
                    aim_stroke_active_ = false;
                }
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
                if (edit_mode_) {
                    HandleEditLeftDown(GetXLParam(lp), GetYLParam(lp));
                    return 0;
                }
                if (pointer_locked_) {
                    if (!locked_fire_active_) {
                        int fire_id = FindFreeFireStrokeId();
                        if (fire_id == kMouseStrokeId && aim_stroke_active_) {
                            KillTimer(hwnd_, IDT_AIM_IDLE);
                            EndStroke(kMouseStrokeId, aim_x_, aim_y_);
                            aim_stroke_active_ = false;
                        }
                        locked_fire_active_ = true;
                        locked_fire_id_ = fire_id;
                        StartStroke(fire_id, kLockedFireX, kLockedFireY);
                    }
                    return 0;
                }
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
            if (mode_ == Mode::Video) {
                if (edit_mode_) {
                    HandleEditMouseMove(GetXLParam(lp), GetYLParam(lp));
                    return 0;
                }
                if (pointer_locked_) {
                    HandleLockedMouseMove(GetXLParam(lp), GetYLParam(lp));
                    return 0;
                }
                if (strokes_[kMouseStrokeId].active) {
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
            }
            break;
        }

        case WM_LBUTTONUP: {
            if (mode_ == Mode::Video) {
                if (edit_mode_) {
                    HandleEditLeftUp(GetXLParam(lp), GetYLParam(lp));
                    return 0;
                }
                if (pointer_locked_) {
                    if (locked_fire_active_) {
                        EndStroke(locked_fire_id_, kLockedFireX, kLockedFireY);
                        locked_fire_active_ = false;
                        locked_fire_id_ = -1;
                    }
                    return 0;
                }
                if (strokes_[kMouseStrokeId].active) {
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
            }
            break;
        }

        case WM_CAPTURECHANGED: {
            if (mode_ == Mode::Video && reinterpret_cast<HWND>(lp) != hwnd_) {
                if (edit_mode_) {
                    CommitInterruptedEditDrag();
                    return 0;
                }
                if (!pointer_locked_ && strokes_[kMouseStrokeId].active) {
                    EndStroke(kMouseStrokeId,
                              strokes_[kMouseStrokeId].last_x,
                              strokes_[kMouseStrokeId].last_y);
                    return 0;
                }
            }
            break;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wp) == WA_INACTIVE && pointer_locked_) {
                ExitPointerLock();
            }
            break;
        }

        case WM_KILLFOCUS: {
            if (mode_ == Mode::Video) {
                ExitPointerLock();
                if (edit_mode_ && edit_dragging_ != EditDragKind::None) {
                    CommitInterruptedEditDrag();
                }
                if (game_mode_) {
                    ReleaseAllActiveStrokes();
                }
            }
            break;
        }

        case WM_RBUTTONDOWN: {
            if (mode_ == Mode::Video) {
                if (edit_mode_) {
                    HandleEditRightDown(GetXLParam(lp), GetYLParam(lp));
                    return 0;
                }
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
                if (edit_mode_ || game_mode_) return 0;
                double nx = 0.0, ny = 0.0;
                LetterboxRect lb = renderer_.CurrentLetterbox(phone_w_, phone_h_);
                if (ClientToNormalized(GetXLParam(lp), GetYLParam(lp), lb, false, nx, ny)) {
                    SendGlobalAction("home");
                }
                return 0;
            }
            break;
        }

        case WM_XBUTTONDOWN: {
            if (mode_ == Mode::Video) {
                WORD xb = HIWORD(wp);
                UINT vk = (xb == XBUTTON1) ? VK_XBUTTON1 : (xb == XBUTTON2 ? VK_XBUTTON2 : 0);
                if (vk != 0) {
                    if (edit_mode_) {
                        HandleEditBindKey(vk);
                        return TRUE;
                    }
                    if (game_mode_) {
                        HandleGameKeyDown(vk);
                        return TRUE;
                    }
                }
            }
            break;
        }

        case WM_XBUTTONUP: {
            if (mode_ == Mode::Video) {
                WORD xb = HIWORD(wp);
                UINT vk = (xb == XBUTTON1) ? VK_XBUTTON1 : (xb == XBUTTON2 ? VK_XBUTTON2 : 0);
                if (vk != 0) {
                    if (edit_mode_) {
                        return TRUE;
                    }
                    if (game_mode_) {
                        HandleGameKeyUp(vk);
                        return TRUE;
                    }
                }
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            if (mode_ == Mode::Video) {
                if (edit_mode_) {
                    bool ctrl = (LOWORD(wp) & MK_CONTROL) != 0 ||
                                (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    HandleEditWheel(GetWheelDelta(wp), ctrl);
                    return 0;
                }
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
            if (HandleKeyDownMessage(static_cast<UINT>(wp), lp, false)) {
                return 0;
            }
            break;
        }

        case WM_KEYUP: {
            if (HandleKeyUpMessage(static_cast<UINT>(wp), lp, false)) {
                return 0;
            }
            break;
        }

        case WM_SYSKEYDOWN: {
            if (HandleKeyDownMessage(static_cast<UINT>(wp), lp, true)) {
                return 0;
            }
            break;
        }

        case WM_SYSKEYUP: {
            if (HandleKeyUpMessage(static_cast<UINT>(wp), lp, true)) {
                return 0;
            }
            break;
        }

        case WM_CHAR: {
            if (mode_ == Mode::Video) {
                if (edit_mode_ || game_mode_) {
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
            if (update_ctx_) {
                std::lock_guard<std::mutex> lk(update_ctx_->mu);
                update_ctx_->cancelled = true;
                update_ctx_->hwnd = nullptr;
            }
            KillTimer(hwnd_, IDT_RECONNECT);
            KillTimer(hwnd_, IDT_STATS_1S);
            reconnecting_ = false;
            manual_disconnect_ = true;
            ++session_gen_;
            mdns_.Stop();
            ExitPointerLock();
            edit_mode_ = false;
            pre_edit_game_mode_ = false;
            game_mode_ = false;
            ReleaseAllActiveStrokes();
            net_.Stop();
            audio_.Stop();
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
            if (link_font_) {
                DeleteObject(link_font_);
                link_font_ = nullptr;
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
