#pragma once

#include <atomic>

#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/IInstanceable.h"
#include "rendering/lighting/NightLamps.h"
#include "materials/MaterialData.h"

class GBufferRenderable : public RenderableObject, public IInstanceable
{
public:
    GBufferRenderable(const std::string& matPreset,
        const std::string& inputLayout,
        const std::wstring& graphicsShader);
    ~GBufferRenderable() override;
    void DetachFromWorld() override; // RenderableObject's, and the night lamps

    void Init(Renderer* renderer,
        ID3D12GraphicsCommandList* uploadCmdList,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive) override;
    // Game thread plan G4c: the transform's hand-over plus the material params' (SyncMaterialsToRender).
    void SyncSceneState(SceneObjectSyncReason reason) override;

    // R7.3: As<GBufferRenderable>(), and As<IInstanceable>() while an instanced shader variant was built at Init (the
    // default gbuffer shader; B2b: multi-slot objects instance too -- their variant carries INSTCB_SLOT_PARAMS and the
    // batch loops submeshes, InstancedDrawBatch::RecordInstanced).
    TC_RENDERABLE_CAPABILITY(GBufferRenderable);
    void* QueryCapability(const void* tag) override
    {
        if (tag == &kCapabilityTag) { return static_cast<void*>(this); }
        if (tag == &IInstanceable::kCapabilityTag)
        {
            return instancedGraphicsMaterial_ ? static_cast<void*>(static_cast<IInstanceable*>(this)) : nullptr;
        }
        return RenderableObject::QueryCapability(tag);
    }

    // A counter the GPU-side instance mirror watches, bumped by every mutable path into
    // `matParamses_` below.
    //
    // WHY IT HAS TO EXIST. `GpuScene::UpdateForFrame` re-fills a caster's
    // `InstancePerObject` only when the object MOVED -- "the move signal tracks transform changes,
    // which is all a depth-only shadow entry depends on", as its Step 7 says. That was true while
    // that buffer fed shadows alone. Occlusion plan S4 then pointed the INDIRECT G-BUFFER at the
    // same buffer, and a camera entry is not depth-only: it carries baseColor, metalRough,
    // texFlags, mrMultiply and emissive. So a material edit on a standing object was never
    // re-uploaded and simply did not appear -- the owner reported it as "Use MR Texture / Metallic
    // stopped working at runtime", and confirmed the tell: nudge the mesh and the edit pops in.
    //
    // A VERSION AND NOT A DIRTY FLAG, because the reader is per-frame and per-ring-region: a flag
    // would have to be cleared by whoever read it first and the other regions would miss it, which
    // is the same shape as the bug it fixes.
    std::uint32_t MaterialContentVersion() const
    {
        return materialContentVersion_.load(std::memory_order_relaxed);
    }

    // Slot-0 ("legacy single material") accessors — the factory/editor write these.
    MaterialParams& MaterialParamsRef()
    {
        instanceSlotsCompatibilityKey_.store(0, std::memory_order_relaxed);
        materialContentVersion_.fetch_add(1, std::memory_order_relaxed);
        paramsDirty_ = true;
        return matParamses_[0];
    }
    const MaterialParams& MaterialParamsRef() const { return matParamses_[0]; }
    // Game thread plan G4c: the render half's copy of slot 0's params (RT's instance albedo and the like).
    const MaterialParams& RenderMaterialParams() const
    {
        return RenderParams()[0];
    }

    // Fields explicitly supplied by the effective object JSON. Material-file defaults are merged
    // per field during Init, so overriding roughness does not accidentally discard emissive, tint,
    // UV transform, or other unrelated defaults from the selected material.
    enum class MaterialParamField : uint32_t
    {
        TexOffsScale = 1u << 0,
        NormalStrength = 1u << 1,
        UseMR = 1u << 2,
        EmissiveColor = 1u << 3,
        EmissiveStrength = 1u << 4,
        MetalRough = 1u << 5,
        // A flat tint multiplied into the albedo. The field has been in MaterialParams all
        // along and reaches the shader every frame (GBufferRenderable.cpp), but nothing
        // could mark it as authored per-object, so no level could set it and the command
        // bar answered "покрась пальмы в красный" with needs_api -- twice, which in this
        // project's own reading is a feature rather than a mood.
        BaseColor = 1u << 6,
        // The albedo TEXTURE switched off per object, so baseColor alone is the colour -- a flat
        // material, what a chrome or a painted test sphere needs (setSurface `albedo`).
        UseAlbedo = 1u << 7
    };
    void MarkMaterialParamOverride(MaterialParamField field)
    {
        materialParamOverrideMask_ |= static_cast<uint32_t>(field);
    }

