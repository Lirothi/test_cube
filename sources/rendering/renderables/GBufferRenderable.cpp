#include "rendering/renderables/GBufferRenderable.h"
#include "rendering/core/RasterSettings.h" // render::g_textureAnisotropy
#include "core/logging/Log.h"

#include "rendering/core/GBufferBindingGuard.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "rendering/view/Camera.h"
#include "core/containers/inl_vector.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/descriptors/SamplerManager.h"
#include "rendering/renderables/GlassPassSrvs.h" // RenderTranslucent: the glass pass's table
#include "materials/MaterialDataManager.h"
#include "rendering/wind/WindState.h" // W8: WindDistanceFade
#include "shaders/shared/shader_types.h"
#include "shaders/shared/glass_params.h" // GlassMaterialCB's fields, once (R5.3)
#include "rendering/core/RenderContextPool.h"

namespace
{
uint32_t ToObjectId32(std::uint64_t id)
{
    return id > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(id);
}

// glass.hlsl's `cbuffer GlassParams : register(b0)`, field for field (row-major matrices, 16-byte rows).
// BuildGlassMaterials checks every offset against the reflection and refuses a PSO that disagrees.
struct GlassMaterialCB
{
    // shaders/shared/glass_params.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float4 = shader_shared::float4;
    using float4x4 = shader_shared::float4x4;
    using uint = shader_shared::uint;
    using uint3 = shader_shared::uint3;
    GLASS_PARAMS_FIELDS
};
static_assert(sizeof(Math::mat4) == 64, "GlassMaterialCB mirrors glass.hlsl's float4x4");
static_assert(sizeof(GlassMaterialCB) == 272, "GlassMaterialCB mirrors glass.hlsl's GlassParams");

// glTF without KHR_materials_volume is THIN-WALLED: the light goes through unbent (UE ThinTranslucent
// has no refraction either), so glass.hlsl reads the scene straight behind the pixel. A volume's
// thicknessFactor would go here -- the_bathroom_free ships none.
constexpr float kGlassMaterialThickness = 0.0f;

class GBufferUniformBinder final : public RenderableObject::UniformBinder
{
public:
    GBufferUniformBinder() = default;

    void RebuildHandles(RenderableObject& owner) override
    {
        cbHandles_ = {};
        shadowHandles_ = {};

        if (Material* material = owner.GetGraphicsMaterial())
        {
            // Per-object only (b0). The view matrices now live in the shared
            // per-view CB (b1), filled once per pass by the renderer.
            cbHandles_.world = material->ComputeCBFieldHandle(0, "world");
            cbHandles_.prevWorld = material->ComputeCBFieldHandle(0, "prevWorld");
            cbHandles_.baseColor = material->ComputeCBFieldHandle(0, "baseColor");
            cbHandles_.metalRough = material->ComputeCBFieldHandle(0, "metalRough");
            cbHandles_.alphaCutoff = material->ComputeCBFieldHandle(0, "alphaCutoff");
            cbHandles_.mrMultiply = material->ComputeCBFieldHandle(0, "mrMultiply");
            cbHandles_.texOffsScale = material->ComputeCBFieldHandle(0, "texOffsScale");
            cbHandles_.texFlags = material->ComputeCBFieldHandle(0, "texFlags");
            cbHandles_.emissive = material->ComputeCBFieldHandle(0, "emissive");
            cbHandles_.windStrength = material->ComputeCBFieldHandle(0, "windStrength");
            cbHandles_.windFoliage = material->ComputeCBFieldHandle(0, "windFoliage");
            cbHandles_.windTrunkStiff = material->ComputeCBFieldHandle(0, "windTrunkStiff");
            cbHandles_.windLeafScale = material->ComputeCBFieldHandle(0, "windLeafScale");
            cbHandles_.objectId = material->ComputeCBFieldHandle(0, "objectId");
            cbHandles_.lodFade = material->ComputeCBFieldHandle(0, "lodFade");
        }

        if (Material* shadowMaterial = owner.GetShadowMaterial())
        {
            // viewProj (light) now comes from the shared per-view CB (b1).
            shadowHandles_.world = shadowMaterial->ComputeCBFieldHandle(0, "world");
            shadowHandles_.windStrength = shadowMaterial->ComputeCBFieldHandle(0, "windStrength");
            shadowHandles_.windFoliage = shadowMaterial->ComputeCBFieldHandle(0, "windFoliage");
            shadowHandles_.windTrunkStiff = shadowMaterial->ComputeCBFieldHandle(0, "windTrunkStiff");
            shadowHandles_.windLeafScale = shadowMaterial->ComputeCBFieldHandle(0, "windLeafScale");
            // Plan S8: what a masked shadow PSO clips by (every slot's permutation shares this PerObject layout; the
            // reflection lists unread fields too, so slot 0's opaque PSO yields them).
            shadowHandles_.alphaCutoff = shadowMaterial->ComputeCBFieldHandle(0, "alphaCutoff");
            shadowHandles_.texOffsScale = shadowMaterial->ComputeCBFieldHandle(0, "texOffsScale");
            shadowHandles_.baseColor = shadowMaterial->ComputeCBFieldHandle(0, "baseColor");
        }
    }

    void UpdateMainCB(RenderableObject& owner, Renderer* /*renderer*/, const Camera& /*camera*/, uint8_t* cbData) override
    {
        Material* material = owner.GetGraphicsMaterial();
        if (!material) { return; }

        UpdateUniform(owner, cbHandles_.world, material, owner.GetModelMatrix(), cbData);
        UpdateUniform(owner, cbHandles_.prevWorld, material, owner.GetPreviousModelMatrix(), cbData);

        // B2: pull the params of the slot being recorded (slot 0 outside the multi-slot loop).
        const GBufferRenderable* gb = owner.As<GBufferRenderable>();
        const MaterialParams defaults{};
        const auto& p = gb ? gb->CurrentDrawParams() : defaults;
        UpdateUniform(owner, cbHandles_.baseColor, material, p.baseColor, cbData);
        UpdateUniform(owner, cbHandles_.metalRough, material, p.metalRough, cbData);
        UpdateUniform(owner, cbHandles_.alphaCutoff, material, p.alphaCutoff, cbData);
        UpdateUniform(owner, cbHandles_.mrMultiply, material, p.mrMultiply, cbData);
        UpdateUniform(owner, cbHandles_.texOffsScale, material, p.texOffsScale, cbData);
        UpdateUniform(owner, cbHandles_.texFlags, material, p.texFlags, cbData);
        UpdateUniform(owner, cbHandles_.emissive, material,
                      p.EmissiveLinear() * (gb ? gb->InstanceEmissiveScale() : 1.0f), cbData); // plan L's level
        UpdateUniform(owner, cbHandles_.windStrength, material,
                      gb ? gb->EffectiveWindStrength(p.windStrength) : p.windStrength, cbData);
        UpdateUniform(owner, cbHandles_.windFoliage, material, p.windFoliage, cbData); // per-slot
        UpdateUniform(owner, cbHandles_.windTrunkStiff, material,
                      gb ? gb->GetWindTrunkStiffness() : 1.0f, cbData);
        UpdateUniform(owner, cbHandles_.windLeafScale, material,
                      gb ? gb->GetWindLeafScaleWorld() : 0.0f, cbData);
        UpdateUniform(owner, cbHandles_.objectId, material, ToObjectId32(owner.GetEditorObjectId()), cbData);
        // Dithered LOD crossfade: the fade of the draw being recorded (0 outside transitions).
        UpdateUniform(owner, cbHandles_.lodFade, material, owner.GetDrawLodFade(), cbData);
    }

