#include "decoder.h"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <mferror.h>
#include <objbase.h>

#ifndef MF_E_TRANSFORM_STREAM_CHANGE
#define MF_E_TRANSFORM_STREAM_CHANGE ((HRESULT)0xC00D6D61L)
#endif
#ifndef MF_E_TRANSFORM_NEED_MORE_INPUT
#define MF_E_TRANSFORM_NEED_MORE_INPUT ((HRESULT)0xC00D6D72L)
#endif
#ifndef MF_E_NOTACCEPTING
#define MF_E_NOTACCEPTING ((HRESULT)0xC00D36B5L)
#endif
#endif // _WIN32

namespace lanmirror {

namespace {

class BitReader {
public:
    BitReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

    bool ReadBit(uint32_t& out) {
        if (byte_pos_ >= len_) return false;
        out = (data_[byte_pos_] >> (7 - bit_pos_)) & 1u;
        ++bit_pos_;
        if (bit_pos_ == 8) {
            bit_pos_ = 0;
            ++byte_pos_;
        }
        return true;
    }

    bool ReadBits(int count, uint32_t& out) {
        uint32_t val = 0;
        for (int i = 0; i < count; ++i) {
            uint32_t b = 0;
            if (!ReadBit(b)) return false;
            val = (val << 1) | b;
        }
        out = val;
        return true;
    }

    bool ReadUE(uint32_t& out) {
        int leading_zeros = 0;
        uint32_t b = 0;
        while (true) {
            if (!ReadBit(b)) return false;
            if (b != 0) break;
            ++leading_zeros;
            if (leading_zeros > 31) return false;
        }
        if (leading_zeros == 0) {
            out = 0;
            return true;
        }
        uint32_t suffix = 0;
        if (!ReadBits(leading_zeros, suffix)) return false;
        out = ((1u << leading_zeros) - 1u) + suffix;
        return true;
    }

    bool ReadSE(int32_t& out) {
        uint32_t ue = 0;
        if (!ReadUE(ue)) return false;
        if (ue == 0) {
            out = 0;
        } else if (ue & 1u) {
            out = static_cast<int32_t>((ue + 1u) >> 1);
        } else {
            out = -static_cast<int32_t>(ue >> 1);
        }
        return true;
    }

private:
    const uint8_t* data_;
    size_t len_;
    size_t byte_pos_ = 0;
    int bit_pos_ = 0;
};

std::vector<uint8_t> RemoveEmulationPrevention(const uint8_t* data, size_t len) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(len);
    int zero_count = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = data[i];
        if (zero_count >= 2 && b == 0x03) {
            zero_count = 0;
            continue;
        }
        rbsp.push_back(b);
        if (b == 0x00) {
            ++zero_count;
        } else {
            zero_count = 0;
        }
    }
    return rbsp;
}

bool SkipScalingList(BitReader& br, int size_of_scaling_list) {
    int32_t last_scale = 8;
    int32_t next_scale = 8;
    for (int j = 0; j < size_of_scaling_list; ++j) {
        if (next_scale != 0) {
            int32_t delta_scale = 0;
            if (!br.ReadSE(delta_scale)) return false;
            next_scale = (last_scale + delta_scale + 256) % 256;
        }
        last_scale = (next_scale == 0) ? last_scale : next_scale;
    }
    return true;
}

