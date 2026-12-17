#include "renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <d3d10.h>
#include <mfapi.h>
#endif

namespace lanmirror {

LetterboxRect ComputeLetterboxRect(int win_w, int win_h, int content_w, int content_h) {
    LetterboxRect r;
    if (win_w <= 0 || win_h <= 0 || content_w <= 0 || content_h <= 0) {
        return r;
    }

    int64_t lhs = static_cast<int64_t>(win_w) * content_h;
    int64_t rhs = static_cast<int64_t>(win_h) * content_w;

    if (lhs > rhs) {
        r.h = win_h;
        r.w = std::max(1, static_cast<int>((static_cast<int64_t>(win_h) * content_w + content_h / 2) / content_h));
        r.x = (win_w - r.w) / 2;
        r.y = 0;
    } else {
        r.w = win_w;
        r.h = std::max(1, static_cast<int>((static_cast<int64_t>(win_w) * content_h + content_w / 2) / content_w));
        r.x = 0;
        r.y = (win_h - r.h) / 2;
    }
    return r;
}

bool ClientToNormalized(int px, int py, const LetterboxRect& lb, bool clamp_inside,
                        double& out_nx, double& out_ny) {
    if (lb.w <= 0 || lb.h <= 0) return false;

    if (!clamp_inside) {
        if (px < lb.x || px >= lb.x + lb.w || py < lb.y || py >= lb.y + lb.h) {
            return false;
        }
    }

    double nx = static_cast<double>(px - lb.x) / static_cast<double>(lb.w);
    double ny = static_cast<double>(py - lb.y) / static_cast<double>(lb.h);

    out_nx = std::clamp(nx, 0.0, 1.0);
    out_ny = std::clamp(ny, 0.0, 1.0);
    return true;
}

#ifdef _WIN32

namespace {

typedef HRESULT(WINAPI* FnD3DCompile)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

const char* kVertexShaderSrc = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float x = (id & 2) ? 1.0f : -1.0f;
    float y = (id & 1) ? 1.0f : -1.0f;
    float u = (id & 2) ? 1.0f : 0.0f;
    float v = (id & 1) ? 0.0f : 1.0f;
    o.pos = float4(x, y, 0.0f, 1.0f);
    o.uv  = float2(u, v);
    return o;
}
)";

const char* kPixelShaderSrc = R"(
Texture2D texY  : register(t0);
Texture2D texUV : register(t1);
SamplerState sampLinear : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float4 PSMain(VSOut inp) : SV_Target {
    float y_raw = texY.Sample(sampLinear, inp.uv).r;
    float2 uv_raw = texUV.Sample(sampLinear, inp.uv).rg;

    float y = (y_raw - (16.0f / 255.0f)) * (255.0f / 219.0f);
    float u = (uv_raw.x - (128.0f / 255.0f)) * (255.0f / 224.0f);
    float v = (uv_raw.y - (128.0f / 255.0f)) * (255.0f / 224.0f);

    float r = y + 1.402f * v;
    float g = y - 0.344136f * u - 0.714136f * v;
    float b = y + 1.772f * u;

    return float4(saturate(float3(r, g, b)), 1.0f);
}
)";

const char* kOverlayVSSrc = R"(
struct VSIn {
    float2 pos : POSITION;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR0;
};
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR0;
};
VSOut OverlayVS(VSIn inp) {
    VSOut o;
    o.pos = float4(inp.pos, 0.0f, 1.0f);
    o.uv  = inp.uv;
    o.col = inp.col;
    return o;
}
)";

const char* kOverlayColorPSSrc = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR0;
};
float4 OverlayColorPS(VSOut inp) : SV_Target {
    return inp.col;
}
)";

const char* kOverlayTextPSSrc = R"(
Texture2D texFont : register(t0);
SamplerState sampLinear : register(s0);
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR0;
};
float4 OverlayTextPS(VSOut inp) : SV_Target {
    float a = texFont.Sample(sampLinear, inp.uv).r;
    return float4(inp.col.rgb, inp.col.a * a);
}
)";

struct OverlayVertex {
    float x, y;
    float u, v;
    float r, g, b, a;
};

constexpr size_t kMaxOverlayVerts = 8192;
constexpr int kAtlasW = 512;
constexpr int kAtlasH = 256;
constexpr int kAtlasCell = 32;
constexpr int kAtlasCols = 16;

} // namespace

D3D11Renderer::~D3D11Renderer() {
    Shutdown();
}

bool D3D11Renderer::Init(HWND hwnd, int client_w, int client_h) {
    ReleaseDeviceResources(false);
    if (!InitDeviceResources(hwnd, client_w, client_h)) {
        Shutdown();
        return false;
    }
    return true;
}

bool D3D11Renderer::Recreate(HWND hwnd, int client_w, int client_h) {
    ReleaseDeviceResources(true);
    if (!InitDeviceResources(hwnd, client_w, client_h)) {
        ReleaseDeviceResources(false);
        return false;
    }
    return true;
}

