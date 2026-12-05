#pragma once
// INTERNAL to the SceneRenderer translation units. Nothing outside sources/app/scene/ may include
// this: it exists so the pass bodies can be split across several .cpp files (refactor plan R1,
// docs/scene_renderer_refactor_plan.md) while the helpers they all use keep ONE definition.
//
// Everything here was file-local to SceneRenderer.cpp before the split and moved verbatim. The
// only changes are structural: the anonymous namespace became the named `scene_internal` (so the
// same symbols are not silently duplicated per translation unit) and the free functions became
// `inline` (a header included by more than one TU would otherwise multiply-define them).

#include "shaders/shared/shader_types.h" // R5.3: the HLSL type names for C++
#include "shaders/shared/per_view.h" // PerViewCB's fields, once (R5.3)
#include "shaders/shared/light_grid.h"   // LIGHT_GRID_FIELDS: the tail of GlassView's (docs/light_grid_plan.md, L2)
#include "shaders/shared/glass_view.h"   // ...and GlassView's fields, once
#include <cmath>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3d12.h>

#include "rendering/view/Camera.h"
#include "rendering/scene/SceneFrameData.h"
#include "rendering/scene/SceneView.h"
#include "rendering/scene/SceneRenderQueue.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/core/RenderPass.h"
#include "rendering/core/Renderer.h"
#include "rendering/renderables/GBufferRenderable.h"
#include "rendering/renderables/RenderableObjectBase.h"
#include "rendering/lighting/DirectionalLight.h" // R6.3: came in through app/Systems.h before
#include "rendering/lighting/Skybox.h"
#include "rendering/shadows/VirtualShadowMap.h"
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/wind/WindState.h"
#include "shaders/shared/water_composite.h" // WaterCompositeConstants's fields, once (R5.3)

namespace scene_internal
{
    // Architecture plan R8.2: the steps that use it live in several files now; was file-local to SceneRenderer_Graph.cpp.
    // Every pass that binds a texture for reading asks for BOTH shader-visible states:
    // the same target is read from pixel shaders and from compute in the same frame, and
    // one combined state is one barrier instead of a flip between them.
    inline constexpr D3D12_RESOURCE_STATES kSrvAll =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // ---- Volumetric fog (docs/volumetric_fog_sky_clouds_ssgi_plan.md, part A) ----
    // UE RenderUtils.h CalculateGridZParams, verbatim: slice = log2(z * B + O) * S with the first
    // slice at `near` and the last at `far`; NearOffset is their 0.095 m (they write it in cm).
    // ONE function for every consumer (the fog pass, compose, the ocean, glass, particles): a slice
    // looked up with other numbers would read the wrong depth silently.
    inline float3 FogGridZParams(float nearPlane, float farPlane, float depthDistributionScale, std::uint32_t gridSizeZ)
    {
        const double nearOffset = 0.095;
        const double S = depthDistributionScale;
        const double N = static_cast<double>(nearPlane) + nearOffset;
        const double F = std::max(static_cast<double>(farPlane), N + 1.0);
        const double O = (F - N * std::exp2(static_cast<double>(gridSizeZ) / S)) / (F - N);
        const double B = (1.0 - O) / N;
        return float3(static_cast<float>(B), static_cast<float>(O), static_cast<float>(S));
    }

    // The volume's near plane: UE take max(view near, VolumetricFogStartDistance) (VolumetricFog.cpp:1364-1367),
    // the volume's own start -- the analytic model's `startDistance` is a different distance (HeightFogSettings).
    inline float FogVolumeNear(const HeightFogSettings& a, const Camera& camera)
    {
        return std::max(camera.GetZNear(), std::max(a.volumetricStartDistance, 0.0f));
    }

    // The selection outline's stencil (render::kSelectionOutline, rendering/core/EditorChannels.h).
    constexpr UINT kSelectionStencilBit = 0x80u;
    constexpr uint32_t kSelectionStencilGBufferLocalOrder = 0xfffffffeu;
    constexpr uint32_t kSelectionStencilTransparentLocalOrder = 0xfffffffeu;
    // Occlusion plan S4: the indirect G-buffer list, after every CPU opaque list and before the
    // editor's selection stencil (depth-tested opaque draws: the position only has to be past
    // the driver). Every configuration, not just the editor's.
    constexpr uint32_t kGBufferIndirectLocalOrder = 0xfffff000u;