    void UpdateShadowCB(RenderableObject& owner, Renderer* /*renderer*/, const mat4& /*lightView*/, const mat4& /*lightProj*/, uint8_t* cbData, size_t slot) override
    {
        Material* material = owner.GetShadowMaterial();
        if (!material) { return; }

        // viewProj (light) is written once per cascade into the shared per-view CB (b1).
        UpdateUniform(owner, shadowHandles_.world, material, owner.GetModelMatrix(), cbData);
        // W5: the CPU-fallback shadow VS reads windStrength from this b0. RenderShadow does NOT
        // clear the dynamic CB allocation, so leaving it unwritten feeds the sway garbage from
        // recycled frame-ring memory (observed as a stray, wildly displaced shadow). Write it.
        const GBufferRenderable* gb = owner.As<GBufferRenderable>();
        const MaterialParams shadowDefaults{};
        const auto& sp = gb ? gb->DrawParamsForSlot(slot) : shadowDefaults; // plan S8: the caller's slot, never shared state
        UpdateUniform(owner, shadowHandles_.windStrength, material,
                      gb ? gb->EffectiveWindStrength(sp.windStrength) : sp.windStrength, cbData);
        UpdateUniform(owner, shadowHandles_.windFoliage, material, sp.windFoliage, cbData);
        UpdateUniform(owner, shadowHandles_.windTrunkStiff, material,
                      gb ? gb->GetWindTrunkStiffness() : 1.0f, cbData);
        UpdateUniform(owner, shadowHandles_.windLeafScale, material,
                      gb ? gb->GetWindLeafScaleWorld() : 0.0f, cbData);
        // Plan S8: the slot's mask (-1 = never clips), read only by the masked shadow PSO. A glass slot's is raised by
        // kGlassShadowCutoff (shadow_depth_common.hlsli): its glass texels cast a dithered share, not nothing.
        const MaterialData* smd = gb ? gb->GetMaterialDataForSlot(slot) : nullptr;
        const float shadowCutoff = (smd && smd->IsThinTranslucent() && sp.alphaCutoff >= 0.0f)
            ? sp.alphaCutoff + MaterialData::kGlassShadowCutoff : sp.alphaCutoff;
        UpdateUniform(owner, shadowHandles_.alphaCutoff, material, shadowCutoff, cbData);
        UpdateUniform(owner, shadowHandles_.texOffsScale, material, sp.texOffsScale, cbData);
        UpdateUniform(owner, shadowHandles_.baseColor, material, sp.baseColor, cbData);
    }

private:
    struct CBHandles
    {
        Material::CBFieldHandle world;
        Material::CBFieldHandle prevWorld;
        Material::CBFieldHandle baseColor;
        Material::CBFieldHandle metalRough;
        Material::CBFieldHandle alphaCutoff;
        Material::CBFieldHandle mrMultiply;
        Material::CBFieldHandle texOffsScale;
        Material::CBFieldHandle texFlags;
        Material::CBFieldHandle emissive;
        Material::CBFieldHandle windStrength;
        Material::CBFieldHandle windFoliage;
        Material::CBFieldHandle windTrunkStiff;
        Material::CBFieldHandle windLeafScale;
        Material::CBFieldHandle objectId;
        Material::CBFieldHandle lodFade;
    } cbHandles_{};

    struct ShadowCBHandles
    {
        Material::CBFieldHandle world;
        Material::CBFieldHandle windStrength;  // W5
        Material::CBFieldHandle windFoliage;
        Material::CBFieldHandle windTrunkStiff;
        Material::CBFieldHandle windLeafScale;
        Material::CBFieldHandle alphaCutoff;  // plan S8
        Material::CBFieldHandle texOffsScale;
        Material::CBFieldHandle baseColor;
    } shadowHandles_{};
};
} // namespace

// B2b: batch-compat predicate for the queue's run extension (declared on IInstanceable; defined
// here for MaterialParams' definition). Multi-slot batches bind slot textures and upload slot
// params ONCE from the run's lead, so members must match it exactly. Single-slot pairs always
// pass — their params travel in the per-instance array instead.
bool IInstanceable::SameInstanceSlots(const IInstanceable& other) const
{
    const size_t n = InstanceSlotCount();
    if (n != other.InstanceSlotCount()) { return false; }
    if (n <= 1) { return true; }

    const std::uint64_t key = InstanceSlotsCompatibilityKey();
    const std::uint64_t otherKey = other.InstanceSlotsCompatibilityKey();
    if (key != 0 && otherKey != 0) { return key == otherKey; }

    const auto eq4 = [](const float4& a, const float4& b)
    { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; };
    const auto eq2 = [](const float2& a, const float2& b)
    { return a.x == b.x && a.y == b.y; };

    for (size_t i = 0; i < n; ++i)
    {
        if (InstanceSlotData(i) != other.InstanceSlotData(i)) { return false; }
        const MaterialParams* a = InstanceSlotParams(i);
        const MaterialParams* b = other.InstanceSlotParams(i);
        if (!a || !b) { if (a != b) { return false; } continue; }
        const float3 ea = a->EmissiveLinear() * InstanceEmissiveScale();
        const float3 eb = b->EmissiveLinear() * other.InstanceEmissiveScale();
        if (!eq4(a->baseColor, b->baseColor) || !eq2(a->metalRough, b->metalRough) ||
            a->mrMultiply != b->mrMultiply || !eq4(a->texOffsScale, b->texOffsScale) ||
            !eq4(a->texFlags, b->texFlags) || ea.x != eb.x || ea.y != eb.y || ea.z != eb.z)
        {
            return false;
        }
    }
    return true;
}

std::uint64_t GBufferRenderable::InstanceSlotsCompatibilityKey() const
{
    std::uint64_t cached = instanceSlotsCompatibilityKey_.load(std::memory_order_relaxed);
    if (cached != 0) { return cached; }

    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](std::uint64_t value) { h ^= value; h *= 1099511628211ull; };
    const auto mixFloat = [&mix](float value)
    {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        mix(bits);
    };

    const std::vector<MaterialParams>& params = RenderParams();
    mix(static_cast<std::uint64_t>(params.size()));
    for (size_t i = 0; i < params.size(); ++i)
    {
        mix(reinterpret_cast<std::uint64_t>(GetMaterialDataForSlot(i)));
        const MaterialParams& p = params[i];
        mixFloat(p.baseColor.x); mixFloat(p.baseColor.y);
        mixFloat(p.baseColor.z); mixFloat(p.baseColor.w);
        mixFloat(p.metalRough.x); mixFloat(p.metalRough.y);
        mixFloat(p.mrMultiply);
        mixFloat(p.texOffsScale.x); mixFloat(p.texOffsScale.y);
        mixFloat(p.texOffsScale.z); mixFloat(p.texOffsScale.w);
        mixFloat(p.texFlags.x); mixFloat(p.texFlags.y);
        mixFloat(p.texFlags.z); mixFloat(p.texFlags.w);
        // The per-slot CB carries the emissive too (InstancedDrawBatch::PrepareSlotBindings), so two copies glowing
        // differently -- an authored override, or plan L's lamps mid-warm-up -- must not share one.
        const Math::float3 e = p.EmissiveLinear() * InstanceEmissiveScale();
        mixFloat(e.x); mixFloat(e.y); mixFloat(e.z);
    }

    if (h == 0) { h = 1; } // zero is the uncached/fallback sentinel
    instanceSlotsCompatibilityKey_.store(h, std::memory_order_relaxed);
    return h;
}

GBufferRenderable::~GBufferRenderable()
{
    if (SwitchesLamp()) { NightLamps::Unregister(this); }
}

void GBufferRenderable::DetachFromWorld()
{
    RenderableObject::DetachFromWorld();
    // As the destructor, now; Always and no label so it does not again (no SetEmissiveScale: the object is leaving).
    if (SwitchesLamp()) { NightLamps::Unregister(this); lampSwitch_ = LampSwitch::Always; lampLabel_ = 0; }
}

void GBufferRenderable::SetLampSwitch(LampSwitch lampSwitch)
{
    if (lampSwitch == lampSwitch_) { return; }
    const bool before = SwitchesLamp();
    lampSwitch_ = lampSwitch;
    ReRegisterLamp(before);
}

void GBufferRenderable::SetLampLabel(LampLabel label)
{
    if (label == lampLabel_) { return; }
    const bool before = SwitchesLamp();
    lampLabel_ = label;
    ReRegisterLamp(before);
}

void GBufferRenderable::ReRegisterLamp(bool wasRegistered)
{
    const bool now = SwitchesLamp();
    if (wasRegistered && !now) { NightLamps::Unregister(this); }
    if (!wasRegistered && now) { NightLamps::Register(this); }
    if (!now) { SetEmissiveScale(1.0f); } // back to as authored at once; nobody sets it from here on
}

void GBufferRenderable::SetEmissiveScale(float scale)
{
    if (scale == emissiveScale_.load(std::memory_order_relaxed)) { return; }
    emissiveScale_.store(scale, std::memory_order_relaxed);
    paramsDirty_ = true; // the render half's copy of the scale follows at the hand-over
    instanceSlotsCompatibilityKey_.store(0, std::memory_order_relaxed);
    materialContentVersion_.fetch_add(1, std::memory_order_relaxed);
}

void GBufferRenderable::SyncSceneState(SceneObjectSyncReason reason)
{
    RenderableObject::SyncSceneState(reason);
    SyncMaterialsToRender();
}

// Game thread plan G4c: the game's params and emissive scale into the render half's copies -- only when a writer
// marked them (a vector copy per object per frame would be the hand-over's whole cost).
void GBufferRenderable::SyncMaterialsToRender()
{
    const float scale = emissiveScale_.load(std::memory_order_relaxed);
    if (!paramsDirty_ && renderMatParamses_.size() == matParamses_.size() && renderEmissiveScale_ == scale)
    {
        return;
    }
    renderMatParamses_ = matParamses_;
    renderEmissiveScale_ = scale;
    paramsDirty_ = false;
    instanceSlotsCompatibilityKey_.store(0, std::memory_order_relaxed); // recomputed from the new copy
}

