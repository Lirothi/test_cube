#include "app/scene/SceneObjectRegistry.h"
#include "core/vfs/Vfs.h"

#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include <DirectXMath.h>

#include "app/scene/Scene.h"
#include "app/scene/SceneObjectFactory.h"
#include "core/JsonField.h" // R9.6b: Value / As -- strict only under the level loader's scope
#include "core/logging/Log.h"
#include "core/math/Math.h"
#include "ocean/OceanRenderable.h"
#include "ocean/OceanSimulation.h"
#include "rendering/renderables/DebugGrid.h"
#include "rendering/renderables/GpuInstancedModels.h"
#include "rendering/renderables/StaticMesh.h"
#include "vfx/ParticleEmitterObject.h"

using namespace Math;
using nlohmann::json;

namespace
{
class RotatingObject : public StaticMesh
{
public:
    RotatingObject(const std::string& modelName,
        const std::string& matPreset,
        const std::string& inputLayout,
        const std::wstring& graphicsShader,
        float3 pos,
        float3 scale,
        float angSpeed = 10.0f * DEG2RAD)
        : StaticMesh(modelName, matPreset, inputLayout, graphicsShader)
        , angularSpeed_(angSpeed)
    {
        SetPosition(pos);
        SetScale(scale);
    }

    void Tick(float deltaTime) override
    {
        if (angularSpeed_ == 0.0f)
        {
            return;
        }

        Math::float3 rotation = GetRotationEulerRad();
        rotation.y = std::fmod(rotation.y + angularSpeed_ * deltaTime, XM_2PI);
        SetRotationEulerRad(rotation);
    }

