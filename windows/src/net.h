#pragma once

#include "protocol.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <condition_variable>

#include <winsock2.h>
#include <ws2tcpip.h>

namespace lanmirror {

enum class DisconnectKind {
    Normal,
    ConnectFailed,
    HandshakeRejected,
    StreamLost,
};

struct NetCallbacks {
    std::function<void(const HelloInfo&)> on_connected;
    std::function<void(DisconnectKind, const std::string&)> on_disconnected;
    std::function<void(const uint8_t*, size_t)> on_video_config;
    std::function<void(const uint8_t*, size_t, bool, uint64_t)> on_video_frame;
    std::function<void(const uint8_t*, size_t, uint64_t)> on_audio_frame;
};

class NetClient {
public:
    NetClient() = default;
    ~NetClient();

    NetClient(const NetClient&) = delete;
    NetClient& operator=(const NetClient&) = delete;

    bool Start(const std::string& ip, const std::string& code, const std::string& token, NetCallbacks callbacks);
    void Stop();

    bool IsConnected() const { return connected_.load(std::memory_order_acquire); }
    double GetLastRttMs() const { return last_rtt_ms_.load(std::memory_order_acquire); }
    uint64_t ExchangeRxBytes() { return rx_bytes_.exchange(0, std::memory_order_acq_rel); }

    void SendControlJson(const std::string& json, bool droppable = false, int stroke_id = -1);
    void SendSetProfile(const std::string& profile);
    void SendRequestKeyframe();
    void SendPing();

private:
    struct OutPacket {
        MsgType type;
        uint8_t flags = 0;
        bool droppable = false;
        int stroke_id = -1;
        uint64_t timestamp_us = 0;
        std::vector<uint8_t> payload;
    };

    void ReaderLoop(std::string ip, std::string code, std::string token);
    void WriterLoop();
    void EnqueuePacket(OutPacket pkt);

    SOCKET ConnectWithTimeout(const std::string& ip, uint16_t port, int timeout_ms, std::string& err_out);
    bool SendAll(SOCKET s, const uint8_t* data, size_t len);
    bool RecvExact(SOCKET s, uint8_t* dst, size_t len);
    void CloseSocket();

    NetCallbacks callbacks_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> connected_{false};
    std::atomic<double> last_rtt_ms_{-1.0};
    std::atomic<uint64_t> rx_bytes_{0};

    std::mutex sock_mutex_;
    SOCKET sock_ = INVALID_SOCKET;

    std::mutex send_mutex_;
    std::condition_variable send_cv_;
    std::condition_variable space_cv_;
    std::condition_variable drain_cv_;
    std::deque<OutPacket> send_queue_;
    bool writer_stop_ = false;
    bool writer_done_ = false;

    std::thread reader_thread_;
    std::thread writer_thread_;
};

uint64_t MonotonicNowUs();

} // namespace lanmirror
