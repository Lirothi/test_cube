#include "editor/ui/MeshEditorPanel.h"
#if WITH_EDITOR

#include "editor/assets/AssetRegistry.h"

#include "app/scene/Scene.h"
#include "editor/EditorContext.h"
#include "rendering/core/PhotographicSettings.h"
#include "rhi/DeferredRelease.h" // R16.10: the preview sky's old cubes
#include "rendering/core/UploadBatch.h"
#include "rendering/lighting/DirectionalLight.h"
#include "rendering/lighting/Skybox.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <system_error>

// R21.3: the Mesh Editor preview's sky and light -- which sky it shows, the light built from it or from the
// level, the sky's controls (from MeshEditorPanel.cpp, bodies verbatim).

namespace fs = std::filesystem;

const TextureCube* MeshEditorPanel::ResolvePreviewSky(EditorContext& ctx, float& outExposure)
{
    const float intensity = std::max(0.0f, previewLight_.skyIntensity);
    outExposure = intensity;
    if (previewLight_.sky == "none")
    {
        return nullptr;
    }
    if (previewLight_.sky.empty())
    {
        const Skybox* skybox = ctx.scene.GetSkybox();
        // The authored trim, not GetExposure(): the preview has no tonemapper, and the physical
        // calibration folded into GetExposure() saturates the whole image to white. Skybox.h.
        outExposure = (skybox ? skybox->GetIntensity() : 1.0f) * intensity;
        return skybox ? skybox->GetTex() : nullptr;
    }
    if (previewSkyCubePath_ != previewLight_.sky)
    {
        // A different cube. The old one may still be read by a frame in flight: it goes to render::deferred (R16.10),
        // not under a GPU idle, and the new one uploads without one (Submit: the batch's list goes before the preview's
        // own, on the same queue, and the service keeps the batch until its frame is done).
        render::deferred::Retire([cube = std::shared_ptr<TextureCube>(std::move(previewSkyCube_)),
                                  spec = std::shared_ptr<TextureCube>(std::move(previewSkySpec_)),
                                  irradiance = std::shared_ptr<TextureCube>(std::move(previewSkyIrradiance_))]() mutable {
            cube.reset();
            spec.reset();
            irradiance.reset();
        }, 0, "mesh editor preview sky");
        previewSkyUpIlluminance_ = 0.0f;
        previewSkyError_.clear();
        previewSkyCubePath_ = previewLight_.sky;
        auto cube = std::make_unique<TextureCube>();
        UploadBatch batch;
        if (batch.Begin(&ctx.renderer) &&
            cube->CreateFromDDS(&ctx.renderer, batch.CommandList(),
                fs::path(previewLight_.sky).wstring(), batch.KeepAlive()))
        {
            // The derivatives, by name, as Skybox::Init finds the level's: both or neither, since a
            // prefiltered cube without its irradiance is a different lighting model, not a lesser one.
            fs::path stem(previewLight_.sky);
            stem.replace_extension();
            const std::wstring specPath = stem.wstring() + L"_spec.dds";
            const std::wstring diffusePath = stem.wstring() + L"_diffuse.dds";
            std::error_code ec;
            if (fs::exists(specPath, ec) && fs::exists(diffusePath, ec))
            {
                auto spec = std::make_unique<TextureCube>();
                auto irradiance = std::make_unique<TextureCube>();
                if (spec->CreateFromDDS(&ctx.renderer, batch.CommandList(), specPath,
                        batch.KeepAlive()) &&
                    irradiance->CreateFromDDS(&ctx.renderer, batch.CommandList(), diffusePath,
                        batch.KeepAlive()))
                {
                    previewSkySpec_ = std::move(spec);
                    previewSkyIrradiance_ = std::move(irradiance);
                    previewSkyUpIlluminance_ = Skybox::MeasureUpIlluminance(diffusePath);
                }
            }
            batch.Submit(&ctx.renderer);
            previewSkyCube_ = std::move(cube);
        }
        else
        {
            previewSkyError_ = "Could not load " + previewLight_.sky + " as a cubemap.";
        }
    }
    return previewSkyCube_ ? previewSkyCube_.get() : nullptr;
}

