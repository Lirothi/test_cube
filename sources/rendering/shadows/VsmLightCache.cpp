// VsmLightCache: VSM's per-light page cache -- which light each view holds, the remap that moves a light's pages to its
// new view, the parked views, the clipmap's pan, the distant lights' round robin. (Architecture plan R20.2a: out of
// VirtualShadowMap, bodies verbatim; VirtualShadowMap_PageTable.cpp keeps the forwards that hand in its view count
// and whether the remap pass can run.)
#include "rendering/shadows/VsmLightCache.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include "core/logging/Log.h"
#include "rendering/shadows/VsmSettings.h" // the cache's knobs (vsm::g_lightPageRemap, g_maxLightAgeFrames, g_clipmapPan,
                                           // g_distantLightMode, g_maxDistantUpdatesPerFrame), the local mip select

// R20.2a: were VirtualShadowMap::EnsureResources' lines -- every view-sized vector takes the capacity's view count.
void VsmLightCache::Create(std::uint32_t capacity)
{
    appliedViewOwners_ = NoViewOwners(capacity);
    nextViewOwners_ = NoViewOwners(capacity);
    parkedOwners_ = NoViewOwners(capacity);
    parkedSince_.assign(capacity, 0u);
    viewRemap_.assign(capacity, vsm::kRemapKeep);
    distantMask_.clear();
    distantUpdate_.clear();
}

// R20.2a: were VirtualShadowMap::ReleaseResources' lines -- the pool is gone, so is every view's light.
void VsmLightCache::Release()
{
    appliedViewOwners_.clear();
    nextViewOwners_.clear();
    parkedOwners_.clear();
    parkedSince_.clear();
    viewRemap_.clear();
    parkedCount_ = 0;
    parkedStale_ = false;
    remapPending_ = false;
    prevVpRemapPending_ = false;
    panPending_ = false;
    panSnapValid_ = false;
    distantMask_.clear(); // S10d
    distantUpdate_.clear();
    distantLights_.clear();
}

void VsmLightCache::SetViewOwners(const ViewOwners& owners, std::uint32_t capacity)
{
    nextViewOwners_.assign(capacity, kNoViewOwner);
    std::copy_n(owners.begin(), std::min<size_t>(owners.size(), capacity), nextViewOwners_.begin());
}

void VsmLightCache::PlanClipmapPan(const vsm::ClipmapSquares* squares, bool remapReady)
{
    panPending_ = false;
    clipmapPan_.fill(0u);
    if (!squares || squares->count != vsm::kNumClipmapLevels) { panSnapValid_ = false; return; }
    const bool canPan = vsm::g_clipmapPan && remapReady;
    for (std::uint32_t l = 0; l < vsm::kNumClipmapLevels; ++l)
    {
        const int s = squares->snapX[l] - panSnapX_[l];
        const int t = squares->snapY[l] - panSnapY_[l];
        if (panSnapValid_ && canPan && (s != 0 || t != 0))
        {
            // A radius is a quarter of the side: 32 pages. The light frame's y runs against the page rows.
            const int dx = std::clamp(-s * static_cast<int>(vsm::kClipmapPagesAxis / 4u), -16383, 16383);
            const int dy = std::clamp(t * static_cast<int>(vsm::kClipmapPagesAxis / 4u), -16383, 16383);
            clipmapPan_[l] = (1u << 31u) | static_cast<std::uint32_t>(dx + 16384) | (static_cast<std::uint32_t>(dy + 16384) << 15u);
            panPending_ = true;
        }
        panSnapX_[l] = squares->snapX[l];
        panSnapY_[l] = squares->snapY[l];
    }
    panSnapValid_ = true;
}