bool D3D11Renderer::InitDeviceResources(HWND hwnd, int client_w, int client_h) {
    hwnd_ = hwnd;
    win_w_ = std::max(1, client_w);
    win_h_ = std::max(1, client_h);
    device_lost_ = false;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    auto try_create = [&](DXGI_SWAP_EFFECT swap_effect, UINT buffer_count) -> HRESULT {
        DXGI_SWAP_CHAIN_DESC scd{};
        scd.BufferCount = buffer_count;
        scd.BufferDesc.Width = static_cast<UINT>(win_w_);
        scd.BufferDesc.Height = static_cast<UINT>(win_h_);
        scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.OutputWindow = hwnd_;
        scd.SampleDesc.Count = 1;
        scd.SampleDesc.Quality = 0;
        scd.Windowed = TRUE;
        scd.SwapEffect = swap_effect;

        D3D_FEATURE_LEVEL chosen{};
        return D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            levels, static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
            D3D11_SDK_VERSION, &scd,
            &swap_chain_, &device_, &chosen, &context_);
    };

    // Prefer DXGI_SWAP_EFFECT_FLIP_DISCARD (4) on Win10+, fall back to DISCARD on Win7/8.
    HRESULT hr = try_create(static_cast<DXGI_SWAP_EFFECT>(4), 2);
    if (FAILED(hr)) {
        swap_chain_.Reset();
        device_.Reset();
        context_.Reset();
        hr = try_create(DXGI_SWAP_EFFECT_DISCARD, 1);
    }
    if (FAILED(hr) || !device_ || !context_ || !swap_chain_) {
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    if (!dxgi_dev_mgr_) {
        if (FAILED(MFCreateDXGIDeviceManager(&dxgi_reset_token_, &dxgi_dev_mgr_))) {
            dxgi_dev_mgr_.Reset();
            dxgi_reset_token_ = 0;
        }
    }
    if (dxgi_dev_mgr_) {
        if (FAILED(dxgi_dev_mgr_->ResetDevice(device_.Get(), dxgi_reset_token_))) {
            dxgi_dev_mgr_.Reset();
            dxgi_reset_token_ = 0;
        }
    }

    supports_nv12_srv_ = dxgi_dev_mgr_ && ProbeNv12SrvSupport();

    ComPtr<IDXGIFactory> factory;
    if (SUCCEEDED(swap_chain_->GetParent(IID_PPV_ARGS(&factory))) && factory) {
        factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
    }

    if (!CreateRenderTarget() || !CompileShaders()) {
        return false;
    }

    D3D11_SAMPLER_DESC samp_desc{};
    samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&samp_desc, &sampler_)) || !sampler_) {
        return false;
    }

    D3D11_RASTERIZER_DESC rast_desc{};
    rast_desc.FillMode = D3D11_FILL_SOLID;
    rast_desc.CullMode = D3D11_CULL_NONE;
    rast_desc.DepthClipEnable = TRUE;
    if (FAILED(device_->CreateRasterizerState(&rast_desc, &rasterizer_)) || !rasterizer_) {
        return false;
    }

    return true;
}

void D3D11Renderer::ReleaseDeviceResources(bool keep_dxgi_mgr) {
    font_srv_.Reset();
    font_tex_.Reset();
    overlay_vb_.Reset();
    overlay_blend_.Reset();
    overlay_il_.Reset();
    overlay_text_ps_.Reset();
    overlay_color_ps_.Reset();
    overlay_vs_.Reset();
    overlay_init_failed_ = false;

    bound_hw_sample_.Reset();
    tex_nv12_.Reset();
    tex_y_.Reset();
    srv_y_.Reset();
    tex_uv_.Reset();
    srv_uv_.Reset();
    sampler_.Reset();
    rasterizer_.Reset();
    vs_.Reset();
    ps_.Reset();
    rtv_.Reset();
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    swap_chain_.Reset();
    context_.Reset();
    device_.Reset();
    if (!keep_dxgi_mgr) {
        dxgi_dev_mgr_.Reset();
        dxgi_reset_token_ = 0;
    }

    tex_w_ = 0;
    tex_h_ = 0;
    has_frame_ = false;
    supports_nv12_srv_ = false;
    device_lost_ = false;
}

void D3D11Renderer::Shutdown() {
    ReleaseDeviceResources(false);
    hwnd_ = nullptr;
    win_w_ = 0;
    win_h_ = 0;
}

bool D3D11Renderer::MarkIfDeviceLost(HRESULT hr) {
    if (hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
        device_lost_ = true;
        return true;
    }
    if (FAILED(hr) && device_) {
        HRESULT reason = device_->GetDeviceRemovedReason();
        if (FAILED(reason)) {
            device_lost_ = true;
            return true;
        }
    }
    return false;
}

bool D3D11Renderer::ProbeNv12SrvSupport() {
    if (!device_) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 16;
    desc.Height = 16;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> test_tex;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &test_tex)) || !test_tex) {
        return false;
    }
    ComPtr<ID3D11ShaderResourceView> y_srv, uv_srv;
    return CreateNv12Srvs(test_tex.Get(), y_srv, uv_srv);
}

