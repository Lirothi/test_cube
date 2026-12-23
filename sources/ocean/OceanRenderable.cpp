#include "ocean/OceanRenderable.h"
#include "shaders/shared/ocean_slots.h" // the surface's registers by name (R5.3)
#include "rendering/core/RasterSettings.h" // render::g_textureAnisotropy
#include "rendering/core/RenderConstants.h" // P16.1 g_preExposure

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <vector>

#include "rendering/view/Camera.h"
#include "rendering/scene/SceneFrameData.h" // R6.4c: the render half's frame -- the sun, the camera, the sky, the glint
#include "core/threading/ThreadRole.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "rendering/lighting/DirectionalLight.h"
#include "core/Helpers.h" // ThrowIfFailed
#include "materials/Material.h"
#include "rhi/GpuAlloc.h"
#include "rendering/core/RenderContextPool.h"
#include "rendering/core/RenderGraphPassContext.h" // R23.1: the pass context, not the graph
#include "rendering/core/RenderStats.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/UploadBatch.h"
#include "rendering/core/GpuIdlePoint.h" // R8.2d: the caustics atlas waits through the frame's point
#include "rhi/DeferredRelease.h" // R16.10: the water mask's old crossings
#include "core/logging/Log.h"
#include "rendering/descriptors/SamplerManager.h"
#include "rendering/lighting/Skybox.h"
#include "rendering/wind/WindState.h" // W8: g_windFreeze pins the shared wind/ocean clock
#include "shaders/shared/shader_types.h"
#include "shaders/shared/water_mask_lid.h" // LidCB's fields, once (R5.3)
#include "ocean/OceanWaterType.h" // BodyColour
#include "shaders/shared/ocean_water_mask.h" // WaterMaskCB's fields, once (R5.3)

using Microsoft::WRL::ComPtr;

namespace
{
    struct OceanVertex
    {
        float px;
        float py;
        float pz;
        float u;
        float v;
    };

    struct MeshData
    {
        std::vector<OceanVertex> vertices;
        std::vector<uint32_t> indices;
    };

    constexpr int kOverlap = 2;

    int ClipLevelHalfSize(uint32_t vertexDensity)
    {
        return static_cast<int>((vertexDensity + 1u) * 4u - 1u);
    }

    void AppendMesh(MeshData& dst, const MeshData& src,
        const Math::float3& translation, const Math::float3& scale)
    {
        const uint32_t baseVertex = static_cast<uint32_t>(dst.vertices.size());
        dst.vertices.reserve(dst.vertices.size() + src.vertices.size());
        dst.indices.reserve(dst.indices.size() + src.indices.size());

        for (const auto& v : src.vertices)
        {
            OceanVertex out = v;
            out.px = v.px * scale.x + translation.x;
            out.py = v.py * scale.y + translation.y;
            out.pz = v.pz * scale.z + translation.z;
            dst.vertices.push_back(out);
        }

        for (uint32_t idx : src.indices)
        {
            dst.indices.push_back(baseVertex + idx);
        }
    }

