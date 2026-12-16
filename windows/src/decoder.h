#pragma once

#include "protocol.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <vector>

#ifdef _WIN32
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#endif

namespace lanmirror {

struct DecodedFrame {
    int width = 0;
    int height = 0;
    bool is_hw = false;
    std::vector<uint8_t> y;
    std::vector<uint8_t> uv;
#ifdef _WIN32
    ComPtr<IMFSample> hw_sample;
    ComPtr<ID3D11Texture2D> hw_tex;
    UINT hw_subresource = 0;
    UINT crop_x = 0;
    UINT crop_y = 0;
#endif
    uint64_t timestamp_us = 0;
    uint64_t seq = 0;
};

// Parses SPS NAL unit from an Annex B byte stream and outputs cropped width/height.
bool ParseSpsFromAnnexB(const uint8_t* data, size_t len, int& out_width, int& out_height);

// Returns true if the Annex B byte stream contains an SPS NAL unit (type 7).
bool AnnexBContainsSps(const uint8_t* data, size_t len);

#ifdef _WIN32

class H264Decoder {
public:
    using RequestKeyframeFn = std::function<void()>;

    H264Decoder() = default;
    ~H264Decoder();

    H264Decoder(const H264Decoder&) = delete;
    H264Decoder& operator=(const H264Decoder&) = delete;

    void Configure(RequestKeyframeFn on_req_kf, IMFDXGIDeviceManager* dxgi_mgr, bool allow_hw);
    bool Init(int width, int height);
    bool ResetMft();
    void Shutdown();

    void OnVideoConfig(const uint8_t* data, size_t len);
    void NotifyFrameDropped();
    bool OnVideoFrame(const uint8_t* data, size_t len, bool is_keyframe,
                      uint64_t timestamp_us, DecodedFrame& out_frame, bool& got_frame);
    bool IsHardwareActive() const { return hw_active_; }

private:
    bool CreateMft(int width, int height);
    bool TryCreateMftInstance(bool try_hw);
    void ReleaseMftOnly();
    bool ConfigureMft(int width, int height);
    bool SelectNv12OutputType();
    bool HandleStreamChange();
    void UpdateOutputFormat();
    bool DrainOutputs(DecodedFrame& out_frame, bool& got_frame);
    bool ExtractSample(const ComPtr<IMFSample>& sample, DecodedFrame& out_frame);
    bool ExtractNv12FromSample(IMFSample* sample, DecodedFrame& out_frame);
    ComPtr<IMFSample> CreateOutputSample();
    void MaybeRequestKeyframe();

    ComPtr<IMFTransform> mft_;
    ComPtr<IMFDXGIDeviceManager> dxgi_mgr_;
    RequestKeyframeFn on_req_kf_;

    bool allow_hw_ = false;
    bool hw_disabled_ = false;
    bool hw_active_ = false;
    bool has_decoded_any_frame_ = false;
    bool initialized_ = false;
    bool mft_provides_samples_ = false;
    bool wait_keyframe_ = true;
    bool prepend_config_ = true;

    int cfg_width_ = 0;
    int cfg_height_ = 0;
    int sps_width_ = 0;
    int sps_height_ = 0;

    UINT32 coded_w_ = 0;
    UINT32 coded_h_ = 0;
    UINT32 display_w_ = 0;
    UINT32 display_h_ = 0;
    UINT32 crop_x_ = 0;
    UINT32 crop_y_ = 0;
    INT32 default_stride_ = 0;
    MFT_OUTPUT_STREAM_INFO out_stream_info_{};

    std::vector<uint8_t> config_buf_;
    uint64_t last_pts_us_ = 0;
    bool has_last_pts_ = false;
    uint64_t frame_seq_ = 0;

    std::chrono::steady_clock::time_point last_kf_req_{};
    bool has_kf_req_ = false;
};

#endif // _WIN32

} // namespace lanmirror
