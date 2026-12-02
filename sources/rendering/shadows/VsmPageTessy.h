#pragma once

// Architecture plan R20.3a (12.0, p. 6): the VSM page render's Tessy as a type of its own, out of VirtualShadowMap
// (R20.0's table) -- the cluster cull's runs, its survivors and the counters (+ the draw's args), their views, the
// counters' readback, the cull and the mesh-shader args kernels, and last frame's decisions with the reasons logged.
// R20.3a diff 2: the methods that need only this moved in, bodies verbatim; what they bind of VirtualShadowMap's (the
// page list's and the projections' views) comes in by argument, and VirtualShadowMap flushes its page cache when
// Prepare says the DAG's cut changed.

#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource
#include "rendering/shadows/VsmPageRenderDecisions.h"

class Material;
class Renderer;
class GpuScene;
struct RenderGraphPassContext;

class VsmPageTessy
{
public:
    // Tessy N0/N3 counters of frame N - kFrameCount (tessy_vsm_cull_cs.hlsl names the bytes). Pairs = (page, caster)
    // instances; "whole" = drawn as the whole mesh, "tessy" = handed to the cluster cull (`tessyWholeTris` = what they
    // would have cost drawn whole).
    struct TessyStats
    {
        std::uint32_t clusters = 0;        // drawn
        std::uint32_t records = 0;         // the draw's instances / mesh shader groups: clusters on the VS path, meshlets on the MS's
        std::uint32_t runs = 0;            // (page x bucket) runs the setup appended
        std::uint32_t wholePairs = 0;
        std::uint32_t wholeTris = 0;
        std::uint32_t tessyPairs = 0;
        std::uint32_t tessyWholeTris = 0;
        std::uint32_t clustersTested = 0;
        std::uint32_t clusterTris = 0;     // the drawn clusters' triangles
        std::uint32_t clustersLost = 0;    // past the visible-cluster buffer (a hole: must stay 0)
        std::uint32_t runsLost = 0;        // past the run list (drawn whole instead: no hole)
        std::uint32_t padMisses = 0;       // tessy.validate: clusters whose swayed vertices left the padded box
        std::uint32_t padMissMaxUm = 0;    // ...and by how far at most, in micrometres
        std::uint32_t padNeedCm = 0;       // tessy.validate: the boxes' growth the sway needed (six faces, summed, cm)
        std::uint32_t padGotCm = 0;        // ...and the growth the pad gave them: the bound's slack is the ratio
        std::uint32_t padMaxOffCm = 0;     // tessy.validate: sum of each cluster's largest true vertex displacement
        std::uint32_t padDCm = 0;          // ...of its shear bound D
        std::uint32_t padFCm = 0;          // ...and of its flutter bound F
        std::uint32_t rectCulled = 0;      // tessy.clusterCull: clusters that held no texel centre of their page
        bool tessyOn = false;              // that frame drew clusters
        bool tessyMs = false;              // ...through the mesh shader (N6)
        bool valid = false;
    };

    // ---- Tessy N3: the cluster cull's runs, its survivors and the counters (+ the draw's args) ----
    // Fixed capacities, allocated with the render resources whatever tessy.vsm says (a switch allocates nothing). A
    // run past kTessyRunCap is drawn whole by the setup (never lost); a cluster past kTessyVisibleCap is lost and
    // counted (TessyStats::clustersLost -- a warning, it must stay 0).
    static constexpr std::uint32_t kTessyRunCap = 65536u;      // 1 MB
    static constexpr std::uint32_t kTessyVisibleCap = 524288u; // 8 MB
    static constexpr std::uint32_t kTessyStatsUints = 32u;     // tessy_vsm_cull_cs.hlsl names the bytes
    static constexpr std::uint32_t kTessyCullGroups = 1024u;   // thread groups of the cull; each walks runs g, g + 1024, ...

    // Creation and release (VirtualShadowMap's EnsureRenderResources / EnsureShaderResources / ReleaseResources call them).
    void Create(Renderer* renderer);        // was VirtualShadowMap::EnsureTessyResources
    void CreateShaders(Renderer* renderer); // the cluster cull and N6's DispatchMesh args (optional, both)
    void Release();

