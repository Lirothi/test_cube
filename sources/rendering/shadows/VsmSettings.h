#pragma once

// Architecture plan R20.1a: VSM's runtime knobs (the dev window's "VSM" tab, --set vsm.*) and the helpers that read
// them, out of VirtualShadowMap.h verbatim. The passes read the render copies each frame; game code writes the
// _game twins (core/threading/Knob.h).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <DirectXMath.h>

#include "core/threading/Knob.h"
#include "rendering/shadows/VsmLayout.h"

namespace vsm
{
    // --- Runtime-tunable mirrors (dev-window "VSM" tab). The passes read THESE each frame, so a
    // change applies live. They only feed per-frame CB values / the request dispatch size — NOT
    // buffer sizing (kVirtualRes / kNumMipLevels / kPoolPageCount stay compile-time), so changing
    // them needs no reallocation. Defaults = the constexpr values above. ---
    inline float         g_refDist = kLodRefDist;
    inline float         g_refDist_game = kLodRefDist;
    inline const bool g_refDist_knob = ::knob::Register(g_refDist_game, g_refDist, "vsm::g_refDist");
    // Local-light plan S10e: UE's dynamic VSM resolution (VirtualShadowMapCacheManager.cpp:155-187, 683-722). When the
    // page pool's load (1 - free / pool, above 1 when requests were refused) passes MaxPagePoolLoadFactor, the local
    // lights' mips are biased coarser -- target = last bias + log2(load / factor), approached by 0.5 a frame while over,
    // by 0.1 once 10 frames have passed under it, clamped to [0, MaxResolutionLodBias]. A refused page reads as LIT
    // (no resident mip), so without it a pool too small for its lights loses their shadows. The bias enters the mip
    // select as a scaled reference distance (LocalRefDist: floor(log2(d / (ref * 2^-b))) = level + b), the request pass
    // and every sampler alike. `--set vsm.dynamicResMaxLodBias:<b>` (UE r.Shadow.Virtual.DynamicRes.MaxResolutionLodBias
    // 2.0, 0 = off), `vsm.dynamicResMaxPoolLoad:<f>` (UE ...MaxPagePoolLoadFactor 0.85, 0 = off).
    inline float         g_dynamicResMaxLodBias = 2.0f;
    inline float         g_dynamicResMaxLodBias_game = 2.0f;
    inline const bool g_dynamicResMaxLodBias_knob = ::knob::Register(g_dynamicResMaxLodBias_game, g_dynamicResMaxLodBias, "vsm::g_dynamicResMaxLodBias");
    inline float         g_dynamicResMaxPoolLoad = 0.85f;
    inline float         g_dynamicResMaxPoolLoad_game = 0.85f;
    inline const bool g_dynamicResMaxPoolLoad_knob = ::knob::Register(g_dynamicResMaxPoolLoad_game, g_dynamicResMaxPoolLoad, "vsm::g_dynamicResMaxPoolLoad");
    inline float         g_dynamicLodBias = 0.0f;  // this frame's (VirtualShadowMap::UpdateDynamicResolution)
    inline float LocalRefDist() { return g_refDist * std::exp2(-g_dynamicLodBias); }
    // Plan S10e: the local lights' mip by the camera pixel's footprint in the light's texels (UE's: the light's distance
    // and cone width count, and the render resolution -- a cheaper DLSS mode asks for coarser pages), instead of the
    // camera distance over g_refDist. `--set vsm.localMipFromPixel:0|1`; UE r.Shadow.Virtual.ResolutionLodBiasLocal
    // (0; -1 doubles the resolution) = `vsm.resolutionLodBiasLocal`. The dynamic-resolution bias adds to it. Glass and
    // the fog keep the distance select (their mip falls back coarser when the request's is not resident).
    inline bool  g_localMipFromPixel = true;
    inline bool  g_localMipFromPixel_game = true;
    inline const bool g_localMipFromPixel_knob = ::knob::Register(g_localMipFromPixel_game, g_localMipFromPixel, "vsm::g_localMipFromPixel");
    // Plan S10e: the page request tests a receiver against each local light's reach first, and projects a point light's
    // receiver into the one cube face its direction falls in (UE marks a pixel only for its light-grid cell's lights).
    // `--set vsm.requestLightCull:0|1`.
    inline bool  g_requestLightCull = true;
    inline bool  g_requestLightCull_game = true;
    inline const bool g_requestLightCull_knob = ::knob::Register(g_requestLightCull_game, g_requestLightCull, "vsm::g_requestLightCull");
    // Where the water's marks go (`--set vsm.waterCasterMask`, vsm_water_mask_cs.hlsl): 1 = only on pages a caster's box
    // touches, the rest of the sea draws no empty pages; 0 = every water pixel (before); 2 = none (the control: the shadows
    // on the water go, past what the opaque scene happens to keep resident).
    inline int   g_waterCasterMask = 1;
    inline int   g_waterCasterMask_game = 1;
    inline const bool g_waterCasterMask_knob = ::knob::Register(g_waterCasterMask_game, g_waterCasterMask, "vsm::g_waterCasterMask");
    // Plan S10c: a light whose shadow slot changes takes its pages to the new view (UE's per-light cache) instead of
    // re-rendering them. `--set vsm.lightPageRemap:0|1`.
    inline bool  g_lightPageRemap = true;
    inline bool  g_lightPageRemap_game = true;
    inline const bool g_lightPageRemap_knob = ::knob::Register(g_lightPageRemap_game, g_lightPageRemap, "vsm::g_lightPageRemap");
    // ...and a light that LEFT the shadowed set keeps its pages this many frames on a view nobody holds; back inside it
    // in time, they move to its new view (UE r.Shadow.Virtual.Cache.MaxLightAgeSinceLastRequest, 10: the unreferenced
    // light keeps its cache entry and gets an unreferenced VSM id). 0 = drop at once. `--set vsm.maxLightAge:<frames>`.
    inline std::uint32_t g_maxLightAgeFrames = 10;
    inline std::uint32_t g_maxLightAgeFrames_game = 10;
    inline const bool g_maxLightAgeFrames_knob = ::knob::Register(g_maxLightAgeFrames_game, g_maxLightAgeFrames, "vsm::g_maxLightAgeFrames");
    // Plan S10d (UE distant lights: r.Shadow.Virtual.DistantLightMode 1, r.Shadow.Virtual.MaxDistantUpdatePerFrame 1,
    // ShadowSceneRenderer.cpp:33-46, 210-260, 329-430). A local light whose FINEST possible mip -- the camera pixel at the
    // near side of its sphere, over its whole radius in light depth (GetConservativeMipLevelLocal) -- is the last one has
    // its map in one page a view. Its pages then ignore wind and moving casters (UE skips the invalidations of a single-page
    // map) and draw their casters rigid, and they redraw in a round robin: this many lights a frame, the one waiting
    // longest first (< 0 = all). Turning distant redraws it at once (UE: the flag is part of the light's cache key).
    // `--set vsm.distantLightMode:0|1`, `vsm.maxDistantUpdatePerFrame:<n>`.
    inline int   g_distantLightMode = 1;
    inline int   g_distantLightMode_game = 1;
    inline const bool g_distantLightMode_knob = ::knob::Register(g_distantLightMode_game, g_distantLightMode, "vsm::g_distantLightMode");
    inline int   g_maxDistantUpdatesPerFrame = 1;
    inline int   g_maxDistantUpdatesPerFrame_game = 1;
    inline const bool g_maxDistantUpdatesPerFrame_knob = ::knob::Register(g_maxDistantUpdatesPerFrame_game, g_maxDistantUpdatesPerFrame, "vsm::g_maxDistantUpdatesPerFrame");
    inline float g_resolutionLodBiasLocal = 0.0f;
    inline float g_resolutionLodBiasLocal_game = 0.0f;
    inline const bool g_resolutionLodBiasLocal_knob = ::knob::Register(g_resolutionLodBiasLocal_game, g_resolutionLodBiasLocal, "vsm::g_resolutionLodBiasLocal");
    inline float LocalMipBias() { return g_resolutionLodBiasLocal + g_dynamicLodBias; }
    // Plan S10e: UE r.Shadow.Virtual.ResolutionLodBiasLocalMoving (1: a moving light's pages one mip coarser) and
    // r.Shadow.Scene.LightActiveFrameCount (10: frames the bias takes to fade back once it stops). A light's bias is
    // lerp(ResolutionLodBiasLocal, max(it, Moving), mobility) (FVirtualShadowMapArray::InterpolateResolutionBias,
    // ShadowSceneRenderer.cpp:275-281); this is what it adds to LocalMipBias(), per light (the request's view entry,
    // the light's GPU data). A moving light re-renders every page it has each frame, so this is a cost cap.
    // `--set vsm.resolutionLodBiasLocalMoving`, `vsm.lightActiveFrameCount`.
    inline float g_resolutionLodBiasLocalMoving = 1.0f;
    inline float g_resolutionLodBiasLocalMoving_game = 1.0f;
    inline const bool g_resolutionLodBiasLocalMoving_knob = ::knob::Register(g_resolutionLodBiasLocalMoving_game, g_resolutionLodBiasLocalMoving, "vsm::g_resolutionLodBiasLocalMoving");
    inline std::uint32_t g_lightActiveFrameCount = 10;
    inline std::uint32_t g_lightActiveFrameCount_game = 10;
    inline const bool g_lightActiveFrameCount_knob = ::knob::Register(g_lightActiveFrameCount_game, g_lightActiveFrameCount, "vsm::g_lightActiveFrameCount");
    inline float LocalMovingMipBias(float mobility)
    {
        const float still = g_resolutionLodBiasLocal;
        return std::clamp(mobility, 0.0f, 1.0f) * (std::max(still, g_resolutionLodBiasLocalMoving) - still);
    }
    // vsm_addressing.hlsli VsmLocalMipFromPixel, term for term (plan S10d classifies lights with it on the CPU).
    inline std::uint32_t LocalMipFromPixel(float pixelRadiusWorld, float lightXScale, float lightDepth, float lodBias)
    {
        const float footprint = std::abs(pixelRadiusWorld * lightXScale / std::max(lightDepth, 1e-4f)) *
                                (2.0f * static_cast<float>(kVirtualRes));
        const float mip = std::log2(std::max(footprint, 1e-8f)) + lodBias;
        return static_cast<std::uint32_t>(std::min(std::max(std::floor(mip), 0.0f), static_cast<float>(kMaxMipLevel)));
    }
    // The camera pixel's radius per unit of view depth (UE RadiusXY = 1 / (ViewSize * ViewToClip._m00_m11), the smaller
    // axis) from the INVERSE projection at the render resolution: 1 / P00 = invProj._11. And the CB's float4 for it.
    inline float PixelRadiusPerDepth(const DirectX::XMFLOAT4X4& invProj, float renderWidth, float renderHeight)
    {
        const float rx = std::abs(invProj._11) / std::max(renderWidth, 1.0f);
        const float ry = std::abs(invProj._22) / std::max(renderHeight, 1.0f);
        return std::min(rx, ry);
    }
    inline DirectX::XMFLOAT4 LocalMipParams(const DirectX::XMFLOAT4X4& invProj, float renderWidth, float renderHeight)
    {
        return DirectX::XMFLOAT4(g_localMipFromPixel ? 1.0f : 0.0f, LocalMipBias(),
                                 PixelRadiusPerDepth(invProj, renderWidth, renderHeight), 0.0f);
    }
    inline std::uint32_t g_requestDownscale = kRequestDownscale;
    inline std::uint32_t g_requestDownscale_game = kRequestDownscale;
    inline const bool g_requestDownscale_knob = ::knob::Register(g_requestDownscale_game, g_requestDownscale, "vsm::g_requestDownscale");
    // r.Shadow.Virtual.Clipmap.FirstLevel: level i's absolute number is this + i; it must cover a radius of 2^(number + 1) cm.
    inline int           g_clipmapFirstLevel = 6;
    inline int           g_clipmapFirstLevel_game = 6;
    inline const bool g_clipmapFirstLevel_knob = ::knob::Register(g_clipmapFirstLevel_game, g_clipmapFirstLevel, "vsm::g_clipmapFirstLevel");
    // r.Shadow.Virtual.ResolutionLodBiasDirectional: 0 at ShadowQuality 2 (High), -1.5 at Epic, on top of the bias the render
    // resolution asks for (below). Biased coarser, a pixel asks for a coarser level: fewer pages, softer shadows.
    inline float         g_resolutionLodBiasDirectional = 0.0f;
    inline float         g_resolutionLodBiasDirectional_game = 0.0f;
    inline const bool g_resolutionLodBiasDirectional_knob = ::knob::Register(g_resolutionLodBiasDirectional_game, g_resolutionLodBiasDirectional, "vsm::g_resolutionLodBiasDirectional");
    // UE's FVirtualShadowMapClipmap: a level's page table is 16384 texels whatever the frame, so the level a pixel needs is
    // its distance biased by log2 of how many texels a screen pixel spans. The render width: a cheaper DLSS mode asks for
    // coarser pages. The 0.5 is UE's: a level is twice the radius it must cover.
    inline float ClipmapLodBias(const DirectX::XMFLOAT4X4& invProj, float renderWidth)
    {
        const float lodScale = 0.5f * std::abs(invProj._11) * static_cast<float>(kClipmapVirtualRes) / std::max(renderWidth, 1.0f);
        return std::max(0.0f, g_resolutionLodBiasDirectional + std::log2(std::max(lodScale, 1e-6f)));
    }
    // This frame's (SceneRenderer::DecideFrame), render half. DLSS Balanced at 2560 wide is 2.46.
    inline float g_clipmapFrameBias = 2.46f;
    // UE keeps a level's pages when its centre snaps (VSM_NEXT_FLAG_KEEP_PAGE): they move by 32 pages a radius. 0 = the whole
    // level redraws (the A/B). `--set vsm.clipmapPan`.
    inline bool          g_clipmapPan = true;
    inline bool          g_clipmapPan_game = true;
    inline const bool g_clipmapPan_knob = ::knob::Register(g_clipmapPan_game, g_clipmapPan, "vsm::g_clipmapPan");
    // r.Shadow.Virtual.CullBackfacingPixels: a pixel turned away from a light asks for no page of it. `--set vsm.cullBackfacingPixels`.
    inline bool          g_cullBackfacingPixels = true;
    inline bool          g_cullBackfacingPixels_game = true;
    inline const bool g_cullBackfacingPixels_knob = ::knob::Register(g_cullBackfacingPixels_game, g_cullBackfacingPixels, "vsm::g_cullBackfacingPixels");
    // r.Shadow.Virtual.PageDilationBorderSizeDirectional / Local, in pages: a pixel this near a page's edge asks for the neighbour too. `--set vsm.pageDilation`.
    inline float         g_pageDilation = 0.05f;
    inline float         g_pageDilation_game = 0.05f;
    inline const bool g_pageDilation_knob = ::knob::Register(g_pageDilation_game, g_pageDilation, "vsm::g_pageDilation");
    // r.Shadow.Virtual.MarkCoarsePagesDirectional / Local: bit 0 = the sun's four pages round the camera on the coarse levels and on the
    // last one (what the air reads), bit 1 = each local view's last mip. `--set vsm.markCoarsePages`.
    inline int           g_markCoarsePages = 3;
    inline int           g_markCoarsePages_game = 3;
    inline const bool g_markCoarsePages_knob = ::knob::Register(g_markCoarsePages_game, g_markCoarsePages, "vsm::g_markCoarsePages");
    // ...at 2, UE's value at every quality: a page asked for only as a coarse one takes no invalidation from what moves. `--set vsm.coarseCacheDynamic`.
    inline bool          g_coarseCacheDynamic = true;
    inline bool          g_coarseCacheDynamic_game = true;
    inline const bool g_coarseCacheDynamic_knob = ::knob::Register(g_coarseCacheDynamic_game, g_coarseCacheDynamic, "vsm::g_coarseCacheDynamic");
    // r.Shadow.Virtual.CoarsePagePixelThresholdStatic / Dynamic: an instance under this many texels stays out of such a page. `--set vsm.coarsePagePixelsStatic`, `vsm.coarsePagePixelsDynamic`.
    inline float         g_coarsePagePixelsStatic = 1.0f;
    inline float         g_coarsePagePixelsStatic_game = 1.0f;
    inline const bool g_coarsePagePixelsStatic_knob = ::knob::Register(g_coarsePagePixelsStatic_game, g_coarsePagePixelsStatic, "vsm::g_coarsePagePixelsStatic");
    inline float         g_coarsePagePixelsDynamic = 16.0f;
    inline float         g_coarsePagePixelsDynamic_game = 16.0f;
    inline const bool g_coarsePagePixelsDynamic_knob = ::knob::Register(g_coarsePagePixelsDynamic_game, g_coarsePagePixelsDynamic, "vsm::g_coarsePagePixelsDynamic");
    // r.Shadow.Virtual.Clipmap.FirstCoarseLevel / LastCoarseLevel, absolute.
    inline constexpr int kFirstCoarseLevel = 15;
    inline constexpr int kLastCoarseLevel = 18;
    // [r.Shadow.Virtual.Clipmap.ZRangeScale, UE default 1000] A clipmap level's reach UP-SUN as a
    // multiple of its RADIUS -- same shape as UE's, so the number is directly comparable to theirs.
    //
    // This was `extent * 5`, i.e. radius * 10, which is exactly the MINIMUM UE's own cvar help calls
    // survivable ("should generally be at least 10 or it will result in excessive cache
    // invalidations"). At the finest level that is 40 m of reach: a caster taller than that has its
    // top CLIPPED by the level's near plane, and the piece of shadow that top casts simply vanishes.
    // Measured on a 100-unit pole -- the shadow stopped dead partway down the frame under VSM while
    // CSM drew it in full. Raising the base "fixed" it only by making every near shadow
    // proportionally coarser.
    //
    // Kept PROPORTIONAL rather than floored at an absolute distance: the per-level NDC depth bias
    // relies on the range scaling with the level (see UpdateClipmap), and an absolute floor would
    // silently change what that bias means at fine levels. UE's own warning bounds the other end --
    // "values that are too large cause depth imprecisions and shadow flickering" -- so this is a
    // measured value, not their 1000.
    // 50 is the MEASURED minimum that restores full shadow reach on a 100-unit caster; below it the
    // shadow visibly truncates (25 -> half length, 10 -> a third). It is not larger because the
    // per-level NDC depth bias is a constant, so a longer range is a proportionally larger WORLD
    // bias -- i.e. peter-panning grows linearly with this number. Measured against scale 10 on
    // ordinary content (noise floor: shadow lift +0.011): 50 -> +0.532, 75 -> +0.731, 100 -> +0.963,
    // and UE's own 1000 -> +8.083, which is unusable here. No flicker at any of them (run-to-run
    // spread 0.06 throughout), so UE's stated failure mode is not what bounds us -- the bias is.
    // Taking UE's 1000 would first require deriving the depth bias FROM the range instead of
    // holding it constant; then the range would be free and this could stop being a compromise.
    // STEP 4 of docs/vsm_smrt_plan.md: raised 50 -> 1000, which is UE's own default.
    //
    // It sat at 50 because the constant NDC depth bias is expressed as a fraction of this range, so
    // stretching the range stretched the bias with it and detached shadows. That coupling is gone:
    // the SMRT march derives its tolerance from its own depth step, and the single-tap arm rescales
    // its constant by kClipmapRangeMultipleRef/ClipmapRangeMultiple() so the bias keeps its meaning.
    //
    // MEASURED on wind_test at the shadow camera, one binary, wind frozen, noise floor 0.008 % of
    // pixels: 50 -> 1000 moves 0.022 % with SMRT and 0.030 % on the shipping single-tap path, with
    // shadow coverage identical to three decimals on both. The control that makes those numbers
    // mean something is ZRangeScale 3, where the range DOES bind: coverage falls to 53.632 % and
    // 3.197 % of pixels change, i.e. the tall caster's shadow is being cut off.
    inline float         g_clipmapZRangeScale = 1000.0f;
    inline float         g_clipmapZRangeScale_game = 1000.0f;
    inline const bool g_clipmapZRangeScale_knob = ::knob::Register(g_clipmapZRangeScale_game, g_clipmapZRangeScale, "vsm::g_clipmapZRangeScale");

