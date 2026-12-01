#pragma once

// Architecture plan R19.1 (12.0, p. 6): the cull validator -- the one-shot check that holds the GPU cull's rows to a CPU
// cull of the same snapshot (ShadowGpuData::PollValidation) -- as a type of its own. Diff 1 of 3: its state, moved
// verbatim out of ShadowGpuData (R19.0's table: the val* fields); ShadowGpuData's methods still reach it as
// `validator_.valX_`.

#include <array>
#include <cstdint>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/math/Math.h"                      // Math::float3
#include "rendering/renderables/InstanceTypes.h" // render::CasterBounds, render::ShadowViewFrustum

class ShadowCullValidator
{
public:
    // Validation snapshot of the camera row (see PollValidation).
    std::vector<std::uint32_t> valCam_;
    std::vector<float> valFade_;
    bool valCamOn_ = false;
    std::uint32_t valCamGroups_ = 0;
    std::array<std::uint32_t, 12> valCounters_{}; // the counters at the validation frame's readback
    bool valCamHzbOn_ = false;                    // S5: the validation frame deferred camera candidates

    // Step 4 validation: deferred readback of the args region + a snapshot to compare against.
    Microsoft::WRL::ComPtr<ID3D12Resource> valReadback_; // READBACK heap
    std::vector<render::CasterBounds>      valBounds_;
    std::vector<render::ShadowViewFrustum> valFrustums_;
    std::uint32_t valCasters_ = 0, valViews_ = 0, valGroups_ = 0;
    Math::float3 valLocalCamPos_ = Math::float3(0.0f, 0.0f, 0.0f); // S9e: the readback frame's threshold inputs
    float valLocalRadiusSq_ = 0.0f;
    std::uint32_t valGiFirst_ = 0;
    std::uint64_t valFrame_ = 0;
    int           valState_ = 0; // 0 = not started, 1 = readback pending, 2 = done
};
