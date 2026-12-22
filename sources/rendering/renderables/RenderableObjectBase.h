#pragma once

#include <cassert>
#include <cstddef> // offsetof: ObjectRenderState's field table (R7.1)
#include <cstdint>
#include <type_traits> // As<T>: the capability's owner (R7.3)
#include <vector>
#include <d3d12.h>

#include "core/math/AABB.h"
#include "core/math/Math.h"
#include "rendering/RenderLayers.h"
#include "rendering/core/RenderGraphPassContext.h" // R23.1: the pass context, not the graph
#include "core/threading/ThreadRole.h" // game thread plan G4: the game's switches and the render half's copies
#include <wrl/client.h> // ComPtr: Init's upload keep-alive (R23.1: no longer through RenderGraph.h)

class Renderer;
class Frustum;
class Mesh;

namespace render
{
    // Occlusion plan S6: true, on the calling thread, while a SHADOW view's queue is being
    // prepared (Scene::PrepareViewQueue). The camera-verdict accessors (CameraOccluded, the chunk
    // camera mask) assert on it in Debug: shadows never consult camera occlusion (plan §2.5).
    inline thread_local bool g_preparingShadowView = false;
}

// One ray-traced instance's geometry + material, gathered for the TLAS/bindless
// table (S9/S10). albedoTex is null when the renderable has no albedo texture
// (then baseColor is the flat color); albedoSrv is a CPU SRV handle to copy into
// the bindless heap.
struct RtInstanceDesc
{
    Mesh* mesh = nullptr;
    Math::mat4 world;
    ID3D12Resource* albedoTex = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE albedoSrv{};
    ID3D12Resource* mrTex = nullptr;       // metal/rough texture (null = use flat metalRough)
    D3D12_CPU_DESCRIPTOR_HANDLE mrSrv{};
    uint32_t albedoGen = 0;                // Texture2D::GetSrvGeneration (texture streaming A2)
    uint32_t mrGen = 0;
    Math::float4 baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
    Math::float2 metalRough{ 0.0f, 1.0f }; // x=metallic, y=roughness (flat fallback when no MR texture)
    bool mrMultiply = false;               // true = MR texture * metalRough; false = texture override
    // Part C alpha test: >= 0 marks the geometry MASKED — its BLAS entries are built non-opaque
    // and RT candidate hits are kept only when baseColor.a * albedo.a >= alphaCutoff (the raster
    // clip rule). < 0 = opaque geometry, zero traversal cost added.
    float alphaCutoff = -1.0f;
    // UE Cast Shadow: false keeps the instance out of shadow rays (its TLAS mask lacks rt::kInstanceMaskShadow) while
    // reflections still see it.
    bool castsShadow = true;
};
class Camera;
class Material;
class MaterialData;
class Mesh;
class RenderableObject;
class RenderableObjectBase;
namespace worldlinks { void Changed(RenderableObjectBase& object, std::uint8_t links); } // R7.2: ObjectWorldLinks.h

// Architecture plan R7.3: a class that answers As<Class>() (RenderableObjectBase::QueryCapability) -- its tag (one address
// a class, no central list of types) and its name as the owner of that tag (As<T> refuses a T whose tag is a base's).
// Not const: the tag IS its address, and the linker's /OPT:ICF may give identical read-only data one address -- two
// classes would then answer each other's As<T>, a static_cast to the wrong type. Writable data is never folded (the
// reconciliation of 2026-11-30; LLVM's `static char ID` is the same idiom).
#define TC_RENDERABLE_CAPABILITY(Class) \
    using CapabilityOwner = Class;      \
    static inline char kCapabilityTag = 0

enum class SceneObjectSyncReason
{
    Frame,
    LevelLoad,
    RuntimeSpawn,
    EditorSpawn,
};

// A renderable's "draw identity": two OPAQUE draws with the same key are interchangeable —
// same geometry (mesh), pipeline state (material = PSO + root sig, 1:1 with the PSO here),
// and textures (materialData). The queue sorts by it (group identical pipeline state for the
// bind cache) and collapses equal-key runs into one instanced draw. Expressing it as one
// value makes "these draws are identical" correct-by-construction — the Step 4 wrong-texture
// bug was a hand-assembled key that omitted materialData.
struct RenderBatchKey
{
    Mesh*         mesh = nullptr;
    Material*     material = nullptr;     // PSO + root signature
    MaterialData* materialData = nullptr; // textures