    // A clipmap level's depth range as a MULTIPLE OF ITS SIDE: +-radius * ZRangeScale over a side of 4 radii.
    // Every NDC quantity that is really a WORLD distance has to be divided by this, or changing the
    // range silently rescales it. That is exactly what went wrong when ZRangeScale went 10 -> 50: a
    // hardcoded `6` (the old 5E + 1E) stayed behind in the depth-bias conversion, so the same NDC
    // bias became 4.3x more world distance and shadows visibly detached from their casters.
    inline float ClipmapRangeMultiple() { return g_clipmapZRangeScale * 0.5f; }
    inline constexpr float kClipmapRangeMultipleRef = 6.0f; // what the authored biases were tuned at

    // Step 24f: directional-clipmap NDC depth bias (against shadow acne). Tunable at the visual gate.
    // A level's NDC range is 6x its extent, so a constant NDC value is a constant bias in TEXELS
    // (ndc * 6 * 2048 -- 0.0001 = 1.23 texels) whose WORLD size doubles per level.
    // DEFAULT 0 (2026-08-21): the pool is D32_FLOAT now, so there is no quantization floor to
    // cover -- the per-tap receiver-plane bias plus the normal offset carry everything, which is
    // UE's configuration (they run no constant either). Verified at the 2.8-degree-sun banding
    // camera and the palm-contact camera; raise only if a new scene shows residual acne.
    // NOT zeroed by Step 4, and the measurement is the reason: with SMRT on this value is already
    // dead (VsmClipmapShadow returns from the march before it is even computed), but the SINGLE-TAP
    // arm still needs it -- zeroing it there moves shadow coverage 54.958 % -> 56.922 %, and that
    // 2-point gain is acne, not shadow. The plan's "set it to 0" assumed SMRT would be the only
    // path; while both ship, the constant belongs to the one that has no march to derive it from.
    inline float         g_clipmapDepthBias = 0.0002f;
    inline float         g_clipmapDepthBias_game = 0.0002f;
    inline const bool g_clipmapDepthBias_knob = ::knob::Register(g_clipmapDepthBias_game, g_clipmapDepthBias, "vsm::g_clipmapDepthBias");
    // Per-level shaping of the constant bias: bias(L) = max(g_clipmapDepthBias * decay^L, floor).
    // decay 1 = constant-in-texels (world size doubles per level -- raising the base then detaches
    // thin far shadows); 0.5 = a constant WORLD-size bias (the near value everywhere). The floor is
    // authored in TEXELS of the landed level. Both are inert at the 0-bias default; they shape the
    // constant if one is ever brought back.
    // What the single tap takes (the air, a tap on a forward surface; a march has its own tolerance): the number means so many TEXELS, as it
    // did when a level was 6 sides deep and 2048 texels across, and a texel is an eighth of that now. Left at the old texel it was 20 of
    // today's, 3 m on the coarse level the air reads: a closed room's air saw past its ceiling to the sun (2026-11-06: 17.8 of 255, SDSM 0.42).
    inline float ClipmapDepthBiasNdc();
    inline float         g_clipmapDepthBiasDecay = 1.0f;
    inline float         g_clipmapDepthBiasDecay_game = 1.0f;
    inline const bool g_clipmapDepthBiasDecay_knob = ::knob::Register(g_clipmapDepthBiasDecay_game, g_clipmapDepthBiasDecay, "vsm::g_clipmapDepthBiasDecay");
    inline float         g_clipmapDepthBiasFloorTexels = 0.0f;
    inline float         g_clipmapDepthBiasFloorTexels_game = 0.0f;
    inline const bool g_clipmapDepthBiasFloorTexels_knob = ::knob::Register(g_clipmapDepthBiasFloorTexels_game, g_clipmapDepthBiasFloorTexels, "vsm::g_clipmapDepthBiasFloorTexels");
    inline float ClipmapDepthBiasNdc()
    {
        return g_clipmapDepthBias * (kClipmapRangeMultipleRef / ClipmapRangeMultiple()) * (2048.0f / static_cast<float>(kClipmapVirtualRes));
    }
    // Step 24f / P16.16: directional-clipmap normal offset. UNITS ARE UNREAL'S, so the number here
    // is directly comparable to `r.Shadow.Virtual.NormalBias` (their default 0.5): the shader
    // divides by 1000 and multiplies by distance-to-camera * tan(hFov/2), i.e. it is referred to the
    // world size of a SCREEN PIXEL, not to the shadow texel. The old form was "texels * dist/1024",
    // which at its shipped 2.0 worked out 3.9x this and ignored the field of view entirely.
    inline float         g_clipmapNormalBias = 1.0f;
    inline float         g_clipmapNormalBias_game = 1.0f;
    inline const bool g_clipmapNormalBias_knob = ::knob::Register(g_clipmapNormalBias_game, g_clipmapNormalBias, "vsm::g_clipmapNormalBias");

