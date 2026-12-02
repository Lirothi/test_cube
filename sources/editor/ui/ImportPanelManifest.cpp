#include "editor/ui/ImportPanelInternal.h"
#if WITH_EDITOR

#include "core/JsonField.h" // R9.6: jsonfield::Value -- value()'s conversions, no throw outside the loader

#include <algorithm>
#include <fstream>

// R21.3: the Import window's staging files and the import manifest: file kinds, sizes and hashes, the manifest's
// sources, outputs and options, removing stale outputs.
namespace importpanel
{
    bool IsConvertibleTexture(const std::string& ext)
    {
        return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".bmp";
    }

    // Source geometry we can import. glTF/GLB carry materials + a node graph; .obj carries neither,
    // so the OBJ path skips material generation and node splitting (see the call sites). Both bake
    // to our .mesh.bin the same way — MeshManager::ParseFileCpu already handles .obj.
    bool IsMeshSource(const std::string& ext)
    {
        return ext == ".gltf" || ext == ".glb" || ext == ".obj";
    }

    bool IsGltfSource(const std::string& ext) { return ext == ".gltf" || ext == ".glb"; }

    bool IsGltfPath(const std::string& path)
    {
        return IsGltfSource(LowerExt(fs::path(path.substr(0, path.find('#')))));
    }

    // Files that belong in the engine tree: converted textures (.dds) + mesh geometry (glTF/bin).
    // Raw source images, source.txt/license.txt, readmes etc. are deliberately excluded so the
    // project stays clean (they remain in import_staging/ for re-import).
    bool IsEngineReady(const std::string& ext)
    {
        return ext == ".dds" || ext == ".gltf" || ext == ".glb" || ext == ".bin";
    }

    bool IsManifestSource(const std::string& ext)
    {
        return IsConvertibleTexture(ext) || ext == ".gltf" || ext == ".glb" || ext == ".bin";
    }

    uint64_t FileWriteTime(const fs::path& path)
    {
        std::error_code ec;
        const fs::file_time_type time = fs::last_write_time(path, ec);
        return ec ? 0 : static_cast<uint64_t>(time.time_since_epoch().count());
    }

    uint64_t FileSize(const fs::path& path)
    {
        std::error_code ec;
        const uintmax_t size = fs::file_size(path, ec);
        return ec ? 0 : static_cast<uint64_t>(size);
    }

    uint64_t HashFile(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file) { return 0; }

