#include "rendering/core/RenderGraphPassContext.h" // R23.1: the pass context, not the graph
#include "rendering/lighting/Skybox.h"
#include "core/logging/Log.h"
#include "core/vfs/Vfs.h"
#include "rhi/GpuAlloc.h"
#include "rendering/core/RenderConstants.h" // P16.1 g_preExposure
#include "rendering/core/Renderer.h"
#include "rhi/UploadManager.h"
#include "rhi/FrameResource.h"
#include "rendering/meshes/MeshPrimitives.h"
#include "rendering/view/Camera.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <system_error>

using Microsoft::WRL::ComPtr;

namespace
{
// P16.3b -- this sky's horizontal illuminance, in cube units, read back off `_diffuse.dds`.
//
// The irradiance cube stores E(N)/PI for every normal N, so the +Y face's centre texel IS the up
// direction and the answer is PI times its luminance. That is the number the authored lux is
// divided by, which is what makes "12,000 lx" mean the same thing on a cube that came out of the
// importer bright and one that came out dim.
//
// The file is read a second time here rather than threaded out of TextureCube: it is 49 KB, it is
// uncompressed R16G16B16A16_FLOAT by construction (BC6H on a 32^2 cube saves nothing and costs
// banding on the one resource that must stay smooth), and a loader that stayed ignorant of what its
// pixels mean is worth more than the microsecond. 0 on any surprise, which disables the
// calibration rather than scaling by a guess.
float MeasureCubeUpIlluminance(const std::wstring& diffPath)
{
    const vfs::File f = vfs::Open(diffPath);
    if (!f) { return 0.0f; }

    // DDS magic + 124-byte header + 20-byte DX10 header, then face 0. The +Y face is index 2.
    constexpr long kHeader = 4 + 124 + 20;
    constexpr int  kFace = 32;
    constexpr long kFaceBytes = (long)kFace * kFace * 4 * (long)sizeof(uint16_t);
    const long texelOffset = kHeader + 2 * kFaceBytes + ((long)kFace / 2 * kFace + kFace / 2) * 4 * (long)sizeof(uint16_t);
    uint16_t texel[4]{};
    if (!f.Read(static_cast<std::uint64_t>(texelOffset), texel, sizeof(texel))) { return 0.0f; }

    // half -> float, the plain way: this runs once per level load.
    const auto half = [](uint16_t h) -> float
    {
        const uint32_t sign = (uint32_t)(h >> 15) << 31;
        uint32_t exp = (h >> 10) & 0x1F;
        uint32_t man = h & 0x3FF;
        if (exp == 0)
        {
            if (man == 0) { const uint32_t z = sign; float o; std::memcpy(&o, &z, 4); return o; }
            while ((man & 0x400) == 0) { man <<= 1; --exp; }
            ++exp; man &= 0x3FF;
        }
        else if (exp == 31)
        {
            const uint32_t inf = sign | 0x7F800000u | (man << 13); float o; std::memcpy(&o, &inf, 4); return o;
        }
        const uint32_t bits = sign | ((exp + 112) << 23) | (man << 13);
        float o; std::memcpy(&o, &bits, 4);
        return o;
    };

    const float r = half(texel[0]), g = half(texel[1]), b = half(texel[2]);
    const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (!std::isfinite(luma) || luma <= 0.0f) { return 0.0f; }
    return 3.14159265358979f * luma;
}

// Which IBL path a level took gets asked about after the fact, from a headless capture, so it is
// a session-log record (grep "[ibl]"; the retained sessions are the history). A silent fallback
// to the legacy mip chain is exactly the thing that looks like "F8 did nothing".
void LogIbl(logging::LogLevel level, const char* text)
{
    logging::WriteRaw(level, logging::LogCategory::Render, text);
}

class SkyboxUniformBinder final : public RenderableObject::UniformBinder
{
public:
    explicit SkyboxUniformBinder(Skybox& owner) : owner_(owner) {}

