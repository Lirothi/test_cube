// CPU-only regression: build the engine Debug|x64, then this tool's vcxproj.
// No window/device, level writes, asset writes, or editor preference changes.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <crtdbg.h> // main: no CRT window on an assert
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/levels/LevelManager.h"
#include "app/scene/Scene.h"
#include "editor/EditorContext.h"
#include "editor/EditorExtensionRegistry.h"
#include "editor/ui/CollisionEditorTab.h"
#include "editor/ui/InspectorMultiEdit.h"
#include "editor/ui/InspectorPanel.h"
#include "editor/ui/InspectorPropertyDelta.h"
#include "editor/ui/SceneOutlinerPanel.h"
#include "editor/commands/TransformObjectCommand.h"
#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/McpUiDriver.h"
#include "editor/scene/EnvironmentRuntime.h"
#include "app/game/Job.h" // TestTheJobSection: game::JobKeys
#include "rendering/core/Renderer.h"
#include "rendering/renderables/StaticMesh.h"
#include "vfx/ParticleEmitterObject.h"
#include "ocean/OceanRenderConfigJson.h"
#include "ocean/OceanWaterType.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "ImGuizmo/ImGuizmo.h"
#if INSPECTOR_BASELINE
#include "InspectorPanelBaseline.h"
#endif

using Json = nlohmann::json;
void Check(bool condition, const char* label)
{
    if (!condition) { throw std::runtime_error(label); }
}
void Check(bool condition, const std::string& label) { Check(condition, label.c_str()); }
bool Near(float a, float b) { return std::abs(a - b) < 0.00001f; }

EditorObject MakeObject(uint64_t id, const char* type, Json properties)
{
    EditorObject object;
    object.id.value = id;
    object.name = "Regression";
    object.type = type;
    object.properties = std::move(properties);
    return object;
}

// Architecture plan R10.1: the registry is the list of panels -- registered out of order, they come back in Order() (equal
// orders in their registration order), each with its slot; nothing else names them (the editor's frame and Window menu
// walk this list).
void TestPanelRegistryIsTheList()
{
    EditorExtensionRegistry registry;
    std::vector<std::string> drawn;
    const auto panel = [&drawn](const char* id, int order, EditorPanelSlot slot = EditorPanelSlot::Window)
    {
        return std::make_unique<EditorLambdaPanel>(id, id, nullptr, slot == EditorPanelSlot::Window,
            [&drawn, id](EditorContext&) { drawn.emplace_back(id); }, order, slot);
    };
    registry.RegisterPanel(panel("c", 30));
    registry.RegisterPanel(panel("gizmo", 0, EditorPanelSlot::AfterWindows));
    registry.RegisterPanel(panel("a", 10));
    registry.RegisterPanel(panel("b1", 20));
    registry.RegisterPanel(panel("b2", 20));
    std::string order;
    for (const auto& p : registry.Panels()) { order += std::string(p->Id()) + " "; }
    Check(order == "gizmo a b1 b2 c ", "panels come back in their order, equal orders as registered");
    Check(registry.FindPanel("gizmo")->Slot() == EditorPanelSlot::AfterWindows && registry.FindPanel("a")->Slot() == EditorPanelSlot::Window,
          "each keeps its slot");
    std::puts("PASS: R10.1 the panel registry is the list (order, slot)");
}

void TestComponents()
{
    using InspectorPropertyDelta::MergeComponents;
    Check(MergeComponents(Json{ "a", "b" }, Json{ "x", "b" },
        Json{ "c", "d", "e" }) == Json{ "x", "d", "e" }, "extra material slots preserved");
    Check(MergeComponents(Json{ "a", "b" }, Json{ "x", "b" },
        Json{ "c" }) == Json{ "x" }, "smaller slot arrays preserved");
    Json target = { { "flicker", { { "amplitude", 0.7 }, { "seed", 19 } } }, { "unknown", 123 } };
    Json effective = target;
    InspectorPropertyDelta::Apply(Json::object(),
        Json{ { "flicker", { { "frequencyHz", 2.0 } } } },
        Json::object(), Json{ { "flicker", { { "frequencyHz", 2.0 } } } }, target, effective);
    Check(target["flicker"]["seed"] == 19 && target["flicker"]["frequencyHz"] == 2.0 &&
        target["unknown"] == 123, "nested fields preserved");
}

void TestMultiEdit(EditorContext& ctx)
{
    auto& doc = ctx.document;
    EditorCommandStack history;
    InspectorMultiEdit edit;
    doc.Add(MakeObject(1, "staticMesh", { { "unknown", 123 } }));
    doc.Add(MakeObject(2, "staticMesh", { { "metalRough", { 0.8f, 0.7f } }, { "unknown", 456 } }));
    doc.Add(MakeObject(3, "staticMesh", { { "metalRough", { 0.4f, 0.1f } } }));
    for (uint64_t id = 1; id <= 3; ++id)
    {
        auto mesh = std::make_unique<StaticMesh>("", "", "", L"");
        mesh->MaterialParamsRef().metalRough = id == 1 ? Math::float2(0.2f, 0.4f) :
            (id == 2 ? Math::float2(0.8f, 0.7f) : Math::float2(0.4f, 0.1f));
        ctx.scene.AddObjectWithEditorId(std::move(mesh), id);
    }
    ctx.selection.SetOrdered({ EditorObjectId{1}, EditorObjectId{2} }, {1});
    Check(edit.Begin(ctx, history), "same-type selection accepted");
    for (float value : { 0.9f, 0.55f })
    {
        Check(edit.Begin(ctx, history), "gesture continuation");
        doc.Find({1})->properties["metalRough"] = { 0.2f, value };
        ctx.scene.FindEditorObject(1)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y = value;
        doc.SetDirty(true);
        edit.End(ctx, history, true);
        Check(history.HistorySize() == 0, "no undo spam during drag");
        const auto& other = *doc.Find({2});
        Check(Near(other.properties["metalRough"][0].get<float>(), 0.8f), "metallic preserved");
        Check(Near(other.properties["metalRough"][1].get<float>(), value), "roughness broadcast");
        Check(Near(ctx.scene.FindEditorObject(2)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y, value),
            "live material updated");
        Check(Near(doc.Find({3})->properties["metalRough"][1].get<float>(), 0.1f), "unselected object unchanged");
    }
    edit.Begin(ctx, history);
    edit.End(ctx, history, false);
    Check(history.HistorySize() == 1, "one undo entry for entire gesture");
    history.Undo(ctx);
    Check(!doc.Find({1})->properties.contains("metalRough"), "undo restores inherited field absence");
    Check(Near(ctx.scene.FindEditorObject(1)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y, 0.4f),
        "undo restores inherited runtime material");
    Check(Near(doc.Find({2})->properties["metalRough"][1].get<float>(), 0.7f), "undo restores second object");
    history.Redo(ctx);
    Check(Near(doc.Find({2})->properties["metalRough"][1].get<float>(), 0.55f), "redo all");
    Check(doc.Find({1})->properties["unknown"] == 123 && doc.Find({2})->properties["unknown"] == 456,
        "unknown properties preserved");
    std::puts("PASS: live materials and grouped undo/redo");

    doc.Find({2})->transform.position = Math::float3(10, 20, 30);
    doc.SetDirty(true);
    edit.Begin(ctx, history);
    auto transform = doc.Find({1})->transform;
    transform.position.x = 9;
    TransformObjectCommand::ApplyTransform(ctx, {1}, transform);
    edit.End(ctx, history, false);
    Check(doc.Find({2})->transform.position.x == 9 &&
        doc.Find({2})->transform.position.y == 20 && doc.Find({2})->transform.position.z == 30,
        "transform edits preserve other axes");
    history.Undo(ctx);
    Check(doc.Find({2})->transform.position.x == 10, "undo transform");

    edit.Begin(ctx, history);
    const auto version = doc.ContentVersion();
    const auto entries = history.HistorySize();
    for (int i = 0; i < 2000; ++i) { edit.Begin(ctx, history); edit.End(ctx, history, false); }
    Check(doc.ContentVersion() == version && history.HistorySize() == entries, "idle selection does not mutate");
    std::puts("PASS: transforms and idle frames");

    doc.Add(MakeObject(4, "particleEmitter", { { "preset", "unloaded-test-preset" } }));
    doc.Add(MakeObject(5, "particleEmitter", Json::object()));
    vfx::EmitterDesc first, second;
    first.lifetimeMin = 1; first.lifetimeMax = 2;
    second.lifetimeMin = 3; second.lifetimeMax = 4;
    ctx.scene.AddObjectWithEditorId(std::make_unique<ParticleEmitterObject>(first), 4);
    ctx.scene.AddObjectWithEditorId(std::make_unique<ParticleEmitterObject>(second), 5);
    ctx.selection.SetOrdered({ EditorObjectId{4}, EditorObjectId{5} }, {4});
    Check(edit.Begin(ctx, history), "mixed preset/inline emitter selection");
    doc.Find({4})->properties["overrides"]["lifetime"] = { 1.0f, 9.0f };
    ctx.scene.FindEditorObject(4)->As<ParticleEmitterObject>()->DescRef().lifetimeMax = 9;
    doc.SetDirty(true);
    edit.End(ctx, history, false);
    Check(!doc.Find({5})->properties.contains("overrides") &&
        doc.Find({5})->properties["lifetime"] == Json{3.0f, 9.0f}, "emitter override paths and components");
    Check(ctx.scene.FindEditorObject(5)->As<ParticleEmitterObject>()->Desc().lifetimeMax == 9, "emitter runtime");
    history.Undo(ctx);
    Check(!doc.Find({4})->properties.contains("overrides") &&
        ctx.scene.FindEditorObject(5)->As<ParticleEmitterObject>()->Desc().lifetimeMax == 4, "emitter undo");
    std::puts("PASS: preset/inline emitters");

    doc.Environment().push_back(MakeObject(6, "pointLight", { { "radius", 5.0f } }));
    doc.Environment().push_back(MakeObject(7, "pointLight", { { "radius", 9.0f } }));
    ctx.scene.GetLightManager().PointLights().resize(2);
    EnvironmentRuntime::Apply(ctx, doc.Environment()[0]);
    EnvironmentRuntime::Apply(ctx, doc.Environment()[1]);
    ctx.selection.SetOrdered({ EditorObjectId{6}, EditorObjectId{7} }, {6});
    Check(edit.Begin(ctx, history), "same-type environment selection");
    doc.Environment()[0].properties["color"] = { 0.25f, 1.0f, 1.0f };
    EnvironmentRuntime::Apply(ctx, doc.Environment()[0]);
    doc.SetDirty(true);
    edit.End(ctx, history, false);
    Check(doc.Environment()[1].properties["color"] == Json{0.25f, 1.0f, 1.0f} &&
        doc.Environment()[1].properties["radius"] == 9.0f, "light color shared, radius preserved");
    history.Undo(ctx);
    Check(!doc.Environment()[0].properties.contains("color") &&
        !doc.Environment()[1].properties.contains("color"), "environment undo");
    ctx.selection.SetOrdered({ EditorObjectId{1}, EditorObjectId{6} }, {1});
    Check(!edit.Begin(ctx, history), "heterogeneous selection rejected");
    std::puts("PASS: component deltas, runtime materials/emitters, transforms, lights, undo/redo, idle");
}

