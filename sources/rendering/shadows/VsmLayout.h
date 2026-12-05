#pragma once

// Architecture plan R20.1a: VSM's page layout and GPU records, out of VirtualShadowMap.h verbatim (the knobs that tune
// it are VsmSettings.h's). Everything here is compile-time or a record the shaders mirror.

#include <array>
#include <cstdint>
#include <DirectXMath.h>

#include "core/math/Math.h"
#include "rendering/core/RenderConstants.h"
#include "shaders/shared/capacities.h" // TC_VSM_MAX_SETUP_GROUPS

// Rung 2 (VSM-lite) addressing constants. A virtual shadow map is a conceptually huge
// (kVirtualRes²) shadow surface split into kPageSize² pages; only the pages on-screen pixels
// need are made resident in a shared physical page pool. The page table maps a virtual page
// (per view/light-level) to a physical page in the pool.
namespace vsm
{
    inline constexpr std::uint32_t kPageSize = 128;                                  // texels per page edge

    // P16.16 -- the plane transform the receiver-plane depth bias needs, built the way Unreal build
    // `CalcTranslatedWorldToShadowUVNormalMatrix` (VirtualShadowMapArray.cpp:554): take
    // world -> shadow UVZ and return its TRANSPOSE INVERSE, which is how a plane transforms.
    //
    // ONE matrix serves every clipmap level. The shader only uses the ratio
    // `-planeUV.xy / planeUV.z`, and for our levels the UV scale goes as 1/side while the depth
    // scale goes as 1/(500*side), so the side cancels out of the ratio, as long as every level's depth range stays
    // proportional to its radius, which is what `Scene::UpdateClipmap` builds (UE's, +-ZRangeScale radii).
    inline Math::mat4 CalcClipmapUvNormalMatrix(const Math::mat4& viewProj)
    {
        // Row-vector convention, matching the shaders: [x y z 1] * M. UE's ScaleAndBias is the same
        // half-scale with a flipped V.
        Math::mat4 uvScaleBias = Math::mat4::Identity();
        uvScaleBias.m._11 = 0.5f;
        uvScaleBias.m._22 = -0.5f;
        uvScaleBias.m._41 = 0.5f;  // row-vector translation
        uvScaleBias.m._42 = 0.5f;
        return Math::mat4::Inverse(Math::mat4::Transpose(viewProj * uvScaleBias));
    }

    // A LOCAL view (a spot, a point face) is UE's: 16384 texels at mip 0 (VSM_VIRTUAL_MAX_RESOLUTION_XY), and the mip a pixel asks for is
    // its footprint, one texel to a pixel: the size only says how near a lamp that stops being able to hold.
    inline constexpr std::uint32_t kVirtualRes = 16384;                              // finest-level virtual res per local view
    inline constexpr std::uint32_t kVirtualPagesL0Axis = kVirtualRes / kPageSize;    // 128 (level-0 pages per axis)

    // Mip pyramid: level L has (kVirtualRes>>L)/kPageSize pages per axis, down to 1×1. Each pixel
    // marks exactly ONE page, at the level whose shadow-texel density ≈ its screen-pixel density,
    // so far receivers request coarse (few) pages instead of finest-level ones — the 57k→pool fix.
    inline constexpr std::uint32_t kNumMipLevels = 8;                                // 128 .. 1 pages across (UE's VSM_MAX_MIP_LEVELS)
    inline constexpr std::uint32_t kMaxMipLevel = kNumMipLevels - 1;                 // 7
    // vsm_addressing.hlsli VSM_DISTANCE_MARK_SHIFT: the camera-distance law (vsm.localMipFromPixel 0, the A/B) was written for mip 0 = 2048.
    inline constexpr std::uint32_t kDistanceMarkShift = 3u;

    inline constexpr std::uint32_t LevelPagesPerAxis(std::uint32_t level) { return kVirtualPagesL0Axis >> level; }
    inline constexpr std::uint32_t LevelPageCount(std::uint32_t level) { return LevelPagesPerAxis(level) * LevelPagesPerAxis(level); }
    // Prefix sum of level page counts within a view: LevelPageOffset(L) = pages of levels 0..L-1.
    inline constexpr std::uint32_t LevelPageOffset(std::uint32_t level)
    {
        std::uint32_t sum = 0;
        for (std::uint32_t l = 0; l < level; ++l) { sum += LevelPageCount(l); }
        return sum;
    }
    inline constexpr std::uint32_t kPagesPerView = LevelPageOffset(kNumMipLevels);   // 21845 = 128^2 + 64^2 + ... + 1

