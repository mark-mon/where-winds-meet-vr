#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstring>
#include "reproject.h"
#include "log.h"

namespace so6vr {
namespace {

const char* kShader = R"(
cbuffer C : register(b0) {
    float4 srcFov;   // tangents: left, right, up, down
    float4 dstFov;
    float4 m0;       // rows of M: maps a direction in the display frame to the render frame
    float4 m1;
    float4 m2;
    float4 opts;     // x: decode sRGB
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);

struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

V vsMain(uint id : SV_VertexID) {
    V o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float3 SrgbToLinear(float3 c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

float4 psMain(V i) : SV_Target {
    // Direction through this output pixel in the display-time head frame (OpenXR: -Z forward).
    float x = lerp(dstFov.x, dstFov.y, i.uv.x);
    float y = lerp(dstFov.z, dstFov.w, i.uv.y);
    float3 d = float3(x, y, -1);
    float3 s = float3(dot(m0.xyz, d), dot(m1.xyz, d), dot(m2.xyz, d));
    if (s.z > -1e-4) return float4(0, 0, 0, 1);
    float sx = s.x / -s.z, sy = s.y / -s.z;
    float2 suv = float2((sx - srcFov.x) / (srcFov.y - srcFov.x), (srcFov.z - sy) / (srcFov.z - srcFov.w));
    if (any(suv < 0) || any(suv > 1)) return float4(0, 0, 0, 1);
    float3 c = tex.SampleLevel(samp, suv, 0).rgb;
    if (opts.x > 0.5) c = SrgbToLinear(c);
    return float4(c, 1);
}
)";

// SCREENROOM (same constant layout): srcFov = (centre xyz, halfW), m0..m2 = eye orientation rows (eye -> space),
// opts = (decode sRGB, halfH, -, -), dstFov = the eye's tangents; eye position in the w components of m0..m2.
const char* kScreenPs = R"(
cbuffer C : register(b0) { float4 scr; float4 dstFov; float4 m0; float4 m1; float4 m2; float4 opts; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float3 SrgbToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 psScreen(V i) : SV_Target {
    float3 d = float3(lerp(dstFov.x, dstFov.y, i.uv.x), lerp(dstFov.z, dstFov.w, i.uv.y), -1);
    float3 w = float3(dot(m0.xyz, d), dot(m1.xyz, d), dot(m2.xyz, d));
    float3 o = float3(m0.w, m1.w, m2.w);
    if (abs(w.z) < 1e-6) return float4(0, 0, 0, 1);
    float t = (scr.z - o.z) / w.z;
    if (t <= 0) return float4(0, 0, 0, 1);
    float2 h = o.xy + t * w.xy - scr.xy;
    float2 uv = float2(0.5 + 0.5 * h.x / scr.w, 0.5 - 0.5 * h.y / opts.y);
    if (any(uv < 0) || any(uv > 1)) return float4(0, 0, 0, 1);
    uv.y = lerp(opts.z, opts.w, uv.y);
    float3 c = tex.SampleLevel(samp, uv, 0).rgb;
    if (opts.x > 0.5) c = SrgbToLinear(c);
    return float4(c, 1);
}
)";
// WINDOWEYES (hags13, the AC mods' window_compose_eye): the big 3D screen drawn into one eye's full view. Same constant
// layout: scr = the source rectangle (u0, u1, v0, v1) of this eye's screen part, m0..m2 = eye orientation rows (eye ->
// SCREEN frame) with the eye position (in the screen frame) in w, dstFov = the eye's tangents, opts = (decode sRGB, half
// width, half height, -). The screen lies in the screen frame's z = 0 plane, centred, facing +Z.
const char* kWindowPs = R"(
cbuffer C : register(b0) { float4 scr; float4 dstFov; float4 m0; float4 m1; float4 m2; float4 opts; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float3 SrgbToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 psWindow(V i) : SV_Target {
    float3 d = float3(lerp(dstFov.x, dstFov.y, i.uv.x), lerp(dstFov.z, dstFov.w, i.uv.y), -1);
    float3 w = float3(dot(m0.xyz, d), dot(m1.xyz, d), dot(m2.xyz, d));
    float3 o = float3(m0.w, m1.w, m2.w);
    if (abs(w.z) < 1e-6) return float4(0, 0, 0, 1);
    float t = -o.z / w.z;
    if (t <= 0) return float4(0, 0, 0, 1);
    float2 h = o.xy + t * w.xy;
    float2 uv = float2(0.5 + 0.5 * h.x / opts.y, 0.5 - 0.5 * h.y / opts.z);
    if (any(uv < 0) || any(uv > 1)) return float4(0, 0, 0, 1);
    uv = float2(lerp(scr.x, scr.y, uv.x), lerp(scr.z, scr.w, uv.y));
    float3 c = tex.SampleLevel(samp, uv, 0).rgb;
    if (opts.x > 0.5) c = SrgbToLinear(c);
    return float4(c, 1);
}
)";

struct Consts { float srcFov[4], dstFov[4], m0[4], m1[4], m2[4], opts[4]; };

void QuatToMat(const XrQuaternionf& q, float r[9]) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z, xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    r[0] = 1 - 2 * (yy + zz); r[1] = 2 * (xy - wz);     r[2] = 2 * (xz + wy);
    r[3] = 2 * (xy + wz);     r[4] = 1 - 2 * (xx + zz); r[5] = 2 * (yz - wx);
    r[6] = 2 * (xz - wy);     r[7] = 2 * (yz + wx);     r[8] = 1 - 2 * (xx + yy);
}

template <typename T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

} // namespace

bool Reprojector::Init(ID3D11Device* dev) {
    if (ready_) return true;
    dev_ = dev;
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = comp ? (pD3DCompile)GetProcAddress(comp, "D3DCompile") : nullptr;
    if (!compile) { LOGE("reprojection: d3dcompiler_47.dll not available"); return false; }
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(compile(kShader, strlen(kShader), "reproject", nullptr, nullptr, "vsMain", "vs_5_0", 0, 0, &vsb, &err))) {
        LOGE("reprojection: VS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        Rel(err); return false;
    }
    if (FAILED(compile(kShader, strlen(kShader), "reproject", nullptr, nullptr, "psMain", "ps_5_0", 0, 0, &psb, &err))) {
        LOGE("reprojection: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        Rel(err); Rel(vsb); return false;
    }
    bool ok = SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_)) &&
              SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_));
    Rel(vsb); Rel(psb);
    {   ID3DBlob* sb = nullptr;
        if (SUCCEEDED(compile(kScreenPs, strlen(kScreenPs), "screenroom", nullptr, nullptr, "psScreen", "ps_5_0", 0, 0, &sb, &err))) { dev->CreatePixelShader(sb->GetBufferPointer(), sb->GetBufferSize(), nullptr, &psScreen_); Rel(sb); }
        else { LOGE("screen in the eyes: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?"); }
        Rel(err);
        if (SUCCEEDED(compile(kWindowPs, strlen(kWindowPs), "windoweyes", nullptr, nullptr, "psWindow", "ps_5_0", 0, 0, &sb, &err))) { dev->CreatePixelShader(sb->GetBufferPointer(), sb->GetBufferSize(), nullptr, &psWindow_); Rel(sb); }
        else { LOGE("3D screen in the eyes: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?"); }
        Rel(err); }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &sampler_));
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Consts);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = ok && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb_));
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &rs_));
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ok = ok && SUCCEEDED(dev->CreateBlendState(&bl, &bs_));
    D3D11_DEPTH_STENCIL_DESC dsd{};
    ok = ok && SUCCEEDED(dev->CreateDepthStencilState(&dsd, &ds_));
    if (!ok) { LOGE("reprojection: resource creation failed"); return false; }
    ready_ = true;
    LOGI("reprojection (mod timewarp) ready");
    return true;
}

