#include "editor/ui/ContentBrowserInternal.h"
#if WITH_EDITOR

#include <algorithm>
#include <cfloat>
#include <string>

#include "editor/assets/AssetThumbnailCache.h"

// R21.3: how an asset looks in the Content Browser: type badges, import status, the icon atlas, thumbnails, tile
// contents, hover hints.
namespace contentbrowser
{
    const char* AssetTypeBadge(EditorAssetType type)
    {
        switch (type)
        {
        case EditorAssetType::Mesh:           return "[MESH]";
        case EditorAssetType::MaterialPreset: return "[MAT]";
        case EditorAssetType::Texture:        return "[TEX]";
        case EditorAssetType::Level:          return "[LEVEL]";
        case EditorAssetType::Shader:         return "[SHADER]";
        case EditorAssetType::Unknown:        return "[ASSET]";
        }
        return "[ASSET]";
    }

    const char* ImportStatusBadge(EditorAssetImportStatus status)
    {
        switch (status)
        {
        case EditorAssetImportStatus::Staged:      return "STAGED";
        case EditorAssetImportStatus::UpToDate:    return "CURRENT";
        case EditorAssetImportStatus::SourceNewer: return "CHANGED";
        case EditorAssetImportStatus::Incomplete:  return "MISSING";
        case EditorAssetImportStatus::Untracked:   return "";
        }
        return "";
    }

    const char* ImportStatusHint(EditorAssetImportStatus status)
    {
        switch (status)
        {
        case EditorAssetImportStatus::Staged:
            return "Source is staged but has not been imported into the project.";
        case EditorAssetImportStatus::UpToDate:
            return "Imported output is current with its staged source.";
        case EditorAssetImportStatus::SourceNewer:
            return "A staged source used by this resource changed or was deleted.";
        case EditorAssetImportStatus::Incomplete:
            return "This imported resource is incomplete.";
        case EditorAssetImportStatus::Untracked:
            return "This asset was authored directly in the project tree.";
        }
        return "This asset was authored directly in the project tree.";
    }

    ImVec4 ImportStatusColor(EditorAssetImportStatus status)
    {
        switch (status)
        {
        case EditorAssetImportStatus::Staged:      return ImVec4(0.35f, 0.68f, 0.95f, 1.0f);
        case EditorAssetImportStatus::UpToDate:    return ImVec4(0.35f, 0.78f, 0.42f, 1.0f);
        case EditorAssetImportStatus::SourceNewer: return ImVec4(0.96f, 0.62f, 0.16f, 1.0f);
        case EditorAssetImportStatus::Incomplete:  return ImVec4(0.95f, 0.28f, 0.20f, 1.0f);
        case EditorAssetImportStatus::Untracked:   return ImVec4(0.50f, 0.50f, 0.50f, 1.0f);
        }
        return ImVec4(0.50f, 0.50f, 0.50f, 1.0f);
    }

    BrowserIcon IconForAsset(EditorAssetType type)
    {
        switch (type)
        {
        case EditorAssetType::Level:   return BrowserIcon::Level;
        case EditorAssetType::Shader:  return BrowserIcon::Shader;
        case EditorAssetType::Unknown: return BrowserIcon::Unknown;
        case EditorAssetType::Mesh:
        case EditorAssetType::MaterialPreset:
        case EditorAssetType::Texture:
            return BrowserIcon::None;
        }
        return BrowserIcon::Unknown;
    }

    void IconUvs(BrowserIcon icon, ImVec2& uv0, ImVec2& uv1)
    {
        constexpr float kAtlasWidth = 384.0f;
        constexpr float kCellSize = 64.0f;
        const float cell = static_cast<float>(static_cast<int>(icon));
        uv0 = ImVec2((cell * kCellSize + 0.5f) / kAtlasWidth, 0.5f / kCellSize);
        uv1 = ImVec2(((cell + 1.0f) * kCellSize - 0.5f) / kAtlasWidth,
            (kCellSize - 0.5f) / kCellSize);
    }