    MeshData BuildPlane(int width, int height, const Math::float3& pivot,
        bool geomorphOffsetInUv, bool morphShiftX = false, bool morphShiftZ = false,
        int trianglesShift = 0)
    {
        MeshData mesh;
        const int vertCount = (width + 1) * (height + 1);
        mesh.vertices.resize(static_cast<size_t>(vertCount));
        mesh.indices.resize(static_cast<size_t>(width * height * 6));

        for (int i = 0; i <= height; ++i)
        {
            for (int j = 0; j <= width; ++j)
            {
                const int index = j + i * (width + 1);
                int x = j;
                int z = i;

                const Math::float3 normalPos(static_cast<float>(x), 1.0f, static_cast<float>(z));

                if ((x & 1) != 0)
                {
                    const bool cond = morphShiftX ^ ((x & 3) == 3);
                    x += cond ? 1 : -1;
                }
                if ((z & 1) != 0)
                {
                    const bool cond = morphShiftZ ^ ((z & 3) == 3);
                    z += cond ? 1 : -1;
                }

                OceanVertex v{};
                v.px = normalPos.x - pivot.x;
                v.py = normalPos.y - pivot.y;
                v.pz = normalPos.z - pivot.z;
                if (geomorphOffsetInUv)
                {
                    v.u = static_cast<float>(x) - normalPos.x;
                    v.v = static_cast<float>(z) - normalPos.z;
                }
                else
                {
                    v.u = 0.0f;
                    v.v = 0.0f;
                }
                mesh.vertices[static_cast<size_t>(index)] = v;
            }
        }

        size_t tri = 0;
        for (int i = 0; i < height; ++i)
        {
            for (int j = 0; j < width; ++j)
            {
                const int k = j + i * (width + 1);
                if (((i + j + trianglesShift) & 1) == 0)
                {
                    mesh.indices[tri++] = static_cast<uint32_t>(k);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + width + 1);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + width + 2);

                    mesh.indices[tri++] = static_cast<uint32_t>(k);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + width + 2);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + 1);
                }
                else
                {
                    mesh.indices[tri++] = static_cast<uint32_t>(k);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + width + 1);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + 1);

                    mesh.indices[tri++] = static_cast<uint32_t>(k + 1);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + width + 1);
                    mesh.indices[tri++] = static_cast<uint32_t>(k + width + 2);
                }
            }
        }

        return mesh;
    }

    MeshData BuildRing(int clipLevelHalfSize)
    {
        MeshData ring;
        const int k = clipLevelHalfSize;
        const int shortSide = (k + 1) / 2 + kOverlap;
        const int longSide = k - 1;
        const int sum = longSide + shortSide;
        const bool shortMorphShift = ((shortSide / 2) % 2) == 1;

        const Math::float3 pivot = (Math::float3(1.0f, 0.0f, 0.0f) + Math::float3(0.0f, 0.0f, 1.0f)) * static_cast<float>(k + 1);

        const MeshData bottomLeft = BuildPlane(shortSide, shortSide, pivot, true, false, false);
        AppendMesh(ring, bottomLeft, Math::float3(0.0f, 0.0f, 0.0f), Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData middleLeft = BuildPlane(shortSide, longSide, pivot, true, false, shortMorphShift);
        AppendMesh(ring, middleLeft, Math::float3(0.0f, 0.0f, static_cast<float>(shortSide)), Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData topLeft = BuildPlane(shortSide, shortSide, pivot, true, false, !shortMorphShift);
        AppendMesh(ring, topLeft, Math::float3(0.0f, 0.0f, static_cast<float>(sum)), Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData topMiddle = BuildPlane(longSide, shortSide, pivot, true, shortMorphShift, !shortMorphShift);
        AppendMesh(ring, topMiddle,
            Math::float3(static_cast<float>(shortSide), 0.0f, static_cast<float>(sum)),
            Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData topRight = BuildPlane(shortSide, shortSide, pivot, true, !shortMorphShift, !shortMorphShift);
        AppendMesh(ring, topRight,
            Math::float3(static_cast<float>(sum), 0.0f, static_cast<float>(sum)),
            Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData middleRight = BuildPlane(shortSide, longSide, pivot, true, !shortMorphShift, shortMorphShift);
        AppendMesh(ring, middleRight,
            Math::float3(static_cast<float>(sum), 0.0f, static_cast<float>(shortSide)),
            Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData bottomRight = BuildPlane(shortSide, shortSide, pivot, true, !shortMorphShift, false);
        AppendMesh(ring, bottomRight,
            Math::float3(static_cast<float>(sum), 0.0f, 0.0f),
            Math::float3(1.0f, 1.0f, 1.0f));

        const MeshData bottomMiddle = BuildPlane(longSide, shortSide, pivot, true, shortMorphShift, false);
        AppendMesh(ring, bottomMiddle,
            Math::float3(static_cast<float>(shortSide), 0.0f, 0.0f),
            Math::float3(1.0f, 1.0f, 1.0f));

        return ring;
    }

    MeshData BuildSkirt(int clipLevelHalfSize, float outerBorderScale)
    {
        MeshData skirt;
        const int borderVertCount = clipLevelHalfSize + kOverlap;
        const int scale = 2;

        Math::float3 pivot = Math::float3(-1.0f, 0.0f, -1.0f)
            * static_cast<float>(borderVertCount) * (1.0f + 2.0f * outerBorderScale)
            + Math::float3(1.0f, 0.0f, 1.0f);

        const MeshData quad = BuildPlane(1, 1, Math::float3(0.0f, 0.0f, 0.0f), false);
        const MeshData hStrip = BuildPlane(borderVertCount, 1, Math::float3(0.0f, 0.0f, 0.0f), false);
        const MeshData vStrip = BuildPlane(1, borderVertCount, Math::float3(0.0f, 0.0f, 0.0f), false);

        outerBorderScale *= static_cast<float>(borderVertCount * scale);
        const Math::float3 cornerQuadScale(outerBorderScale, 1.0f, outerBorderScale);
        const Math::float3 stripScaleVert(static_cast<float>(scale), 1.0f, outerBorderScale);
        const Math::float3 stripScaleHor(outerBorderScale, 1.0f, static_cast<float>(scale));

        AppendMesh(skirt, quad, pivot + Math::float3(0.0f, 0.0f, 0.0f), cornerQuadScale);
        AppendMesh(skirt, hStrip, pivot + Math::float3(outerBorderScale, 0.0f, 0.0f), stripScaleVert);
        AppendMesh(skirt, quad,
            pivot + Math::float3(outerBorderScale + borderVertCount * scale, 0.0f, 0.0f), cornerQuadScale);
        AppendMesh(skirt, vStrip,
            pivot + Math::float3(0.0f, 0.0f, outerBorderScale), stripScaleHor);
        AppendMesh(skirt, vStrip,
            pivot + Math::float3(outerBorderScale + borderVertCount * scale, 0.0f, outerBorderScale), stripScaleHor);
        AppendMesh(skirt, quad,
            pivot + Math::float3(0.0f, 0.0f, outerBorderScale + borderVertCount * scale), cornerQuadScale);
        AppendMesh(skirt, hStrip,
            pivot + Math::float3(outerBorderScale, 0.0f, outerBorderScale + borderVertCount * scale), stripScaleVert);
        AppendMesh(skirt, quad,
            pivot + Math::float3(outerBorderScale + borderVertCount * scale, 0.0f,
                outerBorderScale + borderVertCount * scale), cornerQuadScale);

        return skirt;
    }
}

class OceanRenderable::OceanUniformBinder final : public RenderableObject::UniformBinder
{
public:
    explicit OceanUniformBinder(OceanRenderable& owner) : owner_(owner) {}

    void RebuildHandles(RenderableObject& owner) override
    {
        if (Material* material = owner.GetGraphicsMaterial())
        {
            modelHandle_ = material->ComputeCBFieldHandle(0, "model");
            viewHandle_ = material->ComputeCBFieldHandle(0, "view");
            projHandle_ = material->ComputeCBFieldHandle(0, "proj");
            prevModelHandle_ = material->ComputeCBFieldHandle(0, "prevModel");
            viewProjHandle_ = material->ComputeCBFieldHandle(0, "viewProj");
            viewProjNoJitterHandle_ = material->ComputeCBFieldHandle(0, "viewProjNoJitter");
            prevViewProjNoJitterHandle_ = material->ComputeCBFieldHandle(0, "prevViewProjNoJitter");
            invViewHandle_ = material->ComputeCBFieldHandle(0, "invView");
            invProjHandle_ = material->ComputeCBFieldHandle(0, "invProj");
            shoreViewParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreViewParams");
            shoreSdfParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreSdfParams");
            shoreDepthParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreDepthParams");
            simulationParamsHandle_ = material->ComputeCBFieldHandle(0, "simulationParams");
            viewerParamsHandle_ = material->ComputeCBFieldHandle(0, "viewerParams");
            cascadeLengthScalesHandle_ = material->ComputeCBFieldHandle(0, "cascadeLengthScales");
            inverseCascadeLengthScalesHandle_ = material->ComputeCBFieldHandle(0, "inverseCascadeLengthScales");
            clipMapParamsHandle_ = material->ComputeCBFieldHandle(0, "clipMapParams");
            prevClipMapParamsHandle_ = material->ComputeCBFieldHandle(0, "prevClipMapParams");
            clipMapViewerHandle_ = material->ComputeCBFieldHandle(0, "clipMapViewer");
            prevClipMapViewerHandle_ = material->ComputeCBFieldHandle(0, "prevClipMapViewer");
            foamParams0Handle_ = material->ComputeCBFieldHandle(0, "foamParams0");
            foamParams1Handle_ = material->ComputeCBFieldHandle(0, "foamParams1");
            foamCascadeWeightsHandle_ = material->ComputeCBFieldHandle(0, "foamCascadeWeights");
            specularParamsHandle_ = material->ComputeCBFieldHandle(0, "specularParams");
            refractionParamsHandle_ = material->ComputeCBFieldHandle(0, "refractionParams");
            subsurfaceParamsHandle_ = material->ComputeCBFieldHandle(0, "subsurfaceParams");
            heightFogParamsHandle_ = material->ComputeCBFieldHandle(0, "heightFogParams");
            normalSamplingParamsHandle_ = material->ComputeCBFieldHandle(0, "normalSamplingParams");
            shoreBehaviorParams0Handle_ = material->ComputeCBFieldHandle(0, "shoreBehaviorParams0");
            shoreBehaviorParams1Handle_ = material->ComputeCBFieldHandle(0, "shoreBehaviorParams1");
            shoreNormalMinWeightsHandle_ = material->ComputeCBFieldHandle(0, "shoreNormalMinWeights");
            shoreFoamGeometryParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreFoamGeometryParams");
            shoreFoamPatternParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreFoamPatternParams");
            shoreFoamBreakupParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreFoamBreakupParams");
            shoreFoamWindParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreFoamWindParams");
            shoreFoamAlbedoParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreFoamAlbedoParams");
            shoreSlopeParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreSlopeParams");
            shoreSwashParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreSwashParams");
            shoreLegacyDampParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreLegacyDampParams");
            shoreLegacyFoamParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreLegacyFoamParams");
            shoreLegacyFoamParams2Handle_ = material->ComputeCBFieldHandle(0, "shoreLegacyFoamParams2");
            shoreLegacyDissipationParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreLegacyDissipationParams");
            surfSimParamsHandle_ = material->ComputeCBFieldHandle(0, "surfSimParams");
            surfSimParams2Handle_ = material->ComputeCBFieldHandle(0, "surfSimParams2");
            surfSimParams3Handle_ = material->ComputeCBFieldHandle(0, "surfSimParams3");
            shoreWetnessParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreWetnessParams");
            shoreWetnessParams2Handle_ = material->ComputeCBFieldHandle(0, "shoreWetnessParams2");
            shoreSamplingParamsHandle_ = material->ComputeCBFieldHandle(0, "shoreSamplingParams");
            sunDirAmbientHandle_ = material->ComputeCBFieldHandle(0, "sunDirAmbient");
            sunColorExposureHandle_ = material->ComputeCBFieldHandle(0, "sunColorExposure");
            sunShapeParamsHandle_ = material->ComputeCBFieldHandle(0, "sunShapeParams");
            wakeParamsHandle_ = material->ComputeCBFieldHandle(0, "wakeParams");
            wakeParams2Handle_ = material->ComputeCBFieldHandle(0, "wakeParams2");
            wakeParams3Handle_ = material->ComputeCBFieldHandle(0, "wakeParams3");
            wakeParams4Handle_ = material->ComputeCBFieldHandle(0, "wakeParams4");
            wakeParams5Handle_ = material->ComputeCBFieldHandle(0, "wakeParams5");
            bodyShadowParamsHandle_ = material->ComputeCBFieldHandle(0, "bodyShadowParams");
            lampParamsHandle_ = material->ComputeCBFieldHandle(0, "lampParams"); // L7; the surf-sim surface's only
            fogParams0Handle_ = material->ComputeCBFieldHandle(0, "fogParams0");
            fogParams1Handle_ = material->ComputeCBFieldHandle(0, "fogParams1");
            fogParams2Handle_ = material->ComputeCBFieldHandle(0, "fogParams2");
            fogDebugViewHandle_ = material->ComputeCBFieldHandle(0, "fogDebugView");
            fogVolumeParamsHandle_ = material->ComputeCBFieldHandle(0, "fogVolumeParams");
            fogVolumeZParamsHandle_ = material->ComputeCBFieldHandle(0, "fogVolumeZParams");
            cloudShadowViewProjHandle_ = material->ComputeCBFieldHandle(0, "cloudShadowViewProj");
            cloudShadowParamsHandle_ = material->ComputeCBFieldHandle(0, "cloudShadowParams");
            skyParamsHandle_ = material->ComputeCBFieldHandle(0, "skyParams");
            deepScatterColorHandle_ = material->ComputeCBFieldHandle(0, "deepScatterColor");
            sssColorHandle_ = material->ComputeCBFieldHandle(0, "sssColor");
            diffuseColorHandle_ = material->ComputeCBFieldHandle(0, "diffuseColor");
            absorptionGradientParamsHandle_ = material->ComputeCBFieldHandle(0, "absorptionGradientParams");
            absorptionColorsHandle_ = material->ComputeCBFieldHandle(0, "absorptionColors");
            worldToWindHandle_ = material->ComputeCBFieldHandle(0, "worldToWind");
            windParams0Handle_ = material->ComputeCBFieldHandle(0, "windParams0");
            windParams1Handle_ = material->ComputeCBFieldHandle(0, "windParams1");
            foamTrailParams0Handle_ = material->ComputeCBFieldHandle(0, "foamTrailParams0");
            foamTrailParams1Handle_ = material->ComputeCBFieldHandle(0, "foamTrailParams1");
            foamParams2Handle_ = material->ComputeCBFieldHandle(0, "foamParams2");
            foamTintHandle_ = material->ComputeCBFieldHandle(0, "foamTint");
            depthTextureSizeHandle_ = material->ComputeCBFieldHandle(0, "depthTextureSize");
            depthParamsHandle_ = material->ComputeCBFieldHandle(0, "depthParams");
        }
        else
        {
            modelHandle_ = {};
            viewHandle_ = {};
            projHandle_ = {};
            prevModelHandle_ = {};
            viewProjHandle_ = {};
            viewProjNoJitterHandle_ = {};
            prevViewProjNoJitterHandle_ = {};
            invViewHandle_ = {};
            invProjHandle_ = {};
            shoreViewParamsHandle_ = {};
            shoreSdfParamsHandle_ = {};
            shoreDepthParamsHandle_ = {};
            simulationParamsHandle_ = {};
            viewerParamsHandle_ = {};
            cascadeLengthScalesHandle_ = {};
            inverseCascadeLengthScalesHandle_ = {};
            clipMapParamsHandle_ = {};
            prevClipMapParamsHandle_ = {};
            clipMapViewerHandle_ = {};
            prevClipMapViewerHandle_ = {};
            foamParams0Handle_ = {};
            foamParams1Handle_ = {};
            foamCascadeWeightsHandle_ = {};
            specularParamsHandle_ = {};
            refractionParamsHandle_ = {};
            subsurfaceParamsHandle_ = {};
            heightFogParamsHandle_ = {};
            normalSamplingParamsHandle_ = {};
            shoreBehaviorParams0Handle_ = {};
            shoreBehaviorParams1Handle_ = {};
            shoreNormalMinWeightsHandle_ = {};
            shoreFoamGeometryParamsHandle_ = {};
            shoreFoamPatternParamsHandle_ = {};
            shoreFoamBreakupParamsHandle_ = {};
            shoreFoamWindParamsHandle_ = {};
            shoreFoamAlbedoParamsHandle_ = {};
            shoreSlopeParamsHandle_ = {};
            shoreSwashParamsHandle_ = {};
            shoreLegacyDampParamsHandle_ = {};
            shoreLegacyFoamParamsHandle_ = {};
            shoreLegacyFoamParams2Handle_ = {};
            shoreLegacyDissipationParamsHandle_ = {};
            surfSimParamsHandle_ = {};
            surfSimParams2Handle_ = {};
            surfSimParams3Handle_ = {};
            shoreWetnessParamsHandle_ = {};
            shoreWetnessParams2Handle_ = {};
            shoreSamplingParamsHandle_ = {};
            sunDirAmbientHandle_ = {};
            sunColorExposureHandle_ = {};
            sunShapeParamsHandle_ = {};
            wakeParamsHandle_ = {};
            wakeParams2Handle_ = {};
            wakeParams3Handle_ = {};
            wakeParams4Handle_ = {};
            wakeParams5Handle_ = {};
            bodyShadowParamsHandle_ = {};
            lampParamsHandle_ = {};
            fogParams0Handle_ = {};
            fogParams1Handle_ = {};
            fogParams2Handle_ = {};
            fogDebugViewHandle_ = {};
            fogVolumeParamsHandle_ = {};
            fogVolumeZParamsHandle_ = {};
            skyParamsHandle_ = {};
            deepScatterColorHandle_ = {};
            sssColorHandle_ = {};
            diffuseColorHandle_ = {};
            absorptionGradientParamsHandle_ = {};
            absorptionColorsHandle_ = {};
            worldToWindHandle_ = {};
            windParams0Handle_ = {};
            windParams1Handle_ = {};
            foamTrailParams0Handle_ = {};
            foamTrailParams1Handle_ = {};
            foamParams2Handle_ = {};
            foamTintHandle_ = {};
            depthTextureSizeHandle_ = {};
            depthParamsHandle_ = {};
        }
    }

    void UpdateMainCB(RenderableObject& owner, Renderer* renderer, const Camera& camera, uint8_t* cbData) override
    {
        Material* material = owner.GetGraphicsMaterial();
        if (!material)
        {
            return;
        }

        const mat4& view = camera.GetViewMatrix();
        const mat4& proj = camera.GetProjMatrix();
        const mat4& invView = camera.GetInvViewMatrix();
        const mat4& invProj = camera.GetInvProjMatrix();

        UpdateUniform(owner, modelHandle_, material, owner.GetModelMatrix(), cbData);
        UpdateUniform(owner, viewHandle_, material, view, cbData);
        UpdateUniform(owner, projHandle_, material, proj, cbData);
        UpdateUniform(owner, prevModelHandle_, material, owner.GetPreviousModelMatrix(), cbData);
        UpdateUniform(owner, viewProjHandle_, material, camera.GetViewProjMatrix(), cbData);
        UpdateUniform(owner, viewProjNoJitterHandle_, material, camera.GetViewProjMatrixNoJitter(), cbData);
        UpdateUniform(owner, prevViewProjNoJitterHandle_, material, camera.GetPrevViewProjMatrixNoJitter(), cbData);
        UpdateUniform(owner, invViewHandle_, material, invView, cbData);
        UpdateUniform(owner, invProjHandle_, material, invProj, cbData);
        UpdateUniform(owner, shoreViewParamsHandle_, material, owner_.GetShoreViewParams(), cbData);
        UpdateUniform(owner, shoreSdfParamsHandle_, material, owner_.GetShoreSdfParams(), cbData);
        UpdateUniform(owner, shoreDepthParamsHandle_, material, owner_.GetShoreDepthParams(), cbData);

        UpdateUniform(owner, simulationParamsHandle_, material, owner_.GetSimulationParams(), cbData);
        UpdateUniform(owner, viewerParamsHandle_, material, owner_.GetViewerParams(), cbData);
        UpdateUniform(owner, cascadeLengthScalesHandle_, material, owner_.GetCascadeLengthScales(), cbData);
        UpdateUniform(owner, inverseCascadeLengthScalesHandle_, material, owner_.GetCascadeInvLengthScales(), cbData);
        UpdateUniform(owner, clipMapParamsHandle_, material, owner_.GetClipMapParams(), cbData);
        UpdateUniform(owner, prevClipMapParamsHandle_, material, owner_.GetPrevClipMapParams(), cbData);
        UpdateUniform(owner, clipMapViewerHandle_, material, owner_.GetClipMapViewer(), cbData);
        UpdateUniform(owner, prevClipMapViewerHandle_, material, owner_.GetPrevClipMapViewer(), cbData);
        UpdateUniform(owner, foamParams0Handle_, material, owner_.GetFoamParams0(), cbData);
        UpdateUniform(owner, foamParams1Handle_, material, owner_.GetFoamParams1(), cbData);
        UpdateUniform(owner, foamCascadeWeightsHandle_, material, owner_.GetFoamCascadeWeights(), cbData);
        UpdateUniform(owner, specularParamsHandle_, material, owner_.GetSpecularParams(), cbData);
        UpdateUniform(owner, refractionParamsHandle_, material, owner_.GetRefractionParams(), cbData);
        UpdateUniform(owner, subsurfaceParamsHandle_, material, owner_.GetSubsurfaceParams(), cbData);
        UpdateUniform(owner, heightFogParamsHandle_, material, owner_.GetHeightFogParams(), cbData);
        UpdateUniform(owner, normalSamplingParamsHandle_, material, owner_.GetNormalSamplingParams(renderer), cbData);
        UpdateUniform(owner, shoreBehaviorParams0Handle_, material, owner_.GetShoreBehaviorParams0(), cbData);
        UpdateUniform(owner, shoreBehaviorParams1Handle_, material, owner_.GetShoreBehaviorParams1(), cbData);
        UpdateUniform(owner, shoreNormalMinWeightsHandle_, material, owner_.GetShoreNormalMinWeights(), cbData);
        UpdateUniform(owner, shoreFoamGeometryParamsHandle_, material, owner_.GetShoreFoamGeometryParams(), cbData);
        UpdateUniform(owner, shoreFoamPatternParamsHandle_, material, owner_.GetShoreFoamPatternParams(), cbData);
        UpdateUniform(owner, shoreFoamBreakupParamsHandle_, material, owner_.GetShoreFoamBreakupParams(), cbData);
        UpdateUniform(owner, shoreFoamWindParamsHandle_, material, owner_.GetShoreFoamWindParams(), cbData);
        UpdateUniform(owner, shoreFoamAlbedoParamsHandle_, material, owner_.GetShoreFoamAlbedoParams(), cbData);
        UpdateUniform(owner, shoreSlopeParamsHandle_, material, owner_.GetShoreSlopeParams(), cbData);
        UpdateUniform(owner, shoreSwashParamsHandle_, material, owner_.GetShoreSwashParams(), cbData);
        UpdateUniform(owner, shoreLegacyDampParamsHandle_, material, owner_.GetShoreLegacyDampParams(), cbData);
        UpdateUniform(owner, shoreLegacyFoamParamsHandle_, material, owner_.GetShoreLegacyFoamParams(), cbData);
        UpdateUniform(owner, shoreLegacyFoamParams2Handle_, material, owner_.GetShoreLegacyFoamParams2(), cbData);
        UpdateUniform(owner, shoreLegacyDissipationParamsHandle_, material, owner_.GetShoreLegacyDissipationParams(), cbData);
        UpdateUniform(owner, surfSimParamsHandle_, material, owner_.GetSurfSimParams(), cbData);
        UpdateUniform(owner, surfSimParams2Handle_, material, owner_.GetSurfSimParams2(), cbData);
        UpdateUniform(owner, surfSimParams3Handle_, material, owner_.GetSurfSimParams3(), cbData);
        UpdateUniform(owner, shoreWetnessParamsHandle_, material, owner_.GetShoreWetnessParams(), cbData);
        UpdateUniform(owner, shoreWetnessParams2Handle_, material, owner_.GetShoreWetnessParams2(), cbData);
        UpdateUniform(owner, shoreSamplingParamsHandle_, material, owner_.GetShoreSamplingParams(), cbData);
        UpdateUniform(owner, sunDirAmbientHandle_, material, owner_.GetSunDirAmbient(), cbData);
        UpdateUniform(owner, sunColorExposureHandle_, material, owner_.GetSunColorExposure(), cbData);
        UpdateUniform(owner, sunShapeParamsHandle_, material, owner_.GetSunShapeParams(), cbData);
        UpdateUniform(owner, wakeParamsHandle_, material, owner_.GetWakeParams(), cbData);
        UpdateUniform(owner, wakeParams2Handle_, material, owner_.GetWakeParams2(), cbData);
        UpdateUniform(owner, wakeParams3Handle_, material, owner_.GetWakeParams3(), cbData);
        UpdateUniform(owner, wakeParams4Handle_, material, owner_.GetWakeParams4(), cbData);
        UpdateUniform(owner, wakeParams5Handle_, material,
                      Math::float4(std::clamp(owner_.GetRenderConfig().wakeFoamCap, 0.5f, 1.0f),
                                   std::clamp(owner_.GetRenderConfig().wakeFoamTileVary, 0.0f, 0.4f), 0.0f, 0.0f), cbData);
        UpdateUniform(owner, bodyShadowParamsHandle_, material,
                      Math::float4(std::clamp(ocean::g_sunShadowBody, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f), cbData);
        // L7: RecordGraphics decided both with the table, just before this.
        UpdateUniform(owner, lampParamsHandle_, material,
                      Math::float4(owner_.lampsBound_ ? 1.0f : 0.0f, owner_.lampShadowsBound_ ? 1.0f : 0.0f, 0.0f, 0.0f),
                      cbData);
        UpdateUniform(owner, fogParams0Handle_, material, owner_.GetFogParams0(), cbData);
        UpdateUniform(owner, fogParams1Handle_, material, owner_.GetFogParams1(), cbData);
        UpdateUniform(owner, fogParams2Handle_, material, owner_.GetFogParams2(), cbData);
        UpdateUniform(owner, fogDebugViewHandle_, material, owner_.GetFogDebugView(), cbData);
        UpdateUniform(owner, fogVolumeParamsHandle_, material, owner_.GetFogVolumeParams(), cbData);
        UpdateUniform(owner, fogVolumeZParamsHandle_, material, owner_.GetFogVolumeZParams(), cbData);
        UpdateUniform(owner, cloudShadowViewProjHandle_, material, owner_.GetCloudShadowViewProj(), cbData);
        // w carries the preset's low-sun body light (SunBodyEntry's floor): both say how much light
        // the water BODY takes, and w was the only free slot beside them.
        Math::float4 cloudShadowParams = owner_.GetCloudShadowParams();
        cloudShadowParams.w = owner_.GetRenderConfig().lowSunBodyLight;
        UpdateUniform(owner, cloudShadowParamsHandle_, material, cloudShadowParams, cbData);
        UpdateUniform(owner, skyParamsHandle_, material, owner_.GetSkyParams(), cbData);
        UpdateUniform(owner, deepScatterColorHandle_, material, owner_.GetDeepScatterColor(), cbData);
        UpdateUniform(owner, sssColorHandle_, material, owner_.GetSssColor(), cbData);
        UpdateUniform(owner, diffuseColorHandle_, material, owner_.GetDiffuseColor(), cbData);
        UpdateUniform(owner, absorptionGradientParamsHandle_, material, owner_.GetAbsorptionGradientParams(), cbData);
        // ALL 8 gradient slots, not just the used ones. The unused tail is masked out in the
        // shader, but a mask multiply is not a branch: NaN bytes left in the unwritten slots
        // poison the whole gradient (NaN * 0 = NaN) and blacked the water for a frame whenever
        // the upload-ring layout shifted under this CB (docs/bug_ocean_blink_ring_poison.md).
        const uint32_t absorptionCount = owner_.GetAbsorptionColorCount();
        for (uint32_t i = 0; i < 8u; ++i)
        {
            const uint32_t src = i < absorptionCount ? i : (absorptionCount > 0u ? absorptionCount - 1u : 0u);
            const Math::float4 key = absorptionCount > 0u ? owner_.GetAbsorptionColor(src) : Math::float4(0, 0, 0, 0);
            UpdateUniform(owner, absorptionColorsHandle_, material, key, cbData, i);
        }
        UpdateUniform(owner, worldToWindHandle_, material, owner_.GetWorldToWindMatrix(), cbData);
        UpdateUniform(owner, windParams0Handle_, material, owner_.GetWindParams0(), cbData);
        UpdateUniform(owner, windParams1Handle_, material, owner_.GetWindParams1(), cbData);
        UpdateUniform(owner, foamTrailParams0Handle_, material, owner_.GetFoamTrailParams0(), cbData);
        UpdateUniform(owner, foamTrailParams1Handle_, material, owner_.GetFoamTrailParams1(), cbData);
        UpdateUniform(owner, foamParams2Handle_, material, owner_.GetFoamParams2(), cbData);
        UpdateUniform(owner, foamTintHandle_, material, owner_.GetFoamTint(), cbData);
        UpdateUniform(owner, depthTextureSizeHandle_, material, owner_.GetDepthTextureSize(renderer), cbData);
        UpdateUniform(owner, depthParamsHandle_, material, owner_.GetDepthParams(), cbData);
    }

private:
    OceanRenderable& owner_;
    Material::CBFieldHandle modelHandle_{};
    Material::CBFieldHandle viewHandle_{};
    Material::CBFieldHandle projHandle_{};
    Material::CBFieldHandle prevModelHandle_{};
    Material::CBFieldHandle viewProjHandle_{};
    Material::CBFieldHandle viewProjNoJitterHandle_{};
    Material::CBFieldHandle prevViewProjNoJitterHandle_{};
    Material::CBFieldHandle invViewHandle_{};
    Material::CBFieldHandle invProjHandle_{};
    Material::CBFieldHandle shoreViewParamsHandle_{};
    Material::CBFieldHandle shoreSdfParamsHandle_{};
    Material::CBFieldHandle shoreDepthParamsHandle_{};
    Material::CBFieldHandle simulationParamsHandle_{};
    Material::CBFieldHandle viewerParamsHandle_{};
    Material::CBFieldHandle cascadeLengthScalesHandle_{};
    Material::CBFieldHandle inverseCascadeLengthScalesHandle_{};
    Material::CBFieldHandle clipMapParamsHandle_{};
    Material::CBFieldHandle prevClipMapParamsHandle_{};
    Material::CBFieldHandle clipMapViewerHandle_{};
    Material::CBFieldHandle prevClipMapViewerHandle_{};
    Material::CBFieldHandle foamParams0Handle_{};
    Material::CBFieldHandle foamParams1Handle_{};
    Material::CBFieldHandle foamCascadeWeightsHandle_{};
    Material::CBFieldHandle specularParamsHandle_{};
    Material::CBFieldHandle refractionParamsHandle_{};
    Material::CBFieldHandle subsurfaceParamsHandle_{};
    Material::CBFieldHandle heightFogParamsHandle_{};
    Material::CBFieldHandle fogParams0Handle_{}, fogParams1Handle_{};
    Material::CBFieldHandle fogParams2Handle_{};
    Material::CBFieldHandle fogDebugViewHandle_{};
    Material::CBFieldHandle fogVolumeParamsHandle_{}, fogVolumeZParamsHandle_{};
    Material::CBFieldHandle cloudShadowViewProjHandle_{}, cloudShadowParamsHandle_{}; // plan C3
    Material::CBFieldHandle normalSamplingParamsHandle_{};
    Material::CBFieldHandle shoreBehaviorParams0Handle_{};
    Material::CBFieldHandle shoreBehaviorParams1Handle_{};
    Material::CBFieldHandle shoreNormalMinWeightsHandle_{};
    Material::CBFieldHandle shoreFoamGeometryParamsHandle_{};
    Material::CBFieldHandle shoreFoamPatternParamsHandle_{};
    Material::CBFieldHandle shoreFoamBreakupParamsHandle_{};
    Material::CBFieldHandle shoreFoamWindParamsHandle_{};
    Material::CBFieldHandle shoreFoamAlbedoParamsHandle_{};
    Material::CBFieldHandle shoreSlopeParamsHandle_{};
    Material::CBFieldHandle shoreSwashParamsHandle_{};
    Material::CBFieldHandle shoreLegacyDampParamsHandle_{};
    Material::CBFieldHandle shoreLegacyFoamParamsHandle_{};
    Material::CBFieldHandle shoreLegacyFoamParams2Handle_{};
    Material::CBFieldHandle shoreLegacyDissipationParamsHandle_{};
    Material::CBFieldHandle surfSimParamsHandle_{};
    Material::CBFieldHandle surfSimParams2Handle_{};
    Material::CBFieldHandle surfSimParams3Handle_{};
    Material::CBFieldHandle shoreWetnessParamsHandle_{};
    Material::CBFieldHandle shoreWetnessParams2Handle_{};
    Material::CBFieldHandle shoreSamplingParamsHandle_{};
    Material::CBFieldHandle sunDirAmbientHandle_{};
    Material::CBFieldHandle sunColorExposureHandle_{};
    Material::CBFieldHandle sunShapeParamsHandle_{};
    Material::CBFieldHandle wakeParamsHandle_{};
    Material::CBFieldHandle wakeParams2Handle_{};
    Material::CBFieldHandle wakeParams3Handle_{};
    Material::CBFieldHandle wakeParams4Handle_{};
    Material::CBFieldHandle wakeParams5Handle_{};
    Material::CBFieldHandle bodyShadowParamsHandle_{};
    Material::CBFieldHandle lampParamsHandle_{};
    Material::CBFieldHandle skyParamsHandle_{};
    Material::CBFieldHandle deepScatterColorHandle_{};
    Material::CBFieldHandle sssColorHandle_{};
    Material::CBFieldHandle diffuseColorHandle_{};
    Material::CBFieldHandle absorptionGradientParamsHandle_{};
    Material::CBFieldHandle absorptionColorsHandle_{};
    Material::CBFieldHandle worldToWindHandle_{};
    Material::CBFieldHandle windParams0Handle_{};
    Material::CBFieldHandle windParams1Handle_{};
    Material::CBFieldHandle foamTrailParams0Handle_{};
    Material::CBFieldHandle foamTrailParams1Handle_{};
    Material::CBFieldHandle foamParams2Handle_{};
    Material::CBFieldHandle foamTintHandle_{};
    Material::CBFieldHandle depthTextureSizeHandle_{};
    Material::CBFieldHandle depthParamsHandle_{};
};

namespace
{
// Architecture plan R6.4c: what the surface records with comes from the render half's frame (RenderScene::FrameData:
// the sun and the glint taken at Sync, the camera and the sky at PrepareViews), read only while it records -- the
// render-role check Scene::RenderSun / RenderCamera / FrameData made before. Null before a frame publishes them.
const DirectionalLight* FrameSun(const SceneFrameData* frame)
{
    TC_CHECK_RENDER("OceanRenderable: the frame's sun");
    return frame ? frame->dirLight : nullptr;
}

const Camera* FrameCamera(const SceneFrameData* frame)
{
    TC_CHECK_RENDER("OceanRenderable: the frame's camera");
    return frame ? frame->camera : nullptr;
}

Skybox* FrameSky(const SceneFrameData* frame)
{
    return frame ? frame->skybox : nullptr; // as Scene::GetSkybox: unchecked
}
} // namespace

OceanRenderable::OceanRenderable(Camera* camera, const SceneFrameData* frame, OceanSimulation* simulation)
    : RenderableObject("PosLevelUV", L"shaders/ocean_surface.hlsl")
    , camera_(camera)
    , frame_(frame)
    , simulation_(simulation)
{
    static std::atomic<std::uint64_t> s_lastSerial{ 0 }; // a level load builds on workers
    serial_ = s_lastSerial.fetch_add(1, std::memory_order_relaxed) + 1;
    const FoamParams defaultFoam = FoamParams::GetDefault();
    foamTrailTextureSize0_ = defaultFoam.trailTextureSize;
    foamTrailTextureSize1_ = defaultFoam.trailTextureSize;
    foamTrailDirection0_ = Math::float2(1.0f, 0.0f);
    foamTrailDirection1_ = Math::float2(1.0f, 0.0f);
    foamTrailBlendValue_ = 0.0f;
    foamTrailBlendStartTime_ = 0.0f;
    foamTrailBlendDuration_ = 0.0f;
    foamTrailBlendActive_ = false;
    foamTrailHasHistory_ = false;
    SetRenderLayerMask(RenderLayerMask(RenderLayer::Transparent));
    // Under the wind freeze the clock starts where Tick will pin it. Scene::FinalizeLevelLoad syncs a new ocean for the
    // render before its first Tick: from 0, the wet sand's history (OceanWetness) and the surf sim read the jump to the
    // frozen time as that many seconds passed -- after open_level the beach under --wind-freeze=12 lay wet where the
    // first load's was dry, 10 % of the frame (review of wave 4, item 1). The game half's twins (G5): a level loads there.
    if (vfx::g_windFreeze_game)
    {
        elapsedTime_ = renderElapsedTime_ = vfx::g_windFrozenTime_game;
    }
}

void OceanRenderable::Init(Renderer* renderer,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    if (!GetUniformBinder())
    {
        SetUniformBinder(std::make_unique<OceanUniformBinder>(*this));
    }

    RenderableObject::Init(renderer, uploadCmdList, uploadKeepAlive);

    // surf sim injection: the object always exists, its GPU resources are lazy (EnsureSimulationResources).
    if (!surfSim_)
    {
        surfSim_ = std::make_unique<OceanSurfSim>();
    }
    if (!wake_)
    {
        wake_ = std::make_unique<OceanWake>(); // its GPU resources come with the first boat (EnsureSimulationResources)
    }
    if (!wetness_)
    {
        wetness_ = std::make_unique<OceanWetness>();
    }

    BuildMesh(renderer, uploadCmdList, uploadKeepAlive);
    if (simulation_)
    {
        simulation_->Initialize(renderer, uploadCmdList, uploadKeepAlive);
        lengthScales_ = simulation_->GetLengthScales();
        invLengthScales_ = simulation_->GetInvLengthScales();
    }
    clipMapHasHistory_ = false;
    UpdateClipLevels();

    auto loadTexture = [&](Texture2D& tex, const wchar_t* path, Texture2D::Usage usage)
    {
        Texture2D::CreateDesc desc{};
        desc.path = path;
        desc.usage = usage;
        tex.SetMemTag(MemTag::Ocean);
        tex.CreateFromFile(renderer, uploadCmdList, desc, uploadKeepAlive);
    };

    // ONE load, bound to two shader slots. `DistantRoughnessMap` (t5) and `FoamDetailMap` (t6) are
    // separate inputs to ocean_surface.hlsl, but both are currently authored from wind_gusts.png
    // with the same usage -- so this used to create two identical GPU textures, which is what the
    // canonical registry's per-name leak counter was reporting as "grew to 2". It was telling the
    // truth. Give the two slots different assets and this becomes two loads again; until then, one.
    loadTexture(gustNoiseTexture_, L"textures/ocean/wind_gusts.png", Texture2D::Usage::LinearData);
    loadTexture(foamAlbedoTexture_, L"textures/ocean/FoamAlbedo.png", Texture2D::Usage::AlbedoSRGB);
    loadTexture(foamUnderwaterTexture_, L"textures/ocean/UnderwaterFoam.png", Texture2D::Usage::AlbedoSRGB);
    loadTexture(foamTrailTexture_, L"textures/ocean/FoamTrail.png", Texture2D::Usage::LinearData);
    loadTexture(shoreFoamBreakupMaskTexture_, L"textures/ocean/ContactFoam.png", Texture2D::Usage::LinearData);
    loadTexture(shoreFoamAlbedoTexture_, L"textures/ocean/ShoreFoamAlbedo.png", Texture2D::Usage::AlbedoSRGB);
    loadTexture(wakeFoamDetailTexture_, L"textures/ocean/WakeFoam.png", Texture2D::Usage::LinearData);
    // Caustic atlases are linear data. The authored grid is independent of the image dimensions.
    causticsLoadedPath_ = GetRenderConfig().causticsTexture;
    causticsTextureReady_ = false;
    causticsTexture_ = std::make_unique<Texture2D>();
    if (!causticsLoadedPath_.empty())
    {
        Texture2D::CreateDesc desc{};
        desc.path = std::filesystem::path(std::u8string(causticsLoadedPath_.begin(), causticsLoadedPath_.end())).wstring();
        desc.usage = Texture2D::Usage::LinearData;
        causticsTexture_->SetMemTag(MemTag::Ocean);
        causticsTextureReady_ = causticsTexture_->CreateFromFile(
            renderer, uploadCmdList, desc, uploadKeepAlive);
    }

    UpdateFoamTrailState();
}

D3D12_CPU_DESCRIPTOR_HANDLE OceanRenderable::GetCausticsSrvCPU() const
{
    return GetCausticsAtlasLayout().x > 0.0f ? causticsTexture_->GetSRVCPU()
        : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

Math::float4 OceanRenderable::GetCausticsAtlasLayout() const
{
    const auto& cfg = GetRenderConfig();
    if (!causticsTextureReady_ || !causticsTexture_ || causticsLoadedPath_ != cfg.causticsTexture)
        return {};
    auto* resource = causticsTexture_->GetResource();
    if (!resource) return {};
    const auto resourceDesc = resource->GetDesc();
    if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resourceDesc.DepthOrArraySize != 1)
        return {};
    const UINT columns = static_cast<UINT>(std::clamp(cfg.causticsColumns, 1, 1024));
    const UINT rows = static_cast<UINT>(std::clamp(cfg.causticsRows, 1, 1024));
    const UINT width = causticsTexture_->GetWidth(), height = causticsTexture_->GetHeight();
    if (width < columns || height < rows || width % columns != 0 || height % rows != 0)
        return {};
    UINT fw = width / columns, fh = height / rows;
    UINT maxMip = 0;
    const UINT mipCount = resourceDesc.MipLevels;
    // A mip is usable only while every frame border still lies on an integer texel boundary.
    while (maxMip + 1 < mipCount && fw > 1 && fh > 1 && fw % 2 == 0 && fh % 2 == 0)
    {
        fw /= 2; fh /= 2; ++maxMip;
    }
    const int capacity = static_cast<int>(columns * rows);
    const int count = cfg.causticsFrameCount <= 0 ? capacity : std::clamp(cfg.causticsFrameCount, 1, capacity);
    return Math::float4(float(columns), float(rows), float(count), float(maxMip));
}

Math::float4 OceanRenderable::GetCausticsFrameSize() const
{
    const auto layout = GetCausticsAtlasLayout();
    if (layout.x <= 0.0f) return {};
    const float width = causticsTexture_->GetWidth() / layout.x;
    const float height = causticsTexture_->GetHeight() / layout.y;
    return Math::float4(width, height, 1.0f / width, 1.0f / height);
}

void OceanRenderable::Tick(float deltaTime)
{
    elapsedTime_ += deltaTime;
    // W8: the debug wind freeze is a freeze of the SHARED clock, and this is the clock — the wind
    // derives its time from elapsedTime_ precisely so waves and sway stay phase-coherent. Holding one
    // and not the other would desync them, and would leave the water animating under an otherwise
    // frozen frame (measured: the ocean alone put the run-to-run noise at 15.5 % of pixels, as large
    // as the wind signal being measured). PINNED to the same number rather than merely paused, so a
    // frozen frame is reproducible across runs instead of holding wherever wall-clock left it.
    if (vfx::g_windFreeze_game) { elapsedTime_ = vfx::g_windFrozenTime_game; } // the game half's twins (G5)
}

void OceanRenderable::SyncSceneState(SceneObjectSyncReason reason)
{
    RenderableObject::SyncSceneState(reason);
    renderElapsedTime_ = elapsedTime_;
    if (camera_)
    {
        const auto pos = camera_->GetPosition();
        viewerXZ_ = Math::float2(pos.x, pos.z);
        viewerHeight_ = pos.y;
    }
    // surf sim injection: the window follow is decided HERE, before the render graph, so the
    // barrier declarations (PrepareCompute) and the recording agree on this frame's re-anchor.
    if (SurfSimActive())
    {
        surfSim_->TickWindow(viewerXZ_);
    }
    if (WakeEnabled() && wake_->IsReady())
    {
        wake_->TickWindow(viewerXZ_, std::clamp(GetRenderConfig().wakeTexel, 0.25f, 2.0f));
    }
    if (wetness_ && wetness_->IsReady())
    {
        wetness_->TickWindow(viewerXZ_);
    }
    UpdateClipLevels();
}

void OceanRenderable::RecordCompute(Renderer* renderer, ID3D12GraphicsCommandList* cl)
{
    CPU_SCOPE(ProfilerScopes::kOceanRender);
    if (!renderer || !cl)
    {
        return;
    }
    if (!simulation_)
    {
        return;
    }
    simulation_->Update(renderer, cl, renderElapsedTime_);
    lengthScales_ = simulation_->GetLengthScales();
    invLengthScales_ = simulation_->GetInvLengthScales();
    UpdateFoamTrailState();
}

bool OceanRenderable::PrepareCompute(RenderGraphPassContext& ctx)
{
    if (!simulation_) { return false; }
    simulation_->PrepareUpdate(ctx);
    return true;
}

// surf sim injection (pass-flow S3 pilot): the surf sim is its OWN render-graph pass now,
// authored with AddPass2 — this is its builder, gated on the same activity condition for both
// the declarations and the record (one gate, not two). S1: it also assembles the shore-depth
// window (the sim's wave speed is the shallow-water celerity read from that map).
std::function<void(RenderGraphPassContext)> OceanRenderable::BuildSurfSimPass(
    RenderGraphPassContext& ctx)
{
    if (!SurfSimActive() || !surfSim_->IsReady() || !simulation_)
    {
        return {};
    }
    // S2: both shore maps are read UNDECLARED at their post-build resting states, so the sim
    // must not run on a frame that (re)builds them — our pass sits BEFORE Main_TerrainDepth in
    // the graph and would read the SDF mid-flood / the depth map mid-raster.
    if (simulation_->ShouldBuildShoreSdf() || simulation_->ShouldRenderShoreDepth())
    {
        return {};
    }
    OceanSurfSim::ShoreDepthWindow shore;
    shore.center = simulation_->GetShoreViewCenter();
    const float halfExtent = std::max(simulation_->GetShoreDepthHalfExtent(), 1.0f);
    shore.invExtent = 0.5f / halfExtent;
    const Math::float2 range = simulation_->GetShoreDepthRange();
    shore.zNear = range.x;
    shore.zFar = range.y;
    shore.camHeight = simulation_->GetShoreViewHeight();
    shore.srv = simulation_->GetShoreDepthSrv();
    shore.resource = simulation_->GetShoreDepthResource();
    shore.sdfCenter = simulation_->GetShoreSdfCenter();
    const float sdfHalf = std::max(simulation_->GetShoreSdfHalfExtent(), 1.0f);
    shore.sdfInvExtent = 0.5f / sdfHalf;
    shore.sdfSrv = simulation_->GetShoreSdfSrv();

    shore.breakupSrv = shoreFoamBreakupMaskTexture_.GetSRVCPU();

    OceanSurfSim::Tuning tuning;
    const OceanRenderConfig& render = GetRenderConfig();
    tuning.spawnDistance = std::clamp(render.surfSimSpawnDistance, 5.0f, 200.0f);
    tuning.segmentLength = std::clamp(render.surfSimSegmentLength, 4.0f, 120.0f);
    tuning.amplitude = std::clamp(render.surfSimWaveAmplitude, 0.0f, 2.0f);
    tuning.interval = std::clamp(render.surfSimSpawnInterval, 0.25f, 30.0f);
    tuning.windCoupling = std::clamp(render.surfSimWindCoupling, 0.0f, 1.0f);
    tuning.depositStrength = std::clamp(render.surfSimDepositStrength, 0.0f, 5.0f);
    tuning.breakerGamma = std::clamp(render.surfSimBreakerGamma, 0.4f, 1.2f);
    // The knob is authored as a TIME (seconds a full stamp takes to dissolve); the kernel
    // integrates a linear rate.
    tuning.foamFadeRate = 1.0f / std::clamp(render.surfSimFoamFadeTime, 0.2f, 30.0f);
    tuning.frontBreakup = std::clamp(render.surfSimFrontBreakup, 0.0f, 1.0f);
    tuning.runInland = std::clamp(render.surfSimRunInland, 0.0f, 20.0f);
    tuning.minSpawnDepth = std::clamp(render.surfSimMinSpawnDepth, 0.0f, 10.0f);
    tuning.waveSigma = std::clamp(render.surfSimWaveSigma, 1.5f, 12.0f);
    tuning.spawnDuration = std::clamp(render.surfSimSpawnDuration, 0.3f, 3.0f);
    tuning.celerityFloor = std::clamp(render.surfSimCelerityFloor, 0.1f, 1.0f);
    tuning.breakOnset = std::clamp(render.surfSimBreakOnset, 0.1f, 0.9f);
    tuning.waveDamping = std::clamp(render.surfSimWaveDamping, 0.0f, 0.4f);
    // The shared contact-foam wind remap (see ShoreFoamWindAmount in the breakup include).
    const Math::float4 wind = GetShoreFoamWindParams();
    tuning.windAmount = std::clamp(
        (std::clamp(wind.x, 0.0f, 1.0f) - std::clamp(wind.y, 0.0f, 1.0f)) /
            std::max(wind.z - std::clamp(wind.y, 0.0f, 1.0f), 1e-3f),
        0.0f, 1.0f);

    return surfSim_->BuildPass(ctx, renderElapsedTime_, shore, tuning);
}

std::function<void(RenderGraphPassContext)> OceanRenderable::BuildWetnessPass(
    RenderGraphPassContext& ctx)
{
    if (!wetness_ || !wetness_->IsReady())
    {
        return {};
    }
    const OceanRenderConfig& render = GetRenderConfig();
    return wetness_->BuildUpdatePass(
        ctx,
        renderElapsedTime_,
        std::max(render.shoreWetnessWetTime, 0.05f),
        std::max(render.shoreWetnessDryTime, 0.05f));
}

void OceanRenderable::PrepareRender(RenderGraphPassContext& ctx)
{
    if (!simulation_) { return; }
    const D3D12_RESOURCE_STATES srvState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    // Guarded exactly as RecordGraphics guards them. Registering a resource the body will not
    // transition advances the compile past a barrier nobody emits, which is fatal under compiled
    // barriers; the previous-displacement pair was already asymmetric (registered unconditionally,
    // transitioned only when non-null).
    if (ID3D12Resource* displacement = simulation_->GetDisplacementResource())
    {
        ctx.Use(displacement, srvState);
    }
    if (ID3D12Resource* prevDisplacement = simulation_->GetPreviousDisplacementResource())
    {
        ctx.Use(prevDisplacement, srvState);
    }
    // ASYNC COMPUTE: the foam map is bound into this draw (RecordGraphics pushes its SRV) and was
    // read UNDECLARED, which worked only because the sim parked it in NON_PIXEL|PIXEL for us. The
    // sim now leaves it NON_PIXEL so it can run on the compute queue, so the pixel read has to
    // acquire the bit here — on the graphics queue, where adding PIXEL is legal.
    if (ID3D12Resource* foam = simulation_->GetFoamResource())
    {
        ctx.Use(foam, srvState);
    }
    if (wetness_ && wetness_->IsReady())
    {
        ctx.Use(wetness_->GetCurrentStampResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}

bool OceanRenderable::RecordGraphics(Renderer* renderer, ID3D12GraphicsCommandList* cl, RenderContext& ctx, const Camera& camera, uint8_t* cbData)
{
    if (!renderer || !simulation_)
    {
        return false;
    }

    const auto& deferred = renderer->GetDeferredForFrame();
    Skybox* sky = FrameSky(frame_);

    // The stand-in for any slot this draw does not fill. It must be a resource that is SHADER-
    // READABLE while the transparent pass runs, and `scene` is NOT: compose writes it as a UAV, so
    // GPU-based validation flags every fallback-filled slot as a read in the wrong layout
    // (id=1358). `sceneOpaque` is the copy this very shader samples for refraction, so it is
    // readable here by construction.
    auto fallbackSrv = deferred.sceneOpaqueSRV.ptr != 0 ? deferred.sceneOpaqueSRV : deferred.sceneSRV;

    // The table by the slot names both surfaces declare (shaders/shared/ocean_slots.h, architecture plan R5.3): the
    // surf-sim surface reads all OCEAN_SURF_SIM_SRV_COUNT, the run-up one the first OCEAN_RUNUP_SRV_COUNT. Each slot is
    // set once below; an empty one is a slot this list forgot (asserted before the table is staged).
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, OCEAN_SURF_SIM_SRV_COUNT> srvs{};
    auto setSrv = [&](std::size_t slot, D3D12_CPU_DESCRIPTOR_HANDLE srv)
    {
        assert(slot < srvs.size() && srvs[slot].ptr == 0 && "an ocean SRV slot set twice or past the table");
        srvs[slot] = srv;
    };
    auto setTexture = [&](std::size_t slot, Texture2D& tex)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE srv = tex.GetSRVCPU();
        if (srv.ptr == 0)
        {
            srv = fallbackSrv;
        }
        setSrv(slot, srv);
    };

    D3D12_CPU_DESCRIPTOR_HANDLE displacementSrv = simulation_->GetDisplacementSRV();
    if (displacementSrv.ptr == 0)
    {
        displacementSrv = fallbackSrv;
    }
    setSrv(OCEAN_T_DISPLACEMENT, displacementSrv);

    D3D12_CPU_DESCRIPTOR_HANDLE prevDisplacementSrv = {};
    if (simulation_->HasPreviousDisplacement())
    {
        prevDisplacementSrv = simulation_->GetPreviousDisplacementSRV();
    }
    if (prevDisplacementSrv.ptr == 0)
    {
        prevDisplacementSrv = displacementSrv;
    }
    setSrv(OCEAN_T_PREV_DISPLACEMENT, prevDisplacementSrv);

    D3D12_CPU_DESCRIPTOR_HANDLE foamSrv = simulation_->GetFoamTurbulenceSRV();
    if (foamSrv.ptr == 0)
    {
        foamSrv = fallbackSrv;
    }
    setSrv(OCEAN_T_FOAM_TURBULENCE, foamSrv);

    D3D12_CPU_DESCRIPTOR_HANDLE sceneSrv = deferred.sceneOpaqueSRV.ptr != 0 ? deferred.sceneOpaqueSRV : fallbackSrv;
    setSrv(OCEAN_T_SCENE_COLOR, sceneSrv.ptr != 0 ? sceneSrv : fallbackSrv);

    D3D12_CPU_DESCRIPTOR_HANDLE skySrv{};
    if (sky && sky->GetTex())
    {
        skySrv = sky->EnvironmentSrv();
    }
    if (skySrv.ptr == 0)
    {
        skySrv = fallbackSrv;
    }
    setSrv(OCEAN_T_SKYBOX, skySrv);

    // t5 DistantRoughnessMap and t6 FoamDetailMap — the same asset today, so the same texture is
    // bound twice rather than loaded twice. The table shape is unchanged.
    setTexture(OCEAN_T_DISTANT_ROUGHNESS, gustNoiseTexture_);
    setTexture(OCEAN_T_FOAM_DETAIL, gustNoiseTexture_);
    setTexture(OCEAN_T_FOAM_ALBEDO, foamAlbedoTexture_);
    setTexture(OCEAN_T_FOAM_UNDERWATER, foamUnderwaterTexture_);
    setTexture(OCEAN_T_FOAM_TRAIL, foamTrailTexture_);
    setTexture(OCEAN_T_SHORE_FOAM_MASK, shoreFoamBreakupMaskTexture_);
    setTexture(OCEAN_T_SHORE_FOAM_ALBEDO, shoreFoamAlbedoTexture_);

    D3D12_CPU_DESCRIPTOR_HANDLE depthSrv = deferred.depthCopySRV.ptr != 0 ? deferred.depthCopySRV : deferred.depthSRV;
    if (depthSrv.ptr == 0)
    {
        depthSrv = fallbackSrv;
    }
    setSrv(OCEAN_T_SCENE_DEPTH, depthSrv);

    D3D12_CPU_DESCRIPTOR_HANDLE shoreDepthSrv = fallbackSrv;
    if (simulation_ && simulation_->GetShoreDepthSrv().ptr != 0)
    {
        shoreDepthSrv = simulation_->GetShoreDepthSrv();
    }
    else if (depthSrv.ptr != 0)
    {
        shoreDepthSrv = depthSrv;
    }
    setSrv(OCEAN_T_SHORE_DEPTH, shoreDepthSrv.ptr != 0 ? shoreDepthSrv : fallbackSrv);

    // Shore SDF. Falls back to the near depth map only so the slot is never null; the shader's
    // own bounds check keeps a wrong reading out of the result.
    D3D12_CPU_DESCRIPTOR_HANDLE shoreSdfSrv = shoreDepthSrv;
    if (simulation_ && simulation_->GetShoreSdfSrv().ptr != 0)
    {
        shoreSdfSrv = simulation_->GetShoreSdfSrv();
    }
    setSrv(OCEAN_T_SHORE_SDF, shoreSdfSrv.ptr != 0 ? shoreSdfSrv : fallbackSrv);

    // t15 RETIRED (ocean G-buffer plan S4): the reflection is traced after this draw and composited by
    // Main_WaterReflection. The table is positional, so the slot keeps a readable stand-in.
    setSrv(OCEAN_T_RETIRED_15, fallbackSrv);

    // surf sim injection: t16 height + t17 foam. Fall back so the slots are never garbage; the
    // shader only samples them when surfSimParams.w says a debug view is active (S4 adds the
    // foam consumption).
    D3D12_CPU_DESCRIPTOR_HANDLE surfWaveSrv = fallbackSrv;
    D3D12_CPU_DESCRIPTOR_HANDLE surfFoamSrv = fallbackSrv;
    if (surfSim_ && surfSim_->IsReady() && surfSim_->HasSimulated())
    {
        if (surfSim_->GetWaveSrv().ptr != 0) { surfWaveSrv = surfSim_->GetWaveSrv(); }
        if (surfSim_->GetSurfFoamSrv().ptr != 0) { surfFoamSrv = surfSim_->GetSurfFoamSrv(); }
    }
    setSrv(OCEAN_T_SURF_SIM_WAVE, surfWaveSrv);
    setSrv(OCEAN_T_SURF_SIM_FOAM, surfFoamSrv);

    // P5 (t18/t19): the shared environment. Fall back to the display cube so the table is never
    // half-populated; the shader gates on skyParams.y, which is 0 without derivatives.
    D3D12_CPU_DESCRIPTOR_HANDLE specSrv = skySrv;
    D3D12_CPU_DESCRIPTOR_HANDLE irrSrv = skySrv;
    if (sky && sky->HasIbl())
    {
        if (sky->SpecularSrv().ptr != 0) { specSrv = sky->SpecularSrv(); }
        if (sky->IrradianceSrv().ptr != 0) { irrSrv = sky->IrradianceSrv(); }
    }
    setSrv(OCEAN_T_SKY_SPECULAR, specSrv);
    setSrv(OCEAN_T_SKY_IRRADIANCE, irrSrv);
    // t20: the volumetric fog's integrated volume (plan A5). Bound every frame -- Main_Transparent
    // declares it PIXEL-readable every frame -- and gated in the shader by fogVolumeParams.x.
    setSrv(OCEAN_T_FOG_VOLUME, deferred.fogIntegratedSRV.ptr != 0 ? deferred.fogIntegratedSRV : fallbackSrv);
    // t21: plan C3, the cloud shadow map (Main_Transparent declares it PIXEL-readable on the frames
    // it exists; SceneRenderer hands the SRV over with the projection), gated by cloudShadowParams.x.
    setSrv(OCEAN_T_CLOUD_SHADOW, cloudShadowSrv_.ptr != 0 ? cloudShadowSrv_ : fallbackSrv);
    // t22-t25: the sun's shadow (OceanSunShadow), the transports Pass_Transparent publishes before this draw and
    // glass reads the same way (GlassPassSrvs): the sun atlas (EVSM moments under S16), the VSM page table and pool,
    // the SDSM partitions. A buffer slot falls back to the inert dummy BUFFER, never a texture; the shader reads the
    // page table and pool only under vsmParams.x and the partitions only under csmSdsmParams.x.
    const render::DirectPassInputs& direct = renderer->DirectInputs(); // R4.4
    const D3D12_CPU_DESCRIPTOR_HANDLE sunAtlasSrv =
        direct.sdsmMoments.ptr != 0 ? direct.sdsmMoments : deferred.shadowSRV;
    setSrv(OCEAN_T_SHADOW_ATLAS, sunAtlasSrv.ptr != 0 ? sunAtlasSrv : fallbackSrv);
    setSrv(OCEAN_T_VSM_PAGE_TABLE, direct.vsmPageTable.ptr != 0 ? direct.vsmPageTable : renderer->VsmDummyBufferSrv());
    setSrv(OCEAN_T_VSM_POOL, direct.vsmPool.ptr != 0 ? direct.vsmPool : fallbackSrv);
    setSrv(OCEAN_T_SDSM_PARTITIONS, direct.sdsmPartitions.ptr != 0 ? direct.sdsmPartitions : renderer->VsmDummyBufferSrv());
    // t26: the boat wake's field (ocean/OceanWake), left pixel-readable by Main_OceanWake on the frames it runs; read only
    // under wakeParams.z, which is 0 on every other frame -- the fallback keeps the slot readable then.
    const bool wakeRead = GetWakeParams().z > 0.0f;
    setSrv(OCEAN_T_WAKE, wakeRead && wake_->GetSrv().ptr != 0 ? wake_->GetSrv() : fallbackSrv);
    // t27: its foam, this frame's of the two (the same frames, the same gate).
    setSrv(OCEAN_T_WAKE_FOAM, wakeRead && wake_->GetFoamSrv().ptr != 0 ? wake_->GetFoamSrv() : fallbackSrv);
    // t28: the water masks' columns -- the plan, for ocean.waterMask:3 (read only under WaterMaskCB's hull count); before the
    // first mask the inert dummy BUFFER.
    setSrv(OCEAN_T_WATER_MASK_COLUMNS, waterMaskSrv_.ptr != 0 ? waterMaskSrv_ : renderer->VsmDummyBufferSrv());
    // t29: the boat wake's foam detail (the lace it thins into, the churned white water's relief): a file texture.
    setTexture(OCEAN_T_WAKE_FOAM_DETAIL, wakeFoamDetailTexture_);
    // t30: the lids' two nearest crossings a pixel (Main_WaterMask, left pixel-readable there and declared so by
    // Main_Transparent); read only under WaterMaskCB's w bit 1, which is set only on a frame that drew them.
    setSrv(OCEAN_T_WATER_MASK_CROSSINGS, (waterMaskLidFlags_ & 2u) != 0u && waterMaskCrossingsSrv_.ptr != 0 ? waterMaskCrossingsSrv_ : fallbackSrv);
    // t31-t34 (L7): the lamps' buffers and the light grid that walks them, as Pass_Transparent published them (the frame's
    // grid, or the one-cell grid). All four or none: lampParams.x says whether the surface walks them, and the slots keep the
    // inert dummy BUFFER otherwise. The lamps' buffers live in an upload heap; the grid's read is Main_Transparent's.
    lampsBound_ = ocean::g_lamps && direct.pointLights.ptr != 0 && direct.spotLights.ptr != 0 &&
                  direct.lightGridHeaders.ptr != 0 && direct.lightGridList.ptr != 0;
    setSrv(OCEAN_T_POINT_LIGHTS, lampsBound_ ? direct.pointLights : renderer->VsmDummyBufferSrv());
    setSrv(OCEAN_T_SPOT_LIGHTS, lampsBound_ ? direct.spotLights : renderer->VsmDummyBufferSrv());
    setSrv(OCEAN_T_LIGHT_GRID_HEADERS, lampsBound_ ? direct.lightGridHeaders : renderer->VsmDummyBufferSrv());
    setSrv(OCEAN_T_LIGHT_GRID_LIST, lampsBound_ ? direct.lightGridList : renderer->VsmDummyBufferSrv());
    // t35-t37 (L7, the second half): the lamps' shadows, glass's three (GlassPassSrvs) -- the spot and point atlases, left
    // shader-readable by the light passes, and the cache pool at its rest (Main_Transparent declares it), the spot atlas
    // standing in without a pool. Without an atlas the water's lamps go unshadowed this frame (lampParams.y 0) and the
    // slots keep the displacement map, an array readable in this pass as these are.
    lampShadowsBound_ = lampsBound_ && ocean::g_lampShadows && deferred.spotShadowSRV.ptr != 0 && deferred.pointShadowSRV.ptr != 0;
    setSrv(OCEAN_T_SPOT_SHADOW, lampShadowsBound_ ? deferred.spotShadowSRV : displacementSrv);
    setSrv(OCEAN_T_POINT_SHADOW, lampShadowsBound_ ? deferred.pointShadowSRV : displacementSrv);
    setSrv(OCEAN_T_LOCAL_SHADOW_POOL,
           !lampShadowsBound_ ? displacementSrv
                              : (direct.localShadowPool.ptr != 0 ? direct.localShadowPool : deferred.spotShadowSRV));

    assert(std::all_of(srvs.begin(), srvs.end(), [](const D3D12_CPU_DESCRIPTOR_HANDLE& h) { return h.ptr != 0; }));
    auto tbl = renderer->StageSrvUavTable(srvs, srvs.size());
    ctx.srvTable[0] = tbl.gpu;

    // b2: the hulls the surface is not drawn inside (ocean/WaterMask.h; shaders/ocean_surface_surf_sim.hlsli WaterMaskCB):
    // whether this frame's lids are in t30 and whether the camera stands inside a basin (w), and, for ocean.waterMask:3's
    // plan, per hull the world-to-model rows (the model's x y z = dot(row.xyz, world) + row.w), its grid (origin x z,
    // 1 / cell, its first cell in t28) and its span (the mesh's lowest and highest y, nx, nz). Bound every frame, 0 hulls
    // without one.
    {
        struct WaterMaskCB
        {
            // shaders/shared/ocean_water_mask.h (architecture plan R5.3): the fields, once for HLSL and C++.
            using float4 = shader_shared::float4;
            using uint4 = shader_shared::uint4;
            OCEAN_WATER_MASK_FIELDS(ocean::kWaterMaskMaxHulls)
        };
        static_assert(sizeof(WaterMaskCB) == 16 + ocean::kWaterMaskMaxHulls * 7 * 16, "WaterMaskCB must match the HLSL cbuffer");
        auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(WaterMaskCB), render::kConstantBufferAlignment);
        WaterMaskCB& m = *reinterpret_cast<WaterMaskCB*>(cb.cpu);
        std::memset(&m, 0, sizeof(m.waterMaskCount));
        // This frame's hulls as EnsureWaterMaskColumns packed them (ocean::g_waterMaskFrame, the particles read the same).
        const ocean::WaterMaskFrame& frame = ocean::g_waterMaskFrame;
        const std::uint32_t hulls = ocean::g_waterMask != 0 && waterMaskSrv_.ptr != 0 ? frame.hulls : 0u;
        std::memcpy(m.waterMaskHull, frame.rows, sizeof(float) * 4u * 5u * hulls);
        m.waterMaskCount[0] = hulls;
        m.waterMaskCount[1] = static_cast<std::uint32_t>(ocean::g_waterMask); // 2 = paint instead of discard
        m.waterMaskCount[3] = ocean::g_waterMask != 0 ? waterMaskLidFlags_ : 0u;
        // Where each boat's bow wave breakers come in this frame (OceanWake::BowGates).
        const OceanRenderConfig& wakeRender = GetRenderConfig();
        m.waterMaskCount[2] = WakeEnabled() && wake_->IsReady() && wakeRender.wakeBowFoam > 0.0f
            ? wake_->BowGates(m.wakeBowGate, ocean::kWaterMaskMaxHulls, std::clamp(wakeRender.wakeBowFadeIn, 0.0f, 2.0f)) : 0u;
        ctx.cbv[2] = cb.gpu;
    }

    if (wetness_ && wetness_->IsReady())
    {
        ctx.uavTable[0] = renderer->StageSrvUavTable({ wetness_->GetCurrentStampUav() }).gpu;
    }

    const auto samplers = std::array{
        *SamplerManager::LinearWrap(),
        *SamplerManager::LinearClamp(),
        *SamplerManager::PointClamp(),
        *SamplerManager::AnisoWrap(render::g_textureAnisotropy), // textures.anisotropy
        *SamplerManager::ComparisonLinearClamp() }; // s4: the sun's shadow, glass's s1
    ctx.samplerTable[0] = renderer->GetSamplerManager()->GetTable(renderer, samplers);

    const D3D12_RESOURCE_STATES srvState =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (ID3D12Resource* displacement = simulation_->GetDisplacementResource())
    {
        renderer->Transition(cl, displacement, srvState);
    }
    if (auto* prevDisplacement = simulation_->GetPreviousDisplacementResource())
    {
        renderer->Transition(cl, prevDisplacement, srvState);
    }
    // Mirrors the declaration PrepareRender now makes for the foam map. A declared transition that
    // the body never emits advances the compile past a barrier nobody wrote — the exact failure the
    // guards in this file warn about, and the reason the pair has to move together.
    if (ID3D12Resource* foam = simulation_->GetFoamResource())
    {
        renderer->Transition(cl, foam, srvState);
    }

    RenderableObject::RecordGraphics(renderer, cl, ctx, camera, cbData);
    return true;
}

void OceanRenderable::Render(Renderer* renderer, ID3D12GraphicsCommandList* cl,
    const Camera& camera, D3D12_GPU_VIRTUAL_ADDRESS viewCB)
{
    // The whole point of this override: the transparent batch is ~88% this one draw, so it gets
    // a name in every trace. It wraps Render and NOT RecordGraphics because RecordGraphics is
    // binds only — the draw itself is issued by Render's DrawGeometry, and scoping the binds
    // measured 1 us of the ~300 that actually matter.
    GPU_SCOPE(cl, ProfilerScopes::kOceanSurface);
    RenderableObject::Render(renderer, cl, camera, viewCB);
}

void OceanRenderable::ConfigureGraphicsPipeline(Renderer* renderer, Material::GraphicsDesc& desc) const
{
    RenderableObject::ConfigureGraphicsPipeline(renderer, desc);

    // Plan S1/S4 (docs/ocean_gbuffer_ssr_unification_plan.md): the water's G-buffer layer at RT2..RT5,
    // the order Renderer::BindWaterTargets binds. objectID goes LAST so the slots are the same in both
    // builds and the PS (which never writes it) needs no editor variant.
#if WITH_EDITOR
    desc.numRT = 7;
#else
    desc.numRT = 6;
#endif
    if (renderer)
    {
        desc.rtvFormats[0] = renderer->GetSceneColorFormat();
        desc.rtvFormats[1] = renderer->GetGBufferVelocityFormat();
        desc.rtvFormats[2] = renderer->GetGBuffer0Format();
        desc.rtvFormats[3] = renderer->GetGBuffer1Format();
        desc.rtvFormats[4] = renderer->GetGBuffer2Format();
        desc.rtvFormats[5] = renderer->GetGBufferAuxFormat();
#if WITH_EDITOR
        desc.rtvFormats[6] = renderer->GetObjectIdFormat();
#endif
        desc.dsvFormat = renderer->GetDsvFormat();
    }
    if (ocean::g_shoreSinkCut)
    {
        desc.defines.emplace_back("OCEAN_SHORE_SINK", "1");
    }
    if (ocean::g_foamDebug)
    {
        desc.defines.emplace_back("OCEAN_FOAM_DEBUG", "1");
    }
    if (ocean::g_vsDepthProbe)
    {
        desc.defines.emplace_back("OCEAN_VS_DEPTH_PROBE", "1");
    }
    if (!ocean::g_shoreRunup)
    {
        desc.defines.emplace_back("OCEAN_SHORE_RUNUP", "0");
    }
    desc.depth.DepthEnable = TRUE;
    desc.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.raster.CullMode = D3D12_CULL_MODE_NONE;
    // RT6 is the editor object-ID target. Independent blending is required for its zero write
    // mask to apply; otherwise D3D12 replicates RT0's write mask to every bound target and the
    // ocean can overwrite per-pixel selection IDs.
    desc.blend.IndependentBlendEnable = TRUE;
    desc.blend.RenderTarget[1].BlendEnable = FALSE;
    desc.blend.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    // GB0: ALPHA only (roughness/metal); the opaque albedo under the water is left as it was.
    desc.blend.RenderTarget[2].BlendEnable = FALSE;
    desc.blend.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALPHA;
    // GB1 normal, GB2 the weighted sky (dead after compose, so the slot is free), GBAux.
    for (int rt = 3; rt <= 5; ++rt)
    {
        desc.blend.RenderTarget[rt].BlendEnable = FALSE;
        desc.blend.RenderTarget[rt].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
#if WITH_EDITOR
    desc.blend.RenderTarget[6].BlendEnable = FALSE;
    desc.blend.RenderTarget[6].RenderTargetWriteMask = 0;
#endif
}

void OceanRenderable::EnsureSimulationResources(Renderer* renderer, GpuIdlePoint& idle)
{
    const auto& desiredPath = GetRenderConfig().causticsTexture;
    if (desiredPath != causticsLoadedPath_)
    {
        // Edits are rare: use the established synchronous upload path before graph recording.
        // Both GPU queues must finish before the old atlas and its descriptor are released: the frame's GPU-idle point
        // (architecture plan R8.2d; was a wait of its own).
        idle.Ensure();
        causticsTextureReady_ = false;
        causticsLoadedPath_ = desiredPath;
        causticsTexture_.reset();
        if (!desiredPath.empty())
        {
            UploadBatch upload;
            if (upload.Begin(renderer))
            {
                auto texture = std::make_unique<Texture2D>();
                Texture2D::CreateDesc desc{};
                desc.path = std::filesystem::path(std::u8string(desiredPath.begin(), desiredPath.end())).wstring();
                desc.usage = Texture2D::Usage::LinearData;
                texture->SetMemTag(MemTag::Ocean);
                causticsTextureReady_ = texture->CreateFromFile(
                    renderer, upload.CommandList(), desc, upload.KeepAlive());
                upload.SubmitAndWait(renderer);
                idle.NoteIdle();
                causticsTexture_ = std::move(texture);
            }
            if (!causticsTextureReady_)
                LOG_ERROR(logging::LogCategory::Asset, "Failed to load ocean caustics atlas: {}", desiredPath);
        }
    }
    if (causticsTextureReady_ && GetCausticsAtlasLayout().x <= 0.0f)
    {
        LOG_WARNING_ONCE_PER_MESSAGE(logging::LogCategory::Asset,
            "Invalid caustics atlas {} ({}x{}): expected a single 2D image divisible into {} columns and {} rows",
            causticsLoadedPath_, causticsTexture_->GetWidth(), causticsTexture_->GetHeight(),
            GetRenderConfig().causticsColumns, GetRenderConfig().causticsRows);
    }
    if (simulation_)
    {
        simulation_->EnsureFrameResources(renderer);
    }
    // surf sim injection: lazy creation at the engine's sanctioned pre-graph point; OFF never
    // allocates.
    if (SurfSimActive())
    {
        surfSim_->EnsureResources(renderer);
    }
    // The wake: made with the first boat in the world, never on a level without one.
    if (WakeEnabled() && wakeHasHulls_ && !wake_->IsReady())
    {
        wake_->EnsureResources(renderer);
        wake_->TickWindow(viewerXZ_, std::clamp(GetRenderConfig().wakeTexel, 0.25f, 2.0f));
    }
    if (wetness_)
    {
        wetness_->EnsureResources(renderer);
        wetness_->TickWindow(viewerXZ_);
    }
    // The water masks' columns (made with the first marked hull, never on a level without one) and this frame's hulls.
    EnsureWaterMaskColumns(renderer);
}

void OceanRenderable::EnsureWaterMaskColumns(Renderer* renderer)
{
    ocean::WaterMaskFrame& frame = ocean::g_waterMaskFrame;
    frame.hulls = 0;
    if (waterMasks_.empty())
    {
        frame.columnsSrv = waterMaskSrv_.ptr;
        return;
    }
    if (!waterMaskColumns_)
    {
        ID3D12Device* device = renderer->GetDevice();
        // An upload buffer: written by the CPU once per field, read by the surface's pixel shader -- never in a state the
        // graph tracks (GENERIC_READ for its whole life), as the wake's footprints.
        D3D12_HEAP_PROPERTIES upload{};
        upload.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = static_cast<UINT64>(ocean::kWaterMaskMaxCells) * sizeof(Math::float4);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ThrowIfFailed(gpu::CreateCommittedResource(device, &upload, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, MemTag::Ocean, L"Ocean.WaterMaskColumns", IID_PPV_ARGS(&waterMaskColumns_)));
        void* mapped = nullptr;
        const D3D12_RANGE none{ 0, 0 };
        ThrowIfFailed(waterMaskColumns_->Map(0, &none, &mapped));
        waterMaskMapped_ = static_cast<Math::float4*>(mapped);
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = 1u;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ThrowIfFailed(gpu::CreateDescriptorHeap(device, &heapDesc, MemTag::Ocean, L"Ocean.WaterMaskHeap", IID_PPV_ARGS(&waterMaskHeap_)));
        waterMaskSrv_ = waterMaskHeap_->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Buffer.NumElements = ocean::kWaterMaskMaxCells;
        srvDesc.Buffer.StructureByteStride = sizeof(Math::float4);
        device->CreateShaderResourceView(waterMaskColumns_.Get(), &srvDesc, waterMaskSrv_);
        LOG_INFO(logging::LogCategory::Ocean, "water mask: room for {} float4 of the hulls' plans, one a cell ({:.1f} MB)",
                 ocean::kWaterMaskMaxCells, static_cast<double>(desc.Width) / (1024.0 * 1024.0));
    }
    for (const ocean::WaterMaskInstance& mask : waterMasks_)
    {
        if (!mask.field || waterMaskFirst_.count(mask.field.get()) != 0u) { continue; }
        const std::uint32_t cells = static_cast<std::uint32_t>(mask.field->columns.size());
        if (waterMaskUsed_ + cells > ocean::kWaterMaskMaxCells)
        {
            LOG_WARNING_ONCE(logging::LogCategory::Ocean, "water mask: no room for more hull shapes ({} of {} float4 used, this one needs {}) -- the rest keep no water out",
                             waterMaskUsed_, ocean::kWaterMaskMaxCells, cells);
            continue;
        }
        std::memcpy(waterMaskMapped_ + waterMaskUsed_, mask.field->columns.data(), cells * sizeof(Math::float4));
        waterMaskFirst_.emplace(mask.field.get(), waterMaskUsed_);
        waterMaskKeep_.push_back(mask.field);
        waterMaskUsed_ += cells;
    }

    // This frame's hulls, as every reader takes them (ocean::WaterMaskFrame): the surface's WaterMaskCB, the particles.
    frame.columnsSrv = waterMaskSrv_.ptr;
    for (const ocean::WaterMaskInstance& mask : waterMasks_)
    {
        if (frame.hulls >= ocean::kWaterMaskMaxHulls) { break; }
        const auto first = mask.field ? waterMaskFirst_.find(mask.field.get()) : waterMaskFirst_.end();
        if (first == waterMaskFirst_.end()) { continue; }
        const ocean::WaterMaskField& field = *mask.field;
        float (*rows)[4] = &frame.rows[frame.hulls * 5];
        const auto& inv = mask.worldToModel.m;
        for (int row = 0; row < 3; ++row)
        {
            rows[row][0] = inv.m[0][row];
            rows[row][1] = inv.m[1][row];
            rows[row][2] = inv.m[2][row];
            rows[row][3] = inv.m[3][row];
        }
        rows[3][0] = field.originX;
        rows[3][1] = field.originZ;
        rows[3][2] = 1.0f / field.cell;
        std::memcpy(&rows[3][3], &first->second, sizeof(float)); // asuint in the shaders
        rows[4][0] = field.minY;
        rows[4][1] = field.maxY;
        std::memcpy(&rows[4][2], &field.nx, sizeof(float));
        std::memcpy(&rows[4][3], &field.nz, sizeof(float));
        ++frame.hulls;
    }
    EnsureWaterMaskLids(renderer);
}

void OceanRenderable::EnsureWaterMaskLids(Renderer* renderer)
{
    if (waterMaskLidFailed_) { return; }
    ID3D12Device* device = renderer->GetDevice();
    if (!waterMaskLidVb_)
    {
        // Upload buffers, as the columns: written by the CPU once per field, read by the input assembler -- GENERIC_READ for
        // their whole life, no state the graph tracks.
        D3D12_HEAP_PROPERTIES upload{};
        upload.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_RANGE none{ 0, 0 };
        void* mapped = nullptr;
        desc.Width = static_cast<UINT64>(ocean::kWaterMaskLidMaxVertices) * sizeof(Math::float3);
        ThrowIfFailed(gpu::CreateCommittedResource(device, &upload, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, MemTag::Ocean, L"Ocean.WaterMaskLidVertices", IID_PPV_ARGS(&waterMaskLidVb_)));
        ThrowIfFailed(waterMaskLidVb_->Map(0, &none, &mapped));
        waterMaskLidVbMapped_ = static_cast<Math::float3*>(mapped);
        desc.Width = static_cast<UINT64>(ocean::kWaterMaskLidMaxIndices) * sizeof(std::uint32_t);
        ThrowIfFailed(gpu::CreateCommittedResource(device, &upload, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, MemTag::Ocean, L"Ocean.WaterMaskLidIndices", IID_PPV_ARGS(&waterMaskLidIb_)));
        ThrowIfFailed(waterMaskLidIb_->Map(0, &none, &mapped));
        waterMaskLidIbMapped_ = static_cast<std::uint32_t*>(mapped);

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = 2u;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ThrowIfFailed(gpu::CreateDescriptorHeap(device, &heapDesc, MemTag::Ocean, L"Ocean.WaterMaskCrossingsHeap", IID_PPV_ARGS(&waterMaskCrossingsHeap_)));
        waterMaskCrossingsUav_ = waterMaskCrossingsHeap_->GetCPUDescriptorHandleForHeapStart();
        waterMaskCrossingsSrv_ = waterMaskCrossingsUav_;
        waterMaskCrossingsSrv_.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // Both faces, no depth, no colour: the pixel shader's atomics are the whole output (water_mask_lid.hlsl).
        Material::GraphicsDesc gd{};
        gd.shaderFile = L"shaders/water_mask_lid.hlsl";
        gd.vsEntry = "VSMain";
        gd.psEntry = "PSMain";
        gd.inputLayoutKey = "PosOnly";
        gd.numRT = 0;
        gd.dsvFormat = DXGI_FORMAT_UNKNOWN;
        gd.topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.raster.CullMode = D3D12_CULL_MODE_NONE;
        gd.raster.FillMode = D3D12_FILL_MODE_SOLID;
        gd.raster.DepthClipEnable = TRUE; // with z = w / 2: only what is behind the eye
        gd.depth.DepthEnable = FALSE;
        gd.depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        gd.depth.StencilEnable = FALSE;
        for (int i = 0; i < 8; ++i) { gd.blend.RenderTarget[i].RenderTargetWriteMask = 0; }
        waterMaskLidMaterial_ = renderer->GetMaterialManager()->GetOrCreateGraphics(renderer, gd);
        if (!waterMaskLidMaterial_ || !waterMaskLidMaterial_->GetPipelineState())
        {
            LOG_ERROR(logging::LogCategory::Ocean, "water mask: water_mask_lid.hlsl built no PSO -- no water is kept out of any hull");
            waterMaskLidFailed_ = true;
            return;
        }
        LOG_INFO(logging::LogCategory::Ocean, "water mask: room for {} lid vertices and {} indices ({:.1f} MB)",
                 ocean::kWaterMaskLidMaxVertices, ocean::kWaterMaskLidMaxIndices,
                 static_cast<double>(ocean::kWaterMaskLidMaxVertices * sizeof(Math::float3) +
                                     ocean::kWaterMaskLidMaxIndices * sizeof(std::uint32_t)) / (1024.0 * 1024.0));
    }

    // Each field's lid once, when first met, into room no draw has read yet.
    for (const ocean::WaterMaskInstance& mask : waterMasks_)
    {
        if (!mask.field || mask.field->lidIndices.empty() || waterMaskLidFirst_.count(mask.field.get()) != 0u) { continue; }
        const ocean::WaterMaskField& field = *mask.field;
        const std::uint32_t vertices = static_cast<std::uint32_t>(field.lidVertices.size());
        const std::uint32_t indices = static_cast<std::uint32_t>(field.lidIndices.size());
        if (waterMaskLidVertexCount_ + vertices > ocean::kWaterMaskLidMaxVertices ||
            waterMaskLidIndexCount_ + indices > ocean::kWaterMaskLidMaxIndices)
        {
            LOG_WARNING_ONCE(logging::LogCategory::Ocean, "water mask: no room for more lids ({} of {} vertices, {} of {} indices used; this one needs {} / {}) -- the rest keep no water out",
                             waterMaskLidVertexCount_, ocean::kWaterMaskLidMaxVertices, waterMaskLidIndexCount_,
                             ocean::kWaterMaskLidMaxIndices, vertices, indices);
            continue;
        }
        std::memcpy(waterMaskLidVbMapped_ + waterMaskLidVertexCount_, field.lidVertices.data(), vertices * sizeof(Math::float3));
        std::memcpy(waterMaskLidIbMapped_ + waterMaskLidIndexCount_, field.lidIndices.data(), indices * sizeof(std::uint32_t));
        waterMaskLidFirst_.emplace(mask.field.get(), WaterMaskLidRange{ waterMaskLidVertexCount_, waterMaskLidIndexCount_, indices });
        waterMaskKeep_.push_back(mask.field);
        waterMaskLidVertexCount_ += vertices;
        waterMaskLidIndexCount_ += indices;
    }
    if (waterMaskLidFirst_.empty()) { return; }

    // The crossings, at the size the water draws at (Renderer::BindWaterTargets' viewport).
    const std::uint32_t width = renderer->GetRenderWidth();
    const std::uint32_t height = renderer->GetRenderHeight();
    if (waterMaskCrossings_.Get() && width == waterMaskCrossingsWidth_ && height == waterMaskCrossingsHeight_) { return; }
    if (width == 0u || height == 0u) { return; }
    if (waterMaskCrossings_.Get())
    {
        // R16.10: the frames in flight read the old one -- to render::deferred, not a GPU idle. Its views are rewritten
        // in place below: they live in a CPU heap and each frame stages its own copy (StageSrvUavTable).
        render::deferred::Retire(std::move(waterMaskCrossings_), "water mask crossings");
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.DepthOrArraySize = 2;
    texDesc.MipLevels = 1;
    texDesc.SampleDesc.Count = 1;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    texDesc.Format = DXGI_FORMAT_R32_UINT;
    // Its own tag: it follows the render size, and scene-stress leaves such tags out of its visit-to-visit verdict (under
    // `ocean` the churn's resizes read as a drift: 1.4 -> 2.1 -> 5.5 -> 1.5 -> 2.6 MB at wind_test's visit ends).
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    ThrowIfFailed(gpu::CreateCommittedTexture(device, heap, D3D12_HEAP_FLAG_NONE, texDesc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, MemTag::OceanScreen, L"Ocean.WaterMaskCrossings", &texture));
    waterMaskCrossings_.Attach(renderer->Declarations(), std::move(texture), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                               L"Ocean.WaterMaskCrossings");
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize = 2;
    device->CreateUnorderedAccessView(waterMaskCrossings_.Get(), nullptr, &uav, waterMaskCrossingsUav_);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels = 1;
    srv.Texture2DArray.ArraySize = 2;
    device->CreateShaderResourceView(waterMaskCrossings_.Get(), &srv, waterMaskCrossingsSrv_);
    waterMaskCrossingsWidth_ = width;
    waterMaskCrossingsHeight_ = height;
    LOG_INFO(logging::LogCategory::Ocean, "water mask: the lids' crossings at {} x {} ({:.1f} MB)", width, height,
             static_cast<double>(width) * height * 8.0 / (1024.0 * 1024.0));
}

std::function<void(RenderGraphPassContext)> OceanRenderable::BuildWaterMaskPass(RenderGraphPassContext& ctx, const Camera& camera)
{
    waterMaskLidFlags_ = 0u;
    waterMaskLidDrawCount_ = 0u;
    if (ocean::g_waterMask == 0 || waterMasks_.empty() || !waterMaskCrossings_.Get() || !waterMaskLidMaterial_ ||
        !waterMaskLidMaterial_->GetPipelineState())
    {
        return {};
    }
    // The water's own projection (OceanCB's viewProj, view): the same pixels, the same view depth.
    const Math::mat4& viewProj = camera.GetViewProjMatrix();
    const Math::mat4& view = camera.GetViewMatrix();
    const Math::float3& eye = camera.GetPosition();
    std::uint32_t inside = 0u;
    for (const ocean::WaterMaskInstance& mask : waterMasks_)
    {
        if (!mask.field || mask.field->basins.empty()) { continue; }
        const auto found = waterMaskLidFirst_.find(mask.field.get());
        if (found == waterMaskLidFirst_.end()) { continue; }
        // Where the count starts: the camera inside a basin flips every pixel's.
        const auto& w = mask.worldToModel.m.m;
        const Math::float3 local(eye.x * w[0][0] + eye.y * w[1][0] + eye.z * w[2][0] + w[3][0],
                                 eye.x * w[0][1] + eye.y * w[1][1] + eye.z * w[2][1] + w[3][1],
                                 eye.x * w[0][2] + eye.y * w[1][2] + eye.z * w[2][2] + w[3][2]);
        if (ocean::watermask::InsideLid(*mask.field, local)) { inside ^= 1u; }
        if (waterMaskLidDrawCount_ >= waterMaskLidDraws_.size()) { continue; }
        WaterMaskLidDraw& draw = waterMaskLidDraws_[waterMaskLidDrawCount_++];
        draw.modelViewProj = mask.modelToWorld * viewProj;
        const Math::mat4 modelView = mask.modelToWorld * view;
        draw.modelViewZ = Math::float4(modelView.m.m[0][2], modelView.m.m[1][2], modelView.m.m[2][2], modelView.m.m[3][2]);
        draw.range = found->second;
    }
    if (waterMaskLidDrawCount_ == 0u) { return {}; }

    ctx.NextPoint();
    waterMaskLidPoint_ = ctx.usePoint ? *ctx.usePoint : 0u;
    ctx.Use(waterMaskCrossings_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ctx.NextPoint();
    ctx.Use(waterMaskCrossings_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    waterMaskLidFlags_ = 2u | inside;
    return [this](RenderGraphPassContext c)
    {
        Renderer* renderer = c.renderer;
        auto t = c.BeginCL();
        SetCommandListName(t.cl, c.pass);
        ID3D12GraphicsCommandList* cl = t.cl;
        {
            GPU_SCOPE(cl, ProfilerScopes::kOceanWaterMask);
            renderer->EmitPoint(cl, waterMaskLidPoint_);
            renderer->BindDescriptorHeaps(cl);
            // No crossing anywhere: the largest value (no view depth's bits reach it).
            const UINT none[4] = { ~0u, ~0u, ~0u, ~0u };
            cl->ClearUnorderedAccessViewUint(renderer->StageSrvUavTable({ waterMaskCrossingsUav_ }).gpu, waterMaskCrossingsUav_,
                                             waterMaskCrossings_.Get(), none, 0, nullptr);
            renderer->UAVBarrier(cl, waterMaskCrossings_.Get());

            cl->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
            const D3D12_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(waterMaskCrossingsWidth_), static_cast<float>(waterMaskCrossingsHeight_), 0.0f, 1.0f };
            const D3D12_RECT scissor{ 0, 0, static_cast<LONG>(waterMaskCrossingsWidth_), static_cast<LONG>(waterMaskCrossingsHeight_) };
            cl->RSSetViewports(1, &viewport);
            cl->RSSetScissorRects(1, &scissor);
            D3D12_VERTEX_BUFFER_VIEW vbv{};
            vbv.BufferLocation = waterMaskLidVb_->GetGPUVirtualAddress();
            vbv.SizeInBytes = waterMaskLidVertexCount_ * static_cast<UINT>(sizeof(Math::float3));
            vbv.StrideInBytes = sizeof(Math::float3);
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = waterMaskLidIb_->GetGPUVirtualAddress();
            ibv.SizeInBytes = waterMaskLidIndexCount_ * static_cast<UINT>(sizeof(std::uint32_t));
            ibv.Format = DXGI_FORMAT_R32_UINT;
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cl->IASetVertexBuffers(0, 1, &vbv);
            cl->IASetIndexBuffer(&ibv);

            const D3D12_GPU_DESCRIPTOR_HANDLE uavTable = renderer->StageSrvUavTable({ waterMaskCrossingsUav_ }).gpu;
            struct LidCB
            {
                // shaders/shared/water_mask_lid.h (architecture plan R5.3): the fields, once for HLSL and C++.
                using float4 = shader_shared::float4;
                using float4x4 = shader_shared::float4x4;
                WATER_MASK_LID_FIELDS
            };
            static_assert(sizeof(LidCB) == 80, "LidCB must match water_mask_lid.hlsl WaterMaskLidCB");
            for (std::uint32_t d = 0; d < waterMaskLidDrawCount_; ++d)
            {
                const WaterMaskLidDraw& draw = waterMaskLidDraws_[d];
                auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(LidCB), render::kConstantBufferAlignment);
                if (!cb.cpu || cb.gpu == 0) { continue; }
                LidCB k{ draw.modelViewProj, draw.modelViewZ };
                std::memcpy(cb.cpu, &k, sizeof(k));
                auto h = renderer->GetRenderContextPool()->Acquire();
                RenderContext& rc = h.ref();
                rc.cbv[0] = cb.gpu;
                rc.uavTable[0] = uavTable;
                if (!waterMaskLidMaterial_->Bind(cl, rc)) { continue; }
                cl->DrawIndexedInstanced(draw.range.indexCount, 1, draw.range.firstIndex, static_cast<INT>(draw.range.firstVertex), 0);
                render::g_renderStats.AddDraw(draw.range.indexCount, 1u);
            }
            renderer->EmitPoint(cl, waterMaskLidPoint_ + 1u); // the crossings pixel-readable for the surface
        }
        c.EndCL(t);
    };
}

void OceanRenderable::DeclareWaterMaskRead(RenderGraphPassContext& ctx) const
{
    if ((waterMaskLidFlags_ & 2u) != 0u && waterMaskCrossings_.Get())
    {
        ctx.Use(waterMaskCrossings_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
}

void OceanRenderable::SetWakeHulls(std::vector<ocean::WakeHull> hulls)
{
    wakeHasHulls_ = !hulls.empty();
    if (wake_)
    {
        wake_->SetHulls(std::move(hulls));
    }
}

void OceanRenderable::GetWakeFrontReadout(std::uint32_t& fronts, std::uint32_t& points, std::uint32_t& drawn) const
{
    fronts = wake_ ? wake_->FrontCount() : 0u;
    points = wake_ ? wake_->FrontPointCount() : 0u;
    drawn = wake_ ? wake_->FrontsDrawn() : 0u;
}

void OceanRenderable::GetWakeFrontBreaks(std::uint32_t& breaks, float& longestLit) const
{
    breaks = wake_ ? wake_->FrontBreaks() : 0u;
    longestLit = wake_ ? wake_->FrontLongestLit() : 0.0f;
}

bool OceanRenderable::WakeEnabled() const
{
    return wake_ && GetRenderConfig().wakeEnabled;
}

std::function<void(RenderGraphPassContext)> OceanRenderable::BuildWakePass(RenderGraphPassContext& ctx)
{
    if (!WakeEnabled() || !wake_->IsReady())
    {
        return {};
    }
    const OceanRenderConfig& render = GetRenderConfig();
    OceanWake::Tuning tuning;
    tuning.strength = std::clamp(render.wakeStrength, 0.0f, 4.0f);
    tuning.damping = std::clamp(render.wakeDamping, 0.0f, 20.0f);
    tuning.breaking = std::clamp(render.wakeBreaking, 0.0f, 20.0f);
    tuning.foamFade = std::clamp(render.wakeFoamFade, 0.02f, 5.0f);
    tuning.foamFadeDense = std::clamp(render.wakeFoamFadeDense, 0.0f, 10.0f);
    tuning.washFoam = std::clamp(render.wakeWashFoam, 0.0f, 20.0f);
    tuning.washBow = std::clamp(render.wakeWashBow, 0.0f, 1.0f);
    tuning.crestFoam = std::clamp(render.wakeCrestFoam, 0.0f, 5.0f);
    tuning.crestCoverage = std::clamp(render.wakeCrestCoverage, 0.0f, 1.0f);
    tuning.bowFoam = std::clamp(render.wakeBowFoam, 0.0f, 4.0f);
    tuning.bowSpread = std::clamp(render.wakeBowSpread, 0.25f, 4.0f);
    tuning.bowLife = std::clamp(render.wakeBowLife, 0.2f, 10.0f);
    tuning.bowLace = std::clamp(render.wakeBowLace, 0.0f, 1.0f);
    tuning.bowThrow = std::clamp(render.wakeBowThrow, 0.0f, 0.3f);
    tuning.bowWidth = std::clamp(render.wakeBowWidth, 0.3f, 4.0f);
    tuning.bowWiden = std::clamp(render.wakeBowWiden, 0.0f, 2.0f);
    tuning.bowScallop = std::clamp(render.wakeBowScallop, 0.0f, 1.0f);
    tuning.bowSpeedFull = std::clamp(render.wakeBowSpeedFull, 4.0f, 30.0f);
    tuning.bowFadeIn = std::clamp(render.wakeBowFadeIn, 0.0f, 2.0f);
    tuning.bowBreaks = ocean::g_wakeBowBreaks;
    tuning.foamSpread = std::clamp(render.wakeFoamSpread, 0.0f, 1.0f);
    tuning.texel = std::clamp(render.wakeTexel, 0.25f, 2.0f);
    // The coast: the surf sim's window onto the shore depth map. On a frame that re-renders it (after this pass in the
    // graph) the field is held, as the surf sim skips.
    OceanWake::ShoreWindow shore;
    bool hold = false;
    const bool useShore = simulation_ && ocean::g_wakeShore != 0;
    if (useShore)
    {
        hold = simulation_->ShouldBuildShoreSdf() || simulation_->ShouldRenderShoreDepth();
        shore.center = simulation_->GetShoreViewCenter();
        shore.invExtent = 0.5f / std::max(simulation_->GetShoreDepthHalfExtent(), 1.0f);
        const Math::float2 range = simulation_->GetShoreDepthRange();
        shore.zNear = range.x;
        shore.zFar = range.y;
        shore.camHeight = simulation_->GetShoreViewHeight();
        shore.srv = simulation_->GetShoreDepthSrv();
        shore.resource = simulation_->GetShoreDepthResource();
    }
    const float stepInterval = ocean::g_wakeStepHz > 0.0f ? 1.0f / std::min(ocean::g_wakeStepHz, 1000.0f) : 0.0f;
    return wake_->BuildPass(ctx, renderElapsedTime_, tuning, useShore ? &shore : nullptr, hold, stepInterval);
}

ID3D12Resource* OceanRenderable::GetWakeFreeHeightResource(std::uint64_t frame) const
{
    return WakeEnabled() && wake_->IsReady() && GetWakeParams().z > 0.0f ? wake_->GetFreeHeightResource(frame) : nullptr;
}

ID3D12Resource* OceanRenderable::GetSurfSimWaveResource(std::uint64_t frame) const
{
    // The surface reads the sim's height only while it is ready, simulated and its displacement is on (GetSurfSimParams2().w).
    if (!surfSim_ || !SurfSimActive() || !surfSim_->IsReady() || !surfSim_->HasSimulated()) { return nullptr; }
    return GetSurfSimParams().z > 0.0f && GetSurfSimParams2().w > 0.0f ? surfSim_->GetWaveResource(frame) : nullptr;
}

Math::float4 OceanRenderable::GetWakeParams() const
{
    if (!WakeEnabled() || !wake_->IsReady() || !wake_->Active() || !wake_->HasSimulated())
    {
        return Math::float4(0.0f, 0.0f, 0.0f, 0.0f); // z = 0: the surface reads no field
    }
    const Math::float4 window = wake_->GetWindowParams();
    return Math::float4(window.x, window.y, window.z, std::clamp(GetRenderConfig().wakeDisplacement, 0.0f, 2.0f));
}

Math::float4 OceanRenderable::GetWakeParams2() const
{
    const float texel = wake_ ? wake_->GetWindowParams().w : 0.5f;
    return Math::float4(texel, std::clamp(GetRenderConfig().wakeNormal, 0.0f, 3.0f),
                        static_cast<float>(ocean::g_wakeDebugView), std::clamp(GetRenderConfig().wakeFoam, 0.0f, 2.0f));
}

Math::float4 OceanRenderable::GetWakeParams3() const
{
    // y: seconds since the field's step (ocean::g_wakeStepHz) -- the surface carries the height on by the velocity that far.
    const float sinceStep = wake_ && ocean::g_wakeExtrapolate ? wake_->SecondsSinceStep(renderElapsedTime_) : 0.0f;
    // z: metres of water a tile of the wake's foam texture covers; w: the same for the churn's relief.
    return Math::float4(std::clamp(GetRenderConfig().wakeChurn, 0.0f, 1.0f), sinceStep,
                        std::clamp(GetRenderConfig().wakeFoamTile, 0.2f, 16.0f),
                        std::clamp(GetRenderConfig().wakeChurnSize, 0.5f, 16.0f));
}

Math::float4 OceanRenderable::GetWakeParams4() const
{
    // The wake foam's look (ocean/OceanWakeKnobs.h): x the streaks' stretch, y the lace's edge softness, z the boil's
    // speed (m/s), w the aeration's strength.
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(std::clamp(render.wakeFoamStretch, 1.0f, 8.0f), std::clamp(render.wakeFoamSoftness, 0.02f, 1.0f),
                        std::clamp(render.wakeFoamBoil, 0.0f, 0.5f), std::clamp(render.wakeAeration, 0.0f, 1.0f));
}

void OceanRenderable::OnMaterialHotReload(Renderer* renderer)
{
    RenderableObject::OnMaterialHotReload(renderer);
    if (simulation_)
    {
        simulation_->OnHotReload(renderer);
    }
}

void OceanRenderable::BuildMesh(Renderer* renderer,
    ID3D12GraphicsCommandList* uploadCmdList,
    std::vector<ComPtr<ID3D12Resource>>* uploadKeepAlive)
{
    const uint32_t levels = kClipLevels;
    const int clipHalfSize = ClipLevelHalfSize(meshVertexDensity_);

    MeshData combined;
    combined.vertices.reserve(1024);
    combined.indices.reserve(1024);

    const MeshData center = BuildPlane(2 * clipHalfSize + kOverlap, 2 * clipHalfSize + kOverlap,
        Math::float3(static_cast<float>(clipHalfSize + 1), 0.0f, static_cast<float>(clipHalfSize + 1)), true);
    AppendMesh(combined, center, Math::float3(0.0f, 0.0f, 0.0f), Math::float3(1.0f, 1.0f, 1.0f));

    const MeshData ring = BuildRing(clipHalfSize);
    for (uint32_t level = 1; level <= levels; ++level)
    {
        const float scale = std::pow(2.0f, static_cast<float>(level));
        AppendMesh(combined, ring, Math::float3(0.0f, 0.0f, 0.0f), Math::float3(scale, scale, scale));
    }

    // The skirt reaches the horizon: 50 ring widths out is ~200 km at the finest clip scale (minMeshScale 15 m over a
    // 103-vertex half ring, x 2^7), past the camera's far plane at any height. At 10 the water stopped at ~41 km and a
    // level's 10 km far plane cut it even nearer, so a strip of the sky's lower hemisphere showed between the waterline
    // and the horizontal, fully fogged -- a dark line UE's water (its far mesh) does not have (2026-11-03). Eight quads
    // either way; the cascades are faded to nothing out there (LodWeights), so the skirt is a flat plane.
    constexpr float kSkirtBorderScale = 50.0f;
    const MeshData skirt = BuildSkirt(clipHalfSize, kSkirtBorderScale);
    const float skirtScale = std::pow(2.0f, static_cast<float>(levels));
    AppendMesh(combined, skirt, Math::float3(0.0f, 0.0f, 0.0f), Math::float3(skirtScale, skirtScale, skirtScale));

    SetMesh(std::make_shared<Mesh>()); // 5b: own the mesh explicitly (no base default)
    mesh_->CreateGPUFlexible(renderer->GetDevice(), uploadCmdList, uploadKeepAlive,
        combined.vertices.data(), static_cast<UINT>(combined.vertices.size()), sizeof(OceanVertex),
        combined.indices.data(), static_cast<UINT>(combined.indices.size()), DXGI_FORMAT_R32_UINT);
}

void OceanRenderable::UpdateClipLevels()
{
    const float patchLength = simulation_ ? simulation_->GetPatchLength() : 200.0f;
    const OceanRenderConfig& render = GetRenderConfig();

    const Math::float3 previousViewer = clipMapViewer_;
    const float previousScale = clipMapScale_;
    const float previousHalfSize = clipMapLevelHalfSize_;
    const float previousFade = cascadesFadeScale_;
    const bool hadHistory = clipMapHasHistory_;

    cascadesFadeScale_ = render.cascadeFadeScale;
    clipMapLevelHalfSize_ = static_cast<float>(ClipLevelHalfSize(meshVertexDensity_));
    clipMapViewer_ = Math::float3(viewerXZ_.x, viewerHeight_, viewerXZ_.y);
    const float absHeight = std::abs(clipMapViewer_.y);
    int meshExponent = 0;
    if (absHeight > Math::EPS)
    {
        const float denom = std::max(2.0f * render.minMeshScale, Math::EPS);
        const float ratio = absHeight / denom;
        if (ratio > Math::EPS)
        {
            meshExponent = static_cast<int>(std::floor(std::max(0.0f, std::log2(ratio) + 1.0f)));
        }
    }

    const float halfSize = std::max(1.0f, clipMapLevelHalfSize_);
    clipMapScale_ = (render.minMeshScale / halfSize) * std::pow(2.0f, static_cast<float>(meshExponent));
    clipMapScale_ = std::max(clipMapScale_, 1.0e-3f);

    if (!hadHistory)
    {
        prevClipMapViewer_ = clipMapViewer_;
        prevClipMapScale_ = clipMapScale_;
        prevClipMapLevelHalfSize_ = clipMapLevelHalfSize_;
        prevCascadesFadeScale_ = cascadesFadeScale_;
        clipMapHasHistory_ = true;
    }
    else
    {
        prevClipMapViewer_ = previousViewer;
        prevClipMapScale_ = previousScale;
        prevClipMapLevelHalfSize_ = previousHalfSize;
        prevCascadesFadeScale_ = previousFade;
    }

    for (uint32_t level = 0; level < clipLevels_.size(); ++level)
    {
        const float scale = patchLength * std::pow(2.0f, static_cast<float>(level));
        const float half = scale * 0.5f;
        const float step = scale / static_cast<float>(simulation_->GetResolution());

        const float snappedX = std::floor(viewerXZ_.x / step) * step;
        const float snappedZ = std::floor(viewerXZ_.y / step) * step;

        clipLevels_[level].halfExtent = half;
        clipLevels_[level].offset = Math::float2(snappedX, snappedZ);
        clipLevels_[level].step = step;
    }
}

void OceanRenderable::UpdateFoamTrailState()
{
    FoamParams foam = simulation_ ? simulation_->GetFoamParams() : FoamParams::GetDefault();

    Math::float2 windDir(1.0f, 0.0f);
    if (simulation_)
    {
        windDir = simulation_->GetLocalWindDirectionVector();
    }
    if (windDir.Length() > Math::EPS)
    {
        windDir = windDir.Normalized();
    }
    else
    {
        windDir = Math::float2(1.0f, 0.0f);
    }

    const float updateTime = simulation_ ? simulation_->GetFoamTrailUpdateTime() : 0.0f;

    if (updateTime <= Math::EPS)
    {
        foamTrailTextureSize0_ = foam.trailTextureSize;
        foamTrailTextureSize1_ = foam.trailTextureSize;
        foamTrailDirection0_ = windDir;
        foamTrailDirection1_ = windDir;
        foamTrailBlendValue_ = 0.0f;
        foamTrailBlendStartTime_ = renderElapsedTime_;
        foamTrailBlendDuration_ = 0.0f;
        foamTrailBlendActive_ = false;
        foamTrailHasHistory_ = false;
        return;
    }

    if (!foamTrailHasHistory_)
    {
        foamTrailTextureSize0_ = foam.trailTextureSize;
        foamTrailTextureSize1_ = foam.trailTextureSize;
        foamTrailDirection0_ = windDir;
        foamTrailDirection1_ = windDir;
        foamTrailBlendStartTime_ = renderElapsedTime_;
        foamTrailBlendValue_ = 0.0f;
        foamTrailBlendDuration_ = updateTime;
        foamTrailHasHistory_ = true;
        foamTrailBlendActive_ = true;
        return;
    }

    const float timeSinceStart = renderElapsedTime_ - foamTrailBlendStartTime_;
    if (!foamTrailBlendActive_ || timeSinceStart >= updateTime)
    {
        foamTrailTextureSize0_ = foamTrailTextureSize1_;
        foamTrailDirection0_ = foamTrailDirection1_;
        foamTrailTextureSize1_ = foam.trailTextureSize;
        foamTrailDirection1_ = windDir;
        foamTrailBlendStartTime_ = renderElapsedTime_;
        foamTrailBlendValue_ = 0.0f;
        foamTrailBlendDuration_ = updateTime;
        foamTrailBlendActive_ = true;
        return;
    }

    const float denom = std::max(updateTime, Math::EPS);
    foamTrailBlendValue_ = Math::Clamp(timeSinceStart / denom, 0.0f, 1.0f);
    foamTrailBlendDuration_ = updateTime;
}

Math::float4 OceanRenderable::GetSimulationParams() const
{
    const float patchLength = simulation_ ? simulation_->GetPatchLength() : 200.0f;
    const float invPatch = (patchLength > Math::EPS) ? (1.0f / patchLength) : 0.0f;
    return Math::float4(patchLength, invPatch, renderElapsedTime_, (float)simulation_->GetCascadeCount());
}

Math::float4 OceanRenderable::GetViewerParams() const
{
    const float amplitude = simulation_ ? simulation_->GetDisplacementAmplitude() : 1.0f;
    return Math::float4(viewerXZ_.x, viewerXZ_.y, amplitude, cascadesFadeScale_);
}

Math::float4 OceanRenderable::GetCascadeLengthScales() const
{
    return lengthScales_;
}

Math::float4 OceanRenderable::GetCascadeInvLengthScales() const
{
    return invLengthScales_;
}

Math::float4 OceanRenderable::GetClipMapParams() const
{
    return Math::float4(clipMapScale_, clipMapLevelHalfSize_, static_cast<float>(meshVertexDensity_), cascadesFadeScale_);
}

Math::float4 OceanRenderable::GetClipMapViewer() const
{
    return Math::float4(clipMapViewer_.x, clipMapViewer_.y, clipMapViewer_.z, 0.0f);
}

Math::float4 OceanRenderable::GetPrevClipMapParams() const
{
    return Math::float4(prevClipMapScale_, prevClipMapLevelHalfSize_, static_cast<float>(meshVertexDensity_), prevCascadesFadeScale_);
}

Math::float4 OceanRenderable::GetPrevClipMapViewer() const
{
    return Math::float4(prevClipMapViewer_.x, prevClipMapViewer_.y, prevClipMapViewer_.z, 0.0f);
}

Math::float4 OceanRenderable::GetFoamParams0() const
{
    FoamParams foam = simulation_ ? simulation_->GetFoamParams() : FoamParams::GetDefault();
    return Math::float4(foam.coverage, foam.density, foam.sharpness, foam.persistence);
}

Math::float4 OceanRenderable::GetFoamParams1() const
{
    FoamParams foam = simulation_ ? simulation_->GetFoamParams() : FoamParams::GetDefault();
    return Math::float4(
        foam.trail,
        foam.trailTextureStrength,
        foam.underwater,
        GetRenderConfig().foamNormalStrength);
}

Math::float4 OceanRenderable::GetFoamCascadeWeights() const
{
    FoamParams foam = simulation_ ? simulation_->GetFoamParams() : FoamParams::GetDefault();
    return foam.cascadesWeights;
}

float OceanRenderable::GetRoughnessDistance() const
{
    return GetRenderConfig().roughnessDistance;
}

Math::float4 OceanRenderable::GetSpecularParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    // Time-of-day N4: the moon's glints fade with its phase beyond its light (TimeOfDay::GlintScale).
    TC_CHECK_RENDER("OceanRenderable: the frame's glint");
    const float glint = frame_ ? frame_->sunGlintScale : 1.0f; // taken at Sync (game thread plan G2)
    return Math::float4(
        render.specularStrength * glint,
        render.roughnessScale,
        render.roughnessDistance,
        render.horizonFogStrength);
}

Math::float4 OceanRenderable::GetRefractionParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.surfaceRefractionStrength,
        render.underwaterRefractionStrength,
        render.absorptionDepthScale,
        render.fogDensity);
}

Math::float4 OceanRenderable::GetSubsurfaceParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    // y: the light out of the faces turned to the eye (OceanFaceGlow), as the shader takes it -- a share of the
    // scatter colour, sssColor. The level's faceGlowStrength counts in the body's brightness instead (at 1 a face
    // turned straight to the eye adds the luminance ocean::BodyColour sends): the scatter colour is a path's
    // transmittance, some hundred times the body's reflectance, and a strength that was its share would have its
    // whole use below 0.05 and mean another glow for every water type. The slot held the sky lobe's strength
    // (skyScatterStrength) until 2026-12-09 -- ocean_surface_common.hlsli says why the light through a crest has
    // no sky lobe.
    const auto luminance = [](const Math::float4& colour)
    {
        return 0.2126f * colour.x + 0.7152f * colour.y + 0.0722f * colour.z;
    };
    const float scatter = luminance(render.sssColor);
    const float faceGlow =
        scatter > 1.0e-6f ? render.faceGlowStrength * luminance(ocean::BodyColour(render)) / scatter : 0.0f;
    return Math::float4(
        render.sunScatterStrength,
        faceGlow,
        render.scatterSpread,
        render.viewAlignmentStrength);
}

Math::float4 OceanRenderable::GetHeightFogParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    // y: the LIVE sea's reference wave height -- the preset's at the wind blowing now -- by which the light through a
    // crest measures a crest (ocean_surface_common.hlsli SubsurfaceScattering). windParams1.z is the height at the
    // shore's "full" wind, not the sea's. The slot held the subsurface term's distance fade (sssFadeDistance) until
    // the rewrite of 2026-12-09 took that fade out.
    const float liveWaveHeight = simulation_ ? simulation_->ReferenceWaveHeightAt(simulation_->GetWindForce01()) : 0.0f;
    return Math::float4(
        render.sssHeightBias,
        liveWaveHeight,
        render.horizonFogDistanceScale,
        render.reflectionNormalStrength);
}

Math::float4 OceanRenderable::GetNormalSamplingParams(const Renderer* renderer) const
{
    const OceanRenderConfig& render = GetRenderConfig();
    const float macroMipBias = renderer && renderer->IsDlssActive()
        ? render.macroNormalMipBiasDlss
        : render.macroNormalMipBiasNative;
    // z: how many FFT cascades the reflection normal takes (SetReflectionNormalCascades); w: how many mips coarser the
    // reflection's direction is sampled (SetReflectionNormalFilter).
    return Math::float4(render.detailNormalMipBias, macroMipBias,
                        static_cast<float>(reflectionNormalCascades_), std::max(reflectionNormalFilter_, 0.0f));
}

Math::float4 OceanRenderable::GetShoreBehaviorParams0() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.shoreVerticalFadeDepth,
        render.shoreHorizontalMin,
        render.shoreHorizontalFadeDepth,
        render.shoreNormalFadeDepth);
}

Math::float4 OceanRenderable::GetShoreBehaviorParams1() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.shoreRunupDepth,
        render.shoreRunupStrength,
        render.shoreRunupMaxWave,
        render.shoreBottomClearance);
}

Math::float4 OceanRenderable::GetShoreNormalMinWeights() const
{
    return GetRenderConfig().shoreNormalMinWeights;
}

Math::float4 OceanRenderable::GetShoreFoamGeometryParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.shoreContactFoamMainWidth,
        render.shoreContactFoamBreakupLength,
        render.shoreGeometryEdgeRefractionFadeDepth,
        render.shoreContactFoamOpacity);
}