    constexpr size_t BucketIndex(SceneRenderQueue::BucketType type)
    {
        return static_cast<size_t>(type);
    }

    // The editor's selection (render::kSelectionOutline): empty without the editor, so nothing is ever selected there.
    inline bool IsSelectedEditorObject(const SceneFrameData& frame, std::uint64_t id)
    {
        if (id == 0)
        {
            return false;
        }
        if (frame.selectedEditorObjectIds == nullptr || frame.selectedEditorObjectCount == 0)
        {
            return false;
        }
        // BINARY, not linear: this runs for every object of every view, every frame, so a linear
        // scan made the cost of the outline quadratic in the size of the selection -- which is the
        // reason the list used to be capped at 64 instead of simply being big.
        return std::binary_search(frame.selectedEditorObjectIds,
            frame.selectedEditorObjectIds + frame.selectedEditorObjectCount, id);
    }

    inline bool ShouldRenderSelectionStencil(const SceneFrameData& frame,
        const SceneView& view,
        const RenderableObjectBase& object,
        bool transparent)
    {
        if (!IsSelectedEditorObject(frame, object.GetEditorObjectId()) ||
            !object.IsVisible() || object.IsTransparent() != transparent)
        {
            return false;
        }

        if ((object.GetRenderLayerMask() & view.renderLayerMask) == 0)
        {
            return false;
        }

        const AABB& bounds = object.GetWorldBounds();
        if (view.frustum.IsValid() && bounds.IsValid() && !view.frustum.Intersects(bounds))
        {
            return false;
        }
        return true;
    }

    inline void FilterShadowCasters(SceneRenderQueue& queue)
    {
        auto filterBucket = [](SceneRenderQueue::ObjectBucket& bucket)
        {
            bucket.erase(std::remove_if(bucket.begin(), bucket.end(), [](RenderableObjectBase* obj)
            {
                return !obj || !obj->CastsShadow();
            }), bucket.end());
        };

        filterBucket(queue.GetBucket(SceneRenderQueue::BucketType::OpaqueSimple));
        filterBucket(queue.GetBucket(SceneRenderQueue::BucketType::OpaqueComplex));
        filterBucket(queue.GetBucket(SceneRenderQueue::BucketType::TransparentSimple));
        filterBucket(queue.GetBucket(SceneRenderQueue::BucketType::TransparentComplex));
    }

    // ---- Step 2: shared per-view/per-frame constant buffers (b1) ----
    // Filled once per pass and bound for every object in that pass, replacing the
    // old per-object duplication of view/light/cascade data.

    // Matches gbuffer_common.hlsli `cbuffer PerView : register(b1)`. The depth-only
    // shadow shaders consume only viewProj (the other two are left identity/unused).
    // The wind tail (bytes 192..223) is the shadow VS's too (shadow_indirect_csm.hlsl, the same list). The shadow-depth
    // bias (224..239) is zero on every path but Pass_CSM -- ApplyShadowDepthBias early-outs on all-zero. NOT at 240 as
    // the plan drafted: 224 is taken only in the VSM PAGE slot (gWindFade), and the VSM_PAGE permutation declares no
    // `cbuffer PerView` at all -- two independent layouts, nothing here to keep in step with byte 224 there. 240: the
    // G-buffer's view only (gbLightToward: GB1.a, FinalizeGBuffer / SunGeometricTerminator); the shadow views leave it 0.
    struct PerViewCB
    {
        // shaders/shared/per_view.h (architecture plan R5.3): the fields, once for HLSL and C++.
        using float2 = shader_shared::float2;
        using float4 = shader_shared::FloatArray<4>; // gbLightToward[i]
        using float4x4 = shader_shared::float4x4;
        PER_VIEW_FIELDS
        PER_VIEW_GBUFFER_FIELDS
    };
    static_assert(sizeof(PerViewCB) == 256, "PerViewCB must match the gbuffer/shadow HLSL layout");
    // S15: what SDSM's analyze pass writes per partition, in this very layout, straight into a
    // DEFAULT-heap buffer that the depth pass then binds as its b1 root CBV. 256 because a root
    // CBV address must be 256-byte aligned; the block's last 16 bytes (the G-buffer's light) are not written there.
    inline constexpr std::uint32_t kSdsmViewCbStride = 256u;

