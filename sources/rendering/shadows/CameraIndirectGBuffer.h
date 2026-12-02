#pragma once

// Architecture plan R19.3 (12.0, p. 6): the camera's indirect G-buffer (occlusion plan S4, S5, A6; Tessy N5) as a type of its
// own, out of ShadowGpuData (R19.0's table: cam*, cmd*, gbuffer*, tessyGbuf*, tessyCam*...) -- the camera row's lists and
// args, its two-pass HZB occlusion, the merged commands, the Tessy twins, the frame's decisions -- and the methods that
// need only them (and a few GPU-scene inputs). The state stays open (`camGbuf_.x_`) while the culls and the draws that
// bind it (PrepareCullPass, RecordCamCullPost, RecordIndirectGBufferDraws...) are GpuScene's (R19.5, R19.6).

#include <array>
#include <cstdint>
#include <memory>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>

#include "rendering/shadows/FrameRings.h" // render::FrameRing / FrameUavRing
#include "shaders/shared/shader_types.h"
#include "shaders/shared/camera_hzb.h"    // CameraHzbParams's fields, once (R5.3)

class GpuScene;
class Material;
class MaterialData;
class Mesh;
class Renderer;
struct RenderGraphPassContext;

class CameraIndirectGBuffer
{
public:
    using Ring = render::FrameRing;
    using UavRing = render::FrameUavRing;

    // R19.7: the camera's post cull's decisions (were GpuScene's).
    struct CamCullPostDecisions
    {
        bool active = false;
        bool stats = false;
        std::uint32_t base = 0;     // pyramid readable, the pair + deferred list UAV
        std::uint32_t consume = 0;  // args -> INDIRECT_ARGUMENT, list -> vertex stream, counters -> COPY_SOURCE
        std::uint32_t restore = 0;  // counters -> UAV
        // Tessy N5: the camera clusters' post pass runs too (the cluster buffers UAV at base, back at consume).
        bool tessy = false;
        float tessyWind0[4] = {}; // the frame's wind, the clusters' sway pad (filled by the pass builder, as the cull's)
        float tessyWind1[4] = {};
    };

    // Occlusion plan S4: per static group the MaterialData (textures + surface params) and the indirect PSO of the FIRST
    // object that defined the group (GpuScene::groupGbuf_, filled by Rebuild).
    struct GroupGbuf
    {
        MaterialData* md = nullptr;
        Material* mat = nullptr;
        bool glassOnly = false; // a glass-only material slot: index count 0 in every draw (Rebuild)
    };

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

    void SetCameraHzb(const CameraHzbParams& params, ID3D12Resource* prevHzb, D3D12_CPU_DESCRIPTOR_HANDLE prevHzbSrv,
                      ID3D12Resource* curHzb, D3D12_CPU_DESCRIPTOR_HANDLE curHzbSrv);
    // Tessy N5: each merged run's mesh shader twin; this frame's VgRun and the groups' SurfaceParams.
    void EnsureTessyMaterials(Renderer* renderer, std::uint32_t numVirtualGroups);
    bool FillTessyForFrame(Renderer* renderer, std::uint32_t numVirtualGroups, std::uint32_t numStaticGroups,
                           const std::vector<GroupGbuf>& groupGbuf);
    // A6: the merged command order (Rebuild), the frame's static part, the expand kernel (`cullUav`: the cull's UAV table,
    // kCullUavSets x kFrameCount), the throttled stats line.
    void BuildCommandOrder(std::uint32_t numVirtualGroups, std::uint32_t numStaticGroups, const std::vector<GroupGbuf>& groupGbuf,
                           const std::vector<const Mesh*>& groupMesh);
    bool FillCommandsForFrame(Renderer* renderer, const std::vector<GroupGbuf>& groupGbuf);
    void RecordCommandExpand(Renderer* renderer, ID3D12GraphicsCommandList* cl, bool passB, const D3D12_CPU_DESCRIPTOR_HANDLE* cullUav);
    void RecordStats(bool passB, std::uint32_t mergedCalls, std::uint32_t mergedCmds, std::uint32_t perGroupDraws) const;
    // R19.7: the binders, moved from GpuScene (they read the scene through `scene`).
    CamCullPostDecisions PrepareCamCullPostPass(RenderGraphPassContext& ctx, GpuScene& scene);
    void RecordCamCullPost(Renderer* renderer, ID3D12GraphicsCommandList* cl, const CamCullPostDecisions& dec, GpuScene& scene);
    bool GBufferIndirectReady(const GpuScene& scene) const;
    bool RecordIndirectGBufferDraws(Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                               D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe,
                                               std::uint32_t vgBegin, std::uint32_t vgEnd, bool passB, GpuScene& scene);
    void RecordTessyGBufferDraws_(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB,
                                             bool wireframe, std::uint32_t rowFirst, std::uint32_t slices, GpuScene& scene);
};
