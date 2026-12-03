#include "materials/MaterialData.h"
#include "rendering/core/RasterSettings.h" // render::g_textureAnisotropy
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/streaming/StreamingSettings.h" // A3: material textures load streamable
#include "rendering/descriptors/SamplerManager.h"
#include "rhi/BindlessHeap.h" // A6: texture indices for the bindless permutations
#include "materials/MaterialSurfaceParamsGpu.h" // R24: was InstanceTypes.h
#include <algorithm>
#include <array>
#include <string>

using Microsoft::WRL::ComPtr;

const char* ShadingModelToString(ShadingModel model)
{
    switch (model)
    {
    case ShadingModel::DefaultLit: return "defaultLit";
    case ShadingModel::TwoSidedFoliage: return "twoSidedFoliage";
    case ShadingModel::Terrain: return "terrain";
    case ShadingModel::Water: return "water"; // logs only; deliberately not parseable
    case ShadingModel::ThinTranslucent: return "thinTranslucent";
    default: return "defaultLit";
    }
}

bool TryParseShadingModel(std::string_view text, ShadingModel& outModel)
{
    if (text == "defaultLit")
    {
        outModel = ShadingModel::DefaultLit;
        return true;
    }
    if (text == "twoSidedFoliage")
    {
        outModel = ShadingModel::TwoSidedFoliage;
        return true;
    }
    if (text == "terrain")
    {
        outModel = ShadingModel::Terrain;
        return true;
    }
    if (text == "thinTranslucent")
    {
        outModel = ShadingModel::ThinTranslucent;
        return true;
    }
    return false;
}

bool MaterialData::UsesTexture(const std::function<bool(const std::wstring&)>& pred) const
{
    if (!pred) { return false; }
    return (!albedoSourcePath.empty()   && pred(albedoSourcePath)) ||
           (!mrSourcePath.empty()       && pred(mrSourcePath))     ||
           (!normalSourcePath.empty()   && pred(normalSourcePath)) ||
           (!emissiveSourcePath.empty() && pred(emissiveSourcePath)) ||
           (!transmissionSourcePath.empty() && pred(transmissionSourcePath));
}

bool MaterialData::LoadAlbedo(Renderer* r, ID3D12GraphicsCommandList* upload, const std::wstring& path,
                              std::vector<ComPtr<ID3D12Resource>>* keepAlive)
{
    albedoSourcePath = path;
    Texture2D::CreateDesc d{};
    d.path  = path;
    d.usage = Texture2D::Usage::AlbedoSRGB;
    // Masked slots: preserve alpha-test coverage across the WIC-built mip chain (requires the
    // caller to set alphaMask/alphaCutoff BEFORE loading — see MaterialDataManager).
    d.alphaCoverageCutoff = (alphaMask && alphaCutoff >= 0.0f) ? alphaCutoff : -1.0f;
    SetStreamable(d);
    if (albedo.CreateFromFile(r, upload, d, keepAlive)) { hasAlbedo = true; return true; }
    return false;
}

// Texture streaming A3: material textures load their non-streaming tail only; the manager streams
// the rest in by distance. Off with the manager (or under the A2 forceMips test knob).
void MaterialData::SetStreamable(Texture2D::CreateDesc& d)
{
    d.streamable = streaming::g_enabled && streaming::g_forceMips == 0;
    d.residentMips = streaming::kNonStreamingMips;
}

bool MaterialData::LoadMR(Renderer* r, ID3D12GraphicsCommandList* upload, const std::wstring& path,
                          std::vector<ComPtr<ID3D12Resource>>* keepAlive)
{
    mrSourcePath = path;
    Texture2D::CreateDesc d{};
    d.path  = path;
    d.usage = Texture2D::Usage::MetalRough;
    SetStreamable(d);
    if (mr.CreateFromFile(r, upload, d, keepAlive)) { hasMR = true; return true; }
    return false;
}

bool MaterialData::LoadNormal(Renderer* r, ID3D12GraphicsCommandList* upload, const std::wstring& path,
                              std::vector<ComPtr<ID3D12Resource>>* keepAlive)
{
    normalSourcePath = path;
    Texture2D::CreateDesc d{};
    d.path       = path;
    d.usage      = Texture2D::Usage::NormalMap;
    d.normalIsRG = normalIsRG;
    SetStreamable(d);
    if (normal.CreateFromFile(r, upload, d, keepAlive)) { hasNormal = true; return true; }
    return false;
}

bool MaterialData::LoadEmissive(Renderer* r, ID3D12GraphicsCommandList* upload, const std::wstring& path,
                                std::vector<ComPtr<ID3D12Resource>>* keepAlive)
{
    emissiveSourcePath = path;
    Texture2D::CreateDesc d{};
    d.path  = path;
    d.usage = Texture2D::Usage::AlbedoSRGB; // a colour, authored in sRGB like the base colour
    SetStreamable(d);
    if (emissive.CreateFromFile(r, upload, d, keepAlive)) { hasEmissive = true; return true; }
    return false;
}