    bool operator==(const RenderBatchKey& o) const
    {
        return mesh == o.mesh && material == o.material && materialData == o.materialData;
    }
    bool operator!=(const RenderBatchKey& o) const { return !(*this == o); }
    bool operator<(const RenderBatchKey& o) const
    {
        if (material != o.material) { return material < o.material; }
        if (mesh != o.mesh) { return mesh < o.mesh; }
        return materialData < o.materialData;
    }
};

// Architecture plan R7.1: what the render half reads of an object, in one place -- written only at the hand-over
// (SyncSwitchesToRender, SyncSceneState: Scene::Sync) or with the render half parked. The game's copies -- the
// visibility (gameVisible_), RenderableObject's position (pos_) and shadow switch (gameCastsShadow_) -- are what the
// editor, the buoyancy and the game write at any time; --rt-audit hashes every field here (kObjectRenderStateFields).
// The flags first: the queues read IsVisible() of every object every frame (SceneRenderQueue::Bucketize, BucketizeCull),
// and behind the two matrices and the position it lay at the object's byte ~170, two cache lines past the vptr and the
// layer mask the same loop reads -- R7.1 made BucketizeCull 0.004 -> 0.007 ms on wind_test that way (architecture plan,
// the reconciliation of 2026-11-30). The field table below goes by offsetof: the order is free.
struct ObjectRenderState
{
    bool visible = true;     // IsVisible: the queues, the casters, RT
    bool castsShadow = true; // RenderableObject's shadow switch (CastsShadow)
    bool moved = false;      // the model matrix moved this frame (RenderableObject::MovedThisFrame, Step 7)
    Math::float3 position{}; // the position as the hand-over took it (RenderableObject::GetRenderPosition)
    Math::mat4 model;        // as the frame draws it: the authored S*R*T with the render offset (RenderableObject)
    Math::mat4 prevModel;    // last frame's: the motion vectors
};

// R7.1: ObjectRenderState's fields by name -- what --rt-audit hashes one by one (Scene::HashFrozenState) and its
// self-test writes in turn (RenderableObjectBase::ScribbleRenderStateForAudit). A field added above comes here too.
struct ObjectRenderStateField
{
    const char* name;
    std::size_t offset;
    std::size_t size;
};
inline constexpr ObjectRenderStateField kObjectRenderStateFields[] = {
    { "model matrix", offsetof(ObjectRenderState, model), sizeof(Math::mat4) },
    { "previous model matrix", offsetof(ObjectRenderState, prevModel), sizeof(Math::mat4) },
    { "render position", offsetof(ObjectRenderState, position), sizeof(Math::float3) },
    { "visibility", offsetof(ObjectRenderState, visible), sizeof(bool) },
    { "cast shadow", offsetof(ObjectRenderState, castsShadow), sizeof(bool) },
    { "moved this frame", offsetof(ObjectRenderState, moved), sizeof(bool) },
};
inline constexpr std::size_t kObjectRenderStateFieldCount = sizeof(kObjectRenderStateFields) / sizeof(kObjectRenderStateFields[0]);

