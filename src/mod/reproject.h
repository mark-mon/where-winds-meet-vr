#pragma once
#include <d3d11.h>
#include <openxr/openxr.h>

namespace so6vr {

// Rotational reprojection ("timewarp") done by the mod on the XR thread's own device.
// Warps an image rendered from orientation `srcRot` with FOV `srcFov` so it is correct for
// orientation `dstRot` / FOV `dstFov`. Orientations are OpenXR quaternions in the same space.
class Reprojector {
public:
    bool Init(ID3D11Device* dev);
    // `src` must have D3D11_BIND_SHADER_RESOURCE; `dst` must allow a render target view in `dstFormat`.
    // `decodeSrgb`: source holds sRGB-encoded values in a UNORM format and `dst` is an _SRGB target.
    bool Draw(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat,
              UINT width, UINT height, const XrFovf& srcFov, const XrQuaternionf& srcRot,
              const XrFovf& dstFov, const XrQuaternionf& dstRot, bool decodeSrgb);
    // SCREENROOM: one eye's view of a flat screen fixed in the room, drawn into the eye's viewport (x0, 0, w, h) of
    // `dst` (black around it). Eye pose / FOV and the screen are in the same space; the screen faces +Z, upright.
    bool DrawScreen(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat,
                    UINT x0, UINT w, UINT h, const XrFovf& eyeFov, const XrPosef& eyePose,
                    const float centre[3], float halfW, float halfH, bool decodeSrgb, float v0 = 0.0f, float v1 = 1.0f);
    // WINDOWEYES: the big 3D screen (screenPose: centre + orientation, faces its +Z; halfW x halfH metres) seen by one eye,
    // showing srcRect (u0, u1, v0, v1) of `src`, drawn into the eye's viewport (x0, 0, w, h) of `dst` (black around it).
    bool DrawWindow(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat,
                    UINT x0, UINT w, UINT h, const XrFovf& eyeFov, const XrPosef& eyePose, const XrPosef& screenPose,
                    float halfW, float halfH, const float srcRect[4], bool decodeSrgb);
    void ReleaseViews();
    bool Ready() const { return ready_; }

private:
    ID3D11Device* dev_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11PixelShader* psScreen_ = nullptr;
    ID3D11PixelShader* psWindow_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11RasterizerState* rs_ = nullptr;
    ID3D11BlendState* bs_ = nullptr;
    ID3D11DepthStencilState* ds_ = nullptr;
    struct SrvEntry { ID3D11Texture2D* tex; ID3D11ShaderResourceView* srv; };
    struct RtvEntry { ID3D11Texture2D* tex; ID3D11RenderTargetView* rtv; };
    SrvEntry srvs_[8] = {};
    RtvEntry rtvs_[8] = {};
    bool ready_ = false;

    ID3D11ShaderResourceView* GetSrv(ID3D11Texture2D* t);
    ID3D11RenderTargetView* GetRtv(ID3D11Texture2D* t, DXGI_FORMAT fmt);
};

} // namespace so6vr