template<class Panel>
double BenchmarkPostProcess(EditorContext& ctx)
{
    Panel panel;
    EditorCommandStack history;
    AssetRegistry registry;
    EditorExtensionRegistry extensions;
    bool open = true;
    using Clock = std::chrono::steady_clock;
    double elapsed = 0;
    for (int frame = 0; frame < 320; ++frame)
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(1300, 6000), ImGuiCond_Always);
        ImGui::Begin("Inspector");
        for (const char* section : { "Camera Exposure", "Color Pipeline", "Ambient Occlusion (GTAO)",
            "Aerial Perspective", "Bloom" })
        {
            ImGui::GetStateStorage()->SetInt(ImGui::GetID(section), 1);
        }
        ImGui::End();
        const auto start = Clock::now();
        panel.Draw(ctx, history, registry, extensions, &open);
        if (frame >= 20) { elapsed += std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }
        ImGui::Render();
    }
    Check(history.HistorySize() == 0, "idle Post Process has no undo entries");
    return elapsed / 300.0;
}

class DragProbe final : public IEditorPropertyDrawer
{
public:
    mutable ImVec2 min{}, max{};
    std::string_view Type() const override { return "staticMesh"; }
    void Draw(EditorContext& ctx, EditorCommandStack&, const AssetRegistry&, EditorObject& object) const override
    {
        auto& mp = ctx.scene.FindEditorObject(object.id.value)->As<GBufferRenderable>()->MaterialParamsRef();
        float roughness = mp.metalRough.y;
        if (ImGui::DragFloat("Probe Roughness", &roughness, 0.01f, 0.0f, 1.0f))
        {
            mp.metalRough.y = roughness;
            object.properties["metalRough"] = { mp.metalRough.x, roughness };
            ctx.document.SetDirty(true);
        }
        min = ImGui::GetItemRectMin();
        max = ImGui::GetItemRectMax();
    }
};

// Architecture plan R10.2 (owner's В10): a panel that throws -- after ImGui::Begin, after PushID -- is closed and the editor
// goes on: the frame ends (ImGui::Render), the panel beside it is drawn, the NEXT frame is drawn, and ImGui's recovery
// settings are as they were. In Debug this runs ImGui's recovery with its assert ON by default: a guard that forgot to
// switch it off is an assert here (the control), not a pass.
void TestAThrowingPanelIsClosed(EditorContext& ctx)
{
    bool openAfterBegin = true;
    bool openAfterPushId = true;
    bool openNeighbour = true;
    int neighbourFrames = 0;
    EditorLambdaPanel throwsAfterBegin("throwsAfterBegin", "Throws After Begin", &openAfterBegin, true, [](EditorContext&)
    {
        ImGui::Begin("Throws After Begin");
        ImGui::TextUnformatted("about to throw");
        throw std::runtime_error("after Begin");
    }, 10);
    EditorLambdaPanel throwsAfterPushId("throwsAfterPushId", "Throws After PushID", &openAfterPushId, true, [](EditorContext&)
    {
        ImGui::Begin("Throws After PushID");
        ImGui::PushID("deep");
        ImGui::PushID(7);
        throw std::runtime_error("after PushID");
    }, 20);
    EditorLambdaPanel neighbour("neighbour", "Neighbour", &openNeighbour, true, [&neighbourFrames](EditorContext&)
    {
        ImGui::Begin("Neighbour");
        ImGui::TextUnformatted("drawn");
        ImGui::End();
        ++neighbourFrames;
    }, 30);
    ImGuiIO& io = ImGui::GetIO();
    const bool assertBefore = io.ConfigErrorRecoveryEnableAssert;
    const bool tooltipBefore = io.ConfigErrorRecoveryEnableTooltip;
    const bool logBefore = io.ConfigErrorRecoveryEnableDebugLog;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        for (IEditorPanel* panel : { static_cast<IEditorPanel*>(&throwsAfterBegin), static_cast<IEditorPanel*>(&throwsAfterPushId),
                                     static_cast<IEditorPanel*>(&neighbour) })
        {
            if (panel->IsVisible()) { DrawPanelGuarded(*panel, ctx); }
        }
        ImGui::Render();
    };
    frame();
    Check(!openAfterBegin && !openAfterPushId, "a panel that threw (after Begin, after PushID) is closed");
    Check(neighbourFrames == 1, "the panel beside it is drawn in the same frame");
    frame();
    Check(neighbourFrames == 2, "the next frame is drawn");
    Check(io.ConfigErrorRecoveryEnableAssert == assertBefore && io.ConfigErrorRecoveryEnableTooltip == tooltipBefore &&
          io.ConfigErrorRecoveryEnableDebugLog == logBefore, "ImGui's recovery settings are as they were");
    std::puts("PASS: R10.2 a panel that throws (after Begin, after PushID) is closed, the frame and the next one drawn");
}

void TestMouseGesture(EditorContext& ctx)
{
    ctx.selection.SetOrdered({ EditorObjectId{1}, EditorObjectId{2} }, {1});
    EditorCommandStack history;
    InspectorPanel panel;
    AssetRegistry registry;
    EditorExtensionRegistry extensions;
    auto probe = std::make_unique<DragProbe>();
    const auto* rect = probe.get();
    extensions.RegisterPropertyDrawer(std::move(probe));
    bool open = true;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(900, 1200), ImGuiCond_Always);
        panel.Draw(ctx, history, registry, extensions, &open);
        ImGui::Render();
    };
    frame(); frame();
    const float x = rect->min.x + 25, y = (rect->min.y + rect->max.y) * 0.5f;
    auto& io = ImGui::GetIO();
    io.AddMousePosEvent(x, y);
    frame();
    io.AddMouseButtonEvent(0, true);
    frame();
    Check(ImGui::IsAnyItemActive(), "mouse activates actual inspector widget");
    const float before = ctx.scene.FindEditorObject(1)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y;
    for (int i = 1; i <= 4; ++i)
    {
        io.AddMousePosEvent(x + i * 5, y);
        frame();
        Check(history.HistorySize() == 0, "UI drag remains a single pending transaction");
    }
    io.AddMouseButtonEvent(0, false);
    frame(); frame();
    const float after = ctx.scene.FindEditorObject(1)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y;
    Check(!Near(before, after), "actual mouse drag changes roughness");
    Check(Near(ctx.scene.FindEditorObject(2)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y, after),
        "actual inspector UI broadcasts changes");
    Check(history.HistorySize() == 1, "mouse release commits one batch undo");
    history.Undo(ctx);
    Check(Near(ctx.scene.FindEditorObject(1)->As<GBufferRenderable>()->MaterialParamsRef().metalRough.y, before),
        "actual UI gesture undo");
    std::puts("PASS: ImGui mouse drag -> existing InspectorPanel -> all selected objects -> one undo");
}

