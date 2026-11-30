#pragma once

#include <d3d12.h>
#include <array>
#include <wrl/client.h>

#include "rhi/ResourceDeclarations.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/EditorChannels.h" // R11: the object-id channel
#include "core/math/Math.h"

// Owns the per-frame deferred render targets (G-buffer, light/scene color,
// shadow atlases, reflection/tonemap/FXAA/DLSS intermediates) and the CPU-only
// RTV/DSV/SRV descriptor heaps that view them. Formats and sizes are supplied
// by the caller (Renderer), which remains the single home for them.
// P6C: enough levels to take a 4K render resolution's half-res mip 0 (1920x1080) down to 1x1,
// which needs 11; 13 leaves headroom and costs nothing but descriptor slots.
inline constexpr unsigned kHzbMaxMips = 13;

// P8: bloom pyramid levels. Mip 0 is half the DISPLAY resolution (bloom runs after the upscaler),
// so 8 levels take 1280x720 down to 5x3 -- past that the taps are wider than the screen and the
// level contributes a constant. Same shape as the HZB chain: one SRV over the whole thing, one UAV
// per mip, and the whole chain sits in UNORDERED_ACCESS while it is built.
inline constexpr unsigned kBloomMaxMips = 8;

// The reflection's mip pyramid (reflection_pyramid_cs.hlsl), the glossy filter's source: mip 0 at the reflection's
// own resolution (half the render's at the default), 10 levels take a 4K render's 1920x1080 to 3x2 -- a GGX lobe
// wider than that is wider than the screen. Same shape as the HZB chain.
inline constexpr unsigned kReflectionPyramidMaxMips = 10;

// P8C: the convolution transform is one thread per element PAIR, so a group is half the longest
// scan line it must handle. 1024 is D3D12's ceiling on group size, which puts the largest usable
// transform at 2048 -- well past what a quarter-resolution frame needs.
inline constexpr unsigned kBloomFftThreads = 1024;

// Inspector preview surface. Square and fixed: the inspector draws it with the SOURCE aspect
// ratio, so this only sets sampling density, and a fixed size means no reallocation when the
// selected target changes.
inline constexpr unsigned kDebugPreviewSize = 1024;

