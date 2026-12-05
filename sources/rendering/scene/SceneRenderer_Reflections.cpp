// R2 (docs/scene_renderer_refactor_plan.md): reflections in all their variants: SSR, RT, glass, the blur/resolve chain, the ocean plane.
//
// Moved out of SceneRenderer.cpp VERBATIM — same class, same methods, one subject per
// file. The include block is the one the original file carries; trimming it per TU is
// deliberately NOT part of this step, because an unused include is not a defect and a
// trimmed one is a second thing to review.

#include "rendering/scene/SceneRenderer.h"
#include "shaders/shared/shader_types.h" // R5.1: the C++ / HLSL shared layout
#include "core/logging/Log.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <fstream>
#include <DirectXPackedVector.h> // P8C-2o: the kernel is FP16 on disk
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "rhi/GpuAlloc.h" // --upload-ring-check's readback of the RT constants
#include "rendering/core/RenderConstants.h"

#include "rendering/view/Camera.h"
#include "rendering/debug/DebugDraw.h"
#include "core/Helpers.h" // GetTimeSeconds (P2 adaptation delta)
#include "core/diagnostics/DiagPaths.h" // P8C-2o kernel survey verdict
#include "rendering/core/ComputeDispatch.h"
#include "rendering/core/Renderer.h"
#include "rhi/FrameResource.h" // R23.3: no longer through Renderer.h
#include "rendering/core/RenderGraph.h"
#include "rendering/core/RenderPass.h"
#include "rendering/renderables/GBufferRenderable.h" // per-slot RT materials (B3 follow-up)
#include "rendering/renderables/RenderableObject.h"
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/VirtualShadowMap.h"
#include "ocean/OceanSimulation.h"
#include "rendering/core/PhotographicSettings.h" // P16.1 pre-exposure
#include "rendering/core/UploadBatch.h" // the ghost sprite sheet is uploaded once, lazily
#include "ocean/OceanRenderable.h" // caustics: flipbook SRV + water level + shared clock
#include "rendering/wind/WindState.h" // W3: fold WindState into the gbuffer per-view CB
#include "core/task/TaskSystem.h"
#include "text/TextManager.h"
#include "core/profiling/Profiler.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/containers/inl_vector.h"

// R1 (docs/scene_renderer_refactor_plan.md): the helpers every pass body uses moved to an
// INTERNAL header, verbatim, so the bodies can be split across translation units. The
// using-directive keeps every call site spelled exactly as it was.
#include "rendering/scene/SceneRenderInternal.h"
#include "shaders/shared/reflection_pyramid.h" // ReflectionPyramidConstants's fields, once (R5.3)
#include "shaders/shared/reflection_glossy.h" // ReflectionGlossyConstants's fields, once (R5.3)
#include "shaders/shared/sky_visibility.h" // SkyVisConstants's fields, once (R5.3)
#include "shaders/shared/rt_reflect.h" // RtReflectConstants's fields, once (R5.3)
#include "rendering/lighting/WorldLightGrid.h" // L8: the tail of the RT constants, the consumers' counters

#include "rendering/streaming/TextureStreaming.h" // A2: Main_TextureStreaming builder
#include <cmath>
#include <string_view>
#include "rendering/lighting/Skybox.h"
#include "rendering/lighting/DirectionalLight.h"
#include <initializer_list>
#include "rendering/shadows/LocalShadowCache.h" // local-light plan S7
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/scene/SkyOcclusionMap.h" // plan S's fallback without RT
#include "rendering/visibility/OcclusionHistory.h" // occlusion plan S3a: the query plan the pass draws
#include "rendering/visibility/HzbOcclusionTester.h" // occlusion plan S3b: the tester Main_VisTest runs
#include "rendering/core/GpuIdlePoint.h" // R8.2: the features' Reconcile
#include <optional>
using namespace scene_internal;

// ---- the SSR constant fills + Pass_ScreenSpaceReflections ----
void SceneRenderer::FillSsrHzbConstants(Renderer* renderer, SsrPassConstants& c) const
{
    const auto& D = renderer->GetDeferredForFrame();
    // The FURTHEST chain, which is built on every frame -- so this is really just "does the pyramid
    // exist", and the fallback to the log march only ever fires before the first build.
    const bool ready = D.hzb.Get() != nullptr && D.hzbSRV.ptr != 0 && D.hzbMips > 0u;
    c.useHzb = ready ? 1u : 0u;
    c.hzbMipCount = std::max(1u, D.hzbMips);
    c.hzbSize = float2(static_cast<float>(D.hzbWidth), static_cast<float>(D.hzbHeight));
    c.hzbInvSize = float2(D.hzbWidth > 0u ? 1.0f / static_cast<float>(D.hzbWidth) : 0.0f,
                          D.hzbHeight > 0u ? 1.0f / static_cast<float>(D.hzbHeight) : 0.0f);
}

void SceneRenderer::FillSsrUeConstants(SsrPassConstants& c, bool useRoughnessTexture) const
{
    const UeSsrSettings& s = frame_->settings.ssrUe;
    const ResolvedUeSsrSettings r = ResolveUeSsrSettings(s);
    c.ueNumSteps = r.numSteps;
    c.ueNumRays = r.numRays;
    c.ueGlossyRays = r.glossyRays;
    c.ueIntensity = r.intensity;
    c.ueRoughnessMaskScale = r.roughnessMaskScale;
    c.ueUseRoughnessTexture = useRoughnessTexture && s.useSurfaceRoughness ? 1u : 0u;
    c.ueRoughnessOverride = std::clamp(s.roughnessOverride, 0.0f, 1.0f);
}

void SceneRenderer::FillSsrReprojectionConstants(const Camera& camera, SsrPassConstants& c) const
{
    // Row-vector convention, matching UE's View.ClipToPrevClip transform:
    // current clip -> current view -> world -> previous view -> previous clip.
    c.clipToPrevClip = camera.GetInvProjMatrix() * camera.GetInvViewMatrix() *
        camera.GetPrevViewMatrix() * camera.GetPrevProjMatrix();
    c.sceneColorHistoryValid = ssrSceneColorHistoryValid_ ? 1u : 0u;
    // P16.1: the history was written with LAST frame's factor, not this one's. They differ only
    // while the exposure is moving, which is exactly when a reflection would otherwise flicker.
    c.invPrevPreExposure = 1.0f / std::max(prevPreExposure_, 1.0e-8f);
    c.preExposure = preExposure_; // P16.8: the multi-ray compression runs in pre-exposed space

    // Whether the history is being read AT ALL, in the log. Only the UE march resolves its hits
    // from the history; the default LogMarch takes its colour from the light target and never
    // touches the line above. Without this an A/B that exercised neither would look like a clean
    // result, which is exactly the shape of a verification that proves nothing.
    {
        const bool ueMarch = frame_ && frame_->settings.ssrTechnique == SsrTechnique::UeHzb;
        char msg[192];
        std::snprintf(msg, sizeof(msg),
                      "[p16] ssr scene-colour history %s   prevPreExposure ~2^%.0f\n",
                      (ueMarch && c.sceneColorHistoryValid != 0u)
                          ? "READ (hits are pre-exposed, undone in-shader)"
                          : "not read (hits come from the light target)",
                      std::floor(std::log2(std::max(prevPreExposure_, 1.0e-8f))));
        // One record per DISTINCT (quantised) state, not one per frame; used to ride the
        // barrier-diagnostics sink's text dedupe, now the callsite's own (logging plan L6).
        LOG_INFO_ONCE_PER_MESSAGE(logging::LogCategory::Render, "{}", msg);
    }
}

void SceneRenderer::Pass_ScreenSpaceReflections(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    //return;
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassReflectionSource);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point);

        auto ssrMaterial = resources_.GetSsrMaterial();
        const UINT cbSize = resources_.GetSsrCBSizeBytes();
        if (!ssrMaterial || cbSize == 0)
        {
            break;
        }

        SsrPassConstants constants{};
        const mat4& view = camera.GetViewMatrix();
        const mat4& proj = camera.GetProjMatrix();
        const mat4& invView = camera.GetInvViewMatrix();
        const mat4& invProj = camera.GetInvProjMatrix();
        const float zNear = camera.GetZNear();
        const float zFar = camera.GetZFar();
        constants.view = view;
        constants.proj = proj;
        constants.invView = invView;
        constants.invProj = invProj;
        constants.depthA = zNear / (zNear - zFar);
        constants.depthB = (zNear * zFar) / (zFar - zNear);
        constants.zNear = zNear;
        constants.zFar = zFar;
        constants.screenSize = float2(static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()));
        constants.invScreenSize = float2(
            constants.screenSize.x > 0.0f ? 1.0f / constants.screenSize.x : 0.0f,
            constants.screenSize.y > 0.0f ? 1.0f / constants.screenSize.y : 0.0f);
        constants.technique = static_cast<uint32_t>(frame_->settings.ssrTechnique);
        constants.frameIndexMod8 = static_cast<uint32_t>(renderer->GetTotalFrameNumber() & 7ull);
        FillSsrHzbConstants(renderer, constants);
        FillSsrUeConstants(constants, true);
        FillSsrReprojectionConstants(camera, constants);

        const auto& P = renderer->GetDeferredForPrevFrame();
        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() };
        RecordComputeDispatch(renderer, t.cl, ssrMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteSsrConstants(constants, dest); },
            // t0 Light, t1 GB1, t2 march depth, t3 origin depth (==t2), t4 HZB,
            // t5 previous full-HDR SceneColor, t6 current motion vectors, t7 GB0 roughness.
            { D.lightSRV, D.gbSRV[1], D.depthSRV, D.depthSRV, D.hzbSRV,
              P.sceneSRV, D.gbSRV[3], D.gbSRV[0] },
            { D.reflectionUAV },                           // u0 output
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            renderer->GetReflectionTextureWidth(), renderer->GetReflectionTextureHeight(),
            D.reflection.Get());
    } while (false);
    ctx.EndCL(t);
}

// Matches the `Probe` cbuffer in rt_reflections_cs.hlsl (row-major; 4x mat4,
// then light params, then bindless descriptor indices).

// ---- RT reflections + the two glass paths ----
namespace {
struct RtReflectConstants
{
    // shaders/shared/rt_reflect.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float3 = shader_shared::float3;
    using float4 = shader_shared::float4;
    using float4x4 = shader_shared::float4x4;
    using uint = shader_shared::uint;
    using uint4 = shader_shared::uint4;
    RT_REFLECT_FIELDS
};
// L8: the tail is WORLD_LIGHT_GRID_FIELDS (SceneRenderer::WriteWorldLightGrid writes it whole).
static_assert(offsetof(RtReflectConstants, wlgBoxMin) + WorldLightGrid::kConstantsBytes == sizeof(RtReflectConstants),
              "RtReflectConstants ends with WORLD_LIGHT_GRID_FIELDS");
static_assert(offsetof(RtReflectConstants, wlgBoxMin) % 16u == 0u, "WORLD_LIGHT_GRID_FIELDS start a cbuffer row");

// The reflections' scene slots past the trace's 0-12 (BindlessTable kScenePerFrame): the sky payload the trace
// writes (46) and the resolve reads (47), the sky visibility the resolve (48) and the glass dispatch (49) read.
constexpr UINT kRtSlotPayloadSkyUav = 46;
constexpr UINT kRtSlotPayloadSkySrv = 47;
constexpr UINT kRtSlotSkyVisResolve = 48;
constexpr UINT kRtSlotSkyVisGlass = 49;

// --upload-ring-check: the RT reflection dispatches' constants AS THE GPU READ THEM -- copied right after each
// dispatch in its own list into a readback, compared with what the CPU wrote once the slot comes round again (its
// fence passed in BeginFrame). GBV once reported these dispatches reading descriptor indices 117 and 1 where the CPU
// had written 12302 and 12311 (id=939 / id=940, 2026-11-07): this says whether the GPU saw other bytes or the layer
// reported something the constants never held.
enum RtCbKind : int { kRtCbTrace = 0, kRtCbResolve = 1, kRtCbGlass = 2, kRtCbKinds = 3 };
struct RtCbGpuProbe
{
    std::mutex lock;
    ComPtr<ID3D12Resource> readback;
    const std::uint8_t* mapped = nullptr;
    RtReflectConstants written[render::kFrameCount][kRtCbKinds] = {};
    std::uint64_t frame[render::kFrameCount][kRtCbKinds] = {};
    bool pending[render::kFrameCount][kRtCbKinds] = {};
    std::uint64_t matched = 0;
    std::uint64_t differed = 0;
};
RtCbGpuProbe g_rtCbProbe;
constexpr UINT kRtCbStride = 512u;
static_assert(sizeof(RtReflectConstants) <= kRtCbStride, "a probe slot holds one RtReflectConstants");

UINT64 RtCbProbeOffset(UINT frameIndex, RtCbKind kind)
{
    return (static_cast<UINT64>(frameIndex) * kRtCbKinds + static_cast<UINT64>(kind)) * kRtCbStride;
}

// The copy into (frameIndex, kind) is done (its slot's fence passed): compare it with what the CPU wrote. Lock held.
void CompareRtCbProbe(UINT frameIndex, RtCbKind kind)
{
    static const char* const kNames[kRtCbKinds] = { "RTTrace", "RTResolve", "GlassReflections" };
    if (!g_rtCbProbe.pending[frameIndex][kind] || !g_rtCbProbe.mapped)
    {
        return;
    }
    g_rtCbProbe.pending[frameIndex][kind] = false;
    const std::uint8_t* seen = g_rtCbProbe.mapped + RtCbProbeOffset(frameIndex, kind);
    const auto* wrote = reinterpret_cast<const std::uint8_t*>(&g_rtCbProbe.written[frameIndex][kind]);
    if (std::memcmp(seen, wrote, sizeof(RtReflectConstants)) == 0)
    {
        ++g_rtCbProbe.matched;
        return;
    }
    ++g_rtCbProbe.differed;
    std::string words;
    int differ = 0;
    for (std::size_t w = 0; w + 4u <= sizeof(RtReflectConstants); w += 4u)
    {
        std::uint32_t a = 0u;
        std::uint32_t b = 0u;
        std::memcpy(&a, wrote + w, 4u);
        std::memcpy(&b, seen + w, 4u);
        if (a != b && differ++ < 12)
        {
            char text[48];
            std::snprintf(text, sizeof(text), " +%zu:%08x->%08x", w, a, b);
            words += text;
        }
    }
    LOG_ERROR(logging::LogCategory::RenderRhi,
              "rt constants: frame {} {} -- the GPU read other bytes than the CPU wrote ({} words differ):{}",
              g_rtCbProbe.frame[frameIndex][kind], kNames[kind], differ, words);
}

// render::g_uploadRingCheckShutdownHook, at Renderer::Shutdown with the GPU idle: the last copies, the verdict, the
// readback released (it must not outlive the device: the exit report would count it alive).
void ShutdownRtCbProbe()
{
    std::lock_guard<std::mutex> lock(g_rtCbProbe.lock);
    for (UINT f = 0; f < render::kFrameCount; ++f)
    {
        for (int k = 0; k < kRtCbKinds; ++k)
        {
            CompareRtCbProbe(f, static_cast<RtCbKind>(k));
        }
    }
    if (g_rtCbProbe.differed != 0u)
    {
        LOG_ERROR(logging::LogCategory::RenderRhi, "rt constants as the GPU read them: {} matched, {} differed",
                  g_rtCbProbe.matched, g_rtCbProbe.differed);
    }
    else
    {
        LOG_INFO(logging::LogCategory::RenderRhi, "rt constants as the GPU read them: {} matched, {} differed",
                 g_rtCbProbe.matched, g_rtCbProbe.differed);
    }
    if (g_rtCbProbe.readback)
    {
        g_rtCbProbe.readback->Unmap(0, nullptr);
        g_rtCbProbe.mapped = nullptr;
        g_rtCbProbe.readback.Reset();
    }
}

void ProbeRtConstantsOnGpu(Renderer* renderer, ID3D12GraphicsCommandList* cl, UINT frameIndex, RtCbKind kind,
                           const FrameResource::DynamicAlloc& cb, const RtReflectConstants& c)
{
    if (!render::g_rtConstantsProbe || cb.resource == nullptr || frameIndex >= render::kFrameCount)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_rtCbProbe.lock);
    const UINT64 at = RtCbProbeOffset(frameIndex, kind);
    // The slot came round: BeginFrame waited for its fence, so the copy recorded kFrameCount frames ago is done.
    CompareRtCbProbe(frameIndex, kind);
    if (!g_rtCbProbe.readback)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(render::kFrameCount) * kRtCbKinds * kRtCbStride;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc = { 1, 0 };
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(gpu::CreateCommittedResource(renderer->GetDevice(), &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::Reflect,
                                                L"Diag.RtConstantsReadback",
                                                IID_PPV_ARGS(g_rtCbProbe.readback.ReleaseAndGetAddressOf()))))
        {
            return;
        }
        void* p = nullptr;
        if (FAILED(g_rtCbProbe.readback->Map(0, nullptr, &p)))
        {
            g_rtCbProbe.readback.Reset();
            return;
        }
        g_rtCbProbe.mapped = static_cast<const std::uint8_t*>(p);
        render::g_uploadRingCheckShutdownHook = &ShutdownRtCbProbe;
    }
    cl->CopyBufferRegion(g_rtCbProbe.readback.Get(), at, cb.resource, cb.offset, sizeof(RtReflectConstants));
    g_rtCbProbe.written[frameIndex][kind] = c;
    g_rtCbProbe.frame[frameIndex][kind] = renderer->GetTotalFrameNumber();
    g_rtCbProbe.pending[frameIndex][kind] = true;
    if (render::g_uploadRingCheckSelftest && kind == kRtCbResolve && renderer->GetTotalFrameNumber() == 3u)
    {
        // --upload-ring-check=selftest, end to end: a word the shader never reads (the last pad) changed behind the
        // copy's back. The GPU's copy must differ from what was written, and the seal must see the filled block move.
        auto* pad = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(cb.cpu) +
                                                     offsetof(RtReflectConstants, _rtPad7));
        *pad ^= 0xFFFFFFFFu;
        LOG_INFO(logging::LogCategory::RenderRhi,
                 "rt constants self-test: frame 3's RTResolve pad changed after the copy was recorded; the GPU's copy "
                 "and the seal must both report it");
    }
}

} // namespace