    // ---- SMRT (shadow-map ray tracing), docs/vsm_smrt_plan.md -------------------------------
    // Marches a ray from the receiver toward the light through the clipmap instead of taking one
    // biased comparison. The march's own step size IS the tolerance, which is what lets the
    // constant depth bias above go to zero -- and with it the ceiling on the clipmap depth range.
    //
    // DORMANT BY DEFAULT (rayCount 0 = today's single-tap SampleCmp path, untouched). Step 1 of
    // the plan ships the machinery, not the behaviour: the single-tap path stays as both the
    // fallback and the A/B arm, exactly as csm.filterMode:0 did for the CSM tent kernels.
    // `--set=vsm.smrtRayCount:1` to turn it on.
    // MUST MATCH VSM_SMRT_MAX_RAYS / VSM_SMRT_MAX_SAMPLES_PER_RAY in shaders/vsm_smrt.hlsli. The
    // shader is bounded by its own literals and cannot be talked past these by any CB value -- that
    // is the actual safety. These exist so a setting is REJECTED at the knob instead of being
    // silently truncated on the GPU, which would make the knob lie about what it is doing.
    inline constexpr std::uint32_t kSmrtMaxRays = 16u;
    inline constexpr std::uint32_t kSmrtMaxSamplesPerRay = 32u;
    // UE's r.Shadow.Virtual.SMRT.RayCountDirectional at ShadowQuality 2 (High).
    inline std::uint32_t g_smrtRayCount = 8u;
    inline std::uint32_t g_smrtRayCount_game = 8u;
    inline const bool g_smrtRayCount_knob = ::knob::Register(g_smrtRayCount_game, g_smrtRayCount, "vsm::g_smrtRayCount");
    // UE's r.Shadow.Virtual.SMRT.SamplesPerRayDirectional at ShadowQuality 2 (High).
    inline std::uint32_t g_smrtSamplesPerRay = 4u;
    inline std::uint32_t g_smrtSamplesPerRay_game = 4u;
    inline const bool g_smrtSamplesPerRay_knob = ::knob::Register(g_smrtSamplesPerRay_game, g_smrtSamplesPerRay, "vsm::g_smrtSamplesPerRay");
    // The lamps' rays, UE's TraceLocalLight (vsm_smrt_local.hlsli), at ShadowQuality 2 (High): r.Shadow.Virtual.SMRT.RayCountLocal,
    // SamplesPerRayLocal. Rays 0 = the 3 x 3 PCF of one mip, the A/B. Steps are for a light with a source radius: without one a ray is one sample.
    inline std::uint32_t g_localSmrtRayCount = 4u;
    inline std::uint32_t g_localSmrtRayCount_game = 4u;
    inline const bool g_localSmrtRayCount_knob = ::knob::Register(g_localSmrtRayCount_game, g_localSmrtRayCount, "vsm::g_localSmrtRayCount");
    inline std::uint32_t g_localSmrtSamplesPerRay = 4u;
    inline std::uint32_t g_localSmrtSamplesPerRay_game = 4u;
    inline const bool g_localSmrtSamplesPerRay_knob = ::knob::Register(g_localSmrtSamplesPerRay_game, g_localSmrtSamplesPerRay, "vsm::g_localSmrtSamplesPerRay");
    // r.Shadow.Virtual.SMRT.TexelDitherScaleLocal, ExtrapolateMaxSlopeLocal, MaxSlopeBiasLocal, MaxRayAngleFromLight (radians): UE's defaults.
    inline float g_localSmrtTexelDitherScale = 2.0f;
    inline float g_localSmrtTexelDitherScale_game = 2.0f;
    inline const bool g_localSmrtTexelDitherScale_knob = ::knob::Register(g_localSmrtTexelDitherScale_game, g_localSmrtTexelDitherScale, "vsm::g_localSmrtTexelDitherScale");
    inline float g_localSmrtExtrapolateMaxSlope = 0.05f;
    inline float g_localSmrtExtrapolateMaxSlope_game = 0.05f;
    inline const bool g_localSmrtExtrapolateMaxSlope_knob = ::knob::Register(g_localSmrtExtrapolateMaxSlope_game, g_localSmrtExtrapolateMaxSlope, "vsm::g_localSmrtExtrapolateMaxSlope");
    inline float g_localSmrtMaxSlopeBias = 50.0f;
    inline float g_localSmrtMaxSlopeBias_game = 50.0f;
    inline const bool g_localSmrtMaxSlopeBias_knob = ::knob::Register(g_localSmrtMaxSlopeBias_game, g_localSmrtMaxSlopeBias, "vsm::g_localSmrtMaxSlopeBias");
    inline float g_localSmrtMaxRayAngle = 0.03f;
    inline float g_localSmrtMaxRayAngle_game = 0.03f;
    inline const bool g_localSmrtMaxRayAngle_knob = ::knob::Register(g_localSmrtMaxRayAngle_game, g_localSmrtMaxRayAngle, "vsm::g_localSmrtMaxRayAngle");
    // The light passes' CB, as vsm::LocalMipParams.
    inline DirectX::XMFLOAT4 LocalSmrtShape()
    {
        return DirectX::XMFLOAT4(g_localSmrtTexelDitherScale, g_localSmrtExtrapolateMaxSlope, g_localSmrtMaxSlopeBias,
                                 1.0f / std::tan(std::max(g_localSmrtMaxRayAngle, 1e-4f)));
    }
    // UE's r.Shadow.Virtual.SMRT.RayLengthScaleDirectional (their default 1.5), scaled by distance
    // to camera. Dimensionless, so it transfers from their centimetres unchanged. Their own
    // warning, and it is the knob that replaces the depth bias as the thing to tune: "Too high
    // values will cause shadows to detach from their contact points (unless more samples are
    // used). Too low values will greatly restrict how large penumbras can be."
    inline float         g_smrtRayLengthScale = 1.5f;
    inline float         g_smrtRayLengthScale_game = 1.5f;
    inline const bool g_smrtRayLengthScale_knob = ::knob::Register(g_smrtRayLengthScale_game, g_smrtRayLengthScale, "vsm::g_smrtRayLengthScale");
    // UE's r.Shadow.Virtual.SMRT.ExtrapolateMaxSlopeDirectional. THEIR DEFAULT 5.0 IS IN
    // CENTIMETRES -- this engine's world unit is the metre, so the same quantity is 0.05 here.
    // Copying the 5.0 would have been a hundredfold over-clamp, i.e. no clamp at all.
    //
    // What it does (step 2): once the march passes BEHIND an occluder it stops comparing against
    // the occluder's surface and starts extrapolating that surface along its own measured slope,
    // so a penumbra keeps widening past the silhouette instead of ending at it. The clamp is what
    // stops that extrapolation from leaking light behind a SECOND occluder. UE's own note: "Higher
    // values allow softer penumbra edges but can introduce light leaks behind second occluders.
    // Setting to 0 will disable slope extrapolation."
    //
    // 0 is still a valid setting and is exactly their SMRT_EXTRAPOLATE_SLOPE=0 path -- with the
    // clamp at 0 the extrapolated depth collapses to the last recorded one.
    inline float         g_smrtExtrapolateMaxSlope = 0.05f;
    inline float         g_smrtExtrapolateMaxSlope_game = 0.05f;
    inline const bool g_smrtExtrapolateMaxSlope_knob = ::knob::Register(g_smrtExtrapolateMaxSlope_game, g_smrtExtrapolateMaxSlope, "vsm::g_smrtExtrapolateMaxSlope");
    // Step 3 -- the light's angular SIZE, which is what a penumbra is made of. UE's directional
    // default SourceAngle is 0.5357 degrees (the real sun's disc); the shader wants sin of the
    // RADIUS, so half of it. With 0 here every ray collapses onto the light axis and rayCount is
    // pure cost -- which is exactly the state Steps 1 and 2 shipped in.
    inline float         g_smrtSourceAngleDeg = 0.5357f;
    inline float         g_smrtSourceAngleDeg_game = 0.5357f;
    inline const bool g_smrtSourceAngleDeg_knob = ::knob::Register(g_smrtSourceAngleDeg_game, g_smrtSourceAngleDeg, "vsm::g_smrtSourceAngleDeg");
    // r.Shadow.Virtual.SMRT.TexelDitherScaleDirectional (UE default 2.0), in texels.
    inline float         g_smrtTexelDitherScale = 2.0f;
    inline float         g_smrtTexelDitherScale_game = 2.0f;
    inline const bool g_smrtTexelDitherScale_knob = ::knob::Register(g_smrtTexelDitherScale_game, g_smrtTexelDitherScale, "vsm::g_smrtTexelDitherScale");
    // TEMPORAL DITHER. Rotates the whole per-pixel sample set once per frame, the way UE feed
    // View.StateFrameIndex into their blue-noise lookup. On its own it makes a still frame NOISIER;
    // it pays off through the temporal pass, which sees a different set each frame and averages
    // them. Default ON because this engine ships with DLSS on -- turn it off to judge a single
    // frame, or when running with --dlss=off.
    inline bool          g_smrtTemporalDither = true;
    inline bool          g_smrtTemporalDither_game = true;
    inline const bool g_smrtTemporalDither_knob = ::knob::Register(g_smrtTemporalDither_game, g_smrtTemporalDither, "vsm::g_smrtTemporalDither");
    // r.Shadow.Virtual.SMRT.AdaptiveRayCount (UE default 1): after this many rays, a wave whose
    // lanes ALL agree stops early. Fully lit and fully umbral regions are most of the screen and
    // need one or two rays; only penumbrae need the full count. 0 disables it.
    inline std::uint32_t g_smrtAdaptiveRayCount = 1u;
    inline std::uint32_t g_smrtAdaptiveRayCount_game = 1u;
    inline const bool g_smrtAdaptiveRayCount_knob = ::knob::Register(g_smrtAdaptiveRayCount_game, g_smrtAdaptiveRayCount, "vsm::g_smrtAdaptiveRayCount");

