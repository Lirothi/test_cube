#pragma once

// Architecture plan R20.1 (12.0, p. 6): VSM's page requests as a type of their own, out of VirtualShadowMap (R20.0's
// table) -- the request bitfield and its UAV, its first clear, the request kernels, the debug readback and the
// dev-window stats it publishes. The state stays open (`requests_.x_`) while the methods that bind it are
// VirtualShadowMap's (R20.1 diff 2 moves them).

#include <cstdint>
#include <memory>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

#include "rhi/ResourceDeclarations.h"       // GpuResource
#include "rendering/shadows/VsmLayout.h"    // vsm::kNumMipLevels (DebugStats)

class Material;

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
        std::uint32_t fail = 0;                          // requests that couldn't allocate (pool full)
        std::uint32_t perLevel[vsm::kNumMipLevels] = {}; // requested pages per mip level (LOD histogram)
    };

    // Step 19/20 validation: deferred readback of the request bitfield + alloc counters, re-armed
    // periodically so a live/stress run samples several times. The single readback buffer holds
    // [request words | alloc counters].
    static constexpr std::uint64_t kRequestReadbackPeriod = 30; // frames between samples (dev-window live-ish)
    static constexpr std::uint64_t kDbwinLogPeriod = 180;       // throttle the session-log mirror (vsm::g_logPageStats) separately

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

    // Dev-window readout: filled from the readback each sample (see PollPageRequestDebug).
    DebugStats                 stats_;
    std::vector<std::uint32_t> physOwnerSnapshot_; // kPoolPageCount, physical -> owning virtual page / INVALID
};
