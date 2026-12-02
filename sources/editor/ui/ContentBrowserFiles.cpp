#include "editor/ui/ContentBrowserInternal.h"
#if WITH_EDITOR

#include <cstddef>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

// R21.3: the Content Browser's files on disk: virtual paths to folders, folder and material names, the material
// template, finding and rewriting a material's references.
namespace contentbrowser
{
    bool IsSameOrChildVirtualPath(const std::string& path, const char* root)
    {
        const std::string rootString(root);
        if (path == rootString)
        {
            return true;
        }
        if (path.size() <= rootString.size() ||
            path.compare(0, rootString.size(), rootString) != 0)
        {
            return false;
        }
        return path[rootString.size()] == '/';
    }

    bool IsPathInsideRoot(const fs::path& path, const fs::path& root)
    {
        const std::string pathText = LowerCopy(path.lexically_normal().generic_string());
        std::string rootText = LowerCopy(root.lexically_normal().generic_string());
        while (!rootText.empty() && rootText.back() == '/')
        {
            rootText.pop_back();
        }

        if (pathText == rootText)
        {
            return true;
        }
        return pathText.size() > rootText.size() &&
            pathText.compare(0, rootText.size(), rootText) == 0 &&
            pathText[rootText.size()] == '/';
    }

    bool TryMapVirtualFolderToPhysical(const std::string& virtualPath,
        fs::path& physicalPath,
        std::string& reason)
    {
        for (const WritableContentRoot& root : kWritableContentRoots)
        {
            if (!IsSameOrChildVirtualPath(virtualPath, root.virtualRoot))
            {
                continue;
            }

            std::error_code ec;
            fs::path physicalRoot = fs::weakly_canonical(root.physicalRoot, ec);
            if (ec)
            {
                physicalRoot = fs::absolute(root.physicalRoot, ec);
                if (ec)
                {
                    reason = "Content root cannot be resolved.";
                    return false;
                }
                physicalRoot = physicalRoot.lexically_normal();
            }

            fs::path mapped = physicalRoot;
            const std::string rootString(root.virtualRoot);
            if (virtualPath.size() > rootString.size())
            {
                std::string suffix = virtualPath.substr(rootString.size() + 1);
                size_t start = 0;
                while (start < suffix.size())
                {
                    const size_t slash = suffix.find('/', start);
                    const size_t end = slash == std::string::npos ? suffix.size() : slash;
                    const std::string part = suffix.substr(start, end - start);
                    if (part.empty() || part == "." || part == "..")
                    {
                        reason = "Virtual folder path is not safe.";
                        return false;
                    }
                    mapped /= part;
                    if (slash == std::string::npos)
                    {
                        break;
                    }
                    start = slash + 1;
                }
            }

            mapped = mapped.lexically_normal();
            if (!IsPathInsideRoot(mapped, physicalRoot))
            {
                reason = "Mapped folder escapes the approved content root.";
                return false;
            }

            physicalPath = mapped;
            return true;
        }

        reason = "This virtual folder is not backed by a writable content directory.";
        return false;
    }

    bool IsWritableRootFolder(const std::string& virtualPath)
    {
        for (const WritableContentRoot& root : kWritableContentRoots)
        {
            if (virtualPath == root.virtualRoot)
            {
                return true;
            }
        }
        return false;
    }

    std::string ParentVirtualPath(const std::string& virtualPath)
    {
        if (virtualPath.empty() || virtualPath == "/Game")
        {
            return {};
        }

        const size_t slash = virtualPath.find_last_of('/');
        if (slash == std::string::npos || slash == 0)
        {
            return {};
        }
        return virtualPath.substr(0, slash);
    }

    std::string JoinVirtualPath(const std::string& parent, const std::string& child)
    {
        if (parent.empty() || parent == "/")
        {
            return "/" + child;
        }
        return parent + "/" + child;
    }