class RenderTargetManager
{
public:
    struct DeferredTargets {
        // Only a reserve() hint for the Destroy sweep, but keep it honest: P8C-2 added the
        // lens-flare target and P8C-2l the streak pyramid's two halves.
        // Runtime targets plus the object-id channel's (+2 fog volumes, +3 light shafts, +3 sky visibility, +2 reflection
        // pyramids, +1 sky payload).
        static constexpr size_t kResourceCount = 39 + render::kObjectIdTargets;
        // Resources
        GpuResource gb0;   // albedo+metal
        GpuResource gb1;   // encoded normal RGB; A2 remains unused
        GpuResource gb2;   // emissive
        GpuResource gbVelocity; // motion vectors
        GpuResource gbAux; // AO, indirect specular scale, shading model
        GpuResource objectID; // the object-id channel (render::kObjectIdChannel; 0 = none); never created without it
        GpuResource depth;
        GpuResource depthCopy; // Copy of depth before transparent pass
        GpuResource depthWater; // ...and after it: the water's depth in (Main_Translucent), the particles' soft fade
        GpuResource light;
        GpuResource scene;
        GpuResource sceneOpaque; // Copy of opaque scene color for refraction
        GpuResource tonemap; // Tonemap output (R8G8B8A8)
        GpuResource fxaa;    // FXAA output (R8G8B8A8)
        GpuResource reflection;        // premultiplied; compose samples this after blur
        GpuResource reflectionScratch; // ping-pong/scratch target for reflection filtering
        // The reflection's mip pyramid: the glossy filter's source (RT only). Built from the temporal resolve's
        // output into UNORDERED_ACCESS, read as a mipped SRV, rests NON_PIXEL like the HZB. Its twin on the same
        // grid holds the geometry under it (world normal, device depth) for the filter's same-surface test.
        GpuResource reflectionPyramid;
        GpuResource reflectionGeomPyramid;
        // RT gather-then-shade payload (async prep): rt_trace_cs writes radiancePart + mode
        // (rgba16f) and the lit-HDR reuse uv (rg16unorm -- fp16 would wobble the exact screen
        // fetch by more than a pixel); rt_resolve_cs reads both. Reflection-resolution sized.
        GpuResource rtPayload;
        GpuResource rtPayloadUv;
        // ...and an off-screen hit's sky lighting, apart (rgba16f): the resolve occludes it by the reflector's sky
        // visibility (rt_resolve_cs.hlsl).
        GpuResource rtPayloadSky;
        GpuResource oceanReflection;   // premultiplied ocean SSR sampled by transparent ocean
        // The ocean reflection's temporal history: this frame's resolved result (what the water
        // samples when the resolve ran) AND next frame's history, per frame set like reflectionHistory.
        GpuResource oceanReflectionHistory;
        // S3.5: NON-OWNING alias of RenderTargetManager::shadowAtlas_ — ONE atlas serves every
        // frame in flight. Per-frame copies exist for resources the CPU writes or that carry
        // history across frames; this one is written by Pass_CSM and consumed by Pass_Lighting
        // inside the SAME frame, on the graphics queue, so a second copy buys nothing but VRAM.
        // The DSV/SRV below still live in the per-frame descriptor heaps and point here.
        ID3D12Resource* shadow = nullptr; // R16_TYPELESS atlas (DSV=D16, SRV=R16)
        // Local-light shadow plan S5: NON-OWNING aliases of RenderTargetManager::spotShadowAtlas_ / pointShadowAtlas_,
        // for the reason `shadow` above is one: written by Main_SpotShadows / Main_PointShadows, read by the light
        // passes, the fog scatter and glass of the SAME frame, every one of them on the graphics queue.
        ID3D12Resource* spotShadow = nullptr; // R16_TYPELESS array for spot lights
        ID3D12Resource* pointShadow = nullptr; // R16_TYPELESS array of point pages (plan S9: 3 x 2 faces each), DSV=D16/SRV=R16
        GpuResource dlssOutput; // scene color format, upscaled
        // S15 off-screen glass reflections: a reflection-res glass G-buffer (front-face
        // normal + depth) feeding a second rt_reflections_cs dispatch into glassReflection.
        GpuResource glassReflNormal; // glass front-face world normal
        GpuResource glassReflDepth;  // glass front-face depth (R32 SRV)
        GpuResource glassReflection; // premultiplied glass reflection
        // P6B: half-resolution screen-space ambient occlusion (GTAO). Half res because the signal
        // is low frequency and the pass is bandwidth bound; the edge-aware upsample is what puts it
        // back on geometry edges. R8_UNORM: AO is a visibility fraction in [0,1] and 8 bits of it
        // is below the noise of any screen-space estimate.
        GpuResource gtao;
        // P6B items 3-5: the rest of the AO chain. `gtaoFiltered` is the bilateral denoise output,
        // `gtaoHistory` the temporal accumulation (this frame's result AND next frame's history --
        // the previous frame's copy lives in the previous Deferred set, see
        // Renderer::GetDeferredForPrevFrame), and `gtaoUpsampled` the render-resolution result the
        // lighting/compose consumers will sample.
        GpuResource gtaoFiltered;
        GpuResource gtaoHistory;
        GpuResource gtaoUpsampled;
        // Interior lighting plan S: the RT sky visibility (rt_sky_visibility_cs.hlsl) on the GTAO grid --
        // xyz the bent normal (length = how much sky is seen), w the device depth it was traced at, for
        // the consumers' bilateral upsample. The target lighting, compose, glass and the reflections read: the
        // accumulation below with .w positive (CSAccumulate writes both). Rests NON_PIXEL.
        GpuResource skyVis;
        // ...its temporal accumulation of spatially filtered frames: next frame's history (the previous frame's copy is
        // the previous Deferred set's, like gtaoHistory). Only each frame's NEW value is filtered, never the history -- a
        // filtered history would widen the blur every frame. .w negative where the texel had no history. Rests NON_PIXEL.
        GpuResource skyVisAccum;
        // ...and this frame's rays alone (CSTrace's output, CSAccumulate's input; .w the device depth, 0 = the sky).
        // Read within the pass only. Rests NON_PIXEL.
        GpuResource skyVisRaw;
        // ...and how many frames each texel of it has accumulated (R8_UNORM, n / 255; Lumen's NumFramesAccumulated):
        // a texel new this frame blends at 1 / (n + 1), a running mean, until the history weight's own share.
        GpuResource skyVisCount;
        // SSR temporal resolve: the accumulated reflection. This frame's output AND next frame's
        // history (the previous frame's copy lives in the previous Deferred set -- see
        // Renderer::GetDeferredForPrevFrame), exactly like gtaoHistory.
        GpuResource reflectionHistory;
        // P6C: hierarchical depth pyramid. Mip 0 is HALF the render resolution (each texel reduces
        // a 2x2 depth quad), deliberately the same grid the GTAO chain already runs on. The
        // reduction is MIN of device Z = the FURTHEST surface in the tile under reversed-Z; see the
        // shader for why a horizon search wants that and a ray march wants the opposite.
        GpuResource hzb;
        // P6C step 6: the SECOND pyramid, reduced with MAX of device Z = the CLOSEST surface in the
        // tile. A ray march needs this one and a horizon search needs the other: a march must never
        // skip past a surface the tile really contains, an AO search must never invent one. Same
        // dimensions, same mip count, built by the same dispatch.
        GpuResource hzbClosest;
        // Volumetric fog (plan part A): the froxel volumes, UE's LightScattering + IntegratedLight
        // Scattering. `fogScatter` = per-cell (pre-exposed in-scattered light, extinction), this
        // frame's AND next frame's temporal history (the previous frame's copy lives in the previous
        // Deferred set, like gtaoHistory); `fogIntegrated` = front-to-back accumulation per slice
        // (light, transmittance) that compose / the ocean / glass sample by view depth.
        GpuResource fogScatter;
        GpuResource fogIntegrated;
        // Plan C2 volumetric clouds, half the render resolution: the raw march (pre-exposed
        // luminance + transmittance, and the cloud's front depth in km) and its temporal resolve,
        // which compose samples and which is next frame's history (the previous slot's copy, like
        // gtaoHistory / fogScatter). Compute-only, rest NON_PIXEL.
        GpuResource cloudTrace;
        GpuResource cloudTraceDepth;
        GpuResource cloudResolved;
        GpuResource cloudResolvedDepth;
        // Plan A7 light shafts: UE LightShaftBloom's two half-res ping-pong targets (downsample+mask
        // into A, three radial blurs A->B->A->B, B added into scene colour). Compute-only, rest NPS.
        GpuResource lightShaftA;
        GpuResource lightShaftB;
        // ...and their temporal history: the mask after its blend with the previous frame's, which
        // is next frame's history (the previous slot's copy, like gtaoHistory). Same size, rest NPS.
        GpuResource lightShaftHistory;
        // P8: the bloom pyramid's two chains. `bloomDown` holds the thresholded image reduced level
        // by level, `bloomUp` the tent reconstruction on the way back; the upsample of level N reads
        // BOTH up[N+1] and down[N], which is why one ping-ponged chain would not do. Mip 0 of
        // `bloomUp` is what the tonemap samples.
        GpuResource bloomDown;
        GpuResource bloomUp;
        // P8C: two ping-pong grids for the transform, plus the kernel's cached spectrum. NON-OWNING
        // aliases of RenderTargetManager::bloomFftA_ / bloomFftB_ / bloomFftKernel_, for the reason
        // `shadow` above is one: the bloom inside Main_Tonemap writes and reads all three within one
        // frame on the graphics queue, so frame N+1's transform cannot start before frame N's is done
        // with them, and a cached spectrum per frame slot was the same kernel three times (UE caches
        // ONE per view: PostProcessFFTBloom.cpp:338-358). The views below stay per-frame.
        ID3D12Resource* bloomFftA = nullptr;
        ID3D12Resource* bloomFftB = nullptr;
        ID3D12Resource* bloomFftKernel = nullptr;
        // P8C-2 step 5a: the lens-flare accumulation target. The bokeh scatter rasterizes into it
        // additively; the ghost composite reads it back.
        GpuResource lensFlare;
        // P8C-2l: the anamorphic streak's own pyramid, two ping-pong halves at the same size.
        // It USED to squat on mip 1 of the bloom chains, which is free only while the convolution
        // method runs -- the pyramid method owns those mips. Giving the streak its own storage is
        // what lets either bloom method drive it. Levels 1..N are packed side by side inside B.
        GpuResource streakA;
        GpuResource streakB;
        // The bloom's light accumulated over frames (bloom_conv_cs.hlsl stage 12): the scene before the
        // upscaler is jittered, and a glint under a pixel lands in it or not frame by frame -- the FFT,
        // the ghosts and the streak read this instead. Half the RENDER resolution; this slot writes it,
        // the next frame reads it as the previous slot's.
        GpuResource bloomHistory;
        // The texture inspector's preview surface. ImGui can only tint an image by a value it
        // packs to 8 bits, so anything needing to BRIGHTEN a target has to happen before ImGui
        // sees it; the inspector resamples into this and ImGui draws it untinted.
        GpuResource debugPreview;