    // A clipmap LEVEL is UE's: 16384 texels (VSM_VIRTUAL_MAX_RESOLUTION_XY), 128 x 128 pages, no mips -- the level is the LOD.
    inline constexpr std::uint32_t kClipmapVirtualRes = 16384;
    inline constexpr std::uint32_t kClipmapPagesAxis = kClipmapVirtualRes / kPageSize; // 128
    inline constexpr std::uint32_t kClipmapPages = kClipmapPagesAxis * kClipmapPagesAxis; // 16384

    // The pool: UE's at r.Shadow.Virtual.MaxPhysicalPages 2048 (ShadowQuality 2, High), its rows as wide as a texture goes
    // (VirtualShadowMapArray.cpp:1006-1044). 134 MB at D32.
    inline constexpr std::uint32_t kPoolPagesX = 128;
    inline constexpr std::uint32_t kPoolPagesY = 16;
    inline constexpr std::uint32_t kPoolPageCount = kPoolPagesX * kPoolPagesY;       // 2048
    inline constexpr std::uint32_t kPoolTexelsX = kPoolPagesX * kPageSize;           // 16384
    inline constexpr std::uint32_t kPoolTexelsY = kPoolPagesY * kPageSize;           // 2048
    // The allocation's counters (vsm_page_alloc_common.hlsli VSM_CNT_*: free, needs, fail, resident, coarse fail, coarse
    // listed, coarse pop), the buffer and its readbacks rounded up to 8 words.
    inline constexpr std::uint32_t kAllocCounterWords = 8;
    inline constexpr std::uint32_t kAllocCounterCoarseFail = 4; // VSM_CNT_COARSE_FAIL

    // Single-draw page render: the per-instance visible-list entry carries the physical page index in
    // its high bits so ONE ExecuteIndirect can serve every page (the VS reads that page's projection
    // from pageProj_ instead of a per-page root CBV). Low kPageIdShift bits = caster slot id, high
    // bits = page. MUST match `kPageIdShift` in shadow_indirect_csm.hlsl's VSM_PAGE permutation, and
    // the setup/scatter CBs pass it as gPageIdShift (0 = "don't pack", the per-page loop path).
    inline constexpr std::uint32_t kPageIdShift = 21u; // 2M casters, 2048 pages
    static_assert(kPoolPageCount <= (1u << (32u - kPageIdShift)), "page id must fit above kPageIdShift");

    // Step 19b: LOCAL lights only — spots + point-light cube faces, NO CSM cascades (directional
    // stays on Pass_CSM until Step 24): the cull layout (render::MaxShadowViews) minus its 4 cascades.
    // Local-light plan S10a: ONE source -- the cull layout's counts (RenderConstants.h); the shaders get the same numbers
    // as defines at compile time (Material.cpp EngineShaderDefines: TC_SHADOW_CASCADE_VIEWS, TC_VSM_PREFIX_SPOTS,
    // TC_VSM_CLIPMAP_FIRST, TC_VSM_CLIPMAP_LEVELS, TC_SHADOW_VIEW_CEILING), never as literals of their own.
    inline constexpr std::uint32_t kNumCascades = render::kShadowViewCascades;      // == SceneFrameData::kCascades
    // Plan S10b: VSM's views ARE the cull layout minus its cascades -- [8 spots | 24 point faces | clipmap | the other
    // spots | the other faces] -- so every VSM view's cull slot is view + kNumCascades (the setup's rung0View) and VSM
    // shadows every spot / point the atlas modes do. The view of a light is SpotView / PointFaceView, never a count.
    inline constexpr std::uint32_t kClipmapFirstView = render::kShadowViewVsmSpots + 6u * render::kShadowViewVsmPoints; // 32
    // Plan S9e: as many local views as the shadow capacity holds (render::ShadowSpotCapacity / ShadowPointCapacity, which
    // grow at Scene::ReconcileShadowMode's GPU-idle point and re-create VSM with them) -- 128 at the initial 32 / 16.
    inline std::uint32_t MaxLocalVirtualViews() { return render::ShadowSpotCapacity() + 6u * render::ShadowPointCapacity(); }

