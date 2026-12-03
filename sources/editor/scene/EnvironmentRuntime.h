#pragma once
#if WITH_EDITOR

#include <string>
#include <vector>

#include "third_party/json/json.hpp"

struct EditorContext;
struct EditorObject;

// Live-patch the running scene from an environment entity's `properties`, so
// inspector edits and viewport gizmo drags both take effect immediately:
//   pointLight / spotLight  -> LightManager light SetDesc
//   timeOfDay               -> Scene::ApplyTimeOfDay (the sun and the moon; T3)
//   camera                  -> Scene camera (fov / near / far)
//   skybox                  -> rebuild Scene skybox texture
//   ocean                   -> Simulation wind overrides
//   wind                    -> Scene WindState + ocean direction/strength
// The renderer re-reads these each frame, so no dirty flag is needed for the
// runtime.
namespace EnvironmentRuntime
{
    void Apply(EditorContext& ctx, const EditorObject& env);
    void ApplyChange(EditorContext& ctx, const EditorObject& env, const EditorObject& previous);
    void Remove(EditorContext& ctx, const EditorObject& env);

    // Rebuild the LightManager's spot/point light lists from the document's
    // environment entities, keeping only enabled ones (mirrors JsonLevel's
    // load-time skip). Call after toggling a light's `enabled` so it appears or
    // disappears live. CPU-only: it never frees GPU light buffers or SRVs.
    void RebuildLights(EditorContext& ctx);

    // MCP get_environment {runtime} (architecture plan R22.c): what the scene took from this object, as the runtime
    // holds it -- the wind's authored parameters (Scene WindState), the sun of a time of day or a directional light
    // (Scene::SunLightRef, as {sun: ...}), a point or spot light's authored desc. The document keeps what was typed;
    // this is what the reader made of it, so a clamp or a fallback shows. Null for a type the scene keeps nothing of
    // here, and for a light with no runtime light (disabled). Changes nothing.
    nlohmann::json ReadBack(EditorContext& ctx, const EditorObject& env);

    // Ocean preset files under data/ocean (forward-slash paths), for the ocean
    // inspector's preset combo.
    std::vector<std::string> OceanPresets();
}

#endif // WITH_EDITOR