bool D3D11Renderer::CreateNv12Srvs(ID3D11Texture2D* tex,
                                   ComPtr<ID3D11ShaderResourceView>& out_y,
                                   ComPtr<ID3D11ShaderResourceView>& out_uv) {
    if (!device_ || !tex) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC y_desc{};
    y_desc.Format = DXGI_FORMAT_R8_UNORM;
    y_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    y_desc.Texture2D.MostDetailedMip = 0;
    y_desc.Texture2D.MipLevels = 1;

    HRESULT hr = device_->CreateShaderResourceView(tex, &y_desc, &out_y);
    if (FAILED(hr) || !out_y) {
        MarkIfDeviceLost(hr);
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC uv_desc{};
    uv_desc.Format = DXGI_FORMAT_R8G8_UNORM;
    uv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    uv_desc.Texture2D.MostDetailedMip = 0;
    uv_desc.Texture2D.MipLevels = 1;

    hr = device_->CreateShaderResourceView(tex, &uv_desc, &out_uv);
    if (FAILED(hr) || !out_uv) {
        MarkIfDeviceLost(hr);
        out_y.Reset();
        return false;
    }
    return true;
}

bool D3D11Renderer::CreateRenderTarget() {
    rtv_.Reset();
    if (!swap_chain_ || !device_) return false;

    ComPtr<ID3D11Texture2D> back_buf;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&back_buf))) || !back_buf) {
        return false;
    }
    return SUCCEEDED(device_->CreateRenderTargetView(back_buf.Get(), nullptr, &rtv_)) && rtv_;
}

bool D3D11Renderer::CompileShaders() {
    HMODULE mod = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!mod) {
        mod = LoadLibraryW(L"d3dcompiler_43.dll");
    }
    if (!mod) return false;

    FnD3DCompile compile_fn = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
    if (!compile_fn) {
        FreeLibrary(mod);
        return false;
    }

    ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
    HRESULT hr = compile_fn(kVertexShaderSrc, std::strlen(kVertexShaderSrc),
                            "vs.hlsl", nullptr, nullptr, "VSMain", "vs_4_0",
                            0, 0, &vs_blob, &err_blob);
    if (FAILED(hr) || !vs_blob) {
        FreeLibrary(mod);
        return false;
    }

    err_blob.Reset();
    hr = compile_fn(kPixelShaderSrc, std::strlen(kPixelShaderSrc),
                    "ps.hlsl", nullptr, nullptr, "PSMain", "ps_4_0",
                    0, 0, &ps_blob, &err_blob);
    FreeLibrary(mod);
    if (FAILED(hr) || !ps_blob) {
        return false;
    }

    if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                           nullptr, &vs_)) || !vs_) {
        return false;
    }
    if (FAILED(device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                          nullptr, &ps_)) || !ps_) {
        return false;
    }
    return true;
}

bool D3D11Renderer::Resize(int client_w, int client_h) {
    if (!swap_chain_ || !context_) return false;
    if (client_w <= 0 || client_h <= 0) return true;

    win_w_ = client_w;
    win_h_ = client_h;

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    rtv_.Reset();
    context_->Flush();

    HRESULT hr = swap_chain_->ResizeBuffers(0, static_cast<UINT>(win_w_), static_cast<UINT>(win_h_),
                                            DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        MarkIfDeviceLost(hr);
        return false;
    }
    return CreateRenderTarget();
}