    // Step 24d/24e: directional clipmap — N nested camera-centered ortho levels, appended as VSM
    // views AFTER the 32 local ones (each a view of kClipmapPages pages). Step 24e adds them to
    // the Rung-0 cull too, so the cull layout is [4 cascade | 32 local | N clipmap] and the setup's
    // rung0View = view + kNumCascades maps a clipmap VSM view straight to its cull slot. Hence
    // render::MaxShadowViews() == kNumCascades + MaxVirtualViews().
    // UE's levels 6..22: level L must cover a radius of 2^(L+1) cm and is 4 radii across, so the first is 5.12 m and the last
    // 167 km. Which level a pixel asks for is its distance (vsm_page_request_cs.hlsl), so a level's pages stay few.
    inline constexpr std::uint32_t kNumClipmapLevels = render::kShadowViewClipmapLevels; // 17

    // The square each clipmap level covers in the FIXED light frame Scene::UpdateClipmap snaps
    // every level in (its `right` / `trueUp` axes are shared by all levels, which is the whole
    // reason a level-to-level page mapping is 2D arithmetic instead of a matrix inverse).
    // Consumed by the LOD fallback chain, shaders/vsm_page_propagate_cs.hlsl -- MIRRORS its
    // `gLevelXform`, so the layout is float4 per level.
    struct ClipmapLevelSquare
    {
        float centreX = 0.0f;   // world centre projected on the light frame's right axis
        float centreY = 0.0f;   // ... and on its up axis
        float extent  = 0.0f;   // full edge length; 0 marks a level with no valid sun
        float _pad    = 0.0f;
    };
    struct ClipmapSquares
    {
        std::uint32_t count = 0;
        std::array<ClipmapLevelSquare, kNumClipmapLevels> level{};
        // A level's centre in whole radii along the light frame's axes: what moved since last frame moves its pages (PlanClipmapPan).
        std::array<std::int32_t, kNumClipmapLevels> snapX{};
        std::array<std::int32_t, kNumClipmapLevels> snapY{};
    };
    // Plan S9e: every VSM view at the current capacity (138 at 32 / 16); VirtualShadowMap sizes its page table, request
    // bits and per-view records by it at EnsureResources and keeps that count (ViewCount) until it is re-created.
    inline std::uint32_t MaxVirtualViews() { return MaxLocalVirtualViews() + kNumClipmapLevels; }
    // The literal every shader loop over views is bounded by (VSM_VIEW_CEILING, vsm_addressing.hlsli).
    inline constexpr std::uint32_t kVirtualViewCeiling = render::kShadowViewCeiling - kNumCascades;
    // Plan S10b: the views of a spot slot, a point face (slot * 6 + face), a clipmap level; the i-th local view.
    inline std::uint32_t SpotView(std::uint32_t slot) { return render::ShadowViewSpotSlot(slot) - kNumCascades; }
    inline std::uint32_t PointFaceView(std::uint32_t face) { return render::ShadowViewPointFaceSlot(face) - kNumCascades; }
    constexpr std::uint32_t ClipmapView(std::uint32_t level) { return kClipmapFirstView + level; }
    constexpr bool IsClipmapView(std::uint32_t view) { return view >= kClipmapFirstView && view < kClipmapFirstView + kNumClipmapLevels; }
    constexpr std::uint32_t LocalView(std::uint32_t i) { return i < kClipmapFirstView ? i : i + kNumClipmapLevels; }
    static_assert(ClipmapView(0u) + kNumCascades == render::ShadowViewClipmapSlot(0u) &&
                  LocalView(kClipmapFirstView) == ClipmapView(kNumClipmapLevels),
                  "VSM view = cull slot - cascades: [prefix spots | prefix faces | clipmap | more spots | more faces]");
    // The views a frame's walks visit (render::ActiveShadowSlots minus the cascades): [0, lowEnd) -- the prefix, the
    // clipmap, the extra spots in use -- and [highBegin, highEnd) -- the extra point faces in use. The scatter's local
    // targets, the page bounds and the debug sample go by it; the extra spot views between hold no light this frame.
    // All zero = not given (the shaders then walk every view the page table holds).
    struct ActiveViews
    {
        std::uint32_t lowEnd = 0, highBegin = 0, highEnd = 0;
        std::uint32_t Count() const { return lowEnd + (highEnd - highBegin); }
        std::uint32_t Gap() const { return highBegin - lowEnd; }
        // The scatter's local targets: the local views of [0, lowEnd) (LocalView order), then the faces.
        std::uint32_t LocalCount() const { return Count() > kNumClipmapLevels ? Count() - kNumClipmapLevels : 0u; }
        std::uint32_t LocalGapAt() const { return lowEnd > kClipmapFirstView + kNumClipmapLevels ? lowEnd - kNumClipmapLevels : kClipmapFirstView; }
    };
    inline ActiveViews ActiveViewsOf(const render::ActiveShadowSlots& s)
    {
        return { s.lowEnd - kNumCascades, s.highBegin - kNumCascades, s.highEnd - kNumCascades };
    }
    // The page table: [prefix local views | clipmap levels | the other local views], so a view's first entry is arithmetic.
    // vsm_addressing.hlsli VsmViewBase / VsmViewOfPage mirror these.
    constexpr std::uint32_t ViewBase(std::uint32_t view)
    {
        return view < kClipmapFirstView ? view * kPagesPerView
             : view < kClipmapFirstView + kNumClipmapLevels ? kClipmapFirstView * kPagesPerView + (view - kClipmapFirstView) * kClipmapPages
             : kClipmapFirstView * kPagesPerView + kNumClipmapLevels * kClipmapPages + (view - kClipmapFirstView - kNumClipmapLevels) * kPagesPerView;
    }
    constexpr std::uint32_t ViewOfPage(std::uint32_t page)
    {
        const std::uint32_t clipmapBase = kClipmapFirstView * kPagesPerView;
        const std::uint32_t extraBase = clipmapBase + kNumClipmapLevels * kClipmapPages;
        return page < clipmapBase ? page / kPagesPerView
             : page < extraBase ? kClipmapFirstView + (page - clipmapBase) / kClipmapPages
             : kClipmapFirstView + kNumClipmapLevels + (page - extraBase) / kPagesPerView;
    }
    // The page table / request bits of `views` views (3.07 M entries, 12 MB, at the initial capacity; 17.8 M, 71 MB, at 128 + 32 shadowed lights).
    constexpr std::uint32_t PageTableEntries(std::uint32_t views)
    {
        return views > kNumClipmapLevels ? (views - kNumClipmapLevels) * kPagesPerView + kNumClipmapLevels * kClipmapPages : 0u;
    }
    constexpr std::uint32_t RequestWords(std::uint32_t views) { return (PageTableEntries(views) + 31u) / 32u; }
    // A bit per word of the bitfields (vsm_page_request_cs.hlsl MarkBit): what the walks and the next frame's clear go by.
    constexpr std::uint32_t RequestSummaryWords(std::uint32_t views) { return (RequestWords(views) + 31u) / 32u; }
    // A two-dimensional dispatch's row, for what is longer than 65535 groups of 64 reach (the page table's and the request's first clear;
    // vsm_addressing.hlsli VSM_CLEAR_ROW_THREADS).
    inline constexpr std::uint32_t kClearRowGroups = 4096u;
    static_assert(kClearRowGroups * 64u == 262144u, "vsm_addressing.hlsli VSM_CLEAR_ROW_THREADS");
    // Where each view has pages (vsm_page_bounds_cs.hlsl): four words per (view, mip), one entry more per view for its page count.
    inline constexpr std::uint32_t kBoundsEntriesPerView = kNumMipLevels + 1u;
    constexpr std::uint32_t LevelBoundsWords(std::uint32_t views) { return views * kBoundsEntriesPerView * 4u; }
    // The water's caster mask behind the bitfield (vsm_water_mask_cs.hlsl): one bit per (clipmap level, 16th of its side). 8 words a level: the
    // shaders' literal. The margin (m, round every box) is the wave's: the marks take the plane, the water samples the displaced surface.
    inline constexpr std::uint32_t kWaterMaskAxis = 16u;
    inline constexpr std::uint32_t kWaterMaskWordsPerLevel = kWaterMaskAxis * kWaterMaskAxis / 32u;
    static_assert(kWaterMaskWordsPerLevel == 8u, "vsm_water_mask_cs.hlsl and vsm_page_request_cs.hlsl index 8 words a level");
    inline constexpr std::uint32_t kWaterMaskWords = kNumClipmapLevels * kWaterMaskWordsPerLevel;
    inline constexpr float kWaterMaskMargin = 2.0f;