bool MaterialData::LoadTransmission(Renderer* r, ID3D12GraphicsCommandList* upload, const std::wstring& path,
                                    std::vector<ComPtr<ID3D12Resource>>* keepAlive)
{
    transmissionSourcePath = path;
    Texture2D::CreateDesc d{};
    d.path  = path;
    d.usage = Texture2D::Usage::LinearData; // glTF's transmission texture is linear (R); an _SRGB DDS reads UNORM
    SetStreamable(d);
    if (transmission.CreateFromFile(r, upload, d, keepAlive)) { hasTransmission = true; return true; }
    return false;
}

void MaterialData::ConfigureDefinesForGBuffer(Material::GraphicsDesc& gd) const
{
    auto& defs = gd.defines;
    auto eraseKey = [&](const char* k){
        defs.erase(std::remove_if(defs.begin(), defs.end(),
                                  [&](const auto& p){ return p.first == k; }), defs.end());
    };
    eraseKey("NORMALMAP_IS_RG");
    eraseKey("MR_LAYOUT_GLTF");
    eraseKey("SHADING_MODEL_ID");

    defs.emplace_back("NORMALMAP_IS_RG", normalIsRG   ? "1" : "0");
    defs.emplace_back("MR_LAYOUT_GLTF",  mrLayoutGltf ? "1" : "0");
    // A glass slot's G-buffer draw is its OPAQUE half (the texels its alpha test keeps): plain
    // default-lit. ThinTranslucent itself never reaches the G-buffer -- the light pass has no case for it.
    const ShadingModel gbufferModel = IsThinTranslucent() ? ShadingModel::DefaultLit : shadingModel;
    defs.emplace_back("SHADING_MODEL_ID", std::to_string(static_cast<uint32_t>(gbufferModel)));
}

// The material textures in the FIXED order the shaders declare them (albedo, MR, normal) --
// gbuffer.hlsl binds t0/t1/t2 and gbuffer_inst.hlsl t1/t2/t3, and a register is a POSITION.
//
// This used to skip absent textures and pack densely, which silently shifted every later texture
// down a slot. A material with an albedo and a normal but NO MR -- the tent presets are exactly
// that, `useMR: false` with a hand-set roughness -- therefore bound its NORMAL map as gMR and left
// gNormalMap pointing at whatever the descriptor ring happened to hold. `texFlags` saved the MR
// read (it multiplies the sampled value by 0), but the normal branch is gated ON, so the shader
// sampled an unwritten descriptor: a different stale texture every frame, which is precisely the
// flicker that was reported.
//
// Absent slots are filled with a sibling's SRV rather than a dedicated dummy texture. The content
// is irrelevant -- `texFlags` guarantees the shader discards it -- and what actually matters is
// that the descriptor is VALID and the positions are right. A material with no textures at all
// returns 0; StageGBufferBindings then binds the renderer's null texture in all three places.
size_t MaterialData::GatherGBufferSRVs(D3D12_CPU_DESCRIPTOR_HANDLE* dst) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE filler{};
    if (hasAlbedo)      { filler = albedo.GetSRVCPU(); }
    else if (hasNormal) { filler = normal.GetSRVCPU(); }
    else if (hasMR)     { filler = mr.GetSRVCPU(); }
    if (filler.ptr == 0)
    {
        return 0;
    }
    dst[0] = hasAlbedo ? albedo.GetSRVCPU() : filler;
    dst[1] = hasMR     ? mr.GetSRVCPU()     : filler;
    dst[2] = hasNormal ? normal.GetSRVCPU() : filler;
    dst[3] = hasEmissive ? emissive.GetSRVCPU() : filler; // unread without the map (texIndices.w)
    return kGBufferSrvCount;
}

size_t MaterialData::AppendGBufferSRVs(std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kGBufferSrvCount>& dst, size_t offset) const
{
    return GatherGBufferSRVs(dst.data() + offset);
}

size_t MaterialData::AppendGBufferSRVs(D3D12_CPU_DESCRIPTOR_HANDLE* dst, size_t& inoutCount) const
{
    const size_t appended = GatherGBufferSRVs(dst + inoutCount);
    inoutCount += appended;
    return appended;
}

void MaterialData::GatherGBufferIndices(std::uint32_t dst[4]) const
{
    constexpr std::uint32_t kInvalid = render::BindlessHeap::kInvalidIndex;
    std::uint32_t filler = kInvalid;
    if (hasAlbedo)      { filler = albedo.BindlessIndex(); }
    else if (hasNormal) { filler = normal.BindlessIndex(); }
    else if (hasMR)     { filler = mr.BindlessIndex(); }
    if (filler == kInvalid) { filler = render::BindlessHeap::kNullTextureIndex; }
    const auto pick = [&](bool has, const Texture2D& t)
    {
        const std::uint32_t i = has ? t.BindlessIndex() : filler;
        return i == kInvalid ? filler : i;
    };
    dst[0] = pick(hasAlbedo, albedo);
    dst[1] = pick(hasMR, mr);
    dst[2] = pick(hasNormal, normal);
    // The flag as well as the slot: no map = kNoEmissiveMap. A map not in the heap yet still says
    // "present" (the null slot samples black for a frame, then the swap names it).
    dst[3] = hasEmissive ? (emissive.BindlessIndex() == kInvalid ? render::BindlessHeap::kNullTextureIndex
                                                                 : emissive.BindlessIndex())
                         : kNoEmissiveMap;
}