bool D3D11Renderer::EnsureSwTextures(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (tex_w_ == w && tex_h_ == h && tex_y_ && tex_uv_ && srv_y_ && srv_uv_) {
        return true;
    }

    bound_hw_sample_.Reset();
    tex_nv12_.Reset();
    tex_y_.Reset();
    srv_y_.Reset();
    tex_uv_.Reset();
    srv_uv_.Reset();

    D3D11_TEXTURE2D_DESC desc_y{};
    desc_y.Width = static_cast<UINT>(w);
    desc_y.Height = static_cast<UINT>(h);
    desc_y.MipLevels = 1;
    desc_y.ArraySize = 1;
    desc_y.Format = DXGI_FORMAT_R8_UNORM;
    desc_y.SampleDesc.Count = 1;
    desc_y.Usage = D3D11_USAGE_DYNAMIC;
    desc_y.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc_y.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    HRESULT hr = device_->CreateTexture2D(&desc_y, nullptr, &tex_y_);
    if (FAILED(hr) || !tex_y_) {
        MarkIfDeviceLost(hr);
        return false;
    }
    hr = device_->CreateShaderResourceView(tex_y_.Get(), nullptr, &srv_y_);
    if (FAILED(hr) || !srv_y_) {
        MarkIfDeviceLost(hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC desc_uv = desc_y;
    desc_uv.Width = static_cast<UINT>(w / 2);
    desc_uv.Height = static_cast<UINT>(h / 2);
    desc_uv.Format = DXGI_FORMAT_R8G8_UNORM;

    hr = device_->CreateTexture2D(&desc_uv, nullptr, &tex_uv_);
    if (FAILED(hr) || !tex_uv_) {
        MarkIfDeviceLost(hr);
        return false;
    }
    hr = device_->CreateShaderResourceView(tex_uv_.Get(), nullptr, &srv_uv_);
    if (FAILED(hr) || !srv_uv_) {
        MarkIfDeviceLost(hr);
        return false;
    }

    tex_w_ = w;
    tex_h_ = h;
    return true;
}

bool D3D11Renderer::EnsureNv12Texture(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (tex_w_ == w && tex_h_ == h && tex_nv12_ && srv_y_ && srv_uv_) {
        return true;
    }

    bound_hw_sample_.Reset();
    tex_y_.Reset();
    tex_uv_.Reset();
    tex_nv12_.Reset();
    srv_y_.Reset();
    srv_uv_.Reset();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &tex_nv12_);
    if (FAILED(hr) || !tex_nv12_) {
        MarkIfDeviceLost(hr);
        return false;
    }
    if (!CreateNv12Srvs(tex_nv12_.Get(), srv_y_, srv_uv_)) {
        tex_nv12_.Reset();
        return false;
    }

    tex_w_ = w;
    tex_h_ = h;
    return true;
}

bool D3D11Renderer::UploadFrame(const DecodedFrame& frame) {
    if (!device_ || !context_ || device_lost_) return false;
    if (frame.width < 2 || frame.height < 2) return false;

    if (frame.is_hw && frame.hw_tex) {
        ComPtr<ID3D11Device> tex_dev;
        frame.hw_tex->GetDevice(&tex_dev);
        if (tex_dev.Get() != device_.Get()) {
            // Stale frame produced on previous device before reset.
            return false;
        }

        int even_w = frame.width & ~1;
        int even_h = frame.height & ~1;
        if (even_w < 2 || even_h < 2) return false;

        D3D11_TEXTURE2D_DESC src_desc{};
        frame.hw_tex->GetDesc(&src_desc);
        if (src_desc.Format != DXGI_FORMAT_NV12) return false;

        if ((src_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
            src_desc.ArraySize == 1 &&
            frame.crop_x == 0 && frame.crop_y == 0 &&
            src_desc.Width == static_cast<UINT>(even_w) &&
            src_desc.Height == static_cast<UINT>(even_h)) {
            ComPtr<ID3D11ShaderResourceView> direct_y, direct_uv;
            if (CreateNv12Srvs(frame.hw_tex.Get(), direct_y, direct_uv)) {
                tex_y_.Reset();
                tex_uv_.Reset();
                tex_nv12_.Reset();
                srv_y_ = std::move(direct_y);
                srv_uv_ = std::move(direct_uv);
                bound_hw_sample_ = frame.hw_sample;
                tex_w_ = even_w;
                tex_h_ = even_h;
                has_frame_ = true;
                return true;
            }
            if (device_lost_) return false;
        }

        if (!EnsureNv12Texture(even_w, even_h)) return false;

        UINT cx = frame.crop_x & ~1u;
        UINT cy = frame.crop_y & ~1u;
        if (cx >= src_desc.Width) cx = 0;
        if (cy >= src_desc.Height) cy = 0;
        UINT copy_w = std::min<UINT>(static_cast<UINT>(even_w), src_desc.Width - cx) & ~1u;
        UINT copy_h = std::min<UINT>(static_cast<UINT>(even_h), src_desc.Height - cy) & ~1u;
        if (copy_w < 2 || copy_h < 2) return false;

        D3D11_BOX box{};
        box.left = cx;
        box.top = cy;
        box.front = 0;
        box.right = cx + copy_w;
        box.bottom = cy + copy_h;
        box.back = 1;
        context_->CopySubresourceRegion(tex_nv12_.Get(), 0, 0, 0, 0,
                                        frame.hw_tex.Get(), frame.hw_subresource, &box);
        if (MarkIfDeviceLost(S_OK) || FAILED(device_->GetDeviceRemovedReason())) {
            device_lost_ = true;
            return false;
        }

        has_frame_ = true;
        return true;
    }

    if (frame.y.size() < static_cast<size_t>(frame.width) * frame.height ||
        frame.uv.size() < static_cast<size_t>(frame.width) * (frame.height / 2)) {
        return false;
    }
    if (!EnsureSwTextures(frame.width, frame.height)) return false;

    D3D11_MAPPED_SUBRESOURCE mapped_y{};
    HRESULT hr = context_->Map(tex_y_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped_y);
    if (FAILED(hr)) {
        MarkIfDeviceLost(hr);
        return false;
    }
    const size_t y_row_bytes = static_cast<size_t>(frame.width);
    uint8_t* dst_y = static_cast<uint8_t*>(mapped_y.pData);
    for (int r = 0; r < frame.height; ++r) {
        std::memcpy(dst_y + static_cast<size_t>(r) * mapped_y.RowPitch,
                    frame.y.data() + static_cast<size_t>(r) * y_row_bytes,
                    y_row_bytes);
    }
    context_->Unmap(tex_y_.Get(), 0);

    D3D11_MAPPED_SUBRESOURCE mapped_uv{};
    hr = context_->Map(tex_uv_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped_uv);
    if (FAILED(hr)) {
        MarkIfDeviceLost(hr);
        return false;
    }
    const size_t uv_row_bytes = static_cast<size_t>(frame.width);
    const int uv_h = frame.height / 2;
    uint8_t* dst_uv = static_cast<uint8_t*>(mapped_uv.pData);
    for (int r = 0; r < uv_h; ++r) {
        std::memcpy(dst_uv + static_cast<size_t>(r) * mapped_uv.RowPitch,
                    frame.uv.data() + static_cast<size_t>(r) * uv_row_bytes,
                    uv_row_bytes);
    }
    context_->Unmap(tex_uv_.Get(), 0);

    has_frame_ = true;
    return true;
}

void D3D11Renderer::ClearFrame() {
    has_frame_ = false;
    if (bound_hw_sample_) {
        bound_hw_sample_.Reset();
        srv_y_.Reset();
        srv_uv_.Reset();
        tex_w_ = 0;
        tex_h_ = 0;
    }
}

void D3D11Renderer::SetOverlay(OverlayState state) {
    overlay_ = std::move(state);
}

void D3D11Renderer::ClearOverlay() {
    overlay_.enabled = false;
    overlay_.markers.clear();
}

bool D3D11Renderer::BuildFontAtlas() {
    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kAtlasW;
    bmi.bmiHeader.biHeight = -kAtlasH; // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(hdc);
        return false;
    }

    HFONT font = CreateFontW(
        -19, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    if (!font) {
        DeleteObject(dib);
        DeleteDC(hdc);
        return false;
    }

    HGDIOBJ old_bmp = SelectObject(hdc, dib);
    HGDIOBJ old_font = SelectObject(hdc, font);

    std::memset(bits, 0, static_cast<size_t>(kAtlasW) * kAtlasH * 4);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));

    TEXTMETRICW tm{};
    GetTextMetricsW(hdc, &tm);
    font_line_h_ = std::clamp(static_cast<int>(tm.tmHeight), 12, kAtlasCell - 4);

    for (int i = 0; i < 95; ++i) {
        wchar_t ch = static_cast<wchar_t>(32 + i);
        SIZE sz{};
        GetTextExtentPoint32W(hdc, &ch, 1, &sz);
        int col = i % kAtlasCols;
        int row = i / kAtlasCols;
        int px = col * kAtlasCell + 2;
        int py = row * kAtlasCell + 2;
        TextOutW(hdc, px, py, &ch, 1);
        font_glyph_w_[i] = std::clamp(static_cast<int>(sz.cx), 4, kAtlasCell - 4);
    }
    font_glyph_w_[95] = font_glyph_w_[0];
    GdiFlush();

    std::vector<uint8_t> alpha(static_cast<size_t>(kAtlasW) * kAtlasH);
    const uint8_t* src = static_cast<const uint8_t*>(bits);
    for (int p = 0; p < kAtlasW * kAtlasH; ++p) {
        uint32_t b = src[p * 4 + 0];
        uint32_t g = src[p * 4 + 1];
        uint32_t r = src[p * 4 + 2];
        alpha[static_cast<size_t>(p)] = static_cast<uint8_t>((r + g * 2u + b) >> 2);
    }

    SelectObject(hdc, old_font);
    SelectObject(hdc, old_bmp);
    DeleteObject(font);
    DeleteObject(dib);
    DeleteDC(hdc);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kAtlasW;
    td.Height = kAtlasH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = alpha.data();
    init.SysMemPitch = kAtlasW;

    HRESULT hr = device_->CreateTexture2D(&td, &init, &font_tex_);
    if (FAILED(hr) || !font_tex_) {
        MarkIfDeviceLost(hr);
        return false;
    }
    hr = device_->CreateShaderResourceView(font_tex_.Get(), nullptr, &font_srv_);
    if (FAILED(hr) || !font_srv_) {
        MarkIfDeviceLost(hr);
        font_tex_.Reset();
        return false;
    }
    return true;
}

