#pragma once

// Architecture plan R20.2a (12.0, p. 6): VSM's per-light page cache as a type of its own, out of VirtualShadowMap
// (R20.0's table) -- which light each view holds, the remap that moves a light's pages to its new view, the parked
// views, the clipmap's pan and the distant lights' round robin (plans S10c, S10d; UE's per-light cache entries). CPU
// state only: the passes read what it planned. The state stays open (`lightCache_.x_`) while the methods that bind
// it are VirtualShadowMap's (R20.2a diff 2 moves them).

#include <array>
#include <cstdint>
#include <vector>

#include "rendering/shadows/VsmLayout.h" // vsm::kNumClipmapLevels

class VsmLightCache
{
public:
    static constexpr std::uint32_t kNoViewOwner = 0xFFFFFFFFu;
    // Plan S9e: one per view (ViewCount; SetViewOwners takes any length and keeps the first ViewCount, the rest none).
    using ViewOwners = std::vector<std::uint32_t>;

    // moved = views moved (to a light's new view, a return or a parking spot); dropped = views freed for an arrival or
    // because their parked light did not come back in time (expired) or could not vouch for them (stale).
    struct RemapStats
    {
        std::uint32_t moved = 0, dropped = 0, parked = 0, returned = 0, expired = 0, stale = 0;
        std::uint64_t frames = 0;
    };
    // lights = distant this frame; updates = redraws the round robin scheduled; turned = lights that turned distant.
    struct DistantStats { std::uint32_t lights = 0; std::uint64_t updates = 0, turned = 0; };
    struct DistantLight { std::uint32_t key = 0; std::uint64_t lastUpdate = 0; bool scheduled = false; };

    // Plan S10c: the lights the pages are for (applied) and this frame's (next); per OLD view the remap the GPU pass
    // applies (keep / drop / new view); whether the alloc pass runs it this frame, and whether the dirty test's
    // prevViewVp_ still has to follow it (the render pass's builder applies that).
    // Plan S9e: every per-view vector here is views_ long (EnsureResources sizes them, ReleaseResources empties them).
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
    std::vector<std::uint32_t> distantMask_;   // bit per view, (views_ + 31) / 32 words; empty = none this frame
    std::vector<std::uint32_t> distantUpdate_;
    std::vector<DistantLight> distantLights_;
    std::vector<DistantLight> distantScratch_;
    DistantStats distantStats_{};
};
