#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "audio.h"
#include "protocol.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

namespace lanmirror {

namespace {

constexpr uint32_t kSrcSampleRate = 48000;
constexpr uint16_t kSrcChannels = 2;
constexpr uint16_t kSrcBitsPerSample = 16;
constexpr size_t kSrcFrameBytes = kSrcChannels * (kSrcBitsPerSample / 8); // 4
constexpr size_t kMaxBacklogBytes = 4800 * kSrcFrameBytes;              // 100 ms = 19,200 bytes
constexpr size_t kTrimTargetBytes = 2400 * kSrcFrameBytes;              // 50 ms  = 9,600 bytes
constexpr REFERENCE_TIME kBufferDuration100Ns = 40 * 10000;              // 40 ms

const CLSID kClsidMMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
const IID kIidIMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
const IID kIidIAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
const IID kIidIAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
const GUID kSubTypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubTypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

int64_t SteadyNowMs() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

WAVEFORMATEX MakeSourceWaveFormat() {
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = kSrcChannels;
    wfx.nSamplesPerSec = kSrcSampleRate;
    wfx.wBitsPerSample = kSrcBitsPerSample;
    wfx.nBlockAlign = static_cast<WORD>(kSrcFrameBytes);
    wfx.nAvgBytesPerSec = kSrcSampleRate * static_cast<DWORD>(kSrcFrameBytes);
    wfx.cbSize = 0;
    return wfx;
}

enum class MixSampleKind { Unsupported, Int16, Float32 };

struct MixFormatInfo {
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t block_align = 0;
    MixSampleKind kind = MixSampleKind::Unsupported;
};

MixFormatInfo ParseMixFormat(const WAVEFORMATEX* fmt) {
    MixFormatInfo info;
    if (!fmt) return info;
    info.sample_rate = fmt->nSamplesPerSec;
    info.channels = fmt->nChannels;
    info.block_align = fmt->nBlockAlign;

    if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16) {
        info.kind = MixSampleKind::Int16;
    } else if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) {
        info.kind = MixSampleKind::Float32;
    } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
               fmt->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        if (std::memcmp(&ext->SubFormat, &kSubTypeIeeeFloat, sizeof(GUID)) == 0 &&
            fmt->wBitsPerSample == 32) {
            info.kind = MixSampleKind::Float32;
        } else if (std::memcmp(&ext->SubFormat, &kSubTypePcm, sizeof(GUID)) == 0 &&
                   fmt->wBitsPerSample == 16) {
            info.kind = MixSampleKind::Int16;
        }
    }
    return info;
}

struct WasapiDeviceSession {
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    HANDLE wake_event = nullptr;
    bool event_driven = false;
    bool direct_pcm = false;
    MixFormatInfo mix_info{};
    UINT32 buffer_frames = 0;

    ~WasapiDeviceSession() {
        Close();
    }

    void Close() {
        if (client) {
            client->Stop();
        }
        render.Reset();
        client.Reset();
        device.Reset();
        enumerator.Reset();
        if (wake_event) {
            CloseHandle(wake_event);
            wake_event = nullptr;
        }
        event_driven = false;
        direct_pcm = false;
        buffer_frames = 0;
    }