// The outliner's category box (owner, 2026-10-22): the real panel, a real mouse. Meshes 1 and 2 and point light 6 in
// the group "Lamps", mesh 2 off -> one click on the group row's "On" box raises SetGroupEnabled for all three, ON (a
// mix turns everything on); the controller's road (setEnabled over the targets) changes mesh 2 alone, one undo entry;
// a second click turns all three off, again one entry. The selection is never touched.
// The Mesh Editor's Collision tab with real ImGui input: nothing written by looking at it, a click on "+ Box" adds a primitive, a drag of the
// gizmo's axis moves it, and the block comes off the document again when the shape goes back to Auto.
void TestCollisionTab()
{
    Json doc = { { "geometry", "models/coconut/coconut.mesh.bin" }, { "materials", Json::array({ "m" }) } };
    const Json untouched = doc;
    const std::vector<std::string> slots = { "m" };
    CollisionEditorTab tab;
    tab.Reset();
    auto& io = ImGui::GetIO();
    const ImVec2 canvasMin(0.0f, 2000.0f), canvasMax(1000.0f, 3000.0f);
    Math::mat4 view, proj;
    DirectX::XMStoreFloat4x4(&view.m, DirectX::XMMatrixLookAtLH(DirectX::XMVectorSet(0.0f, 2.0f, -5.0f, 1.0f), DirectX::XMVectorZero(), DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f)));
    DirectX::XMStoreFloat4x4(&proj.m, DirectX::XMMatrixPerspectiveFovLH(1.0f, 1.0f, 0.1f, 100.0f));
    const auto frame = [&]
    {
        ImGui::NewFrame();
        ImGuizmo::BeginFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(1000, 1900), ImGuiCond_Always);
        ImGui::Begin("Collision Regression");
        tab.Draw(doc, slots);
        ImGui::End();
        ImGui::SetNextWindowPos(canvasMin, ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(canvasMax.x - canvasMin.x, canvasMax.y - canvasMin.y), ImGuiCond_Always);
        ImGui::Begin("Collision Regression Canvas", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize);
        tab.DrawGizmo(doc, ImGui::GetWindowDrawList(), canvasMin, canvasMax, view, proj);
        ImGui::End();
        ImGui::Render();
    };
    frame(); frame();
    Check(doc == untouched, "the Collision tab writes nothing by being looked at");

    doc["collision"] = { { "shape", "custom" } };
    frame(); frame();
    // The button, by its own id: a sweep of the mouse down the window until ImGui says it is under it.
    ImGuiWindow* window = ImGui::FindWindowByName("Collision Regression");
    Check(window != nullptr, "the tab's window drawn");
    const ImGuiID addBox = window->GetID("+ Box");
    bool found = false;
    ImVec2 at;
    for (float y = 0.0f; y < 400.0f && !found; y += 2.0f)
    {
        for (float x = 5.0f; x < 120.0f && !found; x += 12.0f)
        {
            io.AddMousePosEvent(x, y);
            frame();
            if (GImGui->HoveredId == addBox)
            {
                found = true;
                at = ImVec2(x, y);
            }
        }
    }
    Check(found, "+ Box found under the mouse");
    const std::uint64_t linesBefore = tab.LinesRevision();
    io.AddMousePosEvent(at.x, at.y);
    frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    frame();
    Check(doc["collision"].contains("shapes") && doc["collision"]["shapes"].size() == 1 && doc["collision"]["shapes"][0].value("type", std::string()) == "box", "+ Box adds a box");
    Check(tab.SelectedPrimitive() == 0, "the new box is selected");
    // The preview draws these lines and re-renders only when the revision moves: it has to move now, and to stand still while nothing changes, or every frame costs a GPU wait.
    Check(!tab.SelectedLines().empty() && tab.LinesRevision() != linesBefore, "the new box's edges reach the preview");
    const std::uint64_t linesSettled = tab.LinesRevision();
    frame(); frame();
    Check(tab.LinesRevision() == linesSettled, "the shape's revision stands still while nothing changes");

    // The gizmo. Put the box at the origin, then look for the X axis handle: a sweep along the screen line the axis projects on, until the gizmo says it holds the mouse.
    doc["collision"]["shapes"][0]["center"] = Json::array({ 0.0, 0.0, 0.0 });
    frame();
    const auto toScreen = [&](const Math::float3& p)
    {
        const Math::float4 clip = (view * proj).Transform(Math::float4(p, 1.0f));
        return ImVec2(canvasMin.x + (clip.x / clip.w * 0.5f + 0.5f) * (canvasMax.x - canvasMin.x), canvasMin.y + (0.5f - clip.y / clip.w * 0.5f) * (canvasMax.y - canvasMin.y));
    };
    const ImVec2 origin = toScreen(Math::float3(0.0f, 0.0f, 0.0f));
    const ImVec2 along = toScreen(Math::float3(1.0f, 0.0f, 0.0f));
    const float length = std::hypot(along.x - origin.x, along.y - origin.y);
    const ImVec2 axis((along.x - origin.x) / length, (along.y - origin.y) / length);
    float grab = -1.0f;
    for (float d = 12.0f; d < 400.0f && grab < 0.0f; d += 6.0f)
    {
        io.AddMousePosEvent(origin.x + axis.x * d, origin.y + axis.y * d);
        frame();
        frame();
        if (tab.GizmoWantsMouse()) { grab = d; }
    }
    Check(grab > 0.0f, "the gizmo's axis says it holds the mouse");
    const float beforeX = doc["collision"]["shapes"][0]["center"][0].get<float>();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    frame();
    frame();
    for (int step = 1; step <= 10; ++step)
    {
        io.AddMousePosEvent(origin.x + axis.x * (grab + step * 8.0f), origin.y + axis.y * (grab + step * 8.0f));
        frame();
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    frame();
    const float afterX = doc["collision"]["shapes"][0]["center"][0].get<float>();
    const float afterY = doc["collision"]["shapes"][0]["center"][1].get<float>();
    Check(afterX > beforeX + 0.05f && std::fabs(afterY) < 1.0e-3f, "dragging the gizmo's X axis moves the box along x");

    // ImGuizmo's matrix is the engine's: what the gizmo draws is where the primitive stands.
    {
        const float translation[3] = { 1.0f, 2.0f, 3.0f }, rotation[3] = { 10.0f, 20.0f, 30.0f }, scale[3] = { 1.0f, 1.0f, 1.0f };
        float gizmoMatrix[16];
        ImGuizmo::RecomposeMatrixFromComponents(translation, rotation, scale, gizmoMatrix);
        constexpr float kToRad = 3.14159265358979f / 180.0f;
        const Math::mat4 engine = Math::mat4::RotationFromEulerXYZRad(Math::float3(10.0f * kToRad, 20.0f * kToRad, 30.0f * kToRad)) * Math::mat4::Translation(Math::float3(1.0f, 2.0f, 3.0f));
        DirectX::XMFLOAT4X4 engineFloats;
        DirectX::XMStoreFloat4x4(&engineFloats, engine.xm());
        float worst = 0.0f;
        for (int i = 0; i < 16; ++i) { worst = std::max(worst, std::fabs(gizmoMatrix[i] - (&engineFloats.m[0][0])[i])); }
        Check(worst < 1.0e-5f, "ImGuizmo's Euler order is the engine's");
    }

    // Back to no custom shape: the block is written without its defaults, and an emptied one is no key at all.
    doc["collision"] = { { "shape", "none" } };
    frame();
    tab.Reset();
    Check(!tab.GizmoWantsMouse() && tab.SelectedPrimitive() == -1, "Reset forgets the selection");
    io.AddMousePosEvent(-1.0f, -1.0f);
    frame();
    std::puts("PASS: Collision tab: looking writes nothing, click -> + Box, gizmo drag -> the box moves along its axis, ImGuizmo's Euler order = the engine's");
}