    void RebuildHandles(RenderableObject& owner) override
    {
        viewHandle_ = {};
        projHandle_ = {};
        prevViewHandle_ = {};
        prevProjHandle_ = {};
        projNoJitterHandle_ = {};
        prevProjNoJitterHandle_ = {};
        exposureHandle_ = {};
        lightPreExposureHandle_ = {};

        if (Material* material = owner.GetGraphicsMaterial())
        {
            viewHandle_ = material->ComputeCBFieldHandle(0, "view");
            projHandle_ = material->ComputeCBFieldHandle(0, "proj");
            prevViewHandle_ = material->ComputeCBFieldHandle(0, "prevView");
            prevProjHandle_ = material->ComputeCBFieldHandle(0, "prevProj");
            projNoJitterHandle_ = material->ComputeCBFieldHandle(0, "projNoJitter");
            prevProjNoJitterHandle_ = material->ComputeCBFieldHandle(0, "prevProjNoJitter");
            exposureHandle_ = material->ComputeCBFieldHandle(0, "exposure");
            lightPreExposureHandle_ = material->ComputeCBFieldHandle(0, "lightPreExposure");
            sunHandle_ = material->ComputeCBFieldHandle(0, "skySunDirection");
            illuminanceHandle_ = material->ComputeCBFieldHandle(0, "skyIlluminance");
            planetHandle_ = material->ComputeCBFieldHandle(0, "skyPlanet");
            skyExposureHandle_ = material->ComputeCBFieldHandle(0, "skyExposure");
            light1DirectionHandle_ = material->ComputeCBFieldHandle(0, "skyLight1Direction");
            light1IlluminanceHandle_ = material->ComputeCBFieldHandle(0, "skyLight1Illuminance");
            moonDiscHandle_ = material->ComputeCBFieldHandle(0, "skyMoonDisc");
            moonDisc2Handle_ = material->ComputeCBFieldHandle(0, "skyMoonDisc2");
            moonGlowHandle_ = material->ComputeCBFieldHandle(0, "skyMoonGlow");
            nightGlowHandle_ = material->ComputeCBFieldHandle(0, "nightGlow");
            nightLayersHandle_ = material->ComputeCBFieldHandle(0, "nightLayers");
            nightRowHandle_[0] = material->ComputeCBFieldHandle(0, "nightRow0");
            nightRowHandle_[1] = material->ComputeCBFieldHandle(0, "nightRow1");
            nightRowHandle_[2] = material->ComputeCBFieldHandle(0, "nightRow2");
            udsHandle_[0] = material->ComputeCBFieldHandle(0, "udsSkyParams");
            udsHandle_[1] = material->ComputeCBFieldHandle(0, "udsSkyGlow");
            udsHandle_[2] = material->ComputeCBFieldHandle(0, "udsSkySun");
            udsHandle_[3] = material->ComputeCBFieldHandle(0, "udsSkyMoon");
        }
    }