    bool Open() {
        Close();

        HRESULT hr = CoCreateInstance(
            kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
            kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
        if (FAILED(hr) || !enumerator) {
            return false;
        }

        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || !device) {
            return false;
        }

        WAVEFORMATEX src_wfx = MakeSourceWaveFormat();

        auto try_init = [&](DWORD flags, const WAVEFORMATEX* fmt, bool is_event, bool is_direct,
                            const MixFormatInfo& m_info) -> bool {
            client.Reset();
            hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&client));
            if (FAILED(hr) || !client) return false;

            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                    kBufferDuration100Ns, 0, fmt, nullptr);
            if (FAILED(hr)) {
                client.Reset();
                return false;
            }

            if (is_event) {
                wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (!wake_event || FAILED(client->SetEventHandle(wake_event))) {
                    if (wake_event) {
                        CloseHandle(wake_event);
                        wake_event = nullptr;
                    }
                    client.Reset();
                    return false;
                }
            }

            hr = client->GetBufferSize(&buffer_frames);
            if (FAILED(hr) || buffer_frames == 0) {
                Close();
                return false;
            }

            hr = client->GetService(kIidIAudioRenderClient, reinterpret_cast<void**>(&render));
            if (FAILED(hr) || !render) {
                Close();
                return false;
            }

            event_driven = is_event;
            direct_pcm = is_direct;
            mix_info = m_info;
            return true;
        };

        MixFormatInfo direct_info{kSrcSampleRate, kSrcChannels, static_cast<uint16_t>(kSrcFrameBytes),
                                  MixSampleKind::Int16};
        constexpr DWORD kAutoConv = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        // 1) Event-driven shared mode with OS PCM autoconvert (40 ms buffer)
        if (!try_init(AUDCLNT_STREAMFLAGS_EVENTCALLBACK | kAutoConv, &src_wfx, true, true, direct_info)) {
            // 2) Timer-driven shared mode with OS PCM autoconvert
            if (!try_init(kAutoConv, &src_wfx, false, true, direct_info)) {
                // 3) Fallback to device mix format with software conversion
                ComPtr<IAudioClient> probe;
                if (SUCCEEDED(device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(&probe))) &&
                    probe) {
                    WAVEFORMATEX* mix_fmt = nullptr;
                    if (SUCCEEDED(probe->GetMixFormat(&mix_fmt)) && mix_fmt) {
                        MixFormatInfo parsed = ParseMixFormat(mix_fmt);
                        if (parsed.kind != MixSampleKind::Unsupported &&
                            parsed.sample_rate > 0 && parsed.channels > 0) {
                            if (!try_init(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, mix_fmt, true, false, parsed)) {
                                try_init(0, mix_fmt, false, false, parsed);
                            }
                        }
                        CoTaskMemFree(mix_fmt);
                    }
                }
            }
        }

        if (!client || !render) {
            Close();
            return false;
        }

        // Pre-fill a small silent prime (10 ms) before Start() to avoid initial click/underrun.
        UINT32 prime_frames = std::min(buffer_frames, std::max<UINT32>(1, mix_info.sample_rate / 100));
        BYTE* prime_buf = nullptr;
        if (SUCCEEDED(render->GetBuffer(prime_frames, &prime_buf))) {
            render->ReleaseBuffer(prime_frames, AUDCLNT_BUFFERFLAGS_SILENT);
        }

        if (FAILED(client->Start())) {
            Close();
            return false;
        }
        return true;
    }
};

void ConvertS16StereoToMix(const int16_t* src, size_t src_frames,
                           BYTE* dst, size_t dst_frames,
                           const MixFormatInfo& mix) {
    if (dst_frames == 0 || src_frames == 0) return;
    double step = static_cast<double>(src_frames) / static_cast<double>(dst_frames);

    for (size_t i = 0; i < dst_frames; ++i) {
        double pos = static_cast<double>(i) * step;
        size_t idx0 = static_cast<size_t>(pos);
        if (idx0 >= src_frames) idx0 = src_frames - 1;
        size_t idx1 = std::min(idx0 + 1, src_frames - 1);
        double frac = pos - static_cast<double>(idx0);

        double l0 = static_cast<double>(src[idx0 * 2]);
        double r0 = static_cast<double>(src[idx0 * 2 + 1]);
        double l1 = static_cast<double>(src[idx1 * 2]);
        double r1 = static_cast<double>(src[idx1 * 2 + 1]);

        double l = l0 + (l1 - l0) * frac;
        double r = r0 + (r1 - r0) * frac;

        if (mix.kind == MixSampleKind::Float32) {
            float* out = reinterpret_cast<float*>(dst + i * mix.block_align);
            float fl = static_cast<float>(l / 32768.0);
            float fr = static_cast<float>(r / 32768.0);
            if (mix.channels == 1) {
                out[0] = 0.5f * (fl + fr);
            } else {
                out[0] = fl;
                out[1] = fr;
                for (uint16_t c = 2; c < mix.channels; ++c) {
                    out[c] = 0.0f;
                }
            }
        } else if (mix.kind == MixSampleKind::Int16) {
            int16_t* out = reinterpret_cast<int16_t*>(dst + i * mix.block_align);
            auto clamp16 = [](double v) -> int16_t {
                long iv = std::lround(v);
                if (iv < -32768) iv = -32768;
                if (iv > 32767) iv = 32767;
                return static_cast<int16_t>(iv);
            };
            if (mix.channels == 1) {
                out[0] = clamp16(0.5 * (l + r));
            } else {
                out[0] = clamp16(l);
                out[1] = clamp16(r);
                for (uint16_t c = 2; c < mix.channels; ++c) {
                    out[c] = 0;
                }
            }
        }
    }
}

} // namespace

