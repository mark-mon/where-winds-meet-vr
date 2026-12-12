// DX12 foveated rendering: variable rate shading with a shading-rate image (D3D12 VRS tier 2).
// While a command list is recorded, every bind of a colour target of the scene's render size switches the image
// on (centre of the eye 1x1, coarser towards the edge), every other bind switches it off again. The calls go
// through the hooked command-list methods, so the shadow lists (right eye) get them too.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <cmath>
#include "log.h"
#include "config.h"
#include "dx12_mirror.h"

namespace so6vr {

bool D12QueueAndDevice(ID3D12CommandQueue** q, ID3D12Device** dev);
void D12ExecuteRaw(ID3D12CommandQueue* q, ID3D12CommandList* cl);
void D12RenderSize(unsigned* w, unsigned* h);

void GpuRetire(IUnknown* obj);   // gpu_safety.cpp (0.10.54): freed 5 s + 30 presents later
namespace {
int g_tier = -1; UINT g_tile = 16; bool g_more = false;   // tier (0 none, 1, 2), tile size, 2x4 / 4x2 / 4x4 available
std::atomic<ID3D12Resource*> g_ready{nullptr};            // the image lists being recorded now should use
unsigned g_imgRW = 0, g_imgRH = 0; int g_imgLevel = 0; float g_imgInner = 0;
ID3D12CommandAllocator* g_alloc = nullptr; ID3D12GraphicsCommandList* g_list = nullptr; ID3D12Resource* g_upload = nullptr;
std::vector<ID3D12Resource*> g_old;   // earlier images / uploads: recorded lists may still use them (kept, they are tiny)
struct ListState { void* cl = nullptr; bool on = false; };
thread_local ListState t_vs;
std::atomic<uint64_t> s_on{0}, s_off{0};
DWORD g_changeTick = 0; unsigned g_wantRW = 0, g_wantRH = 0;

bool Build(ID3D12Device* dev, ID3D12CommandQueue* q, unsigned rw, unsigned rh, int level, float inner) {
    const UINT w = (rw + g_tile - 1) / g_tile, h = (rh + g_tile - 1) / g_tile;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UINT; td.SampleDesc.Count = 1;
    ID3D12Resource* tex = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&tex)) || !tex) return false;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 total = 0; dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = nullptr; void* p = nullptr;
    if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void**)&buf)) || !buf || FAILED(buf->Map(0, nullptr, &p)) || !p) { tex->Release(); if (buf) buf->Release(); return false; }
    // Rates: 1x1 inside the centre ellipse, then coarser rings. Radii as fractions of the half picture.
    const uint8_t R11 = 0x0, R21 = 0x4, R12 = 0x1, R22 = 0x5, R44 = 0xA; (void)R21; (void)R12;
    // Mild: half detail (2x2) only in the outer part. Medium: 2x2 from the centre's edge on. Strong: as Medium, and
    // quarter detail (4x4) in the outermost part (test 226: 4x4 shows as blocks in foliage when it starts early).
    const float r0 = level == 1 ? inner + 0.25f : inner;       // full detail up to here
    const float r1 = level >= 3 ? inner + 0.35f : 2.0f;        // 2x2 up to here, beyond: 4x4
    for (UINT y = 0; y < h; ++y) {
        uint8_t* row = (uint8_t*)p + fp.Offset + size_t(y) * fp.Footprint.RowPitch;
        for (UINT x = 0; x < w; ++x) {
            const float u = ((x + 0.5f) / w - 0.5f) * 2.0f, v = ((y + 0.5f) / h - 0.5f) * 2.0f;
            const float r = sqrtf(u * u + v * v);
            row[x] = r <= r0 ? R11 : (r <= r1 || !g_more) ? R22 : R44;
        }
    }
    buf->Unmap(0, nullptr);
    if (!g_alloc) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_alloc)) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_list))) { tex->Release(); buf->Release(); return false; }
    } else { g_alloc->Reset(); g_list->Reset(g_alloc, nullptr); }   // (the list of the build before ran long ago: builds are seconds apart)
    D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = buf; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = tex; b.Transition.Subresource = 0;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
    g_list->ResourceBarrier(1, &b);
    g_list->Close();
    D12ExecuteRaw(q, g_list);
    if (ID3D12Resource* old = g_ready.exchange(tex)) GpuRetire(old);   // 0.10.54: freed after 5 s + 30 presents (was kept forever)
    if (g_upload) GpuRetire(g_upload);
    g_upload = buf;
    g_imgRW = rw; g_imgRH = rh; g_imgLevel = level; g_imgInner = inner;
    LOGI("d12 vrs: shading-rate image %ux%u tiles (%u px each) for %ux%u, level %d, full detail in the centre %.0f %% of the picture", w, h, g_tile, rw, rh, level, inner * 100.0f);
    return true;
}
} // namespace

