#pragma once

#include <d3d12.h>
#include <array>
#include <wrl/client.h>

#include "rendering/core/DeferredTargets.h" // R23.2: the per-frame targets, render::DeferredTargets
#include "rhi/ResourceDeclarations.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/EditorChannels.h" // R11: the object-id channel
#include "core/math/Math.h"

// Owns the per-frame deferred render targets (G-buffer, light/scene color,
// shadow atlases, reflection/tonemap/FXAA/DLSS intermediates) and the CPU-only
// RTV/DSV/SRV descriptor heaps that view them. Formats and sizes are supplied
// by the caller (Renderer), which remains the single home for them.
class RenderTargetManager
{
public:
    using DeferredTargets = render::DeferredTargets; // R23.2: rendering/core/DeferredTargets.h

    struct Formats {
        DXGI_FORMAT gb0;
        DXGI_FORMAT gb1;
        DXGI_FORMAT gb2;
        DXGI_FORMAT gbAux;
        DXGI_FORMAT velocity;
        DXGI_FORMAT objectID = DXGI_FORMAT_UNKNOWN; // render::kObjectIdChannel
        DXGI_FORMAT depth;
        DXGI_FORMAT depthSrv;
        DXGI_FORMAT light;
        DXGI_FORMAT sceneColor;
        DXGI_FORMAT reflection;
        DXGI_FORMAT reflectionScratch;
        DXGI_FORMAT oceanReflection;
        DXGI_FORMAT backbufferResource; // tonemap/FXAA targets
        DXGI_FORMAT gtao;               // P6B ambient occlusion
        DXGI_FORMAT hzb;                // P6C hierarchical depth
        DXGI_FORMAT fog;                // volumetric fog froxel volumes (RGBA16F)
        DXGI_FORMAT lightShaft;         // plan A7 light shaft targets (UE PF_FloatRGB)
        DXGI_FORMAT cloud;              // plan C2 cloud trace / resolve (RGBA16F)
        DXGI_FORMAT cloudDepth;         // plan C2 cloud front depth (R16F, km)
        DXGI_FORMAT bloom;              // P8 bloom pyramid (HDR)
        DXGI_FORMAT bloomFft;           // P8C convolution grid (complex, 32-bit)
        DXGI_FORMAT debugPreview;       // texture-inspector preview (RGBA8)
    };

    struct Sizes {
        UINT renderWidth = 1, renderHeight = 1;     // internal render resolution
        UINT displayWidth = 1, displayHeight = 1;   // window resolution (tonemap/FXAA/DLSS out)
        UINT reflectionWidth = 1, reflectionHeight = 1;
        UINT oceanReflectionWidth = 1, oceanReflectionHeight = 1;
        UINT gtaoWidth = 1, gtaoHeight = 1;
        UINT hzbWidth = 1, hzbHeight = 1;   // P6C mip 0 (half the render resolution)
        // Volumetric fog froxel grid: ceil(render / kFogGridPixels) x kFogGridZ slices.
        UINT fogGridWidth = 1, fogGridHeight = 1, fogGridDepth = 1;
        // Plan A7 light shafts: half the render resolution (UE r.LightShaftDownSampleFactor 2).
        UINT lightShaftWidth = 1, lightShaftHeight = 1;
        // Plan C2 volumetric clouds: traced at half the render resolution, one pixel of each 2x2 per
        // frame, and reconstructed at the full render resolution (UE r.VolumetricRenderTarget.Mode 1).
        UINT cloudWidth = 1, cloudHeight = 1;
        UINT cloudResolvedWidth = 1, cloudResolvedHeight = 1;
        // P8 mip 0, half the DISPLAY resolution: bloom runs after the upscaler, so it is sized off
        // the image the tonemap actually reads, not off the internal render target.
        UINT bloomWidth = 1, bloomHeight = 1;
        // P8C: the padded power-of-two grid the convolution runs on, and how much of it the
        // downscaled frame occupies. The difference between them IS the zero pad, which is what
        // makes the convolution linear instead of wrapping around the screen edge.
        UINT bloomFftWidth = 1, bloomFftHeight = 1;
        UINT bloomFftImageWidth = 1, bloomFftImageHeight = 1;
        // P8C-2: the lens-flare accumulation target, a quarter of the display.
        UINT lensFlareWidth = 1, lensFlareHeight = 1;
        // P8C-2l: the streak pyramid, also a quarter of the display.
        UINT streakWidth = 1, streakHeight = 1;
        // The bloom's temporal input, half the render resolution.
        UINT bloomHistoryWidth = 1, bloomHistoryHeight = 1;
    };

    void Create(ID3D12Device* dev, const Formats& formats, const Sizes& sizes, ResourceDeclarations decls);
    void Destroy(ResourceDeclarations decls);

