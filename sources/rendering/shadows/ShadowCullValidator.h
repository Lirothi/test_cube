#pragma once

// Architecture plan R19.1 (12.0, p. 6): the cull validator -- the one-shot check that holds the GPU cull's rows to a CPU
// cull of the same snapshot -- as a type of its own, out of ShadowGpuData (R19.0's table: the val* fields). The cull arms
// it on the validation frame (PrepareCullPass: Arm; RecordCull copies the rows into Readback()), Poll reads them
// kFrameCount frames later and logs the verdict.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/math/Math.h"                      // Math::float3
#include "rendering/renderables/InstanceTypes.h" // render::CasterBounds, render::ShadowViewFrustum
#include "rendering/core/RenderConstants.h"      // render::ActiveShadowSlots

class ShadowCullValidator
{
public:
    // The counters the readback holds behind the rows (GpuScene::kHzbStatsBytes; [9] is what the camera row is
    // short by).
    using Counters = std::array<std::uint32_t, 12>;
    static constexpr UINT kCountersBytes = sizeof(Counters);

    // The cull's inputs on the validation frame, copied so a CPU cull of the same snapshot can be compared against this
    // frame's args kFrameCount frames later.
    struct Inputs
    {
        const std::vector<render::CasterBounds>& bounds;
        const std::vector<render::ShadowViewFrustum>& frustums;
        Math::float3 localCamPos; // S9e: the threshold the cull applies this frame
        float localRadiusSq;
        std::uint32_t giFirst;
        // S4: the camera row's inputs of THIS frame -- eligibility, the occlusion/chunk skip and the crossfade (a
        // fading caster counts twice), so the CPU reference reproduces the camera branch of shadow_cull_cs.hlsl exactly.
        bool camOn;
        bool camHzbOn;
        const std::vector<std::uint32_t>& cam;
        const std::vector<float>& fade;
        std::uint32_t camGroups;
        std::uint32_t casters;
        std::uint32_t views; // S9: one past the last view this frame's cull walked
        render::ActiveShadowSlots active; // ... and which of [0, views) it walked (the rest of the rows are stale)
        std::uint32_t groups;
        std::uint64_t frame;
    };

    bool Idle() const { return valState_ == 0; } // nothing armed: this frame may be the validation frame
    bool Done() const { return valState_ == 2; }
    void Restart() { valState_ = 0; }             // check again: a new caster set, shadow.cullValidate
    void Reset()                                  // a level unload
    {
        valState_ = 0;
        valCamOn_ = false;
        valCamHzbOn_ = false;
    }
    void EnsureReadback(ID3D12Device* device, std::size_t bytes); // validation readback buffer (READBACK heap)
    ID3D12Resource* Readback() const { return valReadback_.Get(); }
    void Arm(const Inputs& in);
    // Once the readback frame's fence surely passed (frameNumber: the renderer's total frame number now): the GPU's rows
    // against the CPU cull of the snapshot, the verdict logged. argsRegionBytes / camRegionBytes: the shadow rows' and
    // the camera row's regions (the readback's layout).
    void Poll(std::uint64_t frameNumber, std::size_t argsRegionBytes, std::size_t camRegionBytes);

private:
    // Validation snapshot of the camera row (see PollValidation).
    std::vector<std::uint32_t> valCam_;
    std::vector<float> valFade_;
    bool valCamOn_ = false;
    std::uint32_t valCamGroups_ = 0;
    Counters valCounters_{};                      // the counters at the validation frame's readback
    bool valCamHzbOn_ = false;                    // S5: the validation frame deferred camera candidates

    // Step 4 validation: deferred readback of the args region + a snapshot to compare against.
    Microsoft::WRL::ComPtr<ID3D12Resource> valReadback_; // READBACK heap
    std::vector<render::CasterBounds>      valBounds_;
    std::vector<render::ShadowViewFrustum> valFrustums_;
    std::uint32_t valCasters_ = 0, valViews_ = 0, valGroups_ = 0;
    render::ActiveShadowSlots valActive_{};
    Math::float3 valLocalCamPos_ = Math::float3(0.0f, 0.0f, 0.0f); // S9e: the readback frame's threshold inputs
    float valLocalRadiusSq_ = 0.0f;
    std::uint32_t valGiFirst_ = 0;
    std::uint64_t valFrame_ = 0;
    int           valState_ = 0; // 0 = not started, 1 = readback pending, 2 = done
};
