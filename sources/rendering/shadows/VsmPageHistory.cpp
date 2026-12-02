// Architecture plan R20.3c (12.0, p. 6): VsmPageHistory's methods -- the VSM page render's history (the wind's
// cross-frame state, last frame's per-view matrices), moved out of VirtualShadowMap with their bodies verbatim.
#include "rendering/shadows/VsmPageHistory.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "rendering/shadows/GpuScene.h"
#include "rendering/shadows/VsmLightCache.h"
#include "rendering/shadows/VsmSettings.h"
#include "rendering/wind/WindState.h"

// VirtualShadowMap::EnsureResources' view-sized lines (R20.3c): `views` = the capacity of that moment (plan S9e).
void VsmPageHistory::Create(std::uint32_t views)
{
    prevViewVp_.assign(views, DirectX::XMFLOAT4X4{});
    prevViewVpValid_ = false;
    prevWindRigid_.assign(views, 0u);
}

// VirtualShadowMap::ReleaseResources' lines (R20.3c). The wind's state stays, as it did.
void VsmPageHistory::Release()
{
    prevViewVp_.clear();
    prevViewVpValid_ = false;
    prevWindRigid_.clear();
}

// VirtualShadowMap::PrepareRenderPass' wind block (R20.3c), whole.
void VsmPageHistory::PlanWind(VsmPageRenderDecisions& d, GpuScene* gpuScene, const vfx::WindState* wind)
{
    // vsm.windPageMarks: which of the wind's pages the wind redraws. The shadow VS sways a vertex by the camera's xz distance,
    // to 0 at the fade's end (writeSetupCB's windFade: g_windRange while some levels are rigid, no fade when none is), so a
    // swaying caster wholly past it this frame AND last draws one rigid pose in both: its pages keep. While nothing in the
    // sway moves (the wind's clock, direction, amplitude, frequency and gust, and the camera) no page needs the wind at all.
    const DirectX::XMFLOAT3& cam = gpuScene->Cull().LastCameraPos();
    const bool fades = d.windDirtyMaxLevel > 0u && d.windDirtyMaxLevel < vsm::kNumClipmapLevels;
    const float reach = d.windDirtyMaxLevel == 0u ? 0.0f : (fades ? vsm::g_windRange : 1.0e30f);
    float state[6] = {};
    if (wind)
    {
        const float s[6] = { wind->time, wind->windDirXZ.x, wind->windDirXZ.y, wind->swayAmplitude, wind->swayFrequency,
                             wind->gustMul };
        std::memcpy(state, s, sizeof(state));
    }
    if (!windPrevValid_) { windPrevCam_[0] = cam.x; windPrevCam_[1] = cam.z; }
    const float sliceTexels = std::max(vsm::g_windSliceTexels, 0.0f);
    // A page drawn swaying keeps that pose until something dirties it: when the levels that sway, the fade or the slices
    // change, every page once (the wind starting or stopping, a new resolution's bias, a vsm.windRange edit).
    const bool reset = !windPrevValid_ || d.windDirtyMaxLevel != windPrevLevels_ || reach != windPrevReach_ ||
                       sliceTexels != windPrevSlice_;
    if (windPrevValid_ && reset) { d.forceAll = 1u; }
    const bool still = windPrevValid_ && std::memcmp(state, windPrevState_, sizeof(state)) == 0 &&
                       cam.x == windPrevCam_[0] && cam.z == windPrevCam_[1];
    d.windPageMarks = vsm::g_windPageMarks ? 1u : 0u;
    d.windReach = (d.windPageMarks != 0u && still) ? 0.0f : reach;
    d.windCams[0] = cam.x;
    d.windCams[1] = cam.z;
    d.windCams[2] = windPrevCam_[0];
    d.windCams[3] = windPrevCam_[1];
    d.windFadeCam[0] = cam.x;
    d.windFadeCam[1] = cam.y;
    d.windFadeCam[2] = cam.z;

    // vsm.windSliceTexels: each wind level takes the wind's pose when its fastest vertex could have moved that many of the
    // level's texels since it last took it -- by the wind's own clock (so a held wind takes none) -- or when the camera
    // the sway fades round has moved the fade by as much (3 x the offset over the reach a metre: smoothstep's slope).
    // Where the step is shorter than a frame the slice changes every frame: such a level takes every pose.
    const DirectX::XMFLOAT4 live0(wind ? wind->time : 0.0f, wind ? wind->prevTime : 0.0f,
                                  wind ? wind->windDirXZ.x : 0.0f, wind ? wind->windDirXZ.y : 0.0f);
    const DirectX::XMFLOAT4 live1(wind ? wind->swayAmplitude : 0.0f, wind ? wind->swayFrequency : 0.0f,
                                  wind ? wind->gustMul : 1.0f, wind ? wind->prevGustMul : 1.0f);
    const DirectX::XMFLOAT4 liveFade(cam.x, cam.y, cam.z, fades ? vsm::g_windRange : 0.0f);
    float speed = 0.0f, offset = 0.0f;
    if (wind && d.windDirtyMaxLevel != 0u)
    {
        const float gustAmp = std::max(wind->gustAmplitude, 0.0f);
        // GustNoise's rate: smoothstep' 1.5 x 0.5 x 2 pi x the three layers' weighted frequencies (0.993 x gustFrequencyHz).
        const float gustRate = gustAmp * 0.75f * 6.2831853f * 0.993f * std::max(wind->gustFrequencyHz, 0.0f);
        speed = gpuScene->WindSpeedBound(wind->swayAmplitude, wind->swayFrequency, 1.0f + gustAmp, gustRate);
        offset = gpuScene->WindOffsetBound(wind->swayAmplitude, 1.0f + gustAmp);
    }
    d.windTickMask = 0u;
    for (std::uint32_t L = 0; L < vsm::kNumClipmapLevels; ++L)
    {
        bool take = reset || L >= d.windDirtyMaxLevel || sliceTexels <= 0.0f || speed <= 0.0f;
        std::int64_t slice = windLevelSlice_[L];
        if (!take)
        {
            // The level's texel: 4 radii of 2^(level + 1) cm over the clipmap's 16384 texels.
            const float texel = std::ldexp(1.0f, static_cast<int>(vsm::g_clipmapFirstLevel + L) + 3) /
                                static_cast<float>(vsm::kClipmapVirtualRes) * 0.01f;
            const float budget = sliceTexels * texel;
            slice = static_cast<std::int64_t>(std::floor(static_cast<double>(live0.x) * speed / budget));
            const float camDx = cam.x - windLevelCam_[L][0], camDz = cam.z - windLevelCam_[L][1];
            const float camLimit = (fades && offset > 0.0f) ? budget * vsm::g_windRange / (3.0f * offset) : 1.0e30f;
            const DirectX::XMFLOAT4& held1 = windLevelPose_[L * 3 + 1];
            const DirectX::XMFLOAT4& held0 = windLevelPose_[L * 3];
            take = slice != windLevelSlice_[L] || camDx * camDx + camDz * camDz > camLimit * camLimit ||
                   held1.x != live1.x || held1.y != live1.y || held0.z != live0.z || held0.w != live0.w;
        }
        if (take)
        {
            d.windTickMask |= 1u << L;
            windLevelSlice_[L] = slice;
            windLevelCam_[L][2] = reset ? cam.x : windLevelCam_[L][0];
            windLevelCam_[L][3] = reset ? cam.z : windLevelCam_[L][1];
            windLevelCam_[L][0] = cam.x;
            windLevelCam_[L][1] = cam.z;
            windLevelPose_[L * 3] = live0;
            windLevelPose_[L * 3 + 1] = live1;
            windLevelPose_[L * 3 + 2] = liveFade;
        }
        d.windLevelPose[L * 3] = windLevelPose_[L * 3];
        d.windLevelPose[L * 3 + 1] = windLevelPose_[L * 3 + 1];
        d.windLevelPose[L * 3 + 2] = windLevelPose_[L * 3 + 2];
        d.windLevelCams[L] = DirectX::XMFLOAT4(windLevelCam_[L][0], windLevelCam_[L][1], windLevelCam_[L][2], windLevelCam_[L][3]);
    }

    windPrevValid_ = true;
    windPrevCam_[0] = cam.x;
    windPrevCam_[1] = cam.z;
    std::memcpy(windPrevState_, state, sizeof(state));
    windPrevLevels_ = d.windDirtyMaxLevel;
    windPrevReach_ = reach;
    windPrevSlice_ = sliceTexels;
}