// Gather-then-shade split, GATHER phase (async-compute prep). Traversal + the full hit shading
// EXCEPT the lit-HDR screen sample, into the payload pair (radiancePart + mode, reuse uv).
// Everything this pass reads -- TLAS, depth, gb1, the bindless table, the sky cubes, the
// spot/point light buffers (CPU-filled in EnsureFrameResources, no longer by the lighting
// passes) -- exists before the shadow/lighting passes run. That is the whole point: when the
// async-compute plan lands, THIS pass moves to the compute queue and overlaps VsmPageRender +
// lighting; the cross-queue edge to Pass_BuildAS must then be an EXPLICIT fence, because the
// AS buffers bypass the barrier compile (undeclared reads generate no cross-queue edge).
void SceneRenderer::Pass_RTTrace(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassRTTrace);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point); // depth/gb1 -> NPS, payload pair -> UAV

        auto traceMaterial = resources_.GetRtTraceMaterial();
        const UINT frameIndex = renderer->GetCurrentFrameIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE tlasSrv = rtAs_.Manager().TlasSrvCpu(frameIndex);
        Skybox* skybox = frame_->skybox;
        // The SAME gate as Pass_RTResolve, deciding from the SAME state (Pass_BuildAS recorded
        // before both, per mtDeps): either both dispatch or neither does, so the resolve can
        // never consume a payload the trace did not write this frame.
        if (!traceMaterial || !rtAs_.Bindless().FrameReady(frameIndex) || tlasSrv.ptr == 0 ||
            rtAs_.Manager().TlasInstanceCount(frameIndex) == 0 || !frame_->dirLight || !skybox)
        {
            break; // no usable TLAS/bindless/light/skybox: the resolve breaks too
        }

        // Scene slots: reflections own 0-12 (the resolve uses 1/4/11/12; debug starts at 13).
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 0, tlasSrv);     // TLAS
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 2, D.gbSRV[1]);  // GB1 (normal)
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 3, D.depthSRV);  // Depth
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 5, skybox->EnvironmentSrv()); // skybox cube
        const bool haveSkyIrradiance = skybox->HasIbl();
        if (haveSkyIrradiance)
        {
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 8, skybox->IrradianceSrv());
        }
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 9, D.rtPayloadUAV);    // payload radiance+mode
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 10, D.rtPayloadUvUAV); // payload reuse uv
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kRtSlotPayloadSkyUav, D.rtPayloadSkyUAV); // an off-screen hit's sky

        // Spot/point light buffers -- filled on the CPU in EnsureFrameResources, so this pass
        // does NOT depend on the lighting passes for them.
        LightManager* lm = frame_->lightManager;
        const UINT spotCount = lm ? static_cast<UINT>(lm->GetSpotLightCount()) : 0u;
        const UINT pointCount = lm ? static_cast<UINT>(lm->PointLights().size()) : 0u;
        const D3D12_CPU_DESCRIPTOR_HANDLE spotSrv = lm ? lm->GetSpotLightSrv(frameIndex) : D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
        const D3D12_CPU_DESCRIPTOR_HANDLE pointSrv = lm ? lm->GetPointLightSrv(frameIndex) : D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
        const bool haveSpots = spotCount > 0u && spotSrv.ptr != 0;
        const bool havePoints = pointCount > 0u && pointSrv.ptr != 0;
        if (haveSpots)  { rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 6, spotSrv); }
        if (havePoints) { rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 7, pointSrv); }

        RtReflectConstants c{};
        const float zNear = camera.GetZNear();
        const float zFar = camera.GetZFar();
        c.view = camera.GetViewMatrix();
        c.proj = camera.GetProjMatrix();
        c.invView = camera.GetInvViewMatrix();
        c.invProj = camera.GetInvProjMatrix();
        const DirectionalLight& dl = *frame_->dirLight;
        c.sunDirWS = dl.GetDirection();
        c.ambientIntensity = dl.GetAmbient();
        c.lightRgb = dl.GetEffectiveColor(); // P4: sun intensity folded in, see lighting_cs
        c.sunAngularRadius = dl.GetSunHalfApexRadians(); // UE's sphere light, as lighting_cs
        c.sunSoftRadius = dl.GetSoftSourceRadius();
        c.exposure = dl.GetExposure();
        c.depthA = zNear / (zNear - zFar);
        c.depthB = (zNear * zFar) / (zFar - zNear);
        c.outWidth = renderer->GetReflectionTextureWidth();
        c.outHeight = renderer->GetReflectionTextureHeight();
        c.tlasIndex = rtAs_.Bindless().SceneIndex(frameIndex, 0);
        c.lightIndex = 0; // the one input this phase must NOT touch -- rt_resolve's alone
        c.gb1Index = rtAs_.Bindless().SceneIndex(frameIndex, 2);
        c.depthIndex = rtAs_.Bindless().SceneIndex(frameIndex, 3);
        c.screenDepthIndex = c.depthIndex; // opaque: primary == on-screen depth
        c.alphaMissKeep = std::clamp(frame_->settings.rtAlphaMissKeep, 0.0f, 1.0f);
        c.alphaMode = std::min(frame_->settings.rtAlphaMode, 2u);
        c.rayGeometricNormal = frame_->settings.reflectionGeometricNormal ? 1u : 0u;
        // FROZEN dither, by measurement (ssr_bronze_palms, resolved frame-to-frame boil in the
        // mirror band): fill 0 = 0.41; fill 0.15 re-rolled per frame = 0.74; re-rolled once per
        // EMA time constant = 1.25 (coherent drift is the WORST case for the resolve); frozen =
        // 0.43. A static pattern realises the coverage inflation spatially, adds no dance at all,
        // and the EMA has nothing to chase. The seed still reaches the shader so a future
        // animated-dither experiment only touches this line.
        c.frameSeed = 0u;
        c.reflectionUavIndex = 0;
        c.skyboxIndex = rtAs_.Bindless().SceneIndex(frameIndex, 5);
        c.skyboxIntensity = skybox->GetExposure();
        c.skyIrradianceIndex = haveSkyIrradiance ? rtAs_.Bindless().SceneIndex(frameIndex, 8) : 0u;
        c.skyIrradianceScale = skybox->GetExposure() * dl.GetSkyFillIntensity();
        c.groundAlbedoRgb = dl.GetGroundAlbedo();
        c.geomInfoIndex = rtAs_.Bindless().GeomInfoIndex(frameIndex);
        c.spotLightIndex = rtAs_.Bindless().SceneIndex(frameIndex, 6);
        c.spotCount = haveSpots ? spotCount : 0u;
        c.pointLightIndex = rtAs_.Bindless().SceneIndex(frameIndex, 7);
        c.pointCount = havePoints ? pointCount : 0u;
        c.payloadRadianceIndex = rtAs_.Bindless().SceneIndex(frameIndex, 9);
        c.payloadUvIndex = rtAs_.Bindless().SceneIndex(frameIndex, 10);
        c.payloadSkyIndex = rtAs_.Bindless().SceneIndex(frameIndex, kRtSlotPayloadSkyUav);
        // L8: an off-screen hit walks the lamps of its world grid cell (the grid permutation), or every lamp (the one
        // without the grid's branch: lights.worldGrid 0, or a grid not built from these lamps).
        const bool worldGrid = WriteWorldLightGrid(reinterpret_cast<std::uint8_t*>(&c.wlgBoxMin), WorldLightGrid::kConsumerRt,
                                                   frameIndex, c.pointCount, c.spotCount, 0u);
        const std::shared_ptr<Material> gridMaterial = worldGrid ? resources_.GetRtTraceMaterial(true) : nullptr;
        const Material& trace = gridMaterial ? *gridMaterial : *traceMaterial;

        auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(RtReflectConstants), render::kConstantBufferAlignment);
        std::memcpy(cb.cpu, &c, sizeof(c));
        renderer->GetFrameResource()->NoteFilled(cb); // --upload-ring-check

        // Bespoke bindless dispatch (binds the persistent heap, not the frame heap).
        ID3D12DescriptorHeap* heaps[] = { rtAs_.Bindless().Heap() };
        t.cl->SetDescriptorHeaps(1, heaps);
        t.cl->SetComputeRootSignature(trace.GetRootSignature());
        t.cl->SetPipelineState(trace.GetPipelineState());
        t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
        const UINT gx = (c.outWidth + 7u) / 8u;
        const UINT gy = (c.outHeight + 7u) / 8u;
        if (gx > 0 && gy > 0)
        {
            t.cl->Dispatch(gx, gy, 1);
        }
        ProbeRtConstantsOnGpu(renderer, t.cl, frameIndex, kRtCbTrace, cb, c); // --upload-ring-check
        // No UAV barrier here: the resolve declares the payload pair NON_PIXEL_SHADER_RESOURCE,
        // and the compiled UAV->NPS transition at its point is the write/read sync.

        // Restore the frame heap for whatever shares or follows this command list.
        renderer->BindDescriptorHeaps(t.cl);
    } while (false);
    ctx.EndCL(t);
}

// ---- Interior lighting plan S: the RT sky visibility ----
namespace {
// Mirrors `cbuffer SkyVisibility` in rt_sky_visibility_cs.hlsl (row-major; three matrices, then rows of 4). One block
// for both entry points: CSTrace (this frame's rays -> skyVisRaw) and CSAccumulate (the spatial step on them, then the
// history -> the accumulation and the target).
struct SkyVisConstants
{
    // shaders/shared/sky_visibility.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float4x4 = shader_shared::float4x4;
    using uint = shader_shared::uint;
    SKY_VISIBILITY_FIELDS
};
static_assert(sizeof(SkyVisConstants) == 3 * 64 + 7 * 16, "SkyVisConstants mirrors rt_sky_visibility_cs.hlsl");

// Bindless scene slots of this pass (BindlessTable kScenePerFrame = 61): reflections own 0-12 and 46-49, the
// debug view 13-16, the glass dispatch 17-25, the world light grid 56-60 (L8). Its own copies of the TLAS / GB1 /
// depth, because the reflection trace (which writes 0/2/3) does not run when reflections are not RT.
constexpr UINT kSkyVisSlotUav = 26;
constexpr UINT kSkyVisSlotHistory = 27;
constexpr UINT kSkyVisSlotVelocity = 28;
constexpr UINT kSkyVisSlotTlas = 29;
constexpr UINT kSkyVisSlotGb1 = 30;
constexpr UINT kSkyVisSlotDepth = 31;
// This frame's rays (skyVisRaw: CSTrace writes 52, CSAccumulate reads 40) and the target CSAccumulate writes (41).
// The GI trace owns 32-39.
constexpr UINT kSkyVisSlotRaw = 40;
constexpr UINT kSkyVisSlotTarget = 41;
constexpr UINT kSkyVisSlotRawUav = 52;
// This frame's accumulation as an SRV: the A/B's CSFilterHistory gathers it (`skyVis.filterFirst:0`).
constexpr UINT kSkyVisSlotAccum = 53;
// The accumulated-frame counts (Lumen's NumFramesAccumulated): this frame's written, last frame's read.
constexpr UINT kSkyVisSlotCountUav = 50;
constexpr UINT kSkyVisSlotCountHistory = 51;
} // namespace