void MaterialData::StageGBufferBindings(Renderer* r, RenderContext& ctx,
                                        UINT srvTableRegister, UINT samplerTableRegister,
                                        bool bindless)
{
    const uint64_t frameNumber = r->GetTotalFrameNumber();
    std::lock_guard lck(cacheMtx_);
    // A material with NO textures -- only a tint and metal/rough, which is what the importer writes
    // for a glTF material without images (the_bathroom_free's Glass) -- is a surface like any other:
    // texFlags keeps the shader on its tint. It used to stage nothing here, so Material::Bind refused
    // the draw and logged UNBOUND: the bathroom's glass shelves never drew, and on the indirect pass a
    // run whose sampler came from such a material dropped every group in it to per-group draws.
    if (bindless) {
        // A6: the textures travel as indices in SurfaceParams (a textureless material's are the
        // bindless null texture, GatherGBufferIndices); the table is not a root parameter of this PSO.
    }
    else if (gbufferSrvCache_.frameNumber == frameNumber && gbufferSrvCache_.gpu.ptr != 0) {
        ctx.srvTable[srvTableRegister] = gbufferSrvCache_.gpu;
    }
    else {
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kGBufferSrvCount> srvs{};
        if (GatherGBufferSRVs(srvs.data()) == 0) {
            srvs.fill(r->NullMaterialTextureSrv()); // the root signature declares t0..t2 regardless
        }
        if (srvs[0].ptr != 0) {
            auto tbl = r->StageSrvUavTable(srvs, kGBufferSrvCount);
            ctx.srvTable[srvTableRegister] = tbl.gpu;
            gbufferSrvCache_.frameNumber = frameNumber;
            gbufferSrvCache_.gpu = tbl.gpu;
        }
    }
    // DLSS: bias material sampling toward sharper mips when rendering below display res (the
    // sampler cache keys by desc; the bias is quantized so mode changes reuse a few variants).
    D3D12_SAMPLER_DESC aniso = *SamplerManager::AnisoWrap(render::g_textureAnisotropy); // textures.anisotropy
    aniso.MipLODBias = r->GetDlssMipBias();
    ctx.samplerTable[samplerTableRegister] = r->GetSamplerManager()->Get(r, aniso);
}

void MaterialData::StageGBufferSurfaceParams(Renderer* r, RenderContext& ctx, UINT cbvRegister)
{
    if (!r || cbvRegister >= RenderContext::kMaxBindings) { return; }

    const uint64_t frameNumber = r->GetTotalFrameNumber();
    std::lock_guard lck(cacheMtx_);
    if (surfaceCbCache_.frameNumber != frameNumber || surfaceCbCache_.gpu == 0)
    {
        auto cb = r->GetFrameResource()->AllocDynamic(
            sizeof(render::MaterialSurfaceParamsGpu), render::kConstantBufferAlignment);
        FillGBufferSurfaceParams(*static_cast<render::MaterialSurfaceParamsGpu*>(cb.cpu));
        surfaceCbCache_.frameNumber = frameNumber;
        surfaceCbCache_.gpu = cb.gpu;
    }
    ctx.cbv[cbvRegister] = surfaceCbCache_.gpu;
}

void MaterialData::FillGBufferSurfaceParams(render::MaterialSurfaceParamsGpu& out) const
{
    out.subsurfaceColor = DirectX::XMFLOAT3(
        surfaceParams.subsurfaceColor.x, surfaceParams.subsurfaceColor.y, surfaceParams.subsurfaceColor.z);
    out.transmissionStrength = surfaceParams.transmissionStrength;
    out.ambientOcclusion = surfaceParams.ambientOcclusion;
    out.indirectSpecularScale = surfaceParams.indirectSpecularScale;
    out.transmissionAlbedoPower = surfaceParams.transmissionAlbedoPower;
    out.transmissionNormalWeight = surfaceParams.transmissionNormalWeight;
    out.terrainTiling = DirectX::XMFLOAT4(
        surfaceParams.terrainZoneSize,
        surfaceParams.terrainRotationDegrees * (3.14159265358979323846f / 180.0f),
        surfaceParams.terrainScaleVariation,
        surfaceParams.terrainBlend);
    out.terrainEdgeParams = DirectX::XMFLOAT4(
        surfaceParams.terrainEdgeBreakup,
        surfaceParams.terrainEdgeDetail,
        0.0f,
        0.0f);
    std::uint32_t idx[4];
    GatherGBufferIndices(idx); // A6: fresh every frame (a swap or a fade renames a slot)
    out.texIndices = DirectX::XMUINT4(idx[0], idx[1], idx[2], idx[3]);
}

void MaterialData::StageNeutralGBufferSurfaceParams(Renderer* r, RenderContext& ctx, UINT cbvRegister)
{
    static MaterialData neutral;
    neutral.StageGBufferSurfaceParams(r, ctx, cbvRegister);
}
