// ShadowGpuData: the cull validator -- PollValidation and the CPU tests it holds the GPU's rows to.
// (Architecture plan R8.3: the class's definition split by responsibility, bodies unchanged; the GPU scene itself is
// ShadowGpuData.cpp.)
#include "rendering/shadows/ShadowGpuData.h"

#include "core/logging/Log.h"
#include "core/profiling/ProfilerScopes.h"
#include "core/profiling/Profiler.h"
#include "core/task/TaskSystem.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/math/Frustum.h"
#include "materials/MaterialData.h" // C2: per-slot alphaMask/alphaCutoff/albedo for masked shadows
#include "rendering/core/Renderer.h"
#include "rendering/core/GpuIdlePoint.h" // R8.1: UpdateForFrame's rebuild waits through the frame's one idle point
#include "rendering/core/RenderGraph.h" // PrepareCullPass takes a RenderGraphPassContext&
#include "rendering/core/ComputeDispatch.h"
#include "rhi/CommandListBindState.h" // A6: the merged draws bypass the bind cache
#include "rendering/core/RasterSettings.h"       // A6: raster.bindless gates the merged path
#include "rhi/Device.h"       // GbvEnabled: GBV takes the per-group path (id=1044)
#include "rhi/GpuAlloc.h"
#include "rhi/DeferredRelease.h"      // R16.9: an outgrown ring, the old mega buffers
#include <chrono>                                // A6: the throttled readout
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h" // render::g_shadowLodBias + ShadowTierBaseLod (per-view LOD)
#include "rendering/shadows/VirtualShadowMap.h" // vsm::kNumCascades / kNumClipmapLevels (view tiers)
#include "rendering/lighting/LightManager.h"
#include "rendering/renderables/GBufferRenderable.h" // C2: per-slot MaterialData accessor
#include "rendering/renderables/RenderableObject.h"
#include "rendering/renderables/IInstanceable.h"
#include "rendering/renderables/InstanceTypes.h" // Tessy N5: MaterialSurfaceParamsGpu by mesh group
#include "rendering/shadows/ShadowSettings.h"
#include "rendering/shadows/TessySettings.h" // Tessy N4: tessy::g_atlas
#include "rendering/wind/WindState.h" // W8: g_windFadeStart/End (distance-fade mover re-check)
#include "shaders/shared/shadow_cull.h" // ShadowCullCB's fields, once (R5.3)
#include "shaders/shared/tessy_atlas_cull.h" // AtlasCullCB's fields, once (R5.3)

namespace
{
// The positive-vertex test over planes [first, first + count) -- shadow_cull_cs.hlsl's PlanesPass.
bool CpuPlanesPass(const render::ShadowViewFrustum& vf, std::uint32_t first, std::uint32_t count, const render::CasterBounds& b)
{
    for (std::uint32_t i = first; i < first + count; ++i)
    {
        const DirectX::XMFLOAT4& p = vf.planes[i];
        const float signedDist = p.x * b.center.x + p.y * b.center.y + p.z * b.center.z + p.w;
        const float projRadius = std::abs(p.x) * b.halfExtents.x + std::abs(p.y) * b.halfExtents.y + std::abs(p.z) * b.halfExtents.z;
        if (signedDist + projRadius < 0.0f) { return false; }
    }
    return true;
}

// Plan S9e: shadow_cull_cs.hlsl's LightBoundsPass -- the box against the light's sphere, its bounding sphere against a
// spot's cone (UE USpotLightComponent::AffectsBounds).
bool CpuLightBoundsPass(const DirectX::XMFLOAT4& sphere, const DirectX::XMFLOAT4& cone, const render::CasterBounds& b)
{
    if (sphere.w >= 0.0f)
    {
        const float dx = std::max(std::abs(b.center.x - sphere.x) - b.halfExtents.x, 0.0f);
        const float dy = std::max(std::abs(b.center.y - sphere.y) - b.halfExtents.y, 0.0f);
        const float dz = std::max(std::abs(b.center.z - sphere.z) - b.halfExtents.z, 0.0f);
        if (dx * dx + dy * dy + dz * dz > sphere.w * sphere.w) { return false; }
    }
    if (cone.w <= 1.0f)
    {
        const float r = b.center.w;
        const float cosA = cone.w;
        const float sinA = std::sqrt(std::clamp(1.0f - cosA * cosA, 0.0f, 1.0f));
        const float pull = r / std::max(sinA, 1e-4f);
        float dx = b.center.x - (sphere.x - pull * cone.x);
        float dy = b.center.y - (sphere.y - pull * cone.y);
        float dz = b.center.z - (sphere.z - pull * cone.z);
        float dsqr = dx * dx + dy * dy + dz * dz;
        float e = cone.x * dx + cone.y * dy + cone.z * dz;
        if (!(e > 0.0f && e * e >= dsqr * (cosA * cosA))) { return false; }
        dx = b.center.x - sphere.x;
        dy = b.center.y - sphere.y;
        dz = b.center.z - sphere.z;
        dsqr = dx * dx + dy * dy + dz * dz;
        e = -(cone.x * dx + cone.y * dy + cone.z * dz);
        if (e > 0.0f && e * e >= dsqr * (sinA * sinA)) { return dsqr <= r * r; }
    }
    return true;
}
} // namespace

