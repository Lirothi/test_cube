#pragma once

// Architecture plan R19.5 (12.0, p. 6): the per-frame culls as a type of their own, out of ShadowGpuData (R19.0's table:
// cull*, indirectArgs*, the visible lists, local(Static)Args/Counts_, deferred*, hzb*, cascadeHzb_, the views) -- the views'
// rings and CPU mirrors, the cull outputs, the cascade HZB pass B and its stats, the UAV table, the kernels' materials,
// the frame's decisions -- and the methods that need only them. The state stays open (`cull_.x_`) while the main culls
// that bind the GPU scene (PrepareCullPass, RecordCull, the directional and SDSM culls) are ShadowGpuData's (R19.6).

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/math/Math.h"                      // Math::float3
#include "rendering/core/RenderConstants.h"      // render::kFrameCount, kShadowViewCeiling, kVsmShadowViews
#include "rendering/renderables/InstanceTypes.h" // render::ShadowViewFrustum
#include "rendering/shadows/CascadeHzb.h"        // render::CascadeHzb
#include "rendering/shadows/FrameRings.h"        // render::FrameRing / FrameUavRing

class Material;
class Renderer;
struct RenderGraphPassContext;

class ShadowCull
{
public:
    using Ring = render::FrameRing;
    using UavRing = render::FrameUavRing;

    struct CullPostDecisions
    {
        bool active = false;
        bool stats = false;
        std::uint32_t base = 0;     // pass-B args/list + deferred -> UAV (already, from the main cull)
        std::uint32_t consume = 0;  // args -> INDIRECT_ARGUMENT, list -> vertex stream, counters -> COPY_SOURCE
        std::uint32_t restore = 0;  // counters -> UAV (their canonical)
    };

    struct SdsmHzbState
    {
        bool on = false;                 // the pyramids exist and the test should run this frame
        std::uint32_t prevValid[4] = { 0u, 0u, 0u, 0u };
        std::int32_t viewRect[4] = { 0, 0, 0, 0 };
        std::uint32_t hzbSize[2] = { 0u, 0u };
    };

    static constexpr UINT kHzbStatsBytes = 12 * sizeof(std::uint32_t);

    // Occlusion plan S5b: the post culls' builders (Main_ShadowCullPost, its SDSM twin -- `hzbCB` the analyze pass's
    // CascadeHzbCB), the cascade pyramids' views for the frame (`indirectReady`: the shadow draws can run), the stats.
    CullPostDecisions PrepareCullPostPass(RenderGraphPassContext& ctx);
    CullPostDecisions PrepareSdsmCullPostPass(RenderGraphPassContext& ctx, D3D12_GPU_VIRTUAL_ADDRESS hzbCB);
    void SetCascadeHzbViews(Renderer* renderer, const Math::mat4* lightViewProj, std::uint64_t frameNumber, bool wantOn,
                            UINT contentRes, bool indirectReady);
    SdsmHzbState SetSdsmHzbViews(Renderer* renderer, std::uint64_t frameNumber, bool wantOn, UINT contentRes, bool indirectReady);
    void EnsureHzbStatsReadback(ID3D12Device* dev);
    void PollHzbStats(std::uint64_t now); // the counters of frame now - kFrameCount
    bool HzbRingsValid() const
    {
        return deferredList_.Valid() && deferredCount_.Valid() && indirectArgsB_.Valid() && visibleListB_.Valid();
    }

    using ViewMask = std::array<std::uint32_t, ((render::kShadowViewCeiling + 127u) / 128u) * 4u>;
    // Tessy: a lamp view's atlas matrix and viewport (texels; 0 = no test), tessy_atlas_cull_cs TessyViewRect's twin. The
    // atlas draws read the size back for their mesh shader's triangle cull (RecordIndirectShadowDraws).
    struct TessyViewRectGpu { DirectX::XMFLOAT4X4 viewProj; DirectX::XMFLOAT4 size; };