// R21.3: MCP's `ui` tool (editor/intent/McpUiDriver) drives real ImGui frames. A click by label presses that button
// and nothing else; a label nobody drew is refused with the list of what was; a button another window covers is
// refused and NOT pressed when the tool may not bring its window forward (the control: the same click with the window
// brought forward presses it); a right-click opens a context menu whose items the answer names, and a click there picks
// one; ctrl+z reaches ImGui with its modifier and a bare z without; typed text reaches the input the click activated;
// a row scrolled out of its child is refused until the wheel brings it in; a nested tree node in a window as narrow as
// the Content Browser's Sources is clicked on its label (selected), not on the arrow its row's middle falls on; a hover
// rests half a second whatever the frame rate, long enough for a delayed tooltip (and a submenu's 0.30 s); a combo,
// which ImGui reports without a label, is clicked by its label and its list picked from.
// A window is named by its title (an unsaved edit's " *" aside) or its ### id, as the editor's "Level Editor *###LevelEditor".
void TestMcpUiDrivesImGui()
{
    using nlohmann::json;
    mcpui::Install();
    int pressedA = 0, pressedCovered = 0, coverPressed = 0, menuPicked = 0, ctrlZ = 0, bareZ = 0;
    char name[64] = {};
    int rowPressed[40] = {};
    int innerSelected = 0, innerToggled = 0, delayedTooltip = 0, flavour = 0, f6 = 0;
    bool lightsOn = false; // a checkbox: `items` says its state (2026-12-05, the RT debug view's [F6])
    float amount = 0.0f;
    static const char* const kFlavours[] = { "Vanilla", "Chocolate", "Mint" };
    ImVec2 coveredMin(0, 0), coveredMax(0, 0);
    // R25.g: the viewport -- what no window covers: a press there, the mouse's road while it is held, where it is let go,
    // and a shape in the background list.
    int viewportPresses = 0;
    bool viewportDown = false, viewportCtrl = false;
    ImVec2 pressAt(0, 0), releaseAt(0, 0);
    std::vector<ImVec2> heldPath;
    ImVec2 backgroundShape(1000.0f, 2000.0f);
    ImVec2 regressionWindowSize(600.0f, 400.0f);
    const auto frame = [&]
    {
        mcpui::BeforeNewFrame();
        ImGui::NewFrame();
        {
            const ImGuiIO& frameIo = ImGui::GetIO();
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !frameIo.WantCaptureMouse)
            {
                ++viewportPresses;
                viewportDown = true;
                viewportCtrl = frameIo.KeyCtrl;
                pressAt = frameIo.MousePos;
                heldPath.clear();
            }
            if (viewportDown && ImGui::IsMouseDown(ImGuiMouseButton_Left))
            {
                heldPath.push_back(frameIo.MousePos);
            }
            if (viewportDown && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
            {
                viewportDown = false;
                releaseAt = frameIo.MousePos;
            }
            ImGui::GetBackgroundDrawList()->AddRectFilled(backgroundShape,
                ImVec2(backgroundShape.x + 20.0f, backgroundShape.y + 20.0f), IM_COL32(255, 0, 0, 255));
        }
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(regressionWindowSize, ImGuiCond_Always);
        ImGui::Begin("UI Driver Regression *###UiDriverRegression"); // a title with an unsaved edit's mark, as the editor's
        if (ImGui::Button("Press Me##a")) { ++pressedA; }
        if (ImGui::BeginPopupContextItem("##pressMeMenu"))
        {
            if (ImGui::MenuItem("Pick Me")) { ++menuPicked; }
            ImGui::EndPopup();
        }
        if (ImGui::Button("Covered")) { ++pressedCovered; }
        coveredMin = ImGui::GetItemRectMin();
        coveredMax = ImGui::GetItemRectMax();
        ImGui::InputText("Name", name, sizeof(name));
        ImGui::Button("Wait For Me");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) { ++delayedTooltip; ImGui::SetTooltip("Waited"); }
        if (ImGui::BeginCombo("Flavour", kFlavours[flavour])) // ImGui reports a combo to the hooks without its label
        {
            for (int i = 0; i < 3; ++i)
            {
                if (ImGui::Selectable(kFlavours[i], i == flavour)) { flavour = i; }
            }
            ImGui::EndCombo();
        }
        ImGui::SliderFloat("Amount", &amount, 0.0f, 1.0f); // a Ctrl+click types into it; ImGui clamps no typed value
        ImGui::BeginChild("##rows", ImVec2(220.0f, 100.0f), true); // forty rows, four in view
        for (int row = 0; row < 40; ++row)
        {
            if (ImGui::Button(("Row " + std::to_string(row)).c_str())) { ++rowPressed[row]; }
        }
        ImGui::EndChild();
        // A folder tree as narrow as the Content Browser's Sources: the middle of the nested node's row is its arrow.
        const ImGuiStyle& style = ImGui::GetStyle();
        const float arrowMiddle = style.IndentSpacing + (ImGui::GetFontSize() + style.FramePadding.x * 2.0f) * 0.5f;
        ImGui::SameLine();
        ImGui::BeginChild("##tree", ImVec2(arrowMiddle * 2.0f + style.WindowPadding.x * 2.0f, 100.0f), true);
        if (ImGui::TreeNodeEx("Outer", ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanFullWidth))
        {
            const bool innerOpen = ImGui::TreeNodeEx("Inner", ImGuiTreeNodeFlags_OpenOnArrow |
                ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanFullWidth);
            if (ImGui::IsItemToggledOpen()) { ++innerToggled; }
            else if (ImGui::IsItemClicked()) { ++innerSelected; }
            if (innerOpen)
            {
                ImGui::TreeNodeEx("Leaf", ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen);
                ImGui::TreePop();
            }
            ImGui::TreePop();
        }
        ImGui::EndChild();
        ImGui::Checkbox("Lights On", &lightsOn);
        if (ImGui::IsKeyPressed(ImGuiKey_Z, false)) { ++(ImGui::GetIO().KeyCtrl ? ctrlZ : bareZ); }
        if (ImGui::IsKeyPressed(ImGuiKey_F6, false)) { ++f6; }
        ImGui::End();
        ImGui::SetNextWindowPos(ImVec2(coveredMin.x - 20, coveredMin.y - 10), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(coveredMax.x - coveredMin.x + 200, coveredMax.y - coveredMin.y + 20), ImGuiCond_Always);
        ImGui::Begin("Cover", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize);
        if (ImGui::Button("Cover Button")) { ++coverPressed; }
        ImGui::End();
        mcpui::BeforeRender();
        ImGui::Render();
    };
    const auto drive = [&](const json& arguments)
    {
        std::future<editormcp::ToolResult> answer = mcpui::Submit(arguments);
        for (int i = 0; i < 300 && answer.wait_for(std::chrono::seconds(0)) != std::future_status::ready; ++i) { frame(); }
        Check(answer.wait_for(std::chrono::seconds(0)) == std::future_status::ready, "a ui call finishes within 300 frames");
        frame(); // the mouse leaves
        return answer.get();
    };
    frame(); frame();

    const editormcp::ToolResult listed = drive({ { "action", "items" }, { "window", "UI Driver Regression" } });
    Check(!listed.isError && listed.text.find("Press Me##a") != std::string::npos && listed.text.find("Covered") != std::string::npos,
        "items lists the window's buttons: " + listed.text.substr(0, 300));

    // The cover first, while the "Cover" window is in front: refused and pressed by nobody.
    const editormcp::ToolResult covered = drive({ { "action", "click" }, { "label", "Covered" }, { "window", "UiDriverRegression" },
        { "focus", false } });
    Check(covered.isError && pressedCovered == 0 && coverPressed == 0,
        "a covered button is refused, nothing pressed: " + covered.text.substr(0, 300));
    const editormcp::ToolResult forward = drive({ { "action", "click" }, { "label", "Covered" }, { "window", "UiDriverRegression" } });
    Check(!forward.isError && pressedCovered == 1 && coverPressed == 0,
        "the same click with its window brought forward presses it, only it: " + forward.text.substr(0, 200));

    const editormcp::ToolResult press = drive({ { "action", "click" }, { "label", "Press Me" } });
    Check(!press.isError && pressedA == 1, "a click by the label's visible part presses the button once: " + press.text.substr(0, 200));
    const editormcp::ToolResult nobody = drive({ { "action", "click" }, { "label", "Nobody" } });
    Check(nobody.isError && nobody.text.find("Press Me##a") != std::string::npos && pressedA == 1,
        "an unknown label is refused with what was drawn: " + nobody.text.substr(0, 200));

    const editormcp::ToolResult menu = drive({ { "action", "click" }, { "label", "Press Me" }, { "button", "right" } });
    Check(!menu.isError && pressedA == 1 && json::parse(menu.text)["popupItems"].dump().find("Pick Me") != std::string::npos,
        "a right-click opens the context menu and names its items, the button not pressed: " + menu.text.substr(0, 300));
    const editormcp::ToolResult pick = drive({ { "action", "click" }, { "label", "Pick Me" }, { "window", "popup" } });
    Check(!pick.isError && menuPicked == 1, "a click in the popup picks its item: " + pick.text.substr(0, 200));

    drive({ { "action", "key" }, { "keys", "ctrl+z" } });
    drive({ { "action", "key" }, { "keys", "z" } });
    Check(ctrlZ == 1 && bareZ == 1, "ctrl+z reaches ImGui with Ctrl down, a bare z without");
    drive({ { "action", "key" }, { "keys", "f6" } });
    Check(f6 == 1, "f6 reaches ImGui once (the developer keys read ImGui's F6: the RT debug view)");

    // A checkbox's state in `items`: what the frame drew, before and after a click toggles it.
    const auto lightsChecked = [&]() -> int
    {
        const json items = json::parse(drive({ { "action", "items" }, { "window", "UI Driver Regression" } }).text);
        for (const json& item : items.value("items", json::array()))
        {
            if (item.value("label", "") == "Lights On")
            {
                return item.contains("checked") ? (item["checked"].get<bool>() ? 1 : 0) : -1;
            }
        }
        return -2;
    };
    const int checkedBefore = lightsChecked();
    drive({ { "action", "click" }, { "label", "Lights On" } });
    const int checkedAfter = lightsChecked();
    Check(checkedBefore == 0 && lightsOn && checkedAfter == 1,
        "items says a checkbox's state: off (" + std::to_string(checkedBefore) + "), a click, on (" +
        std::to_string(checkedAfter) + ") -- -1 = no `checked`, -2 = not listed");
    drive({ { "action", "click" }, { "label", "Lights On" } });
    Check(!lightsOn && lightsChecked() == 0, "and off again");
    const editormcp::ToolResult badKey = drive({ { "action", "key" }, { "keys", "ctrl+banana" } });
    Check(badKey.isError, "an unknown key is refused: " + badKey.text);

    drive({ { "action", "click" }, { "label", "Name" } });
    drive({ { "action", "type" }, { "text", "abc" } });
    Check(std::string(name) == "abc", std::string("typed text reaches the input the click activated: ") + name);
    drive({ { "action", "key" }, { "keys", "enter" } });

    // A row scrolled out of its child window is no item to click; the wheel over a row in view brings it in.
    const editormcp::ToolResult hidden = drive({ { "action", "click" }, { "label", "Row 39" } });
    Check(hidden.isError && rowPressed[39] == 0, "a row scrolled out of view is refused: " + hidden.text.substr(0, 160));
    const editormcp::ToolResult scrolled = drive({ { "action", "scroll" }, { "label", "Row 0" }, { "wheel", -40.0 } });
    Check(!scrolled.isError && scrolled.text.find("Row 39") != std::string::npos && rowPressed[0] == 0,
        "scroll turns the wheel over a row and names the rows in view then, pressing none: " + scrolled.text.substr(0, 300));
    const editormcp::ToolResult reached = drive({ { "action", "click" }, { "label", "Row 39" } });
    Check(!reached.isError && rowPressed[39] == 1, "the row scrolled into view is clicked: " + reached.text.substr(0, 160));

    // A nested tree node is clicked on its label, as a person clicks a folder: selected, not toggled by its arrow.
    const editormcp::ToolResult inner = drive({ { "action", "click" }, { "label", "Inner" } });
    Check(!inner.isError && innerSelected == 1 && innerToggled == 0,
        "a nested tree node in a narrow window is clicked on its label, not its arrow (selected " + std::to_string(innerSelected) +
        ", toggled " + std::to_string(innerToggled) + "): " + inner.text.substr(0, 160));

    // A hover rests for a time, as a person's does: at 250 fps 40 frames are 0.16 s, short of a delayed tooltip's 0.40 s
    // (the control: `seconds` 0 holds only the frames, and the tooltip never shows); the default half second shows it.
    const float frameTime = ImGui::GetIO().DeltaTime;
    ImGui::GetIO().DeltaTime = 1.0f / 250.0f;
    const editormcp::ToolResult brief = drive({ { "action", "hover" }, { "label", "Wait For Me" }, { "seconds", 0.0 } });
    const int briefTooltip = delayedTooltip;
    const editormcp::ToolResult rested = drive({ { "action", "hover" }, { "label", "Wait For Me" } });
    ImGui::GetIO().DeltaTime = frameTime;
    Check(!brief.isError && briefTooltip == 0, "a hover of 40 frames at 250 fps shows no delayed tooltip (" +
        std::to_string(briefTooltip) + " frames): " + brief.text.substr(0, 160));
    Check(!rested.isError && delayedTooltip > 0, "a hover holds the mouse half a second: the delayed tooltip shows (" +
        std::to_string(delayedTooltip) + " frames): " + rested.text.substr(0, 160));

    // A combo reaches the hooks without its label: a click by the label finds it by the id the label makes there, opens
    // its list, and a click in the list picks.
    const editormcp::ToolResult combo = drive({ { "action", "click" }, { "label", "Flavour" } });
    Check(!combo.isError && json::parse(combo.text).value("clicked", std::string()) == "Flavour" &&
        json::parse(combo.text)["popupItems"].dump().find("Mint") != std::string::npos,
        "a combo is clicked by its label and its list opens: " + combo.text.substr(0, 300));
    const editormcp::ToolResult flavourPicked = drive({ { "action", "click" }, { "label", "Mint" }, { "window", "popup" } });
    Check(!flavourPicked.isError && flavour == 2, "a click in the combo's list picks it: " + flavourPicked.text.substr(0, 160));

    // R22.a: a slider takes typed text only on a Ctrl+click. The control: a plain click sets the value where the mouse is
    // and typing then lands nowhere; with `mods` ctrl the typed 7 (past the slider's 1: ImGui clamps no typed value
    // without ClampOnInput) is the value. Modifiers it does not know, or on an action other than a click, are refused.
    const editormcp::ToolResult plainSlider = drive({ { "action", "click" }, { "label", "Amount" } });
    drive({ { "action", "type" }, { "text", "7" } });
    drive({ { "action", "key" }, { "keys", "enter" } });
    const float plainAmount = amount;
    Check(!plainSlider.isError && plainAmount > 0.1f && plainAmount < 0.9f,
        "a plain click on a slider sets the value under the mouse, and typing then changes nothing (" +
        std::to_string(plainAmount) + "): " + plainSlider.text.substr(0, 160));
    const editormcp::ToolResult ctrlSlider = drive({ { "action", "click" }, { "label", "Amount" }, { "mods", "ctrl" } });
    drive({ { "action", "type" }, { "text", "7" } });
    drive({ { "action", "key" }, { "keys", "enter" } });
    Check(!ctrlSlider.isError && json::parse(ctrlSlider.text).value("mods", std::string()) == "ctrl" && amount == 7.0f,
        "a click with `mods` ctrl opens the slider's text input: the typed 7 is the value (" + std::to_string(amount) +
        "): " + ctrlSlider.text.substr(0, 160));
    const editormcp::ToolResult badMods = drive({ { "action", "click" }, { "label", "Amount" }, { "mods", "ctrl+banana" } });
    const editormcp::ToolResult hoverMods = drive({ { "action", "hover" }, { "label", "Amount" }, { "mods", "ctrl" } });
    Check(badMods.isError && hoverMods.isError && amount == 7.0f,
        "an unknown modifier, or one on a hover, is refused and nothing pressed: " + badMods.text + " / " + hoverMods.text);

    // R25.g: the viewport, a point no window covers. A click `at` it presses there, with Ctrl when `mods` asks; the same
    // click over the regression's window is refused and presses nothing (the control). A drag presses at `from`, holds the
    // button while the mouse goes to `to` in `steps` frames, a step a frame, and lets go there; from over a window it is
    // refused. `drawlists` counts the background list's shape, and its checksum follows the shape: drawn again the same,
    // the same sum; moved one pixel, another (the control).
    const auto same = [](ImVec2 a, ImVec2 b) { return std::fabs(a.x - b.x) < 0.01f && std::fabs(a.y - b.y) < 0.01f; };
    const int labelPresses = pressedA + pressedCovered + coverPressed;
    const editormcp::ToolResult atViewport = drive({ { "action", "click" }, { "at", { 1200, 3000 } }, { "mods", "ctrl" } });
    Check(!atViewport.isError && viewportPresses == 1 && same(pressAt, ImVec2(1200, 3000)) && viewportCtrl &&
        same(releaseAt, ImVec2(1200, 3000)) && pressedA + pressedCovered + coverPressed == labelPresses,
        "a click at a point of the viewport presses there, Ctrl held, no button: " + atViewport.text.substr(0, 200));
    const editormcp::ToolResult atWindow = drive({ { "action", "click" }, { "at", { 300, 15 } } });
    Check(atWindow.isError && viewportPresses == 1 && atWindow.text.find("UiDriverRegression") != std::string::npos,
        "a click at a point a window covers is refused, nothing pressed: " + atWindow.text.substr(0, 200));
    const editormcp::ToolResult dragged = drive({ { "action", "drag" }, { "from", { 1000, 3000 } }, { "to", { 1300, 3150 } },
        { "steps", 6 } });
    bool road = heldPath.size() >= 7;
    for (std::size_t i = 1; road && i < heldPath.size(); ++i)
    {
        road = heldPath[i].x >= heldPath[i - 1].x && heldPath[i].y >= heldPath[i - 1].y;
    }
    Check(!dragged.isError && viewportPresses == 2 && same(pressAt, ImVec2(1000, 3000)) && road &&
        same(heldPath.back(), ImVec2(1300, 3150)) && same(releaseAt, ImVec2(1300, 3150)),
        "a drag presses at `from`, the button held " + std::to_string(heldPath.size()) +
        " frames along the line, let go at `to`: " + dragged.text.substr(0, 200));
    const editormcp::ToolResult dragFromWindow = drive({ { "action", "drag" }, { "from", { 300, 15 } }, { "to", { 1300, 3150 } } });
    Check(dragFromWindow.isError && viewportPresses == 2, "a drag from a point a window covers is refused: " +
        dragFromWindow.text.substr(0, 200));
    const json listsA = json::parse(drive({ { "action", "drawlists" } }).text);
    const json listsB = json::parse(drive({ { "action", "drawlists" } }).text);
    backgroundShape.x += 1.0f;
    const json listsMoved = json::parse(drive({ { "action", "drawlists" } }).text);
    Check(listsA["background"].value("vertices", 0) >= 4 &&
        listsA["background"].value("checksum", std::string()) == listsB["background"].value("checksum", std::string("-")) &&
        listsA["background"].value("checksum", std::string()) != listsMoved["background"].value("checksum", std::string()),
        "drawlists: the background list's shape counted, the same drawing the same sum, a pixel's move another: " +
        listsA.dump() + " / " + listsMoved.dump());
    // `viewport`: the largest rectangle no window covers stays out of the regression's window and holds the point the
    // click above pressed; a point names the window under it ("" = the view). The control: the window grown down the
    // display, `free` moves beside it.
    const auto viewportOf = [&]
    {
        return json::parse(drive({ { "action", "viewport" },
            { "points", json::array({ json::array({ 300, 15 }), json::array({ 1200, 3000 }) }) } }).text);
    };
    const auto freeClear = [](const json& answer, ImVec2 windowMax, ImVec2 inside)
    {
        const json& r = answer["free"];
        if (!r.is_array() || r.size() != 4)
        {
            return false;
        }
        const float x0 = r[0].get<float>(), y0 = r[1].get<float>(), x1 = r[2].get<float>(), y1 = r[3].get<float>();
        return (x0 >= windowMax.x || y0 >= windowMax.y) && inside.x >= x0 && inside.x < x1 && inside.y >= y0 && inside.y < y1;
    };
    const json viewA = viewportOf();
    const bool pointsNamed = viewA.contains("points") && viewA["points"].size() == 2 &&
        viewA["points"][0].value("window", std::string()).find("UiDriverRegression") != std::string::npos &&
        viewA["points"][1].value("window", std::string("-")).empty();
    regressionWindowSize = ImVec2(600.0f, 4000.0f);
    frame();
    const json viewTall = viewportOf();
    regressionWindowSize = ImVec2(600.0f, 400.0f);
    frame();
    Check(pointsNamed && freeClear(viewA, ImVec2(600, 400), ImVec2(1200, 3000)) &&
        freeClear(viewTall, ImVec2(600, 4000), ImVec2(1200, 3000)) && viewA["free"] != viewTall["free"],
        "viewport: the free rectangle keeps out of the window and follows it, a point names its window: " + viewA.dump() +
        " / " + viewTall["free"].dump());
    std::puts("PASS: R21.3 MCP ui drives ImGui: click by label, a covered button refused and not pressed, context menu, chord, "
              "typing, a row scrolled into view, a nested tree node on its label, a hover held half a second, a combo by "
              "its label, a Ctrl+click into a slider's text input; R25.g: a click at a point of the viewport (with Ctrl), "
              "refused over a window, a drag along a line, drawlists' checksum follows the shape, viewport's free "
              "rectangle follows the windows");
}