bool ParseSpsRbsp(const uint8_t* rbsp_data, size_t rbsp_len, int& out_w, int& out_h) {
    if (rbsp_len < 4) return false;
    BitReader br(rbsp_data, rbsp_len);

    uint32_t profile_idc = 0;
    uint32_t constraint_flags = 0;
    uint32_t level_idc = 0;
    uint32_t sps_id = 0;
    if (!br.ReadBits(8, profile_idc)) return false;
    if (!br.ReadBits(8, constraint_flags)) return false;
    if (!br.ReadBits(8, level_idc)) return false;
    if (!br.ReadUE(sps_id)) return false;

    uint32_t chroma_format_idc = 1;
    uint32_t separate_colour_plane_flag = 0;

    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44 || profile_idc == 83 ||
        profile_idc == 86 || profile_idc == 118 || profile_idc == 128 ||
        profile_idc == 138 || profile_idc == 139 || profile_idc == 134 ||
        profile_idc == 135) {
        if (!br.ReadUE(chroma_format_idc)) return false;
        if (chroma_format_idc == 3) {
            if (!br.ReadBit(separate_colour_plane_flag)) return false;
        }
        uint32_t bit_depth_luma_minus8 = 0;
        uint32_t bit_depth_chroma_minus8 = 0;
        uint32_t qpprime_flag = 0;
        uint32_t seq_scaling_matrix_present_flag = 0;
        if (!br.ReadUE(bit_depth_luma_minus8)) return false;
        if (!br.ReadUE(bit_depth_chroma_minus8)) return false;
        if (!br.ReadBit(qpprime_flag)) return false;
        if (!br.ReadBit(seq_scaling_matrix_present_flag)) return false;
        if (seq_scaling_matrix_present_flag) {
            int count = (chroma_format_idc != 3) ? 8 : 12;
            for (int i = 0; i < count; ++i) {
                uint32_t present = 0;
                if (!br.ReadBit(present)) return false;
                if (present) {
                    if (!SkipScalingList(br, i < 6 ? 16 : 64)) return false;
                }
            }
        }
    }

    uint32_t log2_max_frame_num_minus4 = 0;
    uint32_t pic_order_cnt_type = 0;
    if (!br.ReadUE(log2_max_frame_num_minus4)) return false;
    if (!br.ReadUE(pic_order_cnt_type)) return false;

    if (pic_order_cnt_type == 0) {
        uint32_t log2_max_poc_lsb_minus4 = 0;
        if (!br.ReadUE(log2_max_poc_lsb_minus4)) return false;
    } else if (pic_order_cnt_type == 1) {
        uint32_t delta_poc_always_zero = 0;
        int32_t offset_non_ref = 0;
        int32_t offset_top_bot = 0;
        uint32_t num_ref_frames_in_poc_cycle = 0;
        if (!br.ReadBit(delta_poc_always_zero)) return false;
        if (!br.ReadSE(offset_non_ref)) return false;
        if (!br.ReadSE(offset_top_bot)) return false;
        if (!br.ReadUE(num_ref_frames_in_poc_cycle)) return false;
        if (num_ref_frames_in_poc_cycle > 256) return false;
        for (uint32_t i = 0; i < num_ref_frames_in_poc_cycle; ++i) {
            int32_t offset = 0;
            if (!br.ReadSE(offset)) return false;
        }
    }

    uint32_t max_num_ref_frames = 0;
    uint32_t gaps_allowed = 0;
    uint32_t pic_width_in_mbs_minus1 = 0;
    uint32_t pic_height_in_map_units_minus1 = 0;
    uint32_t frame_mbs_only_flag = 0;
    if (!br.ReadUE(max_num_ref_frames)) return false;
    if (!br.ReadBit(gaps_allowed)) return false;
    if (!br.ReadUE(pic_width_in_mbs_minus1)) return false;
    if (!br.ReadUE(pic_height_in_map_units_minus1)) return false;
    if (!br.ReadBit(frame_mbs_only_flag)) return false;

    if (!frame_mbs_only_flag) {
        uint32_t mb_adaptive_frame_field_flag = 0;
        if (!br.ReadBit(mb_adaptive_frame_field_flag)) return false;
    }

    uint32_t direct_8x8_inference_flag = 0;
    uint32_t frame_cropping_flag = 0;
    if (!br.ReadBit(direct_8x8_inference_flag)) return false;
    if (!br.ReadBit(frame_cropping_flag)) return false;

    uint32_t crop_left = 0, crop_right = 0, crop_top = 0, crop_bottom = 0;
    if (frame_cropping_flag) {
        if (!br.ReadUE(crop_left)) return false;
        if (!br.ReadUE(crop_right)) return false;
        if (!br.ReadUE(crop_top)) return false;
        if (!br.ReadUE(crop_bottom)) return false;
    }

    uint32_t coded_w = (pic_width_in_mbs_minus1 + 1u) * 16u;
    uint32_t coded_h = (2u - frame_mbs_only_flag) * (pic_height_in_map_units_minus1 + 1u) * 16u;

    uint32_t crop_unit_x = 1;
    uint32_t crop_unit_y = 2u - frame_mbs_only_flag;
    uint32_t chroma_array_type = separate_colour_plane_flag ? 0u : chroma_format_idc;
    if (chroma_array_type != 0) {
        uint32_t sub_width_c = (chroma_format_idc == 3) ? 1u : 2u;
        uint32_t sub_height_c = (chroma_format_idc == 1) ? 2u : 1u;
        crop_unit_x = sub_width_c;
        crop_unit_y = sub_height_c * (2u - frame_mbs_only_flag);
    }

    uint32_t dx = (crop_left + crop_right) * crop_unit_x;
    uint32_t dy = (crop_top + crop_bottom) * crop_unit_y;
    if (dx >= coded_w || dy >= coded_h) return false;

    out_w = static_cast<int>(coded_w - dx);
    out_h = static_cast<int>(coded_h - dy);
    return out_w > 0 && out_h > 0;
}

