#pragma once

// Architecture plan R20.2a (12.0, p. 6): VSM's per-light page cache as a type of its own, out of VirtualShadowMap
// (R20.0's table) -- which light each view holds, the remap that moves a light's pages to its new view, the parked
// views, the clipmap's pan and the distant lights' round robin (plans S10c, S10d; UE's per-light cache entries). CPU
// state only: the passes read what it planned (VirtualShadowMap_Request.cpp the remap and the pan, _Render.cpp the
// prev-matrix follow, the parked views' staleness and the distant masks). Its vectors are as long as the views
// VirtualShadowMap was made for (`capacity` = VirtualShadowMap::ViewCount) between Create and Release.

#include <array>
#include <cstdint>
#include <vector>
#include <DirectXMath.h>

#include "rendering/shadows/VsmLayout.h" // vsm::kNumClipmapLevels, vsm::ViewProjEntry, vsm::ClipmapSquares

class VsmLightCache
{
public:
    static constexpr std::uint32_t kNoViewOwner = 0xFFFFFFFFu;
    // Plan S9e: one per view (ViewCount; SetViewOwners takes any length and keeps the first ViewCount, the rest none).
    using ViewOwners = std::vector<std::uint32_t>;
    static constexpr std::uint32_t SpotViewOwner(std::uint32_t lightIndex) { return lightIndex & 0x7FFFFFFFu; }
    static constexpr std::uint32_t PointFaceViewOwner(std::uint32_t lightIndex, std::uint32_t face)
    {
        return 0x80000000u | ((lightIndex & 0x0FFFFFFFu) << 3u) | (face & 7u);
    }
    static ViewOwners NoViewOwners(std::uint32_t views) { return ViewOwners(views, kNoViewOwner); }

    // moved = views moved (to a light's new view, a return or a parking spot); dropped = views freed for an arrival or
    // because their parked light did not come back in time (expired) or could not vouch for them (stale).
    struct RemapStats
    {
        std::uint32_t moved = 0, dropped = 0, parked = 0, returned = 0, expired = 0, stale = 0;
        std::uint64_t frames = 0;
    };
    // lights = distant this frame; updates = redraws the round robin scheduled; turned = lights that turned distant.
    struct DistantStats { std::uint32_t lights = 0; std::uint64_t updates = 0, turned = 0; };

    // VirtualShadowMap::EnsureResources: every view's light none, nothing parked or remapped, no distant view.
    void Create(std::uint32_t capacity);
    // ...ReleaseResources: a fresh pool starts with nothing to remap.
    void Release();

    // VirtualShadowMap's API of the same names (its comments): this frame's lights, the plans of the frame.
    // `remapReady` = the remap pass can run (VirtualShadowMap::RemapReady).
    void SetViewOwners(const ViewOwners& owners, std::uint32_t capacity);
    bool ViewOwnersPending() const { return nextViewOwners_ != appliedViewOwners_; }
    void PlanViewRemap(std::uint64_t frame, std::uint32_t capacity, bool remapReady);
    void PlanClipmapPan(const vsm::ClipmapSquares* squares, bool remapReady);
    void PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount, const DirectX::XMFLOAT3& camPos,
                           const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame,
                           std::uint32_t capacity);

    // What the passes read: the request pass's builder the remap and the pan, the render pass's the rest.
    bool RemapPending() const { return remapPending_; }
    const std::vector<std::uint32_t>& ViewRemap() const { return viewRemap_; }
    bool PanPending() const { return panPending_; }
    const std::array<std::uint32_t, vsm::kNumClipmapLevels>& ClipmapPan() const { return clipmapPan_; }
    // The render pass's builder moves the prev-matrix table along this frame's remap once, then says so.
    bool PrevVpRemapPending() const { return prevVpRemapPending_; }
    void PrevVpRemapApplied() { prevVpRemapPending_ = false; }
    bool IsViewParked(std::uint32_t view) const
    {
        return view < parkedOwners_.size() && parkedOwners_[view] != kNoViewOwner;
    }
    std::uint32_t ParkedCount() const { return parkedCount_; }
    // A render that could change a parked view's pages unseen: the next plan frees every parked view.
    void MarkParkedStale() { parkedStale_ = true; }
    const std::vector<std::uint32_t>& DistantMask() const { return distantMask_; }
    const std::vector<std::uint32_t>& DistantUpdate() const { return distantUpdate_; }
    const RemapStats& Remaps() const { return remapStats_; }
    const DistantStats& Distant() const { return distantStats_; }

private:
    struct DistantLight { std::uint32_t key = 0; std::uint64_t lastUpdate = 0; bool scheduled = false; };
    // Plan S10c: the lights the pages are for (applied) and this frame's (next); per OLD view the remap the GPU pass
    // applies (keep / drop / new view); whether the alloc pass runs it this frame, and whether the dirty test's
    // prevViewVp_ still has to follow it (the render pass's builder applies that).
    // Plan S9e: every per-view vector here is `capacity` long (Create sizes them, Release empties them).
    ViewOwners appliedViewOwners_;
    ViewOwners nextViewOwners_;
    std::vector<std::uint32_t> viewRemap_;
    bool remapPending_ = false;
    bool prevVpRemapPending_ = false;
    // PlanClipmapPan: this frame's moves, and each level's centre the pool's pages were made for.
    bool panPending_ = false;
    std::array<std::uint32_t, vsm::kNumClipmapLevels> clipmapPan_{};
    std::array<std::int32_t, vsm::kNumClipmapLevels> panSnapX_{};
    std::array<std::int32_t, vsm::kNumClipmapLevels> panSnapY_{};
    bool panSnapValid_ = false;
    // Per view: the light whose pages it parks (kNoViewOwner = none) and since which frame; parkedStale_ = a render since
    // could have changed them unseen (PrepareRenderPass), so the next plan frees every parked view.
    ViewOwners parkedOwners_;
    std::vector<std::uint64_t> parkedSince_;
    std::uint32_t parkedCount_ = 0;
    bool parkedStale_ = false;
    RemapStats remapStats_{};
    // Plan S10d: this frame's distant views / scheduled views (PlanDistantLights -> PrepareRenderPass), and per distant
    // light (spot owner, or a point's owner without its face bits) the frame it last redrew.
    std::vector<std::uint32_t> distantMask_;   // bit per view, (capacity + 31) / 32 words; empty = none this frame
    std::vector<std::uint32_t> distantUpdate_;
    std::vector<DistantLight> distantLights_;
    std::vector<DistantLight> distantScratch_;
    DistantStats distantStats_{};
};