Math::float4 OceanRenderable::GetShoreFoamPatternParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.shoreContactFoamPatternScale,
        render.shoreContactFoamPatternDensity,
        render.shoreContactFoamPatternScrollSpeed,
        render.shoreContactFoamDepthWarpStrength);
}

Math::float4 OceanRenderable::GetShoreFoamBreakupParams() const
{
    return Math::float4(
        GetRenderConfig().shoreContactFoamBreakupLengthVariation,
        GetRenderConfig().shoreContactFoamBreakupVariationScale,
        GetRenderConfig().shoreContactFoamNormalStrength,
        // Diagnostic view id; ignored unless the shader was built with OCEAN_FOAM_DEBUG.
        static_cast<float>(ocean::g_foamDebugView));
}

Math::float4 OceanRenderable::GetShoreFoamWindParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    const float windForce = simulation_ ? simulation_->GetWindForce01() : 1.0f;
    return Math::float4(
        windForce,
        render.shoreContactFoamCalmAmount,
        render.shoreContactFoamFullWindForce,
        0.0f);
}

Math::float4 OceanRenderable::GetShoreFoamAlbedoParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.shoreContactFoamAlbedoScale,
        render.shoreContactFoamAlbedoScrollSpeed,
        render.shoreContactFoamDepthWarpRange,
        render.shoreContactFoamDepthWarpScale);
}