void TestOutlinerGroupToggle(EditorContext& ctx)
{
    auto& doc = ctx.document;
    doc.Find({1})->properties["group"] = "Lamps";
    doc.Find({2})->properties["group"] = "Lamps";
    doc.Environment()[0].properties["group"] = "Lamps"; // point light 6
    doc.Find({2})->enabled = false;
    doc.SetDirty(true);
    const std::vector<EditorObjectId> selectedBefore = ctx.selection.Ordered();
    const auto selectionUntouched = [&]
    {
        const auto& now = ctx.selection.Ordered();
        return now.size() == selectedBefore.size() &&
            std::equal(now.begin(), now.end(), selectedBefore.begin(),
                [](EditorObjectId a, EditorObjectId b) { return a.value == b.value; });
    };

    SceneOutlinerPanel panel;
    EditorCommandStack history;
    AssetRegistry registry;
    EditorExtensionRegistry extensions;
    const std::unordered_map<std::uint64_t, std::vector<std::string>> noErrors;
    bool open = true;
    OutlinerAction raised;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        OutlinerAction action = panel.Draw(doc, ctx.selection, noErrors, &open);
        if (action.type != OutlinerAction::Type::None && raised.type == OutlinerAction::Type::None)
        {
            raised = std::move(action);
        }
        ImGui::Render();
    };
    frame(); frame();

    // The box's id, built the way ImGui builds it: the table's id in the window, the group's name, the box.
    ImGuiWindow* window = ImGui::FindWindowByName("Scene Outliner");
    Check(window != nullptr, "outliner window drawn");
    const ImGuiID tableId = ImHashStr("##outliner", 0, window->ID);
    ImGuiTable* table = ImGui::TableFindByID(tableId);
    Check(table != nullptr && table->Columns.size() == 4, "outliner table found");
    const ImGuiID boxId = ImHashStr("##groupEnabled", 0, ImHashStr("Lamps", 0, tableId));
    const float x = (table->Columns[3].MinX + table->Columns[3].MaxX) * 0.5f;
    auto& io = ImGui::GetIO();
    // THIS frame's hovered id: ImGui::GetHoveredID() falls back to the previous frame's when nothing is hovered now,
    // which "found" the box over the column header and clicked the header.
    const auto findBox = [&]
    {
        for (float y = table->OuterRect.Min.y; y < table->OuterRect.Min.y + 160.0f; y += 2.0f)
        {
            io.AddMousePosEvent(x, y);
            frame();
            if (ImGui::GetCurrentContext()->HoveredId == boxId) { return y; }
        }
        return -1.0f;
    };
    const auto click = [&]
    {
        raised = OutlinerAction{};
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        frame();
    };
    const auto runRaised = [&]
    {
        nlohmann::json params;
        params["enabled"] = raised.enabledValue;
        std::string status;
        return RunEditorAction(EditorActionContext{ ctx, registry, extensions }, history,
            MakeActionIntent("setEnabled", params), raised.targets, status);
    };
    const auto lightOn = [&] { return doc.Environment()[0].properties.value("enabled", true); };

    Check(findBox() >= 0.0f, "the Lamps row has an On box under the mouse");
    click();
    Check(raised.type == OutlinerAction::Type::SetGroupEnabled, "a click on the box raises SetGroupEnabled");
    Check(raised.enabledValue, "a mixed category turns ON");
    Check(raised.targets.size() == 3, "the action carries every row of the category");
    Check(runRaised(), "setEnabled over the category runs");
    Check(doc.Find({1})->enabled && doc.Find({2})->enabled && lightOn(), "all rows on");
    Check(history.HistorySize() == 1, "one undo entry for the category");
    Check(selectionUntouched(), "the category box leaves the selection alone");

    frame(); frame(); // the panel re-reads the document (content version)
    Check(findBox() >= 0.0f, "the box is still there");
    click();
    Check(raised.type == OutlinerAction::Type::SetGroupEnabled && !raised.enabledValue, "an all-on category turns OFF");
    Check(runRaised(), "setEnabled off over the category runs");
    Check(!doc.Find({1})->enabled && !doc.Find({2})->enabled && !lightOn(), "all rows off");
    Check(history.HistorySize() == 2, "again one undo entry");
    history.Undo(ctx);
    Check(doc.Find({1})->enabled && doc.Find({2})->enabled && lightOn(), "undo restores the whole category");
    Check(selectionUntouched(), "selection still untouched");
    std::puts("PASS: ImGui click -> outliner category box -> every row of the group, one undo, selection untouched");
}