    // W3: per-object wind sway strength (0 = rigid). Set pre-Init by the factory from the level
    // JSON "windStrength"; ResolveMaterialSlots writes it UNIFORMLY into every slot's MaterialParams
    // so all submeshes of a tree sway in lockstep (it is NOT a per-slot override). A post-Init call
    // (the editor inspector) re-propagates to every slot itself for the same lockstep reason —
    // touching only slot 0 would sway the fronds while the bark stands still.
    void SetWindStrength(float w)
    {
        windStrength_ = w;
        for (MaterialParams& mp : matParamses_) { mp.windStrength = w; }
        paramsDirty_ = true;
        // Writes matParamses_ without going through MaterialParamsRef, so it owes the bump itself.
        // The wind-fade check in Step 7 does NOT cover this: that one watches the camera DISTANCE
        // fade and only while `g_windFadeEnd > g_windFadeStart`.
        materialContentVersion_.fetch_add(1, std::memory_order_relaxed);
    }
    float GetWindStrength() const { return windStrength_; }

    // Plan L: a glowing mesh (a bulb, a lit window) that comes on at night -- the level object's "onAt"
    // (NightLamps.h). Anything but Always registers it with NightLamps, which sets the emissive scale each frame.
    void SetLampSwitch(LampSwitch lampSwitch);
    LampSwitch GetLampSwitch() const { return lampSwitch_; }
    // J5: the label the player buys its glow by (the level object's "unlock", NightLamps.h); 0 = none. A label registers
    // it with NightLamps too, whatever its switch.
    void SetLampLabel(LampLabel label);
    LampLabel GetLampLabel() const { return lampLabel_; }
    // Every slot's emissive times this (1 = as authored). A change bumps the material version (the GPU instance
    // mirror re-uploads) and the slot identity (a multi-slot batch shares its lead's slot params), so the
    // frames it does not change cost nothing.
    void SetEmissiveScale(float scale);
    float InstanceEmissiveScale() const override { return renderEmissiveScale_; } // G4c: as Sync took it
    // True when any slot glows at all -- the Inspector offers the switch only then.
    bool HasEmissive() const;

    // Per-ASSET wind tuning (mesh.json, overridable per object in the level JSON).
    // windTrunkStiffness divides the main bend: >1 stiffer trunk, <1 whippier.
    // windFoliage is one weight PER MATERIAL SLOT (0 = woody, 1 = leaves). Left empty, each slot
    // falls back to its alpha-mask flag - right for cutout leaves, but it misses OPAQUE foliage
    // slots (the staged palm's frond bases are opaque), which is why the explicit list exists.
    void SetWindTrunkStiffness(float s) { windTrunkStiffness_ = s; }
    float GetWindTrunkStiffness() const { return windTrunkStiffness_; }
    // WORLD metres of arc that the baked COLOR_0.b == 1 stands for. The shader bounds a leaf's
    // streaming by this so the leaf never outruns its own length. 0 when the mesh has no wind bake.
    // Uses the largest axis scale: it is a length along the leaf, and over-estimating it only
    // loosens the bound, whereas under-estimating would visibly stiffen the foliage.
    float GetWindLeafScaleWorld() const;
    // W8: windStrength after the distance fade. Every path that feeds the sway — the per-object CB,
    // the instanced array, the shadow CB, the GI scatter — must use THIS, not the raw material
    // value, or the tree and its shadow fade by different amounts and the shadow detaches.
    float EffectiveWindStrength(float rawWindStrength) const;
    void SetWindFoliageWeights(std::vector<float> w) { windFoliageWeights_ = std::move(w); }
    // Resolved foliage weight of a material slot (slot 0 when the index is out of range).
    // GpuScene uses this to give each per-slot caster id its own weight.
    float FoliageForSlot(size_t slot) const
    {
        const std::vector<MaterialParams>& params = RenderParams();
        if (params.empty()) { return 0.0f; }
        return params[slot < params.size() ? slot : 0].windFoliage;
    }