void ShadowGpuData::PollValidation(Renderer* renderer)
{
    if (validator_.valState_ != 1 || !renderer || !validator_.valReadback_) { return; }
    // Wait until the fence for the readback frame has surely passed (BeginFrame waits on the
    // slot's fence kFrameCount frames later), so the copy has completed on the GPU.
    if (renderer->GetTotalFrameNumber() < validator_.valFrame_ + render::kFrameCount) { return; }

    const size_t argBytes = static_cast<size_t>(validator_.valViews_) * validator_.valGroups_ * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    const size_t camBytes = validator_.valCamOn_ ? static_cast<size_t>(validator_.valCamGroups_) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : 0u;
    D3D12_RANGE readRange{ 0, indirectArgs_.regionBytes + (validator_.valCamHzbOn_ ? camArgs_.regionBytes + kHzbStatsBytes : camBytes) };
    void* mapped = nullptr;
    if (FAILED(validator_.valReadback_->Map(0, &readRange, &mapped)) || !mapped)
    {
        validator_.valState_ = 2;
        return;
    }
    const auto* args = reinterpret_cast<const D3D12_DRAW_INDEXED_ARGUMENTS*>(mapped);

    std::vector<std::uint32_t> gpuTotal(validator_.valViews_, 0);
    for (std::uint32_t v = 0; v < validator_.valViews_; ++v)
    {
        for (std::uint32_t g = 0; g < validator_.valGroups_; ++g)
        {
            gpuTotal[v] += args[v * validator_.valGroups_ + g].InstanceCount;
        }
    }
    // S4: the camera row sits behind the shadow rows (its own region, copied at that offset).
    std::uint32_t gpuCam = 0;
    if (validator_.valCamOn_)
    {
        const auto* camArgs = reinterpret_cast<const D3D12_DRAW_INDEXED_ARGUMENTS*>(
            static_cast<const std::uint8_t*>(mapped) + indirectArgs_.regionBytes);
        for (std::uint32_t g = 0; g < validator_.valCamGroups_; ++g) { gpuCam += camArgs[g].InstanceCount; }
    }
    // S5: the entries the main cull deferred instead of emitting, with pass A's weight -- the
    // camera row is EXACTLY those short of the frustum reference (the post pass's verdicts are
    // not part of the check: they depend on this frame's depth, which the CPU cannot mirror).
    std::uint32_t gpuCamDeferred = 0;
    if (validator_.valCamHzbOn_)
    {
        std::memcpy(validator_.valCounters_.data(), static_cast<const std::uint8_t*>(mapped) + indirectArgs_.regionBytes + camArgs_.regionBytes, kHzbStatsBytes);
        gpuCamDeferred = validator_.valCounters_[9];
    }
    const D3D12_RANGE noWrite{ 0, 0 };
    validator_.valReadback_->Unmap(0, &noWrite);
    (void)argBytes;

    // CPU per-view totals from the snapshot (same positive-vertex test as shadow_cull_cs.hlsl).
    std::uint32_t mismatchViews = 0, firstView = 0, firstCpu = 0, firstGpu = 0;
    std::uint64_t localStages[3] = {}, localDrawn = 0; // S9e: local caster draws after the frustum, bounds, hull; final
    std::string mismatchList;
    for (std::uint32_t v = 0; v < validator_.valViews_; ++v)
    {
        const render::ShadowViewFrustum& vf = validator_.valFrustums_[v];
        const bool localView = render::IsLocalShadowView(v);
        std::uint32_t cpu = 0;
        for (std::uint32_t c = 0; c < validator_.valCasters_; ++c)
        {
            const render::CasterBounds& b = validator_.valBounds_[c];
            if (b.halfExtents.w != 0.0f) { continue; } // Cast Shadow off: the camera's only (FillBounds)
            bool visible;
            if (localView)
            {
                // S9e: the validation frame never splits, so every caster takes the hull and the threshold too. The
                // stages are counted for the verdict line (what each test removed at this view).
                const float dx = b.center.x - validator_.valLocalCamPos_.x, dy = b.center.y - validator_.valLocalCamPos_.y, dz = b.center.z - validator_.valLocalCamPos_.z;
                const bool tiny = validator_.valLocalRadiusSq_ > 0.0f && c < validator_.valGiFirst_ &&
                                  b.center.w * b.center.w <= validator_.valLocalRadiusSq_ * (dx * dx + dy * dy + dz * dz);
                visible = CpuPlanesPass(vf, 0u, render::kLocalViewFrustumPlanes, b);
                if (visible) { ++localStages[0]; }
                visible = visible &&
                          CpuLightBoundsPass(vf.planes[render::kLocalViewSphereSlot], vf.planes[render::kLocalViewConeSlot], b);
                if (visible) { ++localStages[1]; }
                visible = visible && CpuPlanesPass(vf, render::kLocalViewHullFirst, render::kLocalViewHullPlanes, b);
                if (visible) { ++localStages[2]; }
                visible = visible && !tiny;
                if (visible) { ++localDrawn; }
            }
            else
            {
                visible = CpuPlanesPass(vf, 0u, render::kShadowViewPlanes, b);
            }
            if (visible) { ++cpu; }
        }
        if (cpu != gpuTotal[v])
        {
            if (mismatchViews == 0) { firstView = v; firstCpu = cpu; firstGpu = gpuTotal[v]; }
            // Which views, with both counts: cascades-only with gpu=0 reads as an ordering problem
            // (copy before dispatch); gpu>0 on a sentinel (reject-all) slot reads as the GPU seeing
            // different plane bytes than the CPU mirror. The verdict line alone cannot tell them apart.
            if (mismatchViews < 16)
            {
                char one[48];
                std::snprintf(one, sizeof(one), " v%u:cpu=%u/gpu=%u", v, cpu, gpuTotal[v]);
                mismatchList += one;
            }
            ++mismatchViews;
        }
    }

    // S4: the camera row -- the same frustum test with the camera's planes (the slot past the
    // shadow views), gated by this frame's eligibility + skip flags, a fading caster twice: the
    // CPU twin of the camera branch in shadow_cull_cs.hlsl.
    std::uint32_t cpuCam = 0;
    bool camMismatch = false;
    if (validator_.valCamOn_ && validator_.valFrustums_.size() > render::MaxShadowViews())
    {
        const render::ShadowViewFrustum& vf = validator_.valFrustums_[render::MaxShadowViews()];
        for (std::uint32_t c = 0; c < validator_.valCasters_ && c < validator_.valCam_.size(); ++c)
        {
            if ((validator_.valCam_[c] & 3u) != 1u) { continue; }
            const render::CasterBounds& b = validator_.valBounds_[c];
            bool visible = true;
            for (int i = 0; i < static_cast<int>(render::kShadowViewPlanes); ++i)
            {
                const DirectX::XMFLOAT4& p = vf.planes[i];
                const float signedDist = p.x * b.center.x + p.y * b.center.y + p.z * b.center.z + p.w;
                const float projRadius = std::abs(p.x) * b.halfExtents.x + std::abs(p.y) * b.halfExtents.y + std::abs(p.z) * b.halfExtents.z;
                if (signedDist + projRadius < 0.0f) { visible = false; break; }
            }
            if (!visible) { continue; }
            ++cpuCam;
            if (c < validator_.valFade_.size() && validator_.valFade_[c] > 0.0f) { ++cpuCam; }
        }
        camMismatch = cpuCam != gpuCam + gpuCamDeferred;
    }

    char buf[512];
    if (mismatchViews == 0 && !camMismatch)
    {
        if (validator_.valCamOn_)
        {
            std::snprintf(buf, sizeof(buf),
                "[ShadowGpuData] cull validation PASS: %u views + camera match CPU (%u casters, %u groups; camera %u + %u deferred).\n",
                validator_.valViews_, validator_.valCasters_, validator_.valGroups_, gpuCam, gpuCamDeferred);
        }
        else
        {
            std::snprintf(buf, sizeof(buf),
                "[ShadowGpuData] cull validation PASS: %u views match CPU (%u casters, %u groups).\n",
                validator_.valViews_, validator_.valCasters_, validator_.valGroups_);
        }
    }
    else
    {
        std::snprintf(buf, sizeof(buf),
            "[ShadowGpuData] cull validation MISMATCH: %u/%u views differ (first view %u: cpu=%u gpu=%u).%s%s cam cpu=%u/gpu=%u+%u deferred\n",
            mismatchViews, validator_.valViews_, firstView, firstCpu, firstGpu, mismatchList.c_str(),
            camMismatch ? " CAMERA row differs:" : "", cpuCam, gpuCam, gpuCamDeferred);
        mismatchViews = std::max(mismatchViews, camMismatch ? 1u : 0u);
    }
    // The verdict this validation exists to produce, readable (session log) by the gate runs that
    // trust it.
    logging::WriteRaw(mismatchViews == 0 ? logging::LogLevel::Info : logging::LogLevel::Warning,
                      logging::LogCategory::RenderShadow, buf);
    // S9e: what UE's caster culling removed from the local views at this view (the CPU reference's own stages).
    if (localStages[0] > 0)
    {
        LOG_INFO(logging::LogCategory::RenderShadow,
                 "local shadow caster cull: {} draws inside the views' frusta, {} touch their light, {} in the light + "
                 "camera hull, {} above the radius threshold",
                 localStages[0], localStages[1], localStages[2], localDrawn);
    }
    validator_.valState_ = 2;
}