        uint64_t hash = 14695981039346656037ull;
        std::vector<char> buffer(1024 * 1024);
        while (file)
        {
            file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                hash ^= static_cast<unsigned char>(buffer[static_cast<size_t>(i)]);
                hash *= 1099511628211ull;
            }
        }
        return hash;
    }

    std::string NormalizeRelativePath(const fs::path& path)
    {
        std::string normalized = path.lexically_normal().generic_string();
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return normalized;
    }

    std::string BuildSourceManifestJson(const fs::path& source,
        const std::vector<std::string>& includeRel)
    {
        nlohmann::json manifest;
        manifest["version"] = 1;
        manifest["source"] = source.lexically_normal().generic_string();
        manifest["sourceRootWriteTime"] = FileWriteTime(source);
        manifest["sources"] = nlohmann::json::array();

        std::error_code ec;
        if (fs::is_regular_file(source, ec))
        {
            nlohmann::json entry;
            entry["path"] = source.filename().generic_string();
            entry["size"] = FileSize(source);
            entry["writeTime"] = FileWriteTime(source);
            entry["hash"] = HashFile(source);
            manifest["sources"].push_back(std::move(entry));
            manifest["trackAllSources"] = true;
            return manifest.dump();
        }

        std::set<std::string> includeSet;
        for (const std::string& rel : includeRel)
        {
            includeSet.insert(NormalizeRelativePath(rel));
        }

        std::vector<std::pair<fs::path, fs::path>> selected;
        size_t sourceCount = 0;
        size_t selectedSourceCount = 0;
        for (fs::recursive_directory_iterator it(source,
                 fs::directory_options::skip_permission_denied, ec), end;
             it != end;
             it.increment(ec))
        {
            if (ec) { break; }
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc)) { continue; }
            const std::string ext = LowerExt(it->path());
            if (!IsManifestSource(ext)) { continue; }

            std::error_code relativeEc;
            const fs::path relative = fs::relative(it->path(), source, relativeEc);
            if (relativeEc) { continue; }

            ++sourceCount;
            const bool included = includeSet.empty() ||
                includeSet.count(NormalizeRelativePath(relative)) != 0;
            if (!included) { continue; }
            ++selectedSourceCount;
            selected.emplace_back(it->path(), relative);
        }

        std::sort(selected.begin(), selected.end(),
            [](const auto& a, const auto& b)
            {
                return a.second.generic_string() < b.second.generic_string();
            });
        for (const auto& [path, relative] : selected)
        {
            nlohmann::json entry;
            entry["path"] = relative.generic_string();
            entry["size"] = FileSize(path);
            entry["writeTime"] = FileWriteTime(path);
            entry["hash"] = HashFile(path);
            manifest["sources"].push_back(std::move(entry));
        }
        manifest["trackAllSources"] = includeSet.empty() ||
            selectedSourceCount == sourceCount;
        return manifest.dump();
    }

    fs::path ImportManifestPath(const fs::path& projectOutput, bool outputIsFile)
    {
        if (!outputIsFile)
        {
            return projectOutput / ".assetimport.json";
        }
        return projectOutput.parent_path() /
            (projectOutput.stem().string() + ".assetimport.json");
    }

    float ReadManifestSpawnScale(const fs::path& manifestPath)
    {
        std::ifstream file(manifestPath);
        if (!file) { return 0.0f; }
        const nlohmann::json manifest = nlohmann::json::parse(
            file, nullptr, false, true);
        if (manifest.is_discarded() || !manifest.is_object()) { return 0.0f; }
        const float scale = jsonfield::Value(manifest, "spawnScale", 0.0f);
        return scale > 0.0f ? scale : 0.0f;
    }

    std::vector<std::string> ReadManifestSplitNodes(const fs::path& manifestPath,
        std::string* gltfRelativeOut)
    {
        std::vector<std::string> nodes;
        std::ifstream file(manifestPath);
        if (!file) { return nodes; }
        const nlohmann::json manifest = nlohmann::json::parse(
            file, nullptr, false, true);
        if (manifest.is_discarded() || !manifest.is_object()) { return nodes; }
        const auto splitIt = manifest.find("splitTopLevelNodes");
        if (splitIt == manifest.end() || !splitIt->is_object()) { return nodes; }
        const auto gltfIt = splitIt->find("gltf");
        const auto nodesIt = splitIt->find("nodes");
        if (gltfIt == splitIt->end() || !gltfIt->is_string() ||
            nodesIt == splitIt->end() || !nodesIt->is_array())
        {
            return nodes;
        }
        if (gltfRelativeOut) { *gltfRelativeOut = gltfIt->get<std::string>(); }
        std::set<std::string> unique;
        for (const nlohmann::json& node : *nodesIt)
        {
            if (node.is_string() && !node.get<std::string>().empty() &&
                unique.insert(node.get<std::string>()).second)
            {
                nodes.push_back(node.get<std::string>());
            }
        }
        return nodes;
    }

    bool IsSafeRelativePath(const fs::path& path)
    {
        if (path.empty() || path.is_absolute()) { return false; }
        return std::none_of(path.begin(), path.end(),
            [](const fs::path& component) { return component == ".."; });
    }

    void RemoveStaleProjectOutputs(const fs::path& projectRoot,
        const std::set<std::string>& newOutputs)
    {
        std::vector<fs::path> stale;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(projectRoot,
                 fs::directory_options::skip_permission_denied, ec), end;
             it != end;
             it.increment(ec))
        {
            if (ec) { break; }
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc) || !IsEngineReady(LowerExt(it->path())))
            {
                continue;
            }
            std::error_code relativeEc;
            const fs::path relative = fs::relative(it->path(), projectRoot, relativeEc);
            if (!relativeEc && IsSafeRelativePath(relative) &&
                newOutputs.count(NormalizeRelativePath(relative)) == 0)
            {
                stale.push_back(it->path());
            }
        }
        for (const fs::path& path : stale)
        {
            std::error_code removeEc;
            fs::remove(path, removeEc);
        }
    }

    std::set<std::string> EnumerateProjectOutputs(const fs::path& projectRoot)
    {
        std::set<std::string> outputs;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(projectRoot,
                 fs::directory_options::skip_permission_denied, ec), end;
             it != end;
             it.increment(ec))
        {
            if (ec) { break; }
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc) || !IsEngineReady(LowerExt(it->path())))
            {
                continue;
            }
            std::error_code relativeEc;
            const fs::path relative = fs::relative(it->path(), projectRoot, relativeEc);
            if (!relativeEc && IsSafeRelativePath(relative))
            {
                outputs.insert(NormalizeRelativePath(relative));
            }
        }
        return outputs;
    }

    bool WriteImportManifest(const std::string& sourceManifestJson,
        const std::set<std::string>& outputs,
        const fs::path& source,
        const fs::path& manifestPath,
        bool partial,
        const std::vector<std::string>& removedSources,
        float spawnScale,
        const std::string& splitGltf,
        const std::vector<std::string>& splitNodes)
    {
        nlohmann::json manifest = nlohmann::json::parse(
            sourceManifestJson, nullptr, false, true);
        if (manifest.is_discarded() || !manifest.is_object()) { return false; }

        // Spawn-scale normalizer verdict: written on a full import; a partial/merge import
        // preserves whatever the owning full import decided.
        if (!partial && spawnScale > 0.0f)
        {
            manifest["spawnScale"] = spawnScale;
        }
        if (!partial && !splitGltf.empty() && !splitNodes.empty())
        {
            manifest["splitTopLevelNodes"] = {
                { "gltf", splitGltf },
                { "nodes", splitNodes }
            };
        }

        if (partial)
        {
            std::ifstream existingFile(manifestPath);
            if (existingFile)
            {
                nlohmann::json existing = nlohmann::json::parse(
                    existingFile, nullptr, false, true);
                if (!existing.is_discarded() && existing.is_object() &&
                    jsonfield::Value(existing, "version", 0) == 1 &&
                    existing.contains("sources") && existing["sources"].is_array())
                {
                    std::set<std::string> replaced;
                    for (const nlohmann::json& entry : manifest["sources"])
                    {
                        if (entry.is_object() && entry.contains("path") &&
                            entry["path"].is_string())
                        {
                            replaced.insert(NormalizeRelativePath(
                                entry["path"].get<std::string>()));
                        }
                    }
                    for (const std::string& path : removedSources)
                    {
                        replaced.insert(NormalizeRelativePath(path));
                    }

                    nlohmann::json merged = nlohmann::json::array();
                    for (const nlohmann::json& entry : existing["sources"])
                    {
                        if (!entry.is_object() || !entry.contains("path") ||
                            !entry["path"].is_string() ||
                            replaced.count(NormalizeRelativePath(
                                entry["path"].get<std::string>())) != 0)
                        {
                            continue;
                        }
                        merged.push_back(entry);
                    }
                    for (const nlohmann::json& entry : manifest["sources"])
                    {
                        merged.push_back(entry);
                    }
                    manifest["sources"] = std::move(merged);
                    manifest["trackAllSources"] = jsonfield::Value(existing, "trackAllSources", false);
                    if (existing.contains("spawnScale"))
                    {
                        manifest["spawnScale"] = existing["spawnScale"];
                    }
                    if (existing.contains("splitTopLevelNodes"))
                    {
                        manifest["splitTopLevelNodes"] = existing["splitTopLevelNodes"];
                    }
                }
            }
        }

        // RunImport temporarily creates DDS siblings in staging. Snapshot the
        // source-root timestamp only after those generated files were removed.
        manifest["sourceRootWriteTime"] = FileWriteTime(source);
        manifest["outputs"] = nlohmann::json::array();
        for (const std::string& output : outputs)
        {
            manifest["outputs"].push_back(output);
        }
        std::error_code ec;
        fs::create_directories(manifestPath.parent_path(), ec);
        std::ofstream out(manifestPath, std::ios::trunc);
        if (!out) { return false; }
        out << manifest.dump(2) << '\n';
        return static_cast<bool>(out);
    }

    bool RemoveOutputFromManifest(const fs::path& manifestPath,
        const std::string& outputRelative,
        const std::vector<std::string>& removedSources)
    {
        std::ifstream file(manifestPath);
        if (!file) { return true; } // Legacy imports have no manifest to update.
        nlohmann::json manifest = nlohmann::json::parse(file, nullptr, false, true);
        if (manifest.is_discarded() || !manifest.is_object() ||
            !manifest.contains("outputs") || !manifest["outputs"].is_array() ||
            !manifest.contains("sources") || !manifest["sources"].is_array())
        {
            return false;
        }

        const std::string normalizedOutput = NormalizeRelativePath(outputRelative);
        nlohmann::json outputs = nlohmann::json::array();
        for (const nlohmann::json& entry : manifest["outputs"])
        {
            if (!entry.is_string() ||
                NormalizeRelativePath(entry.get<std::string>()) == normalizedOutput)
            {
                continue;
            }
            outputs.push_back(entry);
        }
        manifest["outputs"] = std::move(outputs);

        std::set<std::string> removed;
        for (const std::string& path : removedSources)
        {
            removed.insert(NormalizeRelativePath(path));
        }
        nlohmann::json sources = nlohmann::json::array();
        for (const nlohmann::json& entry : manifest["sources"])
        {
            if (!entry.is_object() || !entry.contains("path") ||
                !entry["path"].is_string() ||
                removed.count(NormalizeRelativePath(
                    entry["path"].get<std::string>())) != 0)
            {
                continue;
            }
            sources.push_back(entry);
        }
        manifest["sources"] = std::move(sources);

        std::ofstream out(manifestPath, std::ios::trunc);
        if (!out) { return false; }
        out << manifest.dump(2) << '\n';
        return static_cast<bool>(out);
    }
} // namespace importpanel

#endif // WITH_EDITOR
