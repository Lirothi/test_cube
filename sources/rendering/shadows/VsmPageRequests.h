#pragma once

// Architecture plan R20.1 (12.0, p. 6): VSM's page requests as a type of their own, out of VirtualShadowMap (R20.0's
// table) -- the request bitfield and its UAV, its first clear, the request kernels, the debug readback and the
// dev-window stats it publishes. VirtualShadowMap hands in what is its own: the request buffer's layout for its view
// count, the views' records, the page table's counters and owners, its heap's slot for the UAV.

#include <cstdint>
#include <memory>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

#include "rhi/ResourceDeclarations.h"       // GpuResource
#include "rendering/shadows/VsmLayout.h"    // vsm::kNumMipLevels (DebugStats)

class GpuScene;
class Material;
class Renderer;

class VsmPageRequests
{
public:
    // Live debug stats for the dev-window "VSM" tab (VirtualShadowMap::Stats), from the deferred readback.
    struct DebugStats
    {
        bool          valid = false;                     // a sample has landed at least once
        std::uint64_t sampleFrame = 0;                   // total-frame the sampled data was produced
        std::uint32_t requested = 0;                     // total requested virtual pages (this sample)
        std::uint32_t resident = 0;                      // physical pages currently mapped (of kPoolPageCount)
        std::uint32_t newAlloc = 0;                      // pages newly allocated on the sampled frame
        std::uint32_t fail = 0;                          // pixels' requests that couldn't allocate (pool full)
        std::uint32_t coarseFail = 0;                    // coarse-only pages left out: they take what the pixels' leave
        std::uint32_t perLevel[vsm::kNumMipLevels] = {}; // requested pages per mip level (LOD histogram)
    };

    // Step 19/20 validation: deferred readback of the request bitfield + alloc counters, re-armed
    // periodically so a live/stress run samples several times. The single readback buffer holds
    // [request words | alloc counters].
    static constexpr std::uint64_t kRequestReadbackPeriod = 30; // frames between samples (dev-window live-ish)
    static constexpr std::uint64_t kDbwinLogPeriod = 180;       // throttle the session-log mirror (vsm::g_logPageStats) separately

    // The request buffer's layout for VirtualShadowMap's view count (VirtualShadowMap::RequestLayout):
    // [the pixels' marks | the water's caster mask | the coarse pages' marks | the summary of both].
    struct Layout
    {
        std::uint32_t requestWords = 0; // the pixels' marks (and the coarse pages', the same count)
        std::uint32_t coarseBase = 0;   // the coarse pages' first word
        std::uint32_t summaryBase = 0;  // the summary's first word
        std::uint32_t summaryWords = 0;
        std::uint32_t bufferWords = 0;  // the whole buffer
    };
    // The debug readback's points in the request pass (three of VirtualShadowMap::PageRequestPoints).
    struct ReadbackPoints
    {
        bool readback = false;             // this frame runs the one-shot debug readback
        std::uint32_t readbackCopy = 0;    // request/counters/physOwner -> COPY_SOURCE
        std::uint32_t readbackRestore = 0; // ...and back to canonical after the copies
    };

    // Creation (VirtualShadowMap's EnsureShaderResources / EnsureResources) and release (its ReleaseResources).
    void CreateShaders(Renderer* renderer);
    bool KernelsReady() const; // the clear and the marks (the water mask is optional)
    void DropKernels();
    bool CreateBuffer(ID3D12Device* dev, ResourceDeclarations decls, const D3D12_HEAP_PROPERTIES& heap, std::uint32_t words);
    void CreateUav(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE at, std::uint32_t words);
    void ReleaseBuffer();
    void Release();

    // Step 7: the gate RecordDebugReadback uses, shared with PrepareRequestPass so the two cannot
    // drift — a Prepare that registers what its Record skips is fatal once barriers are compiled.
    bool WillRecordDebugReadback(Renderer* renderer) const;
    // The request pass past the views' records (viewsSrv): the clear, the water's caster mask, the marks.
    void Record(Renderer* renderer, ID3D12GraphicsCommandList* cl, const vsm::PageRequestConstants& constants,
                std::uint32_t viewCount, D3D12_CPU_DESCRIPTOR_HANDLE viewsSrv, D3D12_CPU_DESCRIPTOR_HANDLE depthSrv,
                D3D12_CPU_DESCRIPTOR_HANDLE gb1Srv, D3D12_CPU_DESCRIPTOR_HANDLE gbAuxSrv, UINT screenW, UINT screenH,
                const GpuScene* gpuScene, const Layout& layout);
    // Step 20: copy request+counters (the page table's) into the readback -- of the request words, those of the views in
    // use (`active`; all 0 = every word).
    void RecordDebugReadback(Renderer* renderer, ID3D12GraphicsCommandList* cl, const ReadbackPoints& pts,
                             const Layout& layout, ID3D12Resource* allocCounters, ID3D12Resource* physOwner,
                             const vsm::ActiveViews& active);
    // The landed sample: the stats, logs/vsm_pages.log, and the throttled session-log line -- true when that line went.
    bool Poll(Renderer* renderer, const Layout& layout, std::uint32_t views);

    ID3D12Resource* Buffer() const { return requestBuffer_.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE Uav() const { return requestUav_; }
    const DebugStats& Stats() const { return stats_; }
    const std::vector<std::uint32_t>& PhysOwnerSnapshot() const { return physOwnerSnapshot_; }

private:
    // Step 19: page-request bitfield (1 bit / virtual page) + its UAV. DEFAULT-heap; written +
    // consumed in-frame (single buffer, cleared each frame).
    GpuResource requestBuffer_;
    D3D12_CPU_DESCRIPTOR_HANDLE           requestUav_{};

    bool requestCleared_ = false;   // the request buffer's first clear, whole: the frames after it go by the summary
    std::shared_ptr<Material> pageRequestClearMat_;  // vsm_page_request_clear_cs.hlsl
    std::shared_ptr<Material> pageRequestMat_;       // vsm_page_request_cs.hlsl
    std::shared_ptr<Material> waterMaskMat_;         // vsm_water_mask_cs.hlsl

    // Step 19/20 validation: deferred readback of the request bitfield + alloc counters, re-armed
    // periodically so a live/stress run samples several times. The single readback buffer holds
    // [request words | alloc counters].
    Microsoft::WRL::ComPtr<ID3D12Resource> debugReadback_;
    std::uint64_t debugReadbackFrame_ = 0;     // frame the copy was scheduled
    std::uint64_t debugReadbackDoneFrame_ = 0; // frame the last sample logged
    std::uint64_t debugLoggedFrame_ = 0;       // frame the last DBWIN line was emitted (log throttle)
    int           debugReadbackState_ = 0;     // 0 = not started, 1 = pending, 2 = done
    // The request words the sample copied (the views in use): [0, readbackLowWords_) and [readbackHighFirst_,
    // readbackHighLast_); Poll reads no other word.
    std::uint32_t readbackLowWords_ = 0, readbackHighFirst_ = 0, readbackHighLast_ = 0;

    // Dev-window readout: filled from the readback each sample (see Poll).
    DebugStats                 stats_;
    std::vector<std::uint32_t> physOwnerSnapshot_; // kPoolPageCount, physical -> owning virtual page / INVALID
};