// Architecture plan R9.6c: the Inspector reads the document it draws, in the frame -- a level edited by hand (or merged
// in git) can hold any field of another type, and a throw there is std::terminate with the unsaved level in it. Every
// environment object and one object of each kind (by type and mesh) of the levels in data/levels is drawn with each of
// its fields down to depth 2, one at a time, holding values of other types; every collapsing section open.
void CollectInspectorFields(const Json& value, const Json::json_pointer& at, int depth, std::vector<Json::json_pointer>& out)
{
    if (depth > 2) { return; }
    if (value.is_object())
    {
        for (auto it = value.begin(); it != value.end(); ++it)
        {
            out.push_back(at / it.key());
            CollectInspectorFields(it.value(), at / it.key(), depth + 1, out);
        }
    }
    else if (value.is_array() && depth > 0)
    {
        for (std::size_t i = 0; i < value.size() && i < 4; ++i)
        {
            out.push_back(at / i);
            CollectInspectorFields(value[i], at / i, depth + 1, out);
        }
    }
}

void TestTheInspectorDrawsFieldsOfAnotherType(Renderer& renderer, Scene& scene, LevelManager& levels)
{
    const Json wrong[] = { Json("x"), Json(true), Json::array({ 1, "y" }), Json() };
    const char* sections[] = { "Camera Exposure", "Color Pipeline", "Ambient Occlusion (GTAO)", "Exponential Height Fog",
        "Bloom", "Refraction and volume", "Subsurface scattering", "Wind shading", "Foam", "Caustics", "Absorption gradient" };
    InspectorPanel panel;
    EditorCommandStack history;
    AssetRegistry registry;
    EditorExtensionRegistry extensions;
    bool open = true;
    ImGui::GetIO().ConfigErrorRecoveryEnableAssert = false; // a throw below is recovered from and reported, not asserted
    int draws = 0;
    int targets = 0;
    int environment = 0;
    std::string thrown;
    std::set<std::string> seen;
    for (const auto& entry : std::filesystem::directory_iterator("data/levels"))
    {
        if (entry.path().extension() != ".json" || !thrown.empty()) { continue; }
        EditorSceneDocument doc;
        if (!doc.LoadFromLevelFile(entry.path().string())) { continue; }
        EditorSelection selection;
        EditorContext ctx{ renderer, scene, levels, doc, selection };
        std::vector<EditorObjectId> ids;
        for (const EditorObject& env : doc.Environment())
        {
            // The ocean's panel draws the live simulation (Systems::GetOceanSimulation, which this tool does not make:
            // an assert), not the document's fields.
            if (env.type == "ocean") { continue; }
            // One per type AND set of fields: the levels write different keys into the same kind of object.
            std::vector<Json::json_pointer> fields;
            CollectInspectorFields(env.properties, Json::json_pointer(), 0, fields);
            std::string signature = "env|" + env.type;
            for (const Json::json_pointer& field : fields) { signature += "|" + field.to_string(); }
            if (seen.insert(signature).second) { ids.push_back(env.id); }
        }
        for (const EditorObject& object : doc.Objects())
        {
            const Json& p = object.properties;
            const std::string identity = object.type + "|" +
                (p.contains("mesh") && p["mesh"].is_string() ? p["mesh"].get<std::string>()
                 : p.contains("model") && p["model"].is_string() ? p["model"].get<std::string>() : std::string());
            if (seen.insert(identity).second) { ids.push_back(object.id); }
        }
        for (const EditorObjectId id : ids)
        {
            EditorObject* target = doc.Find(id); // objects only: an environment object is in its own list
            for (EditorObject& env : doc.Environment())
            {
                if (!target && env.id.value == id.value) { target = &env; }
            }
            if (!target || !thrown.empty()) { continue; }
            ++targets;
            environment += doc.Find(id) ? 0 : 1;
            const Json original = target->properties;
            std::vector<Json::json_pointer> fields;
            CollectInspectorFields(original, Json::json_pointer(), 0, fields);
            selection.Replace(id);
            for (const Json::json_pointer& field : fields)
            {
                for (const Json& value : wrong)
                {
                    if (!thrown.empty()) { break; }
                    target->properties = original;
                    target->properties[field] = value;
                    for (int frame = 0; frame < 2 && thrown.empty(); ++frame)
                    {
                        ImGui::NewFrame();
                        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
                        ImGui::SetNextWindowSize(ImVec2(1300, 6000), ImGuiCond_Always);
                        ImGui::Begin("Inspector");
                        for (const char* section : sections) { ImGui::GetStateStorage()->SetInt(ImGui::GetID(section), 1); }
                        ImGui::End();
                        ImGuiErrorRecoveryState state;
                        ImGui::ErrorRecoveryStoreState(&state);
                        try
                        {
                            panel.Draw(ctx, history, registry, extensions, &open);
                            ++draws;
                        }
                        catch (const std::exception& e)
                        {
                            ImGui::ErrorRecoveryTryToRecoverState(&state);
                            thrown = entry.path().stem().string() + " " + target->type + " '" + target->name + "' " +
                                     field.to_string() + " = " + value.dump() + ": " + e.what();
                        }
                        ImGui::Render();
                    }
                }
            }
            target->properties = original;
        }
    }
    std::printf("  R9.6c: the Inspector drew %d objects (%d environment) %d times with a field of another type\n", targets,
                environment, draws);
    Check(thrown.empty(), ("the Inspector draws a field of another type without throwing -- " + thrown).c_str());
    Check(targets >= 100 && environment >= 20 && draws >= 4000, "the levels' objects and environment objects were drawn");
}

