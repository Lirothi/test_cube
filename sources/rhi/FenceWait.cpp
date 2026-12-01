#include "rhi/FenceWait.h"

namespace rhi
{
void WaitFenceReached(ID3D12Fence* fence, HANDLE evt, UINT64 target, DWORD sliceMs, const std::function<void()>& onSlice)
{
    for (;;)
    {
        if (fence->GetCompletedValue() >= target) { return; }
        const DWORD r = MsgWaitForMultipleObjectsEx(1, &evt, sliceMs, QS_SENDMESSAGE, 0);
        if (r == WAIT_OBJECT_0)
        {
            // A wake is not the value: an auto-reset event shared with another wait may have been set for a smaller
            // one. Registered again, the event fires once the fence reaches this target (at once if it already has).
            if (fence->GetCompletedValue() >= target) { return; }
            fence->SetEventOnCompletion(target, evt);
            continue;
        }
        if (r == WAIT_OBJECT_0 + 1)
        {
            // Delivers the messages other threads SENT to this thread's windows; the posted ones stay queued.
            MSG msg = {};
            PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            continue;
        }
        if (r == WAIT_TIMEOUT)
        {
            if (onSlice) { onSlice(); }
            continue;
        }
        return; // WAIT_FAILED: the handle is gone (teardown) -- what the old wait did on any wake
    }
}
}
