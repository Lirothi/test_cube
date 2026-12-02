#pragma once

// Architecture plan R20.3c (12.0, p. 6): the VSM page render's history as a type of its own, out of VirtualShadowMap
// (R20.0's table) -- the wind's cross-frame state (vsm.windPageMarks, vsm.windSliceTexels) and last frame's per-view
// matrices with their rigid flags (the page cache's moved views, the HZB's prev-pyramid test). The state stays open
// (`history_.x_`) while the methods that read it are VirtualShadowMap's (R20.3c diff 2 moves them).

#include <cstdint>
#include <vector>
#include <DirectXMath.h>

#include "rendering/shadows/VsmLayout.h" // vsm::kNumClipmapLevels

class VsmPageHistory
{
public:
    // vsm.windPageMarks' cross-frame state (PrepareRenderPass): last frame's camera xz (the fade's centre), the wind it drew
    // (time, direction, amplitude, frequency, gust), and the levels / reach it swayed -- a change of those redraws every page
    // once, since a page drawn swaying keeps that pose until something dirties it.
    bool windPrevValid_ = false;
    float windPrevCam_[2] = {};
    float windPrevState_[6] = {};
    std::uint32_t windPrevLevels_ = 0u;
    float windPrevReach_ = 0.0f;
    float windPrevSlice_ = 0.0f;
    // vsm.windSliceTexels: per clipmap level, the slice of the wind's clock it last took, the pose it took then and the
    // camera xz it took it at (and the one before).
    std::int64_t windLevelSlice_[vsm::kNumClipmapLevels] = {};
    DirectX::XMFLOAT4 windLevelPose_[vsm::kNumClipmapLevels * 3] = {};
    float windLevelCam_[vsm::kNumClipmapLevels][4] = {};
    // Last frame's per-view matrices (page cache: a moved view re-renders wholesale; see
    // gViewDirtyMask in vsm_page_setup_cs.hlsl).
    std::vector<DirectX::XMFLOAT4X4> prevViewVp_; // views_ (plan S9e)
    // render::g_localShadowWindRange: each view's rigid flag last frame -- a change redraws the view once, so no page keeps a
    // swayed pose under a rigid light (or the reverse). views_, follows the remap like prevViewVp_.
    std::vector<std::uint8_t> prevWindRigid_;
    bool prevViewVpValid_ = false;
};