bool GBufferRenderable::HasEmissive() const
{
    for (const MaterialParams& p : matParamses_)
    {
        const Math::float3 e = p.EmissiveLinear();
        if (e.x > 0.0f || e.y > 0.0f || e.z > 0.0f) { return true; }
    }
    return false;
}

GBufferRenderable::GBufferRenderable(const std::string& matPreset,
    const std::string& inputLayout,
    const std::wstring& graphicsShader)
    : RenderableObject(inputLayout, graphicsShader)
{
    slotPresets_ = { matPreset };
    matParamses_.resize(1); // slot 0 exists pre-Init so the factory can write params
    SetUniformBinder(std::make_unique<GBufferUniformBinder>());
}

void GBufferRenderable::Init(Renderer* renderer,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    if (!renderer)
    {
        return;
    }

    if (matDatas_.empty())
    {
        ResolveMaterialSlots(renderer, uploadCmdList, uploadKeepAlive);
    }

    RenderableObject::Init(renderer, uploadCmdList, uploadKeepAlive);

    BuildSlotMaterials(renderer);
    BuildGlassMaterials(renderer); // before the two below: both read hasGlassOnlySlot_
    BuildInstancedMaterials(renderer);
    BuildIndirectMaterials(renderer); // S4
}

void GBufferRenderable::ApplySlotPipelineOverrides(Material::GraphicsDesc& desc, size_t slot) const
{
    // C1b: a slot's pipeline identity. Sampling defines are erase+re-add (ConfigureDefines...),
    // so patching a desc that already carries another slot's values is safe. Pre-Init calls
    // (empty matDatas_, e.g. IsTransparent's speculative desc) leave the desc untouched — same
    // as the old null-matData path.
    if (slot >= matDatas_.size() || !matDatas_[slot])
    {
        return;
    }
    const MaterialData& md = *matDatas_[slot];
    md.ConfigureDefinesForGBuffer(desc); // sampling layout + SHADING_MODEL_ID

    auto& defs = desc.defines;
    defs.erase(std::remove_if(defs.begin(), defs.end(),
        [](const auto& p) { return p.first == "ALPHA_TEST"; }), defs.end());
    if (md.alphaMask)
    {
        defs.emplace_back("ALPHA_TEST", "1");
    }
    desc.raster.CullMode = md.doubleSided ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
}

void GBufferRenderable::BuildSlotMaterials(Renderer* renderer)
{
    slotGraphicsMaterials_.clear();
    if (!renderer || matDatas_.size() <= 1 || !GetGraphicsMaterial())
    {
        return; // single-slot: the base material path, byte-identical to pre-C1b
    }

    slotGraphicsMaterials_.resize(matDatas_.size());
    slotGraphicsMaterials_[0] = graphicsMaterial_; // slot 0 == the object's own material

    constexpr UINT kAlign = render::kConstantBufferAlignment;
    const UINT baseCbSize = graphicsMaterial_->GetCBSizeBytesAligned(0, kAlign);

    for (size_t i = 1; i < matDatas_.size(); ++i)
    {
        Material::GraphicsDesc gd = BuildGraphicsDesc(renderer); // slot-0 configured desc
        ApplySlotPipelineOverrides(gd, i);
        // I0: per-slot material shader override. The slot-0 desc may already carry slot 0's
        // override — reset to this slot's choice (its own override, else the object's shader).
        gd.shaderFile = (matDatas_[i] && !matDatas_[i]->shaderOverride.empty())
            ? matDatas_[i]->shaderOverride
            : GetGraphicsShaderPath();
        auto m = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, gd);
        // The uniform binder writes b0 through slot-0 field handles — every slot permutation
        // must share the PerObject layout (defines never change the cbuffer struct). Guard it:
        // a mismatching (or failed) slot PSO falls back to slot 0, i.e. the pre-C1b behavior.
        const bool usable = m && m->GetPipelineState() &&
            m->GetCBSizeBytesAligned(0, kAlign) == baseCbSize;
        if (!usable && m)
        {
            LOG_WARNING(logging::LogCategory::Render,
                        "gbuffer slot {} material unusable (PSO/CB layout); falling back to slot 0", i);
        }
        slotGraphicsMaterials_[i] = usable ? m : graphicsMaterial_;
    }

    // Local-light plan S8: the slots' SHADOW PSOs, from each slot's own desc -- ALPHA_TEST (the masked twin, which clips
    // by the slot's albedo) and its cull mode -- where the shadow shader is the default one: gbuffer_csm.hlsl is the
    // one with a masked twin, and a shader override's _csm shares slot 0's PSO as before. [0] aliases shadowMaterial_.
    slotShadowMaterials_.clear();
    if (shadowMaterial_ && shadowMaterial_->GetPipelineState() &&
        shadowMaterial_->GetCachedGraphicsDesc().shaderFile == L"shaders/gbuffer_csm.hlsl")
    {
        const UINT shadowCbSize = shadowMaterial_->GetCBSizeBytesAligned(0, kAlign);
        slotShadowMaterials_.resize(matDatas_.size());
        slotShadowMaterials_[0] = shadowMaterial_;
        for (size_t i = 1; i < matDatas_.size(); ++i)
        {
            Material::GraphicsDesc gd = BuildGraphicsDesc(renderer);
            ApplySlotPipelineOverrides(gd, i);
            gd.shaderFile = (matDatas_[i] && !matDatas_[i]->shaderOverride.empty())
                ? matDatas_[i]->shaderOverride
                : GetGraphicsShaderPath();
            const Material::GraphicsDesc sd = BuildShadowDesc(renderer, gd);
            std::shared_ptr<Material> m;
            if (sd.shaderFile == L"shaders/gbuffer_csm.hlsl")
            {
                m = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, sd);
            }
            const bool usable = m && m->GetPipelineState() && m->GetCBSizeBytesAligned(0, kAlign) == shadowCbSize;
            if (usable)
            {
                renderer->GetMaterialManager()->LinkLinearDepthVariant(renderer, *m); // plan S4: local views
            }
            slotShadowMaterials_[i] = usable ? m : shadowMaterial_;
        }
    }
}

void GBufferRenderable::StageShadowBindings(Renderer* renderer, RenderContext& ctx, const Material& shadowMaterial,
    size_t slot) const
{
    if (!render::ShadowMaterialIsMasked(&shadowMaterial)) { return; }
    if (MaterialData* md = GetMaterialDataForSlot(slot))
    {
        md->StageGBufferBindings(renderer, ctx, 0, 0, /*bindless=*/false);
    }
}

void GBufferRenderable::RenderShadow(Renderer* renderer, ID3D12GraphicsCommandList* cl, const mat4& lightView,
    const mat4& lightProj, D3D12_GPU_VIRTUAL_ADDRESS viewCB, UINT lod, bool chunkCameraLods,
    const Frustum* chunkCullFrustum, bool linearDepth)
{
    Mesh* mesh = GetMesh();
    // A glass-only slot casts nothing (its material lets the light through): a single-material draw of
    // one is skipped whole, and a multi-slot object with one takes the per-submesh loop, which skips it.
    if (!MultiSlotDraw() && SlotIsGlassOnly(0)) { return; }
    if (!MultiSlotDraw() || (slotShadowMaterials_.empty() && !hasGlassOnlySlot_) || !mesh)
    {
        RenderableObject::RenderShadow(renderer, cl, lightView, lightProj, viewCB, lod, chunkCameraLods, chunkCullFrustum,
                                       linearDepth);
        return;
    }
    if (!renderer || !cl || !shadowMaterial_ || !CastsShadow()) { return; }

    // Plan S8: per submesh, as Render: the slot's b0 slice (its foliage weight and mask), its shadow PSO (or that PSO's
    // linear-depth twin), its albedo when masked, one ranged draw. The slot travels as an argument: shadow views record
    // on several workers at once, and one object can be in many of them.
    constexpr UINT kAlign = render::kConstantBufferAlignment;
    const UINT cbSize = shadowMaterial_->GetCBSizeBytesAligned(0, kAlign);
    const auto& subs = mesh->SubmeshesForLod(lod);
    for (size_t s = 0; s < subs.size(); ++s)
    {
        const size_t slot = subs[s].materialSlot < matDatas_.size() ? subs[s].materialSlot : matDatas_.size() - 1;
        if (SlotIsGlassOnly(slot)) { continue; }
        Material* const slotMaterial = (slot < slotShadowMaterials_.size() && slotShadowMaterials_[slot])
            ? slotShadowMaterials_[slot].get()
            : shadowMaterial_.get();
        Material* const linear = linearDepth ? slotMaterial->LinearDepthVariant() : nullptr;
        Material* const bound = linear ? linear : slotMaterial;

        auto alloc = renderer->GetFrameResource()->AllocDynamic(cbSize, kAlign);
        uint8_t* cbData = static_cast<uint8_t*>(alloc.cpu);
        if (cbData) { std::memset(cbData, 0, cbSize); } // the ring-poison guard (RenderableObject::RenderShadow)
        auto h = renderer->GetRenderContextPool()->Acquire();
        auto& ctx = h.ref();
        ctx.cbv[0] = alloc.gpu;
        ctx.cbv[1] = viewCB;
        if (UniformBinder* binder = GetUniformBinder())
        {
            binder->UpdateShadowCB(*this, renderer, lightView, lightProj, cbData, slot);
        }
        StageShadowBindings(renderer, ctx, *bound, slot);
        if (!bound->Bind(cl, ctx, false))
        {
            render::ReportMissingGBufferBindings(this, static_cast<uint32_t>(slot), "GBufferRenderable::RenderShadow");
            continue;
        }
        mesh->DrawSubmesh(cl, static_cast<UINT>(s), lod);
    }
}