    void UpdateMainCB(RenderableObject& owner, Renderer* /*renderer*/, const Camera& camera, uint8_t* cbData) override
    {
        Material* material = owner.GetGraphicsMaterial();
        if (!material) { return; }

        UpdateUniform(owner, viewHandle_, material, camera.GetViewMatrix(), cbData);
        UpdateUniform(owner, projHandle_, material, camera.GetProjMatrix(), cbData);
        UpdateUniform(owner, prevViewHandle_, material, camera.GetPrevViewMatrix(), cbData);
        UpdateUniform(owner, prevProjHandle_, material, camera.GetPrevProjMatrix(), cbData);
        UpdateUniform(owner, projNoJitterHandle_, material, camera.GetProjMatrixNoJitter(), cbData);
        UpdateUniform(owner, prevProjNoJitterHandle_, material, camera.GetPrevProjMatrixNoJitter(), cbData);
        // THE LIGHT TARGET IS PRE-EXPOSED (2026-10-15, UE's View.PreExposure): the sky is written into it
        // multiplied by the frame's pre-exposure, like the lighting, spot and point passes; compose reads
        // it back to radiance in fp32 and applies the factor once to everything it writes. (P16.1 had the
        // sky stay raw because compose squared it otherwise -- compose now divides it out.) Raw, an FP16
        // target clipped every sun glint at 65504 cd/m2. B2 decodes its storage-exposed LUT first.
        UpdateUniform(owner, exposureHandle_, material, owner_.GetExposure(), cbData);
        UpdateUniform(owner, lightPreExposureHandle_, material, render::g_preExposure, cbData);
        const auto& v = owner_.SkyViewFrame();
        UpdateUniform(owner, sunHandle_, material, v.SkySunDirection, cbData);
        UpdateUniform(owner, illuminanceHandle_, material, v.SkyIlluminance, cbData);
        UpdateUniform(owner, planetHandle_, material, v.SkyPlanet, cbData);
        UpdateUniform(owner, skyExposureHandle_, material, v.SkyExposure, cbData);
        UpdateUniform(owner, light1DirectionHandle_, material, v.SkyLight1Direction, cbData);
        UpdateUniform(owner, light1IlluminanceHandle_, material, v.SkyLight1Illuminance, cbData);
        UpdateUniform(owner, moonDiscHandle_, material, v.SkyMoonDisc, cbData);
        UpdateUniform(owner, moonDisc2Handle_, material, v.SkyMoonDisc2, cbData);
        UpdateUniform(owner, moonGlowHandle_, material, owner_.MoonGlow(), cbData);
        // N2: the night sky; drawn only over the procedural sky (row0.w is 0 otherwise).
        NightSkyFrameData night = owner_.NightSky();
        if (v.SkyPlanet[3] == 0.0f) { night.nightRow0[3] = 0.0f; }
        UpdateUniform(owner, nightGlowHandle_, material, night.nightGlow, cbData);
        UpdateUniform(owner, nightLayersHandle_, material, night.nightLayers, cbData);
        UpdateUniform(owner, nightRowHandle_[0], material, night.nightRow0, cbData);
        UpdateUniform(owner, nightRowHandle_[1], material, night.nightRow1, cbData);
        UpdateUniform(owner, nightRowHandle_[2], material, night.nightRow2, cbData);
        // Ultra Dynamic Sky's sky material over the atmosphere (uds_sky.hlsli); glow.w 0 = off.
        const UdsSkyFrameData& uds = owner_.UdsSky();
        UpdateUniform(owner, udsHandle_[0], material, uds.params, cbData);
        UpdateUniform(owner, udsHandle_[1], material, uds.glow, cbData);
        UpdateUniform(owner, udsHandle_[2], material, uds.sun, cbData);
        UpdateUniform(owner, udsHandle_[3], material, uds.moon, cbData);
    }

private:
    Skybox& owner_;
    Material::CBFieldHandle viewHandle_{};
    Material::CBFieldHandle projHandle_{};
    Material::CBFieldHandle prevViewHandle_{};
    Material::CBFieldHandle prevProjHandle_{};
    Material::CBFieldHandle projNoJitterHandle_{};
    Material::CBFieldHandle prevProjNoJitterHandle_{};
    Material::CBFieldHandle exposureHandle_{};
    Material::CBFieldHandle lightPreExposureHandle_{};
    Material::CBFieldHandle sunHandle_{}, illuminanceHandle_{}, planetHandle_{}, skyExposureHandle_{};
    Material::CBFieldHandle light1DirectionHandle_{}, light1IlluminanceHandle_{}, moonDiscHandle_{}, moonDisc2Handle_{};
    Material::CBFieldHandle moonGlowHandle_{};
    Material::CBFieldHandle nightGlowHandle_{}, nightLayersHandle_{};
    Material::CBFieldHandle nightRowHandle_[3]{};
    Material::CBFieldHandle udsHandle_[4]{};
};
} // namespace

