#pragma once

#include <cstdint>
#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

// The knobs that SIZE the renderer's targets (RenderTargetManager, Renderer::BeginFrame): the CSM atlas and its
// gutter, the local lights' shadow resolution, the clouds' view trace. They stood in ShadowSettings.h and
// VolumetricCloudSettings.h; the core reads them here without reaching up into the features, and a reader includes
// this header itself -- the settings headers do not, so a hub that drags them drags nothing more (R24,
// docs/architecture_review_plan.md). Moved verbatim on 2026-12-03.
namespace render
{

// S5 — GUTTER. Texels reserved on every side of a Legacy CSM tile that the depth pass never draws
// into, so they keep the atlas clear value (1.0 = far = LIT). The cascade's world square is rendered
// into the inner `tile - 2*border` texels and sampled from exactly that rect.
//
// Why a filter tap must never leave it: `Gather()` picks its 2x2 quad by hardware UV rounding, so a
// tap sitting exactly on the content edge can pull in the NEIGHBOURING TILE -- another cascade,
// showing shadow from a different part of the scene. Clamping the UV is not a proof on its own
// (the rounding happens after the clamp); a ring of cleared texels makes the miss HARMLESS BY
// CONSTRUCTION rather than by margin.
// 4 is UE's SHADOW_BORDER (ShadowSetup.cpp:831), and like theirs it is cut OUT of the tile
// (`MaxShadowResolution = ... - SHADOW_BORDER * 2`), not added around it.
// 0 disables the whole mechanism: content == tile, and every UV clamp collapses to a no-op.
inline constexpr unsigned kCascadeAtlasBorder = 4u;

// The CSM atlas edge, in texels. 2x2 tiles, so a tile is half this and its CONTENT is the tile
// minus twice the gutter above. Shared by Legacy and SDSM -- they render into the same atlas with
// the same layout, which is what makes the two comparable at all.
//
// A KNOB because it is the single biggest quality/cost lever the directional shadow has, and the
// two modes want opposite answers from it: Legacy fits a cascade to a frustum-slice SPHERE and
// spends most of a tile on empty air, so it needs the texels; SDSM fits the tile to the geometry
// and reaches Legacy's density at half the edge (measured: SDSM's texel is 0.24-0.32x of Legacy's
// at the same 4096, so 2048 would still be ~0.5-0.65x). S16's whole bet is that 1K tiles beat
// Legacy's 2K, and without this there is nothing to test it with.
//
// Changing it REALLOCATES the atlas, so it is reconciled at GPU idle next to the shadow-mode
// residency switch (Scene::ReconcileShadowMode) rather than applied where it is set.
// Memory, R16 depth: 4096 = 33.5 MB, 2048 = 8.4 MB, 1024 = 2.1 MB.
inline constexpr unsigned kCsmAtlasResMin = 512u;
inline constexpr unsigned kCsmAtlasResMax = 8192u;
inline unsigned g_csmAtlasRes = 4096u;
inline unsigned g_csmAtlasRes_game = 4096u;
inline const bool g_csmAtlasRes_knob = ::knob::Register(g_csmAtlasRes_game, g_csmAtlasRes, "render::g_csmAtlasRes");

// Plan S4: UE r.Shadow.MaxResolution for the local lights (BaseScalability.ini: 1024 at High, 2048 at Epic). A spot's
// shadow is its screen radius x 2.546 rounded DOWN to a power of two up to this; a point's cube face is the first of
// max/2, /4, /8, /16 and 32 not above its radius x 1.273 (ShadowSetup.cpp:4301-4464, :771-797). Plan S9: the atlas
// pages are sized from it (a spot page max^2, a point page 1.5 max x max -- see g_localShadowMaxPages, ShadowSettings.h). Reallocated by
// Scene::ReconcileShadowMode; `--set shadow.localMaxRes:<n>`.
inline unsigned g_localShadowMaxRes = 2048u;
inline unsigned g_localShadowMaxRes_game = 2048u;
inline const bool g_localShadowMaxRes_knob = ::knob::Register(g_localShadowMaxRes_game, g_localShadowMaxRes, "render::g_localShadowMaxRes");
constexpr unsigned kLocalShadowMaxResMin = 256u;
constexpr unsigned kLocalShadowMaxResMax = 4096u;

// THE VIEW TRACE'S RESOLUTIONS, UE's r.VolumetricRenderTarget.Mode by its own numbers (graphics_settings.json
// "cloudTrace", Developer Controls > Sky, `--set=cloudTrace.mode`), project-wide like the map's slicing:
//   1 (ours, the default): trace at HALF the render resolution, each texel one render pixel of its 2x2 a
//     frame, reconstructed at the RENDER resolution (cloud_temporal_cs.hlsl);
//   0 (UE's default): trace at a QUARTER, each texel one HALF-res pixel of its 2x2 a frame, reconstructed
//     at HALF res; compose upsamples it (Catmull-Rom, as it reads any size). A quarter of the rays, a
//     quarter of the reconstruction's pixels; the detail is half as fine in each axis.
// A change recreates the cloud targets at the frame boundary (Renderer::BeginFrame), GPU idle.
inline std::uint32_t g_cloudTraceMode = 1u;
inline std::uint32_t g_cloudTraceMode_game = 1u;
inline const bool g_cloudTraceMode_knob = ::knob::Register(g_cloudTraceMode_game, g_cloudTraceMode, "render::g_cloudTraceMode");
inline std::uint32_t SanitizeCloudTraceMode(std::uint32_t mode) { return mode == 0u ? 0u : 1u; }
} // namespace render