    // Caster MESH-GROUPS the GPU-driven shadow path can address at once, across the whole level: one
    // per (mesh, submesh), so submesh splits — material slots, and terrain chunking's spatial tiles —
    // all spend from this one budget.
    //
    // NARROWED TWICE on 2026-08-24, and it now caps almost nothing. First the per-(group,lod) and
    // per-group-override tables left the setup CB for SRVs sized by the real group count (and the
    // mega gate went with them), so DIRECTIONAL shadows lost their limit. Then S5 put LOCAL views
    // into the spatial scatter too, so their pages stopped using the brute-force cull whose two
    // per-thread tables are the last thing sized by this number.
    //
    // What it still bounds: (a) the brute-force FALLBACK, reached only if the scatter PSO fails to
    // build — a group past it casts no local-light shadow there, deterministically; (b) the GI-fold
    // policy cap. Neither is a limit on ordinary rendering.
    //
    // Consumers: GpuScene::Rebuild's GI-fold cap, the editor's mesh import dialog (which quotes
    // the budget while the user picks a chunk grid), and VSM_MAX_SETUP_GROUPS in
    // vsm_page_setup_cs.hlsl — the one copy that cannot include this header, so keep it in step by
    // hand. Removing the local-light cap too is S5 in docs/vsm_group_cap_removal_plan.md.
    inline constexpr std::uint32_t kMaxMeshGroups = TC_VSM_MAX_SETUP_GROUPS; // R18.9: shaders/shared/capacities.h

