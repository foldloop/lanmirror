#include "net.h"

#include <chrono>
#include <cstring>
#include <objbase.h>

namespace lanmirror {

namespace {

std::string FormatWsaError(int err) {
    char* buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD n = FormatMessageA(flags, nullptr, static_cast<DWORD>(err),
                             MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
                             reinterpret_cast<LPSTR>(&buf), 0, nullptr);
    if (n == 0 || !buf) {
        n = FormatMessageA(flags, nullptr, static_cast<DWORD>(err),
                           0, reinterpret_cast<LPSTR>(&buf), 0, nullptr);
    }
    std::string msg = "WSA error " + std::to_string(err);
    if (n > 0 && buf) {
        std::string text(buf, n);
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
            text.pop_back();
        }
        if (!text.empty()) {
            msg = text + " (" + std::to_string(err) + ")";
        }
        LocalFree(buf);
    }
    return msg;
}

void ConfigureConnectedSocket(SOCKET s) {
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    int rcvbuf = 65536;
    int sndbuf = 65536;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));

    DWORD sndtimeo = 2000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndtimeo), sizeof(sndtimeo));
}

} // namespace

uint64_t MonotonicNowUs() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

NetClient::~NetClient() {
    Stop();
}

bool NetClient::Start(const std::string& ip, const std::string& code, const std::string& token, NetCallbacks callbacks) {
    Stop();

    callbacks_ = std::move(callbacks);
    stop_requested_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    last_rtt_ms_.store(-1.0, std::memory_order_release);
    rx_bytes_.store(0, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(send_mutex_);
        send_queue_.clear();
        writer_stop_ = false;
        writer_done_ = false;
    }

    reader_thread_ = std::thread(&NetClient::ReaderLoop, this, ip, code, token);
    return true;
}

void NetClient::Stop() {
    bool was_connected = connected_.load(std::memory_order_acquire);
    stop_requested_.store(true, std::memory_order_release);

    {
        std::unique_lock<std::mutex> lk(send_mutex_);
        writer_stop_ = true;
        send_cv_.notify_all();
        space_cv_.notify_all();
        if (was_connected) {
            // Allow queued tail packets (e.g. stroke_end on WM_DESTROY) a brief flush window.
            drain_cv_.wait_for(lk, std::chrono::milliseconds(200), [&]() {
                return writer_done_;
            });
        }
    }

    CloseSocket();

    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
    connected_.store(false, std::memory_order_release);
}