    // The frame's decisions: Decide fills ComputePageRenderDecisions' Tessy fields (after the scatter's and the single
    // draw's); Prepare is PrepareRenderPass' head -- the command signatures, the readout's reasons, the DAG cut's key and
    // a switch of the path (every page once) -- and returns true when the cut changed (the caller flushes the page
    // cache). LogVerdict: an event per change of the verdict; StampReadback: the counters' readback slot of this frame.
    void Decide(VsmPageRenderDecisions& d, GpuScene* gpuScene) const;
    bool Prepare(VsmPageRenderDecisions& d, Renderer* renderer, GpuScene* gpuScene);
    void LogVerdict(const VsmPageRenderDecisions& d, Renderer* renderer);
    void StampReadback(const VsmPageRenderDecisions& d, UINT tf, std::uint64_t frame);
    // The pass's declarations: at its first point and at the consume point.
    void UseAtBase(const VsmPageRenderDecisions& d, RenderGraphPassContext& ctx) const;
    void UseAtConsume(const VsmPageRenderDecisions& d, RenderGraphPassContext& ctx) const;

    // The record: the counters' clear before the setup, the cluster cull after it, the counters out to the readback at
    // the consume point, and the clusters' draw after the page draw. `f` = this frame's slot.
    struct CullInputs
    {
        D3D12_CPU_DESCRIPTOR_HANDLE pageVisibleListUav{}; // the setup's per-page caster list
        D3D12_CPU_DESCRIPTOR_HANDLE pageProjUav{};        // the pages' projections
    };
    void RecordClear(Renderer* renderer, ID3D12GraphicsCommandList* cl, const VsmPageRenderDecisions& dec);
    void RecordCull(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene, const VsmPageRenderDecisions& dec,
                    UINT f, const CullInputs& in);
    void RecordReadback(ID3D12GraphicsCommandList* cl, const VsmPageRenderDecisions& dec, UINT f);
    void RecordDraw(Renderer* renderer, ID3D12GraphicsCommandList* cl, GpuScene* gpuScene, const VsmPageRenderDecisions& dec,
                    UINT f, bool maskedActive, D3D12_CPU_DESCRIPTOR_HANDLE pageProjSrv);
    // The counters of frame `want` (= now - kFrameCount), once their slot's fence passed.
    void Poll(std::uint64_t want);

    const TessyStats& Stats() const { return tessyStatsLast_; }
    // Why tessy.vsm is not drawing clusters this frame (empty when it is, or when the knob is off).
    const char* OffReason() const { return tessyOffReason_; }
    // N6: why tessy.raster 1 draws through the VS this frame (empty when the mesh shader draws, or the knob is 0).
    const char* MsOffReason() const { return tessyMsOffReason_; }
    // The setup's u5 / u6 (the runs, the counters).
    D3D12_CPU_DESCRIPTOR_HANDLE RunsUav() const { return tessyRunsUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE StatsUav() const { return tessyStatsUav_; }

private:
    GpuResource tessyRuns_;      // uint4 {page, first list entry, casters, virtual group}
    GpuResource tessyVisible_;   // uint4 {list entry, cluster index, base vertex, 0} (tessy_common.hlsli)
    GpuResource tessyStats_;     // [0..3] D3D12_DRAW_ARGUMENTS, the counters (TessyStats), [20..22] DISPATCH_MESH args
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> tessyHeap_; // runs UAV, visible UAV, visible SRV, stats raw UAV
    D3D12_CPU_DESCRIPTOR_HANDLE tessyRunsUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE tessyVisibleUav_{};
    D3D12_CPU_DESCRIPTOR_HANDLE tessyVisibleSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE tessyStatsUav_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> tessyReadback_[render::kFrameCount];
    const std::uint32_t* tessyReadbackPtr_[render::kFrameCount] = {};
    std::uint64_t tessyReadbackFrame_[render::kFrameCount] = {};
    bool tessyReadbackOn_[render::kFrameCount] = {}; // that frame drew clusters
    bool tessyReadbackMs_[render::kFrameCount] = {}; // ...through the mesh shader
    TessyStats tessyStatsLast_{};
    std::shared_ptr<Material> tessyCullMat_;          // tessy_vsm_cull_cs.hlsl
    std::shared_ptr<Material> tessyMsArgsMat_;        // tessy_ms_args_cs.hlsl (N6)
    bool tessyLast_ = false;                          // last frame's decision: a switch re-renders every page once
    bool tessyMsLast_ = false;                        // ...and the rasterizer's (N6), the same rule
    const char* tessyOffReason_ = "";
    const char* tessyMsOffReason_ = "";
    float tessyLodKeyLast_ = 0.0f; // N7c: the DAG cut as last frame took it (its texels, 0 = off; a change flushes the cache)
    bool tessyLodCamCutLast_ = false; // ...and whether the clipmap pages took the camera's cut (a change flushes it too)
    const char* tessyLoggedReason_ = nullptr;         // the reason last logged (an event per change)
    const char* tessyMsLoggedReason_ = nullptr;
};