    MaterialData* GetMaterialData() const { return matDatas_.empty() ? nullptr : matDatas_[0].get(); }

    // OBJECT-LEVEL SURFACE EDITS REACH EVERY SLOT (2026-10-28). They wrote MaterialParamsRef(), slot 0, and nothing
    // else: on a multi-material mesh (the tent: sticks, ropes, cloth) the Inspector's Normal Strength / Metallic /
    // Roughness and MCP setSurface changed the sticks and reported success. Each setter writes all slots (as the
    // level's object keys now merge into all of them, MergeMaterialDefaults); a texture switch is honoured only where
    // that slot's material has the texture. Reading stays MaterialParamsRef() -- slot 0 carries the same values.
    void SetObjectTexOffsScale(const Math::float4& v);
    void SetObjectNormalStrength(float strength);
    void SetObjectUseMR(bool on);
    void SetObjectUseAlbedo(bool on);
    void SetObjectMetalRough(const Math::float2& metalRough);
    void SetObjectBaseColorRgb(const Math::float3& rgb); // alpha stays each slot's own

    // B2: material slots (submesh i draws with slot subs[i].materialSlot). Single-slot objects
    // behave exactly as before.
    size_t SlotCount() const { return matDatas_.size(); }
    MaterialData* GetMaterialDataForSlot(size_t slot) const
    {
        return slot < matDatas_.size() ? matDatas_[slot].get() : nullptr;
    }
    // Params for the submesh currently being recorded (slot 0 outside the multi-slot loop) —
    // read by the uniform binder when filling b0.
    const MaterialParams& CurrentDrawParams() const
    {
        return DrawParamsForSlot(currentDrawSlot_);
    }
    // Local-light plan S8: a slot's params by number -- the SHADOW passes record views in parallel, so their per-submesh
    // loop passes the slot instead of setting currentDrawSlot_ (which belongs to the camera's one G-buffer draw).
    const MaterialParams& DrawParamsForSlot(size_t slot) const
    {
        const std::vector<MaterialParams>& params = RenderParams();
        return params[slot < params.size() ? slot : 0];
    }
    // Pre-Init only: per-slot preset names from level JSON ("materials": [...]); "auto" = glTF.
    void SetSlotPresets(std::vector<std::string> presets)
    {
        if (!presets.empty()) { slotPresets_ = std::move(presets); }
    }

    // Resolved per-slot material name (the level/mesh-asset "materials" that produced this slot,
    // with the object's own override already folded in by ResolveMeshAsset); "auto" for a glTF
    // slot with no explicit preset. The editor Inspector shows this so a slot's *effective*
    // material — e.g. one promoted via the Mesh Editor's "Save as material", which lives on the
    // mesh asset and never touches the object's own JSON — displays correctly.
    std::string SlotPreset(size_t slot) const
    {
        return slot < slotPresets_.size() ? slotPresets_[slot] : std::string("auto");
    }

    // B2: multi-slot objects draw per-submesh (own CB slice + SRV table + ranged draw each).
    void Render(Renderer* renderer, ID3D12GraphicsCommandList* cl, const Camera& camera, D3D12_GPU_VIRTUAL_ADDRESS viewCB) override;