template <typename Fn>
void VisitAnnexBNals(const uint8_t* data, size_t len, Fn&& on_nal) {
    if (!data || len < 3) return;
    size_t i = 0;
    auto find_start_code = [&](size_t from, size_t& sc_pos, size_t& sc_len) -> bool {
        for (size_t p = from; p + 2 < len; ++p) {
            if (data[p] == 0x00 && data[p + 1] == 0x00) {
                if (data[p + 2] == 0x01) {
                    sc_pos = p;
                    sc_len = 3;
                    return true;
                }
                if (p + 3 < len && data[p + 2] == 0x00 && data[p + 3] == 0x01) {
                    sc_pos = p;
                    sc_len = 4;
                    return true;
                }
            }
        }
        return false;
    };

    size_t sc_pos = 0, sc_len = 0;
    if (!find_start_code(i, sc_pos, sc_len)) return;
    size_t nal_start = sc_pos + sc_len;

    while (nal_start < len) {
        size_t next_pos = 0, next_len = 0;
        size_t nal_end = len;
        if (find_start_code(nal_start, next_pos, next_len)) {
            nal_end = next_pos;
        }
        if (nal_end > nal_start) {
            if (!on_nal(data + nal_start, nal_end - nal_start)) {
                return;
            }
        }
        if (nal_end == len) break;
        nal_start = next_pos + next_len;
    }
}

} // namespace

bool ParseSpsFromAnnexB(const uint8_t* data, size_t len, int& out_width, int& out_height) {
    bool parsed = false;
    VisitAnnexBNals(data, len, [&](const uint8_t* nal, size_t nal_len) {
        uint8_t nal_type = nal[0] & 0x1Fu;
        if (nal_type == 7 && nal_len > 1) {
            std::vector<uint8_t> rbsp = RemoveEmulationPrevention(nal + 1, nal_len - 1);
            if (ParseSpsRbsp(rbsp.data(), rbsp.size(), out_width, out_height)) {
                parsed = true;
                return false;
            }
        }
        return true;
    });
    return parsed;
}

bool AnnexBContainsSps(const uint8_t* data, size_t len) {
    bool found = false;
    VisitAnnexBNals(data, len, [&](const uint8_t* nal, size_t) {
        if ((nal[0] & 0x1Fu) == 7) {
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

#ifdef _WIN32

namespace {

// CLSID_CMSH264DecoderMFT from wmcodecdsp.h: {62ce7e72-4c71-4d20-b15d-452831a87d9d}
const CLSID kCLSID_CMSH264DecoderMFT = {
    0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}
};

// MF_LOW_LATENCY from mfapi.h: {9c27891a-ed7a-40e1-88e8-b22727a024ee}
const GUID kMF_LOW_LATENCY = {
    0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}
};

} // namespace

H264Decoder::~H264Decoder() {
    Shutdown();
}

void H264Decoder::Configure(RequestKeyframeFn on_req_kf, IMFDXGIDeviceManager* dxgi_mgr, bool allow_hw) {
    Shutdown();
    on_req_kf_ = std::move(on_req_kf);
    if (dxgi_mgr) {
        dxgi_mgr->AddRef();
        dxgi_mgr_.Attach(dxgi_mgr);
    }
    allow_hw_ = (allow_hw && dxgi_mgr_.Get() != nullptr);
}

bool H264Decoder::Init(int width, int height) {
    return CreateMft(width, height);
}

bool H264Decoder::ResetMft() {
    int w = (sps_width_ > 0) ? sps_width_ : cfg_width_;
    int h = (sps_height_ > 0) ? sps_height_ : cfg_height_;
    if (w <= 0 || h <= 0) {
        ReleaseMftOnly();
        initialized_ = false;
        return true;
    }
    has_decoded_any_frame_ = false;
    bool ok = CreateMft(w, h);
    if (ok) {
        MaybeRequestKeyframe();
    }
    return ok;
}

void H264Decoder::ReleaseMftOnly() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_.Reset();
    }
    hw_active_ = false;
    mft_provides_samples_ = false;
    coded_w_ = 0;
    coded_h_ = 0;
    display_w_ = 0;
    display_h_ = 0;
    crop_x_ = 0;
    crop_y_ = 0;
    default_stride_ = 0;
    std::memset(&out_stream_info_, 0, sizeof(out_stream_info_));
}