Math::float4 SceneRenderer::SkyVisShaderParams() const
{
    const SceneRenderSettings& s = frame_->settings;
    // w: skyVis.debug 2 -- lighting shows the sky visibility alone, a gray (the estimator's noise without textures);
    // 3 -- the same at one times it.
    return Math::float4(SkyVisApplied() ? 1.0f : 0.0f, std::clamp(s.skyVisDiffuse, 0.0f, 1.0f),
                        std::clamp(s.skyVisSpecular, 0.0f, 1.0f),
                        s.skyVisDebug >= 2u ? static_cast<float>(s.skyVisDebug) : 0.0f);
}

void SceneRenderer::Pass_SkyVis(Renderer* renderer, RenderGraphPassContext ctx, const Camera& camera,
                                const SkyVisChain& chain)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassSkyVis);
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        renderer->EmitPoint(t.cl, chain.point); // inputs -> NPS, the target -> UAV

        auto material = resources_.GetSkyVisMaterial();
        auto accumulateMaterial = resources_.GetSkyVisAccumulateMaterial();
        auto filterHistoryMaterial = resources_.GetSkyVisFilterHistoryMaterial();
        const UINT frameIndex = renderer->GetCurrentFrameIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE tlasSrv = rtAs_.Manager().TlasSrvCpu(frameIndex);
        const bool traceable = material && accumulateMaterial && filterHistoryMaterial && rtAs_.Bindless().FrameReady(frameIndex) && tlasSrv.ptr != 0 &&
                               rtAs_.Manager().TlasInstanceCount(frameIndex) != 0;
        if (traceable)
        {
            // The trace writes this frame's rays; the accumulate dispatch filters them in space, blends them into last
            // frame's accumulation and writes the new one and the target.
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotRawUav, D.skyVisRawUAV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotRaw, D.skyVisRawSRV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotUav, D.skyVisAccumUAV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotHistory, P.skyVisAccumSRV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotTarget, D.skyVisUAV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotAccum, D.skyVisAccumSRV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotVelocity, D.gbSRV[3]);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotTlas, tlasSrv);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotGb1, D.gbSRV[1]);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotDepth, D.depthSRV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotCountUav, D.skyVisCountUAV);
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kSkyVisSlotCountHistory, P.skyVisCountSRV);

            const SceneRenderSettings& s = frame_->settings;
            SkyVisConstants c{};
            c.invView = camera.GetInvViewMatrix();
            c.invProj = camera.GetInvProjMatrix();
            // Jittered, as the depths the history stores were (this frame's point is rebuilt with the jittered invProj).
            c.prevInvViewProj = Math::mat4::Inverse(camera.GetPrevViewProjMatrix());
            c.tlasIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotTlas);
            c.gb1Index = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotGb1);
            c.depthIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotDepth);
            c.velocityIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotVelocity);
            c.accumUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotUav);
            c.rawUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotRawUav);
            c.rawIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotRaw);
            c.targetUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotTarget);
            c.accumIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotAccum);
            c.historyIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotHistory);
            c.countUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotCountUav);
            c.countHistoryIndex = rtAs_.Bindless().SceneIndex(frameIndex, kSkyVisSlotCountHistory);
            // No alpha mode: the sky visibility sees the geometry, a tree's leaf card at its mesh's opacity (rt_geometry.hlsli
            // RtVisibilityTransmittance).
            c.outWidth = std::max(1u, (renderer->GetRenderWidth() + 1u) / 2u);
            c.outHeight = std::max(1u, (renderer->GetRenderHeight() + 1u) / 2u);
            c.rayCount = std::clamp(s.skyVisRays, 1u, 16u);
            c.frameIndex = chain.frameIndex;
            c.maxDistance = std::max(s.skyVisMaxDistance, 0.5f);
            c.historyWeight = std::clamp(s.skyVisHistory, 0.0f, 0.995f);
            c.historyValid = chain.historyValid ? 1u : 0u;
            // A texel without history is seeded from the neighbours the spatial step would call the same surface.
            c.seedEnabled = s.skyVisSeed ? (s.skyVisSeedNearFirst ? 2u : 1u) : 0u; // 2 = near first
            c.filterEnabled = s.skyVisFilter ? 1u : 0u;
            c.filterDepthTolerance = std::max(s.skyVisFilterDepth, 1.0e-4f);
            c.filterNormalPower = std::max(s.skyVisFilterNormalPower, 0.0f);
            c.filterRadius = std::clamp(s.skyVisFilterRadius, 1u, 4u);
            c.debugView = std::min(s.skyVisDebug, 1u);
            c.filterFirst = s.skyVisFilterFirst ? 1u : 0u;
            c.samplingMode = s.skyVisSampling;
            c.meshOpacity = s.rtMeshOpacity;

            auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(SkyVisConstants), render::kConstantBufferAlignment);
            std::memcpy(cb.cpu, &c, sizeof(c));

            // Bespoke bindless dispatch, as Pass_RTTrace: the persistent heap, then the frame heap back.
            ID3D12DescriptorHeap* heaps[] = { rtAs_.Bindless().Heap() };
            t.cl->SetDescriptorHeaps(1, heaps);
            t.cl->SetComputeRootSignature(material->GetRootSignature());
            t.cl->SetPipelineState(material->GetPipelineState());
            t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
            {
                GPU_SCOPE(t.cl, ProfilerScopes::kSkyVisTrace);
                t.cl->Dispatch((c.outWidth + 7u) / 8u, (c.outHeight + 7u) / 8u, 1);
            }

            renderer->EmitPoint(t.cl, chain.pointFilter); // this frame's rays -> NON_PIXEL
            t.cl->SetComputeRootSignature(accumulateMaterial->GetRootSignature());
            t.cl->SetPipelineState(accumulateMaterial->GetPipelineState());
            t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
            {
                GPU_SCOPE(t.cl, ProfilerScopes::kSkyVisAccumulate);
                t.cl->Dispatch((c.outWidth + 7u) / 8u, (c.outHeight + 7u) / 8u, 1);
            }
            renderer->EmitPoint(t.cl, chain.pointAccum); // the accumulation and its counts -> NON_PIXEL
            if (!s.skyVisFilterFirst)
            {
                // The A/B: the filter after the history, over the accumulation (the order before 2026-10-27).
                t.cl->SetComputeRootSignature(filterHistoryMaterial->GetRootSignature());
                t.cl->SetPipelineState(filterHistoryMaterial->GetPipelineState());
                t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
                t.cl->Dispatch((c.outWidth + 7u) / 8u, (c.outHeight + 7u) / 8u, 1);
            }
            renderer->BindDescriptorHeaps(t.cl);
        }
        else
        {
            // Nothing to trace against yet (the first frames of a level, before the TLAS is built):
            // the open sky. CLEARED, not left alone -- lighting and compose read this target on the
            // strength of the frame's decision, and last level's bent normals are not this one's. The
            // accumulation too: it is next frame's history.
            renderer->BindDescriptorHeaps(t.cl); // the frame heap the staged descriptors live in
            const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            const D3D12_GPU_DESCRIPTOR_HANDLE accumGpu = renderer->StageSrvUavTable({ D.skyVisAccumUAV }).gpu;
            t.cl->ClearUnorderedAccessViewFloat(accumGpu, D.skyVisAccumUAV, D.skyVisAccum.Get(), zero, 0, nullptr);
            const D3D12_GPU_DESCRIPTOR_HANDLE countGpu = renderer->StageSrvUavTable({ D.skyVisCountUAV }).gpu;
            t.cl->ClearUnorderedAccessViewFloat(countGpu, D.skyVisCountUAV, D.skyVisCount.Get(), zero, 0, nullptr);
            renderer->EmitPoint(t.cl, chain.pointFilter); // this frame's rays -> NON_PIXEL (none traced)
            renderer->EmitPoint(t.cl, chain.pointAccum); // the cleared accumulation and counts -> NON_PIXEL
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu = renderer->StageSrvUavTable({ D.skyVisUAV }).gpu;
            t.cl->ClearUnorderedAccessViewFloat(gpu, D.skyVisUAV, D.skyVis.Get(), zero, 0, nullptr);
        }
        renderer->EmitPoint(t.cl, chain.pointRestore); // the target -> NON_PIXEL, its rest
    }
    ctx.EndCL(t);
}

// Gather-then-shade split, SHADE phase: payload + lit HDR -> the premultiplied reflection
// target. The ONLY RT reflection dispatch that consumes the lighting output, which is what
// leaves the expensive trace free to overlap the shadow/lighting passes on the compute queue.
void SceneRenderer::Pass_RTResolve(Renderer* renderer, RenderGraphPassContext ctx,
    std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassRTResolve);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point); // light/payloads -> NPS, reflection -> UAV

        auto resolveMaterial = resources_.GetRtResolveMaterial();
        const UINT frameIndex = renderer->GetCurrentFrameIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE tlasSrv = rtAs_.Manager().TlasSrvCpu(frameIndex);
        Skybox* skybox = frame_->skybox;
        // MUST mirror Pass_RTTrace's gate (see the note there); the extra material check only
        // adds this pass's own PSO.
        if (!resolveMaterial || !resources_.GetRtTraceMaterial() ||
            !rtAs_.Bindless().FrameReady(frameIndex) || tlasSrv.ptr == 0 ||
            rtAs_.Manager().TlasInstanceCount(frameIndex) == 0 || !frame_->dirLight || !skybox)
        {
            // No trace ran this frame: leave reflection as is (same as the monolithic gate).
            break;
        }

        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 1, D.lightSRV);        // lit HDR
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 4, D.reflectionUAV);   // reflection out
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 11, D.rtPayloadSRV);   // payload radiance+mode
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 12, D.rtPayloadUvSRV); // payload reuse uv
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kRtSlotPayloadSkySrv, D.rtPayloadSkySRV); // an off-screen hit's sky

        RtReflectConstants c{};
        c.outWidth = renderer->GetReflectionTextureWidth();
        c.outHeight = renderer->GetReflectionTextureHeight();
        c.lightIndex = rtAs_.Bindless().SceneIndex(frameIndex, 1);
        c.lightInvPreExposure = 1.0f / std::max(render::g_preExposure, 1.0e-30f); // the light target is pre-exposed
        c.reflectionUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, 4);
        c.payloadRadianceIndex = rtAs_.Bindless().SceneIndex(frameIndex, 11);
        c.payloadUvIndex = rtAs_.Bindless().SceneIndex(frameIndex, 12);
        c.payloadSkyIndex = rtAs_.Bindless().SceneIndex(frameIndex, kRtSlotPayloadSkySrv);
        // The off-screen hit's sky, occluded by the reflector's sky visibility when it was traced (or its fallback ran).
        if (SkyVisApplied() && D.skyVisSRV.ptr != 0)
        {
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kRtSlotSkyVisResolve, D.skyVisSRV);
            c.skyVisIndex = rtAs_.Bindless().SceneIndex(frameIndex, kRtSlotSkyVisResolve);
            c.skyVisStrength = std::clamp(frame_->settings.skyVisDiffuse, 0.0f, 1.0f);
        }

        auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(RtReflectConstants), render::kConstantBufferAlignment);
        std::memcpy(cb.cpu, &c, sizeof(c));
        renderer->GetFrameResource()->NoteFilled(cb); // --upload-ring-check

        ID3D12DescriptorHeap* heaps[] = { rtAs_.Bindless().Heap() };
        t.cl->SetDescriptorHeaps(1, heaps);
        t.cl->SetComputeRootSignature(resolveMaterial->GetRootSignature());
        t.cl->SetPipelineState(resolveMaterial->GetPipelineState());
        t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
        const UINT gx = (c.outWidth + 7u) / 8u;
        const UINT gy = (c.outHeight + 7u) / 8u;
        if (gx > 0 && gy > 0)
        {
            t.cl->Dispatch(gx, gy, 1);
        }
        ProbeRtConstantsOnGpu(renderer, t.cl, frameIndex, kRtCbResolve, cb, c); // --upload-ring-check
        renderer->UAVBarrier(t.cl, D.reflection.Get()); // reflection -> consumed by the blur pass

        // Restore the frame heap: this pass shares its command list with the
        // grouped blur + compose passes, which bind into the per-frame heap.
        renderer->BindDescriptorHeaps(t.cl);
    } while (false);
    ctx.EndCL(t);
}