    // Page-table entry packing (a single uint per virtual page). Unused until Step 20 fills it.
    //   bit 31      : resident (1 = mapped to a physical page)
    //   bits 0..15  : physical page index (0..kPoolPageCount-1)
    inline constexpr std::uint32_t kPageResidentBit = 0x80000000u;
    inline constexpr std::uint32_t kPagePhysicalMask = 0x0000FFFFu;

    // Step 19: the page-request set is a bitfield (1 bit per virtual page) -- RequestWords above.

    // r.Shadow.Virtual.PageMarkingPixelStrideX / Y: the request pass at 1/kRequestDownscale per axis. Lower = denser screen
    // sampling = better page coverage (fewer "missed" pages that show as a resident/lit
    // checkerboard when the sampler needs a page the sub-sampled request never marked).
    inline constexpr std::uint32_t kRequestDownscale = 2;

    // Step 19b level selection: level = clamp(log2(distCamera / kLodRefDist), 0, kMaxMipLevel).
    // Receivers within ~kLodRefDist of the camera use the finest level; each doubling of distance
    // steps one level coarser. SMALLER = coarser overall = FEWER resident pages (the old spot atlas
    // was 512² ≈ level 2; kVirtualRes=2048 level 0 is 16× finer per axis — wildly over-fine near,
    // which both inflates the per-page render CPU cost and causes the sub-sample checkerboard).
    inline constexpr float kLodRefDist = 5.0f;

    // Step 20 allocation: free a resident physical page that has not been requested for this many
    // frames (UE r.Shadow.Virtual.Cache.MaxPageAgeSinceLastRequest, 1000). Until then a page nobody
    // asked for keeps its content and is taken back only when the pool runs out of empty pages,
    // least recently requested first (vsm_page_alloc_freelist_cs.hlsl) -- it was 16 frames and no
    // eviction under pressure, so the pages of a light looking away left long before UE's would.
    inline constexpr std::uint32_t kLruFrameThreshold = 1000;
    inline constexpr std::uint32_t kMaxLruFrames = 1000; // the settings' / --set's / the slider's range