bool H264Decoder::TryCreateMftInstance(bool try_hw) {
    ComPtr<IMFTransform> mft;
    HRESULT hr = CoCreateInstance(kCLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&mft));
    if (FAILED(hr) || !mft) {
        return false;
    }

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
        attrs->SetUINT32(kMF_LOW_LATENCY, TRUE);
        if (try_hw) {
            UINT32 d3d11_aware = 0;
            if (FAILED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware)) || d3d11_aware == 0) {
                return false;
            }
        }
    } else if (try_hw) {
        return false;
    }

    if (try_hw) {
        if (!dxgi_mgr_) return false;
        hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                 reinterpret_cast<ULONG_PTR>(dxgi_mgr_.Get()));
        if (FAILED(hr)) {
            return false;
        }
        ComPtr<IMFAttributes> out_attrs;
        if (SUCCEEDED(mft->GetOutputStreamAttributes(0, &out_attrs)) && out_attrs) {
            out_attrs->SetUINT32(MF_SA_D3D11_BINDFLAGS,
                                 D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE);
        }
    }

    mft_ = std::move(mft);
    return true;
}

bool H264Decoder::CreateMft(int width, int height) {
    ReleaseMftOnly();
    if (width <= 0 || height <= 0) {
        initialized_ = false;
        return false;
    }

    if (allow_hw_ && !hw_disabled_ && dxgi_mgr_) {
        hw_active_ = true;
        if (TryCreateMftInstance(true) && ConfigureMft(width, height)) {
            initialized_ = true;
            wait_keyframe_ = true;
            prepend_config_ = true;
            return true;
        }
        // Hardware decode initialization failed; fall back to software decode path.
        ReleaseMftOnly();
        hw_disabled_ = true;
    }

    hw_active_ = false;
    if (TryCreateMftInstance(false) && ConfigureMft(width, height)) {
        initialized_ = true;
        wait_keyframe_ = true;
        prepend_config_ = true;
        return true;
    }

    ReleaseMftOnly();
    initialized_ = false;
    return false;
}

void H264Decoder::Shutdown() {
    ReleaseMftOnly();
    dxgi_mgr_.Reset();
    on_req_kf_ = nullptr;
    allow_hw_ = false;
    hw_disabled_ = false;
    has_decoded_any_frame_ = false;
    initialized_ = false;
    wait_keyframe_ = true;
    prepend_config_ = true;
    cfg_width_ = 0;
    cfg_height_ = 0;
    sps_width_ = 0;
    sps_height_ = 0;
    config_buf_.clear();
    last_pts_us_ = 0;
    has_last_pts_ = false;
    has_kf_req_ = false;
}