    // Glass as a shading model (MaterialData::IsThinTranslucent, UE MSM_ThinTranslucent): the glass
    // slots draw in Main_Translucent through glass.hlsl's GLASS_MATERIAL permutation, one PSO per glass
    // slot built at Init, with the slot's own textures and params. A slot with an alpha test keeps its
    // opaque half (the texels the cutout keeps) in every opaque path and draws the rest as glass.
    bool HasTranslucentSlots() const override { return !slotGlassMaterials_.empty(); }
    void RenderTranslucent(Renderer* renderer, ID3D12GraphicsCommandList* cl, const Camera& camera,
                           D3D12_GPU_VIRTUAL_ADDRESS viewCB) override;
    // The glass slots' nearest surface into the glass-reflection G-buffer (glass.hlsl PSReflGbuffer), so the RT / SSR
    // glass reflection traces them as it does the panes (2026-12-05; before, their reflection was the sky's alone).
    void RenderGlassReflection(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB) override;
    // A glass slot with NO alpha test (MaterialData::IsGlassOnly): no texel of it is opaque, so it takes
    // no opaque path -- Render / RenderShadow skip it, instancing refuses the object, its indirect
    // G-buffer PSO is null and GpuScene zeroes its group, and an object made only of such slots
    // is not in the TLAS. The slot is the one a submesh draws with (slot 0 for a single-material draw).
    bool SlotIsGlassOnly(size_t slot) const
    {
        const MaterialData* md = GetMaterialDataForSlot(slot);
        return md && md->IsGlassOnly();
    }
    bool AllSlotsGlassOnly() const;
    void SeeThroughSlots(std::vector<int>& out) const override
    {
        out.clear();
        for (size_t slot = 0; slot < slotGlassMaterials_.size(); ++slot)
        {
            if (SlotIsGlassOnly(slot)) { out.push_back(static_cast<int>(slot)); }
        }
    }

    // RT (S10): augment the base instance with this object's albedo texture +
    // base-color tint so ray hits can be shaded with the real material color.
    bool GetRtInstance(RtInstanceDesc& out) const override
    {
        // All glass (no opaque texel anywhere): not a solid in the BVH -- no RT shadow, no opaque cup in a reflection.
        if (AllSlotsGlassOnly() || !RenderableObject::GetRtInstance(out))
        {
            return false;
        }
        // Slot 0 represents the object in RT (single albedo per TLAS instance; refine later).
        MaterialData* md = GetMaterialData();
        const MaterialParams& mp = RenderMaterialParams();
        if (md && md->hasAlbedo && mp.texFlags.x > 0.5f)   // off when the object went flat (useAlbedo)
        {
            out.albedoTex = md->albedo.GetResource();
            out.albedoSrv = md->albedo.GetSRVCPU();
            out.albedoGen = md->albedo.GetSrvGeneration();
        }
        // Use the MR texture only when this material actually samples it (useMR);
        // the metal/rough grid sets useMR=false and drives metalRough flat instead.
        if (md && md->hasMR && mp.texFlags.y > 0.5f)
        {
            out.mrTex = md->mr.GetResource();
            out.mrSrv = md->mr.GetSRVCPU();
            out.mrGen = md->mr.GetSrvGeneration();
        }
        out.baseColor = mp.baseColor;
        out.metalRough = mp.metalRough; // x=metallic, y=roughness (flat fallback)
        out.mrMultiply = mp.mrMultiply > 0.5f;
        // Part C: masked geometry (foliage) must not be a solid quad in the BVH. The cutoff is
        // the same value the raster clip uses; it only means anything with an albedo to sample.
        out.alphaCutoff = (md && md->hasAlbedo) ? mp.alphaCutoff : -1.0f;
        return true;
    }

    // Draw identity includes the textures (MaterialData) — objects sharing a PSO but not
    // textures must NOT batch together (the single instanced draw binds one texture set).
    // Multi-slot objects key on slot 0: identical assets still sort adjacent; slot sets 1+ are
    // compared by SameInstanceSlots in the queue's run extension (B2b), so the key alone never
    // merges differing slot sets.
    RenderBatchKey BatchKey() const override { return RenderBatchKey{ mesh_.get(), GetGraphicsMaterial(), GetMaterialData() }; }

    // Step 5c: the auto-instancing capability is As<IInstanceable>() (QueryCapability above, R7.3).
    Material* InstancedGraphicsMaterial() const override { return instancedGraphicsMaterial_.get(); }
    Material* InstancedShadowMaterial() const override { return instancedShadowMaterial_.get(); }