    // SCREEN-SPACE RAY (r.Shadow.Virtual.ScreenRayLength, UE default 0.015). A short march through
    // the CAMERA depth buffer away from the receiver, whose result becomes the SMRT ray's start
    // offset. UE call it "smart shadow bias": it buys contact detail below the shadow map's texel
    // scale AND skips the near band where every bias argument lives.
    //
    // The value is a MULTIPLE OF VIEW DEPTH, not a distance -- so it is dimensionless and their
    // 0.015 transfers from centimetres unchanged. 0 disables the trace.
    // DEFAULT 0 -- OFF, against UE's 0.015, and the measurement is why.
    //
    // Its job is to skip the ambiguous band next to the receiver so the SMRT ray does not start
    // inside its own surface. UE need that because they run with no constant depth bias at all.
    // WE DO NOT HAVE THAT PROBLEM: SMRT here already measures 0.044 % acne with the constant bias
    // not applied, so there is nothing for the trace to rescue.
    //
    // And it is not free of consequence. Starting the ray further out moves shadow coverage
    // MONOTONICALLY DOWN -- 54.948 % (off) -> 54.902 % (0.015) -> 54.795 % (0.05) -- which is the
    // peter-panning direction: shadows lifting off their contact points. That is precisely what
    // contact shadows (render::contact) exist to tighten, so paying four depth samples to work
    // against them is a bad trade here.
    //
    // Kept, not deleted: the code is a faithful transcription and a scene with real acne would
    // want it. Turn it on with `--set=vsm.smrtScreenRayLength:0.015`.
    inline float         g_smrtScreenRayLength = 0.0f;
    inline float         g_smrtScreenRayLength_game = 0.0f;
    inline const bool g_smrtScreenRayLength_knob = ::knob::Register(g_smrtScreenRayLength_game, g_smrtScreenRayLength, "vsm::g_smrtScreenRayLength");
    inline std::uint32_t g_smrtScreenRaySamples = 4u; // UE's SCREEN_RAY_SAMPLES
    inline std::uint32_t g_smrtScreenRaySamples_game = 4u;
    inline const bool g_smrtScreenRaySamples_knob = ::knob::Register(g_smrtScreenRaySamples_game, g_smrtScreenRaySamples, "vsm::g_smrtScreenRaySamples");
    // Local-light (spot + point) VSM shadow bias, in units of one shadow texel at the receiver
    // (auto-sized per-pixel from the light's cone width, distance and mip level in the shaders).
    // Lateral = surface-normal offset (~1 texel keeps Peter-panning to a texel); depth push =
    // along-the-light-ray, slope-scaled, so grazing acne clears without moving flat lit ground.
    // Live-tunable in the Developer window's VSM section (fed to the spot/point CBs each frame).
    // Plan S10b: lateral 1.5 = the 3x3 PCF's reach (one texel per tap plus the bilinear compare's half) -- plan S9's rule
    // that the push must cover the filter. Measured with the texel bias on (10 ring spots at night, against the atlas):
    // pixels darker than the atlas by >= 3 % -- 12.6 % with the old bias, 0.51 % at 1.0, 0.07 % at 1.5, 0.04 at 2.0;
    // the shadows' feet do not move (pixels lighter than the atlas stay 1.72 -> 1.75 %).
    inline float         g_localLateralTexels   = 1.5f;
    inline float         g_localLateralTexels_game   = 1.5f;
    inline const bool g_localLateralTexels_knob = ::knob::Register(g_localLateralTexels_game, g_localLateralTexels, "vsm::g_localLateralTexels");
    inline float         g_localDepthPushTexels = 0.5f;
    inline float         g_localDepthPushTexels_game = 0.5f;
    inline const bool g_localDepthPushTexels_knob = ::knob::Register(g_localDepthPushTexels_game, g_localDepthPushTexels, "vsm::g_localDepthPushTexels");
    // Local-light plan S10b: the texel is that of the mip the sampler actually READS (a page that fell back to a coarser
    // level has bigger texels -- sized for the requested one, the whole page went to acne: hatched quads with bright
    // seams), and the push is along the GEOMETRIC normal rebuilt from depth (a normal map's ripple left a ripple of acne
    // at any push -- plan S9). 0 = the old bias (requested level, shading normal). `--set vsm.localTexelBias:0|1`,
    // `vsm.localLateralTexels`, `vsm.localDepthPushTexels`.
    inline bool          g_localTexelBias = true;
    inline bool          g_localTexelBias_game = true;
    inline const bool g_localTexelBias_knob = ::knob::Register(g_localTexelBias_game, g_localTexelBias, "vsm::g_localTexelBias");
    inline std::uint32_t g_lruThreshold = kLruFrameThreshold;
    inline std::uint32_t g_lruThreshold_game = kLruFrameThreshold;
    inline const bool g_lruThreshold_knob = ::knob::Register(g_lruThreshold_game, g_lruThreshold, "vsm::g_lruThreshold");
    // A page nobody requested for this many frames that the last render still found dirty goes at the next allocation
    // instead of being redrawn again (vsm_page_alloc_freelist_cs.hlsl). The setup redraws every dirty RESIDENT page --
    // the sub-sampled request misses pages pixels still read -- so with a 1000-frame page age a view the camera left
    // kept being redrawn under wind: VsmPageRender 1.8 -> 3.0 ms on wind_test. 16 = the old page age, the window the
    // sub-sampling needs. 0 = off. `--set vsm.redrawUnrequestedFrames`.
    inline std::uint32_t g_redrawUnrequestedFrames = 16;
    inline std::uint32_t g_redrawUnrequestedFrames_game = 16;
    inline const bool g_redrawUnrequestedFrames_knob = ::knob::Register(g_redrawUnrequestedFrames_game, g_redrawUnrequestedFrames, "vsm::g_redrawUnrequestedFrames");