void Skybox::Init(Renderer* renderer,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    if (!renderer) {
        return;
    }

    // If the texture has not been loaded via LoadDDS yet, we can optionally try it here
    if (!cube_.GetResource() && !path_.empty()) {
        // The result was thrown away, and a refused file left a cube with no resource that was bound all the same.
        if (!cube_.CreateFromDDS(renderer, uploadCmdList, path_, uploadKeepAlive)) {
            LOG_ERROR(logging::LogCategory::Render, "skybox: the sky file was not loaded ({}): this level has no file sky "
                      "-- its readers get a null cube", path_);
        }
    }

    // F8: pick up the F7 IBL siblings, if this sky was imported with them. Discovery is by NAME
    // rather than by a level field on purpose -- the importer writes them next to the cube, so a
    // path is all the information needed, and a level cannot get into a state where it points at a
    // sky whose derivatives belong to a different one.
    //
    // All three must load or none is used. A half-set would mean sampling a prefiltered cube with
    // no BRDF term, which is not "slightly wrong", it is a different lighting model.
    if (!hasIbl_ && cube_.GetResource() && !path_.empty())
    {
        const std::filesystem::path base(path_);
        std::filesystem::path stem = base;
        stem.replace_extension();
        const std::wstring specPath = stem.wstring() + L"_spec.dds";
        const std::wstring diffPath = stem.wstring() + L"_diffuse.dds";
        // Scene independent and shared, so it normally lives in the textures root -- but look
        // beside the cube first, so a sky folder straight out of the importer (or a staging
        // directory) is self-contained and testable without installing anything.
        const std::wstring lutBeside = (base.parent_path() / L"brdf_lut.dds").wstring();
        const std::wstring lutPath = vfs::Exists(lutBeside)
            ? lutBeside
            : std::wstring(L"textures/brdf_lut.dds");

        const bool filesPresent = vfs::Exists(specPath) && vfs::Exists(diffPath) && vfs::Exists(lutPath);

        if (filesPresent)
        {
            const bool specOk = specCube_.CreateFromDDS(renderer, uploadCmdList, specPath, uploadKeepAlive);
            const bool diffOk = irradianceCube_.CreateFromDDS(renderer, uploadCmdList, diffPath, uploadKeepAlive);
            Texture2D::CreateDesc lutDesc;
            lutDesc.path = lutPath;
            lutDesc.usage = Texture2D::Usage::LinearData;
            brdfLut_.SetMemTag(MemTag::Sky);
            const bool lutOk = brdfLut_.CreateFromFile(renderer, uploadCmdList, lutDesc, uploadKeepAlive);
            hasIbl_ = specOk && diffOk && lutOk;
            if (hasIbl_) { measuredUpIlluminance_ = MeasureCubeUpIlluminance(diffPath); }

            char msg[512];
            std::snprintf(msg, sizeof(msg),
                "[ibl] %s  spec=%d diffuse=%d lut=%d  specMips=%u  upIlluminance=%.4f units"
                "  authored=%.0f lx  ->  physical scale x%.1f",
                hasIbl_ ? "split-sum ON" : "FAILED, falling back to the sky mip chain",
                (int)specOk, (int)diffOk, (int)lutOk, specCube_.GetMips(),
                measuredUpIlluminance_, illuminanceLux_, PhysicalScale());
            LogIbl(hasIbl_ ? logging::LogLevel::Info : logging::LogLevel::Warning, msg);
        }
        else
        {
            LogIbl(logging::LogLevel::Warning,
                   "[ibl] no F7 derivatives beside this skybox; using the legacy sky mip "
                   "chain (re-import the HDRI to get them)");
        }
    }

    // B4 can supply derivatives even for skies without F7 siblings. The BRDF is scene independent.
    if (!brdfLut_.GetResource())
    {
        Texture2D::CreateDesc desc;
        desc.path = L"textures/brdf_lut.dds"; desc.usage = Texture2D::Usage::LinearData;
        brdfLut_.SetMemTag(MemTag::Sky);
        brdfLut_.CreateFromFile(renderer, uploadCmdList, desc, uploadKeepAlive);
    }

    // Type-correct null descriptors keep the HDRI/editor path valid without atmosphere resources.
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; // [0] a 2D null, [1] a cube null
    if (FAILED(gpu::CreateDescriptorHeap(renderer->GetDevice(), &hd, MemTag::Sky, L"Skybox.NullSkyViewHeap", IID_PPV_ARGS(&nullSkyViewHeap_))))
    {
        LOG_ERROR(logging::LogCategory::Render, "skybox null atmosphere descriptor allocation failed");
        return;
    }
    nullSkyViewSrv_ = nullSkyViewHeap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
    renderer->GetDevice()->CreateShaderResourceView(nullptr, &sd, nullSkyViewSrv_);
    // The same for the file sky's own slot (t0 here, and every table EnvironmentSrv goes into): a null of the CUBE's
    // dimension -- the 2D one above in a TextureCube slot would be the wrong-type descriptor GBV reports as 939 / 940.
    nullCubeSrv_ = nullSkyViewSrv_;
    nullCubeSrv_.ptr += renderer->GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC cubeDesc{};
    cubeDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; cubeDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    cubeDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; cubeDesc.TextureCube.MipLevels = 1;
    renderer->GetDevice()->CreateShaderResourceView(nullptr, &cubeDesc, nullCubeSrv_);

    // Build the cube geometry
    BuildCubeMesh_(renderer, uploadCmdList, uploadKeepAlive);

    if (!GetUniformBinder())
    {
        SetUniformBinder(std::make_unique<SkyboxUniformBinder>(*this));
    }

    RenderableObject::Init(renderer, uploadCmdList, uploadKeepAlive);
}