    bool ValidateFolderName(const char* name, std::string& reason)
    {
        if (!name || name[0] == '\0')
        {
            reason = "Folder name is required.";
            return false;
        }

        const std::string text(name);
        if (text == "." || text == "..")
        {
            reason = "Folder name cannot be a relative path.";
            return false;
        }
        if (text.front() == ' ' || text.back() == ' ')
        {
            reason = "Folder name cannot start or end with a space.";
            return false;
        }

        constexpr const char* invalidChars = "\\/:*?\"<>|";
        if (text.find_first_of(invalidChars) != std::string::npos)
        {
            reason = "Folder name cannot contain path separators or reserved characters.";
            return false;
        }
        return true;
    }

    bool EndsWithNoCase(const std::string& text, const char* suffix)
    {
        const std::size_t suffixLength = std::strlen(suffix);
        if (text.size() < suffixLength)
        {
            return false;
        }
        const std::size_t start = text.size() - suffixLength;
        for (std::size_t index = 0; index < suffixLength; ++index)
        {
            if (std::tolower(static_cast<unsigned char>(text[start + index])) !=
                std::tolower(static_cast<unsigned char>(suffix[index])))
            {
                return false;
            }
        }
        return true;
    }

    bool ValidateMaterialName(const char* name, std::string& reason)
    {
        if (!name || name[0] == '\0')
        {
            reason = "Material name is required.";
            return false;
        }

        const std::string text(name);
        if (text == "." || text == ".." || text == "auto")
        {
            reason = "This material name is reserved.";
            return false;
        }
        if (text.front() == ' ' || text.back() == ' ')
        {
            reason = "Material name cannot start or end with a space.";
            return false;
        }
        constexpr const char* invalidChars = "\\/:*?\"<>|";
        if (text.find_first_of(invalidChars) != std::string::npos)
        {
            reason = "Material name cannot contain path separators or reserved characters.";
            return false;
        }
        if (EndsWithNoCase(text, ".json"))
        {
            reason = "Enter the material asset name without the .json extension.";
            return false;
        }
        return true;
    }

    nlohmann::json MakeDefaultMaterialTemplate()
    {
        // I0 schema-v2 defaults: neutral, fully PBR-capable, and immediately
        // editable without referring to any texture that might not exist yet.
        return {
            { "shadingModel", "defaultLit" },
            { "normalIsRG", true },
            { "alphaTest", false },
            { "alphaCutoff", 0.5f },
            { "twoSided", false },
            { "subsurfaceColor", { 1.0f, 1.0f, 1.0f } },
            { "transmissionStrength", 0.0f },
            { "indirectSpecularScale", 1.0f },
            { "ambientOcclusion", 1.0f },
            { "tint", { 1.0f, 1.0f, 1.0f, 1.0f } },
            { "metalRough", { 0.0f, 0.5f } },
            // False: a new material has no Metal/Rough map yet. The Material Editor ticks it
            // itself when one is assigned.
            { "useMR", false },
            { "multiplyMR", false },
            { "texOffsScale", { 0.0f, 0.0f, 1.0f, 1.0f } },
            { "normalStrength", 1.0f },
            { "emissiveColor", { 0.0f, 0.0f, 0.0f } },
            { "emissiveStrength", 0.0f }
        };
    }

    bool JsonReferencesMaterial(const nlohmann::json& value, const std::string& materialName)
    {
        if (value.is_object())
        {
            const auto material = value.find("material");
            if (material != value.end() && material->is_string() &&
                material->get<std::string>() == materialName)
            {
                return true;
            }
            const auto materials = value.find("materials");
            if (materials != value.end() && materials->is_array())
            {
                for (const nlohmann::json& slot : *materials)
                {
                    if (slot.is_string() && slot.get<std::string>() == materialName)
                    {
                        return true;
                    }
                }
            }
            for (const auto& item : value.items())
            {
                if (JsonReferencesMaterial(item.value(), materialName))
                {
                    return true;
                }
            }
        }
        else if (value.is_array())
        {
            for (const nlohmann::json& item : value)
            {
                if (JsonReferencesMaterial(item, materialName))
                {
                    return true;
                }
            }
        }
        return false;
    }