class RenderableObjectBase
{
public:
    RenderableObjectBase() = default;
    virtual ~RenderableObjectBase() noexcept = default;
    // The object leaves the world now, its GPU resources later (Scene::RetireRemovedObject, R16.10): every registration
    // its destructor would drop (physics, buoyancy, water mask, night lamps) goes here, at the removal, so the world's
    // ForgetRemoved sees it; the destructor, run once the GPU has finished the frames that read the object, then finds
    // nothing left to unregister. Called once, on the game half, with the render thread parked.
    virtual void DetachFromWorld() {}
    virtual void Init(Renderer* renderer, ID3D12GraphicsCommandList* uploadCmdList, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive) = 0;
    virtual void Tick(float /*dt*/) = 0;
    virtual void PostTick(float /*dt*/) {}
    virtual void SyncSceneState(SceneObjectSyncReason reason) { (void)reason; }
    // viewCB: GPU VA of the per-pass shared view/frame constant buffer bound at b1
    // (camera matrices for the gbuffer/transparent pass, light viewProj for shadows).
    virtual void Render(Renderer* renderer, ID3D12GraphicsCommandList* cl, const Camera& camera, D3D12_GPU_VIRTUAL_ADDRESS viewCB) = 0;
    // The selection outline's stencil draw (render::kSelectionOutline; SceneRenderer draws it for the selected objects).
    virtual void RenderSelectionStencil(Renderer* renderer, ID3D12GraphicsCommandList* cl, Material* material, const Camera& camera)
    {
        (void)renderer;
        (void)cl;
        (void)material;
        (void)camera;
    }
    virtual void ExecuteCompute(Renderer* renderer, ID3D12GraphicsCommandList* cl) { (void)renderer; (void)cl; }
    // Barrier plan step 5: register the states ExecuteCompute will transition to, in body order.
    // Over-registering costs a redundant barrier; MISSING one is a silent corruption, so mirror
    // the union of reachable branches, not the exact path.
    //
    // pass-flow S7b: RETURNS whether this object's compute will record anything this frame. The
    // Main_ObjectCompute builder collects exactly the objects that answer true and the record body
    // runs THAT list, so the two walks cannot select differently — the pass used to walk the whole
    // scene twice and rely on the two filters agreeing. Default false: an object whose compute
    // records nothing transitions nothing and is skipped by both sides.
    virtual bool PrepareCompute(RenderGraphPassContext& ctx) { (void)ctx; return false; }
    // Async-compute step 9: does this object's ExecuteCompute produce something `Main_ShadowCull`
    // consumes? The object-compute pass is split on this answer, because the two halves have
    // completely different slack: a shadow-cull input must finish two passes later, while the ocean
    // and particle sims are not read until Main_Transparent at the end of the frame — so only the
    // second half can ever move to the async queue.
    //
    // A dedicated question rather than reusing IsGpuInstancedCaster(): that one means "casts
    // shadows through GPU instancing", which happens to be true of the same class today but is a
    // statement about DRAWING. Tying the compute split to it would silently mis-split the moment
    // the two stop coinciding.
    virtual bool ComputeFeedsShadowCull() const { return false; }
    // Same contract for the graphics side: the states Render transitions to. Each pass that
    // draws objects walks its own half of the scene (opaque vs transparent) calling this.
    virtual void PrepareRender(RenderGraphPassContext& ctx) { (void)ctx; }
    // lod: per-pass LOD floor (Step 6 — e.g. the shadow cascade index); clamped to available LODs.
    // `chunkCameraLods`: a CHUNKED mesh's submeshes draw at their per-chunk CAMERA tiers instead of
    // `lod` — pass true ONLY from actual shadow views that want caster == receiver (the Legacy CSM
    // cascades). Data bakes that happen to reuse this entry point (the ocean's shore-depth/SDF
    // top-down renders) MUST leave it false: they need STABLE, camera-independent geometry, and
    // feeding them camera tiers made the baked waterline change with every camera move — the
    // "ocean blinks with wetness on" bug (2026-08-21).
    // `chunkCullFrustum` (occlusion plan S1): the caller's cull volume -- a chunked mesh skips the
    // chunks whose world box misses it, tested ON THE SPOT (never the camera's mask: a chunk behind
    // the camera still casts into the cascade). Null = draw every chunk; only the Legacy CSM
    // cascade loops pass one (their `view.frustum`, the S14 accurate volume).
    // `linearDepth` (local-light plan S4): a spot / point-face view with a LINEAR depth -- draw with the shadow
    // material's LinearDepthVariant, whose pixel shader writes it. Only Pass_SpotShadows / Pass_PointShadows / the cache
    // fill pass true, with the viewCB BuildSpotShadowViewCB / BuildPointShadowViewCB built for it.
    virtual void RenderShadow(Renderer* renderer, ID3D12GraphicsCommandList* cl, const mat4& lightView, const mat4& lightProj, D3D12_GPU_VIRTUAL_ADDRESS viewCB, UINT lod = 0, bool chunkCameraLods = false, const Frustum* chunkCullFrustum = nullptr, bool linearDepth = false) = 0;
    virtual bool IsTransparent() const = 0;
    // B6.1. UE split their forward surfaces by exactly this: SingleLayerWater writes depth, is in the
    // depth buffer when the screen-space fog pass runs, and is fogged BY that pass -- there is no fog
    // code in SingleLayerWaterShading.ush at all. Translucency does not write depth, draws AFTER the
    // fog, and fogs itself per material. A transparent object that writes depth and does not blend is
    // our water, and it must draw in Main_Transparent; everything else draws in Main_Translucent.
    virtual bool IsDepthWritingTransparent() const { return false; }
    // Glass as a SHADING MODEL (MaterialData::IsThinTranslucent): an OPAQUE object some of whose material
    // slots are glass. It stays in the opaque buckets for those slots' opaque halves and is ALSO drawn
    // by Main_Translucent (Scene::PrepareView adds it to translucentComplex), where RenderObjectBatch calls
    // RenderTranslucent instead of Render. A transparent object's RenderTranslucent is its Render.
    virtual bool HasTranslucentSlots() const { return false; }
    // The material slots one sees straight through (glass with no opaque texel: GBufferRenderable::SlotIsGlassOnly). The
    // water mask's lid closes a basin with them (ocean/WaterMask).
    virtual void SeeThroughSlots(std::vector<int>& out) const { out.clear(); }
    virtual void RenderTranslucent(Renderer* renderer, ID3D12GraphicsCommandList* cl, const Camera& camera,
                                   D3D12_GPU_VIRTUAL_ADDRESS viewCB)
    {
        Render(renderer, cl, camera, viewCB);
    }
    virtual bool IsSimpleRender() const = 0;
    // Editor: does the viewport ray-vs-bounds pick consider this object? False for helpers that
    // have no solid surface (e.g. particle emitters, whose swept culling AABB is huge and would
    // hijack drag-drop placement raycasts / click selection). Such objects are selected via the
    // outliner instead.
    virtual bool IsRaycastPickable() const { return true; }
    // RT/SSR (S15b): true only for renderables that SAMPLE the off-screen glass reflection
    // (glass / TransparentStaticMesh). The glass-reflection G-buffer prepass rasterizes only
    // these — NOT every transparent object (e.g. the ocean has its own reflection path and
    // would otherwise flood the glass G-buffer) -- and, through RenderGlassReflection, the glass
    // material slots of objects with HasTranslucentSlots (2026-12-05).
    virtual bool UsesGlassReflection() const { return false; }
    // Those glass slots' nearest surface into the glass-reflection G-buffer (Pass_GlassReflGbuffer: its normal target
    // and depth bound; viewCB = a GlassView of the main view). Nothing for an object without glass slots.
    virtual void RenderGlassReflection(Renderer* /*renderer*/, ID3D12GraphicsCommandList* /*cl*/,
                                       D3D12_GPU_VIRTUAL_ADDRESS /*viewCB*/) {}
    virtual bool CastsShadow() const = 0;