// Gameplay plan J3: the Inspector's Job section, driven as a person drives it (MCP `ui`). It draws a job's kind and the
// keys of that kind; an edit goes the road setJob takes -- one undo entry each -- and a kind changed takes the keys the
// new kind does not; a key of another type in the level draws without a throw.
void TestTheJobSection(Renderer& renderer, Scene& scene, LevelManager& levels)
{
    using nlohmann::json;
    mcpui::Install();
    EditorSceneDocument doc;
    doc.SetLevelPath("data/levels/job_section.json");
    EditorObject markA = MakeObject(1, "staticMesh", { { "raceGate", 1 } });
    EditorObject markB = MakeObject(2, "staticMesh", { { "raceGate", 1 } });
    markB.transform.position = Math::float3(20.0f, 0.0f, 0.0f);
    doc.Add(markA);
    doc.Add(markB);
    doc.Add(MakeObject(3, "staticMesh", { { "mesh", "models/police_boat/police_boat.mesh.json" }, { "raceBot", true } }));
    EditorObject job = MakeObject(10, "job", { { "kind", "race" }, { "reward", 100 }, { "requires", json::array({ "Ghost" }) } });
    job.name = "Race 1";
    doc.Add(job);
    for (const auto& [id, name] : { std::pair{ 20, "Wreck" }, std::pair{ 21, "Pier" } }) // a salvage's, below
    {
        EditorObject zone = MakeObject(id, "zone", { { "shape", "circle" }, { "radius", 20.0f } });
        zone.name = name;
        doc.Add(zone);
    }
    EditorSelection selection;
    selection.Replace({ 10 });
    EditorContext ctx{ renderer, scene, levels, doc, selection };
    InspectorPanel panel;
    EditorCommandStack history;
    AssetRegistry registry;
    EditorExtensionRegistry extensions;
    EditorExtensionRegistry::RegisterBuiltins(extensions);
    bool open = true;
    std::string thrown;
    const auto frame = [&]
    {
        mcpui::BeforeNewFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(900, 2000), ImGuiCond_Always);
        ImGuiErrorRecoveryState state;
        ImGui::ErrorRecoveryStoreState(&state);
        try
        {
            panel.Draw(ctx, history, registry, extensions, &open);
        }
        catch (const std::exception& e)
        {
            ImGui::ErrorRecoveryTryToRecoverState(&state);
            if (thrown.empty()) { thrown = e.what(); }
        }
        mcpui::BeforeRender();
        ImGui::Render();
    };
    const auto drive = [&](const json& arguments)
    {
        std::future<editormcp::ToolResult> answer = mcpui::Submit(arguments);
        for (int i = 0; i < 300 && answer.wait_for(std::chrono::seconds(0)) != std::future_status::ready; ++i) { frame(); }
        Check(answer.wait_for(std::chrono::seconds(0)) == std::future_status::ready, "a ui call finishes within 300 frames");
        frame();
        return answer.get();
    };
    const auto property = [&](const char* key) { return doc.Find({ 10 })->properties.value(key, json()); };
    frame();
    frame();

    // `items` lists no combo (Kind, Requires, Course, Add par for): ImGui reports one without its label. They are clicked below.
    const editormcp::ToolResult race = drive({ { "action", "items" }, { "window", "Inspector" } });
    for (const char* label : { "Title", "Reward", "Any time", "Laps", "Add a rival", "Where the camera looks" })
    {
        Check(!race.isError && race.text.find(label) != std::string::npos, std::string("a race job's section shows ") + label + ": " + race.text.substr(0, 400));
    }
    Check(race.text.find("Medals") == std::string::npos, "and none of a time trial's keys");

    const editormcp::ToolResult reward = drive({ { "action", "click" }, { "label", "Reward" }, { "mods", "ctrl" } });
    drive({ { "action", "type" }, { "text", "250" } });
    drive({ { "action", "key" }, { "keys", "enter" } });
    Check(!reward.isError && property("reward") == 250 && history.HistorySize() == 1,
          "a reward typed in is the job's, one undo entry: " + property("reward").dump() + " " + reward.text.substr(0, 160));
    const editormcp::ToolResult rival = drive({ { "action", "click" }, { "label", "Add a rival" } });
    Check(!rival.isError && property("rivals") == json::parse(R"([{"level":"medium"}])") && history.HistorySize() == 2,
          "Add a rival adds the fleet's next at medium: " + property("rivals").dump());

    const editormcp::ToolResult kind = drive({ { "action", "click" }, { "label", "Kind" } });
    Check(!kind.isError && json::parse(kind.text)["popupItems"].dump().find("time trial") != std::string::npos,
          "the Kind list offers the kinds this build plays: " + kind.text.substr(0, 300));
    const editormcp::ToolResult trial = drive({ { "action", "click" }, { "label", "time trial" }, { "window", "popup" } });
    Check(!trial.isError && property("kind") == "timeTrial" && property("rivals").is_null() && property("reward") == 250 && history.HistorySize() == 3,
          "a race made a time trial loses its rivals and keeps the rest, one entry: " + doc.Find({ 10 })->properties.dump());
    const editormcp::ToolResult timeTrial = drive({ { "action", "items" }, { "window", "Inspector" } });
    // Medals is a DragFloat3: three unlabelled drags, no item by its label; its row is proved by the par row's combo below.
    Check(timeTrial.text.find("Add a rival") == std::string::npos && timeTrial.text.find("Laps") != std::string::npos,
          "and the section shows a time trial's keys now: " + timeTrial.text.substr(0, 400));
    const editormcp::ToolResult addPar = drive({ { "action", "click" }, { "label", "Add par for" } });
    drive({ { "action", "click" }, { "label", "police_boat" }, { "window", "popup" } });
    Check(!addPar.isError && property("par") == json{ { "police_boat", 120.0f } }, "Add par for offers the fleet's boats: " + property("par").dump());
    history.Undo(ctx);
    history.Undo(ctx);
    Check(property("kind") == "race" && property("rivals") == json::parse(R"([{"level":"medium"}])") && property("par").is_null(),
          "undo puts the race back as it was, its rival too");

    // J7: a salvage -- the zone its boxes lie in, the one they go to (the level's zones in a list each), how many.
    const std::size_t before = history.AppliedCount();
    const auto choose = [&](const char* combo, const char* item)
    {
        const editormcp::ToolResult opened = drive({ { "action", "click" }, { "label", combo } });
        const editormcp::ToolResult chosen = drive({ { "action", "click" }, { "label", item }, { "window", "popup" } });
        return (opened.isError ? opened.text : std::string()) + (chosen.isError ? chosen.text : std::string());
    };
    std::string refused = choose("Kind", "salvage");
    refused += choose("Boxes' zone", "Wreck");
    refused += choose("To zone", "Pier");
    drive({ { "action", "click" }, { "label", "Boxes" }, { "mods", "ctrl" } });
    drive({ { "action", "type" }, { "text", "5" } });
    drive({ { "action", "key" }, { "keys", "enter" } });
    Check(refused.empty() && property("kind") == "salvage" && property("at") == "Wreck" && property("to") == "Pier" && property("cargo") == 5 && history.AppliedCount() == before + 4,
          "a salvage's zones and boxes are picked, an entry each: " + doc.Find({ 10 })->properties.dump() + " " + refused.substr(0, 300));
    refused = choose("Kind", "delivery");
    refused += choose("From zone", "Wreck");
    Check(refused.empty() && property("at").is_null() && property("from") == "Wreck" && property("to") == "Pier" && property("cargo") == 5,
          "made a delivery: its boxes' zone goes, the rest stay, From zone is there: " + doc.Find({ 10 })->properties.dump() + " " + refused.substr(0, 300));
    while (history.AppliedCount() > before) { history.Undo(ctx); }
    Check(property("kind") == "race" && property("at").is_null() && property("from").is_null() && property("cargo").is_null(), "undone: the race again");

    // A key of another type, as a person or a tool might write it: drawn, never thrown.
    const json original = doc.Find({ 10 })->properties;
    const json wrong[] = { json("x"), json(true), json::array({ 1, "y" }), json::object({ { "a", "b" } }), json(5) };
    int draws = 0;
    for (const char* kindName : { "race", "timeTrial", "delivery", "salvage" })
    {
        for (const game::JobKey& key : game::JobKeys())
        {
            for (const json& value : wrong)
            {
                doc.Find({ 10 })->properties = original;
                doc.Find({ 10 })->properties["kind"] = kindName;
                doc.Find({ 10 })->properties[key.key] = value;
                frame();
                ++draws;
            }
        }
    }
    doc.Find({ 10 })->properties = original;
    frame();
    Check(thrown.empty() && draws >= 200, "the section draws every key of another type in every kind without a throw (" + std::to_string(draws) + "): " + thrown);
    std::puts("PASS: the Job section draws its kind's keys and edits them, one entry each");
}

