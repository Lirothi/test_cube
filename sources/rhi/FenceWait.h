#pragma once

#include <windows.h>
#include <d3d12.h>

#include <functional>

namespace rhi
{
// The wait every idle path of the frame scheduler funnels through (architecture plan R18.1, review 10.2.5 / 10.2.7).
// It returns only once `fence` has REACHED `target`: an event is shared by WaitForFrame and WaitForGpuIdle, and a wake
// another value set (a registration of a value already passed, two waiters at once) used to let this one out early --
// the slot's pools reset under a GPU still reading them. On such a wake it registers `target` again and waits on.
// While it waits it delivers the messages other threads SEND to this thread's windows (DXGI's from Present, as
// RhiQueue::WaitFor does), never the posted ones, which stay for the loop's own pump. Every `sliceMs` without the
// value it calls `onSlice` (the caller's stall report) and goes on waiting. The caller has registered `target` on
// `evt` (SetEventOnCompletion) before the call.
void WaitFenceReached(ID3D12Fence* fence, HANDLE evt, UINT64 target, DWORD sliceMs, const std::function<void()>& onSlice);
}