    // C1b: per-slot instanced PSO (built in BuildInstancedMaterials for multi-slot objects).
    Material* InstancedGraphicsMaterialForSlot(size_t slot) const override
    {
        if (slot < slotInstancedGraphicsMaterials_.size() && slotInstancedGraphicsMaterials_[slot])
        {
            return slotInstancedGraphicsMaterials_[slot].get();
        }
        return InstancedGraphicsMaterial();
    }
    // Plan S8: per-slot instanced shadow PSO (built in BuildInstancedMaterials for multi-slot objects).
    Material* InstancedShadowMaterialForSlot(size_t slot) const override
    {
        if (slot < slotInstancedShadowMaterials_.size() && slotInstancedShadowMaterials_[slot])
        {
            return slotInstancedShadowMaterials_[slot].get();
        }
        return InstancedShadowMaterial();
    }
    void FillInstanceData(render::InstancePerObject& out) const override;
    // Occlusion plan S4: the same record with SLOT `slot`'s material params (baseColor, metalRough,
    // alphaCutoff, mrMultiply, texOffsScale, texFlags, emissive, windFoliage). The GPU registry
    // fills one record per (object, submesh) with the submesh's slot, so the indirect G-buffer
    // draws every submesh with its own material values -- what the CPU per-submesh loop does.
    void FillInstanceDataForSlot(render::InstancePerObject& out, size_t slot) const;

    // Occlusion plan S4: the indirect G-buffer PSO of a material slot (gbuffer_indirect.hlsl with
    // the slot's defines and cull mode), or null when this object cannot draw indirect -- a
    // material shader override, a non-PNTUV vertex layout, or a PSO that failed to build.
    Material* IndirectGraphicsMaterialForSlot(size_t slot) const
    {
        if (slotIndirectGraphicsMaterials_.empty()) { return nullptr; }
        const size_t i = slot < slotIndirectGraphicsMaterials_.size() ? slot : slotIndirectGraphicsMaterials_.size() - 1;
        return slotIndirectGraphicsMaterials_[i].get();
    }

    // B2b: slot identity consumed by the queue's batch-compat check and by the multi-slot
    // instanced draw (per-slot SRV staging + per-slot CB fills).
    size_t InstanceSlotCount() const override { return matDatas_.size(); }
    MaterialData* InstanceSlotData(size_t slot) const override { return GetMaterialDataForSlot(slot); }
    const MaterialParams* InstanceSlotParams(size_t slot) const override
    {
        const std::vector<MaterialParams>& params = RenderParams();
        return slot < params.size() ? &params[slot] : nullptr;
    }
    std::uint64_t InstanceSlotsCompatibilityKey() const override;

    // True when this object draws per-submesh with per-slot materials (B2). The same predicate
    // decides the instanced-variant flavor (INSTCB_SLOT_PARAMS) in BuildInstancedMaterials and
    // the batch's submesh loop — keep every call site on this one definition.
    bool MultiSlotDraw() const
    {
        const Mesh* m = GetMesh();
        return matDatas_.size() > 1 && m && m->GetSubmeshCount() > 1;
    }

    // A3: subclasses whose model is a glTF/GLB with "material":"auto" return the selector
    // ("path.gltf#N") here so Init builds a runtime auto-material from the glTF instead of a
    // named preset. Empty (default) => use matPreset_. Public so the editor (I3 "Save as
    // material") can read which glTF a still-"auto" slot resolves from.
    virtual std::string GetGltfMaterialSourcePath() const { return {}; }

    // Local-light plan S8: a multi-slot object casts per submesh with its slot's shadow PSO and params (a masked slot
    // clips by its albedo, UE's masked shadow depth); single-slot objects take RenderableObject's path.
    void RenderShadow(Renderer* renderer, ID3D12GraphicsCommandList* cl, const mat4& lightView, const mat4& lightProj,
                      D3D12_GPU_VIRTUAL_ADDRESS viewCB, UINT lod, bool chunkCameraLods, const Frustum* chunkCullFrustum,
                      bool linearDepth) override;

protected:
    bool RecordGraphics(Renderer* renderer, ID3D12GraphicsCommandList* cl, RenderContext& ctx, const Camera& camera, uint8_t* cbData) override;
    void ConfigureGraphicsPipeline(Renderer* renderer, Material::GraphicsDesc& desc) const override;
    // Plan S8: a masked shadow PSO reads the current slot's albedo -- its G-buffer table (never the bindless flavour: the
    // CPU shadow shaders are not in the bindless set).
    void StageShadowBindings(Renderer* renderer, RenderContext& ctx, const Material& shadowMaterial, size_t slot) const override;