void GBufferRenderable::MergeMaterialDefaults(size_t slot, const MaterialParams& defaults,
                                              const MaterialParams& objectValues)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    if (slot >= matParamses_.size())
    {
        return;
    }

    // The effective object JSON's surface keys override EVERY slot's material defaults (2026-10-28; they used to
    // reach slot 0 alone, so a multi-material mesh took them on one submesh -- no level carried such a key on one,
    // checked over data/levels). Only fields whose JSON keys were actually present are restored: an explicit value
    // may equal the engine default, so comparing values cannot represent override intent.
    if (materialParamOverrideMask_ == 0)
    {
        matParamses_[slot] = defaults;
        return;
    }

    const MaterialParams& explicitValues = objectValues;
    matParamses_[slot] = defaults;
    const auto overridden = [this](MaterialParamField field)
    {
        return (materialParamOverrideMask_ & static_cast<uint32_t>(field)) != 0;
    };

    if (overridden(MaterialParamField::BaseColor))
    {
        matParamses_[slot].baseColor = explicitValues.baseColor;
    }
    if (overridden(MaterialParamField::TexOffsScale))
    {
        matParamses_[slot].texOffsScale = explicitValues.texOffsScale;
    }
    if (overridden(MaterialParamField::NormalStrength))
    {
        matParamses_[slot].texFlags.w = explicitValues.texFlags.w;
    }
    // A texture switched on by the object only where this slot's material has that texture.
    const MaterialData* slotMaterial = matDatas_[slot].get();
    if (overridden(MaterialParamField::UseMR))
    {
        matParamses_[slot].SetUseMR(explicitValues.texFlags.y > 0.5f && (!slotMaterial || slotMaterial->hasMR));
    }
    if (overridden(MaterialParamField::UseAlbedo))
    {
        matParamses_[slot].SetUseAlbedo(explicitValues.texFlags.x > 0.5f && (!slotMaterial || slotMaterial->hasAlbedo));
    }
    if (overridden(MaterialParamField::EmissiveColor))
    {
        matParamses_[slot].emissiveColor = explicitValues.emissiveColor;
    }
    if (overridden(MaterialParamField::EmissiveStrength))
    {
        matParamses_[slot].emissiveStrength = explicitValues.emissiveStrength;
    }
    if (overridden(MaterialParamField::MetalRough))
    {
        matParamses_[slot].metalRough = explicitValues.metalRough;
    }
}

void GBufferRenderable::SetObjectTexOffsScale(const Math::float4& v)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    for (MaterialParams& mp : matParamses_) { mp.texOffsScale = v; }
    ObjectMaterialEdited();
}

void GBufferRenderable::SetObjectNormalStrength(float strength)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    for (MaterialParams& mp : matParamses_) { mp.SetNormalStrength(strength); }
    ObjectMaterialEdited();
}

void GBufferRenderable::SetObjectUseMR(bool on)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    for (size_t i = 0; i < matParamses_.size(); ++i)
    {
        const MaterialData* md = i < matDatas_.size() ? matDatas_[i].get() : nullptr;
        matParamses_[i].SetUseMR(on && md && md->hasMR);
    }
    ObjectMaterialEdited();
}

void GBufferRenderable::SetObjectUseAlbedo(bool on)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    for (size_t i = 0; i < matParamses_.size(); ++i)
    {
        const MaterialData* md = i < matDatas_.size() ? matDatas_[i].get() : nullptr;
        matParamses_[i].SetUseAlbedo(on && md && md->hasAlbedo);
    }
    ObjectMaterialEdited();
}

void GBufferRenderable::SetObjectMetalRough(const Math::float2& metalRough)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    for (MaterialParams& mp : matParamses_) { mp.metalRough = metalRough; }
    ObjectMaterialEdited();
}

void GBufferRenderable::SetObjectBaseColorRgb(const Math::float3& rgb)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    for (MaterialParams& mp : matParamses_) { mp.baseColor = Math::float4(rgb.x, rgb.y, rgb.z, mp.baseColor.w); }
    ObjectMaterialEdited();
}

void GBufferRenderable::ResolveMaterialSlots(Renderer* renderer,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    paramsDirty_ = true; // game thread plan G4c: the render half takes the copy at the hand-over
    MaterialDataManager* mgr = renderer->GetMaterialDataManager();
    const std::string gltfSrc = GetGltfMaterialSourcePath(); // "" unless the model is a glTF
    const Mesh* mesh = GetMesh();
    const size_t submeshCount = mesh ? std::max<size_t>(mesh->GetSubmeshCount(), 1u) : 1u;

    // glTF meshes get one slot per submesh (requires the mesh to be loaded BEFORE Init — see
    // StaticMesh::Init); everything else keeps the explicit preset list (usually 1).
    const size_t slotCount = !gltfSrc.empty()
        ? std::max<size_t>(submeshCount, slotPresets_.size())
        : std::max<size_t>(slotPresets_.size(), 1u);

    matDatas_.assign(slotCount, nullptr);
    matParamses_.resize(slotCount); // slot 0 keeps factory-applied values; new slots default
    // The object's own values, taken before slot 0 is resolved over them: every slot merges its overrides from here.
    const MaterialParams objectValues = matParamses_[0];

    for (size_t i = 0; i < slotCount; ++i)
    {
        const std::string name = i < slotPresets_.size() ? slotPresets_[i] : std::string("auto");
        const bool wantsGltf = !gltfSrc.empty() && (name.empty() || name == "auto");
        if (wantsGltf)
        {
            // Multi-submesh: ordinal i addresses submesh/group i. Single-submesh: honor the
            // selector embedded in the path (e.g. "#2") instead of forcing ordinal 0.
            const int ordinal = submeshCount > 1 ? static_cast<int>(i) : -1;
            matDatas_[i] = mgr->GetOrCreateFromGltf(renderer, uploadCmdList, uploadKeepAlive, gltfSrc, ordinal);
            if (matDatas_[i] && matDatas_[i]->fromGltf)
            {
                MergeMaterialDefaults(i, matDatas_[i]->gltfDefaultParams, objectValues);
            }
            else if (!matDatas_[i])
            {
                // Null-material group: draw flat, sample nothing.
                matParamses_[i] = MaterialParams{};
                matParamses_[i].SetUseAlbedo(false);
                matParamses_[i].SetUseMR(false);
                matParamses_[i].SetUseNormal(false);
            }
        }
        else
        {
            matDatas_[i] = mgr->GetOrCreate(renderer, uploadCmdList, uploadKeepAlive, name);
            // Material files carry defaults; effective object JSON overrides merge per field.
            // Param-less materials leave the pre-Init values untouched.
            if (matDatas_[i] && matDatas_[i]->hasPresetParams)
            {
                MergeMaterialDefaults(i, matDatas_[i]->presetParams, objectValues);
            }
            // A missing preset (including a material that was just created but not registered
            // yet) must render as a flat fallback. Leaving the default texture flags enabled
            // would sample the descriptor table from an unrelated preceding draw.
            // An object may have switched its albedo texture off (useAlbedo false); it can never
            // switch on a texture the material does not have.
            const bool wantsAlbedo = matParamses_[i].texFlags.x > 0.5f;
            matParamses_[i].SetUseAlbedo(matDatas_[i] && matDatas_[i]->hasAlbedo && wantsAlbedo);
            const bool wantsMR = matParamses_[i].texFlags.y > 0.5f;
            matParamses_[i].SetUseMR(matDatas_[i] && matDatas_[i]->hasMR && wantsMR);
            matParamses_[i].SetUseNormal(matDatas_[i] && matDatas_[i]->hasNormal);
        }
    }

    // C1: per-slot alpha-test cutoff. Masked slots clip at the glTF alphaCutoff; every other slot
    // uses -1 so it never clips even when the object's PSO carries ALPHA_TEST (union across slots).
    for (size_t i = 0; i < slotCount; ++i)
    {
        const MaterialData* md = matDatas_[i].get();
        matParamses_[i].alphaCutoff = (md && md->alphaMask) ? md->alphaCutoff : -1.0f;
    }

    // W3: write the object's wind sway strength into EVERY slot (uniform across submeshes — the
    // submesh-sync anchor). glTF palms and preset meshes both flow through here, so a flagged tree
    // bends identically across its trunk + frond slots. This runs AFTER MergeMaterialDefaults so it
    // is never clobbered by the per-slot material reseed.
    for (size_t i = 0; i < slotCount; ++i)
    {
        matParamses_[i].windStrength = windStrength_;
        // Per-slot foliage weight. The authored list wins; otherwise fall back to the slot's
        // alpha-mask flag, which is right for cutout leaves but misses OPAQUE foliage (the staged
        // palm's frond bases) - exactly the gap the authored list exists to close.
        if (i < windFoliageWeights_.size())
        {
            matParamses_[i].windFoliage = windFoliageWeights_[i];
        }
        else
        {
            const MaterialData* md = matDatas_[i].get();
            matParamses_[i].windFoliage = (md && md->alphaMask) ? 1.0f : 0.0f;
        }
    }

    // A per-slot foliage weight scales a vertex DISPLACEMENT, so a step in it across a shared seam
    // used to pull the two sides apart (coconut_palm slots 2/3 share 36 welded vertices and the
    // authored 1.0/0.0 split tore every frond off its base by 0.94 m at strong wind). That is fixed
    // in the BAKE, not here: the along-limb weight is now a distance from the wood surface, so it is
    // exactly 0 wherever foliage meets wood and `foliage * b` is continuous whatever the artist
    // authored. Do not "helpfully" unify the weights across welded slots here -- an earlier attempt
    // did, and silently overriding the authored split promoted the petioles to full foliage, which
    // exposed a 1.3 m step at the petiole/blade junction instead.
    // C1b: mixed defines across slots are fully supported now — each slot gets its own PSO in
    // BuildSlotMaterials (the old "slot 0's PSO wins" warning is obsolete).
}