void NetClient::CloseSocket() {
    std::lock_guard<std::mutex> lk(sock_mutex_);
    if (sock_ != INVALID_SOCKET) {
        shutdown(sock_, SD_BOTH);
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

void NetClient::EnqueuePacket(OutPacket pkt) {
    if (stop_requested_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) {
        return;
    }
    constexpr size_t kMaxSendQueueSize = 256;
    {
        std::unique_lock<std::mutex> lk(send_mutex_);
        if (writer_stop_) return;

        // Coalesce queued droppable stroke_move packets per stroke_id without crossing
        // non-droppable packets (stroke_start/stroke_end) for the same id.
        if (pkt.droppable && pkt.type == MsgType::Control && pkt.stroke_id >= 0) {
            for (auto it = send_queue_.rbegin(); it != send_queue_.rend(); ++it) {
                if (it->type == MsgType::Control && it->stroke_id == pkt.stroke_id) {
                    if (it->droppable) {
                        *it = std::move(pkt);
                        return;
                    }
                    break;
                }
            }
        }

        auto find_evictable = [&](bool prefer_ping_only) {
            if (prefer_ping_only) {
                for (auto it = send_queue_.begin(); it != send_queue_.end(); ++it) {
                    if (it->droppable && it->type == MsgType::Ping) {
                        return it;
                    }
                }
                return send_queue_.end();
            }
            for (auto it = send_queue_.begin(); it != send_queue_.end(); ++it) {
                if (it->droppable) {
                    return it;
                }
            }
            return send_queue_.end();
        };

        if (send_queue_.size() >= kMaxSendQueueSize) {
            if (pkt.droppable) {
                if (pkt.type == MsgType::Ping) {
                    return;
                }
                auto it = find_evictable(pkt.stroke_id >= 0);
                if (it == send_queue_.end()) {
                    return;
                }
                send_queue_.erase(it);
            } else {
                auto it = find_evictable(true);
                if (it == send_queue_.end()) {
                    it = find_evictable(false);
                }
                if (it != send_queue_.end()) {
                    send_queue_.erase(it);
                } else {
                    space_cv_.wait_for(lk, std::chrono::milliseconds(2500), [&]() {
                        return writer_stop_ ||
                               stop_requested_.load(std::memory_order_acquire) ||
                               !connected_.load(std::memory_order_acquire) ||
                               send_queue_.size() < kMaxSendQueueSize;
                    });
                    if (writer_stop_ ||
                        stop_requested_.load(std::memory_order_acquire) ||
                        !connected_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (send_queue_.size() >= kMaxSendQueueSize) {
                        writer_stop_ = true;
                        lk.unlock();
                        send_cv_.notify_all();
                        space_cv_.notify_all();
                        CloseSocket();
                        return;
                    }
                }
            }
        }
        send_queue_.push_back(std::move(pkt));
    }
    send_cv_.notify_one();
}

void NetClient::SendControlJson(const std::string& json, bool droppable, int stroke_id) {
    OutPacket pkt;
    pkt.type = MsgType::Control;
    pkt.flags = 0;
    pkt.droppable = droppable;
    pkt.stroke_id = stroke_id;
    pkt.timestamp_us = MonotonicNowUs();
    pkt.payload.assign(json.begin(), json.end());
    EnqueuePacket(std::move(pkt));
}

void NetClient::SendSetProfile(const std::string& profile) {
    std::string json = "{\"profile\":\"" + JsonEscape(profile) + "\"}";
    OutPacket pkt;
    pkt.type = MsgType::SetProfile;
    pkt.flags = 0;
    pkt.timestamp_us = MonotonicNowUs();
    pkt.payload.assign(json.begin(), json.end());
    EnqueuePacket(std::move(pkt));
}

void NetClient::SendRequestKeyframe() {
    OutPacket pkt;
    pkt.type = MsgType::RequestKeyframe;
    pkt.flags = 0;
    pkt.timestamp_us = MonotonicNowUs();
    EnqueuePacket(std::move(pkt));
}

void NetClient::SendPing() {
    uint64_t now_us = MonotonicNowUs();
    OutPacket pkt;
    pkt.type = MsgType::Ping;
    pkt.flags = 0;
    pkt.droppable = true;
    pkt.timestamp_us = now_us;
    pkt.payload.resize(8);
    WriteU64BE(pkt.payload.data(), now_us);
    EnqueuePacket(std::move(pkt));
}

SOCKET NetClient::ConnectWithTimeout(const std::string& ip, uint16_t port, int timeout_ms, std::string& err_out) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_str[16];
    std::snprintf(port_str, sizeof(port_str), "%u", static_cast<unsigned>(port));

    struct addrinfo* res = nullptr;
    int gai = getaddrinfo(ip.c_str(), port_str, &hints, &res);
    if (gai != 0 || !res) {
        err_out = "Failed to resolve address '" + ip + "' (" + std::to_string(gai) + ")";
        return INVALID_SOCKET;
    }

    SOCKET connected_sock = INVALID_SOCKET;
    int last_err = 0;

    for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        if (stop_requested_.load(std::memory_order_acquire)) break;

        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) {
            last_err = WSAGetLastError();
            continue;
        }

        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);

        int rc = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (rc == 0) {
            u_long block = 0;
            ioctlsocket(s, FIONBIO, &block);
            connected_sock = s;
            break;
        }

        int wsa_err = WSAGetLastError();
        if (wsa_err != WSAEWOULDBLOCK && wsa_err != WSAEINPROGRESS) {
            last_err = wsa_err;
            closesocket(s);
            continue;
        }

        int elapsed = 0;
        bool ok = false;
        while (elapsed < timeout_ms && !stop_requested_.load(std::memory_order_acquire)) {
            fd_set wfds, efds;
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(s, &wfds);
            FD_SET(s, &efds);

            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 200000; // 200 ms slice for responsive cancel

            int sel = select(0, nullptr, &wfds, &efds, &tv);
            if (sel > 0) {
                int so_err = 0;
                int len = sizeof(so_err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len);
                if (so_err == 0 && FD_ISSET(s, &wfds)) {
                    ok = true;
                } else {
                    last_err = so_err ? so_err : WSAECONNREFUSED;
                }
                break;
            }
            if (sel < 0) {
                last_err = WSAGetLastError();
                break;
            }
            elapsed += 200;
        }

        if (ok) {
            u_long block = 0;
            ioctlsocket(s, FIONBIO, &block);
            connected_sock = s;
            break;
        }
        if (elapsed >= timeout_ms && last_err == 0) {
            last_err = WSAETIMEDOUT;
        }
        closesocket(s);
    }

    freeaddrinfo(res);

    if (connected_sock == INVALID_SOCKET) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            err_out = "Cancelled";
        } else {
            err_out = "Connect failed: " + FormatWsaError(last_err ? last_err : WSAECONNREFUSED);
        }
    }
    return connected_sock;
}

