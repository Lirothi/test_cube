#pragma once

// Architecture plan R19.3 (12.0, p. 6): the camera's indirect G-buffer (occlusion plan S4, S5, A6; Tessy N5) as a type of its
// own, out of ShadowGpuData (R19.0's table: cam*, cmd*, gbuffer*, tessyGbuf*, tessyCam*...) -- the camera row's lists and
// args, its two-pass HZB occlusion, the merged commands, the Tessy twins, the frame's decisions. Diff 1 of 3: moved
// verbatim; ShadowGpuData's methods still reach the state as `camGbuf_.x_`.

#include <array>
#include <cstdint>
#include <memory>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>

#include "rendering/shadows/FrameRings.h" // render::FrameRing / FrameUavRing
#include "shaders/shared/shader_types.h"
#include "shaders/shared/camera_hzb.h"    // CameraHzbParams's fields, once (R5.3)

class Material;
class MaterialData;

class CameraIndirectGBuffer
{
public:
    using Ring = render::FrameRing;
    using UavRing = render::FrameUavRing;

    // Mirrors CameraHzbCB (b2 of shadow_cull_cs.hlsl, b1 of cam_cull_post_cs.hlsl).
    struct CameraHzbParams
    {
        // shaders/shared/camera_hzb.h (architecture plan R5.3): the fields, once for HLSL and C++.
        using float4x4 = shader_shared::float4x4;
        using int4 = shader_shared::int4;
        using uint = shader_shared::uint;
        using uint2 = shader_shared::uint2;
        CAMERA_HZB_FIELDS
    };
    // A6 merged indirect: one command per (static group with a drawable material, LOD), ordered by
    // PSO so a run is one ExecuteIndirect. Built at Rebuild; the static part is refilled per frame.
    struct GBufferCmdRun
    {
        Material* mat = nullptr;
        MaterialData* md = nullptr; // the run's first group's material (the sampler comes from it)
        std::uint32_t first = 0;    // first command of the run
        std::uint32_t count = 0;
    };

    std::shared_ptr<Material> tessyCameraPostMat_;      // tessy_camera_post_cs.hlsl: N5's pass B retest
    bool tessyCamHzbFrame_ = false;                     // PrepareCullPass's decision: Main_CamCullPost / GBufferB read it
    bool tessyCamDagFrame_ = false;                     // N7d: PrepareCullPass's decision (the readouts, the sun's cut)
    float tessyDagCamFrame_[4] = {};                    // ...and its camera + threshold (CullDecisions::tessyDagCam)
    bool tessyCamDagLogged_ = false;                    // ...as last logged (an event on each change)
    // ---- Tessy N5: the camera's G-buffer by clusters ----
    // Per merged run (cmdRuns_): its mesh shader twin -- the run's own desc with TESSY_GBUFFER_MS (gbuffer_indirect.hlsl);
    // null for a table PSO's run or a failed build (that run's groups stay classic). Built on the first frame after the
    // command order changes (BuildGBufferCommandOrder_), whatever tessy::g_gbuffer says (plan 4.7: no hitch to switch).
    std::vector<std::shared_ptr<Material>> tessyGbufMats_;
    bool tessyGbufMatsDirty_ = true;
    std::uint32_t tessyGbufTwins_ = 0;
    std::vector<std::uint32_t> tessyVgRunCpu_;   // per virtual group: its run's camera row, or ~0 (classic)
    Ring tessyVgRun_;                            // per frame: tessyVgRunCpu_ (the kernel's t5)
    // Per run {its first command, its commands} at [2r], [2r + 1], then the commands' virtual groups in the merged order
    // (cmdOrder_): the kernel's t13, so the camera's runs lay their records out in the classic draw's order (coplanar
    // surfaces of two meshes resolve the depth test as they did).
    std::vector<std::uint32_t> tessyRunCmdsCpu_;
    Ring tessyRunCmds_;
    Ring tessyGroupSurface_;                     // per frame, per mesh group: MaterialSurfaceParamsGpu (the twins' t13)
    bool tessyGbufFrame_ = false;                // PrepareCullPass's decision, read by the G-buffer pass (a worker)
    std::uint32_t tessyGbufRows_ = 0;            // this frame's camera runs
    std::uint32_t tessyCamSplit_ = 1;            // ...each culled by this many groups, a row each (pass A: runs x split rows)
    const char* tessyGbufVerdict_ = "off";
    const char* tessyGbufLogged_ = nullptr;
    std::vector<std::uint32_t> vgCamCount_;       // per virtual group: camera candidates this frame (fading counted twice)
    Ring perGroupVgCam_;                          // per frame uint4 {base, indexCount, lodRelStart, count}
    UavRing camArgs_;                             // per virtual group D3D12_DRAW_INDEXED_ARGUMENTS
    UavRing camVisibleList_;                      // 2 x casters (a fading caster occupies two slots)
    // S5: the camera's deferred list (casters last frame's pyramid hid) and pass B's own pair.
    UavRing camDeferred_;
    UavRing camArgsB_;
    UavRing camVisibleListB_;
    CameraHzbParams camHzbParams_{};
    ID3D12Resource* camHzbPrev_ = nullptr;        // the previous frame slot's pyramid (NON_PIXEL at rest)
    ID3D12Resource* camHzbCur_ = nullptr;         // this frame slot's pyramid
    D3D12_CPU_DESCRIPTOR_HANDLE camHzbPrevSrv_{};
    D3D12_CPU_DESCRIPTOR_HANDLE camHzbCurSrv_{};
    bool camHzbThisFrame_ = false;
    std::shared_ptr<Material> camCullPostMat_;    // cam_cull_post_cs.hlsl
    std::vector<std::uint32_t> cmdOrder_;         // command k -> virtual group
    std::vector<DirectX::XMUINT4> cmdGeom_;       // 2 per command: {vbVA lo, hi, size, stride} {ibVA lo, hi, size, format} (static after Rebuild)
    std::vector<GBufferCmdRun> cmdRuns_;
    Ring cmdStatic_;                              // per frame: 3 x uint4 per command (the expand kernel's input)
    UavRing camCmds_;                             // per frame: 64 B per command, pass A (rests INDIRECT_ARGUMENT)
    UavRing camCmdsB_;                            // pass B
    std::shared_ptr<Material> gbufferCmdExpandMat_; // gbuffer_indirect_expand_cs.hlsl
    bool cmdFrameReady_ = false;                  // this frame's static part is written (PrepareCullPass)
    // [passB]: decided on the main thread by the pass builders (PrepareCullPass / PrepareCamCullPostPass):
    // the expand kernel records and the draws merge. NOT set at record time -- the G-buffer passes
    // record on workers in parallel with the cull passes, so a record-time flag is a race.
    std::array<bool, 2> cmdMerge_{};
    std::uint32_t cmdCountFrame_ = 0;
    bool gbufferIndirectFrame_ = false;           // Scene's decision for this frame
    std::uint32_t camListCount_ = 0;              // this frame's camera candidates (sum of vgCamCount_)
};
