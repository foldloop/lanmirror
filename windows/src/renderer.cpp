#include "renderer.h"

#include <algorithm>
#include <cstring>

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

    if (has_frame_ && srv_y_ && srv_uv_) {
        LetterboxRect lb = CurrentLetterbox(aspect_w, aspect_h);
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

    HRESULT hr = swap_chain_->Present(1, 0);
    if (FAILED(hr)) {
        MarkIfDeviceLost(hr);
        return false;
    }
    return true;
}

#endif // _WIN32

} // namespace lanmirror
