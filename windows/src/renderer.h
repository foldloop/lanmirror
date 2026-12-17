#pragma once

#include "decoder.h"
#include "protocol.h"

#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#include <d3d11.h>
#include <dxgi.h>
#include <mfobjects.h>
#endif

namespace lanmirror {

struct LetterboxRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct OverlayMarker {
    double x = 0.0;
    double y = 0.0;
    std::string label;
    bool selected = false;
    bool pending = false;
};

struct OverlayState {
    bool enabled = false;
    double joy_cx = 0.18;
    double joy_cy = 0.72;
    double joy_radius = 0.12;
    std::vector<OverlayMarker> markers;
};

LetterboxRect ComputeLetterboxRect(int win_w, int win_h, int content_w, int content_h);

bool ClientToNormalized(int px, int py, const LetterboxRect& lb, bool clamp_inside,
                        double& out_nx, double& out_ny);

#ifdef _WIN32

class D3D11Renderer {
public:
    D3D11Renderer() = default;
    ~D3D11Renderer();

    D3D11Renderer(const D3D11Renderer&) = delete;
    D3D11Renderer& operator=(const D3D11Renderer&) = delete;

    bool Init(HWND hwnd, int client_w, int client_h);
    bool Recreate(HWND hwnd, int client_w, int client_h);
    void Shutdown();

    bool Resize(int client_w, int client_h);
    bool UploadFrame(const DecodedFrame& frame);
    void ClearFrame();
    void SetOverlay(OverlayState state);
    void ClearOverlay();
    bool Render(int aspect_w, int aspect_h);

    LetterboxRect CurrentLetterbox(int aspect_w, int aspect_h) const;
    int VideoWidth() const { return tex_w_; }
    int VideoHeight() const { return tex_h_; }
    bool HasFrame() const { return has_frame_; }
    bool IsDeviceLost() const { return device_lost_; }
    IMFDXGIDeviceManager* DeviceManager() const { return dxgi_dev_mgr_.Get(); }
    bool SupportsNv12Srv() const { return supports_nv12_srv_; }

private:
    bool InitDeviceResources(HWND hwnd, int client_w, int client_h);
    void ReleaseDeviceResources(bool keep_dxgi_mgr);
    bool ProbeNv12SrvSupport();
    bool MarkIfDeviceLost(HRESULT hr);
    bool CreateRenderTarget();
    bool CompileShaders();
    bool EnsureSwTextures(int w, int h);
    bool EnsureNv12Texture(int w, int h);
    bool CreateNv12Srvs(ID3D11Texture2D* tex,
                        ComPtr<ID3D11ShaderResourceView>& out_y,
                        ComPtr<ID3D11ShaderResourceView>& out_uv);
    bool EnsureOverlayResources();
    bool BuildFontAtlas();
    void RenderOverlay(const LetterboxRect& lb);

    HWND hwnd_ = nullptr;
    int win_w_ = 0;
    int win_h_ = 0;
    int tex_w_ = 0;
    int tex_h_ = 0;
    bool has_frame_ = false;
    bool supports_nv12_srv_ = false;
    bool device_lost_ = false;
    bool overlay_init_failed_ = false;
    OverlayState overlay_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain> swap_chain_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    ComPtr<IMFDXGIDeviceManager> dxgi_dev_mgr_;
    UINT dxgi_reset_token_ = 0;

    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11RasterizerState> rasterizer_;

    ComPtr<ID3D11Texture2D> tex_y_;
    ComPtr<ID3D11Texture2D> tex_uv_;
    ComPtr<ID3D11Texture2D> tex_nv12_;
    ComPtr<IMFSample> bound_hw_sample_;
    ComPtr<ID3D11ShaderResourceView> srv_y_;
    ComPtr<ID3D11ShaderResourceView> srv_uv_;

    ComPtr<ID3D11VertexShader> overlay_vs_;
    ComPtr<ID3D11PixelShader> overlay_color_ps_;
    ComPtr<ID3D11PixelShader> overlay_text_ps_;
    ComPtr<ID3D11InputLayout> overlay_il_;
    ComPtr<ID3D11BlendState> overlay_blend_;
    ComPtr<ID3D11Buffer> overlay_vb_;
    ComPtr<ID3D11Texture2D> font_tex_;
    ComPtr<ID3D11ShaderResourceView> font_srv_;
    int font_glyph_w_[96]{};
    int font_line_h_ = 20;
};

#endif // _WIN32

} // namespace lanmirror
