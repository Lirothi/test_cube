#pragma once

// Architecture plan R19.2b (12.0, p. 6): the Tessy atlas (docs/tessy_plan.md N4, N5, N7e) as a type of its own, out of
// ShadowGpuData (R19.0's table) -- the counter layout, the buffers the atlas kernel writes and the draws read, their
// descriptor heap, the kernels' and the cluster view's materials, the frame's decisions and verdicts, the stats
// readback. Diff 1 of 3: moved verbatim; ShadowGpuData's methods still reach the state as `tessyAtlas_.tessyX_`.

#include <array>
#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

#include "rendering/core/RenderConstants.h" // render::kFrameCount
#include "rhi/ResourceDeclarations.h"       // GpuResource

class Material;

class TessyAtlas
{
public:
    // [0] [4] [8] claims of row sets 0-2, [12] not fit, [16] tested, [20] camera deferred, [24] [28] camera triangles / DAG
    // clusters; [32] [36] [40] [44] [48] the SDSM rows' claim, not fit, tested, triangles, clusters holding no sample
    // (tessy.clusterCull) -- a range of its own (descriptor 8 clears it in Main_SdsmCull, after the main cull and the
    // camera's post pass used theirs); [64] row sets 0-2's clusters holding no sample; [80 + 4 r] camera run r's finished
    // slices (tessy.camSplit: the last one writes the run's classic count -- tessy_atlas_cull_cs kRunDoneOffset).
    static constexpr UINT kTessyCamRunDoneOffset = 80u;
    static constexpr std::uint32_t kTessyCamRunsMax = 64u;
    static constexpr std::uint32_t kTessyCamSplitMax = 32u;
    static constexpr UINT kTessyAtlasCounterBytes = kTessyCamRunDoneOffset + 4u * kTessyCamRunsMax;
    static constexpr UINT kTessySunCounterOffset = 32u;
    static constexpr UINT kTessySunCounterBytes = 32u;
    static constexpr UINT kTessyRectCulledOffset = 64u;
    GpuResource tessyAtlasVisible_;
    GpuResource tessyAtlasInfo_;
    GpuResource tessyAtlasArgs_;
    GpuResource tessyAtlasCounter_;
    // per frame: 4 UAVs, 2 SRVs, N5's deferred UAV + SRV, the SDSM counters' UAV (the clear's range)
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> tessyAtlasHeap_;
    static constexpr UINT kTessyAtlasDescriptorsPerFrame = 9u;
    UINT tessyAtlasIncr_ = 0;
    std::shared_ptr<Material> tessyAtlasCullMat_;       // tessy_atlas_cull_cs.hlsl
    std::shared_ptr<Material> tessyCameraCullMat_;      // ...TESSY_CULL_THREADS=1024: the camera row (N5, the cluster view)
    // N5: the clusters the camera row's cull deferred (last frame's pyramid hid them), {caster, cluster, camId, base
    // vertex} or dead; one region a frame. Main_ShadowCull writes it (UAV), Main_CamCullPost reads it (NON_PIXEL).
    static constexpr std::uint32_t kTessyCamDeferCap = 65536u;
    GpuResource tessyCamDeferred_;
    bool tessyAtlasDagLogged_ = false;                  // N7e: the atlases' DAG cut as last logged
    std::shared_ptr<Material> tessyViewMat_;            // ...TESSY_VIEW: the cluster view's colour draw (Main_DebugDraw)
    std::shared_ptr<Material> tessyViewMaskedMat_;
    bool tessyViewFrame_ = false;                       // ...and the cluster view's, read by Main_DebugDraw
    std::uint32_t tessyViewMode_ = 0;                   // tessy::g_debugView as this frame took it (1 clusters, 2 meshlets)
    const char* tessyAtlasLogged_ = nullptr;            // the verdict last logged (an event per change)
    bool tessySunFrame_ = false;                        // PrepareDirectionalCullPass's decision, read by Main_SdsmShadow
    bool tessyCountersCleared_ = false;                 // PrepareCullPass's: the main cull zeroes the whole counter region
    const char* tessySunVerdict_ = "off";               // tessy.sdsm's verdict (Developer Controls, get_readouts)
    const char* tessySunLogged_ = nullptr;
    const char* tessyViewLogged_ = nullptr;
    const char* tessyViewVerdict_ = "off";              // the cluster view's verdict, for Developer Controls
    std::uint64_t tessyAtlasTableFrame_ = ~0ull;        // the draw table, staged once a frame (drawTablesMutex_)
    D3D12_GPU_DESCRIPTOR_HANDLE tessyAtlasTable_{};
    // The counters of frame N - kFrameCount: [0] [1] [2] the row sets' claimed records, [3] views that did not fit, [4]
    // clusters tested, ... [8..11] the SDSM rows' (logged every 5 s while a cluster row set runs).
    Microsoft::WRL::ComPtr<ID3D12Resource> tessyAtlasStatsReadback_;
    std::array<std::uint64_t, render::kFrameCount> tessyAtlasStatsFrame_{};
    std::array<std::uint32_t, kTessyAtlasCounterBytes / 4u> tessyAtlasStats_{};
    static_assert(kTessyAtlasCounterBytes % 16u == 0u, "the counter buffer's RAW views start on 16 bytes");
};