    bool DrawBrowserIcon(ImDrawList* drawList,
        const BrowserIconAtlas& atlas,
        BrowserIcon icon,
        const ImVec2& min,
        const ImVec2& max)
    {
        if (!drawList || !atlas.IsReady() || icon == BrowserIcon::None)
        {
            return false;
        }

        ImVec2 uv0;
        ImVec2 uv1;
        IconUvs(icon, uv0, uv1);
        drawList->AddImage(atlas.texture, min, max, uv0, uv1);
        return true;
    }

    bool DrawBrowserIconItem(const BrowserIconAtlas& atlas,
        BrowserIcon icon,
        float size)
    {
        if (!atlas.IsReady() || icon == BrowserIcon::None)
        {
            return false;
        }

        ImVec2 uv0;
        ImVec2 uv1;
        IconUvs(icon, uv0, uv1);
        ImGui::Image(atlas.texture, ImVec2(size, size), uv0, uv1);
        return true;
    }

    BrowserThumbnail FolderThumbnail()
    {
        BrowserThumbnail thumb;
        thumb.icon = BrowserIcon::Folder;
        return thumb;
    }

    BrowserThumbnail ResolveAssetThumbnail(const ThumbnailProvider& thumbs,
        const EditorAssetRecord& record)
    {
        BrowserThumbnail thumb;

        // Textures, meshes, and material presets get a real preview from the
        // thumbnail cache. Cubemaps are sampled to their +X face by Step 12F.
        const bool previewable =
            record.id.type == EditorAssetType::Texture ||
            record.id.type == EditorAssetType::Mesh ||
            record.id.type == EditorAssetType::MaterialPreset;
        if (previewable && thumbs.cache && thumbs.renderer)
        {
            const AssetThumbnailCache::View view = thumbs.cache->Request(
                *thumbs.renderer, record, thumbs.assetRegistryRevision);
            switch (view.state)
            {
            case AssetThumbnailCache::State::Ready:
                thumb.image = view.texture;
                thumb.imageWidth = view.width;
                thumb.imageHeight = view.height;
                return thumb;
            case AssetThumbnailCache::State::Failed:
                thumb.icon = BrowserIcon::PreviewFailed;
                thumb.failureReason = view.failureReason;
                return thumb;
            default:
                thumb.loading = true;
                return thumb;
            }
        }

        thumb.icon = IconForAsset(record.id.type);
        return thumb;
    }

    void DrawCheckerboard(ImDrawList* drawList,
        const ImVec2& min,
        const ImVec2& max,
        float cell)
    {
        const ImU32 lightCell = IM_COL32(96, 96, 100, 255);
        const ImU32 darkCell = IM_COL32(64, 64, 68, 255);
        drawList->AddRectFilled(min, max, darkCell);
        drawList->PushClipRect(min, max, true);
        int row = 0;
        for (float y = min.y; y < max.y; y += cell, ++row)
        {
            const float startX = min.x + ((row & 1) ? cell : 0.0f);
            for (float x = startX; x < max.x; x += cell * 2.0f)
            {
                drawList->AddRectFilled(ImVec2(x, y),
                    ImVec2(std::min(x + cell, max.x), std::min(y + cell, max.y)),
                    lightCell);
            }
        }
        drawList->PopClipRect();
    }

    // Draws a checkerboard (so alpha reads clearly) then the image aspect-fit and
    // centered inside the region.
    void DrawFittedImage(ImDrawList* drawList,
        ImTextureID image,
        std::uint32_t width,
        std::uint32_t height,
        const ImVec2& regionMin,
        const ImVec2& regionMax)
    {
        DrawCheckerboard(drawList, regionMin, regionMax, 8.0f);

        const float regionW = std::max(1.0f, regionMax.x - regionMin.x);
        const float regionH = std::max(1.0f, regionMax.y - regionMin.y);
        const float aspect = static_cast<float>(std::max(width, 1u)) /
            static_cast<float>(std::max(height, 1u));
        ImVec2 size(regionW, regionH);
        if (size.x / size.y > aspect)
        {
            size.x = size.y * aspect;
        }
        else
        {
            size.y = size.x / aspect;
        }
        const ImVec2 imageMin(regionMin.x + (regionW - size.x) * 0.5f,
            regionMin.y + (regionH - size.y) * 0.5f);
        drawList->AddImage(image, imageMin,
            ImVec2(imageMin.x + size.x, imageMin.y + size.y));
    }

