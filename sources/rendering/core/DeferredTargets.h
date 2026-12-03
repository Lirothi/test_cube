#pragma once
// Architecture plan R23.2 (docs/architecture_review_plan.md): one frame slot's deferred render targets and their
// views -- what Renderer::GetDeferredForFrame hands a pass -- out of RenderTargetManager (which makes and owns them),
// so that a reader of the targets takes neither the manager nor the renderer's closure. The chains' sizes with them.
#include <array>

#include <d3d12.h>

#include "rhi/ResourceDeclarations.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/EditorChannels.h" // R11: the object-id channel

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

namespace render {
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
} // namespace render