    // Rung 0 (Step 6): true for casters whose shadow can't be one entry in the per-caster
    // indirect instance buffer — i.e. GPU-instanced objects (one object → many GPU-driven
    // instances). Such casters are excluded from the GPU cull / ExecuteIndirect path and keep
    // drawing through their own RenderShadow even when indirect shadows are enabled.
    virtual bool IsGpuInstancedCaster() const { return false; }
    // An InstancedDrawBatch (As<InstancedDrawBatch>, R7.3) is the queue's stand-in for a run of identical objects: a count
    // of queue ENTRIES sees one where there are InstanceCount() casters; anything that counts casters has to look through it.

    // GI→VSM (Step 1): access to a GPU-instanced caster's own per-instance transform buffer, so
    // the GI-scatter compute can fold each instance into the consolidated GpuScene caster
    // set (unified DEFAULT-heap path). GetInstanceCasterSrv is a CPU SRV handle to that
    // StructuredBuffer<InstanceData>; GetInstanceCasterCount is its instance count. Meaningful
    // only for IsGpuInstancedCaster() objects; default null/0 (dormant — no consumer yet).
    virtual D3D12_CPU_DESCRIPTOR_HANDLE GetInstanceCasterSrv() const { return {}; }
    virtual UINT GetInstanceCasterCount() const { return 0; }
    // Occlusion plan S1: how many of those instances the CAMERA pass will draw this frame (after the
    // per-instance frustum test in SelectLod). Shadows keep casting all of them -- the caster count
    // above stays the truth for every shadow view. Read by the visibility counters only.
    virtual UINT GetCameraInstanceCount() const { return GetInstanceCasterCount(); }
    // The instance-caster buffer resource itself, so the GI-scatter pass can transition it to a
    // shader-read state at the call site. Null for non-GPU-instanced casters.
    virtual ID3D12Resource* GetInstanceCasterResource() const { return nullptr; }