void GBufferRenderable::Render(Renderer* renderer, ID3D12GraphicsCommandList* cl,
    const Camera& camera, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    Mesh* mesh = GetMesh();
    if (!MultiSlotDraw())
    {
        if (SlotIsGlassOnly(0)) { return; } // all glass: drawn by RenderTranslucent alone
        currentDrawSlot_ = 0;
        RenderableObject::Render(renderer, cl, camera, viewCB);
        return;
    }
    if (!renderer || !cl || !GetGraphicsMaterial()) { return; }

    // Per-submesh recording: each submesh gets its own b0 slice (slot params), its slot's SRV
    // table, and a ranged draw. World/prevWorld repeat per slice — simple and correct; a shared
    // per-object CB split is a later optimization if palms ever multiply.
    //
    // Dithered LOD crossfade: in the fade band the WHOLE submesh loop runs twice — the current
    // tier fading out (lodFade = -f) and the next fading in (+f). All slots fade together
    // (opaque trunk included), or the two tiers' trunks would z-fight during the transition.
    const UINT lod = GetCameraLod();
    const float fadeWeight = GetCameraLodFade();
    const bool fading = fadeWeight > 0.0f && (lod + 1u) < mesh->GetLodCount();
    constexpr UINT kAlign = render::kConstantBufferAlignment;
    const UINT cbSizeBytes = GetGraphicsMaterial()->GetCBSizeBytesAligned(0, kAlign);

    for (int pass = 0; pass < (fading ? 2 : 1); ++pass)
    {
        const UINT drawLod = lod + static_cast<UINT>(pass);
        SetDrawLodFade(fading ? (pass == 0 ? -fadeWeight : fadeWeight) : 0.0f);
        const auto& subs = mesh->SubmeshesForLod(drawLod);
        for (size_t s = 0; s < subs.size(); ++s)
        {
            currentDrawSlot_ = subs[s].materialSlot < matDatas_.size()
                ? subs[s].materialSlot
                : static_cast<uint32_t>(matDatas_.size() - 1);
            if (SlotIsGlassOnly(currentDrawSlot_)) { continue; } // its glass is RenderTranslucent's

            auto alloc = renderer->GetFrameResource()->AllocDynamic(cbSizeBytes, kAlign);
            uint8_t* cbData = static_cast<uint8_t*>(alloc.cpu);
            auto h = renderer->GetRenderContextPool()->Acquire();
            auto& ctx = h.ref();
            ctx.cbv[0] = alloc.gpu;
            ctx.cbv[1] = viewCB;

            // RecordGraphics stages the slot's SRVs and binds; its return says whether the root
            // signature got everything it declares. See GBufferBindingGuard.h.
            if (!RecordGraphics(renderer, cl, ctx, camera, cbData))
            {
                render::ReportMissingGBufferBindings(this, currentDrawSlot_, "GBufferRenderable::Render");
                continue;
            }
            mesh->DrawSubmesh(cl, static_cast<UINT>(s), drawLod);
        }
    }
    SetDrawLodFade(0.0f);
    currentDrawSlot_ = 0;
}

void GBufferRenderable::BuildInstancedMaterials(Renderer* renderer)
{
    // Step 4: only the default gbuffer shader has cbuffer-array instanced counterparts
    // (gbuffer_instcb.hlsl + gbuffer_instcb_csm.hlsl). Build them with the SAME pipeline
    // config + material defines as the per-object materials so instanced draws match
    // pixel-for-pixel. MaterialManager caches by desc, so all objects of one material
    // share a single instanced PSO. Both gbuffer + shadow variants are required; if either
    // fails to compile we disable instancing for this object (no half-instanced state).
    if (!renderer) { return; }
    if (GetGraphicsShaderPath() != L"shaders/gbuffer.hlsl") { return; }
    // I0: material shader overrides have no instanced counterpart — a batch would silently draw
    // them with the plain instanced shader (no sway etc.). Disable instancing for such objects.
    for (const auto& md : matDatas_)
    {
        if (md && !md->shaderOverride.empty()) { return; }
    }
    // Glass: a glass-only slot has no G-buffer or shadow draw at all (the batch draws every submesh), and a
    // split slot's shadow cutoff differs from its G-buffer one (kGlassShadowCutoff) while the instanced
    // shaders read one value for both.
    for (const auto& md : matDatas_)
    {
        if (md && md->IsThinTranslucent()) { return; }
    }

    Material::GraphicsDesc gd = BuildGraphicsDesc(renderer);
    gd.shaderFile = L"shaders/gbuffer_instcb.hlsl";

    std::shared_ptr<Material> shadow;
    if (CastsShadow() || ShadowSwitchedOff()) // switched off by the level's flag: still buildable back on (RenderableObject::Init)
    {
        // Shadow desc built BEFORE the slot-params define: depth-only ignores materials, so
        // multi- and single-slot objects share one instanced CSM PSO per define set.
        Material::GraphicsDesc sd = BuildShadowDesc(renderer, gd); // -> gbuffer_instcb_csm.hlsl
        shadow = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, sd);
        if (!shadow || !shadow->GetPipelineState()) { return; }
        renderer->GetMaterialManager()->LinkLinearDepthVariant(renderer, *shadow); // plan S4: spot views
    }

    // B2b: multi-slot objects instance through the per-slot-CB variant (the batch loops
    // submeshes, binding each slot's textures + a b2 params slice — see InstancedDrawBatch).
    if (MultiSlotDraw())
    {
        gd.defines.emplace_back("INSTCB_SLOT_PARAMS", "1");
    }
    auto gfx = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, gd);
    if (!gfx || !gfx->GetPipelineState()) { return; }

    instancedGraphicsMaterial_ = std::move(gfx);
    instancedShadowMaterial_ = std::move(shadow);

    // C1b: per-slot instanced PSOs (same desc, slot defines/cull patched per slot). The batch
    // binds these inside its submesh loop; a failed slot build falls back to the slot-0 variant.
    slotInstancedGraphicsMaterials_.clear();
    if (MultiSlotDraw())
    {
        slotInstancedGraphicsMaterials_.resize(matDatas_.size());
        slotInstancedGraphicsMaterials_[0] = instancedGraphicsMaterial_;
        for (size_t i = 1; i < matDatas_.size(); ++i)
        {
            Material::GraphicsDesc sgd = gd; // instcb + INSTCB_SLOT_PARAMS, slot-0 configured
            ApplySlotPipelineOverrides(sgd, i);
            auto sm = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, sgd);
            slotInstancedGraphicsMaterials_[i] =
                (sm && sm->GetPipelineState()) ? sm : instancedGraphicsMaterial_;
        }
    }

    // Local-light plan S8: the multi-slot batch's per-slot instanced SHADOW PSOs -- every slot (0 too) built with
    // INSTCB_SLOT_PARAMS, so the slot CB (b2) carries its foliage weight for the sway and, on a masked slot (the masked
    // twin, CULL_NONE), its cutoff and UV transform. A failed slot falls back to the single instanced shadow PSO.
    slotInstancedShadowMaterials_.clear();
    if (MultiSlotDraw() && instancedShadowMaterial_)
    {
        slotInstancedShadowMaterials_.resize(matDatas_.size());
        for (size_t i = 0; i < matDatas_.size(); ++i)
        {
            Material::GraphicsDesc sgd = gd; // instcb + INSTCB_SLOT_PARAMS, slot-0 configured
            ApplySlotPipelineOverrides(sgd, i);
            const Material::GraphicsDesc sd = BuildShadowDesc(renderer, sgd); // -> gbuffer_instcb_csm.hlsl
            auto sm = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, sd);
            const bool usable = sm && sm->GetPipelineState();
            if (usable)
            {
                renderer->GetMaterialManager()->LinkLinearDepthVariant(renderer, *sm); // plan S4: local views
            }
            slotInstancedShadowMaterials_[i] = usable ? sm : instancedShadowMaterial_;
        }
    }
}