    // Render only the pages a kFrameCount-old physOwner snapshot says are resident (skips the ~free
    // pool pages → far fewer CPU draw calls). DEFAULT ON: the CPU saving is worth the artifact here.
    // That artifact is the snapshot latency — a page that just became resident is skipped for
    // ~kFrameCount frames and, with the pool cleared each frame, reads as UNSHADOWED, so shadows
    // blink at the edges whenever the resident set changes (camera motion / light churn). OFF =
    // iterate the whole pool every frame (correct, ~4x the render CPU, all of it on a graph worker).
    // g_pageDrawSingle below removes the same artifact WITHOUT paying that CPU: one draw over every
    // page has nothing to skip, so this flag simply stops applying (it still governs the loop path).
    inline bool g_residentIterOnly = true;
    inline bool g_residentIterOnly_game = true;
    inline const bool g_residentIterOnly_knob = ::knob::Register(g_residentIterOnly_game, g_residentIterOnly, "vsm::g_residentIterOnly");

    // Single-draw page render: ONE ExecuteIndirect over all (page, group) args instead of the
    // kPoolPageCount-iteration CPU loop (per-page viewport -> VS clip-space remap + SV_ClipDistance
    // page borders). Requires the mega buffer (geometry bound once). Default ON; OFF restores the
    // per-page loop for A/B and for per-page inspection in PIX.
    inline bool g_pageDrawSingle = true;
    inline bool g_pageDrawSingle_game = true;
    inline const bool g_pageDrawSingle_knob = ::knob::Register(g_pageDrawSingle_game, g_pageDrawSingle, "vsm::g_pageDrawSingle");

