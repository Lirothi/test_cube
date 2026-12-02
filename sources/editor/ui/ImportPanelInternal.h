#pragma once
#if WITH_EDITOR

// R21.3: what the Import window's files share -- ImportPanel.cpp and ImportPanelManifest / Sources / Write / Jobs /
// Details.cpp: the types more than one of them uses and the helpers another one calls. Only they include it.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/logging/Log.h"
#include "editor/ui/ImportPanel.h"

#pragma warning(push)
#pragma warning(disable: 26819)
#include "third_party/json/json.hpp"
#pragma warning(pop)

namespace fs = std::filesystem;

namespace importpanel
{
    constexpr const char* kTexturesRoot = "textures";

    // Which glTF materials of ONE import are leaf cards (materialgen::ClassifyLeafCards over the
    // whole file) with the person's choices from the import dialog or MCP import_asset on top. Built
    // once per import and measured on first need, so a split import of a hundred nodes measures each
    // texture once, not once per node -- and a node holding three triangles of a material is judged
    // by the whole material. Keyed by the glTF material index: the one name a material has under
    // every #node: selector.
    struct LeafPlan
    {
        std::string file;            // the staging glTF, no selector
        std::map<int, bool> chosen;  // material index -> leaf, the person's choice
        bool measured = false;
        std::map<int, materialgen::LeafVerdict> verdicts;

        bool Leaf(int materialIndex)
        {
            if (materialIndex < 0) { return false; }
            if (const auto c = chosen.find(materialIndex); c != chosen.end()) { return c->second; }
            if (!measured)
            {
                measured = true;
                for (materialgen::LeafVerdict& v : materialgen::ClassifyLeafCards(file))
                {
                    if (v.materialIndex < 0) { continue; }
                    LOG_INFO(logging::LogCategory::Asset, "import {}: material '{}' -> {}{}", file, v.name,
                        v.reason, chosen.count(v.materialIndex) ? " (overridden by the person's choice)" : "");
                    verdicts[v.materialIndex] = std::move(v);
                }
            }
            const auto it = verdicts.find(materialIndex);
            return it != verdicts.end() && it->second.leaf;
        }
        std::optional<bool> Chosen(int materialIndex) const
        {
            const auto c = chosen.find(materialIndex);
            return c != chosen.end() ? std::optional<bool>(c->second) : std::nullopt;
        }
    };

    // ImportPanel.cpp
    const char* ImportStatusBadge(EditorAssetImportStatus status);
    ImVec4 ImportStatusColor(EditorAssetImportStatus status);
    const char* ImportStatusHint(EditorAssetImportStatus status);
    std::string LowerExt(const fs::path& p);

    // ImportPanelManifest.cpp
    bool IsConvertibleTexture(const std::string& ext);
    bool IsGltfSource(const std::string& ext);
    bool IsGltfPath(const std::string& path);
    uint64_t FileWriteTime(const fs::path& path);
    uint64_t FileSize(const fs::path& path);
    std::string NormalizeRelativePath(const fs::path& path);
    std::string BuildSourceManifestJson(const fs::path& source,
        const std::vector<std::string>& includeRel);
    fs::path ImportManifestPath(const fs::path& projectOutput, bool outputIsFile);
    float ReadManifestSpawnScale(const fs::path& manifestPath);
    std::vector<std::string> ReadManifestSplitNodes(const fs::path& manifestPath,
        std::string* gltfRelativeOut = nullptr);
    bool IsSafeRelativePath(const fs::path& path);
    void RemoveStaleProjectOutputs(const fs::path& projectRoot,
        const std::set<std::string>& newOutputs);
    std::set<std::string> EnumerateProjectOutputs(const fs::path& projectRoot);
    bool WriteImportManifest(const std::string& sourceManifestJson,
        const std::set<std::string>& outputs,
        const fs::path& source,
        const fs::path& manifestPath,
        bool partial,
        const std::vector<std::string>& removedSources,
        float spawnScale,
        const std::string& splitGltf,
        const std::vector<std::string>& splitNodes);
    bool RemoveOutputFromManifest(const fs::path& manifestPath,
        const std::string& outputRelative,
        const std::vector<std::string>& removedSources);

    // ImportPanelSources.cpp
    std::string GuessTextureRole(const fs::path& p);
    std::string ReadLicense(const fs::path& dir);
    std::string LicenseSummary(const std::string& text);
    void DescribeGltf(const fs::path& gltf, std::string& metaOut, std::string& copyrightOut,
        float& maxDimOut);
    std::vector<std::string> ListSplittableTopLevelNodes(const fs::path& gltf);
    std::string MeshAssetFileComponent(const std::string& text);
    std::vector<int> SlotMaterialIndices(const std::string& geometry);

    // ImportPanelWrite.cpp
    float ReadAssetBakeScale(const fs::path& meshJsonPath);
    int ReadAssetChunkGrid(const fs::path& meshJsonPath);
    std::vector<std::string> TakeLodWarnings();
    bool WriteImportedMeshAsset(const fs::path& path,
        const std::string& binGeometry,
        const std::string& sourceGltf,
        float spawnScale,
        const std::string& materialBaseName,
        const MeshLoadOptions& lodOpt,
        int chunkGrid, // -1 = keep the asset's existing value; see RecreateMeshAssets
        // true = ignore lodOpt's LOD/bakeScale fields and reproduce what THIS asset's
        // mesh.json carries (non-dialog re-imports must not inherit dialog leftovers).
        bool preserveLodFromAsset,
        LeafPlan& leafPlan);
    void RepointPresetPaths(const std::string& stagingPrefix, const std::string& destPrefix);
    std::map<std::string, std::uint64_t> SnapshotMaterialDefinitions();
    std::vector<std::string> ChangedMaterialDefinitions(
        const std::map<std::string, std::uint64_t>& before,
        const std::map<std::string, std::uint64_t>& after);
    void WriteCreditsEntry(const std::string& name, const std::string& license);
} // namespace importpanel

#endif // WITH_EDITOR
