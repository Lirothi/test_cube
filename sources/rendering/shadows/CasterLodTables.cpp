// CasterLodTables: the casters' shadow LOD tables (architecture plan R19.8b) -- the curve's snapshot, the per-view
// LOD, the per-caster-slot table and the chunks' override, the change detection, their upload. Out of GpuScene.cpp,
// bodies unchanged but for what GpuScene hands in.
#include "rendering/shadows/CasterLodTables.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "rendering/core/Renderer.h"
#include "rendering/core/RenderConstants.h"
#include "rendering/meshes/Mesh.h"
#include "rendering/meshes/LodSelect.h"
#include "rendering/shadows/VsmLayout.h"
#include "rendering/shadows/VsmSettings.h"

D3D12_CPU_DESCRIPTOR_HANDLE CasterLodTables::GroupLodOverrideSrv(UINT f) const { return groupLodOverrideBuf_.Srv(f); }
D3D12_CPU_DESCRIPTOR_HANDLE CasterLodTables::CasterLodSrv(UINT f) const { return casterLodBuf_.Srv(f); }

int CasterLodTables::ClipmapTierShift()
{
    // Level 0's receivers lie within 2^(first + 1 - bias) cm of the camera (vsm_page_request_cs.hlsl MarkClipmap).
    const float outerM = std::exp2(static_cast<float>(vsm::g_clipmapFirstLevel + 1) - vsm::g_clipmapFrameBias) * 0.01f;
    return static_cast<int>(std::lround(std::log2(outerM / 4.0f)));
}

void CasterLodTables::SnapshotCurve()
{
    builtShadowLod_ = render::g_shadowLodBias;
    builtShadowLodBiasNearTier_ = render::g_shadowLodBiasNearTier;
    builtShadowLodTierStride_ = render::ShadowLodTierStride();
    builtClipmapTierShift_ = ClipmapTierShift();
}

// BuildGroupTables_'s block (body unchanged).
void CasterLodTables::BuildViewLods()
{
    const int lodCap = static_cast<int>(render::kMaxShadowLods) - 1;
    const std::uint32_t maxViews = render::MaxShadowViews(); // S9e: the view capacity this rebuild is sized for
    viewLod_.assign(maxViews, 0u);
    {
        constexpr std::uint32_t kCasc = vsm::kNumCascades;                       // [0, 4)
        constexpr std::uint32_t kClipmapBegin = render::ShadowViewClipmapSlot(0u);
        // The tier curve means metres: tier 0 holds receivers within 4 m. Levels finer than that share it.
        const int tierShift = builtClipmapTierShift_;
        for (std::uint32_t v = 0; v < maxViews; ++v)
        {
            std::uint32_t tier;
            if (v < kCasc)                       { tier = v; }                  // CSM cascade index (near->far)
            else if (v < kClipmapBegin)          { tier = 0u; }                 // local light -> near tier
            else if (v < render::kVsmShadowViews) { tier = static_cast<std::uint32_t>(std::max(static_cast<int>(v - kClipmapBegin) + tierShift, 0)); } // VSM clipmap level (near->far)
            else                                 { tier = 0u; }                 // S9: the atlas modes' extra locals
            // The bias is a shift of the TIER curve, and a local light has no tier -- it is pinned
            // at 0 and then biased anyway, which is how a spot ended up rasterizing its casters two
            // levels coarser than the camera drew them. On thin shells that is self-shadow blobs:
            // measured on demo.json's tent, bias 0 is clean, bias 1 smudges it, bias 2 covers it in
            // dark patches, and Legacy CSM is clean at every setting. Locals shadow exactly the
            // near-field geometry the camera is closest to, so there is no distance to hide a
            // coarser caster behind. Cascades and clipmaps keep the bias -- that is where the tier
            // curve is real and where the triangles it saves actually live.
            // Applies to the NEAREST tier of ANY view kind, not just locals: a local light is
            // pinned at tier 0, and so is clipmap level 0, and it was the clipmap that was
            // biasing the tent (toggling locals alone moved the canvas metric by 0 px across 5
            // interleaved samples -- 3076 vs 3076).
            const bool nearTier = (tier == 0u);
            int lod = render::ShadowTierBaseLod(tier)
                    + ((nearTier && !render::g_shadowLodBiasNearTier) ? 0 : render::g_shadowLodBias);
            lod = lod < 0 ? 0 : (lod > lodCap ? lodCap : lod);
            // S3.6: CSM CASCADES take no per-view LOD at all. UE has no per-cascade coarsening
            // either -- r.Shadow.LODDistanceFactor.CascadeScale defaults to 0 and the shadow depth
            // pass reuses CurrentView.PrimitivesLODMask, i.e. the LOD the CAMERA picked. Our caster
            // LOD now comes from the receiver (casterLod_ -> virtual groups), so a tier curve on top
            // could only push the caster COARSER than its receiver, which is the tent-smudge family.
            // viewLod_ still serves VSM, which reads only the local (+4) and clipmap entries.
            if (v < kCasc) { lod = 0; }
            viewLod_[v] = static_cast<std::uint32_t>(lod);
        }
    }
}

void CasterLodTables::ResetLods(std::uint32_t numMeshGroups, std::uint32_t casterCount)
{
    groupLodOverride_.assign(std::max<size_t>(numMeshGroups, 1), -1);
    casterLod_.assign(std::max<std::uint32_t>(casterCount, 1u), render::kCasterLodExactBit);
}

void CasterLodTables::SetChunkLods(const Mesh* mesh, std::uint32_t first, std::uint32_t slots,
                                   const std::vector<std::uint8_t>& lods)
{
    const auto it = meshFirstGroup_.find(mesh);
    for (std::uint32_t s = 0; s < slots; ++s)
    {
        const unsigned int lod =
            mesh->ClampExplicitLod(s < lods.size() ? lods[s] : 0u);
        casterLod_[first + s] = lod | render::kCasterLodExactBit;
        if (it != meshFirstGroup_.end() && it->second + s < groupLodOverride_.size())
        {
            groupLodOverride_[it->second + s] = static_cast<std::int32_t>(lod);
        }
    }
}

void CasterLodTables::DetectChange()
{
    if (casterLodPrev_ != casterLod_)
    {
        casterLodsChanged_ = true;
        casterLodPrev_ = casterLod_;
    }
}

bool CasterLodTables::BeginUpload(Renderer* renderer, FrameUpload& out)
{
    if (!renderer || groupLodOverride_.empty()) { return false; }
    if (!render::EnsureFrameRing(renderer, groupLodOverrideBuf_, groupLodOverride_.size(),
                    sizeof(std::int32_t), L"ShadowGpuData.GroupLodOverride"))
    {
        return false;
    }
    const UINT f = renderer->GetCurrentFrameIndex();
    if (f >= render::kFrameCount) { return false; }
    if (std::uint8_t* dst = groupLodOverrideBuf_.Region(f))
    {
        std::memcpy(dst, groupLodOverride_.data(), groupLodOverride_.size() * sizeof(std::int32_t));
    }
    // The per-instance table rides its own ring with the same WAR discipline.
    if (casterLod_.empty() ||
        !render::EnsureFrameRing(renderer, casterLodBuf_, casterLod_.size(),
                    sizeof(std::uint32_t), L"ShadowGpuData.CasterLod"))
    {
        return false;
    }
    out = FrameUpload{ f, casterLodBuf_.Region(f) };
    return true;
}
