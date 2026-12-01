// ShadowCullValidator: the cull validator -- Poll and the CPU tests it holds the GPU's rows to. (Architecture plan R8.3
// split it out of ShadowGpuData's definition as ShadowGpuData_Validation.cpp; R19.1 made it a type of its own.)
#include "rendering/shadows/ShadowCullValidator.h"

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

void ShadowCullValidator::Poll(Renderer* renderer, std::size_t argsRegionBytes, std::size_t camRegionBytes)
{
    if (valState_ != 1 || !renderer || !valReadback_) { return; }
    // Wait until the fence for the readback frame has surely passed (BeginFrame waits on the
    // slot's fence kFrameCount frames later), so the copy has completed on the GPU.
    if (renderer->GetTotalFrameNumber() < valFrame_ + render::kFrameCount) { return; }

    const size_t argBytes = static_cast<size_t>(valViews_) * valGroups_ * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    const size_t camBytes = valCamOn_ ? static_cast<size_t>(valCamGroups_) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : 0u;
    D3D12_RANGE readRange{ 0, argsRegionBytes + (valCamHzbOn_ ? camRegionBytes + kCountersBytes : camBytes) };
    void* mapped = nullptr;
    if (FAILED(valReadback_->Map(0, &readRange, &mapped)) || !mapped)
    {
        valState_ = 2;
        return;
    }
    const auto* args = reinterpret_cast<const D3D12_DRAW_INDEXED_ARGUMENTS*>(mapped);

    std::vector<std::uint32_t> gpuTotal(valViews_, 0);
    for (std::uint32_t v = 0; v < valViews_; ++v)
    {
        for (std::uint32_t g = 0; g < valGroups_; ++g)
        {
            gpuTotal[v] += args[v * valGroups_ + g].InstanceCount;
        }
    }
    // S4: the camera row sits behind the shadow rows (its own region, copied at that offset).
    std::uint32_t gpuCam = 0;
    if (valCamOn_)
    {
        const auto* camArgs = reinterpret_cast<const D3D12_DRAW_INDEXED_ARGUMENTS*>(
            static_cast<const std::uint8_t*>(mapped) + argsRegionBytes);
        for (std::uint32_t g = 0; g < valCamGroups_; ++g) { gpuCam += camArgs[g].InstanceCount; }
    }
    // S5: the entries the main cull deferred instead of emitting, with pass A's weight -- the
    // camera row is EXACTLY those short of the frustum reference (the post pass's verdicts are
    // not part of the check: they depend on this frame's depth, which the CPU cannot mirror).
    std::uint32_t gpuCamDeferred = 0;
    if (valCamHzbOn_)
    {
        std::memcpy(valCounters_.data(), static_cast<const std::uint8_t*>(mapped) + argsRegionBytes + camRegionBytes, kCountersBytes);
        gpuCamDeferred = valCounters_[9];
    }
    const D3D12_RANGE noWrite{ 0, 0 };
    valReadback_->Unmap(0, &noWrite);
    (void)argBytes;

    // CPU per-view totals from the snapshot (same positive-vertex test as shadow_cull_cs.hlsl).
    std::uint32_t mismatchViews = 0, firstView = 0, firstCpu = 0, firstGpu = 0;
    std::uint64_t localStages[3] = {}, localDrawn = 0; // S9e: local caster draws after the frustum, bounds, hull; final
    std::string mismatchList;
    for (std::uint32_t v = 0; v < valViews_; ++v)
    {
        const render::ShadowViewFrustum& vf = valFrustums_[v];
        const bool localView = render::IsLocalShadowView(v);
        std::uint32_t cpu = 0;
        for (std::uint32_t c = 0; c < valCasters_; ++c)
        {
            const render::CasterBounds& b = valBounds_[c];
            if (b.halfExtents.w != 0.0f) { continue; } // Cast Shadow off: the camera's only (FillBounds)
            bool visible;
            if (localView)
            {
                // S9e: the validation frame never splits, so every caster takes the hull and the threshold too. The
                // stages are counted for the verdict line (what each test removed at this view).
                const float dx = b.center.x - valLocalCamPos_.x, dy = b.center.y - valLocalCamPos_.y, dz = b.center.z - valLocalCamPos_.z;
                const bool tiny = valLocalRadiusSq_ > 0.0f && c < valGiFirst_ &&
                                  b.center.w * b.center.w <= valLocalRadiusSq_ * (dx * dx + dy * dy + dz * dz);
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
    if (valCamOn_ && valFrustums_.size() > render::MaxShadowViews())
    {
        const render::ShadowViewFrustum& vf = valFrustums_[render::MaxShadowViews()];
        for (std::uint32_t c = 0; c < valCasters_ && c < valCam_.size(); ++c)
        {
            if ((valCam_[c] & 3u) != 1u) { continue; }
            const render::CasterBounds& b = valBounds_[c];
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
            if (c < valFade_.size() && valFade_[c] > 0.0f) { ++cpuCam; }
        }
        camMismatch = cpuCam != gpuCam + gpuCamDeferred;
    }

    char buf[512];
    if (mismatchViews == 0 && !camMismatch)
    {
        if (valCamOn_)
        {
            std::snprintf(buf, sizeof(buf),
                "[ShadowGpuData] cull validation PASS: %u views + camera match CPU (%u casters, %u groups; camera %u + %u deferred).\n",
                valViews_, valCasters_, valGroups_, gpuCam, gpuCamDeferred);
        }
        else
        {
            std::snprintf(buf, sizeof(buf),
                "[ShadowGpuData] cull validation PASS: %u views match CPU (%u casters, %u groups).\n",
                valViews_, valCasters_, valGroups_);
        }
    }
    else
    {
        std::snprintf(buf, sizeof(buf),
            "[ShadowGpuData] cull validation MISMATCH: %u/%u views differ (first view %u: cpu=%u gpu=%u).%s%s cam cpu=%u/gpu=%u+%u deferred\n",
            mismatchViews, valViews_, firstView, firstCpu, firstGpu, mismatchList.c_str(),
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
    valState_ = 2;
}

void ShadowCullValidator::EnsureReadback(Renderer* renderer, size_t bytes)
{
    if (!renderer || !renderer->GetDevice() || bytes == 0) { return; }
    if (valReadback_ && valReadback_->GetDesc().Width >= bytes) { return; }
    valReadback_.Reset();

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    gpu::CreateCommittedResource(renderer->GetDevice(),
        &heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        MemTag::ShadowGpuData, L"ShadowGpuData.ValidationReadback",
        IID_PPV_ARGS(valReadback_.GetAddressOf()));
}

void ShadowCullValidator::Arm(const Inputs& in)
{
    valBounds_ = in.bounds;
    valFrustums_ = in.frustums;
    valLocalCamPos_ = in.localCamPos;
    valLocalRadiusSq_ = in.localRadiusSq;
    valGiFirst_ = in.giFirst;
    valCamOn_ = in.camOn;
    valCamHzbOn_ = in.camHzbOn;
    valCam_ = in.cam;
    valFade_ = in.fade;
    valCamGroups_ = in.camGroups;
    valCasters_ = in.casters;
    valViews_ = in.views;
    valGroups_ = in.groups;
    valFrame_ = in.frame;
    valState_ = 1;
}