// S15b: rasterize transparent (glass) front faces into a reflection-res G-buffer
// (world normal RTV + depth DSV) so the next pass can ray-trace their reflections.
void SceneRenderer::Pass_GlassReflGbuffer(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, const SceneView& mainView, std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassGlassReflGbuffer);
        const auto& D = renderer->GetDeferredForFrame();
        // pass-flow S5: the prepass-material gate lives in the builder now — breaking out HERE
        // meant the pass had declared glassReflNormal -> RTV and glassReflDepth -> DEPTH_WRITE
        // and then emitted neither.
        auto prepassMat = resources_.GetGlassReflPrepassMaterial();
        renderer->EmitPoint(t.cl, point); // glassReflNormal -> RTV, glassReflDepth -> DEPTH_WRITE

        const UINT w = renderer->GetReflectionTextureWidth();
        const UINT h = renderer->GetReflectionTextureHeight();
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = D.glassReflNormalRTV;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = D.glassReflDepthDSV;
        t.cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        const float clearN[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; // alpha 0 = "no glass" sentinel
        t.cl->ClearRenderTargetView(rtv, clearN, 0, nullptr);
        t.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr); // reverse-Z far
        D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f };
        D3D12_RECT sr{ 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
        t.cl->RSSetViewports(1, &vp);
        t.cl->RSSetScissorRects(1, &sr);

        Math::mat4 viewProj = camera.GetViewProjMatrix();
        auto vcb = renderer->GetFrameResource()->AllocDynamic(sizeof(viewProj), render::kConstantBufferAlignment);
        std::memcpy(vcb.cpu, &viewProj, sizeof(viewProj));

        t.cl->SetGraphicsRootSignature(prepassMat->GetRootSignature());
        t.cl->SetPipelineState(prepassMat->GetPipelineState());
        t.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        t.cl->SetGraphicsRootConstantBufferView(1, vcb.gpu); // b1 = viewProj (shared)

        auto drawBucket = [&](SceneRenderQueue::BucketType bt) {
            const auto& bucket = mainView.queue.VisibleBuckets()[BucketIndex(bt)];
            for (RenderableObjectBase* base : bucket)
            {
                // Only glass (TransparentStaticMesh) samples glassReflection — skip the ocean
                // and any other transparent renderable so they don't flood the glass G-buffer.
                if (!base || !base->UsesGlassReflection()) { continue; }
                auto* ro = base->As<RenderableObject>();
                if (!ro || !ro->GetMesh()) { continue; }
                Math::mat4 world = ro->GetModelMatrix();
                auto ocb = renderer->GetFrameResource()->AllocDynamic(sizeof(world), render::kConstantBufferAlignment);
                std::memcpy(ocb.cpu, &world, sizeof(world));
                t.cl->SetGraphicsRootConstantBufferView(0, ocb.gpu); // b0 = per-object world
                ro->GetMesh()->Draw(t.cl, 0);
            }
        };
        drawBucket(SceneRenderQueue::BucketType::TransparentSimple);
        drawBucket(SceneRenderQueue::BucketType::TransparentComplex);

        // The glass material SLOTS of opaque objects (thinTranslucent; Scene::PrepareViewQueue puts them in
        // translucentComplex), since 2026-12-05 -- before, only the panes were here and a slot's reflection was the
        // sky's alone (docs/light_grid_plan.md, L8's "found on the way" 3: wind_test's glass is all slots). Each binds
        // its own PSO (glass.hlsl PSReflGbuffer, glass.hlsl's VS reads a GlassView), so after the panes; the depth test
        // against theirs keeps the nearest glass of either kind.
        bool slotGlass = false;
        for (const RenderableObjectBase* o : mainView.translucentComplex)
        {
            if (o && o->HasTranslucentSlots()) { slotGlass = true; break; }
        }
        if (slotGlass)
        {
            std::uint8_t lightGridFields[kGlassViewLightGridBytes];
            WriteLightGridReader(lightGridFields);
            const D3D12_GPU_VIRTUAL_ADDRESS glassViewCB = BuildGlassViewCB(renderer, camera, *frame_,
                decisions_.fogVolumeParams, decisions_.fogVolumeZParams, decisions_.glassRefl, SkyVisShaderParams(),
                lightGridFields);
            for (RenderableObjectBase* o : mainView.translucentComplex)
            {
                if (o && o->HasTranslucentSlots()) { o->RenderGlassReflection(renderer, t.cl, glassViewCB); }
            }
        }
    } while (false);
    ctx.EndCL(t);
}

// S15b: dispatch rt_reflections_cs over the glass G-buffer -> glassReflection. Reuses the
// opaque reflection shader (incl. its off-screen recompute); the on-screen color source is
// the lit opaque buffer (lightIndex) and the depth-match uses the opaque depth (screenDepth).
void SceneRenderer::Pass_GlassReflections(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassGlassReflections);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point); // glassReflNormal/Depth/light/depth -> NPS, glassReflection -> UAV

        auto reflectMaterial = resources_.GetRtReflectMaterial();
        const UINT frameIndex = renderer->GetCurrentFrameIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE tlasSrv = rtAs_.Manager().TlasSrvCpu(frameIndex);
        Skybox* skybox = frame_->skybox;
        if (!reflectMaterial || !rtAs_.Bindless().FrameReady(frameIndex) || tlasSrv.ptr == 0 ||
            rtAs_.Manager().TlasInstanceCount(frameIndex) == 0 || !frame_->dirLight || !skybox)
        {
            break;
        }

        // Glass scene-descriptor range (17-25): distinct from reflections 0-7 / denoise 8-12
        // / debug 13-16 so same-frame passes never alias bindless heap slots.
        constexpr UINT B = 17;
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 0, tlasSrv);                          // TLAS
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 1, D.lightSRV);                        // on-screen lit (light buffer)
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 2, D.glassReflNormalSRV);              // glass normal (gb1)
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 3, D.glassReflDepthSRV);               // glass depth (primary)
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 4, D.glassReflectionUAV);              // output
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 5, skybox->EnvironmentSrv());     // skybox
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 8, D.depthSRV);                        // screen (opaque) depth for the match

        LightManager* lm = frame_->lightManager;
        const UINT spotCount = lm ? static_cast<UINT>(lm->GetSpotLightCount()) : 0u;
        const UINT pointCount = lm ? static_cast<UINT>(lm->PointLights().size()) : 0u;
        const D3D12_CPU_DESCRIPTOR_HANDLE spotSrv = lm ? lm->GetSpotLightSrv(frameIndex) : D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
        const D3D12_CPU_DESCRIPTOR_HANDLE pointSrv = lm ? lm->GetPointLightSrv(frameIndex) : D3D12_CPU_DESCRIPTOR_HANDLE{ 0 };
        const bool haveSpots = spotCount > 0u && spotSrv.ptr != 0;
        const bool havePoints = pointCount > 0u && pointSrv.ptr != 0;
        if (haveSpots)  { rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 6, spotSrv); }
        if (havePoints) { rtAs_.Bindless().WriteSceneDescriptor(frameIndex, B + 7, pointSrv); }

        RtReflectConstants c{};
        const float zNear = camera.GetZNear();
        const float zFar = camera.GetZFar();
        c.view = camera.GetViewMatrix();
        c.proj = camera.GetProjMatrix();
        c.invView = camera.GetInvViewMatrix();
        c.invProj = camera.GetInvProjMatrix();
        const DirectionalLight& dl = *frame_->dirLight;
        c.sunDirWS = dl.GetDirection();
        c.ambientIntensity = dl.GetAmbient();
        c.lightRgb = dl.GetEffectiveColor(); // P4: sun intensity folded in, see lighting_cs
        c.sunAngularRadius = dl.GetSunHalfApexRadians(); // UE's sphere light, as lighting_cs
        c.sunSoftRadius = dl.GetSoftSourceRadius();
        c.exposure = dl.GetExposure();
        c.depthA = zNear / (zNear - zFar);
        c.depthB = (zNear * zFar) / (zFar - zNear);
        c.outWidth = renderer->GetReflectionTextureWidth();
        c.outHeight = renderer->GetReflectionTextureHeight();
        c.tlasIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 0);
        c.lightIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 1);
        c.lightInvPreExposure = 1.0f / std::max(render::g_preExposure, 1.0e-30f); // the light target is pre-exposed
        c.gb1Index = rtAs_.Bindless().SceneIndex(frameIndex, B + 2);
        c.depthIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 3);        // primary = glass depth
        c.screenDepthIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 8);  // visibility match = opaque depth
        c.alphaMissKeep = std::clamp(frame_->settings.rtAlphaMissKeep, 0.0f, 1.0f);
        c.alphaMode = std::min(frame_->settings.rtAlphaMode, 2u);
        c.rayGeometricNormal = frame_->settings.reflectionGeometricNormal ? 1u : 0u;
        // FROZEN dither, by measurement (ssr_bronze_palms, resolved frame-to-frame boil in the
        // mirror band): fill 0 = 0.41; fill 0.15 re-rolled per frame = 0.74; re-rolled once per
        // EMA time constant = 1.25 (coherent drift is the WORST case for the resolve); frozen =
        // 0.43. A static pattern realises the coverage inflation spatially, adds no dance at all,
        // and the EMA has nothing to chase. The seed still reaches the shader so a future
        // animated-dither experiment only touches this line.
        c.frameSeed = 0u;
        c.reflectionUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 4);
        c.skyboxIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 5);
        c.skyboxIntensity = skybox->GetExposure();
        c.geomInfoIndex = rtAs_.Bindless().GeomInfoIndex(frameIndex);
        c.spotLightIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 6);
        c.spotCount = haveSpots ? spotCount : 0u;
        c.pointLightIndex = rtAs_.Bindless().SceneIndex(frameIndex, B + 7);
        c.pointCount = havePoints ? pointCount : 0u;
        // L8: an off-screen hit walks the lamps of its world grid cell (the grid permutation), or every lamp (the one
        // without the grid's branch: lights.worldGrid 0, or a grid not built from these lamps).
        const bool worldGrid = WriteWorldLightGrid(reinterpret_cast<std::uint8_t*>(&c.wlgBoxMin), WorldLightGrid::kConsumerGlass,
                                                   frameIndex, c.pointCount, c.spotCount, 0u);
        const std::shared_ptr<Material> gridMaterial = worldGrid ? resources_.GetRtReflectMaterial(true) : nullptr;
        const Material& reflect = gridMaterial ? *gridMaterial : *reflectMaterial;
        // An off-screen hit's sky, occluded as the resolve does (the glass lends the opaque surface's visibility).
        if (SkyVisApplied() && D.skyVisSRV.ptr != 0)
        {
            rtAs_.Bindless().WriteSceneDescriptor(frameIndex, kRtSlotSkyVisGlass, D.skyVisSRV);
            c.skyVisIndex = rtAs_.Bindless().SceneIndex(frameIndex, kRtSlotSkyVisGlass);
            c.skyVisStrength = std::clamp(frame_->settings.skyVisDiffuse, 0.0f, 1.0f);
        }

        auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(RtReflectConstants), render::kConstantBufferAlignment);
        std::memcpy(cb.cpu, &c, sizeof(c));
        renderer->GetFrameResource()->NoteFilled(cb); // --upload-ring-check

        ID3D12DescriptorHeap* heaps[] = { rtAs_.Bindless().Heap() };
        t.cl->SetDescriptorHeaps(1, heaps);
        t.cl->SetComputeRootSignature(reflect.GetRootSignature());
        t.cl->SetPipelineState(reflect.GetPipelineState());
        t.cl->SetComputeRootConstantBufferView(0, cb.gpu);
        const UINT gx = (c.outWidth + 7u) / 8u;
        const UINT gy = (c.outHeight + 7u) / 8u;
        if (gx > 0 && gy > 0)
        {
            t.cl->Dispatch(gx, gy, 1);
        }
        ProbeRtConstantsOnGpu(renderer, t.cl, frameIndex, kRtCbGlass, cb, c); // --upload-ring-check
        renderer->UAVBarrier(t.cl, D.glassReflection.Get());
        renderer->BindDescriptorHeaps(t.cl); // restore the frame heap
    } while (false);
    ctx.EndCL(t);
}

// S15b (SSR mode): screen-space reflections for glass — reuse ssr_cs over the glass G-buffer.
// Origin = glass front depth/normal (t3/t1); the ray marches against the opaque depth (t2) and
// samples the lit opaque color (t0), writing into glassReflection (the forward glass samples it).
void SceneRenderer::Pass_GlassReflectionsSSR(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassGlassReflections);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point);

        auto ssrMaterial = resources_.GetSsrMaterial();
        const UINT cbSize = resources_.GetSsrCBSizeBytes();
        if (!ssrMaterial || cbSize == 0)
        {
            break;
        }

        SsrPassConstants constants{};
        const float zNear = camera.GetZNear();
        const float zFar = camera.GetZFar();
        constants.view = camera.GetViewMatrix();
        constants.proj = camera.GetProjMatrix();
        constants.invView = camera.GetInvViewMatrix();
        constants.invProj = camera.GetInvProjMatrix();
        constants.depthA = zNear / (zNear - zFar);
        constants.depthB = (zNear * zFar) / (zFar - zNear);
        constants.zNear = zNear;
        constants.zFar = zFar;
        constants.screenSize = float2(static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()));
        constants.invScreenSize = float2(
            constants.screenSize.x > 0.0f ? 1.0f / constants.screenSize.x : 0.0f,
            constants.screenSize.y > 0.0f ? 1.0f / constants.screenSize.y : 0.0f);
        constants.technique = static_cast<uint32_t>(frame_->settings.ssrTechnique);
        constants.frameIndexMod8 = static_cast<uint32_t>(renderer->GetTotalFrameNumber() & 7ull);
        FillSsrHzbConstants(renderer, constants);
        // The glass prepass stores only its normal+depth. Keep the historical mirror assumption
        // until its material roughness is added to that compact G-buffer.
        FillSsrUeConstants(constants, false);
        FillSsrReprojectionConstants(camera, constants);

        const auto& P = renderer->GetDeferredForPrevFrame();
        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() };
        RecordComputeDispatch(renderer, t.cl, ssrMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteSsrConstants(constants, dest); },
            // t0 lit, t1 glass normal, t2 opaque(march), t3 glass(origin), t4 HZB,
            // t5 previous full-HDR SceneColor, t6 current opaque velocity, t7 unused GB0.
            { D.lightSRV, D.glassReflNormalSRV, D.depthSRV, D.glassReflDepthSRV, D.hzbSRV,
              P.sceneSRV, D.gbSRV[3], D.gbSRV[0] },
            { D.glassReflectionUAV },
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            renderer->GetReflectionTextureWidth(), renderer->GetReflectionTextureHeight(),
            D.glassReflection.Get());
    } while (false);
    ctx.EndCL(t);
}

// ---- the clear variant, the temporal resolve, the blur ----
void SceneRenderer::Pass_ClearReflections(Renderer* renderer, RenderGraphPassContext ctx,
    std::uint32_t point)
{
    // Reflection source = None/SkyOnly: zero the traced/screen reflection target.
    // Compose separately gates the skybox fallback, so SkyOnly retains it while
    // None produces no opaque environment reflection. The target is per-frame, so
    // it must be cleared every frame, not once.
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassReflectionSource);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, point); // reflection -> UNORDERED_ACCESS

        renderer->BindDescriptorHeaps(t.cl);
        const GpuDescHandle uav = renderer->StageSrvUavTable({ D.reflectionUAV });
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        t.cl->ClearUnorderedAccessViewFloat(uav.gpu, D.reflectionUAV, D.reflection.Get(), zero, 0, nullptr);
    }
    ctx.EndCL(t);
}