    bool IsCreated() const { return deferredRtvHeap_ != nullptr; }
    DeferredTargets& Deferred(UINT frame) { return deferred_[frame]; }
    const DeferredTargets& Deferred(UINT frame) const { return deferred_[frame]; }

    // Step 24c: shrink/restore the LEGACY local-light shadow atlases (spot + point) — full-res in
    // Legacy mode, 1x1 (negligible memory) in VSM mode, where local shadows come from the VSM pool.
    // The resources stay VALID (just tiny), so every render-graph declaration / SRV bind keeps
    // working with no null handling. MUST be called at GPU idle (the shadow-mode reconcile waits).
    void SetLocalShadowResidency(ID3D12Device* dev, ResourceDeclarations decls, bool full);
    bool IsLocalShadowFull() const { return localShadowFull_; }
    // docs/scalability_plan.md §4.3 (S3): the bloom's convolution grids at full size (held) or a 16x16 placeholder,
    // the views rebuilt either way. Kept across Create. MUST be called at GPU idle (Renderer::SetBloomFftResidency waits).
    void SetBloomFftResidency(ID3D12Device* dev, ResourceDeclarations decls, bool held);
    bool IsBloomFftHeld() const { return bloomFftHeld_; }
    // The CSM atlas edge. Changing it REALLOCATES the atlas and rebuilds its views, so the
    // caller must be at GPU idle (Scene::ReconcileShadowMode, beside the residency switch).
    // A no-op while the atlas is the VSM-mode 1x1 placeholder -- the size is remembered and
    // applied when the mode comes back.
    void SetCsmAtlasResolution(ID3D12Device* dev, ResourceDeclarations decls, UINT resolution);
    // Local-light shadow plan S4: the spot slice / point face size from render::g_localShadowMaxRes (rounded down to a
    // power of two); reallocates the two atlases when resident. Called from Scene::ReconcileShadowMode, GPU idle.
    void SetLocalShadowMaxResolution(ID3D12Device* dev, ResourceDeclarations decls, UINT knob);
    static UINT LocalShadowSliceRes(UINT knob);
    // Plan S9: the resident page count of each pool (clamped to 1..kLocalShadowMaxPagesLimit); reallocates the pool
    // that changes when resident. GPU idle, like the two above.
    void SetLocalShadowPages(ID3D12Device* dev, ResourceDeclarations decls, UINT spotPages, UINT pointPages);
    UINT CsmAtlasResolution() const { return deferred_[0].shadowRes; }
    UINT LocalShadowMaxResolution() const { return deferred_[0].spotShadowRes; }
    UINT LocalSpotShadowPages() const { return localSpotPages_; }   // the configured counts (VSM keeps 1x1 resident)
    UINT LocalPointShadowPages() const { return localPointPages_; }

private:
    enum class DeferredRtvSlot : UINT {
        GB0, GB1, GB2, GBVelocity, GBAux,
        ObjectID, // render::kObjectIdChannel; its slot stays unused without the channel
        Light, Scene, GlassReflNormal, LensFlare, Count
    };
    enum class DeferredSrvSlot : UINT { GB0, GB1, GB2, GBVelocity, GBAux, Depth, Stencil, DepthCopy, DepthWater, Light, LightUAV, Scene, SceneUAV, SceneOpaque, Reflection, ReflectionScratch, OceanReflection, Shadow, SpotShadow, PointShadow, ReflectionUAV, ReflectionScratchUAV, OceanReflectionUAV, Tonemap, TonemapUAV, Fxaa, FxaaUAV, DLSSOutput, DLSSOutputUAV, GlassReflNormal, GlassReflDepth, GlassReflection, GlassReflectionUAV, Gtao, GtaoUAV, GtaoFiltered, GtaoFilteredUAV, GtaoHistory, GtaoHistoryUAV, GtaoUpsampled, GtaoUpsampledUAV, SkyVis, SkyVisUAV, SkyVisAccum, SkyVisAccumUAV, SkyVisCount, SkyVisCountUAV, SkyVisRaw, SkyVisRawUAV, ReflectionHistory, ReflectionHistoryUAV,
    // P6C hierarchical depth. One SRV over the whole chain plus one UAV PER MIP: the build writes
    // mip N while reading mip N-1, and this engine's barrier layer transitions whole resources
    // (ALL_SUBRESOURCES), so the chain stays in UNORDERED_ACCESS for the duration of the build and
    // the mips talk to each other through UAVs instead of a per-subresource SRV flip.
    Hzb, HzbClosest,
    DebugPreview, DebugPreviewUAV,
    // The SOURCE the inspector picked. No view is created up front -- the preview pass
    // rebuilds one here each frame for whatever target, mip and swizzle was requested.
    DebugPreviewSrc,
    HzbMipUav0, HzbMipUav1, HzbMipUav2, HzbMipUav3, HzbMipUav4, HzbMipUav5, HzbMipUav6,
    HzbMipUav7, HzbMipUav8, HzbMipUav9, HzbMipUav10, HzbMipUav11, HzbMipUav12,
    HzbClosestMipUav0, HzbClosestMipUav1, HzbClosestMipUav2, HzbClosestMipUav3, HzbClosestMipUav4,
    HzbClosestMipUav5, HzbClosestMipUav6, HzbClosestMipUav7, HzbClosestMipUav8, HzbClosestMipUav9,
    HzbClosestMipUav10, HzbClosestMipUav11, HzbClosestMipUav12,
    // P8 bloom. Two chains: DOWN carries the thresholded image reduced level by level, UP carries
    // the tent reconstruction walking back. They are separate resources rather than one ping-ponged
    // chain because the upsample of level N reads BOTH up[N+1] and down[N].
    BloomDown, BloomUp,
    BloomDownMipUav0, BloomDownMipUav1, BloomDownMipUav2, BloomDownMipUav3,
    BloomDownMipUav4, BloomDownMipUav5, BloomDownMipUav6, BloomDownMipUav7,
    BloomUpMipUav0, BloomUpMipUav1, BloomUpMipUav2, BloomUpMipUav3,
    BloomUpMipUav4, BloomUpMipUav5, BloomUpMipUav6, BloomUpMipUav7,
    // P8C convolution grids.
    BloomFftA, BloomFftAUAV, BloomFftB, BloomFftBUAV, BloomFftKernel, BloomFftKernelUAV,
    // P8C-2: the lens-flare accumulation image (SRV only; it is written as a render target).
    LensFlareAccum,
    // P8C-2l: the anamorphic streak's own pyramid.
    StreakA, StreakAUAV, StreakB, StreakBUAV,
    // The bloom's light accumulated over frames.
    BloomHistory, BloomHistoryUAV,
    // RT gather-then-shade payload (async prep).
    RtPayload, RtPayloadUAV, RtPayloadUv, RtPayloadUvUAV, RtPayloadSky, RtPayloadSkyUAV,
    // Volumetric fog froxel volumes (3D).
    FogScatter, FogScatterUAV, FogIntegrated, FogIntegratedUAV,
    // Plan A7 light shafts: the half-res ping-pong pair.
    LightShaftA, LightShaftAUAV, LightShaftB, LightShaftBUAV, LightShaftHistory, LightShaftHistoryUAV,
    // The ocean reflection's temporal history.
    OceanReflectionHistory, OceanReflectionHistoryUAV,
    // Plan C2 volumetric clouds: the half-res march and its resolve, each with its depth.
    CloudTrace, CloudTraceUAV, CloudTraceDepth, CloudTraceDepthUAV,
    CloudResolved, CloudResolvedUAV, CloudResolvedDepth, CloudResolvedDepthUAV,
    // The reflection's mip pyramid and its geometry twin (the glossy filter's sources): one SRV, one UAV per mip.
    ReflectionPyramid,
    ReflectionPyramidMipUav0, ReflectionPyramidMipUav1, ReflectionPyramidMipUav2, ReflectionPyramidMipUav3,
    ReflectionPyramidMipUav4, ReflectionPyramidMipUav5, ReflectionPyramidMipUav6, ReflectionPyramidMipUav7,
    ReflectionPyramidMipUav8, ReflectionPyramidMipUav9,
    ReflectionGeomPyramid,
    ReflectionGeomPyramidMipUav0, ReflectionGeomPyramidMipUav1, ReflectionGeomPyramidMipUav2,
    ReflectionGeomPyramidMipUav3, ReflectionGeomPyramidMipUav4, ReflectionGeomPyramidMipUav5,
    ReflectionGeomPyramidMipUav6, ReflectionGeomPyramidMipUav7, ReflectionGeomPyramidMipUav8,
    ReflectionGeomPyramidMipUav9,
    Count };
    enum class DeferredDsvSlot : UINT { Depth, Shadow, GlassReflDepth, Count };