    void DrawLoadingPlaceholder(ImDrawList* drawList,
        const ImVec2& min,
        const ImVec2& max)
    {
        drawList->AddRectFilled(min, max,
            ImGui::GetColorU32(ImGuiCol_FrameBg), 3.0f);
        const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
        const float radius =
            std::max(1.5f, std::min(max.x - min.x, max.y - min.y) * 0.09f);
        const ImU32 dot = ImGui::GetColorU32(ImGuiCol_TextDisabled);
        drawList->AddCircleFilled(ImVec2(center.x - radius * 2.6f, center.y), radius, dot);
        drawList->AddCircleFilled(center, radius, dot);
        drawList->AddCircleFilled(ImVec2(center.x + radius * 2.6f, center.y), radius, dot);
    }

    // Draws the icon slot for one entry. Returns false only when it drew nothing,
    // so the caller can fall back to its text badge (mirrors DrawBrowserIcon).
    bool DrawThumbnailRegion(ImDrawList* drawList,
        const BrowserThumbnail& thumb,
        const BrowserIconAtlas& atlas,
        const ImVec2& min,
        const ImVec2& max)
    {
        if (!drawList)
        {
            return false;
        }
        if (thumb.image != ImTextureID_Invalid)
        {
            DrawFittedImage(drawList, thumb.image, thumb.imageWidth, thumb.imageHeight,
                min, max);
            return true;
        }
        if (thumb.loading)
        {
            DrawLoadingPlaceholder(drawList, min, max);
            return true;
        }
        return DrawBrowserIcon(drawList, atlas, thumb.icon, min, max);
    }

    void DrawSourceRowIcon(const BrowserIconAtlas& atlas, BrowserIcon icon)
    {
        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        const float size = std::max(1.0f,
            std::min(18.0f, itemMax.y - itemMin.y - 2.0f));
        const ImVec2 iconMin(itemMin.x + 2.0f,
            itemMin.y + (itemMax.y - itemMin.y - size) * 0.5f);
        DrawBrowserIcon(ImGui::GetWindowDrawList(),
            atlas,
            icon,
            iconMin,
            ImVec2(iconMin.x + size, iconMin.y + size));
    }

    // Row-icon variant that can draw a real texture thumbnail instead of an icon.
    void DrawSourceRowThumbnail(const BrowserThumbnail& thumb,
        const BrowserIconAtlas& atlas)
    {
        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        const float size = std::max(1.0f,
            std::min(18.0f, itemMax.y - itemMin.y - 2.0f));
        const ImVec2 iconMin(itemMin.x + 2.0f,
            itemMin.y + (itemMax.y - itemMin.y - size) * 0.5f);
        DrawThumbnailRegion(ImGui::GetWindowDrawList(),
            thumb,
            atlas,
            iconMin,
            ImVec2(iconMin.x + size, iconMin.y + size));
    }

    void DrawTileContents(const BrowserThumbnail& thumb,
        const BrowserIconAtlas& atlas,
        const char* fallbackBadge,
        const std::string& name)
    {
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        drawList->PushClipRect(itemMin, itemMax, true);

        constexpr float kIconSize = 56.0f;
        const ImVec2 iconMin(
            itemMin.x + (itemMax.x - itemMin.x - kIconSize) * 0.5f,
            itemMin.y + 7.0f);
        if (!DrawThumbnailRegion(drawList,
                thumb,
                atlas,
                iconMin,
                ImVec2(iconMin.x + kIconSize, iconMin.y + kIconSize)))
        {
            const ImVec2 badgeSize = ImGui::CalcTextSize(fallbackBadge);
            drawList->AddText(
                ImVec2(itemMin.x + (itemMax.x - itemMin.x - badgeSize.x) * 0.5f,
                    itemMin.y + 23.0f),
                ImGui::GetColorU32(ImGuiCol_TextDisabled),
                fallbackBadge);
        }

        const std::string displayName = TruncateLabel(name, 20);
        const ImVec2 nameSize = ImGui::CalcTextSize(displayName.c_str());
        drawList->AddText(
            ImVec2(itemMin.x + std::max(6.0f,
                    (itemMax.x - itemMin.x - nameSize.x) * 0.5f),
                itemMax.y - nameSize.y - 8.0f),
            ImGui::GetColorU32(ImGuiCol_Text),
            displayName.c_str());
        drawList->PopClipRect();
    }