void VsmLightCache::PlanViewRemap(std::uint64_t frame, std::uint32_t capacity, bool remapReady)
{
    constexpr std::uint32_t kKeep = vsm::kRemapKeep;
    constexpr std::uint32_t kDrop = vsm::kRemapDrop;
    const std::uint32_t kViews = capacity; // plan S9e: every per-view vector is this long
    remapPending_ = false;
    prevVpRemapPending_ = false;
    // A parked view is due when a render could have changed its pages unseen, or its light stayed away longer than UE's
    // MaxLightAgeSinceLastRequest (kept while frame - lastReferenced <= age: parked on frame F = last referenced F - 1).
    const auto parkedDue = [&](std::uint32_t v)
    {
        return parkedStale_ || frame - parkedSince_[v] >= vsm::g_maxLightAgeFrames;
    };
    bool anyDue = false;
    for (std::uint32_t v = 0; v < kViews && parkedCount_ > 0u && !anyDue; ++v)
    {
        anyDue = parkedOwners_[v] != kNoViewOwner && parkedDue(v);
    }
    if (nextViewOwners_ == appliedViewOwners_ && !anyDue) { return; }
    // Without the pass (or its last-owner view) the pages stay put and the lights that moved re-render, as before S10c;
    // parked pages are left to the LRU.
    const bool canRemap = vsm::g_lightPageRemap && remapReady;
    if (!canRemap)
    {
        std::fill(parkedOwners_.begin(), parkedOwners_.end(), kNoViewOwner);
        parkedCount_ = 0;
        parkedStale_ = false;
        appliedViewOwners_ = nextViewOwners_;
        return;
    }

    std::fill(viewRemap_.begin(), viewRemap_.end(), kKeep);
    std::vector<std::uint8_t> arrival(kViews, 0u);
    std::uint32_t moved = 0, parked = 0, returned = 0, expired = 0, stale = 0;
    const auto unpark = [&](std::uint32_t v) { parkedOwners_[v] = kNoViewOwner; --parkedCount_; };
    const auto park = [&](std::uint32_t v, std::uint32_t owner, std::uint64_t since)
    {
        parkedOwners_[v] = owner;
        parkedSince_[v] = since;
        ++parkedCount_;
    };
    // A view to park on: no light this frame, nothing arriving, nothing parked -- from the top, past the lights in use
    // and out of every pass's range when there is room. Its own leftovers (an older light's) go (the arrival rule).
    const auto freeView = [&]() -> std::uint32_t
    {
        for (std::uint32_t s = kViews; s-- > 0u;)
        {
            if (!vsm::IsClipmapView(s) && nextViewOwners_[s] == kNoViewOwner && !arrival[s] &&
                parkedOwners_[s] == kNoViewOwner) { return s; }
        }
        return kViews;
    };
    const auto inNext = [&](std::uint32_t owner)
    {
        return std::find(nextViewOwners_.begin(), nextViewOwners_.end(), owner) != nextViewOwners_.end();
    };

    // 1. Parked pages nothing vouches for any more go (UE drops the cache entry, and its pages with it).
    for (std::uint32_t v = 0; v < kViews; ++v)
    {
        if (parkedOwners_[v] == kNoViewOwner || !parkedDue(v)) { continue; }
        viewRemap_[v] = kDrop;
        ++(parkedStale_ ? stale : expired);
        unpark(v);
    }
    parkedStale_ = false;

    // 2. A light at a new view takes its pages along: from its old view (its slot changed), or from where they are
    //    parked (it is back in time). Back on the very view they are parked on, nothing moves.
    for (std::uint32_t w = 0; w < kViews; ++w)
    {
        const std::uint32_t owner = nextViewOwners_[w];
        if (owner == kNoViewOwner || appliedViewOwners_[w] == owner) { continue; }
        std::uint32_t from = kViews;
        for (std::uint32_t u = 0; u < kViews; ++u) // a frame the shadowed set changed: views^2 at most
        {
            if (u != w && appliedViewOwners_[u] == owner) { from = u; break; }
        }
        if (from == kViews)
        {
            for (std::uint32_t p = 0; p < kViews && parkedCount_ > 0u; ++p)
            {
                if (parkedOwners_[p] != owner) { continue; }
                unpark(p);
                ++returned;
                if (p != w) { from = p; }
                break;
            }
        }
        if (from < kViews)
        {
            viewRemap_[from] = w;
            arrival[w] = 1u;
            ++moved;
        }
    }

    // 3. A light that left parks its pages where they are while nobody takes the view...
    const bool parking = vsm::g_maxLightAgeFrames > 0u;
    std::vector<std::uint8_t> departed(kViews, 0u);
    for (std::uint32_t u = 0; u < kViews; ++u)
    {
        const std::uint32_t owner = appliedViewOwners_[u];
        if (owner == kNoViewOwner || nextViewOwners_[u] == owner || inNext(owner)) { continue; }
        departed[u] = 1u;
        if (parking && nextViewOwners_[u] == kNoViewOwner && !arrival[u])
        {
            park(u, owner, frame);
            ++parked;
            departed[u] = 0u;
        }
    }
    // 4. ...parked pages a light now lands on move to a free view (or go: they would share its virtual pages)...
    for (std::uint32_t p = 0; p < kViews && parkedCount_ > 0u; ++p)
    {
        if (parkedOwners_[p] == kNoViewOwner || nextViewOwners_[p] == kNoViewOwner) { continue; }
        const std::uint32_t owner = parkedOwners_[p];
        const std::uint64_t since = parkedSince_[p];
        unpark(p);
        const std::uint32_t s = freeView();
        if (s == kViews) { continue; }
        viewRemap_[p] = s;
        arrival[s] = 1u;
        park(s, owner, since);
        ++moved;
    }
    // 5. ...and so do the pages of a light that left a view someone else takes.
    for (std::uint32_t u = 0; u < kViews && parking; ++u)
    {
        if (!departed[u]) { continue; }
        const std::uint32_t s = freeView();
        if (s == kViews) { break; } // every view is in use: they go, as before S10c
        viewRemap_[u] = s;
        arrival[s] = 1u;
        park(s, appliedViewOwners_[u], frame);
        ++parked;
        ++moved;
    }

    // A view something lands on, whose own pages do not move out: free them (that light left for good, or an older
    // light's leftovers are ageing out) -- the arrivals would share its virtual pages.
    std::uint32_t dropped = 0;
    for (std::uint32_t u = 0; u < kViews; ++u)
    {
        if (arrival[u] && viewRemap_[u] == kKeep) { viewRemap_[u] = kDrop; }
        if (viewRemap_[u] == kDrop) { ++dropped; }
    }
    if (moved > 0u || dropped > 0u)
    {
        remapPending_ = true;
        prevVpRemapPending_ = moved > 0u;
        remapStats_.moved += moved;
        remapStats_.dropped += dropped;
        ++remapStats_.frames;
    }
    remapStats_.parked += parked;
    remapStats_.returned += returned;
    remapStats_.expired += expired;
    remapStats_.stale += stale;
    if (moved > 0u || dropped > 0u || parked > 0u || returned > 0u)
    {
        LOG_DEBUG(logging::LogCategory::RenderShadow,
                  "VSM: {} view(s) moved, {} freed; {} parked, {} back, {} expired, {} stale ({} parked now)",
                  moved, dropped, parked, returned, expired, stale, parkedCount_);
    }
    appliedViewOwners_ = nextViewOwners_;
}