// SSR temporal resolve. Reads this frame's raw reflection and the PREVIOUS frame's accumulation,
// writes the accumulation for this frame -- which is both what the blur consumes and what the next
// frame reads back. Unreal run their SSR through TAA as ETAAPassConfig::ScreenSpaceReflections for
// the same reason; see the shader for the configuration that comes from.
void SceneRenderer::Pass_SsrTemporal(Renderer* renderer, RenderGraphPassContext ctx,
    std::uint32_t point)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassReflectionTemporal);
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        renderer->EmitPoint(t.cl, point);

        auto material = resources_.GetSsrTemporalMaterial();
        const UINT cbSize = resources_.GetSsrTemporalCBSizeBytes();
        if (!material || cbSize == 0)
        {
            break;
        }

        const UINT w = renderer->GetReflectionTextureWidth();
        const UINT h = renderer->GetReflectionTextureHeight();

        SsrTemporalConstants c{};
        c.texSize = float2(static_cast<float>(w), static_cast<float>(h));
        c.invTexSize = float2(w > 0 ? 1.0f / static_cast<float>(w) : 0.0f,
                              h > 0 ? 1.0f / static_cast<float>(h) : 0.0f);
        c.blendWeight = std::clamp(frame_->settings.ssrTemporalBlendWeight, 0.01f, 1.0f);
        c.clampExpand = std::max(0.0f, frame_->settings.ssrTemporalClampExpand);
        // A history that does not exist yet is worse than none: seeding from this frame is what
        // makes the first frame after a resize or a level switch noisy-but-correct instead of
        // whatever the texture happened to hold.
        c.historyValid = ssrHistoryValid_ ? 1u : 0u;
        // RT reflections carry their hit distance (the payload's alpha): the history is also reprojected by the
        // reflection hit, which is what a mirror's image follows (Lumen's LightingHistoryFromHit; the shader says why).
        const bool fromHit = decisions_.rtReflect && frame_->settings.reflectionHitReprojection && D.rtPayloadSRV.ptr != 0 &&
                             D.depthSRV.ptr != 0 && frame_->camera;
        c.hitReprojection = fromHit ? 1u : 0u;
        if (fromHit)
        {
            const Camera& camera = *frame_->camera;
            c.invProj = camera.GetInvProjMatrix();
            c.invView = camera.GetInvViewMatrix();
            c.viewProjNoJitter = camera.GetViewProjMatrixNoJitter();
            c.prevViewProjNoJitter = camera.GetPrevViewProjMatrixNoJitter();
            c.missDistance = camera.GetZFar();
        }

        const auto samplerDescs = std::array{ *SamplerManager::PointClamp(),
                                              *SamplerManager::LinearClamp() };
        RecordComputeDispatch(renderer, t.cl, material.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteSsrTemporalConstants(c, dest); },
            { D.reflectionSRV, P.reflectionHistorySRV, D.gbSRV[3], // t0 raw, t1 history, t2 velocity
              fromHit ? D.depthSRV : renderer->VsmDummyTexSrv(),     // t3-t5 the hit's (placeholders without it)
              fromHit ? D.gbSRV[0] : renderer->VsmDummyTexSrv(),
              fromHit ? D.rtPayloadSRV : renderer->VsmDummyTexSrv() },
            { D.reflectionHistoryUAV },
            renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
            w, h,
            D.reflectionHistory.Get());
    } while (false);
    ctx.EndCL(t);
}

namespace
{
// Mirrors `cbuffer ReflectionPyramidCB` in reflection_pyramid_cs.hlsl.
struct ReflectionPyramidConstants
{
    // shaders/shared/reflection_pyramid.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using uint = shader_shared::uint;
    using uint2 = shader_shared::uint2;
    using uint3 = shader_shared::uint3;
    REFLECTION_PYRAMID_FIELDS
};
static_assert(sizeof(ReflectionPyramidConstants) == 2 * 16, "ReflectionPyramidConstants mirrors reflection_pyramid_cs.hlsl");

// Mirrors `cbuffer ReflectionGlossyCB` in reflection_glossy_cs.hlsl.
struct ReflectionGlossyConstants
{
    // shaders/shared/reflection_glossy.h (architecture plan R5.3): the fields, once for HLSL and C++.
    using float2 = shader_shared::float2;
    using float4x4 = shader_shared::float4x4;
    using uint = shader_shared::uint;
    using uint2 = shader_shared::uint2;
    REFLECTION_GLOSSY_FIELDS
};
static_assert(sizeof(ReflectionGlossyConstants) == 2 * 64 + 2 * 16, "ReflectionGlossyConstants mirrors reflection_glossy_cs.hlsl");

// The glossy gather's same-surface test: a tap off the centre's plane by 2 % of the view distance (4 cm at 2 m -- a
// panel's moulding stays in, the bathtub in front of it does not), normals agreeing to the 8th power (the sky
// visibility filter's).
constexpr float kGlossyPlaneTolerance = 0.02f;
constexpr float kGlossyNormalPower = 8.0f;

UINT AlignedCbSize(size_t bytes)
{
    const UINT a = render::kConstantBufferAlignment;
    return (static_cast<UINT>(bytes) + a - 1u) & ~(a - 1u);
}
} // namespace

void SceneRenderer::Pass_ReflectionBlur(Renderer* renderer, RenderGraphPassContext ctx,
    const BlurPoints& pts)
{
    //return;
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassReflectionBlur);
        const auto& D = renderer->GetDeferredForFrame();
        const UINT ssrWidth = renderer->GetReflectionTextureWidth();
        const UINT ssrHeight = renderer->GetReflectionTextureHeight();

        // Horizontal pass (first-use states come from the pass declarations)
        renderer->EmitPoint(t.cl, pts.apply);

        if (pts.lobe)
        {
            // The RT reflection's GLOSSY filter (reflection_glossy_cs.hlsl). The pyramids: mip 0 a copy of the
            // reflection -- the temporal resolve's output when it ran -- and the normal + depth under it, then 2x2 means,
            // mip N reading mip N-1 through its UAV with a UAV barrier between (the HZB's build).
            const auto pointTable = renderer->GetSamplerManager()->GetTable(renderer,
                std::array{ *SamplerManager::PointClamp() });
            auto pyramidMaterial = resources_.GetReflectionPyramidMaterial();
            const D3D12_CPU_DESCRIPTOR_HANDLE input = decisions_.reflectionTemporal ? D.reflectionHistorySRV : D.reflectionSRV;
            UINT srcW = ssrWidth;
            UINT srcH = ssrHeight;
            for (UINT mip = 0; mip < D.reflectionPyramidMips; ++mip)
            {
                ReflectionPyramidConstants pc{};
                pc.dstSize.x = std::max(1u, ssrWidth >> mip);
                pc.dstSize.y = std::max(1u, ssrHeight >> mip);
                pc.srcSize.x = srcW;
                pc.srcSize.y = srcH;
                pc.fromInput = mip == 0 ? 1u : 0u;
                const UINT srcMip = mip == 0 ? 0u : mip - 1u; // mip 0's u0/u2 are inert placeholders
                RecordComputeDispatch(renderer, t.cl, pyramidMaterial.get(), AlignedCbSize(sizeof(pc)),
                    [&](uint8_t* dest) { std::memcpy(dest, &pc, sizeof(pc)); },
                    { input, D.depthSRV, D.gbSRV[1] },
                    { D.reflectionPyramidMipUAV[srcMip], D.reflectionPyramidMipUAV[mip],
                      D.reflectionGeomPyramidMipUAV[srcMip], D.reflectionGeomPyramidMipUAV[mip] },
                    pointTable, pc.dstSize.x, pc.dstSize.y,
                    D.reflectionPyramid.Get()); // UAV barrier: the next level reads this one
                renderer->UAVBarrier(t.cl, D.reflectionGeomPyramid.Get()); // ...and the geometry's, likewise
                srcW = pc.dstSize.x;
                srcH = pc.dstSize.y;
            }

            // The gather over each pixel's GGX lobe, from the pyramid into the reflection compose reads.
            renderer->EmitPoint(t.cl, pts.gather);
            const Camera& camera = *frame_->camera;
            ReflectionGlossyConstants gc{};
            gc.invView = camera.GetInvViewMatrix();
            gc.invProj = camera.GetInvProjMatrix();
            gc.outSize.x = ssrWidth;
            gc.outSize.y = ssrHeight;
            gc.invOutSize.x = 1.0f / static_cast<float>(std::max(1u, ssrWidth));
            gc.invOutSize.y = 1.0f / static_cast<float>(std::max(1u, ssrHeight));
            gc.pixelsPerRadian = 0.5f * static_cast<float>(ssrHeight) * std::abs(camera.GetProjMatrixNoJitter().m._22);
            gc.planeTolerance = kGlossyPlaneTolerance;
            gc.normalPower = kGlossyNormalPower;
            gc.mipCount = D.reflectionPyramidMips;
            const auto gatherSamplers = renderer->GetSamplerManager()->GetTable(renderer,
                std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() });
            RecordComputeDispatch(renderer, t.cl, resources_.GetReflectionGlossyMaterial().get(), AlignedCbSize(sizeof(gc)),
                [&](uint8_t* dest) { std::memcpy(dest, &gc, sizeof(gc)); },
                // t0 the reflection's pyramid, t1 the geometry's, t2 GB0 (roughness), t3 payload (hit distance)
                { D.reflectionPyramidSRV, D.reflectionGeomPyramidSRV, D.gbSRV[0], D.rtPayloadSRV },
                { D.reflectionUAV }, gatherSamplers,
                ssrWidth, ssrHeight,
                D.reflection.Get());
            break;
        }

        // pass-flow S6: `pts.blur` IS the material/CB check — made once in the builder, which
        // declared the ping-pong point from the same value.
        auto blurMaterial = resources_.GetBlurMaterial();
        const UINT cbSize = resources_.GetBlurCBSizeBytes();
        if (!pts.blur)
        {
            break;
        }

        const auto samplerDescs = std::array{ *SamplerManager::LinearClamp() };
        const D3D12_GPU_DESCRIPTOR_HANDLE samplerTable = renderer->GetSamplerManager()->GetTable(renderer, samplerDescs);

        const float invSsrWidth = ssrWidth > 0 ? (1.0f / static_cast<float>(ssrWidth)) : 0.0f;
        BlurPassConstants blurConstants{};
        blurConstants.direction = float2(invSsrWidth, 0.0f);
        blurConstants.radius = 1.0f;
        // S16 glossy: scale the per-pixel blur by the reflector's roughness (gb0). 0 = sharp.
        blurConstants.glossyScale = std::max(0.0f, frame_->settings.reflectionGlossyScale);
        RecordComputeDispatch(renderer, t.cl, blurMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteBlurConstants(blurConstants, dest); },
            // The temporal resolve, when it ran, leaves its result in reflectionHistory -- so that
            // is the blur's input. The second (vertical) tap still lands in `reflection`, which is
            // what compose reads, so nothing downstream changes.
            { decisions_.reflectionTemporal ? D.reflectionHistorySRV : D.reflectionSRV, D.gbSRV[0] },
            { D.reflectionScratchUAV }, samplerTable, // t0 reflection, t1 GB0 (roughness)
            ssrWidth, ssrHeight,
            D.reflectionScratch.Get());

        // Vertical pass
        renderer->EmitPoint(t.cl, pts.pingPong);

        const float invSsrHeight = ssrHeight > 0 ? (1.0f / static_cast<float>(ssrHeight)) : 0.0f;
        blurConstants.direction = float2(0.0f, invSsrHeight);
        RecordComputeDispatch(renderer, t.cl, blurMaterial.get(), cbSize,
            [&](uint8_t* dest) { resources_.WriteBlurConstants(blurConstants, dest); },
            { D.reflectionScratchSRV, D.gbSRV[0] }, { D.reflectionUAV }, samplerTable, // t0 reflection, t1 GB0
            ssrWidth, ssrHeight,
            D.reflection.Get());
    } while (false);
    ctx.EndCL(t);
}

// ---- Pass_RTDebug ----
namespace {
// Mirrors `cbuffer Probe` in rt_debug_cs.hlsl.
struct RtDebugConstants
{
    using float4 = shader_shared::float4;
    using uint4 = shader_shared::uint4;
    Math::mat4 invView;
    Math::mat4 invProj;
    uint32_t tlasIndex = 0;
    uint32_t gb1Index = 0;
    uint32_t depthIndex = 0;
    uint32_t reflectionUavIndex = 0;
    uint32_t geomInfoIndex = 0;
    uint32_t alphaMode = 2; // mirrors the reflection pass
    uint32_t outWidth = 0;
    uint32_t outHeight = 0;
    uint32_t _pad = 0;
    uint32_t _padGrid[3] = {}; // the grid's fields start a row
    // L8: the world light grid's cells as colours (lights.worldGridDebug, wlgIndex.w).
    WORLD_LIGHT_GRID_FIELDS
};
static_assert(sizeof(RtDebugConstants) == 2 * 64 + 3 * 16 + WorldLightGrid::kConstantsBytes,
              "RtDebugConstants mirrors rt_debug_cs.hlsl's Probe");
static_assert(offsetof(RtDebugConstants, wlgBoxMin) == 2 * 64 + 3 * 16, "WORLD_LIGHT_GRID_FIELDS start a cbuffer row");
} // namespace