    // Per-shadow-view data (BuildVsmViews' list): what the request pass projects screen pixels through, and the view
    // matrix the page render draws with. params.x = valid (0/1), .y = a point face's cube face (0..5; -1 = a spot or
    // a clipmap level), .z = zFar, .w = the projection's x scale (plan S10e: the pixel-footprint mip). cull = the light's
    // position + reach (w < 0 = none; plan S10e: the request skips receivers it does not reach).
    struct alignas(16) ViewProjEntry
    {
        DirectX::XMFLOAT4X4 viewProj;
        DirectX::XMFLOAT4   params;
        DirectX::XMFLOAT4   cull{ 0.0f, 0.0f, 0.0f, -1.0f };
        // plan S10e: x = the light's mip bias on top of the frame's; y = 1: past render::g_localShadowWindRange (rigid)
        DirectX::XMFLOAT4   mip{ 0.0f, 0.0f, 0.0f, 0.0f };
    };
    // Plan S9e: the GPU's per-view record (VsmViewData in vsm_addressing.hlsli, 192 bytes), uploaded into a StructuredBuffer
    // twice a frame -- the request pass's slot (the entry above + bits.w = the page remap) and the render pass's (the
    // matrices + bits.x flags + bits.y the view's shadow LOD) -- where CB arrays could hold at most 64 KB of views.
    inline constexpr std::uint32_t kViewDirty = 1u;          // VSM_VIEW_DIRTY: the matrix changed (the page cache)
    inline constexpr std::uint32_t kViewDistant = 2u;        // VSM_VIEW_DISTANT (plan S10d)
    inline constexpr std::uint32_t kViewDistantUpdate = 4u;  // VSM_VIEW_DISTANT_UPDATE
    // VSM_VIEW_WIND_RIGID: a local light past render::g_localShadowWindRange (ViewProjEntry.mip.y != 0) -- its pages draw
    // the casters rigid and take no wind dirt.
    inline constexpr std::uint32_t kViewWindRigid = 8u;
    inline constexpr std::uint32_t kRemapKeep = 0xFFFFFFFFu; // vsm_page_alloc_remap_cs.hlsl kRemapKeep / kRemapDrop
    inline constexpr std::uint32_t kRemapDrop = 0xFFFFFFFEu;
    struct alignas(16) ViewGpuData
    {
        DirectX::XMFLOAT4X4 viewProj;
        DirectX::XMFLOAT4X4 prevViewProj;
        DirectX::XMFLOAT4   params;
        DirectX::XMFLOAT4   cull;
        DirectX::XMFLOAT4   mip;
        DirectX::XMUINT4    bits;
    };
    static_assert(sizeof(ViewGpuData) == 192, "ViewGpuData mirrors VsmViewData (vsm_addressing.hlsli)");
    struct alignas(16) PageRequestConstants
    {
        DirectX::XMFLOAT4X4 invView;
        DirectX::XMFLOAT4X4 invProj;
        DirectX::XMFLOAT4   camPosWS;   // xyz
        DirectX::XMFLOAT4   screen;     // x=w, y=h, z=1/w, w=1/h
        DirectX::XMFLOAT4   lodParams;  // x=refDist, y=maxLevel, z=downscale
        DirectX::XMFLOAT4   localMip;   // plan S10e: x = pixel-footprint mip on, y = lod bias, z = pixel radius / depth
        std::uint32_t       numViews;
        // Plan S9e (cost without a limit): the request walks LIGHTS, not views -- the shadowed spots (their views
        // SpotView(0..)) and points (six faces each from PointFaceView(slot * 6), the extra lights' faces from
        // pointExtraView = PointFaceView(6 x the prefix's points)), a point's sphere once for its six faces.
        std::uint32_t       spotLights = 0;
        std::uint32_t       pointLights = 0;
        std::uint32_t       pointExtraView = 0;
        // The ocean's surface, which the forward water samples the clipmap on but the camera depth (opaque only) never
        // saw: x = 1 when the water draws this frame and takes the sun's shadow, y = its height (m), z = 1 when it takes
        // its lamps' shadows (L7). Its pages -- the clipmap's under x, the lamps' views under z -- are marked where the
        // view ray meets that plane before the opaque surface.
        DirectX::XMFLOAT4   waterPlane{ 0.0f, 0.0f, 0.0f, 0.0f };
        // x = the caster mask's first word in the request buffer, y = g_waterCasterMask as this frame takes it.
        DirectX::XMUINT4    waterMask{ 0u, 0u, 0u, 0u };
        // x = the resolution LOD bias with the dynamic resolution's, y = level 0's absolute number, z / w = the page dilation, sun / lamps.
        DirectX::XMFLOAT4   clipLod{ 0.0f, 0.0f, 0.0f, 0.0f };
        DirectX::XMFLOAT4   lightToward{ 0.0f, 0.0f, 0.0f, 0.0f }; // xyz = toward the sun, w = sin of its angular radius
        // x = 1 culls back-facing pixels; y = g_markCoarsePages; z, w = the sun's coarse levels, as indices.
        DirectX::XMUINT4    markFlags{ 0u, 0u, 0u, 0u };
    };
}