    // C1b: bind the current slot's PSO inside the multi-slot submesh loop (slot 0 == the base
    // graphics material, so single-slot objects take the untouched default path).
    Material* CurrentGraphicsMaterial() const override
    {
        if (currentDrawSlot_ < slotGraphicsMaterials_.size() && slotGraphicsMaterials_[currentDrawSlot_])
        {
            return slotGraphicsMaterials_[currentDrawSlot_].get();
        }
        return RenderableObject::CurrentGraphicsMaterial();
    }

    const std::string& MatPreset() const { return slotPresets_[0]; }

private:
    void BuildInstancedMaterials(Renderer* renderer);
    void BuildIndirectMaterials(Renderer* renderer); // S4
    void BuildGlassMaterials(Renderer* renderer);    // thinTranslucent slots: slotGlassMaterials_
    void ResolveMaterialSlots(Renderer* renderer,
        ID3D12GraphicsCommandList* uploadCmdList,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive);
    // `objectValues`: the object's own params as the factory wrote them, before any slot was resolved.
    void MergeMaterialDefaults(size_t slot, const MaterialParams& defaults, const MaterialParams& objectValues);
    // Every live surface edit: the instanced draw's slot compatibility and the GPU mirror must refresh.
    void ObjectMaterialEdited()
    {
        paramsDirty_ = true;
        instanceSlotsCompatibilityKey_.store(0, std::memory_order_relaxed);
        materialContentVersion_.fetch_add(1, std::memory_order_relaxed);
    }
    // C1b/F2: patch a graphics desc with slot i's pipeline identity: sampling defines,
    // SHADING_MODEL_ID, ALPHA_TEST, and cull mode (two-sided).
    void ApplySlotPipelineOverrides(Material::GraphicsDesc& desc, size_t slot) const;
    // C1b: build slotGraphicsMaterials_ (per-slot PSOs; [0] aliases graphicsMaterial_).
    void BuildSlotMaterials(Renderer* renderer);

    // B2: parallel per-slot arrays (size >= 1 after Init; matParamses_ always has slot 0 so the
    // factory can write params before Init). slotPresets_[i] = preset name or "auto" (glTF).
    std::vector<std::shared_ptr<MaterialData>> matDatas_;
    std::vector<MaterialParams> matParamses_;
    // Game thread plan G4c: matParamses_ and the emissive scale above are the GAME's (the level, the editor, the night
    // lamps write them); the render half reads these copies, taken at the hand-over when a writer set paramsDirty_.
    std::vector<MaterialParams> renderMatParamses_;
    float renderEmissiveScale_ = 1.0f;
    bool paramsDirty_ = true;
    void SyncMaterialsToRender();
    // The render half's params; before the object's first hand-over (a level load builds from it with the render half
    // parked) the game's, which nothing else is writing then.
    const std::vector<MaterialParams>& RenderParams() const
    {
        return renderMatParamses_.empty() ? matParamses_ : renderMatParamses_;
    }
    mutable std::atomic<std::uint64_t> instanceSlotsCompatibilityKey_{ 0 };
    // See MaterialContentVersion(). Atomic for the same reason the key above is: the render-graph
    // workers read it while the editor writes from the UI thread.
    std::atomic<std::uint32_t> materialContentVersion_{ 0 };
    std::vector<std::string> slotPresets_;
    uint32_t currentDrawSlot_ = 0;
    uint32_t materialParamOverrideMask_ = 0;
    LampSwitch lampSwitch_ = LampSwitch::Always; // plan L
    LampLabel lampLabel_ = 0;                    // J5
    bool SwitchesLamp() const { return lampSwitch_ != LampSwitch::Always || lampLabel_ != 0; } // registered with NightLamps
    void ReRegisterLamp(bool wasRegistered);
    std::atomic<float> emissiveScale_{ 1.0f };   // plan L, NightLamps' level (atomic: the recording workers read it)
    float windStrength_ = 0.0f; // W3: per-object sway strength, applied to every slot at Init
    float windTrunkStiffness_ = 1.0f;       // per-object; divides the main bend
    std::vector<float> windFoliageWeights_; // per-slot; empty => derive from alphaMask