void SceneRenderer::Pass_RTDebug(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, const RtDebugPoints& pts)
{
    auto t = ctx.BeginCL();
    SetCommandListName(t.cl, ctx.pass);
    do
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassRTDebug);
        const auto& D = renderer->GetDeferredForFrame();
        renderer->EmitPoint(t.cl, pts.apply); // reflection -> UAV, gb1/depth -> NPS

        // pass-flow S5: the TLAS / bindless / material readiness is the BUILDER'S decision now
        // (`pts.trace`), for two reasons. It gated the trailing restore transition below, which
        // the old Prepare never registered at all — so with the RT debug view on, that barrier
        // was silently dropped and `reflection` ended the frame in UNORDERED_ACCESS instead of
        // its canonical read state. And re-deciding it here could only disagree with what the
        // pass declared.
        auto debugMaterial = resources_.GetRtDebugMaterial();
        const UINT frameIndex = renderer->GetCurrentFrameIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE tlasSrv = rtAs_.Manager().TlasSrvCpu(frameIndex);
        if (!pts.trace)
        {
            // No TLAS / bindless table this frame: nothing is written, and `reflection` goes back to
            // the read state compose left it in -- the builder declared the restore point for this too.
            renderer->EmitPoint(t.cl, pts.restore);
            break;
        }

        // Copy this frame's scene descriptors into the persistent bindless heap so
        // the shader can reach them via ResourceDescriptorHeap[]. Geometry VB/IB descriptors are
        // immutable; Pass_BuildAS uploads the geometry-info buffer/SRV for this frame slot only.
        // Scene slots 13-16 (distinct from the reflection 0-7 / denoise 8-12
        // ranges, so the debug pass never aliases their heap slots in a frame).
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 13, tlasSrv);    // TLAS SRV
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 14, D.gbSRV[1]); // GB1 (normal)
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 15, D.depthSRV); // Depth
        rtAs_.Bindless().WriteSceneDescriptor(frameIndex, 16, D.reflectionUAV);   // reflection UAV (output)

        RtDebugConstants c{};
        c.invView = camera.GetInvViewMatrix();
        c.invProj = camera.GetInvProjMatrix();
        c.tlasIndex = rtAs_.Bindless().SceneIndex(frameIndex, 13);
        c.gb1Index = rtAs_.Bindless().SceneIndex(frameIndex, 14);
        c.depthIndex = rtAs_.Bindless().SceneIndex(frameIndex, 15);
        c.reflectionUavIndex = rtAs_.Bindless().SceneIndex(frameIndex, 16);
        c.geomInfoIndex = rtAs_.Bindless().GeomInfoIndex(frameIndex);
        c.alphaMode = std::min(frame_->settings.rtAlphaMode, 2u);
        c.outWidth = renderer->GetReflectionTextureWidth();
        c.outHeight = renderer->GetReflectionTextureHeight();
        // L8: the world grid's cells (lights.worldGridDebug) -- for the lamps the frame's consumers walk.
        {
            const LightManager* lm = frame_->lightManager;
            WriteWorldLightGrid(reinterpret_cast<std::uint8_t*>(&c.wlgBoxMin), kWorldGridNoConsumer, frameIndex,
                                lm ? static_cast<std::uint32_t>(lm->PointLights().size()) : 0u,
                                lm ? static_cast<std::uint32_t>(lm->GetSpotLightCount()) : 0u, decisions_.worldGridDebug);
        }

        auto cb = renderer->GetFrameResource()->AllocDynamic(sizeof(RtDebugConstants), render::kConstantBufferAlignment);
        std::memcpy(cb.cpu, &c, sizeof(c));

        // Bespoke dispatch: bind the bindless heap (not the per-frame heap) and the
        // shader's root sig (RootFlags CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED + CBV(b0) +
        // static samplers). Root param 0 is the b0 CBV.
        ID3D12DescriptorHeap* heaps[] = { rtAs_.Bindless().Heap() };
        t.cl->SetDescriptorHeaps(1, heaps);
        t.cl->SetComputeRootSignature(debugMaterial->GetRootSignature());
        t.cl->SetPipelineState(debugMaterial->GetPipelineState());
        t.cl->SetComputeRootConstantBufferView(0, cb.gpu);

        const UINT gx = (c.outWidth + 7u) / 8u;
        const UINT gy = (c.outHeight + 7u) / 8u;
        if (gx > 0 && gy > 0)
        {
            t.cl->Dispatch(gx, gy, 1);
        }
        renderer->UAVBarrier(t.cl, D.reflection.Get());

        // Leave reflection in the same frame-end state compose does, so the texture
        // inspector reads it exactly as it would the normal SSR result. Declared by the builder
        // as its own point (every frame), emitted here as a marker.
        renderer->EmitPoint(t.cl, pts.restore);
    } while (false);
    ctx.EndCL(t);
}

// ---- Pass_WaterReflection (docs/ocean_gbuffer_ssr_unification_plan.md S3/S4) ----
// UE's RenderSingleLayerWaterReflections, in three steps, all AFTER the water draw:
//   1. the SAME ssr_cs as the opaque and glass passes, from the water's G-buffer layer: origin = the
//      depth after the water (t3), march = the copy taken before it (t2) and the FURTHEST pyramid built
//      from that copy -- the water marches the opaque scene and never reflects itself; originMask keeps
//      only the pixels the water covers. This replaced a trace from the analytic plane y = 0, which got
//      the wave parallax wrong and needed a land early-out and an underwater bias to hide it.
//   2. the opaque reflection's own temporal resolve, reprojected by gbVelocity -- under a water pixel
//      that is the water's motion now, so the plane reprojection it needed before is gone.
//   3. water_composite_cs: swap the sky half the water already shaded for the hit.
// Every point is emitted on every path; `entry` is also where the water's G-buffer layer goes back
// to rest, and the out-of-graph peeks (texture inspector, debug preview) read it from there.
void SceneRenderer::Pass_WaterReflection(Renderer* renderer, RenderGraphPassContext ctx,
    const Camera& camera, const WaterReflectionPoints& pts)
{
    auto t = renderer->BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE_DIRECT);
    SetCommandListName(t.cl, ctx.pass);
    {
        GPU_SCOPE(t.cl, ProfilerScopes::kPassWaterReflection);
        const auto& D = renderer->GetDeferredForFrame();
        const auto& P = renderer->GetDeferredForPrevFrame();
        const UINT w = renderer->GetOceanReflectionTextureWidth();
        const UINT h = renderer->GetOceanReflectionTextureHeight();
        renderer->EmitPoint(t.cl, pts.entry);

        if (pts.trace)
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kWaterReflectionTrace);
            SsrPassConstants constants{};
            const float zNear = camera.GetZNear();
            const float zFar = camera.GetZFar();
            constants.view = camera.GetViewMatrix();
            constants.proj = camera.GetProjMatrix();
            constants.invView = camera.GetInvViewMatrix();
            constants.invProj = camera.GetInvProjMatrix();
            constants.depthA = zNear / (zNear - zFar);
            constants.depthB = (zNear * zFar) / (zFar - zNear);
            constants.zNear = zNear;
            constants.zFar = zFar;
            constants.screenSize = float2(static_cast<float>(renderer->GetRenderWidth()), static_cast<float>(renderer->GetRenderHeight()));
            constants.invScreenSize = float2(
                constants.screenSize.x > 0.0f ? 1.0f / constants.screenSize.x : 0.0f,
                constants.screenSize.y > 0.0f ? 1.0f / constants.screenSize.y : 0.0f);
            constants.technique = static_cast<uint32_t>(frame_->settings.ssrTechnique);
            constants.frameIndexMod8 = static_cast<uint32_t>(renderer->GetTotalFrameNumber() & 7ull);
            FillSsrHzbConstants(renderer, constants);
            FillSsrUeConstants(constants, true); // the water's reflection roughness is in GB0.a
            FillSsrReprojectionConstants(camera, constants);
            constants.originMask = 1u;
            // A smooth mirror the composite breaks up per pixel, or (experiment) the water's own normal.
            constants.flatNormal = frame_->settings.waterReflectionSurfaceNormal ? 0u : 1u;

            const auto samplerDescs = std::array{ *SamplerManager::LinearClamp(), *SamplerManager::PointClamp() };
            RecordComputeDispatch(renderer, t.cl, resources_.GetSsrMaterial().get(), resources_.GetSsrCBSizeBytes(),
                [&](uint8_t* dest) { resources_.WriteSsrConstants(constants, dest); },
                // t0 lit, t1 the water's reflection normal, t2 opaque depth copy (march), t3 depth after
                // the water (origin), t4 HZB (opaque), t5 previous scene colour, t6 velocity (the water's
                // under it), t7 the water's reflection roughness.
                { D.lightSRV, D.gbSRV[1], D.depthCopySRV, D.depthSRV, D.hzbSRV,
                  P.sceneSRV, D.gbSRV[3], D.gbSRV[0] },
                { D.oceanReflectionUAV },
                renderer->GetSamplerManager()->GetTable(renderer, samplerDescs),
                w, h, D.oceanReflection.Get());
        }

        renderer->EmitPoint(t.cl, pts.temporal);
        if (pts.temporalRun)
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kWaterReflectionTemporal);
            SsrTemporalConstants tc{};
            tc.texSize = float2(static_cast<float>(w), static_cast<float>(h));
            tc.invTexSize = float2(w > 0 ? 1.0f / static_cast<float>(w) : 0.0f, h > 0 ? 1.0f / static_cast<float>(h) : 0.0f);
            // The water's OWN blend and inertia (SceneRenderSettings::waterReflectionTemporal*).
            tc.blendWeight = std::clamp(frame_->settings.waterReflectionTemporalBlend, 0.01f, 1.0f);
            tc.clampExpand = std::max(0.0f, frame_->settings.waterReflectionTemporalStillInertia);
            tc.historyValid = oceanHistoryValid_ ? 1u : 0u;
            const auto temporalSamplers = std::array{ *SamplerManager::PointClamp(), *SamplerManager::LinearClamp() };
            RecordComputeDispatch(renderer, t.cl, resources_.GetSsrTemporalMaterial().get(), resources_.GetSsrTemporalCBSizeBytes(),
                [&](uint8_t* dest) { resources_.WriteSsrTemporalConstants(tc, dest); },
                { D.oceanReflectionSRV, P.oceanReflectionHistorySRV, D.gbSRV[3], // t0 raw, t1 history, t2 velocity
                  renderer->VsmDummyTexSrv(), renderer->VsmDummyTexSrv(), renderer->VsmDummyTexSrv() }, // t3-t5 unread
                { D.oceanReflectionHistoryUAV },
                renderer->GetSamplerManager()->GetTable(renderer, temporalSamplers),
                w, h, D.oceanReflectionHistory.Get());
        }

        renderer->EmitPoint(t.cl, pts.composite);
        if (pts.compositeRun)
        {
            GPU_SCOPE(t.cl, ProfilerScopes::kWaterComposite);
            WaterCompositeConstants c{};
            const UINT rw = renderer->GetRenderWidth();
            const UINT rh = renderer->GetRenderHeight();
            c.invRenderSize = float2(rw > 0 ? 1.0f / static_cast<float>(rw) : 0.0f, rh > 0 ? 1.0f / static_cast<float>(rh) : 0.0f);
            c.preExposure = render::g_preExposure; // what the water's own draw scaled by (skyParams.z)
            c.invViewProj = camera.GetInvProjMatrix() * camera.GetInvViewMatrix();
            c.camPos = camera.GetPosition();
            c.roughnessDistance = frame_->ocean ? frame_->ocean->GetRoughnessDistance() : 1.0f;
            c.uvBreakup = frame_->settings.waterReflectionSurfaceNormal ? 0u : 1u;
            // The prefilter of the undersampled reflection (water_composite_cs): sigma across the columns, half along them.
            const float prefilterSigma = std::max(frame_->settings.waterReflectionPrefilter, 0.0f);
            c.prefilter = float4(prefilterSigma, 0.5f * prefilterSigma, 0.0f, 0.0f);
            const auto compositeSamplers = std::array{ *SamplerManager::LinearClamp() };
            RecordComputeDispatch(renderer, t.cl, resources_.GetWaterCompositeMaterial().get(), resources_.GetWaterCompositeCBSizeBytes(),
                [&](uint8_t* dest) { std::memcpy(dest, &c, sizeof(c)); },
                // t0 GBAux (ID, weight), t1 GB1 (the reflection normal), t2 GB2 (the weighted sky),
                // t3 depth after the water, t4 the reflection to add.
                { D.gbAuxSRV, D.gbSRV[1], D.gbSRV[2], D.depthSRV,
                  pts.temporalRun ? D.oceanReflectionHistorySRV : D.oceanReflectionSRV },
                { D.sceneUAV },
                renderer->GetSamplerManager()->GetTable(renderer, compositeSamplers),
                rw, rh, D.scene.Get());
        }
    }
    renderer->EndThreadCommandList(t, ctx.batchIndex);
}

// ---- architecture plan R8.2: this feature's steps of the frame (SceneRenderer_Graph.cpp kFrameSteps), its Decide and Reconcile ----

// rayTracing: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideRayTracing(Renderer* renderer, const SceneFrameData& frame)
{
    // Reflection source (S8) + RT debug viz (S6), gated on hardware support. RT
    // reflections fall back to SSR on non-RT hardware (rtReflect stays false, so
    // the screen-space reflection source runs). The AS is built only when RT reflections or the debug
    // viz need it; otherwise the frame is byte-identical to the SSR/None/SkyOnly path.
    decisions_.rtSupported = renderer->IsRaytracingSupported();
    // S13: once an AS/table allocation has failed (low VRAM / descriptor exhaustion), disable RT for
    // the rest of this scene and fall back to SSR — cleanly, never a crash. Sticky
    // until the next level (rtAs_.Manager().Reset clears it).
    const bool rtFailed = rtAs_.Manager().BuildFailed() || rtAs_.Bindless().BuildFailed();
    if (rtFailed && !rtFailureLogged_)
    {
        // Once per scene via the flag (it resets with the AS manager on a level change), which is
        // narrower than LOG_WARNING_ONCE's once-per-process.
        LOG_WARNING(logging::LogCategory::RenderRt,
                    "acceleration-structure or bindless-table allocation failed; disabling RT, falling back to SSR");
        rtFailureLogged_ = true;
        // An allocation or Map that fails on a REMOVED device is the first symptom the frame sees -- the GPU hung a
        // frame earlier and nothing else noticed for ~50 s (2026-10-27). Report the removal (and DRED) now.
        renderer->ReportDeviceRemovalOnce();
    }
    decisions_.rtDebugView = decisions_.rtSupported && !rtFailed && frame.settings.rtDebugView;
    decisions_.rtReflect = decisions_.rtSupported && !rtFailed &&
                           frame.settings.reflectionSource == ReflectionSource::RT;
    decisions_.clearReflections = frame.settings.reflectionSource == ReflectionSource::None ||
                                  frame.settings.reflectionSource == ReflectionSource::SkyOnly;
    // Interior lighting plan S: the RT sky visibility traces the same TLAS, so it is one more reason
    // to build it. Without RT hardware (or after an AS failure) the sky stays open, as before.
    decisions_.skyVis = decisions_.rtSupported && !rtFailed && frame.settings.skyVisEnabled;
    // Plan D: the GI probe volume traces the same TLAS. Lighting reads it while some generation of
    // it was traced (a frame whose passes skip keeps the last atlases).
    decisions_.gi = decisions_.rtSupported && !rtFailed && frame.settings.giEnabled;
    decisions_.giApplied = decisions_.gi && ddgi_[0].Ready() && ddgi_[0].AppliedGeneration() != 0u;
    decisions_.giFar = decisions_.gi && frame.settings.giFarCascade && ddgi_[0].Ready() && ddgi_[1].Ready();
    decisions_.giFarApplied = decisions_.giFar && ddgi_[1].AppliedGeneration() != 0u;
    decisions_.rtBuildAS = decisions_.rtReflect || decisions_.rtDebugView || decisions_.skyVis || decisions_.gi;
    // S15b: glass gets traced reflections in SSR/RT modes. SkyOnly and None skip
    // the glass reflection prepass; the forward shader uses the cubemap only in
    // SkyOnly and suppresses it in None via lightCounts.w.
    decisions_.glassRefl = !decisions_.clearReflections;
    // NOTHING READS THE CLOSEST PYRAMID ANY MORE, so it is not built. The stackless HiZ traversal
    // was its only consumer and it is gone: Unreal's own SSR marches the FURTHEST chain (the one
    // GTAO already builds) at a fixed mip, and a `max`-reduced chain answers a question no pass
    // now asks. The target, its descriptors and the shader's `writeClosest` path all stay --
    // P9's screen-space GI is the next consumer and wants exactly this chain.
    decisions_.ssrHiz = false;
    if (decisions_.rtBuildAS)
    {
        rtAs_.EnsureInit(renderer);
    }
    // S11's hand-rolled RT denoise (ReflectionHistory ping-pong + rt_reflection_denoise_cs) was
    // retired in S12 and DELETED once the shared reflection temporal resolve took over the RT
    // source too -- one resolve, both sources, gated by settings.ssrTemporal. Glossy still waits
    // on DLSS-RR (S16).
}