Math::float4 OceanRenderable::GetShoreSlopeParams() const
{
    constexpr float kDegreesToRadians = 0.01745329251994329577f;
    const OceanRenderConfig& render = GetRenderConfig();
    const float startDegrees = std::clamp(render.shoreRunupSlopeStartDegrees, 0.0f, 89.0f);
    const float endDegrees = std::clamp(
        std::max(render.shoreRunupSlopeEndDegrees, startDegrees + 0.1f),
        0.0f,
        89.0f);
    return Math::float4(
        std::tan(startDegrees * kDegreesToRadians),
        std::tan(endDegrees * kDegreesToRadians),
        render.shoreEdgeSoftDepth,
        ocean::g_geometryFadeOverride >= 0.0f ? ocean::g_geometryFadeOverride
                                              : render.shoreGeometryFadeDistance);
}

Math::float4 OceanRenderable::GetShoreSwashParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    // z: the reference wave height the sea WOULD have at "full at wind" force. The shore run-up
    // uses it to freeze its wave drive past that wind: every other nearshore term saturates at
    // full via ContactFoamWindAmount, but the raw anchored wave keeps growing to wind 1 and was
    // dragging the push (and everything advected by it) into absurd surf. Read-only preset
    // evaluation — the live FFT is untouched.
    const float fullWind = std::clamp(render.shoreContactFoamFullWindForce, 0.0f, 1.0f);
    const float fullWindWaveHeight = simulation_
        ? simulation_->ReferenceWaveHeightAt(fullWind)
        : 0.0f;
    return Math::float4(
        std::clamp(render.shoreSwashAmplitude, 0.0f, 1.0f),
        std::clamp(render.shoreRunupSlopeSmoothing, 0.5f, 8.0f),
        fullWindWaveHeight,
        0.0f);
}