    // glass_view_cb.hlsli's `cbuffer GlassView : register(b1)` (glass, particles, the ocean): the fields are ONE list,
    // shaders/shared/glass_view.h (architecture plan R5.3), spelled here with the HLSL type names for C++.
    struct GlassViewCB
    {
        using float4 = shader_shared::float4;
        using float4x4 = shader_shared::float4x4;
        using uint4 = shader_shared::uint4;
        GLASS_VIEW_FIELDS(vsm::kNumClipmapLevels)
    };
    static_assert(sizeof(GlassViewCB) == 2640,
        "GlassViewCB must stay byte-identical to cbuffer GlassView (2640 bytes in HLSL's reflection) -- uploaded by memcpy.");
    // The light grid's fields close it (LIGHT_GRID_FIELDS, in their order): LightGrid::WriteReaderConstants writes them
    // there whole (SceneRenderer::WriteLightGridReader).
    inline constexpr std::size_t kGlassViewLightGridOffset = offsetof(GlassViewCB, lgView);
    inline constexpr std::size_t kGlassViewLightGridBytes = sizeof(GlassViewCB) - kGlassViewLightGridOffset;
    static_assert(kGlassViewLightGridBytes == 2 * 64 + 9 * 16, "GlassViewCB ends with LIGHT_GRID_FIELDS");

    // MIRRORS WaterCompositeCB in shaders/water_composite_cs.hlsl (ocean G-buffer plan S4), uploaded
    // by raw memcpy: a matrix and two 16-byte rows.
    struct WaterCompositeConstants
    {
        // shaders/shared/water_composite.h (architecture plan R5.3): the fields, once for HLSL and C++.
        using float2 = shader_shared::float2;
        using float3 = shader_shared::float3;
        using float4 = shader_shared::float4;
        using float4x4 = shader_shared::float4x4;
        using uint = shader_shared::uint;
        WATER_COMPOSITE_FIELDS
    };
    static_assert(sizeof(WaterCompositeConstants) == 112,
        "WaterCompositeConstants must stay byte-identical to WaterCompositeCB in "
        "shaders/water_composite_cs.hlsl -- it is uploaded by raw memcpy.");

    template <typename T>
    D3D12_GPU_VIRTUAL_ADDRESS UploadFrameCB(Renderer* renderer, const T& data)
    {
        constexpr UINT kAlign = render::kConstantBufferAlignment;
        const UINT sizeBytes = static_cast<UINT>((sizeof(T) + (kAlign - 1)) & ~(kAlign - 1));
        auto alloc = renderer->GetFrameResource()->AllocDynamic(sizeBytes, kAlign);
        std::memcpy(alloc.cpu, &data, sizeof(T));
        renderer->GetFrameResource()->NoteFilled(alloc); // --upload-ring-check
        return alloc.gpu;
    }

    // W3/W5: the ONE place the wind tail of PerView is filled. The gbuffer and the shadow views
    // must carry identical wind values, or the shadow bends out of step with the tree it belongs to.
    inline void ApplyWind(PerViewCB& vc, const vfx::WindState* wind)
    {
        if (!wind) { return; } // no wind state -> defaults (swayAmp 0 => WindOffset returns 0)
        vc.windTime = wind->time;
        vc.windPrevTime = wind->prevTime;
        vc.windDirXZ.x = wind->windDirXZ.x;
        vc.windDirXZ.y = wind->windDirXZ.y;
        vc.windSwayAmp = wind->swayAmplitude;
        vc.windSwayFreq = wind->swayFrequency;
        vc.windGustMul = wind->gustMul;
        vc.windPrevGustMul = wind->prevGustMul;
    }

    inline D3D12_GPU_VIRTUAL_ADDRESS BuildGBufferViewCB(Renderer* renderer, const Camera& camera,
                                                        const vfx::WindState* wind, const DirectionalLight* light)
    {
        PerViewCB vc{};
        vc.viewProj = camera.GetViewProjMatrix();
        vc.viewProjNoJitter = camera.GetViewProjMatrixNoJitter();
        vc.prevViewProjNoJitter = camera.GetPrevViewProjMatrixNoJitter();
        ApplyWind(vc, wind); // W3: W4's VS reads it for the sway + the prev-position motion vectors
        if (light != nullptr)
        {
            const float3 d = light->GetDirection();
            const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            if (len > 1.0e-6f)
            {
                vc.gbLightToward[0] = -d.x / len;
                vc.gbLightToward[1] = -d.y / len;
                vc.gbLightToward[2] = -d.z / len;
                vc.gbLightToward[3] = 1.0f;
            }
        }
        return UploadFrameCB(renderer, vc);
    }