bool MeshEditorPanel::BuildPreviewLighting(EditorContext& ctx,
    EditorPreviewRenderer::PhysicalLighting& out)
{
    levelReadout_ = {};
    if (!previewLight_.levelLighting)
    {
        return false;
    }
    const Scene& scene = ctx.scene;
    const DirectionalLight& sun = scene.GetDirectionalLight();
    const Skybox* skybox = scene.GetSkybox();
    const float trim = std::max(0.0f, previewLight_.skyIntensity);

    // The sun, as FillLightingConstants hands it to lighting_cs. Only its direction is the
    // preview's own.
    out.sunIlluminance = sun.GetEffectiveColor();
    out.sunHalfApex = sun.GetSunHalfApexRadians();
    out.sunSoftRadius = sun.GetSoftSourceRadius();
    out.flatAmbient = sun.GetAmbient();
    out.lightExposure = sun.GetExposure();
    out.groundAlbedo = sun.GetGroundAlbedo();
    out.skyFill = sun.GetSkyFillIntensity();
    const auto addResource = [&out](ID3D12Resource* resource)
    {
        for (ID3D12Resource*& slot : out.resources)
        {
            if (slot == nullptr) { slot = resource; return; }
        }
    };
    const Texture2D* brdfLut = skybox ? skybox->GetBrdfLut() : nullptr;
    const bool hasLut = brdfLut && brdfLut->GetResource();

    bool calibrated = true;
    if (previewLight_.sky.empty() && skybox)
    {
        // The level's sky, whichever kind it is: the procedural environment's three cubes when the
        // sky atmosphere supplies them, else the file sky and its F7 siblings.
        out.sky = skybox->EnvironmentSrv();
        out.skyMips = skybox->HasEnvironment() ? 8u : std::max(skybox->GetTex()->GetMips(), 1u);
        if (skybox->HasIbl())
        {
            out.specular = skybox->SpecularSrv();
            out.specularMips = skybox->GetSpecMips();
            out.irradiance = skybox->IrradianceSrv();
        }
        out.skyIntensity = skybox->GetExposure() * trim;
        if (skybox->HasEnvironment())
        {
            for (ID3D12Resource* resource : skybox->EnvironmentResources()) { addResource(resource); }
            out.environmentRevision = skybox->EnvironmentRevision(); // its content moves behind the same resources
        }
        else
        {
            addResource(skybox->GetTex()->GetResource());
            addResource(skybox->GetSpecTex()->GetResource());
            addResource(skybox->GetIrradianceTex()->GetResource());
        }
    }
    else if (previewLight_.sky != "none" && previewSkyCube_)
    {
        // A picked cube, calibrated the way Skybox calibrates the level's: its measured horizontal
        // illuminance is scaled to the level sky's authored lux (a clear sky's 12,000 when the
        // level authored none). Without a `_diffuse.dds` there is nothing to measure, and the cube
        // goes in raw -- next to a sun of 10^5 lux that is black, which the panel then says.
        out.sky = previewSkyCube_->GetSRVCPU();
        out.skyMips = std::max(previewSkyCube_->GetMips(), 1u);
        addResource(previewSkyCube_->GetResource());
        if (previewSkySpec_ && previewSkyIrradiance_ && hasLut)
        {
            out.specular = previewSkySpec_->GetSRVCPU();
            out.specularMips = previewSkySpec_->GetMips();
            out.irradiance = previewSkyIrradiance_->GetSRVCPU();
            addResource(previewSkySpec_->GetResource());
            addResource(previewSkyIrradiance_->GetResource());
        }
        const float levelLux = skybox ? skybox->GetIlluminanceLux() : 0.0f;
        const float targetLux = levelLux > 0.0f ? levelLux : 12000.0f;
        calibrated = previewSkyUpIlluminance_ > 1.0e-8f;
        out.skyIntensity = (calibrated ? targetLux / previewSkyUpIlluminance_ : 1.0f) * trim;
    }
    if (out.specularMips > 0 && hasLut)
    {
        out.brdfLut = brdfLut->GetSRVCPU();
        addResource(brdfLut->GetResource());
    }

    // The camera is the preview's own (MeshEditorPreviewLight::autoExposure). Auto: what a meter reads off middle grey lying under this light
    // (EV100 = log2(0.18 E / pi) + 3, as TimeOfDay::NightEv100 and the meter's own log2(L) + 3): the sun on a level card by the PREVIEW's direction
    // and the sky's horizontal illuminance. The EV is rounded to 1/64 stop so a sky that is still moving does not re-render the preview every frame
    // for an invisible change. The colour pipeline below is the level's.
    const float sunLuminance = 0.2126f * out.sunIlluminance.x + 0.7152f * out.sunIlluminance.y + 0.0722f * out.sunIlluminance.z;
    float ev = previewLight_.manualEv100;
    if (previewLight_.autoExposure)
    {
        constexpr float kPi = 3.14159265358979f;
        float skyLux = 0.0f;
        if (previewLight_.sky.empty() && skybox)
        {
            // The procedural sky's distant light is the luminance of a sky of even brightness (a few frames old; before its first readback 0, and the sun alone meters).
            const float4& distant = g_fogDistantSkyLight;
            skyLux = skybox->HasEnvironment()
                ? kPi * (0.2126f * distant.x + 0.7152f * distant.y + 0.0722f * distant.z) * out.skyIntensity
                : skybox->GetIlluminanceLux() * trim;
        }
        else if (previewLight_.sky != "none" && previewSkyCube_)
        {
            const float levelLux = skybox ? skybox->GetIlluminanceLux() : 0.0f;
            skyLux = (levelLux > 0.0f ? levelLux : 12000.0f) * trim;
        }
        const float lux = sunLuminance * std::max(-previewLight_.direction.y, 0.0f) + skyLux * out.skyFill;
        constexpr float kMiddleGreyAlbedo = 0.18f;
        ev = std::log2(std::max(kMiddleGreyAlbedo * lux / kPi, 1.0e-4f)) + 3.0f - previewLight_.exposureCompensationEv;
    }
    ev = std::round(ev * 64.0f) / 64.0f;
    out.exposure = render::ExposureMultiplierFromEv100(ev);
    levelReadout_.ev100 = ev;
    const render::ColorPipelineSettings& color = scene.GetColorPipeline();
    out.toneCurve = static_cast<std::uint32_t>(color.toneCurve);
    out.gradeSaturation = color.gradeSaturation;
    out.gradeContrast = color.gradeContrast;
    out.gradeGamma = color.gradeGamma;
    out.gradeGain = color.gradeGain;
    out.gradeOffset = color.gradeOffset;
    out.agxSlope = color.agxSlope;
    out.agxPower = color.agxPower;
    out.agxSaturation = color.agxSaturation;
    out.filmSlope = color.filmSlope;
    out.filmToe = color.filmToe;
    out.filmShoulder = color.filmShoulder;
    out.filmBlackClip = color.filmBlackClip;
    out.filmWhiteClip = color.filmWhiteClip;

    levelReadout_.built = true;
    levelReadout_.sunLux = sunLuminance;
    levelReadout_.skyIbl = out.irradiance.ptr != 0;
    levelReadout_.skyScale = out.skyIntensity;
    levelReadout_.skyCalibrated = calibrated;
    return true;
}

