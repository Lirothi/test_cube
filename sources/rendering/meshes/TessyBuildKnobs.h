#pragma once

#include <string>
#include "core/threading/Knob.h" // game thread plan G5: knobs with a game twin

// Tessy's knobs a MESH'S LOAD reads (MeshManager): whether the cluster DAG is built for an asset and how its
// submeshes simplify. They stood in TessySettings.h (the live knobs); the mesh loader reads them here without
// reaching up into the features, and a reader includes this header itself (R24, docs/architecture_review_plan.md).
// Moved verbatim on 2026-12-03.
namespace tessy
{
// N7: `--tessy-lod-build=all|<part>,<part>` builds the cluster DAG at load for every clustered asset, or for those whose
// .mesh.bin path holds one of the parts -- what mesh.json "tessyLod": true does per asset, without touching manifests.
inline std::string g_lodBuild;
// N7e: the DAG's leaf-card submeshes simplify with meshopt_SimplifyPrune (whole cards leave once their size fits the
// error) -- `--tessy-lod-prune=0` builds them with edge collapses alone, the A/B (read at load, like the build itself).
inline bool g_lodPrune = true;
inline bool g_lodPrune_game = true;
inline const bool g_lodPrune_knob = ::knob::Register(g_lodPrune_game, g_lodPrune, "tessy::g_lodPrune");
// A submesh of double-sided duplicates (every triangle with a back twin) is simplified one side up and emits the twins
// (TessyDag FoldTwins) -- `--tessy-lod-fold=0` keeps both sides, the A/B (read at load / bake, like the build itself).
inline bool g_lodFold = true;
inline bool g_lodFold_game = true;
inline const bool g_lodFold_knob = ::knob::Register(g_lodFold_game, g_lodFold, "tessy::g_lodFold");
// Does --tessy-lod-build name this asset?
inline bool DagBuildRequested(const std::string& binPath)
{
    if (g_lodBuild.empty()) { return false; }
    if (g_lodBuild == "all") { return true; }
    size_t start = 0;
    while (start <= g_lodBuild.size())
    {
        const size_t comma = g_lodBuild.find(',', start);
        const std::string part = g_lodBuild.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!part.empty() && binPath.find(part) != std::string::npos) { return true; }
        if (comma == std::string::npos) { break; }
        start = comma + 1;
    }
    return false;
}
} // namespace tessy