    void ScanMaterialReferencesIn(const fs::path& root, const std::string& materialName,
        MaterialReferenceScan& scan)
    {
        std::error_code error;
        if (!fs::is_directory(root, error))
        {
            return;
        }

        fs::recursive_directory_iterator it(root,
            fs::directory_options::skip_permission_denied, error);
        const fs::recursive_directory_iterator end;
        while (!error && it != end)
        {
            const fs::directory_entry entry = *it;
            if (entry.is_regular_file(error) && EndsWithNoCase(entry.path().string(), ".json"))
            {
                std::ifstream file(entry.path());
                const nlohmann::json document = file
                    ? nlohmann::json::parse(file, nullptr, false, true)
                    : nlohmann::json{};
                if (document.is_discarded() || !file)
                {
                    scan.failures.push_back(entry.path().generic_string());
                }
                else if (JsonReferencesMaterial(document, materialName))
                {
                    scan.references.push_back(entry.path().generic_string());
                }
            }
            error.clear();
            it.increment(error);
        }
        if (error)
        {
            scan.failures.push_back(root.generic_string());
        }
    }

    MaterialReferenceScan ScanMaterialReferences(const std::string& materialName)
    {
        MaterialReferenceScan scan;
        // Levels contain direct object material/slot references. Mesh assets can
        // carry the same defaults, so include them to avoid an indirect break.
        ScanMaterialReferencesIn("data/levels", materialName, scan);
        ScanMaterialReferencesIn("models", materialName, scan);
        return scan;
    }

    bool ReplaceMaterialReferences(nlohmann::json& value, const std::string& oldName,
        const std::string& newName)
    {
        bool changed = false;
        if (value.is_object())
        {
            auto material = value.find("material");
            if (material != value.end() && material->is_string() &&
                material->get<std::string>() == oldName)
            {
                *material = newName;
                changed = true;
            }
            auto materials = value.find("materials");
            if (materials != value.end() && materials->is_array())
            {
                for (nlohmann::json& slot : *materials)
                {
                    if (slot.is_string() && slot.get<std::string>() == oldName)
                    {
                        slot = newName;
                        changed = true;
                    }
                }
            }
            for (auto& item : value.items())
            {
                changed = ReplaceMaterialReferences(item.value(), oldName, newName) || changed;
            }
        }
        else if (value.is_array())
        {
            for (nlohmann::json& item : value)
            {
                changed = ReplaceMaterialReferences(item, oldName, newName) || changed;
            }
        }
        return changed;
    }

    struct MaterialReferenceRewrite
    {
        fs::path path;
        fs::path tempPath;
        fs::path backupPath;
        bool committed = false;
    };

    void RemoveMaterialRenameTemps(const std::vector<MaterialReferenceRewrite>& rewrites)
    {
        for (const MaterialReferenceRewrite& rewrite : rewrites)
        {
            std::error_code error;
            fs::remove(rewrite.tempPath, error);
        }
    }

    void RollBackMaterialReferenceRewrites(std::vector<MaterialReferenceRewrite>& rewrites)
    {
        for (auto it = rewrites.rbegin(); it != rewrites.rend(); ++it)
        {
            if (!it->committed)
            {
                continue;
            }
            std::error_code error;
            fs::remove(it->path, error);
            error.clear();
            fs::rename(it->backupPath, it->path, error);
            it->committed = false;
        }
        RemoveMaterialRenameTemps(rewrites);
    }