ID3D11ShaderResourceView* Reprojector::GetSrv(ID3D11Texture2D* t) {
    for (auto& e : srvs_) if (e.tex == t) return e.srv;
    for (auto& e : srvs_) {
        if (!e.tex) {
            if (FAILED(dev_->CreateShaderResourceView(t, nullptr, &e.srv))) return nullptr;
            e.tex = t;
            return e.srv;
        }
    }
    ReleaseViews();
    return GetSrv(t);
}

ID3D11RenderTargetView* Reprojector::GetRtv(ID3D11Texture2D* t, DXGI_FORMAT fmt) {
    for (auto& e : rtvs_) if (e.tex == t) return e.rtv;
    for (auto& e : rtvs_) {
        if (!e.tex) {
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = fmt;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (FAILED(dev_->CreateRenderTargetView(t, &rd, &e.rtv))) {
                if (FAILED(dev_->CreateRenderTargetView(t, nullptr, &e.rtv))) return nullptr;
            }
            e.tex = t;
            return e.rtv;
        }
    }
    ReleaseViews();
    return GetRtv(t, fmt);
}

void Reprojector::ReleaseViews() {
    for (auto& e : srvs_) { Rel(e.srv); e.tex = nullptr; }
    for (auto& e : rtvs_) { Rel(e.rtv); e.tex = nullptr; }
}