bool H264Decoder::ConfigureMft(int width, int height) {
    if (!mft_ || width <= 0 || height <= 0) return false;

    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);

    ComPtr<IMFMediaType> in_type;
    if (FAILED(MFCreateMediaType(&in_type)) || !in_type) return false;

    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE,
                       static_cast<UINT32>(width), static_cast<UINT32>(height));

    if (FAILED(mft_->SetInputType(0, in_type.Get(), 0))) {
        return false;
    }

    if (!SelectNv12OutputType()) {
        return false;
    }

    cfg_width_ = width;
    cfg_height_ = height;

    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool H264Decoder::SelectNv12OutputType() {
    if (!mft_) return false;

    for (DWORD idx = 0;; ++idx) {
        ComPtr<IMFMediaType> avail;
        HRESULT hr = mft_->GetOutputAvailableType(0, idx, &avail);
        if (FAILED(hr) || !avail) {
            break;
        }
        GUID subtype{};
        if (SUCCEEDED(avail->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
            IsEqualGUID(subtype, MFVideoFormat_NV12)) {
            if (SUCCEEDED(mft_->SetOutputType(0, avail.Get(), 0))) {
                UpdateOutputFormat();
                return true;
            }
        }
    }
    return false;
}

bool H264Decoder::HandleStreamChange() {
    if (!SelectNv12OutputType()) {
        return false;
    }
    return true;
}

void H264Decoder::UpdateOutputFormat() {
    if (!mft_) return;

    std::memset(&out_stream_info_, 0, sizeof(out_stream_info_));
    mft_->GetOutputStreamInfo(0, &out_stream_info_);
    DWORD sample_flags = MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
    if (hw_active_) {
        sample_flags |= MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES;
    }
    mft_provides_samples_ = (out_stream_info_.dwFlags & sample_flags) != 0;

    ComPtr<IMFMediaType> out_type;
    if (FAILED(mft_->GetOutputCurrentType(0, &out_type)) || !out_type) {
        return;
    }

    UINT32 w = 0, h = 0;
    if (SUCCEEDED(MFGetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
        coded_w_ = w;
        coded_h_ = h;
    }

    UINT32 stride_u32 = 0;
    if (SUCCEEDED(out_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_u32)) && stride_u32 > 0) {
        default_stride_ = static_cast<INT32>(stride_u32);
    } else {
        default_stride_ = static_cast<INT32>(coded_w_);
    }

    crop_x_ = 0;
    crop_y_ = 0;
    display_w_ = coded_w_;
    display_h_ = coded_h_;

    MFVideoArea area{};
    UINT32 area_cb = 0;
    if (SUCCEEDED(out_type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                    reinterpret_cast<UINT8*>(&area),
                                    sizeof(area), &area_cb)) &&
        area_cb == sizeof(area) &&
        area.Area.cx > 0 && area.Area.cy > 0 &&
        area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
        static_cast<UINT32>(area.OffsetX.value + area.Area.cx) <= coded_w_ &&
        static_cast<UINT32>(area.OffsetY.value + area.Area.cy) <= coded_h_) {
        crop_x_ = static_cast<UINT32>(area.OffsetX.value);
        crop_y_ = static_cast<UINT32>(area.OffsetY.value);
        display_w_ = static_cast<UINT32>(area.Area.cx);
        display_h_ = static_cast<UINT32>(area.Area.cy);
    } else if (sps_width_ > 0 && sps_height_ > 0 &&
               static_cast<UINT32>(sps_width_) <= coded_w_ &&
               static_cast<UINT32>(sps_height_) <= coded_h_) {
        display_w_ = static_cast<UINT32>(sps_width_);
        display_h_ = static_cast<UINT32>(sps_height_);
    }
}

void H264Decoder::OnVideoConfig(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;

    config_buf_.assign(data, data + len);
    prepend_config_ = true;

    int parsed_w = 0, parsed_h = 0;
    if (ParseSpsFromAnnexB(data, len, parsed_w, parsed_h)) {
        sps_width_ = parsed_w;
        sps_height_ = parsed_h;

        if (!initialized_) {
            CreateMft(parsed_w, parsed_h);
        } else if (parsed_w != cfg_width_ || parsed_h != cfg_height_) {
            if (!ConfigureMft(parsed_w, parsed_h)) {
                // SetInputType or output selection failed on resolution change: rebuild MFT.
                CreateMft(parsed_w, parsed_h);
            }
            wait_keyframe_ = true;
            prepend_config_ = true;
        }
    }
}

void H264Decoder::NotifyFrameDropped() {
    MaybeRequestKeyframe();
}

void H264Decoder::MaybeRequestKeyframe() {
    if (!on_req_kf_) return;
    auto now = std::chrono::steady_clock::now();
    if (!has_kf_req_ ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_kf_req_).count() >= 1000) {
        has_kf_req_ = true;
        last_kf_req_ = now;
        on_req_kf_();
    }
}