void MeshEditorPanel::DrawPreviewSkyControls(AssetRegistry& registry)
{
    ImGui::SeparatorText("Preview Lighting");
    ImGui::Checkbox("Level lighting", &previewLight_.levelLighting);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Light the preview the way the open level lights the scene: its sun in "
            "lux, its sky's diffuse and specular (split-sum IBL), and its grade and tone curve. The "
            "light's direction and the exposure below stay the preview's own.\nOff: the preview's "
            "own studio light, with no camera.");
    }
    if (previewLight_.levelLighting && levelReadout_.built)
    {
        ImGui::Checkbox("Auto exposure", &previewLight_.autoExposure);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("On: exposed for the preview's own light -- a grey card lying under this sun and sky. "
                "The viewport does not come into it:\nit may stand in a closed room, 6 stops under the sun lighting this preview.\n"
                "Off: the EV100 you give it.");
        }
        if (previewLight_.autoExposure)
        {
            ImGui::DragFloat("Compensation (EV)", &previewLight_.exposureCompensationEv, 0.05f, -16.0f, 16.0f, "%+.2f");
            ImGui::TextDisabled("Camera: EV100 %.2f", levelReadout_.ev100);
        }
        else
        {
            ImGui::DragFloat("EV100", &previewLight_.manualEv100, 0.05f, -16.0f, 24.0f, "%.2f");
        }
        ImGui::TextDisabled("Sky fill: %s", levelReadout_.skyIbl
            ? "the sky's irradiance" : "the level's flat ambient (no irradiance cube)");
    }
    const auto labelFor = [](const std::string& sky) -> std::string
    {
        if (sky.empty())
        {
            return "Level sky";
        }
        if (sky == "none")
        {
            return "None (light + ambient only)";
        }
        return fs::path(sky).filename().string();
    };
    if (ImGui::BeginCombo("Sky", labelFor(previewLight_.sky).c_str()))
    {
        int id = 0;
        const auto option = [&](const std::string& value, const char* hint)
        {
            // By index: two cubes with the same file name in different folders would otherwise
            // be two widgets with one ImGui identity.
            ImGui::PushID(id++);
            const bool selected = previewLight_.sky == value;
            if (ImGui::Selectable(labelFor(value).c_str(), selected))
            {
                previewLight_.sky = value;
            }
            if (hint != nullptr && ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", hint);
            }
            if (selected)
            {
                ImGui::SetItemDefaultFocus();
            }
            ImGui::PopID();
        };
        option("", "The open level's own sky, at its own intensity.");
        option("none", "No sky: the directional light and the ambient fill only.");
        for (const EditorAssetRecord& record : registry.Assets())
        {
            if (record.texture.kind != EditorTextureKind::TextureCube)
            {
                continue;
            }
            // A sky's F7 derivatives are cubes too, but they are its lighting, not a sky: picking
            // one shows a blurred sky that no level would ever display. They come with their sky.
            const std::string stem = fs::path(record.path).stem().string();
            const auto endsWith = [&stem](const char* suffix)
            {
                const std::size_t n = std::strlen(suffix);
                return stem.size() > n && stem.compare(stem.size() - n, n, suffix) == 0;
            };
            if (endsWith("_spec") || endsWith("_diffuse"))
            {
                continue;
            }
            option(record.path, record.path.c_str());
        }
        ImGui::EndCombo();
    }
    ImGui::BeginDisabled(previewLight_.sky == "none");
    ImGui::DragFloat("Sky intensity", &previewLight_.skyIntensity, 0.01f, 0.0f, 16.0f, "%.2f",
        ImGuiSliderFlags_AlwaysClamp);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("Multiplies the sky in this preview only: the background and the "
            "reflections, and under Level lighting its diffuse fill too. On the level sky it "
            "rides on top of that sky's own intensity.");
    }
    if (!previewSkyError_.empty() && previewLight_.sky == previewSkyCubePath_)
    {
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.4f, 1.0f), "%s", previewSkyError_.c_str());
    }
    else if (previewLight_.levelLighting && levelReadout_.built && !levelReadout_.skyCalibrated)
    {
        // Said, not hidden: raw cube values next to a sun of 10^5 lux read as a black sky, which
        // looks like a bug in the preview rather than a cube with nothing to calibrate it by.
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f),
            "No _diffuse.dds beside this cube: its brightness is uncalibrated (x1).");
    }
}

#endif // WITH_EDITOR