bool Skybox::RecordGraphics(Renderer* renderer, ID3D12GraphicsCommandList* cl, RenderContext& ctx, const Camera& camera, uint8_t* cbData)
{
    // t3 (time-of-day N1): the moon's texture, or the same type-correct null as the LUTs -- the table is
    // always full, and the shader reads t3 only when skyMoonDisc2.y says the texture is ready.
    const bool moonTexture = skyViewFrame_.SkyPlanet[3] != 0 && skyViewFrame_.SkyMoonDisc2[1] != 0.0f && moonSrv_.ptr != 0;
    // t4 (N2): the Milky Way's map, read only when night.layers[1] says it exists.
    const bool nightMap = skyViewFrame_.SkyPlanet[3] != 0 && nightSky_.nightLayers[1] > 0.0f && nightMapSrv_.ptr != 0;
    ctx.srvTable[0] = renderer->StageSrvUavTable({FileCubeSrv(),
        skyViewFrame_.SkyPlanet[3] != 0 ? skyViewSrv_ : nullSkyViewSrv_,
        skyViewFrame_.SkyPlanet[3] != 0 ? transmittanceSrv_ : nullSkyViewSrv_,
        moonTexture ? moonSrv_ : nullSkyViewSrv_,
        nightMap ? nightMapSrv_ : nullSkyViewSrv_}).gpu;
    ctx.samplerTable[0] = renderer->GetSamplerManager()->Get(renderer, *SamplerManager::LinearClamp());

    RenderableObject::RecordGraphics(renderer, cl, ctx, camera, cbData);
    return true;
}

void Skybox::BuildCubeMesh_(Renderer* r,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<ComPtr<ID3D12Resource>>* keepAlive)
{
    std::vector<VertexPNTUV> cubeVerts;
    std::vector<uint32_t> cubeIndices;
    BuildCubeCW(cubeVerts, cubeIndices);

    SetMesh(std::make_shared<Mesh>()); // 5b: own the mesh explicitly (no base default)
    GetMesh()->CreateGPU_PNTUV(r->GetDevice(), uploadCmdList, keepAlive, cubeVerts, cubeIndices.data(), (UINT)cubeIndices.size(), true);
}

void Skybox::ConfigureGraphicsPipeline(Renderer* renderer, Material::GraphicsDesc& desc) const
{
    RenderableObject::ConfigureGraphicsPipeline(renderer, desc);

    desc.numRT = 2;
    if (renderer)
    {
        desc.rtvFormats[0] = renderer->GetLightTargetFormat();
        desc.rtvFormats[1] = renderer->GetGBufferVelocityFormat();
    }
    desc.depth.DepthEnable = TRUE;
    desc.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;      // do not write depth
    desc.depth.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL; // reverse-Z depth test for the sky
    desc.raster.CullMode = D3D12_CULL_MODE_NONE;             // render from the inside
    desc.blend.RenderTarget[0].BlendEnable = FALSE;
    desc.blend.RenderTarget[1].BlendEnable = FALSE;
    desc.blend.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
}

float Skybox::MeasureUpIlluminance(const std::wstring& diffusePath)
{
    return MeasureCubeUpIlluminance(diffusePath);
}

void Skybox::DeclareEnvironment(RenderGraphPassContext& ctx, D3D12_RESOURCE_STATES state) const
{
    for (auto* resource : environmentResource_) if (resource) ctx.Use(resource, state);
}