    // Instanced (cbuffer-array) variants of the gbuffer + shadow materials, built once at
    // Init when this object's graphics shader has an instanced counterpart. Shared/cached
    // across all objects of the same material by MaterialManager.
    std::shared_ptr<Material> instancedGraphicsMaterial_;
    std::shared_ptr<Material> instancedShadowMaterial_;

    // C1b: per-slot PSOs for multi-slot objects (empty for single-slot => base-material path).
    // [0] aliases graphicsMaterial_/instancedGraphicsMaterial_; a failed slot build falls back
    // to the slot-0 material (the pre-C1b behavior). MaterialManager desc-caching dedups these
    // across objects, so all palms share the same opaque + masked pipelines.
    std::vector<std::shared_ptr<Material>> slotGraphicsMaterials_;
    std::vector<std::shared_ptr<Material>> slotInstancedGraphicsMaterials_;
    // Plan S8: per-slot SHADOW PSOs for multi-slot objects (CPU path; [0] aliases shadowMaterial_), and the instanced
    // ones (every slot built with INSTCB_SLOT_PARAMS). Empty = slot 0's for every submesh, as before.
    std::vector<std::shared_ptr<Material>> slotShadowMaterials_;
    std::vector<std::shared_ptr<Material>> slotInstancedShadowMaterials_;
    // S4: per-slot indirect G-buffer PSOs (one entry for single-slot objects); empty = CPU path.
    std::vector<std::shared_ptr<Material>> slotIndirectGraphicsMaterials_;
    // Per slot, the glass.hlsl GLASS_MATERIAL PSO of a thinTranslucent slot (null for the others);
    // EMPTY when no slot is glass -- HasTranslucentSlots. hasGlassOnlySlot_: some slot is IsGlassOnly.
    std::vector<std::shared_ptr<Material>> slotGlassMaterials_;
    // Its depth prepass twin (glass.hlsl PSDepthOnly: no colour, depth written): the object's nearest
    // glass surface goes into the depth buffer first, so a cup's far inner wall cannot blend over its near wall.
    std::vector<std::shared_ptr<Material>> slotGlassDepthMaterials_;
    // ...and its glass-reflection G-buffer twin (PSReflGbuffer: the gb1-encoded normal, depth written); null where it
    // could not be built -- that slot then reflects the sky alone, its colour pass is untouched.
    std::vector<std::shared_ptr<Material>> slotGlassReflMaterials_;
    bool hasGlassOnlySlot_ = false;

    // One glass submesh of a LOD, staged once for the draws that read it: its slot, its CB (GlassMaterialCB) and its
    // SRV table. RenderTranslucent's and RenderGlassReflection's (StageGlassDraws).
    struct GlassDraw
    {
        UINT submesh = 0;
        uint32_t slot = 0;
        D3D12_GPU_VIRTUAL_ADDRESS cb = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE srvs{};
    };
    static constexpr size_t kMaxGlassDraws = 32;
    // The table's pass part from `passSrvs` (render::kGlassPassSrvCount handles), or the null texture without it (the
    // reflection G-buffer's PSReflGbuffer reads only the draw's own textures). Returns how many it wrote into `out`.
    size_t StageGlassDraws(Renderer* renderer, const D3D12_CPU_DESCRIPTOR_HANDLE* passSrvs, UINT lod, GlassDraw* out);
    // s0..s2 as the panes' (TransparentStaticMesh), s3 the G-buffer's material sampler with its DLSS bias.
    static D3D12_GPU_DESCRIPTOR_HANDLE GlassSamplerTable(Renderer* renderer);
};