    // Compacted draw args (single-draw only): the setup CS appends ONLY non-empty (page, group)
    // records via an atomic and the draw reads that counter as ExecuteIndirect's count buffer,
    // instead of walking all kPoolPageCount*groups fixed-layout records. Requires the page id in the
    // instance stream (record order stops mattering), which is why it cannot precede the flip.
    // DEFAULT OFF — measured a small net LOSS on this scene (2026-08-01, interleaved A/B/A/B on
    // matched clocks, ~20.4k frames each): Pass_VsmPageRender GPU 0.401/0.412 ms without vs
    // 0.425/0.422 with, i.e. ~+0.017 ms (~4% of the pass); CPU identical (0.067 both). The reason is
    // that the thing it removes was already free — walking 6144 zero-instance records costs nothing
    // (see g_residentIterOnly's ~2% measurement) — while the atomic it adds lands in the setup CS,
    // the pass's most expensive sub-scope. Kept because the record count is pages x mesh-groups: a
    // group-heavy scene (64 groups = 65k records) is where the walk could start to matter. Re-measure
    // there before turning it on; do not enable it on faith.
    //
    // RE-MEASURED 2026-08-24 at 66 GROUPS (wind_test, island chunked 7x7 = 67.6k records) — the
    // scene the note above asked for, and the verdict INVERTS: `Pass_VsmPageRender` 0.794/0.809 OFF
    // vs 0.757/0.756 ON (-0.046 ms), `VsmPageRender.Setup` 0.050 -> 0.022 (-56%), `Pass_Compose`
    // flat at 0.029. Interleaved x2 on matched clocks.
    //
    // Why it flipped, and it is not just the walk: the `continue` for an empty group now skips the
    // group's GroupLodOverride + GroupLodMega SRV loads too (they moved out of the CB when the group
    // cap was removed). So compaction skips the loop BODY, not just a 20-byte store, and most of
    // what it recovers is that transport cost.
    //
    // DEFAULT FLIPPED TO ON 2026-08-24, after the light-scene re-measure the note above demanded.
    // demo.json (6 groups, 9 spots + 8 points): 0.367/0.360 OFF vs 0.360/0.358 ON — the 2026-08-01
    // loss is GONE. It went away because the setup CS now splits its per-group loop across the 8
    // thread lanes it used to throw away, so the atomic this adds no longer lands in a serial loop.
    // Neutral on a light scene, -0.057 ms on a group-heavy one: ON is the right default at both ends.
    // Boot flags: --vsm-page-nocompact forces it off (the A/B control), --vsm-page-compact on.
    inline bool g_pageDrawCompact = true;
    inline bool g_pageDrawCompact_game = true;
    inline const bool g_pageDrawCompact_knob = ::knob::Register(g_pageDrawCompact_game, g_pageDrawCompact, "vsm::g_pageDrawCompact");