Math::float4 OceanRenderable::GetShoreLegacyDampParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    // w: the shoreline normal fade depth — the SAME authored field the modern surface uses
    // (shoreBehaviorParams0.w there), so the two variants share the setting.
    return Math::float4(
        std::clamp(render.shoreLegacyVerticalDampStrength, 0.0f, 1.0f),
        std::clamp(render.shoreLegacyXzDampStrength, 0.0f, 1.0f),
        std::clamp(render.shoreLegacyDampFadeDepth, 0.01f, 50.0f),
        std::max(render.shoreNormalFadeDepth, 0.01f));
}

Math::float4 OceanRenderable::GetShoreLegacyFoamParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        std::clamp(render.shoreLegacyTailTextureScale, 0.001f, 10.0f),
        std::clamp(render.shoreLegacyTailDepth, 0.0f, 5.0f),
        std::clamp(render.shoreLegacyTailScrollSpeed, 0.0f, 10.0f),
        std::clamp(render.shoreLegacyTailDetile, 0.0f, 1.0f));
}

Math::float4 OceanRenderable::GetShoreLegacyFoamParams2() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        std::clamp(render.shoreLegacyTailEdgeFade, 0.001f, 2.0f),
        std::clamp(render.shoreLegacyWindThinning, 0.0f, 1.0f),
        std::clamp(render.shoreLegacyTailContrast, 0.0f, 4.0f),
        std::clamp(render.shoreLegacyTailBias, -1.0f, 1.0f));
}