WasapiAudioPlayer::~WasapiAudioPlayer() {
    Stop();
}

void WasapiAudioPlayer::Start() {
    Stop();

    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) {
        init_failed_.store(true, std::memory_order_release);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.clear();
        front_offset_ = 0;
        queued_bytes_ = 0;
    }

    stop_requested_.store(false, std::memory_order_release);
    init_failed_.store(false, std::memory_order_release);
    last_packet_ms_.store(0, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    thread_ = std::thread(&WasapiAudioPlayer::RenderLoop, this);
}

void WasapiAudioPlayer::Stop() {
    stop_requested_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    if (stop_event_) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.clear();
        front_offset_ = 0;
        queued_bytes_ = 0;
    }
    init_failed_.store(false, std::memory_order_release);
    last_packet_ms_.store(0, std::memory_order_release);
}

void WasapiAudioPlayer::PushPcm(const uint8_t* data, size_t len) {
    if (!data || !running_.load(std::memory_order_acquire)) return;
    size_t aligned = len & ~size_t(kSrcFrameBytes - 1);
    if (aligned == 0) return;

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_.load(std::memory_order_acquire)) return;

        queue_.emplace_back(data, data + aligned);
        queued_bytes_ += aligned;

        // Drop oldest audio if backlog exceeds 100 ms, trimming down to <= 50 ms.
        if (queued_bytes_ > kMaxBacklogBytes) {
            while (queued_bytes_ > kTrimTargetBytes && !queue_.empty()) {
                size_t avail = queue_.front().size() - front_offset_;
                size_t excess = queued_bytes_ - kTrimTargetBytes;
                if (avail <= excess) {
                    queued_bytes_ -= avail;
                    queue_.pop_front();
                    front_offset_ = 0;
                } else {
                    size_t drop_aligned = excess & ~size_t(kSrcFrameBytes - 1);
                    if (drop_aligned == 0) break;
                    front_offset_ += drop_aligned;
                    queued_bytes_ -= drop_aligned;
                    break;
                }
            }
        }
    }

    last_packet_ms_.store(SteadyNowMs(), std::memory_order_release);
}

AudioStatus WasapiAudioPlayer::GetStatus() const {
    if (init_failed_.load(std::memory_order_acquire)) {
        return AudioStatus::InitFailed;
    }
    if (!running_.load(std::memory_order_acquire)) {
        return AudioStatus::Disabled;
    }
    int64_t last = last_packet_ms_.load(std::memory_order_acquire);
    if (last > 0 && (SteadyNowMs() - last) <= 1500) {
        return AudioStatus::Playing;
    }
    return AudioStatus::Silent;
}

size_t WasapiAudioPlayer::PopPcmFrames(uint8_t* dst, size_t max_frames) {
    if (!dst || max_frames == 0) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    size_t max_bytes = max_frames * kSrcFrameBytes;
    size_t copied = 0;

    while (copied < max_bytes && !queue_.empty()) {
        const auto& front = queue_.front();
        size_t avail = front.size() - front_offset_;
        size_t take = std::min(avail, max_bytes - copied);
        std::memcpy(dst + copied, front.data() + front_offset_, take);
        copied += take;
        front_offset_ += take;
        queued_bytes_ -= take;
        if (front_offset_ >= front.size()) {
            queue_.pop_front();
            front_offset_ = 0;
        }
    }

    return copied / kSrcFrameBytes;
}

size_t WasapiAudioPlayer::QueuedBytes() const {
    std::lock_guard<std::mutex> lk(mu_);
    return queued_bytes_;
}