bool D3D11Renderer::EnsureOverlayResources() {
    if (overlay_vs_ && overlay_color_ps_ && overlay_text_ps_ &&
        overlay_il_ && overlay_blend_ && overlay_vb_ && font_srv_) {
        return true;
    }
    if (overlay_init_failed_ || !device_) return false;

    HMODULE mod = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!mod) mod = LoadLibraryW(L"d3dcompiler_43.dll");
    if (!mod) {
        overlay_init_failed_ = true;
        return false;
    }
    auto compile_fn = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
    if (!compile_fn) {
        FreeLibrary(mod);
        overlay_init_failed_ = true;
        return false;
    }

    ComPtr<ID3DBlob> vs_blob, ps_col_blob, ps_txt_blob, err_blob;
    HRESULT hr = compile_fn(kOverlayVSSrc, std::strlen(kOverlayVSSrc),
                            "overlay_vs.hlsl", nullptr, nullptr, "OverlayVS", "vs_4_0",
                            0, 0, &vs_blob, &err_blob);
    if (SUCCEEDED(hr) && vs_blob) {
        err_blob.Reset();
        hr = compile_fn(kOverlayColorPSSrc, std::strlen(kOverlayColorPSSrc),
                        "overlay_col_ps.hlsl", nullptr, nullptr, "OverlayColorPS", "ps_4_0",
                        0, 0, &ps_col_blob, &err_blob);
    }
    if (SUCCEEDED(hr) && ps_col_blob) {
        err_blob.Reset();
        hr = compile_fn(kOverlayTextPSSrc, std::strlen(kOverlayTextPSSrc),
                        "overlay_txt_ps.hlsl", nullptr, nullptr, "OverlayTextPS", "ps_4_0",
                        0, 0, &ps_txt_blob, &err_blob);
    }
    FreeLibrary(mod);
    if (FAILED(hr) || !vs_blob || !ps_col_blob || !ps_txt_blob) {
        overlay_init_failed_ = true;
        return false;
    }

    if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                           nullptr, &overlay_vs_)) ||
        FAILED(device_->CreatePixelShader(ps_col_blob->GetBufferPointer(), ps_col_blob->GetBufferSize(),
                                          nullptr, &overlay_color_ps_)) ||
        FAILED(device_->CreatePixelShader(ps_txt_blob->GetBufferPointer(), ps_txt_blob->GetBufferSize(),
                                          nullptr, &overlay_text_ps_))) {
        overlay_init_failed_ = true;
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC il_desc[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 8,  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device_->CreateInputLayout(il_desc, 3, vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), &overlay_il_))) {
        overlay_init_failed_ = true;
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&bd, &overlay_blend_))) {
        overlay_init_failed_ = true;
        return false;
    }

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = static_cast<UINT>(kMaxOverlayVerts * sizeof(OverlayVertex));
    vbd.Usage = D3D11_USAGE_DYNAMIC;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&vbd, nullptr, &overlay_vb_))) {
        overlay_init_failed_ = true;
        return false;
    }

    if (!BuildFontAtlas()) {
        overlay_init_failed_ = true;
        return false;
    }
    return true;
}