    void DrawTileImportStatus(const EditorAssetRecord& record)
    {
        if (record.importStatus == EditorAssetImportStatus::Untracked)
        {
            return;
        }

        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        const char* label = ImportStatusBadge(record.importStatus);
        ImFont* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize() * 0.66f;
        const ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, label);
        const ImVec2 badgeMin(
            itemMax.x - textSize.x - 12.0f,
            itemMin.y + 5.0f);
        const ImVec2 badgeMax(itemMax.x - 5.0f, badgeMin.y + textSize.y + 5.0f);
        drawList->AddRectFilled(badgeMin, badgeMax,
            ImGui::GetColorU32(ImportStatusColor(record.importStatus)), 3.0f);
        drawList->AddText(font, fontSize,
            ImVec2(badgeMin.x + 3.5f, badgeMin.y + 2.5f),
            IM_COL32(255, 255, 255, 255), label);
    }

    bool DrawListImportStatus(const EditorAssetRecord& record)
    {
        bool requested = false;
        ImGui::PushID(record.id.key.c_str());
        ImGui::PushID("importStatus");
        if (record.importStatus == EditorAssetImportStatus::Staged)
        {
            requested = ImGui::SmallButton("Import");
        }
        else if (record.importStatus == EditorAssetImportStatus::SourceNewer ||
            record.importStatus == EditorAssetImportStatus::Incomplete)
        {
            requested = ImGui::SmallButton("Reimport");
        }
        else if (record.importStatus == EditorAssetImportStatus::UpToDate)
        {
            ImGui::TextColored(ImportStatusColor(record.importStatus), "CURRENT");
        }
        else
        {
            ImGui::TextDisabled("--");
        }

        if (record.importStatus != EditorAssetImportStatus::Untracked && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s\nSource: %s",
                ImportStatusHint(record.importStatus), record.importSourcePath.c_str());
        }
        ImGui::PopID();
        ImGui::PopID();
        return requested;
    }

    bool BeginDelayedResourceHint()
    {
        if (ImGui::GetDragDropPayload() != nullptr ||
            ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            return false;
        }
        if (!ImGui::IsItemHovered(
                ImGuiHoveredFlags_DelayNormal |
                ImGuiHoveredFlags_NoSharedDelay))
        {
            return false;
        }
        return ImGui::BeginTooltip();
    }

    void DrawAssetHoverHint(const EditorAssetRecord* record,
        const EditorAssetId& fallbackId,
        const BrowserIconAtlas& icons,
        const ThumbnailProvider& thumbs)
    {
        if (!BeginDelayedResourceHint())
        {
            return;
        }

        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        if (!record)
        {
            if (DrawBrowserIconItem(icons, BrowserIcon::PreviewFailed, 32.0f))
            {
                ImGui::SameLine();
            }
            ImGui::Text("%s  Unavailable", AssetTypeBadge(fallbackId.type));
            ImGui::Separator();
            ImGui::TextWrapped("%s", fallbackId.key.c_str());
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                "This referenced asset is not in the registry.");
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
            return;
        }

        const BrowserThumbnail thumb = ResolveAssetThumbnail(thumbs, *record);
        bool drewInlineIcon = false;
        if (thumb.image != ImTextureID_Invalid)
        {
            // A larger version of the same thumbnail on its own line.
            constexpr float kMaxSize = 96.0f;
            const float width = static_cast<float>(std::max(thumb.imageWidth, 1u));
            const float height = static_cast<float>(std::max(thumb.imageHeight, 1u));
            const float aspect = width / height;
            ImVec2 size(kMaxSize, kMaxSize);
            if (aspect >= 1.0f)
            {
                size.y = kMaxSize / aspect;
            }
            else
            {
                size.x = kMaxSize * aspect;
            }
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            DrawFittedImage(ImGui::GetWindowDrawList(),
                thumb.image,
                thumb.imageWidth,
                thumb.imageHeight,
                origin,
                ImVec2(origin.x + size.x, origin.y + size.y));
            ImGui::Dummy(size);
        }
        else if (DrawBrowserIconItem(icons, thumb.icon, 32.0f))
        {
            drewInlineIcon = true;
        }
        if (drewInlineIcon)
        {
            ImGui::SameLine();
        }
        ImGui::Text("%s  %s",
            AssetTypeBadge(record->id.type),
            record->displayName.c_str());
        if (thumb.failureReason)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                "Preview: %s", thumb.failureReason);
        }
        ImGui::TextDisabled("%s", ToString(record->id.type));
        ImGui::Separator();
        ImGui::TextWrapped("Virtual Path: %s", record->virtualPath.c_str());
        if (record->importStatus != EditorAssetImportStatus::Untracked)
        {
            ImGui::TextColored(ImportStatusColor(record->importStatus),
                "Import: %s", ToString(record->importStatus));
            ImGui::TextWrapped("Staged Source: %s", record->importSourcePath.c_str());
            if (record->importStatus == EditorAssetImportStatus::SourceNewer ||
                record->importStatus == EditorAssetImportStatus::Incomplete)
            {
                ImGui::TextWrapped("%s", ImportStatusHint(record->importStatus));
            }
        }

        if (record->id.type == EditorAssetType::Texture)
        {
            const EditorTextureInfo& texture = record->texture;
            if (!texture.scanned)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                    "Metadata: Not scanned");
            }
            else if (!texture.valid)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                    "Metadata: Invalid or unreadable");
            }
            else
            {
                if (texture.depth > 1)
                {
                    ImGui::Text("Dimensions: %u x %u x %u",
                        texture.width,
                        texture.height,
                        texture.depth);
                }
                else
                {
                    ImGui::Text("Dimensions: %u x %u",
                        texture.width,
                        texture.height);
                }
                ImGui::Text("Kind: %s", ToString(texture.kind));
                ImGui::TextWrapped("Format: %s", texture.format.c_str());
                ImGui::Text("Mip Levels: %u", texture.mipLevels);
                ImGui::Text("Array Size: %u", texture.arraySize);
            }
        }
        else if (record->id.type == EditorAssetType::MaterialPreset)
        {
            ImGui::Text("Preset: %s", record->id.key.c_str());
            ImGui::TextWrapped("Definition File: %s", record->path.c_str());
        }
        else
        {
            ImGui::TextWrapped("Source: %s", record->path.c_str());
            ImGui::Text("Extension: %s",
                record->extension.empty() ? "(none)" : record->extension.c_str());
        }

        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    void DrawFolderHoverHint(const EditorAssetFolder* folder,
        const std::string& fallbackPath,
        const BrowserIconAtlas& icons)
    {
        if (!BeginDelayedResourceHint())
        {
            return;
        }

        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        if (DrawBrowserIconItem(icons,
                folder ? BrowserIcon::Folder : BrowserIcon::PreviewFailed,
                32.0f))
        {
            ImGui::SameLine();
        }
        if (!folder)
        {
            ImGui::TextUnformatted("[DIR]  Unavailable");
            ImGui::Separator();
            ImGui::TextWrapped("%s", fallbackPath.c_str());
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                "This referenced folder is not in the registry.");
        }
        else
        {
            ImGui::Text("[DIR]  %s", folder->name.c_str());
            ImGui::Separator();
            ImGui::TextWrapped("Virtual Path: %s", folder->path.c_str());
            ImGui::Text("Child Folders: %zu", folder->childPaths.size());
            ImGui::Text("Direct Assets: %zu", folder->directAssetCount);
            ImGui::Text("All Assets: %zu", folder->recursiveAssetCount);
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
} // namespace contentbrowser

#endif // WITH_EDITOR