void GBufferRenderable::BuildIndirectMaterials(Renderer* renderer)
{
    // Occlusion plan S4: one gbuffer_indirect.hlsl PSO per material slot, built from the SAME
    // desc as the slot's own PSO (RTs, stencil, sampling defines, ALPHA_TEST, cull mode,
    // EDITOR_OBJECT_ID) with the shader and the input layout swapped -- so an indirect draw and
    // the CPU draw of one submesh compile the same pixel shader permutation. The same two
    // exclusions as instancing: a material shader override has no indirect counterpart, and the
    // layout assumes the PNTUV vertex the MeshManager produces. Any failure leaves the list empty,
    // which keeps the object on the CPU path (no half-indirect object).
    slotIndirectGraphicsMaterials_.clear();
    if (!renderer || !GetGraphicsMaterial()) { return; }
    if (GetGraphicsShaderPath() != L"shaders/gbuffer.hlsl") { return; }
    if (GetInputLayoutKey() != "PosNormTanUV") { return; }
    for (const auto& md : matDatas_)
    {
        if (md && !md->shaderOverride.empty()) { return; }
    }
    const size_t slots = std::max<size_t>(matDatas_.size(), 1);
    std::vector<std::shared_ptr<Material>> built(slots);
    for (size_t i = 0; i < slots; ++i)
    {
        // A glass-only slot has no G-buffer draw: null, which GpuScene reads as "this group draws
        // nothing anywhere" (its index count is zeroed for the camera and every shadow view alike).
        if (SlotIsGlassOnly(i)) { continue; }
        Material::GraphicsDesc gd = BuildGraphicsDesc(renderer); // slot-0 configured desc
        ApplySlotPipelineOverrides(gd, i);
        gd.shaderFile = L"shaders/gbuffer_indirect.hlsl";
        gd.inputLayoutKey = "PosNormTanUV_InstCasterId";
        auto m = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, gd);
        if (!m || !m->GetPipelineState()) { return; }
        built[i] = std::move(m);
    }
    slotIndirectGraphicsMaterials_ = std::move(built);
}

void GBufferRenderable::FillInstanceData(render::InstancePerObject& out) const
{
    FillInstanceDataForSlot(out, 0);
}

void GBufferRenderable::FillInstanceDataForSlot(render::InstancePerObject& out, size_t slot) const
{
    out.world = GetModelMatrix().m;
    out.prevWorld = GetPreviousModelMatrix().m;

    // Slot `slot`'s params (slot 0 for the instanced CB array, whose multi-slot draws (B2b) ignore
    // these material fields anyway -- the PS reads the per-slot CB (b2) -- but world/prevWorld/
    // objectId stay per-instance). S4: the GPU registry asks for each submesh's own slot.
    const std::vector<MaterialParams>& params = RenderParams();
    const MaterialParams& p = params[slot < params.size() ? slot : 0];
    out.baseColor = DirectX::XMFLOAT4(p.baseColor.x, p.baseColor.y, p.baseColor.z, p.baseColor.w);
    out.metalRough = DirectX::XMFLOAT2(p.metalRough.x, p.metalRough.y);
    out.alphaCutoff = p.alphaCutoff; // C1 (single-slot instanced; multi-slot uses b2)
    out.mrMultiply = p.mrMultiply;
    out.texOffsScale = DirectX::XMFLOAT4(p.texOffsScale.x, p.texOffsScale.y, p.texOffsScale.z, p.texOffsScale.w);
    out.texFlags = DirectX::XMFLOAT4(p.texFlags.x, p.texFlags.y, p.texFlags.z, p.texFlags.w);
    out.objectId = ToObjectId32(GetEditorObjectId());
    const auto e = p.EmissiveLinear() * InstanceEmissiveScale(); // plan L's level
    out.emissive = DirectX::XMFLOAT3(e.x, e.y, e.z);
    out.windStrength = EffectiveWindStrength(p.windStrength); // W3 uniform per object; W8 distance fade
    out.windLeafScale = GetWindLeafScaleWorld();
    // The slot's foliage weight (GpuScene's caster ids are one per submesh, so each carries
    // its own; the multi-slot instanced gbuffer reads its own from the slot CB).
    out.windFoliage = p.windFoliage;
    out.windTrunkStiff = windTrunkStiffness_;
}

float GBufferRenderable::EffectiveWindStrength(float rawWindStrength) const
{
    if (rawWindStrength <= 0.0f) { return 0.0f; } // keep the exact no-wind early-out
    return rawWindStrength * vfx::WindDistanceFade(GetRenderPosition());
}

float GBufferRenderable::GetWindLeafScaleWorld() const
{
    const Mesh* mesh = GetMesh();
    if (!mesh) { return 0.0f; }
    const float objScale = mesh->GetWindLeafScale();
    if (!(objScale > 0.0f)) { return 0.0f; }
    const Math::float3 s = GetScale();
    return objScale * std::max({ std::abs(s.x), std::abs(s.y), std::abs(s.z) });
}

bool GBufferRenderable::RecordGraphics(Renderer* renderer, ID3D12GraphicsCommandList* cl, RenderContext& ctx, const Camera& camera, uint8_t* cbData)
{
    if (!renderer)
    {
        return false;
    }

    if (MaterialData* md = GetMaterialDataForSlot(currentDrawSlot_))
    {
        const Material* mat = CurrentGraphicsMaterial();
        md->StageGBufferBindings(renderer, ctx, 0, 0, mat && mat->IsBindless());
        md->StageGBufferSurfaceParams(renderer, ctx, 2);
    }
    else
    {
        MaterialData::StageNeutralGBufferSurfaceParams(renderer, ctx, 2);
    }

    return RenderableObject::RecordGraphics(renderer, cl, ctx, camera, cbData);
}

void GBufferRenderable::ConfigureGraphicsPipeline(Renderer* renderer, Material::GraphicsDesc& desc) const
{
    RenderableObject::ConfigureGraphicsPipeline(renderer, desc);

    // The object-id channel (render::kObjectIdChannel) between the velocity and the aux target: Renderer::BindGBuffer's slots.
    desc.numRT = 5 + render::kObjectIdTargets;
    if (renderer)
    {
        desc.rtvFormats[0] = renderer->GetGBuffer0Format();
        desc.rtvFormats[1] = renderer->GetGBuffer1Format();
        desc.rtvFormats[2] = renderer->GetGBuffer2Format();
        desc.rtvFormats[3] = renderer->GetGBufferVelocityFormat();
        if constexpr (render::kObjectIdChannel) { desc.rtvFormats[4] = renderer->GetObjectIdFormat(); }
        desc.rtvFormats[4 + render::kObjectIdTargets] = renderer->GetGBufferAuxFormat();
        desc.dsvFormat = renderer->GetDeferredDepthFormat();
    }

    // C1b: the object's base material IS slot 0's pipeline — sampling defines + ALPHA_TEST +
    // cull mode come from slot 0's MaterialData (per-slot PSOs replace C1's union-of-flags;
    // slots 1+ get their own materials in BuildSlotMaterials).
    ApplySlotPipelineOverrides(desc, 0);
    if constexpr (render::kObjectIdChannel) { desc.defines.emplace_back("EDITOR_OBJECT_ID", "1"); }
    // I0: a material file can override the gbuffer shader ("shader" key — vegetation sway etc.).
    // Applied here, NOT in ApplySlotPipelineOverrides — the instanced descs reuse that helper
    // with their own shader. The shadow PSO follows automatically: BuildShadowDesc derives
    // <shader>_csm.hlsl from this desc's shaderFile.
    if (!matDatas_.empty() && matDatas_[0] && !matDatas_[0]->shaderOverride.empty())
    {
        desc.shaderFile = matDatas_[0]->shaderOverride;
    }

    desc.depth.StencilEnable = TRUE;
    desc.depth.StencilReadMask = 0x80;
    desc.depth.StencilWriteMask = 0x80;
    desc.depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.depth.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    desc.depth.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    desc.depth.FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
    desc.depth.BackFace = desc.depth.FrontFace;
}

