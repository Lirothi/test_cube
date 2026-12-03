#pragma once

#include <memory>
#include <string>

#include "app/scene/Scene.h"
#include "input/InputManager.h"
#include "app/levels/LevelManager.h"
#include "ocean/OceanSimulation.h"

class Renderer; // R23.3: rendering/core/Renderer.h, behind AppSystems::renderer

namespace Systems {

struct AppSystems {
    AppSystems();  // R23.3: makes the renderer first, as the member by value was (Systems.cpp)
    ~AppSystems(); // ... and it goes last
    std::unique_ptr<Renderer> renderer;
    Scene scene;
    InputManager input;
    LevelManager levelManager;
    std::unique_ptr<OceanSimulation> oceanSimulation;
};

// Explicit lifecycle control to avoid implicit global mutation.
void Init(AppSystems* systems);
void Shutdown();

AppSystems& Get();
Renderer& GetRenderer();
Scene& GetScene();
InputManager& GetInput();
LevelManager& GetLevelManager();
OceanSimulation* GetOceanSimulation();
OceanSimulation* CreateOceanSimulation(const std::wstring& configPath);
void DestroyOceanSimulation();

} // namespace Systems