// The "Water Type" knob (ocean/OceanWaterType.h) is tools/water_color.py in C++. Its colours are the tool's
// (`python tools/water_color.py --keys 0.1`, `--keys 1`: six decimals, the gradient's keys at 0, 0.2, 0.666 and 1
// over 10 m), the compiled water is Chl 1's, a colour changed by hand is no longer the type's ("custom" on the knob),
// and a level file keeps the knob's position while its colours stay the file's.
void TestAWaterTypeIsTheToolsColours()
{
    struct Tool { float chlorophyll; float body[3]; float crest[3]; float key1[3]; float key2[3]; };
    const Tool kTool[] = {
        { 0.1f, { 0.0f, 0.004395f, 0.024535f }, { 0.302974f, 0.794449f, 0.925494f },
          { 0.0f, 0.385663f, 0.696974f }, { 0.296791f, 0.791403f, 0.924225f } },
        { 1.0f, { 0.000546f, 0.00635f, 0.011062f }, { 0.295776f, 0.727109f, 0.740688f },
          { 0.0f, 0.267635f, 0.290356f }, { 0.289819f, 0.723276f, 0.737048f } } };
    const float black[3] = { 0.0f, 0.0f, 0.0f };
    const float white[3] = { 1.0f, 1.0f, 1.0f };
    const auto same = [](const Math::float4& colour, const float* tool)
    {
        return std::abs(colour.x - tool[0]) < 1.5e-6f && std::abs(colour.y - tool[1]) < 1.5e-6f
            && std::abs(colour.z - tool[2]) < 1.5e-6f;
    };
    for (const Tool& tool : kTool)
    {
        OceanRenderConfig render;
        render.absorptionColors = { Math::float4(1.0f, 1.0f, 1.0f, 0.0f), Math::float4(1.0f, 1.0f, 1.0f, 0.2f),
                                    Math::float4(1.0f, 1.0f, 1.0f, 0.666f), Math::float4(0.0f, 0.0f, 0.0f, 1.0f) };
        render.absorptionDepthScale = 10.0f;
        render.diffuseColor = Math::float4(0.5f, 0.5f, 0.5f, 1.0f);
        ocean::ApplyWaterType(render, tool.chlorophyll);
        const std::string at = "water type Chl " + std::to_string(tool.chlorophyll) + ": ";
        Check(render.waterChlorophyll == tool.chlorophyll, at + "the config names it");
        Check(same(render.deepScatterColor, tool.body), at + "the body is the tool's pi x Rrs");
        Check(same(render.sssColor, tool.crest), at + "the crest is the tool's 4 m of water");
        Check(same(render.absorptionColors[0], black) && same(render.absorptionColors[1], tool.key1)
                && same(render.absorptionColors[2], tool.key2) && same(render.absorptionColors[3], white),
            at + "the gradient's keys are the tool's");
        Check(same(render.diffuseColor, black), at + "the diffuse share is 0");
        Check(render.absorptionColors[2].w == 0.666f && render.deepScatterColor.w == 1.0f,
            at + "a key keeps its position, a colour its w");
        Check(ocean::MatchesWaterType(render), at + "the colours it set are its own");
    }

    const OceanRenderConfig compiled;
    Check(compiled.waterChlorophyll == 1.0f && ocean::MatchesWaterType(compiled), "the compiled water is water type Chl 1");
    OceanRenderConfig edited = compiled;
    edited.sssColor.y *= 1.01f;
    Check(!ocean::MatchesWaterType(edited), "a colour changed by hand is not the water type's");
    OceanRenderConfig renamed = compiled;
    renamed.waterChlorophyll = 0.3f;
    Check(!ocean::MatchesWaterType(renamed), "Chl 1's colours are not Chl 0.3's");

    OceanRenderConfig typed;
    ocean::ApplyWaterType(typed, 0.3f);
    OceanRenderConfig read;
    OceanRenderConfigJson::ApplyOverrides(OceanRenderConfigJson::ToJson(typed), read);
    Check(read.waterChlorophyll == 0.3f && ocean::MatchesWaterType(read), "a saved water type reads back as itself");
    OceanRenderConfig keyOnly;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "waterChlorophyll", 0.3 } }, keyOnly);
    Check(keyOnly.waterChlorophyll == 0.3f && keyOnly.deepScatterColor.z == compiled.deepScatterColor.z
            && !ocean::MatchesWaterType(keyOnly),
        "a file's waterChlorophyll alone moves the knob, not the colours");
    OceanRenderConfig beyond;
    ocean::ApplyWaterType(beyond, 1000.0f);
    Check(beyond.waterChlorophyll == ocean::kWaterChlorophyllMax && ocean::MatchesWaterType(beyond),
        "a chlorophyll past the span is the span's end");
}

// The body's brightness is an art knob of its own (OceanRenderConfig::bodyBrightness): the water shows the type's colour
// times it, the "Water Type" knob moved after it leaves it alone and is not "custom" for it, a level without the key
// takes 1, a saved one reads back, a file's value past the span is the span's end.
void TestTheWaterTypeKeepsTheBodysBrightness()
{
    OceanRenderConfig render;
    Check(render.bodyBrightness == 1.0f && ocean::BodyColour(render).y == render.deepScatterColor.y,
        "the compiled body is the water type's own colour");
    render.bodyBrightness = 2.0f;
    ocean::ApplyWaterType(render, 0.3f);
    const Math::float4 shown = ocean::BodyColour(render);
    Check(render.bodyBrightness == 2.0f, "the Water Type knob leaves the body's brightness alone");
    Check(ocean::MatchesWaterType(render), "a brighter body is still its water type's, not custom");
    Check(shown.x == 2.0f * render.deepScatterColor.x && shown.y == 2.0f * render.deepScatterColor.y
            && shown.z == 2.0f * render.deepScatterColor.z && shown.w == render.deepScatterColor.w,
        "the water shows the type's colour times the brightness");
    OceanRenderConfig read;
    OceanRenderConfigJson::ApplyOverrides(OceanRenderConfigJson::ToJson(render), read);
    Check(read.bodyBrightness == 2.0f && ocean::MatchesWaterType(read), "a saved brightness reads back beside its water type");
    OceanRenderConfig untouched;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "waterChlorophyll", 1.0 } }, untouched);
    Check(untouched.bodyBrightness == 1.0f, "a level without bodyBrightness takes 1");
    OceanRenderConfig beyond;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "bodyBrightness", 99.0 } }, beyond);
    OceanRenderConfig below;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "bodyBrightness", -1.0 } }, below);
    Check(beyond.bodyBrightness == ocean::kBodyBrightnessMax && below.bodyBrightness == 0.0f,
        "a brightness past the span is the span's end");
}

// The shading normal's slope scale is the level's (OceanRenderConfig::normalScale; a constant 1.5 in the shader until
// 2026-12-10): the default is 1, the cascades' own slopes, and a level without the key takes it; a saved one reads
// back, a file's value past the span is the span's end.
void TestTheNormalScaleIsTheLevels()
{
    const OceanRenderConfig compiled;
    Check(compiled.normalScale == 1.0f, "the compiled normal scale is 1, the cascades' own slopes");
    OceanRenderConfig untouched;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "waterChlorophyll", 1.0 } }, untouched);
    Check(untouched.normalScale == 1.0f, "a level without normalScale takes the default");
    OceanRenderConfig gentle;
    gentle.normalScale = 0.75f;
    OceanRenderConfig read;
    OceanRenderConfigJson::ApplyOverrides(OceanRenderConfigJson::ToJson(gentle), read);
    Check(read.normalScale == 0.75f, "a saved normal scale reads back");
    OceanRenderConfig beyond;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "normalScale", 9.0 } }, beyond);
    OceanRenderConfig below;
    OceanRenderConfigJson::ApplyOverrides(Json{ { "normalScale", 0.0 } }, below);
    Check(beyond.normalScale == 2.5f && below.normalScale == 0.25f,
        "a normal scale past the span is the span's end");
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // A Debug assert or abort() is a line on stderr and exit 3, never the CRT's "Debug Error!" window (intent_regression
    // put one on the owner's screen, 2026-11-27).
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    std::puts("Inspector regression: component deltas");
    try
    {
        TestComponents();
        TestAWaterTypeIsTheToolsColours();
        TestTheWaterTypeKeepsTheBodysBrightness();
        TestTheNormalScaleIsTheLevels();
        TestPanelRegistryIsTheList(); // R10.1
        std::puts("Inspector regression: construct CPU context");
        auto renderer = std::make_unique<Renderer>();
        auto scene = std::make_unique<Scene>();
        LevelManager levels;
        EditorSceneDocument doc;
        EditorSelection selection;
        EditorContext ctx{ *renderer, *scene, levels, doc, selection };
        std::puts("Inspector regression: live multi-edit");
        TestMultiEdit(ctx);

        EditorSceneDocument postDocument;
        Check(postDocument.LoadFromLevelFile("data/levels/wind_test.json"), "load benchmark document");
        const EditorObject* post = nullptr;
        for (const auto& env : postDocument.Environment()) { if (env.type == "postProcess") { post = &env; break; } }
        Check(post != nullptr, "Post Process entity found");
        selection.Replace(post->id);
        EditorContext postCtx{ *renderer, *scene, levels, postDocument, selection };
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.DisplaySize = ImVec2(1600, 6400);
        io.DeltaTime = 1.0f / 60.0f;
        unsigned char* pixels;
        int width, height;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        TestAThrowingPanelIsClosed(ctx); // R10.2
        TestMouseGesture(ctx);
        TestOutlinerGroupToggle(ctx);
        TestCollisionTab();
        TestMcpUiDrivesImGui(); // R21.3
        TestTheInspectorDrawsFieldsOfAnotherType(*renderer, *scene, levels); // R9.6c
        TestTheJobSection(*renderer, *scene, levels); // gameplay plan J3
        selection.Replace(post->id);
#if INSPECTOR_BASELINE
        std::printf("Post Process BEFORE: %.3f ms/draw (Debug, 5 expanded categories)\n",
            BenchmarkPostProcess<InspectorPanelBaseline>(postCtx));
#endif
        const auto version = postDocument.ContentVersion();
        const auto properties = post->properties;
        std::printf("Post Process AFTER:  %.3f ms/draw (Debug, 5 expanded categories)\n",
            BenchmarkPostProcess<InspectorPanel>(postCtx));
        Check(postDocument.ContentVersion() == version && post->properties == properties,
            "idle Post Process document unchanged");
        EditorSceneDocument emptyDocument;
        emptyDocument.Environment().push_back(MakeObject(99, "postProcess", Json::object()));
        selection.Replace({99});
        EditorContext emptyCtx{ *renderer, *scene, levels, emptyDocument, selection };
        BenchmarkPostProcess<InspectorPanel>(emptyCtx);
        Check(emptyDocument.Environment()[0].properties.empty() && !emptyDocument.IsDirty(),
            "viewing missing Post Process groups must not author defaults");
        ImGui::DestroyContext();
        std::puts("PASS: actual Post Process draw, no GPU or editor state writes");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
