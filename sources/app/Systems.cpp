#include "app/Systems.h"
#include "rendering/core/Renderer.h" // R23.3: AppSystems makes it

#include <cassert>
#include <memory>

namespace Systems {

namespace {
    // Set once in App::Run before any worker threads start and cleared after they
    // stop, so plain reads are safe — Get() is called from task threads every frame
    // and must not take a lock.
    AppSystems* gSystems = nullptr;
}

AppSystems::AppSystems() : renderer(std::make_unique<Renderer>()) {}
AppSystems::~AppSystems() = default;

void Init(AppSystems* systems) {
    assert(gSystems == nullptr && "Systems already initialized");
    gSystems = systems;
}

void Shutdown() {
    gSystems = nullptr;
}

AppSystems& Get() {
    assert(gSystems != nullptr && "Systems not initialized");
    return *gSystems;
}

Renderer& GetRenderer() {
    return *Get().renderer;
}

Scene& GetScene() {
    return Get().scene;
}

InputManager& GetInput() {
    return Get().input;
}

LevelManager& GetLevelManager() {
    return Get().levelManager;
}

OceanSimulation* GetOceanSimulation()
{
    return Get().scene.GetOceanSimulation();
}

OceanSimulation* CreateOceanSimulation(const std::wstring& configPath)
{
    return Get().scene.CreateOceanSimulation(configPath);
}

void DestroyOceanSimulation()
{
    Get().scene.DestroyOceanSimulation();
}

} // namespace Systems