// Present (render thread).
void D12VrsOnPresent() {
    const int level = (HeadTrackedMode() && g_config.fovRender > 0) ? g_config.fovRender : 0;
    if (!level) { g_ready.store(nullptr); g_imgLevel = 0; return; }
    ID3D12CommandQueue* q = nullptr; ID3D12Device* dev = nullptr;
    if (!D12QueueAndDevice(&q, &dev) || !q || !dev) { if (q) q->Release(); if (dev) dev->Release(); return; }
    ++t_d12Mirror;
    if (g_tier < 0) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6{};
        g_tier = 0;
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6)))) { g_tier = (int)o6.VariableShadingRateTier; g_tile = o6.ShadingRateImageTileSize ? o6.ShadingRateImageTileSize : 16; g_more = o6.AdditionalShadingRatesSupported != 0; }
        LOGI("d12 vrs: variable rate shading tier %d, tile %u px, coarse rates (4x4) %s", g_tier, g_tile, g_more ? "yes" : "no");
    }
    unsigned rw = 0, rh = 0; D12RenderSize(&rw, &rh);
    if (g_tier >= 2 && rw >= 256 && rh >= 256) {
        // a size change settles first (the render size jumps while the game re-creates its targets)
        if (rw != g_wantRW || rh != g_wantRH) { g_wantRW = rw; g_wantRH = rh; g_changeTick = GetTickCount(); }
        const bool differs = rw != g_imgRW || rh != g_imgRH || level != g_imgLevel || fabsf(g_config.fovRenderInner - g_imgInner) > 0.004f;
        if (differs && (GetTickCount() - g_changeTick > 400 || !g_imgRW)) {
            if (rw != g_imgRW || rh != g_imgRH) g_ready.store(nullptr);
            Build(dev, q, rw, rh, level, g_config.fovRenderInner);
        } else if (rw != g_imgRW || rh != g_imgRH) g_ready.store(nullptr);   // wrong size meanwhile: off
    }
    --t_d12Mirror;
    q->Release(); dev->Release();
}
// After the game's OMSetRenderTargets on a list being recorded. scene = a colour target of the scene's render size.
void D12VrsOnSetRT(ID3D12GraphicsCommandList* cl, bool scene) {
    ID3D12Resource* img = scene ? g_ready.load(std::memory_order_relaxed) : nullptr;
    ListState& s = t_vs;
    if (s.cl != cl) { s.cl = cl; s.on = false; }
    if (img) {
        if (s.on) return;
        static const D3D12_SHADING_RATE_COMBINER comb[2] = { D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_OVERRIDE };
        auto* c5 = static_cast<ID3D12GraphicsCommandList5*>(cl);
        c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, comb); c5->RSSetShadingRateImage(img);
        s.on = true; s_on++;
    } else if (s.on) {
        auto* c5 = static_cast<ID3D12GraphicsCommandList5*>(cl);
        c5->RSSetShadingRateImage(nullptr); c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
        s.on = false; s_off++;
    }
}
void D12VrsOnReset(void* cl) { if (t_vs.cl == cl) t_vs = ListState{}; }
void D12VrsReport(char* buf, size_t size) {
    snprintf(buf, size, "d12 vrs: level %d, image %s (%ux%u), switched on %llu times and off %llu times while recording", g_imgLevel, g_ready.load() ? "ready" : "none", g_imgRW, g_imgRH,
             (unsigned long long)s_on.exchange(0), (unsigned long long)s_off.exchange(0));
}

} // namespace so6vr