void WasapiAudioPlayer::RenderLoop() {
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_inited = SUCCEEDED(com_hr);

    WasapiDeviceSession sess;
    if (!sess.Open()) {
        init_failed_.store(true, std::memory_order_release);
        if (com_inited) CoUninitialize();
        return;
    }

    std::vector<uint8_t> pcm_scratch;
    int reopen_attempts = 0;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (sess.event_driven && sess.wake_event) {
            HANDLE waits[2] = {static_cast<HANDLE>(stop_event_), sess.wake_event};
            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 50);
            if (wr == WAIT_OBJECT_0) break;
        } else {
            DWORD wr = WaitForSingleObject(static_cast<HANDLE>(stop_event_), 10);
            if (wr == WAIT_OBJECT_0) break;
        }

        if (stop_requested_.load(std::memory_order_acquire)) break;

        UINT32 padding = 0;
        HRESULT hr = sess.client->GetCurrentPadding(&padding);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            if (reopen_attempts < 2 && sess.Open()) {
                ++reopen_attempts;
                continue;
            }
            init_failed_.store(true, std::memory_order_release);
            break;
        }
        if (FAILED(hr)) {
            continue;
        }

        if (padding >= sess.buffer_frames) continue;
        UINT32 frames_avail = sess.buffer_frames - padding;
        if (frames_avail == 0) continue;

        if (sess.direct_pcm) {
            size_t avail_src_frames = QueuedBytes() / kSrcFrameBytes;
            if (avail_src_frames > 0) {
                UINT32 want = std::min<UINT32>(frames_avail, static_cast<UINT32>(avail_src_frames));
                BYTE* out_buf = nullptr;
                hr = sess.render->GetBuffer(want, &out_buf);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    if (reopen_attempts < 2 && sess.Open()) {
                        ++reopen_attempts;
                        continue;
                    }
                    init_failed_.store(true, std::memory_order_release);
                    break;
                }
                if (SUCCEEDED(hr) && out_buf) {
                    size_t got = PopPcmFrames(out_buf, want);
                    if (got < want) {
                        std::memset(out_buf + got * kSrcFrameBytes, 0, (want - got) * kSrcFrameBytes);
                    }
                    sess.render->ReleaseBuffer(want, got > 0 ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
                }
            } else {
                // Keep output cleanly silent if padding is getting low (< 10 ms).
                UINT32 low_water = std::max<UINT32>(1, kSrcSampleRate / 100);
                if (padding < low_water) {
                    UINT32 silence_frames = std::min(frames_avail, low_water);
                    BYTE* out_buf = nullptr;
                    if (SUCCEEDED(sess.render->GetBuffer(silence_frames, &out_buf)) && out_buf) {
                        sess.render->ReleaseBuffer(silence_frames, AUDCLNT_BUFFERFLAGS_SILENT);
                    }
                }
            }
        } else {
            size_t avail_src_frames = QueuedBytes() / kSrcFrameBytes;
            if (avail_src_frames > 0) {
                double ratio = static_cast<double>(kSrcSampleRate) /
                               static_cast<double>(sess.mix_info.sample_rate);
                UINT32 max_dst_from_src = static_cast<UINT32>(
                    std::max<double>(1.0, std::floor(static_cast<double>(avail_src_frames) / ratio)));
                UINT32 dst_frames = std::min(frames_avail, max_dst_from_src);
                size_t src_needed = static_cast<size_t>(
                    std::max<double>(1.0, std::ceil(static_cast<double>(dst_frames) * ratio)));
                src_needed = std::min(src_needed, avail_src_frames);

                pcm_scratch.resize(src_needed * kSrcFrameBytes);
                size_t got = PopPcmFrames(pcm_scratch.data(), src_needed);
                if (got > 0) {
                    BYTE* out_buf = nullptr;
                    hr = sess.render->GetBuffer(dst_frames, &out_buf);
                    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                        if (reopen_attempts < 2 && sess.Open()) {
                            ++reopen_attempts;
                            continue;
                        }
                        init_failed_.store(true, std::memory_order_release);
                        break;
                    }
                    if (SUCCEEDED(hr) && out_buf) {
                        ConvertS16StereoToMix(
                            reinterpret_cast<const int16_t*>(pcm_scratch.data()), got,
                            out_buf, dst_frames, sess.mix_info);
                        sess.render->ReleaseBuffer(dst_frames, 0);
                    }
                }
            } else {
                UINT32 low_water = std::max<UINT32>(1, sess.mix_info.sample_rate / 100);
                if (padding < low_water) {
                    UINT32 silence_frames = std::min(frames_avail, low_water);
                    BYTE* out_buf = nullptr;
                    if (SUCCEEDED(sess.render->GetBuffer(silence_frames, &out_buf)) && out_buf) {
                        sess.render->ReleaseBuffer(silence_frames, AUDCLNT_BUFFERFLAGS_SILENT);
                    }
                }
            }
        }
    }

    sess.Close();
    if (com_inited) {
        CoUninitialize();
    }
}

} // namespace lanmirror