// rayTracing.accelerationStructures: the TLAS / BLAS build (async).
void SceneRenderer::BuildRtAccelerationStructures(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // The two async passes with nothing to wait for -- the RT acceleration-structure build and the cloud shadow map --
    // are ANCHORED to this frame's prologue clear (2026-10-23). With no prereq they floated onto the PREVIOUS frame's
    // tail: the CPU runs ahead of a GPU-bound frame, so a compute segment that waits on nothing executes the moment
    // the compute queue is free, and they landed beside Main_SpotLights / Main_PointLights -- compute against compute.
    // Waiting on `pClear` puts them beside this frame's shadow cull, point shadows and G-buffer raster, where the SMs
    // have room. Measured (wind_test, level camera, wind running, interleaved x3 in one binary, every anchored run
    // faster): CPU.Frame 3.846 -> 3.812 ms, PointLights -0.022, SpotLights -0.010, PointShadows +0.019.
    // `pClear` covers the cloud noise too: that is a graphics pass registered before it, and a cross-queue wait is
    // signalled after the producer's batch, so everything earlier on the graphics queue has completed.
    if (decisions_.rtBuildAS)
    {
        // pass-flow S5: AddPass2, though this pass declares NOTHING — measured: it performs no
        // transitions (the AS build bypasses the barrier compile entirely, the AS buffers stay in
        // RAYTRACING_ACCELERATION_STRUCTURE). The builder is the whole registration, so there is no
        // second lambda that could start declaring behind the body's back.
        // ASYNC COMPUTE (step 10). The cleanest mover in the frame, and the one that tests a
        // different WORKLOAD character than RTTrace did:
        //   - it declares NOTHING, so it has no D7 hand-over problem at all — the class of blocker
        //     that stopped the ocean sim;
        //   - it runs at the top of the frame and its only consumer is Main_RTTrace, after the
        //     G-buffer, so the slack is ~1.5 ms;
        //   - its cross-queue edge comes from Main_RTTrace's explicit mtDep on it, NOT from any
        //     resource declaration. That mtDep is load-bearing (R14) and must not be tidied away.
        // An acceleration-structure build is more fixed-function than the bandwidth-bound compute
        // RTTrace runs, which is exactly why it is worth measuring separately.
        gb.pBuildAS = rg.AddPass2(RenderPass::Main_BuildAS, RenderQueue::AsyncCompute, { gb.pClear },
            [this, renderer](RenderGraphPassContext&) -> std::function<void(RenderGraphPassContext)> {
                return [this, renderer](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassBuildAS);
                    rtAs_.Build(renderer, c, *frame_, resources_.GetRtWindDeformMaterial().get());
                };
            });
    }
}

