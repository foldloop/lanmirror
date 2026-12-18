#pragma once

#include "protocol.h"

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <windows.h>
#include <winhttp.h>

namespace lanmirror {

inline constexpr const char* kAppVersion = "0.3.1";
inline constexpr int kAppVersionMajor = 0;
inline constexpr int kAppVersionMinor = 3;
inline constexpr int kAppVersionPatch = 0;

struct UpdateInfo {
    std::string version;   // Normalized e.g. "v0.4.0"
    std::string html_url;  // GitHub release page URL
};

struct UpdateCheckContext {
    std::mutex mu;
    HWND hwnd = nullptr;
    bool cancelled = false;
    bool has_update = false;
    UpdateInfo info;
};

namespace update_detail {

inline std::string_view TrimAscii(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

inline bool ParseSemVer(std::string_view tag, int& maj, int& min, int& pat, bool& is_prerelease) {
    tag = TrimAscii(tag);
    if (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V')) {
        tag.remove_prefix(1);
    }
    if (tag.empty()) return false;

    is_prerelease = false;
    size_t dash = tag.find('-');
    if (dash != std::string_view::npos) {
        is_prerelease = true;
        tag = tag.substr(0, dash);
    }
    size_t plus = tag.find('+');
    if (plus != std::string_view::npos) {
        tag = tag.substr(0, plus);
    }

    int parts[3] = {0, 0, 0};
    int part_idx = 0;
    size_t pos = 0;
    while (pos < tag.size() && part_idx < 3) {
        size_t dot = tag.find('.', pos);
        std::string_view seg = (dot == std::string_view::npos)
                                   ? tag.substr(pos)
                                   : tag.substr(pos, dot - pos);
        if (seg.empty()) return false;
        int val = 0;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
            if (val > 100000) return false;
            val = val * 10 + (c - '0');
        }
        parts[part_idx++] = val;
        if (dot == std::string_view::npos) {
            pos = tag.size();
            break;
        }
        pos = dot + 1;
    }

    if (part_idx < 2 || pos < tag.size()) {
        return false;
    }

    maj = parts[0];
    min = parts[1];
    pat = parts[2];
    return true;
}

struct ScopedWinHttp {
    HINTERNET handle = nullptr;
    ScopedWinHttp() = default;
    ~ScopedWinHttp() {
        if (handle) {
            WinHttpCloseHandle(handle);
        }
    }
    ScopedWinHttp(const ScopedWinHttp&) = delete;
    ScopedWinHttp& operator=(const ScopedWinHttp&) = delete;
};

} // namespace update_detail

inline bool IsNewerReleaseVersion(std::string_view remote_tag, std::string& normalized_out) {
    int maj = 0;
    int min = 0;
    int pat = 0;
    bool is_prerelease = false;
    if (!update_detail::ParseSemVer(remote_tag, maj, min, pat, is_prerelease)) {
        return false;
    }
    if (is_prerelease) {
        return false;
    }
    if (std::tie(maj, min, pat) > std::tie(kAppVersionMajor, kAppVersionMinor, kAppVersionPatch)) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "v%d.%d.%d", maj, min, pat);
        normalized_out = buf;
        return true;
    }
    return false;
}

inline bool FetchLatestReleaseSync(UpdateInfo& out) {
    constexpr int kTimeoutMs = 5000;
    constexpr size_t kMaxResponseBytes = 256u * 1024u;
    const auto start_tp = std::chrono::steady_clock::now();

    update_detail::ScopedWinHttp session;
    session.handle = WinHttpOpen(
        L"LanMirror/0.3.1",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!session.handle) {
        session.handle = WinHttpOpen(
            L"LanMirror/0.3.1",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (!session.handle) {
        return false;
    }

    WinHttpSetTimeouts(session.handle, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);

    update_detail::ScopedWinHttp connect;
    connect.handle = WinHttpConnect(
        session.handle,
        L"api.github.com",
        INTERNET_DEFAULT_HTTPS_PORT,
        0);
    if (!connect.handle) {
        return false;
    }

    update_detail::ScopedWinHttp request;
    request.handle = WinHttpOpenRequest(
        connect.handle,
        L"GET",
        L"/repos/foldloop/lanmirror/releases/latest",
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE);
    if (!request.handle) {
        return false;
    }

    WinHttpSetTimeouts(request.handle, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);

    const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
    if (!WinHttpSendRequest(request.handle, headers, static_cast<DWORD>(-1L),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return false;
    }

    if (!WinHttpReceiveResponse(request.handle, nullptr)) {
        return false;
    }

    DWORD status_code = 0;
    DWORD status_len = sizeof(status_code);
    if (!WinHttpQueryHeaders(request.handle,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             &status_code, &status_len, WINHTTP_NO_HEADER_INDEX) ||
        status_code != 200) {
        return false;
    }

    std::string body;
    body.reserve(8192);
    for (;;) {
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start_tp)
                              .count();
        if (elapsed_ms >= kTimeoutMs) {
            return false;
        }

        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.handle, &avail)) {
            return false;
        }
        if (avail == 0) {
            break;
        }

        size_t to_read = std::min<size_t>(avail, 8192u);
        if (body.size() + to_read > kMaxResponseBytes) {
            to_read = kMaxResponseBytes - body.size();
        }
        if (to_read == 0) {
            break;
        }

        size_t old_size = body.size();
        body.resize(old_size + to_read);
        DWORD actually_read = 0;
        if (!WinHttpReadData(request.handle, &body[old_size], static_cast<DWORD>(to_read), &actually_read)) {
            return false;
        }
        body.resize(old_size + actually_read);
        if (actually_read == 0 || body.size() >= kMaxResponseBytes) {
            break;
        }
    }

    std::string tag_name;
    if (!JsonGetString(body, "tag_name", tag_name)) {
        return false;
    }

    std::string normalized_ver;
    if (!IsNewerReleaseVersion(tag_name, normalized_ver)) {
        return false;
    }

    std::string html_url;
    if (!JsonGetString(body, "html_url", html_url) ||
        html_url.rfind("https://github.com/foldloop/lanmirror/", 0) != 0) {
        html_url = "https://github.com/foldloop/lanmirror/releases/latest";
    }

    out.version = std::move(normalized_ver);
    out.html_url = std::move(html_url);
    return true;
}

} // namespace lanmirror
