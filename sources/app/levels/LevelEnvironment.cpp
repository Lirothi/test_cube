#include "app/levels/LevelEnvironment.h"

#include "app/scene/BloomSettingsJson.h"
#include "app/scene/GtaoSettingsJson.h"
#include "app/scene/HeightFogSettingsJson.h"
#include "app/scene/LocalLightJson.h" // R22.c: the lights' keys
#include "app/scene/Scene.h"
#include "app/scene/SkyAtmosphereSettingsJson.h"
#include "app/scene/VolumetricCloudSettingsJson.h"
#include "rendering/core/PhotographicSettings.h"
#include "rendering/core/PhotographicSettingsJson.h"
#include "rendering/lighting/PointLight.h"
#include "rendering/lighting/SpotLight.h"

using nlohmann::json;

namespace levelenv
{
// R22.c: a light's keys are its table's (app/scene/LocalLightJson.h) -- the reads that were here, row by row.
void ReadSpotLight(const json& sl, SpotLightDesc& desc)
{
    LocalLightJson::SpotKeys().Read(sl, desc);
}

void ReadPointLight(const json& pl, PointLightDesc& desc)
{
    LocalLightJson::PointKeys().Read(pl, desc);
}

void ApplySkyAtmosphere(Scene& scene, const json* section)
{
    SkyAtmosphereSettings sky{};
    if (section) { SkyAtmosphereSettingsJson::ApplyOverrides(*section, sky); }
    scene.SetSkyAtmosphere(sky);
}

void ApplyVolumetricCloud(Scene& scene, const json* section)
{
    VolumetricCloudSettings clouds{};
    if (section) { VolumetricCloudSettingsJson::ApplyOverrides(*section, clouds); }
    scene.SetVolumetricCloud(clouds);
}

void ApplyGtao(Scene& scene, const json* section)
{
    GtaoSettings gtao{};
    if (section) { GtaoSettingsJson::ApplyOverrides(*section, gtao); }
    scene.SetGtao(gtao);
}

void ApplyHeightFog(Scene& scene, const json* section)
{
    HeightFogSettings heightFog{};
    if (section) { HeightFogSettingsJson::ApplyOverrides(*section, heightFog); }
    scene.SetHeightFog(heightFog);
}

void ApplyBloom(Scene& scene, const json* section)
{
    BloomSettings bloom{};
    if (section) { BloomSettingsJson::ApplyOverrides(*section, bloom); }
    scene.SetBloom(bloom);
}

void ApplyColorPipeline(Scene& scene, const json* section)
{
    render::ColorPipelineSettings color{};
    if (section) { render::PhotographicSettingsJson::ApplyOverrides(*section, color); }
    scene.SetColorPipeline(color);
}

void ApplyCameraExposure(Scene& scene, const json* exposure)
{
    render::CameraExposureSettings settings{};
    if (exposure) { render::PhotographicSettingsJson::ApplyOverrides(*exposure, settings); }
    scene.SetCameraExposure(settings);
}
} // namespace levelenv