    static constexpr UINT kDeferredRtvPerFrame = (UINT)DeferredRtvSlot::Count;
    static constexpr UINT kDeferredSrvPerFrame = (UINT)DeferredSrvSlot::Count;
    // DSV heap per frame: named slots, then the spot-page DSV block, then the point-page DSV block (plan S9: one DSV
    // per atlas page, up to render::kLocalShadowMaxPagesLimit each).
    static constexpr UINT kDeferredDsvPerFrame = (UINT)DeferredDsvSlot::Count
        + 2u * render::kLocalShadowMaxPagesLimit;

    D3D12_CPU_DESCRIPTOR_HANDLE DeferredRtvAt(UINT idx) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredDsvAt(UINT idx) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredSrvAt(UINT idx) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredRtvCPU(UINT frame, DeferredRtvSlot slot) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredSrvCPU(UINT frame, DeferredSrvSlot slot) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredDsvCPU(UINT frame, DeferredDsvSlot slot) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredSpotShadowDsvCPU(UINT frame, UINT page) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DeferredPointShadowDsvCPU(UINT frame, UINT page) const;

    // Step 24c: (re)create the spot / point shadow atlas resource + its SRV/DSV views at `resolution`
    // for frame `f` (operates on deferred_[f]). Extracted from Create()'s lambdas so the residency
    // toggle can rebuild them at 1x1 / full res.
    // S3.5: creates the ONE atlas and every frame's views onto it (hence no frame index).
    // Architecture plan R8.5: Create's groups of targets, one per feature (RenderTargetManager.cpp); `Factory` is Create's
    // local bundle of the factories and the locals they share.
    template <class Factory> void CreateGBufferTargets(Factory& fx, UINT f);
    template <class Factory> void CreateColorTargets(Factory& fx, UINT f);
    template <class Factory> void CreateGlassReflectionTargets(Factory& fx, UINT f);
    template <class Factory> void CreateAoTargets(Factory& fx, UINT f);
    template <class Factory> void CreateHzbTargets(Factory& fx, UINT f);
    template <class Factory> void CreateReflectionPyramidTargets(Factory& fx, UINT f);
    template <class Factory> void CreateFogTargets(Factory& fx, UINT f);
    template <class Factory> void CreateLightShaftTargets(Factory& fx, UINT f);
    template <class Factory> void CreateCloudTargets(Factory& fx, UINT f);
    template <class Factory> void CreateBloomTargets(Factory& fx, UINT f);
    template <class Factory> void CreateDebugPreviewTargets(Factory& fx, UINT f);
    template <class Factory> void CreateOutputTargets(Factory& fx, UINT f);
    template <class Factory> void NameTargets(Factory& fx, UINT f);
    void CreateShadowResource(ID3D12Device* dev, ResourceDeclarations decls, UINT resolution); // Step 24f-2: CSM atlas
    // Local-light shadow plan S5: ONE resource each for every frame in flight (as CreateShadowResource), the
    // per-frame SRV / DSVs built against it.
    // Plan S9: `pages` array slices -- spot pages resolution^2, point pages 3 x 2 faces of `resolution`.
    void CreateSpotShadowResource(ID3D12Device* dev, ResourceDeclarations decls, UINT resolution, UINT pages);
    void CreatePointShadowResource(ID3D12Device* dev, ResourceDeclarations decls, UINT resolution, UINT pages);
    // P8C: the three convolution grids + every frame's views, at full size or the placeholder (bloomFftHeld_).
    void CreateBloomFftGrids(ID3D12Device* dev, ResourceDeclarations decls);

