// Architecture plan R23.1 (docs/architecture_review_plan.md): GpuIdlePoint's methods that reach the renderer, out of
// GpuIdlePoint.h so the header names the renderer instead of including it.
#include "rendering/core/GpuIdlePoint.h"

#include "rendering/core/Renderer.h"
#include "rhi/Frame.h"

void GpuIdlePoint::Ensure(std::source_location where)
{
    if (waited_ && renderer_.RhiFrame().WorkHandedOut() == workAtIdle_) { return; }
    renderer_.WaitForPreviousFrame(where);
    NoteIdle();
}

void GpuIdlePoint::NoteIdle()
{
    waited_ = true;
    workAtIdle_ = renderer_.RhiFrame().WorkHandedOut();
}
