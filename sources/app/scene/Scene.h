#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <wrl/client.h>

#include "app/scene/World.h" // R6.4b: the game half
#include "core/threading/ThreadRole.h"

class Renderer;
class RenderScene; // R6.4a: the render half (rendering/scene/RenderScene.h), behind a pointer since R23
class Camera;
class OceanSimulation; // R24: the scene's (ocean/OceanSimulation.h)
class GpuScene;
class SdsmShadows;
class VirtualShadowMap;
class LightGrid; // rendering/lighting/LightGrid.h (the light grid, L1)
class WorldLightGrid; // rendering/lighting/WorldLightGrid.h (the world light grid, L8)
namespace render { class LocalShadowCache; }

// Architecture plan R6: the scene is its game half (World: the objects, the lights, the camera, the clock, the wind, the
// physics -- Tick), its render half (RenderScene: the copies Sync hands it, the views, the shadow data, the scene
// renderer -- Render) and the hand-over between them (Sync), plus what touches both: the level load's GPU-idle end, the
// editor's caster-set refresh, Clear.
class Scene final : public World
{
public:
    Scene();
    ~Scene();

    // The render half's camera (RenderScene::RenderCamera).
    const Camera& RenderCamera() const;
    // The render half's sun (RenderScene::RenderSun).
    const DirectionalLight& RenderSun() const;
    const SceneFrameData& FrameData() const; // RenderScene::FrameData
    const SceneFrameData* FrameDataAddress() const; // RenderScene::FrameDataAddress

    // R6.4a: the render half's readouts and services (RenderScene says what each is).
    const render::LocalShadowCache& GetLocalShadowCache() const;
    const VirtualShadowMap& Vsm() const;
    const LightGrid* GetLightGrid() const; // the light grid (L1): null before the first frame's renderer exists
    const WorldLightGrid* GetWorldLightGrid() const; // the world light grid (L8): likewise
    bool IsRtReflectActive() const;
    void InvalidateRaytracing();
    D3D12_CPU_DESCRIPTOR_HANDLE GetRtTlasSrv(UINT frameIndex) const;
    const SceneFrameData::CascadeData& GetCascadeData() const;
    const GpuScene& Gpu() const;
    const SdsmShadows& Sdsm() const;

    void InitializeCommonResources(Renderer* renderer, ID3D12GraphicsCommandList* uploadCmdList, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive);
    void FinalizeLevelLoad(Renderer* renderer, ID3D12GraphicsCommandList* uploadCmdList, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive);
#if WITH_EDITOR
    // Rebuild the shadow-caster GPU data + the consolidated mega VB/IB after an editor caster-set
    // change (spawn/delete). Runs on a fresh GPU-idle upload batch, so the VSM per-page draw keeps its
    // fast single-ExecuteIndirect-per-page path instead of the ~10ms per-group fallback until reload.
    void RefreshGpuSceneForEditor(Renderer& renderer);
#endif

    // Game thread plan (docs/game_thread_plan.md): the hand-over between the game half of the frame and the render
    // half -- the frame's values that come from game state go into frameData_ and the render half's copies here, where
    // nothing else runs. Every frame calls Sync() (role Sync) between the game half and Render() (role Render).
    void Sync(Renderer* renderer);
    void Render(Renderer* renderer);

    // Plan G9, --rt-audit (app/diagnostics/RtAudit.h): what the hand-over froze for the render half, hashed -- per object
    // every field of its render state (R7.1, ObjectRenderState: the matrices, the position, the visibility, the shadow
    // switch, the move flag), then one hash a point light and a spot light (their render descs). Render half (or the
    // hand-over).
    static constexpr std::size_t kFrozenObjectFields = kObjectRenderStateFieldCount; // R7.1: ObjectRenderState's fields
    struct FrozenStateHash
    {
        std::vector<std::uint64_t> hashes;
        std::size_t objects = 0;
        std::size_t pointLights = 0;
        std::size_t spotLights = 0;
    };
    void HashFrozenState(FrozenStateHash& out) const;
    std::string FrozenFieldName(const FrozenStateHash& layout, std::size_t index) const;
    // --rt-audit-selftest: writes a field of one object's render state from the game half while the render thread draws,
    // each field in turn (R7.1) -- what the audit must report, by name. False when the scene has no object to write.
    bool ScribbleFrozenStateForAudit();

    // Both halves: the render half's pointers into the objects first, then the world (World::Clear).
    void Clear();

    // R13.3: the play session's journal. Open (Play starts): every object the hand-over's road makes for the session
    // (RuntimeObjects::Lifetime::Session) is written down, and whatever goes by the road is crossed out. Close (Stop):
    // at the next hand-over, after the game's own part (its systems take theirs out first), what is still written down
    // goes -- the session leaves nothing it made in the world. A level that goes takes the journal's objects with it.
    void OpenSessionJournal()
    {
        TC_CHECK_GAME("Scene::OpenSessionJournal");
        sessionJournalOpen_ = true;
    }
    void CloseSessionJournal();

    // R24: the level's ocean simulation -- the level's "ocean" object makes it (SceneObjectRegistry), a level without
    // one and an unload drop it, Sync hands it to the render half; the app and the editor reach it through
    // Systems::GetOceanSimulation, which answers from here. It was AppSystems' (app/Systems.h), and the world reached up.
    OceanSimulation* GetOceanSimulation() const { return oceanSimulation_.get(); }
    OceanSimulation* CreateOceanSimulation(const std::wstring& configPath);
    void DestroyOceanSimulation();

private:
    void StaticSetChanged() override; // R6.4b: World::BumpStaticSetVersion -> RenderScene::ApplyStaticSet
    void SyncObjectsForRender(SceneObjectSyncReason reason);

    std::vector<physics::VesselHull> vesselHulls_; // Sync's scratch: the boats as this frame draws them, for their wake
    std::size_t auditScribbleField_ = 0; // R7.1: --rt-audit-selftest writes the render state's fields in turn
    // R13.3: the session's journal -- what the running session made (crossed out as it goes), what a closed one left to
    // take out at the next hand-over.
    std::vector<const RenderableObjectBase*> sessionSpawned_;
    std::vector<const RenderableObjectBase*> sessionRollBack_;
    bool sessionJournalOpen_ = false;
    std::unique_ptr<OceanSimulation> oceanSimulation_; // R24: was AppSystems::oceanSimulation

    // R6.4a: the render half -- what Sync hands it and what it keeps to draw (RenderScene.h). Declared after the world's
    // containers it holds references to (World, the base, is made first and goes last).
    std::unique_ptr<RenderScene> render_; // made in Scene() (Scene.cpp)
};