// reflections.rtTrace: the RT reflection's gather (async).
void SceneRenderer::BuildRtReflectionTrace(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    // Gather-then-shade split (async-compute prep): the RT reflection's GATHER phase, added HERE
    // -- before the shadow/lighting passes -- because its inputs (TLAS, depth, gb1, the sky
    // cubes, the CPU-filled spot/point light buffers) are complete once the G-buffer and
    // Pass_BuildAS are done. On the direct queue this only moves the cost earlier in the frame;
    // when the async plan lands, THIS pass moves to the compute queue and overlaps
    // VsmPageRender + lighting. Two landmines for that move, both deliberate today:
    //   - the TLAS/bindless reads BYPASS the barrier compile (AS buffers are undeclared), so the
    //     cross-queue edge to Pass_BuildAS must become an EXPLICIT fence -- undeclared reads
    //     generate no edge;
    //   - depth/gb1 are declared kSrvAll here (their resting state at this point, no barrier);
    //     kSrvAll contains PIXEL_SHADER_RESOURCE, which is ILLEGAL on a compute queue, so the
    //     move must re-declare them NON_PIXEL_SHADER_RESOURCE.
    if (decisions_.rtReflect && gb.pBuildAS != static_cast<size_t>(-1))
    {
        const auto& DT = gb.D;
        // ASYNC COMPUTE (step 8) — the plan's first real user of the second queue.
        //
        // Both landmines above are now handled, not merely noted:
        //   - the cross-queue edge to Pass_BuildAS comes from the explicit mtDep `{ gb.pBuildAS }`.
        //     The AS buffers are undeclared, so no resource-derived edge exists; the graph turns a
        //     graph DEPENDENCY into the fence instead (step 6), which is exactly why that mtDep is
        //     load-bearing and must not be "cleaned up" as redundant with the prereq.
        //   - depth and gb1 are declared NON_PIXEL here, and the producers (Main_VsmPageRequest,
        //     Main_Hzb) hand them over in that state (D7). kSrvAll would be illegal on this queue
        //     and the compile refuses it by name.
        // The prereq on `pHzb` is NEW and load-bearing: it is the pass that hands depth and gb1
        // over in a compute-legal state (D7). Before the move this pass acquired them itself and
        // relied on being scheduled after the G-buffer's other readers — incidental ordering that
        // the compile now rejects by name rather than tolerating.
        gb.pRtTrace = rg.AddPass2(RenderPass::Main_RTTrace, RenderQueue::AsyncCompute,
            { gb.pGbufDone, gb.pBuildAS, gb.pHzb }, { gb.pBuildAS },
            { { DT.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { DT.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { DT.rtPayload.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { DT.rtPayloadUv.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { DT.rtPayloadSky.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                const auto& DP = renderer->GetDeferredForFrame();
                if (!resources_.GetRtTraceMaterial() || DP.rtPayloadUAV.ptr == 0 ||
                    DP.rtPayloadUvUAV.ptr == 0 || DP.rtPayloadSkyUAV.ptr == 0)
                {
                    return {};
                }
                ctx.UseDeclared();
                if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                // L8, lights.gridVerify: the world grid's counters this trace adds into (a UAV, legal on this queue).
                DeclareWorldLightGridCounters(ctx, WorldLightGrid::kConsumerRt);
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassRTTrace);
                    Pass_RTTrace(renderer, c, *frame_->camera, point);
                };
            });
    }
}

// reflections: its part of the frame's decisions (DecideFrame, in kFeatures' order).
void SceneRenderer::DecideReflections(Renderer* renderer, const SceneFrameData& frame)
{
    // REFLECTION TEMPORAL RESOLVE. Born for SSR (a screen-space march is violently sensitive to
    // its jittered start). RT was assumed immune -- true on the mirror-on-flat-floor scenes it was
    // judged on, false the moment reflected FOLIAGE became subpixel at half reflection res: 1
    // sharp ray/px of sub-texel fronds boils under DLSS jitter exactly like the raw SSR buffer
    // did (user-visible on the ssr_bronze_palms mirror). One resolve, one toggle, both sources;
    // None/SkyOnly dispatch nothing to filter. The history is per-frame-set
    // like the GTAO one, so it is only valid once a previous frame at THIS reflection size has
    // written it -- a resize or a level switch has to seed instead of reading garbage.
    decisions_.reflectionTemporal = frame.settings.ssrTemporal && !decisions_.clearReflections;
    {
        const UINT rw = renderer->GetReflectionTextureWidth();
        const UINT rh = renderer->GetReflectionTextureHeight();
        ssrHistoryValid_ = decisions_.reflectionTemporal && ssrHistoryFrames_ > 0u &&
                           ssrHistoryWidth_ == rw && ssrHistoryHeight_ == rh;
        ssrHistoryFrames_ = decisions_.reflectionTemporal
            ? ((ssrHistoryWidth_ == rw && ssrHistoryHeight_ == rh) ? ssrHistoryFrames_ + 1u : 1u)
            : 0u;
        ssrHistoryWidth_ = rw;
        ssrHistoryHeight_ = rh;
    }
    // UE's SSRT color resolve is a separate temporal consumer: after finding a hit in CURRENT
    // depth it reprojects that hit into the PREVIOUS temporal SceneColor. Our Deferred.scene is
    // produced every frame, so validity must not depend on the optional reflection temporal pass.
    // A cut revision is explicit; a resize and the first frame seed from current Light instead.
    {
        const UINT rw = renderer->GetRenderWidth();
        const UINT rh = renderer->GetRenderHeight();
        const uint64_t cameraRevision = frame.camera ? frame.camera->GetHistoryRevision() : 0u;
        const bool sameHistory = frame.camera && ssrSceneColorHistoryFrames_ > 0u &&
            ssrSceneColorHistoryWidth_ == rw && ssrSceneColorHistoryHeight_ == rh &&
            ssrSceneColorCameraRevision_ == cameraRevision;
        ssrSceneColorHistoryValid_ = sameHistory;
        ssrSceneColorHistoryFrames_ = frame.camera ? (sameHistory ? ssrSceneColorHistoryFrames_ + 1u : 1u) : 0u;
        ssrSceneColorHistoryWidth_ = rw;
        ssrSceneColorHistoryHeight_ = rh;
        ssrSceneColorCameraRevision_ = cameraRevision;
    }
}

// reflections.toCompose: the reflection source, temporal, blur and compose (one CL group).
void SceneRenderer::BuildReflectionChain(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // CL group (step 5): reflection source -> reflection blur -> compose is a sequential single-dispatch
    // chain with no mtDeps. Grouping collapses its 3 command lists into 1 — the
    // per-CL prologue/acquire overhead dominates these passes' tiny record cost,
    // and the inter-pass acquire barriers become correctly-placed intra-CL barriers.
    rg.BeginCLGroup();
    // Reflection source (S8): whichever variant runs writes the same premultiplied
    // reflection buffer, so the blur + compose chain is identical. RT (S7) runs
    // instead of the screen-space source (mt-dep on Main_BuildAS; its TLAS SRV
    // bypasses the state tracker); None/SkyOnly clear the reflection buffer and
    // compose decides whether the skybox fallback is enabled.
    // Compose samples the shore-wetness texture that Main_ShoreWetness writes, but Compose is a
    // NON-FIRST member of this CL group and BeginCLGroup's contract allows an outside prereq only
    // on the FIRST member — a grouped list records as one unit, so nothing can wait in its middle.
    // The dependency therefore rides the group's first member, which orders the whole list after
    // the wetness update and keeps Compose's guarantee. Reflection waiting too costs nothing:
    // wetness is the tail of the early compute group and has long since finished.
    // The opaque RT reflection is the gather-then-shade split (Main_RTTrace upstream +
    // Main_RTResolve here); the old monolithic dispatch was deleted after a pixel-parity A/B
    // (only the HUD digits differed). rt_reflections_cs.hlsl survives for the GLASS dispatch.
    gb.useRtReflections = decisions_.rtReflect && gb.pBuildAS != (size_t)-1 &&
                                  gb.pRtTrace != (size_t)-1;
    const std::initializer_list<ResourceStateDecl> reflectDecls = {
        { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { P.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        // P6C step 6: the HiZ tracer's pyramid. Already its resting state, so this compiles to no
        // barrier -- declaring it is what makes that a fact the compile knows.
        { D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
        { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } };
    // Volumetric fog (plan A): compose samples the integrated volume, and compose is a NON-FIRST
    // member of this group too -- so the fog edge rides the first member exactly like the wetness
    // one above (RenderGraph.h:623 asserts on anything else). A run-time list: the pass exists
    // only on the frames DecideFrame registered it.
    const auto withFog = [&gb](std::initializer_list<size_t> base) {
        RenderGraph<kMainRenderGraphPassCount>::DependencyList deps;
        for (size_t d : base) { deps.push_back(d); }
        if (gb.pFog != GraphBuild::kNone) { deps.push_back(gb.pFog); }
        // Plan C2: compose reads the resolved clouds too, under the same group rule. This is compose's
        // ONLY wait on the async trace: dropped (the list was full at 4), compose read the slot's pair
        // from kFrameCount frames back whenever it got there first.
        if (gb.pCloud != GraphBuild::kNone) { RenderGraph<kMainRenderGraphPassCount>::PushDependency(deps, gb.pCloud); }
        return deps;
    };
    size_t pReflectionSource; // node the blur depends on (reflection chain end)
    if (gb.useRtReflections)
    {
        // The SHADE phase of the split: payload + lit HDR -> reflection. The only RT dispatch
        // that waits for the lighting output; the expensive trace ran long before, upstream.
        pReflectionSource = rg.AddPass2(RenderPass::Main_RTResolve,
            withFog({ gb.pSky, gb.pWetness, gb.pRtTrace }), { gb.pSky, gb.pBuildAS },
            { { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayloadUv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayloadSky.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              // An off-screen hit's sky is occluded by the reflector's sky visibility (rt_resolve_cs.hlsl).
              { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassRTResolve);
                    Pass_RTResolve(renderer, c, point);
                };
            });
        gb.pRtResolve = pReflectionSource; // L8: the trace's world-grid counters are copied after it
    }
    else if (decisions_.clearReflections)
    {
        pReflectionSource = rg.AddPass2(RenderPass::Main_ReflectionSource, withFog({ gb.pSky, gb.pWetness }), /*mtDeps=*/{},
            { { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassReflectionSource);
                    Pass_ClearReflections(renderer, c, point);
                };
            });
    }
    else
    {
        // P6C step 6: the HiZ technique marches the depth pyramid, so this orders after the build.
        // The GLASS SSR pass needs the same guarantee and gets it transitively -- it hangs off
        // Compose, which hangs off the blur, which hangs off this node.
        pReflectionSource = rg.AddPass2(RenderPass::Main_ReflectionSource, withFog({ gb.pSky, gb.pWetness, gb.pHzb }), /*mtDeps=*/{},
            reflectDecls,
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassReflectionSource);
                    Pass_ScreenSpaceReflections(renderer, c, *frame_->camera, point);
                };
            });
    }
    // pass-flow S5: each of the three variants (RT / clear / SSR) is authored with its own
    // AddPass2 — same builder shape, different pass name and first-use set. Which one exists is a
    // GRAPH-SHAPE decision and stays out here; the builder only owns what happens inside the pass.

    // SSR temporal resolve, between the trace and the glossy blur. Skipped entirely when it is not
    // active -- an unregistered pass costs nothing, a registered one still pays its barriers.
    size_t pReflectionFiltered = pReflectionSource;
    if (decisions_.reflectionTemporal)
    {
        pReflectionFiltered = rg.AddPass2(RenderPass::Main_ReflectionTemporal, { pReflectionSource },
            /*mtDeps=*/{},
            { { D.reflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              // The reflection hit's history (RT): the depth, GB0's roughness and the payload's hit distance, at rest.
              { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.rtPayload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.reflectionHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassReflectionTemporal);
                    Pass_SsrTemporal(renderer, c, point);
                };
            });
    }

    // First-use states only; the blur ping-pongs reflection<->scratch states between
    // its two dispatches inside the pass body.
    // Barrier plan step 3 chose this pass as the comparator's first test subject because it
    // exercises the hard cases in one place — `reflection` and `reflectionScratch` each take TWO
    // states inside the body, and the second pair is behind a predicate. That predicate was
    // evaluated in the Prepare AND in the body, and the note left here said "that duplication is
    // exactly what D1.1 forbids; step 5 hoists it into pass state". Step 5 never did.
    // pass-flow S6 does: the builder decides `blur` once, declares the ping-pong point from it,
    // and the body emits markers for both points and re-decides nothing.
    // The RT reflection's glossy filter (reflection_glossy_cs.hlsl) needs the trace's hit distances (the payload), so it
    // is the RT path's alone; SSR keeps the separable blur. Decided here, once, with the graph's shape.
    const bool lobeBlur = gb.useRtReflections && frame_->settings.reflectionLobeBlur && D.reflectionPyramidMips > 0 &&
                          resources_.GetReflectionPyramidMaterial() && resources_.GetReflectionGlossyMaterial();
    auto pBlur = rg.AddPass2(RenderPass::Main_ReflectionBlur, { pReflectionFiltered }, /*mtDeps=*/{},
        { { D.reflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // The resolve's output is the blur's first input; declared unconditionally so the
          // compiled barrier set does not change with a UI toggle.
          { D.reflectionHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.reflectionScratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE }, // S16: roughness drives glossy blur
          // The glossy filter's, on the same rule: the two pyramids it builds (the reflection's, the geometry's from the
          // normals and depth), the trace's hit distances.
          { D.reflectionPyramid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.reflectionGeomPyramid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
          { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.rtPayload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
        [this, renderer, lobeBlur](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DB = renderer->GetDeferredForFrame();
            BlurPoints pts{};
            ctx.UseDeclared();
            pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;
            pts.lobe = lobeBlur;
            pts.blur = !lobeBlur && resources_.GetBlurMaterial() && resources_.GetBlurCBSizeBytes() != 0;
            if (pts.lobe)
            {
                ctx.NextPoint(); // the gather reads the built pyramids and writes the reflection
                pts.gather = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DB.reflectionPyramid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DB.reflectionGeomPyramid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DB.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            else if (pts.blur)
            {
                ctx.NextPoint(); // the vertical dispatch ping-pongs the two targets
                pts.pingPong = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(DB.reflectionScratch.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DB.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            return [this, renderer, pts](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassReflectionBlur);
                Pass_ReflectionBlur(renderer, c, pts);
            };
        });

    // First-use states only; Compose transitions scene back to RENDER_TARGET
    // for the transparent pass at the end of its body.
    // gb.pWetness is deliberately NOT listed here: see the CL-group note above the reflection source.
    // It is carried by the group's first member, which orders this whole list after it.
    // Volumetric fog: compose samples the integrated volume; the ordering edge rides the group's
    // FIRST member (withFog above), because a non-first member cannot take an outside prereq.
    gb.pCompose = rg.AddPass2(RenderPass::Main_Compose, { pBlur }, /*mtDeps=*/{},
        { { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.gb2.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.gbAux.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.reflection.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // P6B item 7: compose samples the AO for specular occlusion. Ordering to the AO pass is
          // transitive through lighting, which now depends on it directly.
          { D.gtaoUpsampled.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          // Plan S: the sky specular's occlusion, lighting's own texel (ordered through lighting).
          { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
          { D.scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
        // pass-flow S6: the wetness read is gated, the hand-back point is NOT — Compose gives
        // `scene` back to the transparent pass as a render target on EVERY path, both early-outs
        // and the success tail, so the POINT is unconditional and only its content is decided.
        [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
            const auto& DC = renderer->GetDeferredForFrame();
            ctx.UseDeclared();
            const std::uint32_t apply = ctx.usePoint ? *ctx.usePoint : 0u;
            if (frame_->skybox) frame_->skybox->DeclareEnvironment(ctx, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (frame_->ocean && frame_->ocean->IsWetnessReady())
            {
                ctx.Use(frame_->ocean->GetWetnessResource(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // Volumetric fog: the integrated volume (its resting state; declared so the read is
            // named on the frames it happens).
            if (skyAtmosphere_.AerialBuilt()) ctx.Use(skyAtmosphere_.AerialResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // B6.2: compose reads the SkyView LUT for the fog's sky colour. Declared on every frame
            // the resource exists, not only when the shader reads it -- GBV flags a descriptor over
            // a NON_PIXEL resource even unread, the same rule the volume's binding follows (A5).
            if (skyAtmosphere_.ViewResource() != nullptr)
            {
                ctx.Use(skyAtmosphere_.ViewResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (decisions_.volumetricFog && DC.fogIntegrated.Get())
            {
                ctx.Use(DC.fogIntegrated.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // Plan C2: the resolved cloud pair (its rest; named on the frames it is read).
            if (decisions_.volumetricCloud && DC.cloudResolved.Get() && DC.cloudResolvedDepth.Get())
            {
                ctx.Use(DC.cloudResolved.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                ctx.Use(DC.cloudResolvedDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // The furthest HZB (t18, trace mode 0's bilateral upsampling): bound on every frame, so
            // declared on every frame -- at its rest, which Main_Hzb left it in.
            if (DC.hzb.Get())
            {
                ctx.Use(DC.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // The sky's transmittance LUT (t19, the sun's disc): bound whenever it exists, so declared then
            // -- in the state the skybox leaves it, so no barrier between them.
            if (skyAtmosphere_.TransmittanceResource() != nullptr)
            {
                ctx.Use(skyAtmosphere_.TransmittanceResource(), kSrvAll);
            }
            ctx.NextPoint();
            const std::uint32_t handBack = ctx.usePoint ? *ctx.usePoint : 0u;
            ctx.Use(DC.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            return [this, renderer, apply, handBack](RenderGraphPassContext c) {
                CPU_SCOPE(ProfilerScopes::kPassCompose);
                Pass_Compose(renderer, c, *frame_->camera, apply, handBack);
            };
        });
    rg.EndCLGroup();
}

// rayTracing.debugView: the RT debug visualization.
void SceneRenderer::BuildRtDebugView(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    // RT debug visualization (S6): runs AFTER the reflection group so it can overwrite
    // the already-consumed reflection target with ray-hit data for inspection via
    // TextureDebugViewer -> Reflection, without disturbing the composited scene. Needs
    // the TLAS (mtDep on Main_BuildAS) and reflection free (prereq/mtDep on Compose).
    // The TLAS SRV bypasses the state tracker (staged as a plain descriptor).
    if (decisions_.rtDebugView && gb.pBuildAS != (size_t)-1)
    {
        // pass-flow S5: the TLAS SRV is staged as a plain descriptor and never transitioned, so
        // the declared trio is the whole ENTRY list — but the body also hands `reflection` back to
        // its resting read state, and that transition was never registered at all (silently
        // dropped: a request may only match the current point, and there was no second point).
        // The restore point is declared on EVERY frame, the ones that do not trace too (2026-12-05):
        // the entry point has moved `reflection` to UAV either way, and a frame without a TLAS (the
        // first frames after F6, a target recreate) left it there to the frame's end -- off its
        // canonical, which the texture inspector's preview read as an SRV (GBV id=1358) and which
        // hung the GPU in a Release editor with the inspector on Reflection.
        rg.AddPass2(RenderPass::Main_RTDebug, { gb.pCompose }, { gb.pCompose, gb.pBuildAS },
            { { D.reflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
              { D.gb1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
              { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                RtDebugPoints pts{};
                ctx.UseDeclared();
                pts.apply = ctx.usePoint ? *ctx.usePoint : 0u;
                const UINT frameIndex = renderer->GetCurrentFrameIndex();
                pts.trace = resources_.GetRtDebugMaterial() && rtAs_.Bindless().FrameReady(frameIndex) &&
                            rtAs_.Manager().TlasSrvCpu(frameIndex).ptr != 0 &&
                            rtAs_.Manager().TlasInstanceCount(frameIndex) != 0;
                ctx.NextPoint();
                pts.restore = ctx.usePoint ? *ctx.usePoint : 0u;
                ctx.Use(renderer->GetDeferredForFrame().reflection.Get(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                return [this, renderer, pts](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassRTDebug);
                    Pass_RTDebug(renderer, c, *frame_->camera, pts);
                };
            });
    }
}

// glass.reflections: the glass front faces and their reflections.
void SceneRenderer::BuildGlassReflections(Renderer* renderer, GraphBuild& gb)
{
    auto& rg = gb.rg;
    const auto& D = gb.D;
    const auto& P = gb.P;
    // Off-screen glass reflections (S15b): render a glass front-face G-buffer (normal+depth)
    // then compute reflections over it into glassReflection (sampled by the forward glass pass).
    // Active in RT mode (rt_reflections_cs, incl. off-screen recompute) AND SSR mode (ssr_cs).
    // Runs after Compose so the lit opaque `light` buffer is the on-screen color source.
    // None/SkyOnly skip these passes; glass.hlsl independently suppresses or samples
    // its skybox fallback through the second b1 flag.
    gb.pGlassReflect = (size_t)-1;
    if (decisions_.glassRefl)
    {
        // pass-flow S5: the prepass-material readiness is the builder's — the body used to break
        // out of the pass AFTER declaring both targets, emitting neither barrier.
        size_t pGlassGbuf = rg.AddPass2(RenderPass::Main_GlassReflGbuffer, { gb.pCompose }, /*mtDeps=*/{},
            { { D.glassReflNormal.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET },
              { D.glassReflDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE } },
            [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                if (!resources_.GetGlassReflPrepassMaterial()) { return {}; }
                ctx.UseDeclared();
                const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                return [this, renderer, point](RenderGraphPassContext c) {
                    CPU_SCOPE(ProfilerScopes::kPassGlassReflGbuffer);
                    Pass_GlassReflGbuffer(renderer, c, *frame_->camera, *frame_->mainView, point);
                };
            });
        const std::initializer_list<ResourceStateDecl> glassReflDecls = {
            { D.glassReflNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.glassReflDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            // P6C step 6: only the SSR variant reads it, but the RT variant declaring a resource
            // already in that state costs nothing and keeps ONE decl list for both branches.
            { D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            // The RT variant occludes an off-screen hit's sky by it (rt_reflect_common.hlsli
            // RtReflectorSkyVisibility); already in that state, as the HZB.
            { D.skyVis.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
            { D.glassReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } };
        if (gb.useRtReflections && gb.pBuildAS != (size_t)-1)
        {
            // RT mode: dispatch rt_reflections_cs (needs the TLAS, so mt-dep on gb.pBuildAS).
            gb.pGlassReflect = rg.AddPass2(RenderPass::Main_GlassReflections, { pGlassGbuf }, { pGlassGbuf, gb.pBuildAS },
                glassReflDecls,
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    ctx.UseDeclared();
                    DeclareWorldLightGridCounters(ctx, WorldLightGrid::kConsumerGlass); // L8, lights.gridVerify
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    return [this, renderer, point](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassGlassReflections);
                        Pass_GlassReflections(renderer, c, *frame_->camera, point);
                    };
                });
        }
        else
        {
            // SSR mode: dispatch ssr_cs over the glass G-buffer (no TLAS, works on all HW).
            gb.pGlassReflect = rg.AddPass2(RenderPass::Main_GlassReflections, { pGlassGbuf }, /*mtDeps=*/{},
                { { D.glassReflNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.glassReflDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.light.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.hzb.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.gb0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.gbVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { P.scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE },
                  { D.glassReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS } },
                [this, renderer](RenderGraphPassContext& ctx) -> std::function<void(RenderGraphPassContext)> {
                    ctx.UseDeclared();
                    const std::uint32_t point = ctx.usePoint ? *ctx.usePoint : 0u;
                    return [this, renderer, point](RenderGraphPassContext c) {
                        CPU_SCOPE(ProfilerScopes::kPassGlassReflections);
                        Pass_GlassReflectionsSSR(renderer, c, *frame_->camera, point);
                    };
                });
        }
    }
}
