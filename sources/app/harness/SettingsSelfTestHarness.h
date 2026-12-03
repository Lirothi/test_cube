#pragma once

#include "app/harness/Harness.h"

namespace harness
{
// "--settings-selftest[=control]" (architecture plan R22.a): after the warmup (--shot-delay), every ranged row of the
// settings registry (TC_SETTING_RANGE) that reads back is given its two ends, then a value past each end, through the
// registry -- which clamps to the row's range before the row's apply sees it -- and must read back after a value past
// an end what it read back after that end. The value it had is put back, and the run ends. With `control` the value
// past the top goes to the row's own apply, as a caller that went around the registry would: a row whose clamp moved
// into its range keeps what it is given and FAILs. A row whose apply refuses here, or whose read does not follow it
// (both ends read the same), is not judged and is named. Exit (Boot().harness.settingsSelftestExit, main) = failures;
// 2 when nothing was judged or the run ended before the verdict.
class SettingsSelfTestHarness final : public Harness
{
public:
    const char* Name() const override { return "settings-selftest"; }
    bool Wanted() const override;
    void OnFrame(FrameContext& ctx) override;
    int Verdict() const override;

private:
    bool started_ = false;
    bool done_ = false;
    double start_ = 0.0;
};
}