    // Rung 1 (Step 10) foundation: does this caster ever move at runtime? Static casters can be
    // cached in a shadow atlas and re-rendered only on invalidation; dynamic ones re-render each
    // frame. Default static; movers (rotating/animated/GPU-driven) override. Content-based:
    // editor moves of a "static" object are caught separately by MovedThisFrame() + the scene's
    // static-set version (Step 11), so this stays about intrinsic motion, not editor state.
    // No consumer yet (Rung 1 caching / Rung 2 page invalidation will use it).
    virtual bool IsDynamicCaster() const { return false; }

    virtual void OnMaterialHotReload(Renderer* renderer) {}

    // Step 6: choose this object's camera/gbuffer LOD for the frame. Called once per visible
    // object in Scene::PrepareViews (NOT during recording) so the per-object/per-instance
    // state (incl. hysteresis) is updated outside the parallel record. Render() just reads it.
    // Shadow LOD is the cascade index, chosen per-pass by the renderer — not here.
    // `cameraFrustum` (occlusion plan S1): the camera view's cull frustum -- the same planes the
    // object-level cull just passed this object through -- for the finer tests below the object:
    // per terrain chunk (RenderableObject) and per GI instance (GpuInstancedModels).
    virtual void SelectLod(const Camera& /*camera*/, const Frustum& /*cameraFrustum*/) {}
    virtual unsigned int GetCameraLod() const { return 0u; }
    // Dithered LOD crossfade weight chosen with the tier in PrepareViews: 0 = solid at
    // GetCameraLod(); in (0,1) = that tier fades OUT and tier+1 fades IN with this weight
    // (both draws recorded — see RenderableObject::Render / InstancedDrawBatch).
    virtual float GetCameraLodFade() const { return 0.0f; }

    // Draw identity for opaque sorting + instanced-run grouping (Step 3/4). Default empty key
    // (mesh-less / transient renderables sort together). See RenderBatchKey above.
    virtual RenderBatchKey BatchKey() const { return {}; }

    // Architecture plan R7.3: what this object is beyond the base -- one question for every type (a capability), asked by
    // the tag of the class that answers (TC_RENDERABLE_CAPABILITY): As<RenderableObject>(), As<OceanRenderable>(),
    // As<ParticleEmitterObject>() (the editor's inspector), As<InstancedDrawBatch>() (the queue's stand-in for a run of
    // identical objects: anything that counts casters looks through it), As<IInstanceable>() (Step 4/5c: auto-instancing,
    // non-null only with a CPU-instanced shader variant; a run sharing BatchKey() that all answer collapses into one
    // DrawInstanced per pass) ... -- null when it is not one. The engine forbids dynamic_cast; the base names none of the
    // types (seven As* families named them before, the ocean's and the particles' among them).
    virtual void* QueryCapability(const void* tag) { (void)tag; return nullptr; }
    template <class T>
    T* As()
    {
        static_assert(std::is_same_v<typename T::CapabilityOwner, T>, "As<T>: T answers no capability of its own (TC_RENDERABLE_CAPABILITY)");
        return static_cast<T*>(QueryCapability(&T::kCapabilityTag));
    }
    template <class T>
    const T* As() const
    {
        static_assert(std::is_same_v<typename T::CapabilityOwner, T>, "As<T>: T answers no capability of its own (TC_RENDERABLE_CAPABILITY)");
        return static_cast<const T*>(const_cast<RenderableObjectBase*>(this)->QueryCapability(&T::kCapabilityTag));
    }