Math::float4 OceanRenderable::GetShoreLegacyDissipationParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        std::clamp(render.shoreLegacyDissipationScale, 1.0f, 200.0f),
        std::clamp(render.shoreLegacyDissipationSpeed, 0.0f, 5.0f),
        std::clamp(render.shoreLegacyDissipationAmount, 0.0f, 1.0f),
        std::clamp(render.shoreLegacyDissipationContrast, 0.1f, 8.0f));
}

// surf sim injection: xy = window centre, z = 1 / half extent, w = debug view (0 = inert).
Math::float4 OceanRenderable::GetSurfSimParams() const
{
    if (!SurfSimActive() || !surfSim_->IsReady())
    {
        return Math::float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    Math::float4 params = surfSim_->GetWindowParams();
    params.w = static_cast<float>(ocean::g_surfSimDebugView);
    return params;
}

// surf sim injection (S4/S6): x = front breakup, y = tail breakup, z = tear patch scale (m),
// w = wave displacement scale. Zeroed when the sim is off so every consumer's uniform branch
// keeps the OFF path free.
Math::float4 OceanRenderable::GetSurfSimParams2() const
{
    if (!SurfSimActive() || !surfSim_->IsReady())
    {
        return Math::float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const auto& render = GetRenderConfig();
    return Math::float4(
        std::clamp(render.surfSimFrontBreakup, 0.0f, 1.0f),
        std::clamp(render.surfSimTailBreakup, 0.0f, 2.0f),
        std::clamp(render.surfSimTearScale, 1.0f, 50.0f),
        std::clamp(render.surfSimDisplacement, 0.0f, 2.0f));
}

// surf sim injection: x = final foam coverage multiplier, y = cap width (age-curve power).
Math::float4 OceanRenderable::GetSurfSimParams3() const
{
    if (!SurfSimActive() || !surfSim_->IsReady())
    {
        return Math::float4(0.0f, 1.0f, 0.0f, 0.0f);
    }
    const auto& render = GetRenderConfig();
    return Math::float4(
        std::clamp(render.surfSimFoamCoverageMultiplier, 0.0f, 2.0f),
        std::clamp(render.surfSimCapWidth, 0.25f, 4.0f),
        0.0f, 0.0f);
}

Math::float4 OceanRenderable::GetShoreWetnessParams() const
{
    if (!wetness_ || !wetness_->IsReady())
    {
        return Math::float4(0.0f, 0.0f, 0.0f, 0.0f);
    }

    const Math::float4 window = wetness_->GetWindowParams();
    return Math::float4(
        window.x,
        window.y,
        window.z,
        std::max(GetRenderConfig().shoreWetnessDepositDepth, 0.001f));
}

Math::float4 OceanRenderable::GetShoreWetnessParams2() const
{
    return Math::float4(
        std::clamp(GetRenderConfig().shoreWetnessEdgeOffset, 0.0f, 20.0f),
        0.0f,
        0.0f,
        0.0f);
}

bool OceanRenderable::SurfSimActive() const
{
    return surfSim_ && (GetRenderConfig().surfSimEnabled || ocean::g_surfSimForce);
}

ID3D12Resource* OceanRenderable::GetWetnessResource() const
{
    return wetness_ ? wetness_->GetCurrentResource() : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE OceanRenderable::GetWetnessSrv() const
{
    return wetness_ ? wetness_->GetCurrentSrv() : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

Math::float4 OceanRenderable::GetWetnessComposeWindow() const
{
    if (!wetness_ || !wetness_->IsReady())
    {
        return Math::float4(
            0.0f,
            0.0f,
            0.0f,
            std::clamp(GetRenderConfig().shoreWetnessDarkening, 0.0f, 1.0f));
    }

    const Math::float4 window = wetness_->GetWindowParams();
    return Math::float4(
        window.x,
        window.y,
        window.z,
        std::clamp(GetRenderConfig().shoreWetnessDarkening, 0.0f, 1.0f));
}

Math::float4 OceanRenderable::GetWetnessComposeAppearance() const
{
    const float maxSlopeDegrees =
        std::clamp(GetRenderConfig().shoreWetnessMaxSlopeDegrees, 0.0f, 89.0f);
    const float fullWetSlopeDegrees = std::max(maxSlopeDegrees - 10.0f, 0.0f);
    constexpr float kDegreesToRadians = 3.14159265358979323846f / 180.0f;
    return Math::float4(
        std::clamp(GetRenderConfig().shoreWetnessReflectionStrength, 0.0f, 2.0f),
        std::cos(maxSlopeDegrees * kDegreesToRadians),
        std::cos(fullWetSlopeDegrees * kDegreesToRadians),
        GetRenderWaterLevel());
}

Math::float4 OceanRenderable::GetWetnessComposeFallback() const
{
    const auto& render = GetRenderConfig();
    return Math::float4(
        std::clamp(render.shoreWetnessFallbackAboveWater, 0.0f, 20.0f),
        std::clamp(render.shoreWetnessFallbackBelowWater, 0.0f, 50.0f),
        std::clamp(render.shoreWetnessFallbackFadeStartPercent, 0.0f, 100.0f) * 0.01f,
        0.0f);
}

Math::float4 OceanRenderable::GetWetnessComposeBreakup() const
{
    const auto& render = GetRenderConfig();
    return Math::float4(
        Math::Saturate(render.shoreWetnessFallbackBreakupStrength),
        std::clamp(render.shoreWetnessFallbackBreakupScale, 0.1f, 500.0f),
        0.0f,
        0.0f);
}

Math::float4 OceanRenderable::GetShoreSamplingParams() const
{
    const float width = simulation_
        ? static_cast<float>(std::max(simulation_->GetShoreDepthWidth(), 1u))
        : 1.0f;
    const float height = simulation_
        ? static_cast<float>(std::max(simulation_->GetShoreDepthHeight(), 1u))
        : 1.0f;
    const float extent = simulation_ ? simulation_->GetShoreDepthHalfExtent() * 2.0f : 500.0f;
    return Math::float4(1.0f / width, 1.0f / height, extent / width, extent / height);
}

Math::float4 OceanRenderable::GetSunDirAmbient() const
{
    Math::float3 dir = Math::float3(0.0f, -1.0f, 0.0f);
    float ambient = 0.1f;
    if (const DirectionalLight* sun = FrameSun(frame_))
    {
        const auto& light = *sun; // the render half's copy (game thread plan G2)
        dir = light.GetDirection();
        // P4: this reaches ONLY `LitFoamColor` in ocean_surface.hlsl -- it is a foam sky term, not
        // a fill for the water surface. See the note in DirectionalLight.h.
        ambient = light.GetAmbient();
    }
    return Math::float4(dir.x, dir.y, dir.z, ambient);
}

Math::float4 OceanRenderable::GetSkyParams() const
{
    // Mirrors what compose does with `skyboxIntensity`. Without this the water reflected the raw
    // cubemap while every other surface honoured the level's sky intensity, so one control meant
    // two different things depending on where you were looking.
    float intensity = 1.0f;
    float specMips = 0.0f; // 0 = this sky has no prefiltered derivatives; the shader keeps its old path
    if (const Skybox* sky = FrameSky(frame_))
    {
        intensity = sky->GetExposure();
        if (sky->HasIbl()) { specMips = (float)sky->GetSpecMips(); }
    }
    // z: P16.1 pre-exposure. The ocean writes into scene colour in the transparent pass, which runs
    // AFTER compose, so compose's own scaling never reaches it and it must apply the factor itself.
    // w: horizon pull for the sky reflection ray (1 = off) — see OceanSkyReflectDir in the shader.
    return Math::float4(intensity, specMips, render::g_preExposure,
                        GetRenderConfig().reflectionSkyHorizonPull);
}

Math::float4 OceanRenderable::GetSunColorExposure() const
{
    Math::float3 color = Math::float3(1.0f, 1.0f, 1.0f);
    float exposure = 1.0f;
    if (const DirectionalLight* sun = FrameSun(frame_))
    {
        const auto& light = *sun;
        // P4: the shader computes `xyz * w`, so the sun intensity riding in the colour with a
        // retired 1.0 multiplier is the same product the legacy pair produced.
        color = light.GetEffectiveColor();
        exposure = light.GetExposure();
    }
    return Math::float4(color.x, color.y, color.z, exposure);
}

Math::float4 OceanRenderable::GetSunShapeParams() const
{
    // x: the angular radius of the light the water glints with -- the same DirectionalLight and the
    // same number lighting_cs gives EvalBRDF (UE's sphere light), so a wave facet shows the disc at
    // its own radiance x F instead of a Blinn-Phong spot of ~1/1000 of it.
    // y: its soft radius (UE SoftSourceRadius), which widens the glint's roughness as lighting_cs does.
    const DirectionalLight* sun = FrameSun(frame_);
    const float radius = sun ? sun->GetSunHalfApexRadians() : 0.0f;
    const float softRadius = sun ? sun->GetSoftSourceRadius() : 0.0f;
    // z, w: the sun's shadow from geometry on the water (OceanSunShadow) and its SMRT rays -- ocean::g_sunShadow(Rays).
    return Math::float4(radius, softRadius, ocean::g_sunShadow ? 1.0f : 0.0f,
                        static_cast<float>(std::max(ocean::g_sunShadowRays, 0)));
}

Math::float4 OceanRenderable::GetDeepScatterColor() const
{
    return ocean::BodyColour(GetRenderConfig());
}

Math::float4 OceanRenderable::GetSssColor() const
{
    return GetRenderConfig().sssColor;
}

Math::float4 OceanRenderable::GetDiffuseColor() const
{
    return GetRenderConfig().diffuseColor;
}

Math::float4 OceanRenderable::GetAbsorptionGradientParams() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    const float colorCount = static_cast<float>(std::min<size_t>(render.absorptionColors.size(), 8u));
    // z: the shading normal's slope scale (OceanNormalScale) -- the slot's spare, no gradient's.
    return Math::float4(colorCount, render.absorptionGradientType, render.normalScale, 0.0f);
}

Math::float4 OceanRenderable::GetAbsorptionColor(uint32_t index) const
{
    const std::vector<Math::float4>& colors = GetRenderConfig().absorptionColors;
    if (index >= colors.size() || index >= 8u)
    {
        return Math::float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    return colors[index];
}

uint32_t OceanRenderable::GetAbsorptionColorCount() const
{
    return static_cast<uint32_t>(std::min<size_t>(GetRenderConfig().absorptionColors.size(), 8u));
}

mat4 OceanRenderable::GetWorldToWindMatrix() const
{
    float radians = 0.0f;
    if (simulation_)
    {
        radians = simulation_->GetLocalWindDirectionRadians();
    }

    return mat4::RotationY(-radians);
}

Math::float4 OceanRenderable::GetWindParams0() const
{
    const OceanRenderConfig& render = GetRenderConfig();
    return Math::float4(
        render.windSpeed,
        render.wavesScale,
        render.windAlignment,
        render.windUvWarpStrength);
}

Math::float4 OceanRenderable::GetWindParams1() const
{
    Math::float2 dir(1.0f, 0.0f);
    if (simulation_)
    {
        dir = simulation_->GetLocalWindDirectionVector().Normalized();
    }
    const float amplitude = simulation_ ? simulation_->GetDisplacementAmplitude() : 1.0f;
    // w: how much of the unresolved slope variance widens the sun's glint (OceanRenderConfig::sunGlintSmear).
    return Math::float4(dir.x, dir.y, amplitude, Math::Saturate(GetRenderConfig().sunGlintSmear));
}

Math::float4 OceanRenderable::GetFoamTrailParams0() const
{
    return Math::float4(foamTrailTextureSize0_.x, foamTrailTextureSize0_.y,
        foamTrailTextureSize1_.x, foamTrailTextureSize1_.y);
}

Math::float4 OceanRenderable::GetFoamTrailParams1() const
{
    return Math::float4(foamTrailDirection0_.x, foamTrailDirection0_.y,
        foamTrailDirection1_.x, foamTrailDirection1_.y);
}

Math::float4 OceanRenderable::GetFoamParams2() const
{
    const float blendValue = Math::Clamp(foamTrailBlendValue_, 0.0f, 1.0f);
    const OceanRenderConfig& render = GetRenderConfig();
    // y: the LEGACY shader's contact-foam strength gate — the June-22 surface both scales and
    // `if (y > 0)`-gates its contact foam by this (its C++ of the day hardcoded 0.1; now an
    // authored knob). The modern surface does not read y at all, so it is zeroed there to keep
    // the intent visible.
    return Math::float4(
        blendValue,
        ocean::g_shoreRunup
            ? 0.0f
            : Math::Clamp(render.shoreLegacyContactFoamStrength, 0.0f, 1.0f),
        render.underwaterFoamParallax,
        0.0f);
}

Math::float4 OceanRenderable::GetFoamTint() const
{
    return GetRenderConfig().foamTint;
}

Math::float4 OceanRenderable::GetDepthTextureSize(const Renderer* renderer) const
{
    const float width = renderer ? static_cast<float>(std::max(renderer->GetRenderWidth(), 1u)) : 1.0f;
    const float height = renderer ? static_cast<float>(std::max(renderer->GetRenderHeight(), 1u)) : 1.0f;
    return Math::float4(1.0f / width, 1.0f / height, width, height);
}

Math::float2 OceanRenderable::GetDepthParams() const
{
    const Camera* frameCamera = FrameCamera(frame_);
    const Camera* camera = frameCamera ? frameCamera : camera_; // the camera of the frame being recorded
    const float zNear = camera ? camera->GetZNear() : 0.01f;
    const float zFar = camera ? camera->GetZFar() : 10000.0f;
    return { zNear / (zNear - zFar), (zNear * zFar) / (zFar - zNear) };
}

Math::float4 OceanRenderable::GetShoreViewParams() const
{
    Math::float2 center = Math::float2(0.0f, 0.0f);
    float height = 0.0f;
    float kInvExtent = 1.0f / 500.0f;
    if (simulation_)
    {
        center = simulation_->GetShoreViewCenter();
        height = simulation_->GetShoreViewHeight();
        kInvExtent = 1.0f / (simulation_->GetShoreDepthHalfExtent() * 2.0f);
    }
     
    return { center.x, center.y, height, kInvExtent };
}

Math::float4 OceanRenderable::GetShoreSdfParams() const
{
    Math::float2 center = Math::float2(0.0f, 0.0f);
    float extent = 2000.0f;
    float resolution = 1024.0f;
    if (simulation_)
    {
        center = simulation_->GetShoreSdfCenter();
        extent = std::max(simulation_->GetShoreSdfHalfExtent() * 2.0f, 1.0f);
    }

    return { center.x, center.y, 1.0f / extent, extent / resolution };
}

Math::float4 OceanRenderable::GetShoreDepthParams() const
{
    if (simulation_)
    {
        const float2 nearFar = simulation_->GetShoreDepthRange();
        return { nearFar.x, nearFar.y, 0.0f, 0.0f };
    }

    return { 0.1f, 50.0f, 0.0f, 0.0f };
}

const OceanRenderConfig& OceanRenderable::GetRenderConfig() const
{
    static const OceanRenderConfig defaultRenderConfig;
    return simulation_ ? simulation_->GetRenderConfig() : defaultRenderConfig;
}

void OceanRenderable::SetGridVertexDensity(uint32_t density)
{
    const uint32_t clamped = std::max<uint32_t>(1u, density);
    if (meshVertexDensity_ == clamped)
    {
        return;
    }
    meshVertexDensity_ = clamped;
    clipMapHasHistory_ = false;
    UpdateClipLevels();
}