    Ring viewFrustums_;  // per-view ShadowViewFrustum
    Ring viewDag_;       // Tessy N7e: per view {eye, texels per unit at distance 1 / tessy.lodShadowTexels} (0 = no DAG cut)
    Ring viewRect_;      // Tessy: per view TessyViewRectGpu (tessy_atlas_cull_cs ViewRects: tessy.clusterCull on the lamps)
    UavRing indirectArgs_;   // per (view, mesh-group) D3D12_DRAW_INDEXED_ARGUMENTS
    UavRing visibleList_;    // per (view, mesh-group) visible caster ids (uint32)
    UavRing indirectCounts_; // per view draw count (uint32)
    // Local-light plan S6a: per atlas local view (slot - kShadowViewCascades) its non-empty records, pointed at the
    // mega VB/IB, and their count (both rest INDIRECT_ARGUMENT). Decided per frame by PrepareCullPass (main thread).
    UavRing localArgs_;
    UavRing localCounts_;
    // Local-light plan S7: on a split frame the cull writes a local view's STATIC casters here (row = slot -
    // kShadowViewCascades, the same layout as the main pair), compacted like the main rows into localStatic*.
    UavRing staticArgs_;
    UavRing staticVisibleList_;
    UavRing localStaticArgs_;
    UavRing localStaticCounts_;
    // Occlusion plan S5b (cascade light-space HZB cull). Per cascade: the casters the main cull
    // deferred (last frame's pyramid hid them), the 8 counters ([c] deferred, [4 + c] drawn by
    // pass B), and pass B's own args + visible list -- cascade rows only, the same per-row layout
    // as the main pair so RecordIndirectShadowDraws draws either.
    UavRing deferredList_;
    UavRing deferredCount_;
    UavRing indirectArgsB_;
    UavRing visibleListB_;
    render::CascadeHzb cascadeHzb_;
    std::shared_ptr<Material> cullPostMat_;      // shadow_cull_post_cs.hlsl
    bool hzbCullThisFrame_ = false;              // PrepareCullPass's decision, for the S5b builders
    // The cull shaders' b1, filled by PrepareCullPass -- at BUILDER time, before the Main_CsmHzb
    // builder marks this frame's pyramids built. Filling it at record time read the mark of the
    // same frame and never saw a valid previous pyramid (measured: hzbDef 0 on every frame).
    render::CascadeHzb::GpuParams hzbParams_{};
    std::uint32_t hzbPrevValidMask_ = ~0u;       // last logged mask (a state-change event)
    std::uint32_t cullCastersThisFrame_ = 0;     // the visible/deferred lists' per-view stride this frame
    Microsoft::WRL::ComPtr<ID3D12Resource> hzbStatsReadback_; // READBACK, kFrameCount x 8 uints
    std::array<std::uint64_t, render::kFrameCount> hzbStatsFrame_{};
    // [0..4) cascade deferred, [4..8) cascade pass B, [8] camera deferred entries, [9] the same
    // weighted (a fading caster twice), [10] camera pass-B entries, [11] spare.
    std::array<std::uint32_t, 12> hzbStats_{};  // last polled counters
    // Non-shader-visible UAVs for the cull outputs, one per ring region:
    // [0..kFrameCount)=args (RAW), [kFrameCount..2k)=visibleList, [2k..3k)=counts,
    // S5b: [3k..4k)=deferredList, [4k..5k)=deferredCount, [5k..6k)=argsB (RAW), [6k..7k)=visibleListB,
    // S4: [7k..8k)=camArgs (RAW), [8k..9k)=camVisibleList,
    // S5: [9k..10k)=camDeferred, [10k..11k)=camArgsB (RAW), [11k..12k)=camVisibleListB.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> cullUavHeap_;
    // A6: 12 = camGbuf_.camCmds_ RAW, 13 = camGbuf_.camCmdsB_ RAW; S6a: 14 localArgs_, 15 localCounts_; S7: 16 staticArgs_ RAW,
    // 17 staticVisibleList_, 18 localStaticArgs_, 19 localStaticCounts_.
    static constexpr std::size_t kCullUavSets = 20;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kCullUavSets * render::kFrameCount> cullUav_{};
    std::shared_ptr<Material> cullClearMat_;     // shadow_cull_clear_cs.hlsl
    std::shared_ptr<Material> cullMat_;          // shadow_cull_cs.hlsl
    std::shared_ptr<Material> giScatterMat_;     // shadow_gi_scatter_cs.hlsl (Step 4)
    std::uint32_t viewFrustumCount_ = 0; // fixed shadow-view slot count
    std::uint32_t activeViews_ = render::kVsmShadowViews; // S9: the views the clear / cull walk this frame
    DirectX::XMFLOAT3 lastCameraPos_{};        // see LastCameraPos
    std::vector<render::ShadowViewFrustum> cpuViewFrustums_; // CPU mirror (validation)
    std::vector<DirectX::XMFLOAT4> cpuViewDag_;              // Tessy N7e: viewDag_'s, built here and copied once
    std::vector<TessyViewRectGpu> cpuViewRect_;
    ViewMask localWindRigid_{}; // SetLocalWindRigid
    ViewMask localStaticDrawn_{}; // SetLocalStaticDrawn
    Math::float3 localCamPos_ = Math::float3(0.0f, 0.0f, 0.0f); // S9e: SetLocalRadiusThreshold
    float localRadiusThresholdSq_ = 0.0f;
};