// VirtualShadowMap::RecordPageRender's history (R20.3c): last frame's matrices remapped with their lights, each view's
// change against this frame's into `viewDirty`, and the matrices the scatter's prev-pyramid test takes (returned).
// `viewsCap` = VirtualShadowMap's view capacity, `viewCount` = this frame's views (<= viewsCap).
std::vector<DirectX::XMFLOAT4X4> VsmPageHistory::CompareViews(const vsm::ViewProjEntry* views, std::uint32_t viewCount,
                                                             std::uint32_t viewsCap, VsmLightCache& lightCache,
                                                             std::vector<std::uint8_t>& viewDirty)
{
    // S5b.2: last frame's matrices, kept for the scatter's prev-pyramid test before the compare
    // below replaces them with this frame's.
    // Plan S10c: views whose light moved this frame carry that light's last matrix (its pages came along).
    if (lightCache.PrevVpRemapPending())
    {
        const std::vector<DirectX::XMFLOAT4X4> before = prevViewVp_;
        const std::vector<std::uint8_t> rigidBefore = prevWindRigid_;
        for (std::uint32_t u = 0; u < viewsCap && u < lightCache.ViewRemap().size(); ++u)
        {
            if (lightCache.ViewRemap()[u] < viewsCap) { prevViewVp_[lightCache.ViewRemap()[u]] = before[u]; }
            if (lightCache.ViewRemap()[u] < viewsCap && u < rigidBefore.size() && lightCache.ViewRemap()[u] < prevWindRigid_.size())
            {
                prevWindRigid_[lightCache.ViewRemap()[u]] = rigidBefore[u];
            }
        }
        lightCache.PrevVpRemapApplied();
    }
    std::vector<DirectX::XMFLOAT4X4> prevVp = prevViewVp_;
    {
        for (std::uint32_t v = 0; v < viewCount; ++v)
        {
            // Plan S10c: a parked view keeps its light's matrix -- the compare against the empty slot's zero would dirty
            // (clear) its pages, and the matrix is what its light is checked against when it comes back.
            if (lightCache.IsViewParked(v)) { continue; }
            bool changed = !prevViewVpValid_ ||
                std::memcmp(&prevViewVp_[v], &views[v].viewProj, sizeof(DirectX::XMFLOAT4X4)) != 0;
            if (changed && prevViewVpValid_ && vsm::IsClipmapView(v) && lightCache.ClipmapPan()[v - vsm::kClipmapFirstView] != 0u)
            {
                DirectX::XMFLOAT4X4 before = prevViewVp_[v];
                before._41 = views[v].viewProj._41;
                before._42 = views[v].viewProj._42;
                if (std::memcmp(&before, &views[v].viewProj, sizeof(DirectX::XMFLOAT4X4)) == 0)
                {
                    changed = false;
                    prevVp[v] = views[v].viewProj; // the page's content did not move, its address did: the prev-pyramid test takes the new one
                }
            }
            if (changed) { viewDirty[v] = 1u; }
            prevViewVp_[v] = views[v].viewProj;
            // render::g_localShadowWindRange: a light that crossed the range redraws its pages once in the new mode.
            const std::uint8_t rigid = views[v].mip.y != 0.0f ? 1u : 0u;
            if (v < prevWindRigid_.size())
            {
                if (prevWindRigid_[v] != rigid) { viewDirty[v] = 1u; }
                prevWindRigid_[v] = rigid;
            }
        }
        prevViewVpValid_ = true;
    }
    return prevVp;
}
