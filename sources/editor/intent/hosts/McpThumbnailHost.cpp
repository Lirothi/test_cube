#include "editor/intent/hosts/McpThumbnailHost.h"
#if WITH_EDITOR

#include <algorithm>

#include "core/logging/Log.h"
#include "editor/assets/AssetRegistry.h"
#include "editor/assets/AssetThumbnailCache.h"

// Architecture plan R21.2: the bodies are EditorController::McpThumbnailHost's, verbatim but for owner_.x_ -> x_ and the
// call into the editor (UpdateThumbnailEnvironment), which is the constructor's callback.
McpThumbnailHost::~McpThumbnailHost() { editormcp::SetThumbnailHost(nullptr); }

std::string McpThumbnailHost::Request(const std::vector<std::string>& assets)
{
    nlohmann::json out = nlohmann::json::array();
    for (const std::string& asset : assets)
    {
        auto it = status_.find(asset);
        if (it == status_.end())
        {
            if (!assetRegistry_.FindByPath(asset))
            {
                out.push_back({ { "asset", asset }, { "state", "not found" },
                    { "png", "" } });
                continue;
            }
            it = status_.emplace(asset, Status{}).first;
        }
        if (it->second.state == "queued" &&
            std::find(pending_.begin(), pending_.end(), asset) == pending_.end())
        {
            pending_.push_back(asset);
        }
        out.push_back({ { "asset", asset }, { "state", it->second.state }, { "png", it->second.png } });
        // A finished answer is handed out once; the next call bakes afresh (a changed source re-signs).
        if (it->second.state != "queued")
        {
            status_.erase(it);
        }
    }
    return out.dump();
}

void McpThumbnailHost::Tick(Renderer& renderer, Scene& scene)
{
    if (pending_.empty())
    {
        return;
    }
    updateEnvironment_(scene);
    thumbnailCache_.BeginFrame(renderer);
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        Status& status = status_[*it];
        const EditorAssetRecord* record = assetRegistry_.FindByPath(*it);
        if (!record)
        {
            status.state = "not found";
            it = pending_.erase(it);
            continue;
        }
        const AssetThumbnailCache::View view =
            thumbnailCache_.Request(renderer, *record, assetRegistry_.Revision());
        if (view.state == AssetThumbnailCache::State::Ready)
        {
            status.state = "ready";
            status.png = thumbnailCache_.CachePath(record->id.key);
            LOG_INFO(logging::LogCategory::Editor, "MCP: thumbnail of {} ready ({})", *it, status.png);
            it = pending_.erase(it);
        }
        else if (view.state == AssetThumbnailCache::State::Failed || view.state == AssetThumbnailCache::State::Missing)
        {
            status.state = view.state == AssetThumbnailCache::State::Failed
                ? std::string("failed: ") + (view.failureReason ? view.failureReason : "?")
                : std::string("no preview for this asset type");
            it = pending_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    thumbnailCache_.ProcessPending(renderer);
}

#endif // WITH_EDITOR