bool NetClient::SendAll(SOCKET s, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int chunk = static_cast<int>(len - sent);
        int n = send(s, reinterpret_cast<const char*>(data + sent), chunk, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool NetClient::RecvExact(SOCKET s, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        int chunk = static_cast<int>(len - got);
        int n = recv(s, reinterpret_cast<char*>(dst + got), chunk, 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

void NetClient::WriterLoop() {
    auto abort_writer = [&]() {
        {
            std::lock_guard<std::mutex> lk(send_mutex_);
            writer_stop_ = true;
        }
        space_cv_.notify_all();
        CloseSocket();
    };

    for (;;) {
        OutPacket pkt;
        {
            std::unique_lock<std::mutex> lk(send_mutex_);
            send_cv_.wait(lk, [&]() {
                return writer_stop_ || !send_queue_.empty();
            });
            if (writer_stop_ && send_queue_.empty()) {
                break;
            }
            if (send_queue_.empty()) {
                continue;
            }
            pkt = std::move(send_queue_.front());
            send_queue_.pop_front();
        }
        space_cv_.notify_all();

        if (pkt.payload.size() > kMaxPayloadBytes) {
            continue;
        }

        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(sock_mutex_);
            s = sock_;
        }
        if (s == INVALID_SOCKET) {
            abort_writer();
            break;
        }

        uint8_t hdr_buf[kFrameHeaderBytes];
        FrameHeader hdr;
        hdr.type = static_cast<uint8_t>(pkt.type);
        hdr.flags = pkt.flags;
        hdr.reserved = 0;
        hdr.payload_len = static_cast<uint32_t>(pkt.payload.size());
        hdr.timestamp_us = pkt.timestamp_us;
        EncodeFrameHeader(hdr, hdr_buf);

        if (!SendAll(s, hdr_buf, kFrameHeaderBytes)) {
            abort_writer();
            break;
        }
        if (!pkt.payload.empty() && !SendAll(s, pkt.payload.data(), pkt.payload.size())) {
            abort_writer();
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lk(send_mutex_);
        writer_done_ = true;
    }
    drain_cv_.notify_all();
}

void NetClient::ReaderLoop(std::string ip, std::string code, std::string token) {
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_inited = SUCCEEDED(com_hr);

    std::string disconnect_reason = "Connection closed.";
    DisconnectKind disconnect_kind = DisconnectKind::ConnectFailed;

    std::string conn_err;
    SOCKET s = ConnectWithTimeout(ip, kDefaultPort, 5000, conn_err);
    if (s == INVALID_SOCKET) {
        if (!stop_requested_.load(std::memory_order_acquire) && callbacks_.on_disconnected) {
            callbacks_.on_disconnected(DisconnectKind::ConnectFailed, conn_err);
        }
        if (com_inited) CoUninitialize();
        return;
    }

    ConfigureConnectedSocket(s);

    {
        std::lock_guard<std::mutex> lk(sock_mutex_);
        if (stop_requested_.load(std::memory_order_acquire)) {
            closesocket(s);
            if (com_inited) CoUninitialize();
            return;
        }
        sock_ = s;
    }

    // 5-second timeout during handshake so non-responsive server won't hang UI.
    DWORD hs_timeo = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&hs_timeo), sizeof(hs_timeo));

    std::string hello_json;
    if (code.empty() && !token.empty()) {
        hello_json = "{\"version\":1,\"name\":\"PC\",\"token\":\"" + JsonEscape(token) + "\"}";
    } else {
        hello_json = "{\"version\":1,\"name\":\"PC\",\"code\":\"" + JsonEscape(code) + "\"}";
    }
    {
        uint8_t hdr_buf[kFrameHeaderBytes];
        FrameHeader hdr;
        hdr.type = static_cast<uint8_t>(MsgType::Hello);
        hdr.flags = 0;
        hdr.reserved = 0;
        hdr.payload_len = static_cast<uint32_t>(hello_json.size());
        hdr.timestamp_us = MonotonicNowUs();
        EncodeFrameHeader(hdr, hdr_buf);
        if (!SendAll(s, hdr_buf, kFrameHeaderBytes) ||
            !SendAll(s, reinterpret_cast<const uint8_t*>(hello_json.data()), hello_json.size())) {
            disconnect_reason = "Failed to send HELLO handshake.";
            CloseSocket();
            if (!stop_requested_.load(std::memory_order_acquire) && callbacks_.on_disconnected) {
                callbacks_.on_disconnected(DisconnectKind::ConnectFailed, disconnect_reason);
            }
            if (com_inited) CoUninitialize();
            return;
        }
    }

    std::vector<uint8_t> payload;
    bool handshake_done = false;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        uint8_t hdr_buf[kFrameHeaderBytes];
        if (!RecvExact(s, hdr_buf, kFrameHeaderBytes)) {
            if (!stop_requested_.load(std::memory_order_acquire)) {
                int wsa_err = WSAGetLastError();
                if (!handshake_done) {
                    if (wsa_err == WSAETIMEDOUT) {
                        disconnect_kind = DisconnectKind::ConnectFailed;
                        disconnect_reason = "Handshake timed out.";
                    } else {
                        disconnect_kind = DisconnectKind::HandshakeRejected;
                        disconnect_reason = "Connection closed during handshake (wrong pairing code/token or busy).";
                    }
                } else {
                    disconnect_kind = DisconnectKind::StreamLost;
                    disconnect_reason = (wsa_err == WSAETIMEDOUT)
                        ? "Connection timed out (no data/PONG from phone)."
                        : "Disconnected from phone.";
                }
            }
            break;
        }

        FrameHeader hdr = DecodeFrameHeader(hdr_buf);
        if (hdr.payload_len > kMaxPayloadBytes) {
            disconnect_kind = handshake_done ? DisconnectKind::StreamLost : DisconnectKind::HandshakeRejected;
            disconnect_reason = "Protocol error: frame payload exceeds 4 MiB limit.";
            break;
        }

        payload.resize(hdr.payload_len);
        if (hdr.payload_len > 0 && !RecvExact(s, payload.data(), hdr.payload_len)) {
            if (!stop_requested_.load(std::memory_order_acquire)) {
                int wsa_err = WSAGetLastError();
                disconnect_kind = handshake_done ? DisconnectKind::StreamLost : DisconnectKind::HandshakeRejected;
                disconnect_reason = (wsa_err == WSAETIMEDOUT)
                    ? "Connection timed out while reading frame."
                    : "Connection lost while reading frame.";
            }
            break;
        }

        MsgType type = static_cast<MsgType>(hdr.type);
        if (!handshake_done) {
            if (type == MsgType::HelloOk) {
                std::string json(reinterpret_cast<const char*>(payload.data()), payload.size());
                HelloInfo info;
                JsonGetString(json, "device", info.device);
                JsonGetInt(json, "width", info.width);
                JsonGetInt(json, "height", info.height);
                JsonGetString(json, "codec", info.codec);
                JsonGetString(json, "profile", info.profile);
                JsonGetBool(json, "audio", info.audio);
                JsonGetString(json, "token", info.token);
                if (info.device.empty()) info.device = "Android";

                // 5-second recv timeout during streaming (PONG arrives every 1s).
                DWORD stream_timeo = 5000;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&stream_timeo), sizeof(stream_timeo));

                handshake_done = true;
                disconnect_kind = DisconnectKind::StreamLost;
                connected_.store(true, std::memory_order_release);
                writer_thread_ = std::thread(&NetClient::WriterLoop, this);
                if (callbacks_.on_connected) {
                    callbacks_.on_connected(info);
                }
            } else if (type == MsgType::Error) {
                std::string json(reinterpret_cast<const char*>(payload.data()), payload.size());
                std::string msg;
                if (!JsonGetString(json, "message", msg) || msg.empty()) {
                    msg = "Server rejected connection.";
                }
                if (msg == "busy") {
                    disconnect_kind = DisconnectKind::ConnectFailed;
                    disconnect_reason = "Phone is busy (another client connected).";
                } else {
                    disconnect_kind = DisconnectKind::HandshakeRejected;
                    disconnect_reason = msg;
                }
                break;
            } else {
                disconnect_kind = DisconnectKind::HandshakeRejected;
                disconnect_reason = "Unexpected packet before HELLO_OK.";
                break;
            }
            continue;
        }

        switch (type) {
            case MsgType::VideoConfig:
                rx_bytes_.fetch_add(hdr.payload_len, std::memory_order_relaxed);
                if (callbacks_.on_video_config) {
                    callbacks_.on_video_config(payload.data(), payload.size());
                }
                break;
            case MsgType::VideoFrame:
                rx_bytes_.fetch_add(hdr.payload_len, std::memory_order_relaxed);
                if (callbacks_.on_video_frame) {
                    bool is_key = (hdr.flags & kFrameFlagKeyframe) != 0;
                    callbacks_.on_video_frame(payload.data(), payload.size(), is_key, hdr.timestamp_us);
                }
                break;
            case MsgType::AudioFrame:
                rx_bytes_.fetch_add(hdr.payload_len, std::memory_order_relaxed);
                if (callbacks_.on_audio_frame) {
                    callbacks_.on_audio_frame(payload.data(), payload.size(), hdr.timestamp_us);
                }
                break;
            case MsgType::Pong:
                if (payload.size() == 8) {
                    uint64_t sent_us = ReadU64BE(payload.data());
                    uint64_t now_us = MonotonicNowUs();
                    if (now_us >= sent_us) {
                        double rtt_ms = static_cast<double>(now_us - sent_us) / 1000.0;
                        last_rtt_ms_.store(rtt_ms, std::memory_order_release);
                    }
                }
                break;
            case MsgType::Error: {
                std::string json(reinterpret_cast<const char*>(payload.data()), payload.size());
                std::string msg;
                if (!JsonGetString(json, "message", msg) || msg.empty()) {
                    msg = "Phone reported an error.";
                }
                disconnect_kind = DisconnectKind::StreamLost;
                disconnect_reason = msg;
                goto exit_loop;
            }
            default:
                break;
        }
    }

exit_loop:
    connected_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(send_mutex_);
        writer_stop_ = true;
    }
    send_cv_.notify_all();
    space_cv_.notify_all();
    CloseSocket();

    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }

    if (!stop_requested_.load(std::memory_order_acquire) && callbacks_.on_disconnected) {
        callbacks_.on_disconnected(disconnect_kind, disconnect_reason);
    }

    if (com_inited) {
        CoUninitialize();
    }
}

} // namespace lanmirror
