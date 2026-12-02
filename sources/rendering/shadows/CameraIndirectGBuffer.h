#pragma once

// Architecture plan R19.3 (12.0, p. 6): the camera's indirect G-buffer (occlusion plan S4, S5, A6; Tessy N5) as a type of its
// own, out of ShadowGpuData (R19.0's table: cam*, cmd*, gbuffer*, tessyGbuf*, tessyCam*...) -- the camera row's lists and
// args, its two-pass HZB occlusion, the merged commands, the Tessy twins, the frame's decisions -- and the methods that
// need only them (and a few GPU-scene inputs). R19.7: its binders too (RecordCamCullPost, RecordIndirectGBufferDraws...),
// and the state is private -- the main cull hands its decisions in and reads the camera's buffers through the methods.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <DirectXMath.h>
#include <d3d12.h>

#include "rendering/shadows/ShadowCull.h" // R19.7: DecideTessy takes the cull's decisions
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

    // R19.7: the scene's per-caster tables the camera's buckets read (GpuScene's, read-only for the call).
    struct CasterTables
    {
        const std::vector<std::uint32_t>& group;        // caster -> real group
        const std::vector<std::uint32_t>& lod;          // caster -> LOD (render::kCasterLodMask)
        const std::vector<std::uint32_t>& cam;          // caster -> bit0 eligible, bit1 skip
        const std::vector<float>& fade;                 // caster -> crossfade weight (> 0: two buckets)
        const std::vector<std::uint32_t>& groupLodMega; // per (group, LOD) uint4: [1] start, [2] index count
        std::uint32_t casters, meshGroups, virtualGroups;
    };
    // R19.7: the camera's shader resources (the HZB post cull, the merged G-buffer's expand kernel, N5's post pass),
    // its rings, its buckets each frame, the level unload.
    void CreateShaders(Renderer* renderer);
    void AllocateFrameBuffers(Renderer* renderer, std::size_t groups, std::size_t casters);
    void RefreshCamGroups(Renderer* renderer, UINT f, const CasterTables& t);
    void Reset();
    // R19.7: the main cull's decisions about the camera (PrepareCullPass): a frame it skips has no merged draws and no
    // clusters; the camera row runs when Scene asked and the rings are up (CullRowReady), its two-pass HZB when the
    // pyramids and the post cull are (CamHzbReady); DecideTessy is N5's block. The Use* declare the camera's
    // buffers at the main cull's points (UseCullRow also decides A6's merged commands of pass A).
    void ResetCullFrame()
    {
        cmdFrameReady_ = false;
        cmdMerge_ = { false, false };
        tessyGbufFrame_ = false;
        tessyGbufRows_ = 0;
        tessyCamHzbFrame_ = false;
    }
    bool CullRowReady() const;
    bool CamHzbReady() const;
    void SetCamHzbThisFrame(bool on) { camHzbThisFrame_ = on; }
    void DecideTessy(GpuScene& scene, ShadowCull::CullDecisions& dec, const DirectX::XMFLOAT3& cameraPos,
                     RenderGraphPassContext& ctx);
    void UseCullRow(RenderGraphPassContext& ctx);
    void UseCamHzb(RenderGraphPassContext& ctx) const;
    void UseCullRowForDraws(RenderGraphPassContext& ctx) const;
    // What the cull, the atlas and the scene's descriptors read.
    const UavRing& CamArgs() const { return camArgs_; }
    const UavRing& CamVisibleList() const { return camVisibleList_; }
    const UavRing& CamDeferred() const { return camDeferred_; }
    const UavRing& CamArgsB() const { return camArgsB_; }
    const UavRing& CamVisibleListB() const { return camVisibleListB_; }
    const UavRing& CamCmds() const { return camCmds_; }
    const UavRing& CamCmdsB() const { return camCmdsB_; }
    const Ring& PerGroupVgCam() const { return perGroupVgCam_; }
    const CameraHzbParams& HzbParams() const { return camHzbParams_; }
    D3D12_CPU_DESCRIPTOR_HANDLE HzbPrevSrv() const { return camHzbPrevSrv_; }
    const Ring& TessyVgRun() const { return tessyVgRun_; }
    const Ring& TessyRunCmds() const { return tessyRunCmds_; }
    bool MergedPass(int pass) const { return cmdMerge_[pass]; } // A6: [passB] decided by the pass builders
    // N5: the camera row set's rows this frame -- tessy.camSplit per G-buffer PSO run, or the cluster view's one.
    std::uint32_t TessyCameraRows() const { return tessyGbufFrame_ ? tessyGbufRows_ * tessyCamSplit_ : 1u; }


    // Once per frame from SceneRenderer::DecideFrame, before the graph is built: the matrices,
    // the validity of the previous pyramid and the two pyramids' resources (prev = the previous
    // frame slot's, current = this frame's, rebuilt after pass A by Main_HzbA).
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
    // Texture streaming plan A6, the merged path: with raster.bindless the groups whose PSO is the
    // GBUFFER_BINDLESS permutation draw with ONE ExecuteIndirect per PSO from 64-byte commands
    // ({VBV, IBV, CBV(b2), CONSTANT(b0) = LOD, DRAW_INDEXED}). The CPU writes the static part of
    // every command per frame in PSO-sorted order (FillCommandsForFrame, from PrepareCullPass),
    // and a kernel pairs it with the cull's draw counts (RecordCommandExpand, after the camera
    // cull for pass A and after the camera post cull for pass B). Groups the merged path cannot take
    // (table PSOs, textureless materials) keep the per-group ExecuteIndirect.
    bool FillCommandsForFrame(Renderer* renderer, const std::vector<GroupGbuf>& groupGbuf);
    void RecordCommandExpand(Renderer* renderer, ID3D12GraphicsCommandList* cl, bool passB, const D3D12_CPU_DESCRIPTOR_HANDLE* cullUav);
    void RecordStats(bool passB, std::uint32_t mergedCalls, std::uint32_t mergedCmds, std::uint32_t perGroupDraws) const;
    // R19.7: the binders, moved from GpuScene (they read the scene through `scene`).
    CamCullPostDecisions PrepareCamCullPostPass(GpuScene& scene, RenderGraphPassContext& ctx);
    void RecordCamCullPost(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                           const CamCullPostDecisions& dec);
    // The registry has eligible objects and the camera rings: what Scene asks before switching on.
    bool GBufferIndirectReady(const GpuScene& scene) const;
    // The Main_GBuffer indirect pass body: the render targets are bound by the caller; one
    // ExecuteIndirect per virtual group in [vgBegin, vgEnd) with camera candidates, the group's
    // PSO/textures/surface params bound here. The pass fans the range out over worker lists.
    // Returns false when nothing could be recorded.
    // S5: `passB` draws the post cull's pair (the bad guesses of the main cull) instead of pass A's.
    bool RecordIndirectGBufferDraws(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                    D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe, std::uint32_t vgBegin,
                                    std::uint32_t vgEnd, bool passB = false);
    void RecordTessyGBufferDraws_(GpuScene& scene, Renderer* renderer, ID3D12GraphicsCommandList* cl,
                                  D3D12_GPU_VIRTUAL_ADDRESS viewCB, bool wireframe, std::uint32_t rowFirst,
                                  std::uint32_t slices);
    // R19.7: what GpuScene forwarded here (its readouts and the frame's switches), moved verbatim.
    // ---- Occlusion plan S4: the camera's indirect G-buffer -------------------------------------
    // The registry already holds every shadow caster's record (world, material params per submesh
    // slot since S4, wind) and bounds; the same cull tests them against the CAMERA frustum (slot
    // kMaxShadowViews of the frustum ring) into the camera's own args + visible list, and
    // Main_GBuffer's indirect pass draws one ExecuteIndirect per (group, camera LOD) with the
    // group's material bound by the CPU. An object is ELIGIBLE when every one of its submesh
    // slots has the indirect PSO and the same MaterialData as its group's first object (decided
    // at Rebuild, stamped on the object); the camera prepare drops eligible objects from the CPU
    // buckets on the frames this runs, so nothing draws twice. Per frame the cull also honours
    // the camera occlusion verdict (S3a) and the chunk mask (S1) through per-caster flags, and
    // draws a crossfading caster in BOTH LOD buckets (the CPU path's two draws).
    // Once per frame from Scene, BEFORE PrepareViews: run the indirect G-buffer this frame?
    void SetGBufferIndirect(bool on) { gbufferIndirectFrame_ = on; }
    bool GBufferIndirectThisFrame() const { return gbufferIndirectFrame_; }
    // Decided by PrepareCullPass: the main cull deferred against the previous pyramid this frame,
    // so Main_HzbA / Main_CamCullPost / Main_GBufferB run.
    bool CamHzbThisFrame() const { return camHzbThisFrame_; }
    // Tessy N5: the camera's G-buffer by clusters this frame, its verdict, and of the merged runs how many have a mesh
    // shader twin (the rest stay classic).
    bool TessyGBufferThisFrame() const { return tessyGbufFrame_; }
    const char* TessyGBufferVerdict() const { return tessyGbufVerdict_; }
    bool TessyCameraDagThisFrame() const { return tessyCamDagFrame_; } // N7d: the camera's runs took the DAG's cut
    // The camera's eye (xyz) and DAG threshold (w: pixels per unit at distance 1 over tessy.lodPixelError), every frame --
    // the cut the VSM clipmap pages take under tessy.vsmCameraCut (the SDSM partitions' under tessy.sunCut).
    const float* TessyDagCamThisFrame() const { return tessyDagCamFrame_; }
    std::uint32_t TessyGBufferRuns() const { return tessyGbufTwins_; }
    std::uint32_t TessyGBufferRunsTotal() const { return static_cast<std::uint32_t>(cmdRuns_.size()); }

private:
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