        // CPU descriptors
        D3D12_CPU_DESCRIPTOR_HANDLE gbRTV[4]{};
        D3D12_CPU_DESCRIPTOR_HANDLE gbAuxRTV{};
        D3D12_CPU_DESCRIPTOR_HANDLE objectIDRTV{}; // render::kObjectIdChannel
        D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
        D3D12_CPU_DESCRIPTOR_HANDLE gbSRV[4]{}; // GB0,GB1,GB2,GBVelocity
        D3D12_CPU_DESCRIPTOR_HANDLE gbAuxSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE depthSRV{};  // Depth(R32F)
        D3D12_CPU_DESCRIPTOR_HANDLE stencilSRV{}; // Stencil(G8)
        D3D12_CPU_DESCRIPTOR_HANDLE depthCopySRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE depthWaterSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE lightRTV{}, lightSRV{}, lightUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE sceneRTV{}, sceneSRV{}, sceneUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE sceneOpaqueSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE tonemapSRV{}, tonemapUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE fxaaSRV{}, fxaaUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE reflectionSRV{}, reflectionUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE reflectionScratchSRV{}, reflectionScratchUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE reflectionHistorySRV{}, reflectionHistoryUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE reflectionPyramidSRV{}, reflectionGeomPyramidSRV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kReflectionPyramidMaxMips> reflectionPyramidMipUAV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kReflectionPyramidMaxMips> reflectionGeomPyramidMipUAV{};
        UINT reflectionPyramidMips = 0; // levels actually created for the reflection's size (both pyramids)
        D3D12_CPU_DESCRIPTOR_HANDLE rtPayloadSRV{}, rtPayloadUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE rtPayloadUvSRV{}, rtPayloadUvUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE rtPayloadSkySRV{}, rtPayloadSkyUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE oceanReflectionSRV{}, oceanReflectionUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE oceanReflectionHistorySRV{}, oceanReflectionHistoryUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE shadowDSV{}, shadowSRV{};
        // Plan S9: one DSV per atlas PAGE (each light draws into its own rectangle of its page); one SRV per pool.
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, render::kLocalShadowMaxPagesLimit> spotShadowDSV{};
        D3D12_CPU_DESCRIPTOR_HANDLE spotShadowSRV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, render::kLocalShadowMaxPagesLimit> pointShadowDSV{};
        D3D12_CPU_DESCRIPTOR_HANDLE pointShadowSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE dlssOutputSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE dlssOutputUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE glassReflNormalRTV{}, glassReflNormalSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE glassReflDepthDSV{}, glassReflDepthSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE glassReflectionSRV{}, glassReflectionUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE gtaoSRV{}, gtaoUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE gtaoFilteredSRV{}, gtaoFilteredUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE gtaoHistorySRV{}, gtaoHistoryUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE gtaoUpsampledSRV{}, gtaoUpsampledUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE skyVisSRV{}, skyVisUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE skyVisAccumSRV{}, skyVisAccumUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE skyVisCountSRV{}, skyVisCountUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE skyVisRawSRV{}, skyVisRawUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE hzbSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE hzbClosestSRV{};
        D3D12_CPU_DESCRIPTOR_HANDLE debugPreviewSRV{}, debugPreviewUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE debugPreviewSrcSRV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kHzbMaxMips> hzbMipUAV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kHzbMaxMips> hzbClosestMipUAV{};
        UINT hzbMips = 0;                 // levels actually created for the current size
        UINT hzbWidth = 1, hzbHeight = 1; // mip 0 dimensions
        // Volumetric fog volumes (3D): SRV over the whole volume + one UAV, and the grid they hold.
        D3D12_CPU_DESCRIPTOR_HANDLE fogScatterSRV{}, fogScatterUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE fogIntegratedSRV{}, fogIntegratedUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE cloudTraceSRV{}, cloudTraceUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE cloudTraceDepthSRV{}, cloudTraceDepthUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE cloudResolvedSRV{}, cloudResolvedUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE cloudResolvedDepthSRV{}, cloudResolvedDepthUAV{};
        UINT cloudWidth = 1, cloudHeight = 1;                 // the trace pair (half the render size)
        UINT cloudResolvedWidth = 1, cloudResolvedHeight = 1; // the resolved pair (the render size)
        UINT fogGridWidth = 1, fogGridHeight = 1, fogGridDepth = 1;
        // Plan A7 light shafts (half the render resolution).
        D3D12_CPU_DESCRIPTOR_HANDLE lightShaftASRV{}, lightShaftAUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE lightShaftBSRV{}, lightShaftBUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE lightShaftHistorySRV{}, lightShaftHistoryUAV{};
        UINT lightShaftWidth = 1, lightShaftHeight = 1;