    // S6: `constBias`/`slopeBias` are NDC, `maxSlope` is a tangent, `clampNear` is a flag. They
    // default to zero so only Pass_CSM has to pass anything -- shore depth, spot and point all get
    // the early-out. Spot/point are excluded on purpose: their bias lives in vsm_sample.hlsli's
    // local-light path (see [[vsm-local-shadow-bias]]) and mixing the two would double it.
    inline D3D12_GPU_VIRTUAL_ADDRESS BuildShadowViewCB(Renderer* renderer, const mat4& lightView, const mat4& lightProj,
                                                       const vfx::WindState* wind,
                                                       float constBias = 0.0f, float slopeBias = 0.0f,
                                                       float maxSlope = 0.0f, float clampNear = 0.0f)
    {
        PerViewCB vc{};
        vc.viewProj = lightView * lightProj; // viewProjNoJitter/prevViewProjNoJitter unused by shadow shaders
        ApplyWind(vc, wind); // W5: the shadow VS sways casters with the SAME params as the gbuffer
        vc.shadowConstBias = constBias;
        vc.shadowSlopeBias = slopeBias;
        vc.shadowMaxSlope  = maxSlope;
        vc.shadowClampNear = clampNear;
        return UploadFrameCB(renderer, vc);
    }

    // Local-light shadow plan S4: a spot / point-face shadow view's resolution (SceneView::shadowRes, its light's UE size),
    // never above the atlas slice; the whole slice for a view without one.
    inline UINT ShadowViewRes(const SceneView& view, UINT slice)
    {
        return (view.shadowRes == 0u) ? slice : std::min<UINT>(view.shadowRes, slice);
    }

    // Local-light shadow plan S1: a SPOT view's depth-pass bias, UE's (ShadowRendering.cpp:2037-2056; CVars :120-130 and
    // :203-208 -- r.Shadow.SpotLightDepthBias 3, SpotLightSlopeDepthBias 3, ShadowMaxSlopeScaleDepthBias 1). UE's
    // constant is 3*512/((MaxZ-MinZ)*Res)*2*ShadowBias of a [0,1] linear depth over the subject range: 1536/Res of its
    // units (cm), 15.36/Res metres -- 3 cm at our 512, whatever the distance -- clamped to 0.1 of the range (:2053).
    // The slope part is that x 3 x ShadowSlopeBias x tan(angle to the light's axis), the tan clamped to 1. Our depth is
    // perspective, so it goes in as world metres with -n*f/(f-n) in the clampNear slot (ApplyShadowDepthBias).
    //
    // Plan S4, the LINEAR depth (render::SpotShadowLinearDepth, drawn with the SHADOW_LINEAR_DEPTH PSOs): the same metres
    // go in as (const, slope, -1 / (f - n), n) -- a negative maxSlope marks the mode (shadow_depth_common.hlsli
    // ShadowLinearDepth; UE's maxSlope for a spot is 1 anyway), and the pass writes (w + bias - n) / (f - n). The texel
    // bias then still biases the receiver alone: the biases are zero, the range is not. `linearDepth` is the PASS's
    // reading of the switch, the same one that picked its PSOs.
    inline D3D12_GPU_VIRTUAL_ADDRESS BuildSpotShadowViewCB(Renderer* renderer, const SceneView& view,
                                                           const vfx::WindState* wind, std::uint32_t atlasRes,
                                                           bool linearDepth)
    {
        const float n = view.zNear, f = view.zFar;
        // The old bias and the TEXEL bias (local_shadow_bias.hlsli) both bias the RECEIVER, not the depth pass.
        const bool depthPassBias = render::g_localShadowBiasUe && !render::LocalShadowTexelBias();
        const float constMetres = depthPassBias ? std::min(15.36f / static_cast<float>(std::max(atlasRes, 1u)) * 2.0f *
                                                               std::max(view.shadowBias.x, 0.0f),
                                                           0.1f * std::max(f - n, 0.0f))
                                                : 0.0f;
        const float slopeMetres = constMetres * 3.0f * std::max(view.shadowBias.y, 0.0f);
        if (linearDepth)
        {
            return BuildShadowViewCB(renderer, view.view, view.proj, wind, constMetres, slopeMetres,
                                     -1.0f / std::max(f - n, 1.0e-4f), n);
        }
        if (!depthPassBias) { return BuildShadowViewCB(renderer, view.view, view.proj, wind); }
        const float k = f > n ? n * f / (f - n) : 0.0f;
        return BuildShadowViewCB(renderer, view.view, view.proj, wind, constMetres, slopeMetres, 1.0f, -k);
    }