    virtual const AABB& GetWorldBounds() const
    {
        static const AABB kInvalidBounds = AABB::Empty();
        return kInvalidBounds;
    }

    // RT (S5/S10): if this renderable is a single mesh placed by a CPU world
    // matrix, fill `out` (mesh, world, and material albedo/base color) and return
    // true. Instanced/GPU-driven, transformless or transparent renderables return
    // false (excluded from the ray-tracing TLAS for now — S13 defines their handling).
    virtual bool GetRtInstance(RtInstanceDesc& out) const
    {
        (void)out;
        return false;
    }

    // RT: append every ray-traced instance of this renderable to `out`, returning
    // the count added. Default: the single instance from GetRtInstance (covers all
    // single-mesh objects). GPU-instanced renderables (S14) override this to emit one
    // entry per instance (same mesh/material, per-instance world matrix).
    virtual size_t GetRtInstances(std::vector<RtInstanceDesc>& out) const
    {
        RtInstanceDesc d{};
        if (GetRtInstance(d)) { out.push_back(d); return 1; }
        return 0;
    }

    uint32_t GetRenderLayerMask() const { return renderLayerMask_; }
    void SetRenderLayerMask(uint32_t mask) { renderLayerMask_ = mask; }
    void SetRenderLayer(RenderLayer layer) { renderLayerMask_ = RenderLayerMask(layer); }
    void AddRenderLayer(RenderLayer layer) { EnableLayer(renderLayerMask_, layer); }
    void RemoveRenderLayer(RenderLayer layer) { DisableLayer(renderLayerMask_, layer); }

    // The editor's id of this object (what the object-id channel writes, what the selection names); 0 for a runtime
    // object. A build without the editor has the level file's (the loader sets it), 0 where the file gives none: the game
    // knows a level object by it (World::ShowLevelObjects).
    void SetEditorObjectId(std::uint64_t id) { editorObjectId_ = id; }
    std::uint64_t GetEditorObjectId() const { return editorObjectId_; }

    // R7.1: the render half's copy of this object, whole (ObjectRenderState).
    const ObjectRenderState& RenderState() const { return render_; }
    // R7.2 (ObjectWorldLinks.h): the modules that keep something of this object -- a bit each, set and cleared by the
    // module (ocean::watermask::Set, ...); the object tells them when it leaves the world.
    std::uint8_t WorldLinks() const { return worldLinks_; }
    bool WorldLinked(unsigned bit) const { return (worldLinks_ & (1u << bit)) != 0u; }
    void LinkToWorld(unsigned bit, bool on)
    {
        worldLinks_ = static_cast<std::uint8_t>(on ? (worldLinks_ | (1u << bit)) : (worldLinks_ & ~(1u << bit)));
    }
    // --rt-audit-selftest (R7.1): a game-half write into field `field` of the frozen copy (kObjectRenderStateFields)
    // while the render thread draws -- what the audit must report by its name. A flag flips; a matrix or the position
    // moves a millimetre up. The next hand-over writes the field again.
    void ScribbleRenderStateForAudit(std::size_t field)
    {
        switch (field % kObjectRenderStateFieldCount)
        {
        case 0: render_.model.m._42 += 0.001f; break;
        case 1: render_.prevModel.m._42 += 0.001f; break;
        case 2: render_.position.y += 0.001f; break;
        case 3: render_.visible = !render_.visible; break;
        case 4: render_.castsShadow = !render_.castsShadow; break;
        default: render_.moved = !render_.moved; break;
        }
    }