void D3D11Renderer::RenderOverlay(const LetterboxRect& lb) {
    if (!overlay_.enabled || lb.w <= 0 || lb.h <= 0) return;
    if (!EnsureOverlayResources()) return;

    const float lb_w = static_cast<float>(lb.w);
    const float lb_h = static_cast<float>(lb.h);
    auto to_ndc = [&](float px, float py) -> std::pair<float, float> {
        return {(px / lb_w) * 2.0f - 1.0f, 1.0f - (py / lb_h) * 2.0f};
    };

    std::vector<OverlayVertex> col_v;
    std::vector<OverlayVertex> txt_v;
    col_v.reserve(2048);
    txt_v.reserve(512);

    auto push_tri = [&](std::vector<OverlayVertex>& dst,
                        float x0, float y0, float u0, float v0,
                        float x1, float y1, float u1, float v1,
                        float x2, float y2, float u2, float v2,
                        float r, float g, float b, float a) {
        auto p0 = to_ndc(x0, y0);
        auto p1 = to_ndc(x1, y1);
        auto p2 = to_ndc(x2, y2);
        dst.push_back({p0.first, p0.second, u0, v0, r, g, b, a});
        dst.push_back({p1.first, p1.second, u1, v1, r, g, b, a});
        dst.push_back({p2.first, p2.second, u2, v2, r, g, b, a});
    };

    auto add_rect = [&](float x, float y, float w, float h,
                        float r, float g, float b, float a) {
        push_tri(col_v, x, y, 0, 0, x + w, y, 0, 0, x + w, y + h, 0, 0, r, g, b, a);
        push_tri(col_v, x, y, 0, 0, x + w, y + h, 0, 0, x, y + h, 0, 0, r, g, b, a);
    };

    auto add_line = [&](float x0, float y0, float x1, float y1, float thickness,
                        float r, float g, float b, float a) {
        float dx = x1 - x0;
        float dy = y1 - y0;
        float len = std::hypot(dx, dy);
        if (len < 0.001f) return;
        float nx = (-dy / len) * (thickness * 0.5f);
        float ny = (dx / len) * (thickness * 0.5f);
        push_tri(col_v, x0 + nx, y0 + ny, 0, 0, x1 + nx, y1 + ny, 0, 0, x1 - nx, y1 - ny, 0, 0, r, g, b, a);
        push_tri(col_v, x0 + nx, y0 + ny, 0, 0, x1 - nx, y1 - ny, 0, 0, x0 - nx, y0 - ny, 0, 0, r, g, b, a);
    };

    auto add_filled_ellipse = [&](float cx, float cy, float rx, float ry, int segs,
                                  float r, float g, float b, float a) {
        constexpr float kTwoPi = 6.28318530718f;
        for (int i = 0; i < segs; ++i) {
            float a0 = kTwoPi * static_cast<float>(i) / static_cast<float>(segs);
            float a1 = kTwoPi * static_cast<float>(i + 1) / static_cast<float>(segs);
            push_tri(col_v,
                     cx, cy, 0, 0,
                     cx + std::cos(a0) * rx, cy + std::sin(a0) * ry, 0, 0,
                     cx + std::cos(a1) * rx, cy + std::sin(a1) * ry, 0, 0,
                     r, g, b, a);
        }
    };

    auto add_ring = [&](float cx, float cy, float rx_out, float ry_out, float thickness, int segs,
                        float r, float g, float b, float a) {
        constexpr float kTwoPi = 6.28318530718f;
        float rx_in = std::max(0.5f, rx_out - thickness);
        float ry_in = std::max(0.5f, ry_out - thickness);
        for (int i = 0; i < segs; ++i) {
            float a0 = kTwoPi * static_cast<float>(i) / static_cast<float>(segs);
            float a1 = kTwoPi * static_cast<float>(i + 1) / static_cast<float>(segs);
            float c0 = std::cos(a0), s0 = std::sin(a0);
            float c1 = std::cos(a1), s1 = std::sin(a1);
            float ox0 = cx + c0 * rx_out, oy0 = cy + s0 * ry_out;
            float ix0 = cx + c0 * rx_in,  iy0 = cy + s0 * ry_in;
            float ox1 = cx + c1 * rx_out, oy1 = cy + s1 * ry_out;
            float ix1 = cx + c1 * rx_in,  iy1 = cy + s1 * ry_in;
            push_tri(col_v, ox0, oy0, 0, 0, ox1, oy1, 0, 0, ix1, iy1, 0, 0, r, g, b, a);
            push_tri(col_v, ox0, oy0, 0, 0, ix1, iy1, 0, 0, ix0, iy0, 0, 0, r, g, b, a);
        }
    };

    auto measure_text = [&](const std::string& text) -> float {
        float w = 0.0f;
        for (unsigned char ch : text) {
            int idx = (ch >= 32 && ch <= 126) ? (ch - 32) : 0;
            w += static_cast<float>(font_glyph_w_[idx]);
        }
        return w;
    };

    auto add_text = [&](float cx, float cy, const std::string& text,
                        float r, float g, float b, float a) {
        if (text.empty()) return;
        float total_w = measure_text(text);
        float cur_x = cx - total_w * 0.5f;
        float top_y = cy - static_cast<float>(font_line_h_) * 0.5f;
        for (unsigned char ch : text) {
            int idx = (ch >= 32 && ch <= 126) ? (ch - 32) : 0;
            int col = idx % kAtlasCols;
            int row = idx / kAtlasCols;
            float gw = static_cast<float>(font_glyph_w_[idx]);
            float gh = static_cast<float>(font_line_h_);
            float u0 = static_cast<float>(col * kAtlasCell + 2) / static_cast<float>(kAtlasW);
            float v0 = static_cast<float>(row * kAtlasCell + 2) / static_cast<float>(kAtlasH);
            float u1 = static_cast<float>(col * kAtlasCell + 2 + font_glyph_w_[idx]) / static_cast<float>(kAtlasW);
            float v1 = static_cast<float>(row * kAtlasCell + 2 + font_line_h_) / static_cast<float>(kAtlasH);
            push_tri(txt_v, cur_x, top_y, u0, v0, cur_x + gw, top_y, u1, v0, cur_x + gw, top_y + gh, u1, v1, r, g, b, a);
            push_tri(txt_v, cur_x, top_y, u0, v0, cur_x + gw, top_y + gh, u1, v1, cur_x, top_y + gh, u0, v1, r, g, b, a);
            cur_x += gw;
        }
    };

    // 1. Draw WASD joystick center + radius boundary.
    {
        float jx = static_cast<float>(overlay_.joy_cx * lb_w);
        float jy = static_cast<float>(overlay_.joy_cy * lb_h);
        float rx = std::max(26.0f, static_cast<float>(overlay_.joy_radius * lb_w));
        float ry = std::max(26.0f, static_cast<float>(overlay_.joy_radius * lb_h));

        add_filled_ellipse(jx, jy, rx, ry, 48, 0.0f, 0.78f, 1.0f, 0.12f);
        add_ring(jx, jy, rx, ry, 2.5f, 48, 0.10f, 0.86f, 1.0f, 0.82f);
        add_line(jx - rx, jy, jx + rx, jy, 1.2f, 0.25f, 0.88f, 1.0f, 0.30f);
        add_line(jx, jy - ry, jx, jy + ry, 1.2f, 0.25f, 0.88f, 1.0f, 0.30f);

        add_filled_ellipse(jx, jy, 24.0f, 24.0f, 32, 0.05f, 0.38f, 0.56f, 0.80f);
        add_ring(jx, jy, 24.0f, 24.0f, 2.5f, 32, 0.45f, 0.94f, 1.0f, 0.95f);
        add_text(jx, jy, "WASD", 0.96f, 0.99f, 1.0f, 1.0f);
    }

    // 2. Draw mapped key markers (and optional pending new-bind marker).
    for (const auto& m : overlay_.markers) {
        float mx = static_cast<float>(m.x * lb_w);
        float my = static_cast<float>(m.y * lb_h);
        float rad = 20.0f;

        float br = 1.0f, bg = 0.78f, bb = 0.22f, ba = 0.95f;
        float fr = 0.08f, fg = 0.10f, fb = 0.14f, fa = 0.74f;
        if (m.pending) {
            br = 0.35f; bg = 1.0f; bb = 0.55f; ba = 0.98f;
            fr = 0.06f; fg = 0.28f; fb = 0.16f; fa = 0.78f;
        } else if (m.selected) {
            br = 0.30f; bg = 0.88f; bb = 1.0f; ba = 1.0f;
            fr = 0.12f; fg = 0.30f; fb = 0.58f; fa = 0.84f;
        }

        if (m.selected || m.pending) {
            add_ring(mx, my, rad + 5.0f, rad + 5.0f, 2.0f, 32, br, bg, bb, 0.55f);
        }
        add_filled_ellipse(mx, my, rad, rad, 32, fr, fg, fb, fa);
        add_ring(mx, my, rad, rad, 2.5f, 32, br, bg, bb, ba);
        add_filled_ellipse(mx, my, 2.5f, 2.5f, 12, br, bg, bb, 0.95f);

        std::string lbl = m.label.empty() ? "?" : m.label;
        float tw = measure_text(lbl);
        if (tw > 28.0f) {
            float pw = tw + 12.0f;
            float ph = static_cast<float>(font_line_h_) + 6.0f;
            float px = mx - pw * 0.5f;
            float py = my - ph * 0.5f;
            add_rect(px, py, pw, ph, fr, fg, fb, 0.88f);
            add_line(px, py, px + pw, py, 1.5f, br, bg, bb, ba);
            add_line(px, py + ph, px + pw, py + ph, 1.5f, br, bg, bb, ba);
            add_line(px, py, px, py + ph, 1.5f, br, bg, bb, ba);
            add_line(px + pw, py, px + pw, py + ph, 1.5f, br, bg, bb, ba);
        }
        add_text(mx, my, lbl, 0.98f, 0.98f, 0.98f, 1.0f);
    }

    size_t col_count = std::min(col_v.size(), kMaxOverlayVerts);
    size_t txt_count = std::min(txt_v.size(), kMaxOverlayVerts - col_count);
    size_t total_count = col_count + txt_count;
    if (total_count == 0) return;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = context_->Map(overlay_vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
        MarkIfDeviceLost(hr);
        return;
    }
    auto* dst = static_cast<OverlayVertex*>(mapped.pData);
    if (col_count > 0) {
        std::memcpy(dst, col_v.data(), col_count * sizeof(OverlayVertex));
    }
    if (txt_count > 0) {
        std::memcpy(dst + col_count, txt_v.data(), txt_count * sizeof(OverlayVertex));
    }
    context_->Unmap(overlay_vb_.Get(), 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = static_cast<float>(lb.x);
    vp.TopLeftY = static_cast<float>(lb.y);
    vp.Width = lb_w;
    vp.Height = lb_h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);
    context_->RSSetState(rasterizer_.Get());

    const float blend_factor[4] = {0, 0, 0, 0};
    context_->OMSetBlendState(overlay_blend_.Get(), blend_factor, 0xFFFFFFFFu);
    context_->IASetInputLayout(overlay_il_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    UINT stride = sizeof(OverlayVertex);
    UINT offset = 0;
    ID3D11Buffer* vb = overlay_vb_.Get();
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context_->VSSetShader(overlay_vs_.Get(), nullptr, 0);

    if (col_count > 0) {
        context_->PSSetShader(overlay_color_ps_.Get(), nullptr, 0);
        context_->Draw(static_cast<UINT>(col_count), 0);
    }
    if (txt_count > 0) {
        ID3D11ShaderResourceView* font_srv = font_srv_.Get();
        ID3D11SamplerState* samp = sampler_.Get();
        context_->PSSetShader(overlay_text_ps_.Get(), nullptr, 0);
        context_->PSSetSamplers(0, 1, &samp);
        context_->PSSetShaderResources(0, 1, &font_srv);
        context_->Draw(static_cast<UINT>(txt_count), static_cast<UINT>(col_count));
        ID3D11ShaderResourceView* null_srv = nullptr;
        context_->PSSetShaderResources(0, 1, &null_srv);
    }
    context_->OMSetBlendState(nullptr, blend_factor, 0xFFFFFFFFu);
}

LetterboxRect D3D11Renderer::CurrentLetterbox(int aspect_w, int aspect_h) const {
    int cw = (tex_w_ > 0 && has_frame_) ? tex_w_ : aspect_w;
    int ch = (tex_h_ > 0 && has_frame_) ? tex_h_ : aspect_h;
    return ComputeLetterboxRect(win_w_, win_h_, cw, ch);
}

bool D3D11Renderer::Render(int aspect_w, int aspect_h) {
    if (!context_ || !swap_chain_ || !rtv_) return false;

    const float clear_black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv_ptr = rtv_.Get();
    context_->OMSetRenderTargets(1, &rtv_ptr, nullptr);
    context_->ClearRenderTargetView(rtv_ptr, clear_black);

    LetterboxRect lb = CurrentLetterbox(aspect_w, aspect_h);
    if (has_frame_ && srv_y_ && srv_uv_) {
        if (lb.w > 0 && lb.h > 0) {
            D3D11_VIEWPORT vp{};
            vp.TopLeftX = static_cast<float>(lb.x);
            vp.TopLeftY = static_cast<float>(lb.y);
            vp.Width = static_cast<float>(lb.w);
            vp.Height = static_cast<float>(lb.h);
            vp.MinDepth = 0.0f;
            vp.MaxDepth = 1.0f;
            context_->RSSetViewports(1, &vp);
            context_->RSSetState(rasterizer_.Get());

            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            context_->VSSetShader(vs_.Get(), nullptr, 0);
            context_->PSSetShader(ps_.Get(), nullptr, 0);

            ID3D11SamplerState* samp = sampler_.Get();
            context_->PSSetSamplers(0, 1, &samp);

            ID3D11ShaderResourceView* srvs[2] = {srv_y_.Get(), srv_uv_.Get()};
            context_->PSSetShaderResources(0, 2, srvs);

            context_->Draw(4, 0);

            ID3D11ShaderResourceView* null_srvs[2] = {nullptr, nullptr};
            context_->PSSetShaderResources(0, 2, null_srvs);
        }
    }

    if (overlay_.enabled) {
        RenderOverlay(lb);
    }

    HRESULT hr = swap_chain_->Present(1, 0);
    if (FAILED(hr)) {
        MarkIfDeviceLost(hr);
        return false;
    }
    return true;
}

#endif // _WIN32

} // namespace lanmirror