    bool RenameMaterialAndReplaceReferences(const fs::path& materialSource,
        const fs::path& materialDestination, const std::string& oldName,
        const std::string& newName, const std::vector<std::string>& referencePaths,
        std::string& reason)
    {
        std::error_code error;
        if (!fs::is_regular_file(materialSource, error))
        {
            reason = "Source material file no longer exists.";
            return false;
        }
        if (fs::exists(materialDestination, error))
        {
            reason = "A material with that name already exists.";
            return false;
        }

        std::vector<MaterialReferenceRewrite> rewrites;
        rewrites.reserve(referencePaths.size());
        for (const std::string& referencePath : referencePaths)
        {
            std::ifstream file(referencePath);
            const nlohmann::json document = file
                ? nlohmann::json::parse(file, nullptr, false, true)
                : nlohmann::json{};
            if (document.is_discarded() || !file)
            {
                reason = "A previously found reference could no longer be read: " + referencePath;
                return false;
            }

            nlohmann::json updated = document;
            if (!ReplaceMaterialReferences(updated, oldName, newName))
            {
                continue; // The file changed after the scan and no longer needs an update.
            }

            MaterialReferenceRewrite rewrite;
            rewrite.path = fs::path(referencePath);
            rewrite.tempPath = rewrite.path;
            rewrite.tempPath += ".material-rename.tmp";
            rewrite.backupPath = rewrite.path;
            rewrite.backupPath += ".material-rename.bak";
            if (fs::exists(rewrite.tempPath, error) || fs::exists(rewrite.backupPath, error))
            {
                reason = "A material-rename recovery file already exists beside " + referencePath +
                    ". Resolve or remove it before retrying.";
                return false;
            }

            std::ofstream output(rewrite.tempPath, std::ios::trunc);
            output << updated.dump(2) << '\n';
            if (!output)
            {
                reason = "Could not write a temporary updated level/mesh file: " + referencePath;
                RemoveMaterialRenameTemps(rewrites);
                std::error_code removeError;
                fs::remove(rewrite.tempPath, removeError);
                return false;
            }
            rewrites.push_back(std::move(rewrite));
        }

        for (MaterialReferenceRewrite& rewrite : rewrites)
        {
            fs::rename(rewrite.path, rewrite.backupPath, error);
            if (error)
            {
                reason = "Could not stage reference update for " + rewrite.path.generic_string() +
                    ": " + error.message();
                RollBackMaterialReferenceRewrites(rewrites);
                return false;
            }
            fs::rename(rewrite.tempPath, rewrite.path, error);
            if (error)
            {
                const std::string detail = error.message();
                error.clear();
                fs::rename(rewrite.backupPath, rewrite.path, error);
                reason = "Could not commit reference update for " + rewrite.path.generic_string() +
                    ": " + detail;
                RollBackMaterialReferenceRewrites(rewrites);
                return false;
            }
            rewrite.committed = true;
        }

        fs::rename(materialSource, materialDestination, error);
        if (error)
        {
            reason = "Material could not be renamed: " + error.message();
            RollBackMaterialReferenceRewrites(rewrites);
            return false;
        }

        for (const MaterialReferenceRewrite& rewrite : rewrites)
        {
            std::error_code removeError;
            fs::remove(rewrite.backupPath, removeError);
        }
        return true;
    }

    void ReplaceMaterialReferencesInOpenDocument(EditorSceneDocument& document,
        const std::string& oldName, const std::string& newName)
    {
        bool changed = false;
        for (EditorObject& object : document.Objects())
        {
            changed = ReplaceMaterialReferences(object.properties, oldName, newName) || changed;
        }
        if (changed)
        {
            // The runtime retains the equivalent MaterialData until its next
            // object rebuild, but the open document must already carry the new
            // reference so a later Save cannot resurrect the old material name.
            document.SetDirty(true);
        }
    }

    bool IsPhysicalFolderEmpty(const std::string& virtualPath, std::string& reason)
    {
        fs::path physicalPath;
        if (!TryMapVirtualFolderToPhysical(virtualPath, physicalPath, reason))
        {
            return false;
        }

        std::error_code ec;
        if (!fs::is_directory(physicalPath, ec))
        {
            reason = "Physical folder does not exist.";
            return false;
        }
        if (!fs::is_empty(physicalPath, ec))
        {
            reason = ec ? "Folder emptiness could not be checked." : "Folder is not empty.";
            return false;
        }
        return true;
    }
} // namespace contentbrowser

#endif // WITH_EDITOR