bool GBufferRenderable::AllSlotsGlassOnly() const
{
    if (!hasGlassOnlySlot_) { return false; }
    // A single-material draw is slot 0's (Render); a multi-slot one draws every slot.
    const size_t drawn = MultiSlotDraw() ? matDatas_.size() : std::min<size_t>(matDatas_.size(), 1);
    for (size_t i = 0; i < drawn; ++i)
    {
        if (!SlotIsGlassOnly(i)) { return false; }
    }
    return drawn > 0;
}

void GBufferRenderable::BuildGlassMaterials(Renderer* renderer)
{
    slotGlassMaterials_.clear();
    slotGlassDepthMaterials_.clear();
    slotGlassReflMaterials_.clear();
    hasGlassOnlySlot_ = false;
    bool anyGlass = false;
    for (const auto& md : matDatas_)
    {
        if (md && md->IsThinTranslucent()) { anyGlass = true; }
        if (md && md->IsGlassOnly()) { hasGlassOnlySlot_ = true; }
    }
    if (!renderer || !anyGlass) { return; }
    // glass.hlsl's VS reads the PNTUV vertex (POSITION/NORMAL/TANGENT/TEXCOORD0) the MeshManager produces.
    if (GetInputLayoutKey() != "PosNormTanUV")
    {
        LOG_WARNING(logging::LogCategory::Render, "glass material slots need the PosNormTanUV layout (this object has {}): not drawn",
                    GetInputLayoutKey());
        return;
    }

    std::vector<std::shared_ptr<Material>> built(matDatas_.size());
    std::vector<std::shared_ptr<Material>> builtDepth(matDatas_.size());
    std::vector<std::shared_ptr<Material>> builtRefl(matDatas_.size());
    bool anyBuilt = false;
    bool anyRefl = false;
    for (size_t i = 0; i < matDatas_.size(); ++i)
    {
        const MaterialData* md = matDatas_[i].get();
        if (!md || !md->IsThinTranslucent()) { continue; }

        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/glass.hlsl";
        gd.inputLayoutKey = GetInputLayoutKey();
        gd.defines.emplace_back("GLASS_MATERIAL", "1");
        gd.defines.emplace_back("NORMALMAP_IS_RG", md->normalIsRG ? "1" : "0");
        gd.defines.emplace_back("MR_LAYOUT_GLTF", md->mrLayoutGltf ? "1" : "0");
        // The translucent pass's targets (TransparentStaticMesh's): scene colour, velocity, object id.
        gd.numRT = 2 + render::kObjectIdTargets;
        if constexpr (render::kObjectIdChannel)
        {
            gd.rtvFormats[2] = renderer->GetObjectIdFormat();
            gd.defines.emplace_back("EDITOR_OBJECT_ID", "1");
            gd.blend.RenderTarget[2].BlendEnable = FALSE;
            gd.blend.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        gd.rtvFormats[0] = renderer->GetSceneColorFormat();
        gd.rtvFormats[1] = renderer->GetGBufferVelocityFormat();
        gd.dsvFormat = renderer->GetDsvFormat();
        gd.depth.DepthEnable = TRUE;
        gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        gd.depth.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        gd.depth.StencilEnable = FALSE;
        // Over what is behind: target = colour + target * (1 - alpha), alpha = 1 - the share that
        // goes through (glass.hlsl), so a glass behind this one stays in the picture.
        gd.blend.IndependentBlendEnable = TRUE;
        gd.blend.RenderTarget[0].BlendEnable = TRUE;
        gd.blend.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        gd.blend.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        gd.blend.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        gd.blend.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        gd.blend.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        gd.blend.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        gd.blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gd.blend.RenderTarget[1].BlendEnable = FALSE;
        gd.blend.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gd.raster.CullMode = md->doubleSided ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;

        auto m = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, gd);
        bool usable = m && m->GetPipelineState() &&
                      m->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) >= sizeof(GlassMaterialCB);
        // The CB is written as one struct: every field must sit where the shader reads it.
        const struct { const char* name; size_t offset; } kFields[] = {
            { "world", offsetof(GlassMaterialCB, world) },
            { "prevWorld", offsetof(GlassMaterialCB, prevWorld) },
            { "absorptionThickness", offsetof(GlassMaterialCB, absorptionThickness) },
            { "matExtra", offsetof(GlassMaterialCB, matExtra) },
            { "objectId", offsetof(GlassMaterialCB, objectId) },
            { "matBaseColor", offsetof(GlassMaterialCB, matBaseColor) },
            { "matSurface", offsetof(GlassMaterialCB, matSurface) },
            { "matTexFlags", offsetof(GlassMaterialCB, matTexFlags) },
            { "matTexOffsScale", offsetof(GlassMaterialCB, matTexOffsScale) },
            { "matGlass", offsetof(GlassMaterialCB, matGlass) },
        };
        for (const auto& f : kFields)
        {
            Material::CBufferField info{};
            // An unread field may be stripped from the reflection; only a PRESENT field must agree.
            if (usable && m->GetCBFieldInfo(0, f.name, info) && info.offset != f.offset)
            {
                LOG_ERROR(logging::LogCategory::Render, "glass.hlsl GlassParams.{} is at {} in the shader, {} in GlassMaterialCB",
                          f.name, info.offset, f.offset);
                usable = false;
            }
        }
        // The depth prepass twin: the same VS (so the colour pass's GREATER_EQUAL meets the very same
        // depth), PSDepthOnly, every colour write off, depth written.
        Material::GraphicsDesc dd = gd;
        dd.psEntry = "PSDepthOnly";
        dd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        for (UINT rt = 0; rt < dd.numRT; ++rt)
        {
            dd.blend.RenderTarget[rt].BlendEnable = FALSE;
            dd.blend.RenderTarget[rt].RenderTargetWriteMask = 0;
        }
        auto depth = usable ? renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, dd) : nullptr;
        usable = usable && depth && depth->GetPipelineState() &&
                 depth->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) ==
                     m->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment);
        if (!usable)
        {
            LOG_WARNING(logging::LogCategory::Render, "glass material slot {} has no usable PSO: not drawn", i);
            continue;
        }
        // The glass-reflection G-buffer twin (Pass_GlassReflGbuffer): the same VS, PSReflGbuffer into the gb1-format
        // normal target at the reflection's resolution, the nearest surface winning as in the panes' prepass
        // (glass_refl_prepass.hlsl). Optional: without it the slot reflects the sky alone, as before 2026-12-05.
        Material::GraphicsDesc rd = gd;
        rd.psEntry = "PSReflGbuffer";
        rd.numRT = 1;
        rd.rtvFormats[0] = renderer->GetGBuffer1Format();
        for (UINT rt = 1; rt < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++rt) { rd.rtvFormats[rt] = DXGI_FORMAT_UNKNOWN; }
        rd.blend = D3D12_BLEND_DESC{};
        rd.blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        rd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        auto refl = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, rd);
        if (refl && refl->GetPipelineState() &&
            refl->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment) ==
                m->GetCBSizeBytesAligned(0, render::kConstantBufferAlignment))
        {
            builtRefl[i] = std::move(refl);
            anyRefl = true;
        }
        else
        {
            LOG_WARNING(logging::LogCategory::Render,
                        "glass material slot {} has no glass-reflection PSO: it reflects the sky alone", i);
        }
        built[i] = std::move(m);
        builtDepth[i] = std::move(depth);
        anyBuilt = true;
    }
    if (anyBuilt)
    {
        slotGlassMaterials_ = std::move(built);
        slotGlassDepthMaterials_ = std::move(builtDepth);
        if (anyRefl) { slotGlassReflMaterials_ = std::move(builtRefl); }
    }
}

D3D12_GPU_DESCRIPTOR_HANDLE GBufferRenderable::GlassSamplerTable(Renderer* renderer)
{
    D3D12_SAMPLER_DESC aniso = *SamplerManager::AnisoWrap(render::g_textureAnisotropy); // textures.anisotropy
    aniso.MipLODBias = renderer->GetDlssMipBias();
    const auto samplerDescs = std::array{
        *SamplerManager::LinearClamp(),
        *SamplerManager::ComparisonLinearClamp(),
        *SamplerManager::LinearClamp(),
        aniso
    };
    return renderer->GetSamplerManager()->GetTable(renderer, samplerDescs);
}