bool Reprojector::Draw(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat,
                       UINT width, UINT height, const XrFovf& srcFov, const XrQuaternionf& srcRot,
                       const XrFovf& dstFov, const XrQuaternionf& dstRot, bool decodeSrgb) {
    if (!ready_) return false;
    ID3D11ShaderResourceView* srv = GetSrv(src);
    ID3D11RenderTargetView* rtv = GetRtv(dst, dstFormat);
    if (!srv || !rtv) return false;

    // M = Rs^T * Rd: display-frame direction -> world -> render-frame direction.
    float rs[9], rd[9], m[9];
    QuatToMat(srcRot, rs);
    QuatToMat(dstRot, rd);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            m[r * 3 + c] = rs[0 * 3 + r] * rd[0 * 3 + c] + rs[1 * 3 + r] * rd[1 * 3 + c] + rs[2 * 3 + r] * rd[2 * 3 + c];

    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
    Consts* k = static_cast<Consts*>(map.pData);
    auto tans = [](const XrFovf& f, float o[4]) { o[0] = tanf(f.angleLeft); o[1] = tanf(f.angleRight); o[2] = tanf(f.angleUp); o[3] = tanf(f.angleDown); };
    tans(srcFov, k->srcFov);
    tans(dstFov, k->dstFov);
    k->m0[0] = m[0]; k->m0[1] = m[1]; k->m0[2] = m[2]; k->m0[3] = 0;
    k->m1[0] = m[3]; k->m1[1] = m[4]; k->m1[2] = m[5]; k->m1[3] = 0;
    k->m2[0] = m[6]; k->m2[1] = m[7]; k->m2[2] = m[8]; k->m2[3] = 0;
    k->opts[0] = decodeSrgb ? 1.0f : 0.0f; k->opts[1] = k->opts[2] = k->opts[3] = 0;
    ctx->Unmap(cb_, 0);

    D3D11_VIEWPORT vp{0, 0, float(width), float(height), 0, 1};
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rs_);
    float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(bs_, bf, 0xffffffff);
    ctx->OMSetDepthStencilState(ds_, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs_, nullptr, 0);
    ctx->PSSetShader(ps_, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &sampler_);
    ctx->PSSetConstantBuffers(0, 1, &cb_);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