ComPtr<IMFSample> H264Decoder::CreateOutputSample() {
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) return {};

    DWORD min_bytes = (coded_w_ > 0 && coded_h_ > 0)
                          ? (static_cast<DWORD>(std::max<INT32>(default_stride_, static_cast<INT32>(coded_w_))) *
                             coded_h_ * 3 / 2)
                          : 0;
    DWORD alloc_bytes = std::max<DWORD>(out_stream_info_.cbSize, min_bytes);
    if (alloc_bytes == 0) alloc_bytes = 1920 * 1088 * 3 / 2;

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(alloc_bytes, &buf)) || !buf) return {};
    if (FAILED(sample->AddBuffer(buf.Get()))) return {};
    return sample;
}

bool H264Decoder::ExtractNv12FromSample(IMFSample* sample, DecodedFrame& out_frame) {
    if (!sample || coded_w_ == 0 || coded_h_ == 0) return false;

    DWORD buf_count = 0;
    if (FAILED(sample->GetBufferCount(&buf_count)) || buf_count == 0) return false;

    ComPtr<IMFMediaBuffer> buf;
    if (buf_count == 1) {
        if (FAILED(sample->GetBufferByIndex(0, &buf)) || !buf) return false;
    } else {
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
    }

    UINT32 even_w = display_w_ & ~1u;
    UINT32 even_h = display_h_ & ~1u;
    if (even_w < 2 || even_h < 2) return false;

    out_frame.width = static_cast<int>(even_w);
    out_frame.height = static_cast<int>(even_h);
    out_frame.y.resize(static_cast<size_t>(even_w) * even_h);
    out_frame.uv.resize(static_cast<size_t>(even_w) * (even_h / 2));

    UINT32 cx = crop_x_ & ~1u;
    UINT32 cy = crop_y_ & ~1u;

    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&buf2d))) && buf2d) {
        BYTE* scanline0 = nullptr;
        LONG pitch_long = 0;
        if (FAILED(buf2d->Lock2D(&scanline0, &pitch_long)) || !scanline0) {
            return false;
        }
        ptrdiff_t pitch = static_cast<ptrdiff_t>(pitch_long);
        const BYTE* y_base = scanline0 + static_cast<ptrdiff_t>(cy) * pitch + cx;
        for (UINT32 r = 0; r < even_h; ++r) {
            std::memcpy(out_frame.y.data() + static_cast<size_t>(r) * even_w,
                        y_base + static_cast<ptrdiff_t>(r) * pitch,
                        even_w);
        }
        const BYTE* uv_base = scanline0 +
                              static_cast<ptrdiff_t>(coded_h_) * pitch +
                              static_cast<ptrdiff_t>(cy / 2) * pitch + cx;
        for (UINT32 r = 0; r < even_h / 2; ++r) {
            std::memcpy(out_frame.uv.data() + static_cast<size_t>(r) * even_w,
                        uv_base + static_cast<ptrdiff_t>(r) * pitch,
                        even_w);
        }
        buf2d->Unlock2D();
        return true;
    }

    BYTE* data = nullptr;
    DWORD max_len = 0, cur_len = 0;
    if (FAILED(buf->Lock(&data, &max_len, &cur_len)) || !data) {
        return false;
    }

    size_t stride = static_cast<size_t>(
        default_stride_ > 0 ? default_stride_ : static_cast<INT32>(coded_w_));
    size_t plane_h = coded_h_;
    if (stride == 0 || cur_len < stride * (cy + even_h) + stride * ((cy + even_h) / 2)) {
        buf->Unlock();
        return false;
    }
    if (cur_len < stride * plane_h * 3 / 2) {
        plane_h = (cur_len * 2) / (3 * stride);
    }

    const BYTE* y_base = data + static_cast<size_t>(cy) * stride + cx;
    for (UINT32 r = 0; r < even_h; ++r) {
        std::memcpy(out_frame.y.data() + static_cast<size_t>(r) * even_w,
                    y_base + static_cast<size_t>(r) * stride,
                    even_w);
    }

    const BYTE* uv_base = data + plane_h * stride + static_cast<size_t>(cy / 2) * stride + cx;
    for (UINT32 r = 0; r < even_h / 2; ++r) {
        std::memcpy(out_frame.uv.data() + static_cast<size_t>(r) * even_w,
                    uv_base + static_cast<size_t>(r) * stride,
                    even_w);
    }

    buf->Unlock();
    return true;
}