    // Plan S4: a POINT cube face's view CB. Its bias is at the receiver (UE's share of the distance, or the texel bias),
    // so the depth pass carries none; on the LINEAR depth (render::PointShadowLinearDepth, the face's
    // SHADOW_LINEAR_DEPTH PSOs) the range goes in as the spot's does: (0, 0, -1 / (f - n), n).
    inline D3D12_GPU_VIRTUAL_ADDRESS BuildPointShadowViewCB(Renderer* renderer, const SceneView& view,
                                                            const vfx::WindState* wind, bool linearDepth)
    {
        if (!linearDepth) { return BuildShadowViewCB(renderer, view.view, view.proj, wind); }
        return BuildShadowViewCB(renderer, view.view, view.proj, wind, 0.0f, 0.0f,
                                 -1.0f / std::max(view.zFar - view.zNear, 1.0e-4f), view.zNear);
    }


    inline D3D12_GPU_VIRTUAL_ADDRESS BuildGlassViewCB(Renderer* renderer, const Camera& camera, const SceneFrameData& frame,
                                                     const float4& fogVolumeParams, const float4& fogVolumeZParams,
                                                      bool glassReflActive, const float4& skyVisParams,
                                                      const std::uint8_t* lightGridFields)
    {
        GlassViewCB vc{};
        // L2: the light grid the glass walks its lamps by -- the frame's, or the one cell over all of them.
        std::memcpy(reinterpret_cast<std::uint8_t*>(&vc) + kGlassViewLightGridOffset, lightGridFields,
                    kGlassViewLightGridBytes);
        vc.view = camera.GetViewMatrix();
        vc.proj = camera.GetProjMatrix();
        vc.viewProj = camera.GetViewProjMatrix();
        vc.viewProjNoJitter = camera.GetViewProjMatrixNoJitter();
        vc.prevViewProjNoJitter = camera.GetPrevViewProjMatrixNoJitter();
        vc.invView = camera.GetInvViewMatrix();
        vc.invProj = camera.GetInvProjMatrix();

        float skyIntensity = 1.0f;
        if (frame.skybox) { skyIntensity = frame.skybox->GetExposure(); }
        vc.camPosSky = float4(camera.GetPosition(), skyIntensity);

        if (frame.dirLight)
        {
            const DirectionalLight& dirLight = *frame.dirLight;
            // P4: the ocean and glass paths compute `sunColor.xyz * sunColor.w`, so handing them
            // the effective colour with a retired 1.0 multiplier is the same product they had.
            // The fill reaches only `LitFoamColor` in the ocean shaders and the glass tint -- the
            // water surface itself has no sky fill at all. See the note in DirectionalLight.h.
            vc.sunDirAmbient = float4(dirLight.GetDirection(), dirLight.GetAmbient());
            vc.sunColorExposure = float4(dirLight.GetEffectiveColor(), dirLight.GetExposure());
        }

        float3 camDir = camera.GetDirection();
        if (camDir.Length() > Math::EPS) { camDir = camDir.Normalized(); }
        else { camDir = float3(0.0f, 0.0f, 1.0f); }
        // P5: w carries the prefiltered sky's mip count so glass can use the shared
        // roughness <-> mip mapping. 0 means this sky has no derivatives and glass keeps its
        // old guess. The slot was documented as unused.
        vc.camDirWS = float4(camDir,
            (frame.skybox && frame.skybox->HasIbl()) ? (float)frame.skybox->GetSpecMips() : 0.0f);

        const float width = static_cast<float>(std::max(renderer->GetRenderWidth(), 1u));
        const float height = static_cast<float>(std::max(renderer->GetRenderHeight(), 1u));
        vc.screenSizeInv = float4(width, height, width > 0.0f ? 1.0f / width : 0.0f, height > 0.0f ? 1.0f / height : 0.0f);

        const auto& deferred = renderer->GetDeferredForFrame();
        const float shadowRes = static_cast<float>(std::max(deferred.shadowRes, 1u));
        const float invShadow = shadowRes > 0.0f ? 1.0f / shadowRes : 0.0f;
        vc.shadowAtlasSizeInv = float4(shadowRes, shadowRes, invShadow, invShadow);

        const SceneFrameData::CascadeData& cascades = frame.cascades;
        vc.shadowBiasNDC = float4(cascades.depthBiasNDC[0], cascades.depthBiasNDC[1], cascades.depthBiasNDC[2], cascades.depthBiasNDC[3]);
        vc.cascadeTexelWS = float4(cascades.cascadeTexelWS[0], cascades.cascadeTexelWS[1], cascades.cascadeTexelWS[2], cascades.cascadeTexelWS[3]);
        vc.cascadeSplitsVS = float4(cascades.splitsVS[0], cascades.splitsVS[1], cascades.splitsVS[2], cascades.splitsVS[3]);
        for (int i = 0; i < 4; ++i)
        {
            vc.cascadeScaleBias[i] = float4(cascades.atlasScale[i].x, cascades.atlasScale[i].y, cascades.atlasBias[i].x, cascades.atlasBias[i].y);
            vc.lightViewProj[i] = cascades.lightView[i] * cascades.lightProj[i];
        }

        const float spotRes = static_cast<float>(std::max(deferred.spotShadowRes, 1u));
        const float invSpot = spotRes > 0.0f ? 1.0f / spotRes : 0.0f;
        vc.spotShadowInfo = float4(spotRes, spotRes, invSpot, invSpot);

        const float pointCount = frame.lightManager ? static_cast<float>(frame.lightManager->PointLights().size()) : 0.0f;
        const float spotCount = frame.lightManager ? static_cast<float>(frame.lightManager->GetSpotLightCount()) : 0.0f;
        // z = traced glass reflections active (SSR/RT); w = skybox surface
        // reflection enabled (SkyOnly/SSR/RT, but not None).
        const bool skySpecularActive = frame.settings.reflectionSource != ReflectionSource::None;
        vc.lightCounts = float4(pointCount, spotCount,
            glassReflActive ? 1.0f : 0.0f,
            skySpecularActive ? 1.0f : 0.0f);

        // Step 21: VSM sampling for glass — on when the gate is on and the pool is allocated.
        const bool vsmOn = render::VsmActive() && frame.vsm && frame.vsm->IsAllocated();
        // .z = the depth-bias floor, texels -> NDC (same conversion as the lighting CB: a level's
        // depth range is 500x its side, virtual res 16384, both scale with the side). .w = level 0's number.
        vc.vsmParams = float4(vsmOn ? 1.0f : 0.0f, vsm::LocalRefDist(), // plan S10e: the dynamic-resolution bias
                              vsm::g_clipmapDepthBiasFloorTexels / (vsm::ClipmapRangeMultiple() * (float)vsm::kClipmapVirtualRes),
                              static_cast<float>(vsm::g_clipmapFirstLevel));
        // Step 24f: directional clipmap for glass (matches lighting_cs). Same tunables + level viewProjs.
        // .y carries the SAME scaled value the lighting CB gets (UE divide by 1000 on the CPU);
        // .w = the per-level depth-bias decay (see VsmClipmapShadow).
        vc.clipmapParams = float4(static_cast<float>(vsm::g_clipmapFirstLevel), vsm::g_clipmapNormalBias * 0.001f,
                                  vsm::ClipmapDepthBiasNdc(), vsm::g_clipmapDepthBiasDecay);
        vc.smrtParams = float4((float)vsm::g_smrtRayCount, (float)vsm::g_smrtSamplesPerRay,
                               vsm::g_smrtRayLengthScale, vsm::g_smrtExtrapolateMaxSlope);
        vc.smrtParams2 = float4(std::sin(0.5f * vsm::g_smrtSourceAngleDeg * 3.14159265f / 180.0f),
                                vsm::g_smrtTexelDitherScale, vsm::g_clipmapFrameBias,
                                (float)frame.smrtFrameIndex);
        // S15: non-zero makes glass overwrite the cascade fields of CsmParams from the partition
        // buffer, exactly as lighting_cb.hlsli's MakeCsmParams does. Glass MUST agree with the
        // geometry beside it -- that disagreement is what S3 existed to remove.
        vc.csmSdsmParams = float4(frame.sdsm ? (float)frame.sdsm->FrameParams().partitions : 0.0f,
                                  0.0f, 0.0f, 0.0f);
        // Glass refraction through a glass shell (glass.hlsl GlassRefractedUv): its wall, and only
        // with the opaque depth copy it lands on (t18 of a glass material slot); y = 1 with the copy, so a
        // material's own wall ("glassWall") works under any frame's.
        const bool glassDepthCopy = renderer->GetDeferredForFrame().depthCopySRV.ptr != 0;
        vc.glassRefraction = float4(glassDepthCopy ? std::max(frame.settings.glassWallThickness, 0.0f) : 0.0f,
                                    glassDepthCopy ? 1.0f : 0.0f, 0.0f, 0.0f);
        // Plan S: the RT sky visibility occludes a glass slot's sky fill and reflection (t19, the opaque
        // scene's bent normal behind the glass); lighting's own gate and strengths.
        vc.glassSkyVis = skyVisParams;
        if (frame.clipmapViews)
        {
            for (size_t i = 0; i < vsm::kNumClipmapLevels && i < frame.clipmapViews->size(); ++i)
            {
                const SceneView& cv = (*frame.clipmapViews)[i];
                vc.clipmapViewProj[i] = cv.view * cv.proj;
            }
            // P16.16: built from level 0; the gradient it feeds is a ratio in which the level's
            // extent cancels, so one matrix serves them all. Same construction as UE's
            // CalcTranslatedWorldToShadowUVNormalMatrix.
            vc.clipmapUvNormal = vsm::CalcClipmapUvNormalMatrix(vc.clipmapViewProj[0]);
        }

        // P16.1: glass draws in the transparent pass, after compose, so compose's scaling never
        // reaches it and it applies the factor itself -- and its refraction tap reads the opaque
        // scene copy, which already has the factor on it. Both halves live in glass.hlsl.
        // y: the sun disc's angular radius (rad) -- glass lights the sun as UE's sphere light, as lighting_cs;
        // z: its soft radius (UE SoftSourceRadius).
        vc.preExposureParams = float4(render::g_preExposure,
                                      frame.dirLight ? frame.dirLight->GetSunHalfApexRadians() : 0.0f,
                                      frame.dirLight ? frame.dirLight->GetSoftSourceRadius() : 0.0f, 0.0f);
        // Volumetric fog plan A5: the volume the opaque compose samples, and the analytic medium
        // packed by the SAME function compose uses -- glass and particles sit in the sand's air.
        vc.fogVolumeParams = fogVolumeParams;
        vc.fogVolumeZParams = fogVolumeZParams;
        {
            const HeightFogPacked fog = PackHeightFog(frame.settings.heightFog, frame.dirLight != nullptr,
                frame.dirLight ? frame.dirLight->GetOuterSpaceLuminance() : 0.0f);
            vc.fogParams0 = fog.params0;
            vc.fogParams1 = fog.params1;
            vc.fogParams2 = fog.params2;
            vc.fogInscatter = fog.inscatter;
            vc.fogSunDirectional = fog.sunDirectional;
        }
        // S8: glass must filter cascades exactly like the geometry beside it (that is what S3 was for).
        const CascadeShadowConfig* csmCfg = frame.cascadeConfig;
        vc.csmFilterMode = float4(static_cast<float>(csmCfg ? csmCfg->filterMode : 1u),
                                  csmCfg ? csmCfg->csmReceiverBias : 0.9f,
                                  csmCfg ? (csmCfg->shadowFilterSharpen * 7.0f + 1.0f) : 1.0f,
                                  (csmCfg && !csmCfg->pcfOverBlurCorrection) ? 0.0f : 1.0f);
        // S10 rides the three spare slots of glass's existing float4 (see glass.hlsl).
        vc.csmFilterParams = float4(cascades.splitsVS[SceneFrameData::kCascades],
                                    csmCfg ? csmCfg->blendFraction : 0.1f,
                                    csmCfg ? csmCfg->distanceFadeFraction : 0.1f,
                                    csmCfg ? csmCfg->normalBiasInTexels : 1.0f);

        return UploadFrameCB(renderer, vc);
    }
}