        // P8 bloom pyramid, at DISPLAY resolution: it runs after the upscaler, on the same image
        // the tonemap reads.
        D3D12_CPU_DESCRIPTOR_HANDLE bloomDownSRV{}, bloomUpSRV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kBloomMaxMips> bloomDownMipUAV{};
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kBloomMaxMips> bloomUpMipUAV{};
        UINT bloomMips = 0;
        UINT bloomWidth = 1, bloomHeight = 1; // mip 0 dimensions

        D3D12_CPU_DESCRIPTOR_HANDLE bloomFftASRV{}, bloomFftAUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE bloomFftBSRV{}, bloomFftBUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE bloomFftKernelSRV{}, bloomFftKernelUAV{};
        UINT bloomFftWidth = 1, bloomFftHeight = 1;
        UINT bloomFftImageWidth = 1, bloomFftImageHeight = 1;
        // The grids are at full size (the convolution method runs); false = the placeholder (SetBloomFftResidency).
        bool bloomFftResident = false;
        D3D12_CPU_DESCRIPTOR_HANDLE lensFlareRTV{}, lensFlareSRV{};
        UINT lensFlareWidth = 1, lensFlareHeight = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE streakASRV{}, streakAUAV{};
        D3D12_CPU_DESCRIPTOR_HANDLE streakBSRV{}, streakBUAV{};
        UINT streakWidth = 1, streakHeight = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE bloomHistorySRV{}, bloomHistoryUAV{};
        UINT bloomHistoryWidth = 1, bloomHistoryHeight = 1;

        UINT shadowRes = 4096; // atlas edge; tile = half, content = tile - 2 * gutter. See render::g_csmAtlasRes.
        UINT spotShadowRes = 512;  // plan S9: a spot PAGE's edge (= the largest spot shadow)
        UINT pointShadowRes = 256; // the largest cube face; a point page is 3x by 2x it (one block)
        UINT spotShadowPages = 1;  // plan S9: resident pages of each pool (array slices)
        UINT pointShadowPages = 1;
    };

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