bool H264Decoder::ExtractSample(const ComPtr<IMFSample>& sample, DecodedFrame& out_frame) {
    if (!sample || coded_w_ == 0 || coded_h_ == 0) return false;

    UINT32 even_w = display_w_ & ~1u;
    UINT32 even_h = display_h_ & ~1u;
    if (even_w < 2 || even_h < 2) return false;

    UINT32 cx = crop_x_ & ~1u;
    UINT32 cy = crop_y_ & ~1u;

    if (hw_active_) {
        DWORD buf_count = 0;
        if (SUCCEEDED(sample->GetBufferCount(&buf_count)) && buf_count >= 1) {
            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) && buf) {
                ComPtr<IMFDXGIBuffer> dxgi_buf;
                if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&dxgi_buf))) && dxgi_buf) {
                    ComPtr<ID3D11Texture2D> tex;
                    UINT subres = 0;
                    if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&tex))) && tex &&
                        SUCCEEDED(dxgi_buf->GetSubresourceIndex(&subres))) {
                        D3D11_TEXTURE2D_DESC desc{};
                        tex->GetDesc(&desc);
                        if (desc.Format == DXGI_FORMAT_NV12) {
                            out_frame.is_hw = true;
                            out_frame.width = static_cast<int>(even_w);
                            out_frame.height = static_cast<int>(even_h);
                            out_frame.hw_sample = sample;
                            out_frame.hw_tex = std::move(tex);
                            out_frame.hw_subresource = subres;
                            out_frame.crop_x = cx;
                            out_frame.crop_y = cy;
                            out_frame.y.clear();
                            out_frame.uv.clear();
                            return true;
                        }
                    }
                }
            }
        }
    }

    out_frame.is_hw = false;
    out_frame.hw_sample.Reset();
    out_frame.hw_tex.Reset();
    out_frame.hw_subresource = 0;
    out_frame.crop_x = 0;
    out_frame.crop_y = 0;
    return ExtractNv12FromSample(sample.Get(), out_frame);
}

bool H264Decoder::DrainOutputs(DecodedFrame& out_frame, bool& got_frame) {
    got_frame = false;
    if (!mft_) return false;

    ComPtr<IMFSample> latest_sample;

    for (;;) {
        MFT_OUTPUT_DATA_BUFFER out_data{};
        out_data.dwStreamID = 0;

        ComPtr<IMFSample> caller_sample;
        if (!mft_provides_samples_) {
            caller_sample = CreateOutputSample();
            if (!caller_sample) {
                return false;
            }
            out_data.pSample = caller_sample.Get();
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &out_data, &status);
        if (out_data.pEvents) {
            out_data.pEvents->Release();
            out_data.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (mft_provides_samples_ && out_data.pSample) {
                out_data.pSample->Release();
            }
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (mft_provides_samples_ && out_data.pSample) {
                out_data.pSample->Release();
            }
            if (!HandleStreamChange()) {
                return false;
            }
            continue;
        }
        if (FAILED(hr)) {
            if (mft_provides_samples_ && out_data.pSample) {
                out_data.pSample->Release();
            }
            return false;
        }

        ComPtr<IMFSample> produced;
        if (mft_provides_samples_) {
            produced.Attach(out_data.pSample);
        } else {
            produced = caller_sample;
        }
        if (produced) {
            // Drop older decoded sample and keep only the latest one.
            latest_sample = std::move(produced);
        }
    }

    if (latest_sample) {
        if (ExtractSample(latest_sample, out_frame)) {
            out_frame.seq = ++frame_seq_;
            got_frame = true;
        } else {
            return false;
        }
    }
    return true;
}

