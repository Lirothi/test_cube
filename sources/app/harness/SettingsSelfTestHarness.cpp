#include "app/harness/SettingsSelfTestHarness.h"

#include "app/BootOptions.h"
#include "app/settings/SettingContext.h"
#include "core/Helpers.h" // GetTimeSeconds
#include "core/logging/Log.h"
#include "core/settings/SettingsRegistry.h"

#include <string>

namespace harness
{
bool SettingsSelfTestHarness::Wanted() const { return Boot().harness.settingsSelftest && !done_; }

int SettingsSelfTestHarness::Verdict() const { return Boot().harness.settingsSelftestExit; }

void SettingsSelfTestHarness::OnFrame(FrameContext& ctx)
{
    if (!started_)
    {
        started_ = true;
        start_ = GetTimeSeconds();
        Boot().harness.settingsSelftestExit = 2; // until the verdict: a run that ends another way did not pass
    }
    if (GetTimeSeconds() - start_ < Boot().frame.shotDelaySec) { return; }
    done_ = true;
    ctx.running = false;

    const bool control = Boot().harness.settingsSelftestControl;
    const settings::SettingsRegistry& registry = settings::Registry();
    settings::SettingContext sc{ ctx.scene, ctx.settings };
    int ranged = 0;
    int judged = 0;
    int failed = 0;
    std::string refused;  // the apply refused, or the read could not read, here
    std::string still;    // both ends read back the same: the read does not follow the apply
    const auto name = [](std::string& list, const char* n) { list += (list.empty() ? "" : ", ") + std::string(n); };
    for (const settings::SettingDesc& d : registry.All())
    {
        if (!d.Ranged()) { continue; }
        ++ranged;
        float before = 0.0f;
        if (!d.read || !d.read(sc, before))
        {
            name(refused, d.name);
            continue;
        }
        // The value after an apply through the registry (or, raw, the row's own apply), read back.
        const auto after = [&](float v, bool raw, float& out)
        {
            const bool applied = raw ? d.apply(sc, v) : registry.Apply(sc, d.name, v);
            return applied && d.read(sc, out);
        };
        const float span = d.max - d.min;
        float top = 0.0f;
        float bottom = 0.0f;
        float pastTop = 0.0f;
        float pastBottom = 0.0f;
        const bool read = after(d.max, false, top) && after(d.min, false, bottom) &&
                          after(d.max + span + 1.0f, control, pastTop) &&
                          (control || after(d.min - span - 1.0f, false, pastBottom));
        registry.Apply(sc, d.name, before); // the value it had
        if (!read)
        {
            name(refused, d.name);
            continue;
        }
        if (top == bottom)
        {
            name(still, d.name);
            continue;
        }
        ++judged;
        const bool ok = pastTop == top && (control || pastBottom == bottom);
        if (ok) { continue; }
        ++failed;
        LOG_ERROR(logging::LogCategory::App, "settings self-test: FAIL {} [{} .. {}]: past the top reads {} (the top {}){}",
                  d.name, d.min, d.max, pastTop, top,
                  control ? std::string() : ", past the bottom " + std::to_string(pastBottom) + " (the bottom " +
                                                std::to_string(bottom) + ")");
    }
    if (!refused.empty())
    {
        LOG_INFO(logging::LogCategory::App, "settings self-test: not judged, the apply refused or the read could not read here: {}",
                 refused);
    }
    if (!still.empty())
    {
        LOG_INFO(logging::LogCategory::App, "settings self-test: not judged, both ends read back the same: {}", still);
    }
    Boot().harness.settingsSelftestExit = judged == 0 ? 2 : failed;
    LOG_INFO(logging::LogCategory::App, "settings self-test{}: {} -- {} ranged rows, {} judged, {} failed",
             control ? " (control: past the top to the row's own apply)" : "", failed == 0 && judged > 0 ? "PASS" : "FAIL",
             ranged, judged, failed);
}
}
