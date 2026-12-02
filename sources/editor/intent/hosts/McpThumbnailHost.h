#pragma once
#if WITH_EDITOR

#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "editor/intent/EditorMcpServer.h" // editormcp::ThumbnailHost

class AssetRegistry;
class AssetThumbnailCache;
class Renderer;
class Scene;

// thumbnails: the MCP door's view of the thumbnail cache. The Content Browser drives the cache only while it
// draws -- and it usually sits behind the Command Bar's tab -- so a queued asset is driven here, every frame,
// until the cache calls it ready or failed. Registered next to the import host.
// Architecture plan R21.2: was EditorController's nested class; what it takes from the editor -- the asset registry,
// the thumbnail cache and the editor's road to the cache's environment (the level's sky) -- comes through the
// constructor.
class McpThumbnailHost final : public editormcp::ThumbnailHost
{
public:
    using UpdateEnvironment = std::function<void(Scene& scene)>;
    McpThumbnailHost(AssetRegistry& assetRegistry, AssetThumbnailCache& thumbnailCache, UpdateEnvironment updateEnvironment)
        : assetRegistry_(assetRegistry), thumbnailCache_(thumbnailCache), updateEnvironment_(std::move(updateEnvironment))
    {
    }
    ~McpThumbnailHost() override;
    std::string Request(const std::vector<std::string>& assets) override;
    void Tick(Renderer& renderer, Scene& scene); // once a frame

private:
    struct Status
    {
        std::string state = "queued";
        std::string png;
    };
    AssetRegistry& assetRegistry_;
    AssetThumbnailCache& thumbnailCache_;
    UpdateEnvironment updateEnvironment_; // EditorController::UpdateThumbnailEnvironment
    std::unordered_map<std::string, Status> status_; // asset path -> last known
    std::vector<std::string> pending_;
};

#endif // WITH_EDITOR
