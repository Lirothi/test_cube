#pragma once

#include <d3d12.h>

#include <cstdint>

// The MOMENT a device is removed, which nothing else in the process knows: every other report is the first call that
// happened to notice, up to a frame later and on whatever thread it was. A fence reaches UINT64_MAX at the removal
// (the documented pattern, D3D12 "device removed" sample), so a thread that sleeps on that event wakes right then and
// logs the reason and where every thread of the process stands, return addresses by module: `python tools/symbolize.py`
// reads them. Costs one sleeping thread.
namespace render {

// `ahead` (GBV, --dr-check): also names whoever calls D3DKMTMarkDeviceAsError, and takes the threads' stacks at once,
// from the handles RefreshDeviceRemovalWatch opened; without it the stacks come tens of milliseconds late.
void StartDeviceRemovalWatch(ID3D12Device* device, bool ahead);
void StopDeviceRemovalWatch();
// Opens the threads that appeared since the last call.
void RefreshDeviceRemovalWatch();
// For a process about to die of the removal: gives the watch's report time to reach the log.
void WaitDeviceRemovalWatch(unsigned milliseconds);
// The watch woke on a removal: Renderer::BeginFrame stops the process at the next frame (a removed device draws nothing
// more, and the engine does not recreate one). If the process has not stopped 15 s after the removal -- a thread waiting
// on the GPU for good -- the watch logs where every thread stands and ends it, the removal's reason as the exit code.
// Not when a crash report is under way by then (crash::Reporting): its minidump and the player's message box take as
// long as they take, and the report ends the process.
bool DeviceRemovalSeen();

// --device-removal-selftest=<frame>[,hang][,keep][,box] (app/BootParseDev.cpp): ID3D12Device5::RemoveDevice at that
// frame (Renderer::BeginFrame calls DeviceRemovalSelfTestFrame); `hang` = the stopping frame then sleeps for good (only
// the watch's deadline ends the run); `keep` = the control, nothing stops the process (neither the frame nor the
// deadline); `box` = the crash report that follows the stop shows its message box, as a packaged build's does to the
// player, for DeviceRemovalSelfTestBoxMs() -- past the deadline, which must leave the report to end the process.
void ArmDeviceRemovalSelfTest(std::uint64_t frame, bool hang, bool keep, bool box);
std::uint64_t DeviceRemovalSelfTestFrameNumber();
bool DeviceRemovalSelfTestHang();
bool DeviceRemovalSelfTestKeep();
bool DeviceRemovalSelfTestBox();
unsigned DeviceRemovalSelfTestBoxMs(); // how long the `box` arm's message box stays open: the deadline and 8 s more
void DeviceRemovalSelfTestFrame(ID3D12Device* device, std::uint64_t frame);

} // namespace render