    // S5: scatter LOCAL (spot/point) views too, instead of leaving them to the setup CS's
    // brute-force per-page cull. ON removes the last mesh-group cap (that cull's two per-thread
    // tables are the only thing still sized by kMaxMeshGroups) and makes the per-page cost stop
    // scaling with the caster count. OFF restores the brute-force path.
    //
    // Kept as a live toggle because the two paths must be A/B-able IN ONE BINARY: local-light
    // shadow correctness is judged by comparing them, and demo.json — the only level with local
    // lights — has a screenshot noise floor of |mean| 1.07, so a cross-build comparison there
    // cannot resolve a real difference from run-to-run drift.
    // A/B lever for the per-instance caster LOD (the caster==receiver contract): 1 = bucket every
// FLOOR caster by its own receiver LOD (correct; the default), 0 = the old per-view LOD for
// every instance of a group (reproduces the pre-contract record layout inside one binary, for
// cost attribution). Chunk EXACT is unaffected. --set=vsm.perInstanceCasterLod
inline bool g_perInstanceCasterLod = true;
inline bool g_perInstanceCasterLod_game = true;
inline const bool g_perInstanceCasterLod_knob = ::knob::Register(g_perInstanceCasterLod_game, g_perInstanceCasterLod, "vsm::g_perInstanceCasterLod");
inline bool g_scatterLocalViews = true;
inline bool g_scatterLocalViews_game = true;
inline const bool g_scatterLocalViews_knob = ::knob::Register(g_scatterLocalViews_game, g_scatterLocalViews, "vsm::g_scatterLocalViews");