size_t GBufferRenderable::StageGlassDraws(Renderer* renderer, const D3D12_CPU_DESCRIPTOR_HANDLE* passSrvs, UINT lod,
                                          GlassDraw* out)
{
    Mesh* mesh = GetMesh();
    if (!renderer || !mesh || slotGlassMaterials_.empty() || matDatas_.empty()) { return 0; }
    const D3D12_CPU_DESCRIPTOR_HANDLE nullTex = renderer->NullMaterialTextureSrv();
    const D3D12_CPU_DESCRIPTOR_HANDLE depthCopySrv = renderer->GetDeferredForFrame().depthCopySRV;
    const D3D12_CPU_DESCRIPTOR_HANDLE skyVisSrv = renderer->GetDeferredForFrame().skyVisSRV;

    const auto& subs = mesh->SubmeshesForLod(lod);
    const bool multi = MultiSlotDraw();
    constexpr UINT kAlign = render::kConstantBufferAlignment;
    size_t count = 0;
    for (size_t s = 0; s < subs.size(); ++s)
    {
        const size_t slot = multi ? std::min<size_t>(subs[s].materialSlot, matDatas_.size() - 1) : 0;
        Material* const glass = slot < slotGlassMaterials_.size() ? slotGlassMaterials_[slot].get() : nullptr;
        const MaterialData* const md = matDatas_[slot].get();
        if (!glass || !md) { continue; }
        if (count >= kMaxGlassDraws)
        {
            // The list is on the stack and fixed: the glass submeshes past it are not drawn, and say so. Until 2026-11-18
            // it held 8 with no check: a ninth glass submesh wrote past it (an assert in Debug, the stack in Release).
            LOG_WARNING_ONCE_PER_MESSAGE(logging::LogCategory::Render,
                "glass: '{}' has more than {} glass submeshes at LOD {}: the rest are not drawn",
                GetGeometryPath(), kMaxGlassDraws, lod);
            break;
        }
        const MaterialParams& p = DrawParamsForSlot(slot);

        const UINT cbSize = glass->GetCBSizeBytesAligned(0, kAlign);
        auto alloc = renderer->GetFrameResource()->AllocDynamic(cbSize, kAlign);
        if (!alloc.cpu) { continue; }
        std::memset(alloc.cpu, 0, cbSize); // the ring-poison guard (RenderableObject::Render)
        GlassMaterialCB cb{};
        cb.world = GetModelMatrix();
        cb.prevWorld = GetPreviousModelMatrix();
        cb.absorptionThickness = Math::float4(0.0f, 0.0f, 0.0f, kGlassMaterialThickness);
        cb.tintRoughness = Math::float4(1.0f, 1.0f, 1.0f, p.metalRough.y);
        cb.matExtra = Math::float4(md->glassIor, 1.0f, 0.0f, 0.0f);
        cb.objectId = ToObjectId32(GetEditorObjectId());
        cb.matBaseColor = p.baseColor;
        cb.matSurface = Math::float4(p.metalRough.x, p.metalRough.y, md->glassTransmission, p.alphaCutoff);
        cb.matTexFlags = p.texFlags;
        cb.matTexOffsScale = p.texOffsScale;
        cb.matGlass = Math::float4(md->hasTransmission ? 1.0f : 0.0f, p.mrMultiply, md->glassWall, 0.0f);
        std::memcpy(alloc.cpu, &cb, sizeof(cb));

        // The pass's t0..t16 with the slot's normal map at t6, then albedo / MR / transmission at t17..t19,
        // the opaque depth copy at t20 (the refraction's landing; glassRefraction.x is 0 without it), the RT sky
        // visibility at t21 (glassSkyVis.x gates it). An absent map binds the null texture; its flag keeps the
        // shader from reading it. Without `passSrvs` (the reflection G-buffer) only the draw's own maps: the frame's
        // targets there are not yet what the colour pass reads (the depth copy is Main_Transparent's).
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, GLASS_MATERIAL_SRV_COUNT> srvs{};
        srvs.fill(nullTex);
        if (passSrvs)
        {
            std::copy(passSrvs, passSrvs + render::kGlassPassSrvCount, srvs.begin());
            srvs[GLASS_T_OPAQUE_DEPTH] = depthCopySrv.ptr != 0 ? depthCopySrv : nullTex;
            srvs[GLASS_T_SKY_VIS] = skyVisSrv.ptr != 0 ? skyVisSrv : nullTex;
        }
        srvs[GLASS_T_NORMAL_MAP] = md->hasNormal ? md->normal.GetSRVCPU() : nullTex;
        srvs[GLASS_T_MAT_ALBEDO] = md->hasAlbedo ? md->albedo.GetSRVCPU() : nullTex;
        srvs[GLASS_T_MAT_MR] = md->hasMR ? md->mr.GetSRVCPU() : nullTex;
        srvs[GLASS_T_MAT_TRANSMISSION] = md->hasTransmission ? md->transmission.GetSRVCPU() : nullTex;

        out[count++] = GlassDraw{ static_cast<UINT>(s), static_cast<uint32_t>(slot), alloc.gpu,
                                  renderer->StageSrvUavTable(srvs).gpu };
    }
    return count;
}

void GBufferRenderable::RenderTranslucent(Renderer* renderer, ID3D12GraphicsCommandList* cl, const Camera& /*camera*/,
                                          D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    Mesh* mesh = GetMesh();
    if (!renderer || !cl || !mesh || slotGlassMaterials_.empty() || matDatas_.empty()) { return; }
    const render::GlassPassSrvs* passSrvs = renderer->DirectInputs().Glass();
    if (!passSrvs) { return; } // a shadow map is missing this frame: no glass, as for the panes

    const D3D12_GPU_DESCRIPTOR_HANDLE samplers = GlassSamplerTable(renderer);
    // The camera tier, no dithered crossfade: a BLENDED surface drawn at two tiers would be drawn twice.
    const UINT lod = GetCameraLod();
    // Each glass submesh's bindings, staged once for its two draws: the depth prepass over ALL of them
    // first (the object's nearest glass surface wins the depth test), then the colour pass.
    std::array<GlassDraw, kMaxGlassDraws> drawStore;
    const size_t drawCount = StageGlassDraws(renderer, passSrvs->data(), lod, drawStore.data());

    for (int pass = 0; pass < 2; ++pass)
    {
        const std::vector<std::shared_ptr<Material>>& psos = pass == 0 ? slotGlassDepthMaterials_ : slotGlassMaterials_;
        for (size_t k = 0; k < drawCount; ++k)
        {
            const GlassDraw& d = drawStore[k];
            Material* const pso = d.slot < psos.size() ? psos[d.slot].get() : nullptr;
            if (!pso) { continue; }
            auto h = renderer->GetRenderContextPool()->Acquire();
            auto& ctx = h.ref();
            ctx.cbv[0] = d.cb;
            ctx.cbv[1] = viewCB; // Pass_Translucent's GlassView CB
            ctx.srvTable[0] = d.srvs;
            ctx.samplerTable[0] = samplers;
            if (!pso->Bind(cl, ctx, false))
            {
                render::ReportMissingGBufferBindings(this, d.slot, "GBufferRenderable::RenderTranslucent");
                continue;
            }
            mesh->DrawSubmesh(cl, d.submesh, lod);
        }
    }
}

void GBufferRenderable::RenderGlassReflection(Renderer* renderer, ID3D12GraphicsCommandList* cl, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    Mesh* mesh = GetMesh();
    if (!renderer || !cl || !mesh || slotGlassReflMaterials_.empty() || matDatas_.empty()) { return; }
    const D3D12_GPU_DESCRIPTOR_HANDLE samplers = GlassSamplerTable(renderer);
    // RenderTranslucent's tier: the G-buffer must hold the very surface the colour pass shades.
    const UINT lod = GetCameraLod();
    std::array<GlassDraw, kMaxGlassDraws> drawStore;
    const size_t drawCount = StageGlassDraws(renderer, /*passSrvs=*/nullptr, lod, drawStore.data());
    for (size_t k = 0; k < drawCount; ++k)
    {
        const GlassDraw& d = drawStore[k];
        Material* const pso = d.slot < slotGlassReflMaterials_.size() ? slotGlassReflMaterials_[d.slot].get() : nullptr;
        if (!pso) { continue; }
        auto h = renderer->GetRenderContextPool()->Acquire();
        auto& ctx = h.ref();
        ctx.cbv[0] = d.cb;
        ctx.cbv[1] = viewCB; // Pass_GlassReflGbuffer's GlassView CB
        ctx.srvTable[0] = d.srvs;
        ctx.samplerTable[0] = samplers;
        if (!pso->Bind(cl, ctx, false))
        {
            render::ReportMissingGBufferBindings(this, d.slot, "GBufferRenderable::RenderGlassReflection");
            continue;
        }
        mesh->DrawSubmesh(cl, d.submesh, lod);
    }
}
