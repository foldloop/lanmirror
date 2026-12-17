#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace lanmirror {

enum class AudioStatus {
    Disabled,
    InitFailed,
    Silent,
    Playing,
};

class WasapiAudioPlayer {
public:
    WasapiAudioPlayer() = default;
    ~WasapiAudioPlayer();

    WasapiAudioPlayer(const WasapiAudioPlayer&) = delete;
    WasapiAudioPlayer& operator=(const WasapiAudioPlayer&) = delete;

    void Start();
    void Stop();
    void PushPcm(const uint8_t* data, size_t len);

    AudioStatus GetStatus() const;

private:
    void RenderLoop();
    size_t PopPcmFrames(uint8_t* dst, size_t max_frames);
    size_t QueuedBytes() const;

    mutable std::mutex mu_;
    std::deque<std::vector<uint8_t>> queue_;
    size_t front_offset_ = 0;
    size_t queued_bytes_ = 0;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> init_failed_{false};
    std::atomic<int64_t> last_packet_ms_{0};

    void* stop_event_ = nullptr; // HANDLE
    std::thread thread_;
};

} // namespace lanmirror