bool H264Decoder::OnVideoFrame(const uint8_t* data, size_t len, bool is_keyframe,
                               uint64_t timestamp_us, DecodedFrame& out_frame, bool& got_frame) {
    got_frame = false;
    if (!data || len == 0) return false;

    if (!initialized_) {
        int sw = 0, sh = 0;
        if (ParseSpsFromAnnexB(data, len, sw, sh)) {
            sps_width_ = sw;
            sps_height_ = sh;
            if (!CreateMft(sw, sh)) return false;
        } else {
            return false;
        }
    }

    if (wait_keyframe_) {
        if (!is_keyframe) {
            MaybeRequestKeyframe();
            return true;
        }
        wait_keyframe_ = false;
    }

    auto build_input_sample = [&]() -> ComPtr<IMFSample> {
        bool need_prepend = is_keyframe && !config_buf_.empty() &&
                            (prepend_config_ || !AnnexBContainsSps(data, len));
        size_t total_len = len + (need_prepend ? config_buf_.size() : 0);

        ComPtr<IMFMediaBuffer> in_buf;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(total_len), &in_buf)) || !in_buf) {
            return {};
        }

        BYTE* dst = nullptr;
        if (FAILED(in_buf->Lock(&dst, nullptr, nullptr)) || !dst) {
            return {};
        }
        if (need_prepend) {
            std::memcpy(dst, config_buf_.data(), config_buf_.size());
            std::memcpy(dst + config_buf_.size(), data, len);
            prepend_config_ = false;
        } else {
            std::memcpy(dst, data, len);
        }
        in_buf->Unlock();
        in_buf->SetCurrentLength(static_cast<DWORD>(total_len));

        ComPtr<IMFSample> in_sample;
        if (FAILED(MFCreateSample(&in_sample)) || !in_sample) {
            return {};
        }
        if (FAILED(in_sample->AddBuffer(in_buf.Get()))) {
            return {};
        }

        LONGLONG pts_hns = static_cast<LONGLONG>(timestamp_us) * 10LL;
        LONGLONG dur_hns = 333333LL; // 33.3 ms default
        if (has_last_pts_ && timestamp_us > last_pts_us_) {
            uint64_t delta_us = timestamp_us - last_pts_us_;
            if (delta_us >= 4000 && delta_us <= 200000) {
                dur_hns = static_cast<LONGLONG>(delta_us) * 10LL;
            }
        }
        last_pts_us_ = timestamp_us;
        has_last_pts_ = true;

        in_sample->SetSampleTime(pts_hns);
        in_sample->SetSampleDuration(dur_hns);
        return in_sample;
    };

    bool retried_sw = false;
    for (;;) {
        ComPtr<IMFSample> in_sample = build_input_sample();
        if (!in_sample) {
            return false;
        }

        HRESULT hr = mft_->ProcessInput(0, in_sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            DecodedFrame pre_drain;
            bool pre_got = false;
            if (!DrainOutputs(pre_drain, pre_got)) {
                hr = E_FAIL;
            } else {
                if (pre_got) {
                    has_decoded_any_frame_ = true;
                    out_frame = std::move(pre_drain);
                    out_frame.timestamp_us = timestamp_us;
                    got_frame = true;
                }
                hr = mft_->ProcessInput(0, in_sample.Get(), 0);
            }
        }

        if (SUCCEEDED(hr)) {
            DecodedFrame drained;
            bool drained_ok = false;
            if (DrainOutputs(drained, drained_ok)) {
                if (drained_ok) {
                    has_decoded_any_frame_ = true;
                    out_frame = std::move(drained);
                    out_frame.timestamp_us = timestamp_us;
                    got_frame = true;
                }
                return true;
            }
        }

        // If hardware decoding fails before producing any frame, automatically fall back to software.
        if (hw_active_ && !has_decoded_any_frame_ && !retried_sw) {
            retried_sw = true;
            hw_disabled_ = true;
            int w = (sps_width_ > 0) ? sps_width_ : cfg_width_;
            int h = (sps_height_ > 0) ? sps_height_ : cfg_height_;
            if (CreateMft(w, h)) {
                if (is_keyframe) {
                    wait_keyframe_ = false;
                    prepend_config_ = true;
                    continue;
                }
                MaybeRequestKeyframe();
                return true;
            }
        }

        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
        wait_keyframe_ = true;
        prepend_config_ = true;
        MaybeRequestKeyframe();
        return false;
    }
}

#endif // _WIN32

} // namespace lanmirror