    // Rung 1 (Step 10): spins every frame -> dynamic caster (this is the "moved-but-static"
    // demo type the classification was otherwise missing).
    bool IsDynamicCaster() const override { return angularSpeed_ != 0.0f; }

private:
    float angularSpeed_ = 10.0f * Math::DEG2RAD;
};

std::wstring Widen(const std::string& s)
{
    return vfs::Widen(s);
}

// R9.6b: an element of another type keeps the default's (or what `out` held's) component -- except under the level
// loader's jsonfield::StrictScope, where it throws as get<float>() did.
float3 ToFloat3(const json& j, const float3& def = float3(0.0f, 0.0f, 0.0f))
{
    if (!j.is_array() || j.size() < 3) { return def; }
    return float3(jsonfield::As(j[0], def.x), jsonfield::As(j[1], def.y), jsonfield::As(j[2], def.z));
}

bool TryFloat3(const json& j, float3& out)
{
    if (!j.is_array() || j.size() < 3) { return false; }
    out = float3(jsonfield::As(j[0], out.x), jsonfield::As(j[1], out.y), jsonfield::As(j[2], out.z));
    return true;
}

SceneObjectRegistry::ObjectList CreateStaticMesh(SceneObjectRegistry::CreationContext& ctx, const json& oIn)
{
    (void)ctx;

    SceneObjectRegistry::ObjectList objects;

    // J1: expand a mesh-asset reference so this creator (incl. the RotatingObject branch, which
    // reads model/material/layout/shader directly) sees the effective render fields.
    const json o = SceneObjectFactory::ResolveMeshAsset(oIn);

    // RotatingObject is demo-specific: build it only for a nonzero speed, then
    // apply shared staticMesh properties so animation starts from the authored
    // rotation. Zero-speed meshes remain plain meshes and stay fully editable.
    const float rotateSpeedDeg = jsonfield::Value(o, "rotateSpeedDeg", 0.0f);
    if (rotateSpeedDeg != 0.0f)
    {
        const std::string model = jsonfield::Value(o, "model", std::string{});
        const std::string material = jsonfield::Value(o, "material", std::string{});
        const std::string layout = jsonfield::Value(o, "inputLayout", std::string("PosNormTanUV"));
        const std::wstring shader = Widen(jsonfield::Value(o, "shader", std::string("shaders/gbuffer.hlsl")));
        const float3 pos = ToFloat3(jsonfield::Value(o, "position", json::array()));
        const float3 scale = ToFloat3(jsonfield::Value(o, "scale", json::array()), float3(1.0f, 1.0f, 1.0f));

        auto mesh = std::make_unique<RotatingObject>(model, material, layout, shader, pos, scale,
            rotateSpeedDeg * DEG2RAD);
        SceneObjectFactory::ApplyStaticMeshJsonProperties(*mesh, o);
        objects.push_back(std::move(mesh));
    }
    else
    {
        objects.push_back(SceneObjectFactory::CreateStaticMeshFromJson(o));
    }

    return objects;
}

SceneObjectRegistry::ObjectList CreateTransparentMesh(SceneObjectRegistry::CreationContext& ctx, const json& o)
{
    SceneObjectRegistry::ObjectList objects;
    objects.push_back(SceneObjectFactory::CreateTransparentMeshFromJson(ctx.scene, o));
    return objects;
}

SceneObjectRegistry::ObjectList CreateInstancedModels(SceneObjectRegistry::CreationContext& ctx, const json& o)
{
    (void)ctx;

    SceneObjectRegistry::ObjectList objects;
    const std::string model = jsonfield::Value(o, "model", std::string{});
    const std::string material = jsonfield::Value(o, "material", std::string{});
    const std::string layout = jsonfield::Value(o, "inputLayout", std::string("PosNormTanUV"));
    const std::wstring shader = Widen(jsonfield::Value(o, "shader", std::string("shaders/gbuffer_inst.hlsl")));
    const std::wstring computeShader = Widen(jsonfield::Value(o, "computeShader", std::string("shaders/instance_anim.hlsl")));
    const unsigned int count = jsonfield::Value(o, "count", 1u);

    auto instances = std::make_unique<GpuInstancedModels>(model, count, material, layout, shader, computeShader);

    float3 position = instances->GetPosition();
    float3 rotationRad = instances->GetRotationEulerRad();
    float3 scale = instances->GetScale();
    float3 value{};
    if (o.contains("position") && TryFloat3(o["position"], value))
    {
        position = value;
        instances->SetPosition(position);
    }
    if (o.contains("rotationDeg") && TryFloat3(o["rotationDeg"], value))
    {
        rotationRad = float3(value.x * DEG2RAD, value.y * DEG2RAD, value.z * DEG2RAD);
        instances->SetRotationEulerRad(rotationRad);
    }
    if (o.contains("scale") && TryFloat3(o["scale"], value))
    {
        scale = value;
        instances->SetScale(scale);
    }

    instances->SetModelMatrix(mat4::Scaling(scale) * mat4::RotationFromEulerXYZRad(rotationRad) * mat4::Translation(position));
    if (o.contains("castShadow") && o["castShadow"].is_boolean()) // UE Cast Shadow, as a static mesh's
    {
        instances->SetCastsShadow(o["castShadow"].get<bool>());
    }
    if (o.contains("rtCutoutOpacity") && o["rtCutoutOpacity"].is_number()) // as a static mesh's
    {
        instances->SetRtCutoutOpacity(o["rtCutoutOpacity"].get<float>());
    }
    objects.push_back(std::move(instances));
    return objects;
}

std::string ReadOceanPresetPath(const json& ocean)
{
    if (ocean.is_string())
    {
        return ocean.get<std::string>();
    }
    if (!ocean.is_object())
    {
        return {};
    }

    constexpr const char* kPathKeys[] = { "preset", "presetFile", "config", "configFile" };
    for (const char* key : kPathKeys)
    {
        if (ocean.contains(key) && ocean[key].is_string())
        {
            return ocean[key].get<std::string>();
        }
    }
    return {};
}

// An ocean block that names no preset: the level loads without its ocean and says so. It was an assert: a Release
// build passed it in silence (a level without its sea and not a line in the log), a Debug build died on it.
void RefuseOceanWithoutPreset(Scene& scene)
{
    LOG_ERROR(logging::LogCategory::Scene,
        "the level's \"ocean\" names no preset file (\"preset\": \"data/ocean/default.json\"): the level loads without an ocean");
    scene.DestroyOceanSimulation();
}

SceneObjectRegistry::ObjectList CreateOcean(SceneObjectRegistry::CreationContext& ctx, const json& ocean)
{
    SceneObjectRegistry::ObjectList objects;

    if (ocean.is_boolean())
    {
        if (!ocean.get<bool>())
        {
            ctx.scene.DestroyOceanSimulation();
            return objects;
        }

        RefuseOceanWithoutPreset(ctx.scene);
        return objects;
    }

    const std::string presetPath = ReadOceanPresetPath(ocean);
    if (presetPath.empty())
    {
        RefuseOceanWithoutPreset(ctx.scene);
        return objects;
    }

    OceanSimulation* oceanSimulation = ctx.scene.CreateOceanSimulation(Widen(presetPath));
    if (oceanSimulation)
    {
        objects.push_back(std::make_unique<OceanRenderable>(&ctx.scene.CameraRef(), ctx.scene.FrameDataAddress(), oceanSimulation));
    }
    return objects;
}

// Part E: GPU particle emitter. E3 moved the schema/parse into the shared factory
// (SceneObjectFactory::CreateParticleEmitterFromJson via vfx::ResolveEmitterDesc), so level
// loading and editor spawn build identical objects from "preset"/"overrides"/inline fields.
SceneObjectRegistry::ObjectList CreateParticleEmitter(SceneObjectRegistry::CreationContext& ctx, const json& o)
{
    (void)ctx;
    SceneObjectRegistry::ObjectList objects;
    objects.push_back(SceneObjectFactory::CreateParticleEmitterFromJson(o));
    return objects;
}

SceneObjectRegistry::ObjectList CreateDebugGrid(SceneObjectRegistry::CreationContext& ctx, const json& o)
{
    (void)ctx;

    SceneObjectRegistry::ObjectList objects;
    const float halfSize = jsonfield::Value(o, "halfSize", 100.0f);
    objects.push_back(std::make_unique<DebugGrid>(halfSize));
    return objects;
}
} // namespace

bool SceneObjectRegistry::Register(std::string type, Creator creator)
{
    if (type.empty() || !creator)
    {
        return false;
    }

    return creators_.try_emplace(std::move(type), std::move(creator)).second;
}

bool SceneObjectRegistry::Has(std::string_view type) const
{
    return creators_.find(std::string(type)) != creators_.end();
}

SceneObjectRegistry::ObjectList SceneObjectRegistry::Create(std::string_view type, CreationContext& ctx, const nlohmann::json& objectJson) const
{
    const auto it = creators_.find(std::string(type));
    if (it == creators_.end())
    {
        return {};
    }

    return it->second(ctx, objectJson);
}

SceneObjectRegistry SceneObjectRegistry::CreateWithBuiltins()
{
    SceneObjectRegistry registry;
    registry.Register("staticMesh", CreateStaticMesh);
    registry.Register("transparentMesh", CreateTransparentMesh);
    registry.Register("instancedModels", CreateInstancedModels);
    registry.Register("ocean", CreateOcean);
    registry.Register("debugGrid", CreateDebugGrid);
    registry.Register("particleEmitter", CreateParticleEmitter);
    return registry;
}