bool Reprojector::DrawScreen(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat,
                             UINT x0, UINT w, UINT h, const XrFovf& eyeFov, const XrPosef& eyePose,
                             const float centre[3], float halfW, float halfH, bool decodeSrgb, float v0, float v1) {
    if (!ready_ || !psScreen_) return false;
    ID3D11ShaderResourceView* srv = GetSrv(src);
    ID3D11RenderTargetView* rtv = GetRtv(dst, dstFormat);
    if (!srv || !rtv) return false;
    float r[9]; QuatToMat(eyePose.orientation, r);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
    Consts* k = static_cast<Consts*>(map.pData);
    k->srcFov[0] = centre[0]; k->srcFov[1] = centre[1]; k->srcFov[2] = centre[2]; k->srcFov[3] = halfW;
    k->dstFov[0] = tanf(eyeFov.angleLeft); k->dstFov[1] = tanf(eyeFov.angleRight); k->dstFov[2] = tanf(eyeFov.angleUp); k->dstFov[3] = tanf(eyeFov.angleDown);
    k->m0[0] = r[0]; k->m0[1] = r[1]; k->m0[2] = r[2]; k->m0[3] = eyePose.position.x;
    k->m1[0] = r[3]; k->m1[1] = r[4]; k->m1[2] = r[5]; k->m1[3] = eyePose.position.y;
    k->m2[0] = r[6]; k->m2[1] = r[7]; k->m2[2] = r[8]; k->m2[3] = eyePose.position.z;
    k->opts[0] = decodeSrgb ? 1.0f : 0.0f; k->opts[1] = halfH; k->opts[2] = v0; k->opts[3] = v1;
    ctx->Unmap(cb_, 0);
    D3D11_VIEWPORT vp{float(x0), 0, float(w), float(h), 0, 1};
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rs_);
    float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(bs_, bf, 0xffffffff);
    ctx->OMSetDepthStencilState(ds_, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs_, nullptr, 0);
    ctx->PSSetShader(psScreen_, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &sampler_);
    ctx->PSSetConstantBuffers(0, 1, &cb_);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

bool Reprojector::DrawWindow(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat,
                             UINT x0, UINT w, UINT h, const XrFovf& eyeFov, const XrPosef& eyePose, const XrPosef& screenPose,
                             float halfW, float halfH, const float srcRect[4], bool decodeSrgb) {
    if (!ready_ || !psWindow_) return false;
    ID3D11ShaderResourceView* srv = GetSrv(src);
    ID3D11RenderTargetView* rtv = GetRtv(dst, dstFormat);
    if (!srv || !rtv) return false;
    // the eye in the screen's frame: R = Rs^T Re, p = Rs^T (pe - ps)
    float re[9], rs[9]; QuatToMat(eyePose.orientation, re); QuatToMat(screenPose.orientation, rs);
    float r[9];
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) r[i * 3 + j] = rs[0 * 3 + i] * re[0 * 3 + j] + rs[1 * 3 + i] * re[1 * 3 + j] + rs[2 * 3 + i] * re[2 * 3 + j];
    const float dp[3] = {eyePose.position.x - screenPose.position.x, eyePose.position.y - screenPose.position.y, eyePose.position.z - screenPose.position.z};
    float p[3]; for (int i = 0; i < 3; ++i) p[i] = rs[0 * 3 + i] * dp[0] + rs[1 * 3 + i] * dp[1] + rs[2 * 3 + i] * dp[2];
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
    Consts* k = static_cast<Consts*>(map.pData);
    for (int i = 0; i < 4; ++i) k->srcFov[i] = srcRect[i];
    k->dstFov[0] = tanf(eyeFov.angleLeft); k->dstFov[1] = tanf(eyeFov.angleRight); k->dstFov[2] = tanf(eyeFov.angleUp); k->dstFov[3] = tanf(eyeFov.angleDown);
    k->m0[0] = r[0]; k->m0[1] = r[1]; k->m0[2] = r[2]; k->m0[3] = p[0];
    k->m1[0] = r[3]; k->m1[1] = r[4]; k->m1[2] = r[5]; k->m1[3] = p[1];
    k->m2[0] = r[6]; k->m2[1] = r[7]; k->m2[2] = r[8]; k->m2[3] = p[2];
    k->opts[0] = decodeSrgb ? 1.0f : 0.0f; k->opts[1] = halfW; k->opts[2] = halfH; k->opts[3] = 0;
    ctx->Unmap(cb_, 0);
    D3D11_VIEWPORT vp{float(x0), 0, float(w), float(h), 0, 1};
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rs_);
    float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(bs_, bf, 0xffffffff);
    ctx->OMSetDepthStencilState(ds_, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs_, nullptr, 0);
    ctx->PSSetShader(psWindow_, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &sampler_);
    ctx->PSSetConstantBuffers(0, 1, &cb_);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

} // namespace so6vr