    // Occlusion plan S5b.2: light-space two-pass HZB occlusion of the clipmap pages (Unreal's
    // r.Shadow.Virtual.NonNanite.UseHZB). A (caster, page) pair that last frame's pool pyramid
    // hid is deferred; pass A draws the rest; the pyramid is rebuilt from the pages pass A drew;
    // the deferred pairs are retested against it and pass B draws the survivors into the same
    // pages. Zero latency and no holes by construction. Needs the scatter and the single-draw
    // page render. `--set=vsm.hzbCull:0|1` is the A/B.
    // DEFAULT OFF BY MEASUREMENT (2026-09-04, Release, one binary): on the wall level under a
    // camera drift (728 pairs hidden from the sun per frame) Pass_VsmPageRender is 0.586 vs
    // 0.594 ms -- the raster it saves pays exactly for the pyramid (0.034), the retest (0.028)
    // and the scatter's prev test (+0.03); in the palm grove with wind (19 pairs hidden) it is
    // pure cost, 0.19 -> 0.31 ms, +0.11 ms on a 2.0 ms frame. Same verdict as the S5b.1 cascade
    // cull: the mechanism is correct (parity at the floor, GBV CLEAN) and waits for content whose
    // hidden casters are expensive -- a town, walls with interiors -- not palms under a high sun.
    inline bool g_hzbCull = false;
    inline bool g_hzbCull_game = false;
    inline const bool g_hzbCull_knob = ::knob::Register(g_hzbCull_game, g_hzbCull, "vsm::g_hzbCull");

    // Page cache (Rung 1): skip re-rendering pages whose content didn't change (cached depth kept;
    // only new / dynamic-caster-overlapping / forced pages re-render). DEFAULT OFF: measured a net
    // loss on the current scene — VsmPageRender is dominated by the per-page CULL (which caching
    // can't skip), the teapots are dynamic (uncacheable), and the gated depth-clear is slower than a
    // hardware full-pool clear on spike frames (max regressed). ON draws only dirty pages + uses the
    // gated clear; keep for a future coarse-skip (skip the cull for pages far from any mover).
    inline bool g_pageCaching = true;
    inline bool g_pageCaching_game = true;
    inline const bool g_pageCaching_knob = ::knob::Register(g_pageCaching_game, g_pageCaching, "vsm::g_pageCaching");
// Wind page-cache range (Unreal's per-level WPO disable): the clipmap levels the pixels within this many metres of the camera
// ask for animate wind (and re-render every frame while it blows); the levels past them render their casters RIGID and can
// cache. Locals always animate. Only matters with g_pageCaching on -- without caching every page redraws anyway.
// --set=vsm.windRange; 0 = nothing sways.
inline float g_windRange = 64.0f;
inline float g_windRange_game = 64.0f;
inline const bool g_windRange_knob = ::knob::Register(g_windRange_game, g_windRange, "vsm::g_windRange");
// A level number means a distance only through the resolution's bias: this frame's first rigid level.
inline std::uint32_t ClipmapWindLevels()
{
    if (g_windRange <= 0.0f) { return 0u; }
    const int level = static_cast<int>(std::floor(std::log2(g_windRange * 100.0f) + g_clipmapFrameBias)) - g_clipmapFirstLevel + 1;
    return static_cast<std::uint32_t>(std::clamp(level, 0, static_cast<int>(kNumClipmapLevels)));
}
// Of the wind's levels, redraw only the pages a swaying caster lies on and sways in (the scatter's marks, UE's per-instance
// WPO invalidation; a vertex's sway fades to 0 at g_windRange from the camera), and none while the wind holds still. A page
// with nothing swaying draws the same depth whatever the wind does. --set=vsm.windPageMarks; 0 = every page in those levels
// every frame, as before (the A/B).
inline bool g_windPageMarks = true;
inline bool g_windPageMarks_game = true;
inline const bool g_windPageMarks_knob = ::knob::Register(g_windPageMarks_game, g_windPageMarks, "vsm::g_windPageMarks");
// The wind's levels in time slices: a clipmap level takes the wind's pose (its clock, gusts and the camera the sway fades
// round) only once the fastest swaying vertex could have moved this many of the level's texels since it last took it
// (GpuScene::WindSpeedBound, WindOffsetBound for the fade's camera), and redraws its swaying pages only then. A near
// level whose texel the sway crosses every frame takes it every frame; a level of 8 cm texels, a few times a second. What a
// page shows lags the tree by at most that many of its own texels. 0 = every level every frame. --set=vsm.windSliceTexels
inline float g_windSliceTexels = 2.0f;
inline float g_windSliceTexels_game = 2.0f;
inline const bool g_windSliceTexels_knob = ::knob::Register(g_windSliceTexels_game, g_windSliceTexels, "vsm::g_windSliceTexels");

    // Periodically log the VSM page stats to DBWIN ("[VSM] request ... | resident=..."). DEFAULT OFF
    // — it spams a captured stress/dev run. The on-screen dev-window "VSM" tab always shows the live
    // stats; flip this on only when you want them in the debug output too.
    inline bool g_logPageStats = false;
    inline bool g_logPageStats_game = false;
    inline const bool g_logPageStats_knob = ::knob::Register(g_logPageStats_game, g_logPageStats, "vsm::g_logPageStats");
}