    // CPU heaps for offscreen resources
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> deferredRtvHeap_;   // RTV shared across frames
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> deferredDsvHeap_;   // DSV shared across frames
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> deferredSrvCpuHeap_;// SRV CPU-only
    UINT deferredRtvIncr_ = 0, deferredDsvIncr_ = 0, deferredSrvIncr_ = 0;

    // Per-frame sets
    DeferredTargets deferred_[render::kFrameCount];

    // S3.5: the ONE cascade shadow atlas. deferred_[f].shadow aliases this; nothing else owns it.
    GpuResource shadowAtlas_;
    // Local-light shadow plan S5: the ONE spot atlas and the ONE point cube array; deferred_[f].spotShadow /
    // .pointShadow alias these.
    GpuResource spotShadowAtlas_;
    GpuResource pointShadowAtlas_;
    // P8C: the ONE set of convolution grids; deferred_[f].bloomFftA / B / Kernel alias these.
    GpuResource bloomFftA_;
    GpuResource bloomFftB_;
    GpuResource bloomFftKernel_;
    static constexpr UINT kBloomFftPlaceholder = 16;
    DXGI_FORMAT bloomFftFormat_ = DXGI_FORMAT_R32G32B32A32_FLOAT;
    UINT bloomFftFullWidth_ = 1, bloomFftFullHeight_ = 1;   // the padded grid the display asks for (Sizes)
    UINT bloomFftImageWidth_ = 1, bloomFftImageHeight_ = 1;
    bool bloomFftHeld_ = true; // S3: full size while the convolution method runs, else the placeholder
    UINT localSpotPages_ = 1;  // plan S9: the page counts to build (kept across Create / the residency toggle)
    UINT localPointPages_ = 1;
    bool localShadowFull_ = true; // Step 24c: spot/point atlases at full res (Legacy) vs 1x1 (VSM)
};