void VsmLightCache::PlanDistantLights(const vsm::ViewProjEntry* views, std::uint32_t viewCount,
    const DirectX::XMFLOAT3& camPos, const DirectX::XMFLOAT3& camForward, float pixelRadiusPerDepth, std::uint64_t frame,
    std::uint32_t capacity)
{
    distantMask_.clear();
    distantUpdate_.clear();
    distantScratch_.clear();
    // Plan S9e: a word per 32 views, allocated only on a frame some light is distant (the setup reads none otherwise).
    const auto bit = [capacity](std::vector<std::uint32_t>& m, std::uint32_t v)
    {
        if (m.empty()) { m.assign((capacity + 31u) / 32u, 0u); }
        m[v >> 5u] |= 1u << (v & 31u);
    };
    const auto lightKey = [](std::uint32_t owner) { return (owner & 0x80000000u) != 0u ? (owner & ~7u) : owner; };
    const std::uint32_t n = (views && vsm::g_distantLightMode != 0)
        ? std::min({ viewCount, capacity, static_cast<std::uint32_t>(appliedViewOwners_.size()) }) : 0u;
    const float bias = vsm::LocalMipBias();

    // GetConservativeMipLevelLocal: the camera pixel at the sphere's near side (view depth - radius, not below 0) over
    // the light's radius as the receiver's light-space depth -- the finest mip any receiver of this light can ask for.
    // With the distance select (vsm.localMipFromPixel 0) the same bound in its own terms: the sphere's nearest point.
    for (std::uint32_t v = 0; v < n; ++v)
    {
        if (vsm::IsClipmapView(v) || views[v].params.x < 0.5f) { continue; }
        const std::uint32_t owner = appliedViewOwners_[v];
        const DirectX::XMFLOAT4& s = views[v].cull;
        if (owner == kNoViewOwner || s.w <= 0.0f) { continue; }
        const float dx = s.x - camPos.x, dy = s.y - camPos.y, dz = s.z - camPos.z;
        std::uint32_t mip = 0;
        if (vsm::g_localMipFromPixel)
        {
            const float nearDepth = std::max(0.0f, dx * camForward.x + dy * camForward.y + dz * camForward.z - s.w);
            mip = vsm::LocalMipFromPixel(nearDepth * pixelRadiusPerDepth, views[v].params.w, s.w, bias + views[v].mip.x);
        }
        else
        {
            const float nearDist = std::max(std::sqrt(dx * dx + dy * dy + dz * dz) - s.w, 1e-3f);
            const float level = std::floor(std::log2(nearDist / std::max(vsm::LocalRefDist(), 1e-3f))) + static_cast<float>(vsm::kDistanceMarkShift);
            mip = static_cast<std::uint32_t>(std::clamp(level, 0.0f, static_cast<float>(vsm::kMaxMipLevel)));
        }
        if (mip < vsm::kMaxMipLevel) { continue; }
        bit(distantMask_, v);
        const std::uint32_t key = lightKey(owner);
        if (std::none_of(distantScratch_.begin(), distantScratch_.end(), [&](const DistantLight& d) { return d.key == key; }))
        {
            distantScratch_.push_back(DistantLight{ key, 0u, false });
        }
    }

    // Who redraws: a light that just turned distant (UE: its cache key changed -- not counted in the budget), then the
    // longest-waiting of the rest, up to the budget (UE's priority queue by frames since last scheduled).
    std::uint32_t turned = 0;
    for (DistantLight& d : distantScratch_)
    {
        const auto was = std::find_if(distantLights_.begin(), distantLights_.end(), [&](const DistantLight& o) { return o.key == d.key; });
        if (was == distantLights_.end()) { d.lastUpdate = frame; d.scheduled = true; ++turned; }
        else { d.lastUpdate = was->lastUpdate; }
    }
    std::uint32_t budget = vsm::g_maxDistantUpdatesPerFrame < 0 ? 0xFFFFFFFFu
                                                                 : static_cast<std::uint32_t>(vsm::g_maxDistantUpdatesPerFrame);
    while (budget > 0u)
    {
        DistantLight* oldest = nullptr;
        for (DistantLight& d : distantScratch_)
        {
            if (!d.scheduled && (!oldest || d.lastUpdate < oldest->lastUpdate)) { oldest = &d; }
        }
        if (!oldest) { break; }
        oldest->scheduled = true;
        oldest->lastUpdate = frame;
        --budget;
    }
    std::uint32_t scheduled = 0;
    for (std::uint32_t v = 0; v < n && !distantMask_.empty(); ++v)
    {
        if ((distantMask_[v >> 5u] & (1u << (v & 31u))) == 0u) { continue; }
        const std::uint32_t key = lightKey(appliedViewOwners_[v]);
        const auto d = std::find_if(distantScratch_.begin(), distantScratch_.end(), [&](const DistantLight& o) { return o.key == key; });
        if (d != distantScratch_.end() && d->scheduled) { bit(distantUpdate_, v); }
    }
    for (DistantLight& d : distantScratch_)
    {
        if (d.scheduled) { ++scheduled; }
        d.scheduled = false;
    }
    distantLights_.swap(distantScratch_);
    distantStats_.lights = static_cast<std::uint32_t>(distantLights_.size());
    distantStats_.updates += scheduled;
    distantStats_.turned += turned;
}