    // Visibility: hidden objects are skipped during bucketization (not drawn in
    // any view) but stay in the scene. Default visible. Used by the editor's
    // "enabled" toggle.
    //
    // Game thread plan G4: two copies. The GAME's (SetVisible / IsVisibleGame: the editor, buoyancy) and the render
    // half's (IsVisible: the queues, the casters, RT), which takes the game's at the hand-over (SyncSwitchesToRender,
    // Scene::Sync) -- and at once while the render half is parked or at the hand-over, so a parked caster rebuild sees
    // the edit it was parked for.
    bool IsVisible() const { return render_.visible; }
    bool IsVisibleGame() const { return gameVisible_; }
    void SetVisible(bool visible)
    {
        const bool changed = gameVisible_ != visible;
        gameVisible_ = visible;
        if (threading::GameParkedOrSync()) { render_.visible = visible; }
        if (changed && worldLinks_) { worldlinks::Changed(*this, worldLinks_); } // R7.2c: a hidden object has no body
    }
    // The game's switches (visibility, a mesh's shadow switch) into the render half's copies.
    virtual void SyncSwitchesToRender() { render_.visible = gameVisible_; }
    // The game's view of the shadow switch (the editor's commands); types that never cast say false in both.
    virtual bool CastsShadowGame() const { return CastsShadow(); }

    // Occlusion plan S4: this object's G-buffer draws come out of the GPU registry's indirect
    // path (GpuScene decides at Rebuild: every submesh slot's material matches its group's).
    // The camera prepare drops such objects from the CPU buckets on frames the indirect path runs.
    bool GBufferIndirect() const { return gbufferIndirect_; }
    void SetGBufferIndirect(bool on) { gbufferIndirect_ = on; }
    // The object's place in the GPU scene's caster table: its first caster id + 1, 0 = none (GpuScene::Rebuild stamps every
    // object of the scene). UpdateForFrame compares it with the place its walk finds the object at: an object added, taken
    // out or reordered shows, whatever the counts say. A hidden object that has a place keeps it (GpuScene.cpp, IsCaster).
    // The render half's, as the flag above.
    std::uint32_t CasterPlace() const { return casterPlace_; }
    void SetCasterPlace(std::uint32_t firstIdPlusOne) { casterPlace_ = firstIdPlusOne; }
    // S4: last verdict of the camera occlusion history (S3a) for the WHOLE object, written by
    // Scene::ApplyOcclusion on the frames it runs; the registry copies it into the GPU cull's
    // per-caster camera flags so the indirect path culls what the CPU path culled.
    // Occlusion plan S6: the camera's verdict is the CAMERA's. A shadow view's prepare runs under
    // render::g_preparingShadowView (per thread; Scene::PrepareViewQueue), and reading the verdict
    // there asserts in Debug -- the UE rule (plan §2.5): no shadow view consults camera occlusion.
    bool CameraOccluded() const
    {
        assert(!render::g_preparingShadowView && "S6: a shadow view read the camera's occlusion verdict");
        return cameraOccluded_;
    }
    void SetCameraOccluded(bool occluded) { cameraOccluded_ = occluded; }
    // S4: the camera's CPU frustum cull kept this object in frame `frame` (stamped by the camera
    // prepare). The registry offers the GPU camera cull only these -- an object outside the CPU
    // frustum carries stale verdicts and would only cost an empty ExecuteIndirect per group.
    void MarkCameraVisible(std::uint64_t frame) { cameraVisibleFrame_ = frame; }
    bool CameraVisibleAt(std::uint64_t frame) const { return cameraVisibleFrame_ == frame; }

protected:
    uint32_t renderLayerMask_ = RenderLayerMask(RenderLayer::Default);
    std::uint32_t casterPlace_ = 0; // CasterPlace: here it fills the padding, on the line every walk reads
    std::uint64_t editorObjectId_ = 0;
    std::uint64_t cameraVisibleFrame_ = ~0ull;
    ObjectRenderState render_; // R7.1: the render half's copy (RenderState)
    std::uint8_t worldLinks_ = 0; // R7.2: the modules that keep something of this object (ObjectWorldLinks.h), a bit each
    bool gameVisible_ = true; // the game's
    bool gbufferIndirect_ = false;
    bool cameraOccluded_ = false;
};
