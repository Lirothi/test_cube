#pragma once
#include <atomic>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <source_location>
#include <utility>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "core/logging/LogLevel.h" // DiagLog/CanonicalLogOnce take the session-log level
#include "rendering/core/DirectPassInputs.h" // R4.4: the direct draws' frame inputs
#include "core/threading/ThreadRole.h" // game thread plan G8b: WaitRenderForGame in the game-reachable accessors

namespace diag { class ArtifactFile; } // device_removed.log writer (ArtifactWriter.h)

#include "core/math/Math.h"
#include "rhi/BindlessHeap.h"
#include "rhi/Device.h"
#include "rhi/SwapchainManager.h"
#include "rhi/RenderQueue.h" // R23.3: the queue enum its signatures take
#include "rhi/GpuDescHandle.h" // R23.3: what a staged table hands back
#include "rhi/ResourceDeclarations.h"
#include "rendering/core/ExposureMetering.h"
#include "rendering/core/DeferredTargets.h" // R23.2: the per-frame targets (the manager is behind rtManager_)
#include "rhi/ThreadCL.h" // R23.1: Renderer::ThreadCL
#include "rendering/core/RenderConstants.h"
#include "third_party/robin_hood.h"
#include "rendering/core/RendererKnobs.h" // R23: the renderer's switches (a reader of them alone includes that)

using Microsoft::WRL::ComPtr;

class Camera;

class DlssHandler;
// R23.3: the frame's services are named; a consumer includes the one it uses (rhi/Frame.h, rhi/RhiQueue.h,
// rhi/FrameResource.h, rhi/DescriptorAllocator.h).
namespace rhi { class Frame; }
class RhiQueue;
class FrameResource;
class DescriptorAllocator;
class RenderTargetManager; // R23.2: rendering/core/RenderTargetManager.h, behind rtManager_
namespace sl { enum class DLSSMode : uint32_t; } // R23.2: Streamline's sl_dlss.h stays in the .cpp

// R4.2: the services are named, not included -- a consumer includes the manager it uses (RenderServices.h has them all).
struct RenderServices;
class SamplerManager;
class Material;
class MaterialManager;
class InputLayoutManager;
class MeshManager;
class FontManager;
class TextManager;
class MaterialDataManager;
class RenderContextPool;
class DebugDrawSystem;
namespace ui { class ImGuiRenderer; } // R4.3

namespace streaming { class TextureStreaming; } // A2; the member is a unique_ptr, ~Renderer is out of line

class Renderer {
public:
    using ThreadCL = rhi::ThreadCL; // R23.1: rhi/ThreadCL.h
    enum class ClearMode { None, Color, ColorDepth };
    using DeferredTargets = render::DeferredTargets; // R23.2: rendering/core/DeferredTargets.h

    Renderer();
    ~Renderer();
    void Shutdown();
    void ReportLiveObjects();

    // Initialize device/queue/swap/RTV/DSV plus frame resources and the fence
    void InitD3D12(HWND window, UINT width, UINT height);

    // Frame cycle
    void BeginFrame();                 // waits for its frame, resets allocator and command list
    void EndFrame();                   // barrier RT->Present, Execute, Present, signal fence
    // R4.3: the UI's renderer (ui/ImGuiRenderer.h) -- its frame, textures and draw.
    ui::ImGuiRenderer& ImGui() { return *imgui_; }
    // Plan G8b, at the hand-over (after BeginFrame, nothing rendering): the readouts the UI shows next frame are copied
    // (ExposureForGame), then the UI's own hand-over runs (ui::ImGuiRenderer::HandOver: its texture requests become
    // descriptors in this frame's slot, the textures it marked readable are declared, the changed atlas is uploaded).
    void HandOverImGui();
    // Game thread plan G7: GPU work the game half records outside the frame (a thumbnail, the Mesh Editor's preview,
    // an upload batch) goes to the queue at the hand-over -- never while the render half records -- in the order it
    // was submitted. From the render half, at the hand-over or with the render half parked, it goes at once.
    void ExecuteOrDefer(ID3D12CommandList* list);
    bool SignalOrDefer(ID3D12Fence* fence, UINT64 value);
    void FlushHandOverSubmits(); // Scene::Sync, and where the game half parks the render half
    // ImGui and other external renderers replace descriptor heaps, root state,
    // viewport, and scissor. Call before recording engine-native draws afterward.
    void RestoreGraphicsStateAfterExternalDraw(ID3D12GraphicsCommandList* commandList);

    void Tick(float dt);
    bool ConsumeMaterialHotReloadFlag();

    void CreateDeferredTargets(UINT width, UINT height);
    void DestroyDeferredTargets();

    void BindGBuffer(ID3D12GraphicsCommandList* cl, ClearMode mode);
    void BindLightTarget(ID3D12GraphicsCommandList* cl, ClearMode mode, bool withDepth);
    void BindSceneColor(ID3D12GraphicsCommandList* cl, ClearMode mode, bool withDepth);
    void BindLightTargetWithVelocity(ID3D12GraphicsCommandList* cl, ClearMode mode, bool withDepth);
    void BindSceneColorWithVelocity(ID3D12GraphicsCommandList* cl, ClearMode mode, bool withDepth);
    // The ocean's forward draw (UE SingleLayerWater): scene, velocity, then the water's G-buffer layer
    // GB0, GB1, GB2, GBAux, and the editor's objectID last -- OceanRenderable's PSO slot order. No clear.
    void BindWaterTargets(ID3D12GraphicsCommandList* cl);
    // S11: `scissor` (atlas texels, optional) narrows the cascade's scissor to the camera's view
    // cone; it is intersected with the tile's content rect, and the VIEWPORT stays the full rect.
    void BindShadowTarget(ID3D12GraphicsCommandList* cl, int cascadeIndex, bool clearDepth,
                          const D3D12_RECT* scissor = nullptr);
    // The viewport's edge BindShadowTarget gives a tile: the tile less its S5 gutter (texels).
    float ShadowTileContentTexels() const;
    // S20: clear only the atlas tiles in `tileMask` (bit i = tile i, whole tile with its gutter)
    // and leave the others as they are -- the SDSM partition cache keeps those. All four bits = the
    // whole-atlas clear BindShadowTarget(cl, 0, true) does.
    void ClearShadowTiles(ID3D12GraphicsCommandList* cl, std::uint32_t tileMask);
    // Local-light shadow plan S9: bind one atlas PAGE of the spot or point pool as the depth target, with the light's
    // size x size rectangle at (x, y) of it as viewport and scissor; `clearDepth` clears that rectangle only.
    void BindLocalShadowTarget(ID3D12GraphicsCommandList* cl, bool pointPool, UINT page, UINT x, UINT y, UINT size,
                               bool clearDepth);
    // Prebuilt SRV tables (in the frame's shader-visible heap)
    D3D12_GPU_DESCRIPTOR_HANDLE StageGBufferSrvTable(); // t0..t3 : GB0,GB1,GB2,Depth
    D3D12_GPU_DESCRIPTOR_HANDLE StageComposeSrvTable(); // t0..t1 : Light,GB2
    D3D12_GPU_DESCRIPTOR_HANDLE StageTonemapSrvTable(); // t0     : Scene or DLSS output

    // Format accessors — definitions live in RenderConstants.h (render:: namespace).
    DXGI_FORMAT GetLightTargetFormat() const { return render::kLightTargetFormat; }
    DXGI_FORMAT GetSceneColorFormat() const { return render::kSceneColorFormat; }
    DXGI_FORMAT GetBackbufferFormat() const { return render::kBackbufferFormat; }
    DXGI_FORMAT GetBackbufferResourceFormat() const { return render::kBackbufferResourceFormat; }
    DXGI_FORMAT GetGBuffer0Format() const { return render::kGBuffer0Format; }
    DXGI_FORMAT GetGBuffer1Format() const { return render::kGBuffer1Format; }
    DXGI_FORMAT GetGBuffer2Format() const { return render::kGBuffer2Format; }
    DXGI_FORMAT GetGBufferAuxFormat() const { return render::kGBufferAuxFormat; }
    DXGI_FORMAT GetDeferredDepthFormat() const { return render::kDeferredDepthFormat; }
    DXGI_FORMAT GetDsvFormat() const { return render::kDeferredDepthFormat; }
    DXGI_FORMAT GetDepthSrvFormat() const { return render::kDeferredDepthSrvFormat; }
    DXGI_FORMAT GetGBufferVelocityFormat() const { return render::kGBufferVelocityFormat; }
    DXGI_FORMAT GetObjectIdFormat() const { return render::kObjectIdFormat; } // the object-id channel's (EditorChannels.h)
    DXGI_FORMAT GetReflectionFormat() const { return render::kReflectionFormat; }
    DXGI_FORMAT GetReflectionScratchFormat() const { return render::kReflectionScratchFormat; }

    const DeferredTargets& GetDeferredForFrame() const;

    // P6B: the set the PREVIOUS frame rendered into. The frame index cycles 0..kFrameCount-1 in
    // order, so this is genuinely frame N-1 and not "some earlier frame" — which is what a temporal
    // history has to be. Only the GTAO history is read this way; everything else in a Deferred set
    // is written and consumed inside one frame.
    const DeferredTargets& GetDeferredForPrevFrame() const;

    // Step 24c: full-res (Legacy) vs 1x1 (VSM) legacy spot/point shadow atlases — the shadow-mode
    // reconcile calls this at GPU idle so only the active mode's shadow memory is resident.
    void SetLocalShadowResidency(bool full);
    // docs/scalability_plan.md §4.3 (S3): the bloom's convolution grids held at full size only while the FFT method runs.
    // Waits for the GPU when it changes them (and bumps the targets' generation: the kernel spectrum is rebuilt). True if
    // it changed anything.
    bool SetBloomFftResidency(bool held);
    bool IsLocalShadowFull() const;
    // The CSM atlas edge (Legacy and SDSM share it). MUST be called at GPU idle -- it reallocates
    // the atlas and rebuilds every view onto it.
    void SetCsmAtlasResolution(UINT res);
    UINT CsmAtlasResolution() const;
    // Local-light shadow plan S4: the spot slice size (point faces are half), from render::g_localShadowMaxRes.
    void SetLocalShadowMaxResolution(UINT knob);
    UINT LocalShadowMaxResolution() const;
    // Plan S9: the local-shadow atlas pages (GPU idle: Scene::ReconcileShadowMode).
    void SetLocalShadowPages(UINT spotPages, UINT pointPages);
    UINT LocalSpotShadowPages() const;
    UINT LocalPointShadowPages() const;

    // R4.4: what the direct draws (glass, water, lit particles) read of the frame -- the shadow transports, the glass
    // table, the particles' sky fill and water depth (DirectPassInputs.h). The draws read it; the scene renderer writes it
    // (a buffer or texture slot then holds VsmDummy*Srv() when its source is absent) ONLY where no pass records -- the
    // graph's build and the passes' builders (SceneRenderer::PublishDirectInputs). Two passes record at once: a publish in
    // one pass's body raced the other's reads, and the water's table copied a handle cleared under it (2026-12-11).
    // TC_CHECK_FRAME_QUIET says where a write comes from, in a build with the thread checks (Debug).
    render::DirectPassInputs& DirectInputsToPublish();
    const render::DirectPassInputs& DirectInputs() const { return directInputs_; }
    // Inert stand-in SRVs (null StructuredBuffer / null Texture2D) for the VSM t7/t8 slots when VSM
    // isn't resident (Legacy mode) — valid to bind, never sampled (useVsm=0). See the spot/point passes.
    D3D12_CPU_DESCRIPTOR_HANDLE VsmDummyBufferSrv() { EnsureVsmDummySrvs(); return vsmDummyBufferSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE VsmDummyTexSrv()    { EnsureVsmDummySrvs(); return vsmDummyTexSrv_; }
    // Null Texture2D (RGBA8) for a material with NO textures on the G-buffer's table path: the root
    // signature declares t0..t2 whether or not the material has anything to put there.
    D3D12_CPU_DESCRIPTOR_HANDLE NullMaterialTextureSrv() { EnsureVsmDummySrvs(); return nullMaterialTexSrv_; }

    // The editor's click-to-select through the object-id channel (render::kObjectIdChannel): a request from the game half,
    // the readback pass the frame registers while one is pending (SceneRenderer's editor.objectIdPick step), the result.
    // Without the channel nothing makes a request and these are never reached.
    bool RequestObjectIdPick(float displayX, float displayY);
    bool HasPendingObjectIdPick() const { return objectIdPickRequested_; }
    void RecordObjectIdPickReadback(ID3D12GraphicsCommandList* cl);
    void ResolveObjectIdPickReadback();
    bool ConsumeObjectIdPick(uint32_t& outObjectId);

    // Utility functions
    // Full synchronization: from the game half it parks the render half, sends the hand-over submits, waits for the RHI
    // thread and both queues, exchanges the knobs (R16.10). Every call is counted by its caller's file:line and timed
    // (CPU scope "Renderer: GPU idle wait"); LogGpuIdleWaits prints them.
    void WaitForPreviousFrame(std::source_location where = std::source_location::current());
    // R16.10: the idle waits since the last call, by site ("gpu idle waits: ..."; nothing when there were none) and the
    // session's total; App's main loop every 5 s, beside threading::LogGameWaits, and once at the loop's end.
    void LogGpuIdleWaits(double seconds);
    // Occlusion plan S3a: block until one frame SLOT's fence has passed -- the wait a query
    // latency below kFrameCount costs (UE's Map blocks the same way). Not the full idle above.
    // The last frame handed over first reaches the queues: under the RHI thread the slot of the frame before this one
    // still holds the fence of the frame kFrameCount before it until its submission runs (BeginFrame waits only for
    // the frame before that one), and the wait would return at once on a frame the GPU had not been given.
    void WaitForFrameSlot(UINT frameIndex);
    // The non-blocking half: has the GPU finished the frame of this NUMBER (GetTotalFrameNumber while it recorded)? A
    // reader that can use ANY finished copy (the ocean readback) asks this instead of waiting. By number, never by slot:
    // under the RHI thread a slot answers for the frame kFrameCount before until its own submission signals.
    bool IsFrameNumberComplete(std::uint64_t frameNumber) const;
    // Main/window thread: coalesce notifications; apply before recycling the next frame slot.
    void OnResize(UINT width, UINT height);

    ThreadCL BeginThreadCommandList(D3D12_COMMAND_LIST_TYPE type, ID3D12PipelineState* initialPSO = nullptr);
    // localOrder positions this list deterministically within its batch's
    // direct namespace, assigned BEFORE dispatch (chunk/cascade/light index;
    // a lone direct in its batch uses 0). See SubmitTimeline.
    void EndThreadCommandList(ThreadCL& t, size_t batchIndex, uint32_t localOrder = 0);
    ThreadCL BeginThreadCommandBundle(ID3D12PipelineState* initialPSO = nullptr);
    // localOrder positions this bundle within its batch's bundle namespace.
    void EndThreadCommandBundle(ThreadCL& b, size_t batchIndex, uint32_t localOrder = 0);

    void BeginSubmitTimeline();
    size_t BeginSubmitBatch(RenderQueue queue = RenderQueue::Graphics);
    // Step 6: record a cross-queue dependency for a batch (see SubmitTimeline).
    void SetSubmitBatchCrossQueueWait(size_t batchIndex, size_t waitForBatch);
    void ExecuteTimelineAndPresent();
    // Game thread plan G10: the one road to the GPU queues for a frame in flight (RhiQueue.h).
    RhiQueue& Rhi();
    // R4.5d: the frame's synchronization -- fences, the road, the hand-over, the GPU waits (rhi/Frame.h).
    rhi::Frame& RhiFrame();
    void RecordBindAndClear(ID3D12GraphicsCommandList* cl);
    void RecordBindDefaultsNoClear(ID3D12GraphicsCommandList* cl);
    void RegisterPassDriver(ID3D12GraphicsCommandList* cl, size_t batchIndex);

    // GPU pipeline statistics around every DIRECT list of the frame (render::g_renderStats).
    // Begin runs in BeginThreadCommandList; End runs where the list is closed -- in
    // EndThreadCommandList, and for a pass DRIVER in GatherFrameLists after its bundles, since
    // the bundled draws execute there. A pipeline-statistics query cannot span lists, so a list
    // closed anywhere else would be closed with the query open; the index therefore rides on the
    // list itself (private data), which is also what makes End safe on a list nobody began.
    void BeginListStats(ID3D12GraphicsCommandList* cl);
    void EndListStats(ID3D12GraphicsCommandList* cl);
    // End the list's current query under its current name and open the next one -- for passes
    // that share one list (RenderGraph groups), so each is counted under its own name.
    void SplitListStats(ID3D12GraphicsCommandList* cl) { EndListStats(cl); BeginListStats(cl); }

    // Getters
    ID3D12Device* GetDevice() const { return graphicsDevice_.Native(); }
    ID3D12CommandQueue* GetCommandQueue() const { return graphicsDevice_.Queue(); }
    // Async-compute step 1: the second queue, created and idle. Null when the device refused it,
    // which every later step must treat as "async compute is unavailable", not as an error.
    ID3D12CommandQueue* GetComputeQueue() const { return graphicsDevice_.ComputeQueue(); }

    // Async-compute: apply a pending change to `render::g_noAsyncCompute`, draining both queues so
    // the switch never takes effect while frames under the old queue topology are in flight. Call
    // immediately before building the frame's graph — that is where the new value first matters.
    void SyncAsyncQueueMode();
    // Write logs/device_removed.log if the device is gone. Once per process; cheap enough per frame.
    void ReportDeviceRemovalOnce();
    // Append the D3D12 debug layer's queued messages to logs/invariant_failure.log. No-op without
    // the debug layer; with it, this is what makes the layer's diagnosis readable headless.
    void DumpDebugLayerMessages(const char* context);
    // Append the DRED breadcrumbs + page-fault report to an open device-removal report. Needs
    // `--dred` (armed before device creation); says so instead of staying silent when it is absent.
    void DumpDredBreadcrumbs(diag::ArtifactFile& f);
    bool HasComputeQueue() const { return graphicsDevice_.ComputeQueue() != nullptr; }

    // DXR (S1). On non-RT hardware GetDevice5() is null and
    // IsRaytracingSupported() is false; all ray-tracing paths gate on the latter.
    bool IsRaytracingSupported() const { return graphicsDevice_.IsRaytracingSupported(); }
    ID3D12Device5* GetDevice5() const { return graphicsDevice_.Device5(); }
    // Step 12: the EFFECTIVE enhanced switch (supported AND opted in).
    bool UseEnhancedBarriers() const { return graphicsDevice_.UseEnhancedBarriers(); }
    // QI a recorded command list to CommandList4 (cheap). The returned pointer
    // borrows the passed list's lifetime — use it within the same scope, do not
    // store it. Null if the list is null or the interface is unavailable.
    ID3D12GraphicsCommandList4* AsCmdList4(ID3D12GraphicsCommandList* cl) const;
    // Step 9: enhanced-barrier view of a command list; null on older runtimes.
    ID3D12GraphicsCommandList7* AsCmdList7(ID3D12GraphicsCommandList* cl) const;
    HWND GetHWND() const { return hWnd_; }
    UINT GetWidth() const { return width_; }
    UINT GetHeight() const { return height_; }
    UINT GetRenderWidth() const { return renderWidth_; }
    UINT GetRenderHeight() const { return renderHeight_; }
    float GetRenderResolutionScale() const { return renderResolutionScale_; }
    Math::float2 GetCameraJitter() const;


    // NVIDIA-recommended texture mip bias when rendering below display resolution for DLSS:
    // log2(renderWidth / displayWidth), negative — the upscaler reconstructs display-res detail,
    // so sampling one mip sharper keeps textures from going soft. Quantized to 0.25 steps
    // (sampler-cache friendly; the render scale changes with DLSS mode) and clamped to [-2, 0].
    float GetDlssMipBias() const
    {
        const float rw = static_cast<float>(renderWidth_ ? renderWidth_ : 1u);
        const float dw = static_cast<float>(width_ ? width_ : 1u);
        const float bias = std::log2(rw / dw);
        const float q = std::floor(bias * 4.0f + 0.5f) / 4.0f;
        return std::min(0.0f, std::max(-2.0f, q));
    }

    ID3D12Resource* GetCurrentBackbuffer() const { return currentFrameIndex_ < render::kFrameCount ? swapchain_.Backbuffer(currentFrameIndex_) : nullptr; }
    // The backbuffer that was most recently Present()ed (the one on screen) — for screenshots.
    ID3D12Resource* GetLastPresentedBackbuffer() const { return lastPresentedIndex_ < render::kFrameCount ? swapchain_.Backbuffer(lastPresentedIndex_) : nullptr; }

    // Access the global descriptor allocator and current frame
    DescriptorAllocator& GetDescAlloc();
    DescriptorAllocator& GetSamplerAlloc();
    FrameResource* GetFrameResource();

    UINT GetCurrentFrameIndex() const { return currentFrameIndex_; }
    uint64_t GetTotalFrameNumber() const; // R4.5e1: the number is rhi::Frame's
    // Bumped by every CreateDeferredTargets (boot, resize, DLSS/render-scale/fog-grid changes).
    // Anything cached INSIDE a DeferredTargets resource must key on this rather than on the
    // resource's address: the recreation frees and reallocates same-sized objects, so a new
    // texture can come back on the old one's address with the old cache beside it.
    uint64_t GetDeferredTargetsGeneration() const;

    void InitTextSystem(ID3D12GraphicsCommandList* uploadCl, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* uploadKeepAlive, const std::wstring& folder);

    // R4.1: the managers, whole (RenderServices.h). The getters below are the facade over it while R4 moves.
    RenderServices& Services() { return *services_; }
    SamplerManager* GetSamplerManager();
    MaterialManager* GetMaterialManager();
    InputLayoutManager* GetInputLayoutManager();
    // Game thread plan G8b: from the game half these wait for the render thread's frame in flight first
    // (threading::WaitRenderForGame) -- the editor and the developer window change what that frame walks.
    MeshManager* GetMeshManager();
    // Texture streaming A2 (null before the device exists and after Shutdown).
    streaming::TextureStreaming* GetTextureStreaming()
    {
        threading::WaitRenderForGame("Renderer::GetTextureStreaming");
        return textureStreaming_.get();
    }
    // A6: the one shader-visible CBV_SRV_UAV heap (frame rings + RT region + texture slots).
    render::BindlessHeap* GetBindlessHeap() { return &bindlessHeap_; }
    TextManager* GetTextManager();
    FontManager* GetFontManager();
    MaterialDataManager* GetMaterialDataManager();
    RenderContextPool* GetRenderContextPool();
    DebugDrawSystem* GetDebugDrawSystem();
    const DebugDrawSystem* GetDebugDrawSystem() const;

	float GetFPS() const { return fps_; }
    void SetWireframeMode(bool w) { threading::WaitRenderForGame("Renderer::SetWireframeMode"); wireframeMode_ = w; }
    bool GetWireframeMode() const { return wireframeMode_; }

    // --- Barrier plan, step 6: canonical (resting) states ---
    //
    // D2: every graph resource declares the state it RESTS in, once, at creation — which is
    // exactly what these ~45 call sites already pass (R2: SetResourceState was never tracking,
    // it was always a creation-time seed). The invariant Step 7 needs is that every frame
    // begins AND ends with each resource at its canonical state, so the compiled barriers can
    // seed from this static table instead of a live cross-frame map. Written at create/destroy
    // only, read-only during a frame — it is the tracker's `knownStates_` that dies, not this.
    //
    // So `SetResourceState` IS the declaration, and it must carry a RESTING state: a mid-frame
    // poke would redefine canonical every frame and make the frame-end check vacuous.
    void SetResourceState(ID3D12Resource* res, D3D12_RESOURCE_STATES state);
    // Step 6b: creation state and resting state were separate facts while the tracker needed
    // seeding with where the resource actually IS. Step 7 aligned them (resources are created
    // directly in their resting state) and deleted the tracker; the overload survives for the
    // upload-initialised resources whose sites still state both.
    void SetResourceState(ID3D12Resource* res, D3D12_RESOURCE_STATES creationState,
                          D3D12_RESOURCE_STATES canonicalState);
    void ClearResourceState(ID3D12Resource* res);
    D3D12_RESOURCE_STATES GetCanonicalState(ID3D12Resource* res) const; // COMMON if undeclared
    // Step 7: exclude a resource from the barrier compile — its state is written by code
    // outside the render graph, so tracking it is not the graph's business.
    void SetResourceUnmanaged(ID3D12Resource* res) { canonicalStates_.SetUnmanaged(res); }
    bool IsResourceUnmanaged(ID3D12Resource* res) const { return canonicalStates_.IsUnmanaged(res); }
    // The compile and Transition MUST agree on which resources are modelled: compiling a barrier
    // that Transition will not emit advances the running state past a barrier nobody emits, and
    // the next user of that resource gets a wrong before-state.
    bool IsResourceCompileManaged(ID3D12Resource* res) const { return canonicalStates_.IsCompileManaged(res); }
    // Step 10: buffer vs texture, recorded at declaration (enhanced barriers need the split).
    bool IsResourceBuffer(ID3D12Resource* res) const { return canonicalStates_.IsBuffer(res); }
    // Where the last barrier compile left this resource; the seed for the next one.
    D3D12_RESOURCE_STATES GetPredictedState(ID3D12Resource* res) const { return canonicalStates_.GetPredicted(res); }
    // Step 7: which QUEUE left it there. State alone no longer decides whether the next consumer
    // may use it — a direct-queue-legal state can be illegal on the compute queue.
    RenderQueue GetPredictedOwner(ID3D12Resource* res) const { return canonicalStates_.GetPredictedOwner(res); }
    // Bumped by every declare/forget/unmanaged/clear — the barrier compile's cache key.
    std::uint64_t DeclarationsGeneration() const { return canonicalStates_.Generation(); }
    void SetPredictedState(ID3D12Resource* res, D3D12_RESOURCE_STATES s,
                           RenderQueue owner = RenderQueue::Graphics) { canonicalStates_.SetPredicted(res, s, owner); }
    // For subsystems that create resources without a Renderer& (RenderTargetManager).
    ResourceDeclarations Declarations() { return ResourceDeclarations{ &canonicalStates_, canonicalStates_.Liveness() }; }

    // P1: persistent eye-adaptation state. Dormant -- created and lifecycle-managed, never
    // dispatched, until P2. See ExposureMetering.h.
    ExposureMetering& Exposure() { threading::WaitRenderForGame("Renderer::Exposure"); return exposureMetering_; }
    const ExposureMetering& Exposure() const { threading::WaitRenderForGame("Renderer::Exposure"); return exposureMetering_; }
    // Game thread plan G8b: what the UI shows of the exposure (Inspector, Mesh Editor), copied at the hand-over
    // (HandOverImGui) -- read by the game half with no wait for the render thread; a frame older than the metering's own.
    struct ExposureView
    {
        bool ready = false;                    // ExposureMetering::IsReady
        ExposureMetering::Readback readback{}; // LatestReadback
        bool histogramValid = false;           // LatestHistogram answered
        UINT histogramTotal = 0;
        std::array<float, ExposureMetering::kHistogramBins> histogram{};
    };
    const ExposureView& ExposureForGame() const { return exposureView_; }
    // Step 6 diagnostic: log every declared resource that did not END the frame at canonical.
    // Logging, not enforcing — each hit is either a mis-declaration or a resource that genuinely
    // needs an epilogue transition, and this is the step that finds them all.
    void ReportOffCanonicalStates();

    void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* res, D3D12_RESOURCE_STATES after);
    // Step 7: a transition whose BEFORE state the caller knows by construction. This is what
    // out-of-graph paths need instead of a tracker: an upload just created the resource in
    // COPY_DEST, the editor pick readback runs after the frame with objectID still a render
    // target. Emitting directly is both correct and the reason the tracker can go away —
    // guessing the before state was its only job.
    static void TransitionExplicit(ID3D12GraphicsCommandList* cl, ID3D12Resource* res,
                                   D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);

    // --- Barrier plan, step 3: transition observation (diagnostic) ---
    //
    // While a log is installed on this thread, Transition() also appends what it was
    // asked to do. The render graph installs one around a converted pass's body so it
    // can diff what the pass DID against what its Prepare REGISTERED — the check that
    // makes the conversion in step 5 safe (a pass may declare X and transition to Y,
    // and nothing else would notice).
    //
    // Thread-local because pass bodies record on worker threads. A pass that fans work
    // out to OTHER threads is not observed there — those transitions are invisible to
    // this, which is why the comparator reports fan-out passes as unverified rather
    // than as clean.
    struct ObservedTransition {
        ID3D12Resource*       resource = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };
    struct TransitionLog {
        ObservedTransition*         entries = nullptr;
        std::atomic<std::uint32_t>* count = nullptr;  // atomic: fan-out workers append concurrently
        std::uint32_t               capacity = 0;
        std::atomic<bool>           overflowed{ false };
    };
    static void SetThreadTransitionLog(TransitionLog* log);
    static TransitionLog* CurrentThreadTransitionLog();

    // Step 7: the compiled barriers belonging to the pass currently recording on this thread.
    //
    // `Transition` claims the entry matching (resource, stateAfter) and emits it. Claiming is by
    // MATCH rather than by a cursor because fan-out passes record from several threads at once and
    // their order is genuinely nondeterministic — a cursor would be a race by construction. Each
    // entry is claimed at most once (`claimed` is atomic), so a body that transitions the same
    // resource to the same state twice gets the second one for free, which is exactly the
    // redundant-transition case the tracker used to swallow.
    struct CompiledBarriers {
        // Grouped by POINT, because a point is the unit that must be emitted atomically: the
        // compile's running state advances past a whole point, so emitting only the entries a
        // body happens to name leaves the model and reality disagreeing — which surfaces as
        // "before state does not match" (D3D12 message 527), not as anything subtle. The first
        // Transition naming ANY entry of a point emits the WHOLE point.
        struct Point {
            const D3D12_RESOURCE_BARRIER* entries = nullptr;
            std::uint32_t                 count = 0;
            std::atomic<bool>             emitted{ false };
        };
        Point*                     points = nullptr;
        std::uint32_t              pointCount = 0;
        std::atomic<std::uint32_t> unmatched{ 0 };  // body wanted something not compiled
        int                        pass = -1;       // RenderPass enum, --barrier-flip-trace only
        // Pass-flow S1: the body used EmitPoint markers. The comparator then skips the benign
        // "INFO extra" direction and the SKIPPED heuristic for this pass — a marker body cannot
        // diverge from the compile by construction and does not feed the observation log.
        std::atomic<bool>          markerUsed{ false };
    };
    static void SetThreadCompiledBarriers(CompiledBarriers* cb);
    static CompiledBarriers* CurrentThreadCompiledBarriers();

    // Pass-flow S1 (docs/render_graph_pass_flow_plan.md): emit the compiled point with the given
    // DECLARATION index wholesale, without naming any resource or state — the marker realizes
    // the dormant ctx.Barrier(cl, point) design from A.1s. The index is absolute (the value of
    // *ctx.usePoint when the Prepare declared the point's uses), so a sub-block inside a shared
    // pass (several objects declare into one pass) never depends on other blocks' tails. Earlier
    // unemitted EMPTY points are swept emitted on the way (the compile ate their barriers);
    // an earlier unemitted NON-empty point, a marker past the end, a double-emitted point, or no
    // compiled barriers installed on this thread are invariant failures — each one is a
    // conversion bug that would otherwise lose or reorder barriers silently.
    void EmitPoint(ID3D12GraphicsCommandList* cl, std::uint32_t point);

    // Barrier-diagnostics artifact for --barrier-cmp / --barrier-flip-trace: appends the line to
    // barrier_diag.log (a documented verdict file; --scene-stress exits through TerminateProcess,
    // so it is flushed per line) and mirrors it into the session log at `level` under
    // render.graph. Nothing goes to the debugger directly any more (logging plan L6).
    static void DiagLog(logging::LogLevel level, const char* line);

    // Carries both the log and the compiled barriers onto a fan-out worker (see TransitionLogScope).
    struct CompiledBarrierScope {
        explicit CompiledBarrierScope(CompiledBarriers* cb) : prev_(CurrentThreadCompiledBarriers())
        {
            if (cb) { SetThreadCompiledBarriers(cb); }
        }
        ~CompiledBarrierScope() { SetThreadCompiledBarriers(prev_); }
        CompiledBarrierScope(const CompiledBarrierScope&) = delete;
        CompiledBarrierScope& operator=(const CompiledBarrierScope&) = delete;
    private:
        CompiledBarriers* prev_ = nullptr;
    };

    // Carries the dispatching thread's log onto a fan-out worker for the duration of a job.
    // Without this a pass that spreads its recording over several threads is invisible to the
    // comparator, and "no complaints" would mean "not observed" rather than "correct".
    //
    // Usage at a dispatch site — capture on the PASS thread, install inside the job:
    //   auto* log = Renderer::CurrentThreadTransitionLog();
    //   auto job = [log, ...](std::size_t i) { Renderer::TransitionLogScope s(log); ... };
    struct TransitionLogScope {
        explicit TransitionLogScope(TransitionLog* log) { SetThreadTransitionLog(log); }
        ~TransitionLogScope() { SetThreadTransitionLog(nullptr); }
        TransitionLogScope(const TransitionLogScope&) = delete;
        TransitionLogScope& operator=(const TransitionLogScope&) = delete;
    };
    void UAVBarrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* res);

    // R4.5c: the device -- its fixed command signatures (DRAW_INDEXED, DRAW, DISPATCH_MESH), the mesh shader tier,
    // the queues and the capabilities (rhi/Device.h).
    rhi::Device& RhiDevice() { return graphicsDevice_; }
    // Texture streaming plan A6: the command signature of the bindless G-buffer indirect draw --
    // {CONSTANT(b0, two dwords), VBV(slot 0), IBV, CBV(b2), DRAW_INDEXED}, kBindlessIndirectCommandBytes
    // per command (root arguments have to come in increasing root-parameter order, which is why the
    // constants lead; the 64-bit addresses then sit on 8-byte offsets) -- built against `mat`'s
    // root signature (root arguments need one) and cached per root-signature object; the cache holds
    // a reference, so a retired root signature's address is never re-keyed to a new object. Null
    // when `mat` is not the GBUFFER_BINDLESS gbuffer_indirect permutation (no root constants at b0 /
    // no CBV at b2).
    ID3D12CommandSignature* GetBindlessIndirectCommandSignature(const Material* mat);
    static constexpr UINT kBindlessIndirectCommandBytes = 72; // 8 + 16 + 16 + 8 + 20, padded to 8
    // Thin ExecuteIndirect wrapper. countBuffer may be null (then all maxCommandCount commands
    // execute). No-op if cl/sig/argBuffer are null.
    void ExecuteIndirect(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig,
                         UINT maxCommandCount, ID3D12Resource* argBuffer, UINT64 argOffset,
                         ID3D12Resource* countBuffer = nullptr, UINT64 countOffset = 0);

    void SetReflectionTextureScale(Math::float2 scale);
    // A batch of setters that each recreate the deferred targets (the graphics levels' apply, docs/scalability_plan.md
    // §4.2: a reflection scale, the ocean's, the DLSS mode, the render scale): between Begin and End a recreation is only
    // noted, and End recreates once if any was. Nests.
    void BeginTargetBatch() { ++targetBatchDepth_; }
    void EndTargetBatch();
    int TargetRecreations() const { return targetRecreations_; } // since the start: the gate counts one per apply
    // Volumetric fog: the froxel cell size in render pixels (8 / 16 / 32). A change recreates the
    // deferred ring (GPU idle), exactly as a reflection-scale or DLSS-mode change does.
    void SetFogGridPixels(UINT pixels);
    UINT GetFogGridPixels() const { return fogGridPixels_; }
    void SetFogGridZ(UINT slices);
    UINT GetFogGridZ() const { return fogGridZ_; }
    // Volumetric clouds: the view trace's resolutions, UE's r.VolumetricRenderTarget.Mode numbers
    // (render::g_cloudTraceMode). A change recreates the deferred ring, as the fog grid does.
    void SetCloudTraceMode(UINT mode);
    UINT GetCloudTraceMode() const { return cloudTraceMode_; }
    void SetReflectionTextureScale(float scale) { SetReflectionTextureScale(Math::float2(scale, scale)); }
    Math::float2 GetReflectionTextureScale() const { return reflectionTextureScale_; }
    UINT GetReflectionTextureWidth() const;
    UINT GetReflectionTextureHeight() const;
    void SetOceanReflectionTextureScale(Math::float2 scale);
    void SetOceanReflectionTextureScale(float scale) { SetOceanReflectionTextureScale(Math::float2(scale, scale)); }
    Math::float2 GetOceanReflectionTextureScale() const { return oceanReflectionTextureScale_; }
    UINT GetOceanReflectionTextureWidth() const;
    UINT GetOceanReflectionTextureHeight() const;
    void SetRenderResolutionScale(float scale);
    void UpdateDlssCameraData(const Camera& camera);
    bool EvaluateDLSS(ID3D12GraphicsCommandList* cl);
    bool IsDlssActive() const;
    bool IsDlssRequestedActive() const;
    // DLSS-split: the Main_DLSS builder's prediction — see DlssHandler::WillEvaluate.
    bool WillEvaluateDlss() const;
    // Debug: freeze the sub-pixel jitter so render-resolution targets stop shimmering in the
    // texture inspector. See DlssHandler::SetJitterPaused for what it costs.
    // The texture inspector's preview request. The UI states it every frame the inspector is open -- in the game half,
    // which with the render thread on (frame.renderThread 1) runs BEFORE this frame's BeginFrame -- into the game's
    // copy; the hand-over (HandOverImGui) moves it to the render half's copy, which the preview pass reads, and empties
    // the game's, so a CLOSED inspector stops the pass. Destroying the targets (a resize, a recreate) drops the render
    // half's copy and bumps their generation; the hand-over drops a game copy stated before it -- the resource may be one
    // of them -- and with it the UI's picture of the old preview target (a GPU hang otherwise: the UI's request held the
    // destroyed target's last reference). `resource` null = nothing to do. See shaders/debug_preview_cs.hlsl for why
    // this exists. (Cleared in BeginFrame until 2026-12-05, after the threaded game half had set it: the preview was
    // blank.)
    struct DebugPreviewRequest
    {
        ID3D12Resource* resource = nullptr;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        float gain = 1.0f;
        bool stretch = false;
        bool showAlpha = false;
    };
    void RequestDebugPreview(const DebugPreviewRequest& req); // the game half, after WaitRenderForGame
    const DebugPreviewRequest& DebugPreviewRequestRef() const { return debugPreviewRequest_; }
    // The number of the newest frame whose preview pass was recorded, 0 = none yet (MCP get_readouts
    // inspectorPreview.frame). The render half writes it, the game half reads it.
    void NoteDebugPreviewRecorded(std::uint64_t frame) { debugPreviewFrame_.store(frame, std::memory_order_relaxed); }
    std::uint64_t DebugPreviewRecordedFrame() const { return debugPreviewFrame_.load(std::memory_order_relaxed); }
    // Builds the requested view into the per-frame scratch slot and hands back its handle.
    D3D12_CPU_DESCRIPTOR_HANDLE MakeDebugPreviewSourceSrv(
        ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc);

    void SetJitterPaused(bool paused);
    bool IsJitterPaused() const;
    bool IsDlssAvailable() const;
    void SetDlssActive(bool active);
    void SetDlssMode(sl::DLSSMode mode);
    sl::DLSSMode GetDlssMode() const { return dlssMode_; }
    D3D12_CPU_DESCRIPTOR_HANDLE GetTonemapSourceSrvCPU() const;
    void BindDescriptorHeaps(ID3D12GraphicsCommandList* cl) const;

    // A per-frame descriptor table: `count` CPU descriptors copied into a fresh block of the frame's shader-visible
    // ring (GetDescAlloc / GetSamplerAlloc), in one CopyDescriptors (Renderer.cpp says why). An empty range is {}.
    GpuDescHandle StageSrvUavRange(const D3D12_CPU_DESCRIPTOR_HANDLE* first, size_t count);
    GpuDescHandle StageSamplerRange(const D3D12_CPU_DESCRIPTOR_HANDLE* first, size_t count);

    GpuDescHandle StageSrvUavTable(std::initializer_list<D3D12_CPU_DESCRIPTOR_HANDLE> src)
    {
        return StageSrvUavRange(src.begin(), src.size());
    }

    template<size_t N>
    GpuDescHandle StageSrvUavTable(const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, N>& src)
    {
        return StageSrvUavRange(src.data(), N);
    }

    template<size_t N>
    GpuDescHandle StageSrvUavTable(const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, N>& src, size_t count)
    {
        return StageSrvUavRange(src.data(), std::min(count, src.size()));
    }

    GpuDescHandle StageSamplerTable(std::initializer_list<D3D12_CPU_DESCRIPTOR_HANDLE> src)
    {
        return StageSamplerRange(src.begin(), src.size());
    }

    template<size_t N>
    GpuDescHandle StageSamplerTable(const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, N>& src)
    {
        return StageSamplerRange(src.data(), N);
    }

    template<size_t N>
    GpuDescHandle StageSamplerTable(const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, N>& src, size_t count)
    {
        return StageSamplerRange(src.data(), std::min(count, src.size()));
    }

private:
    // Texture-inspector preview request, the render half's and the game's; see RequestDebugPreview.
    DebugPreviewRequest debugPreviewRequest_{};
    DebugPreviewRequest debugPreviewRequestGame_{};
    std::uint64_t debugPreviewGameGeneration_ = 0;        // targetGeneration_ when the game copy was stated
    ID3D12Resource* debugPreviewShownGame_ = nullptr;     // the preview target the UI shows with it (dropped with it)
    std::atomic<std::uint64_t> targetGeneration_{ 0 };    // +1 every DestroyDeferredTargets (either thread)
    std::atomic<std::uint64_t> debugPreviewFrame_{ 0 };
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void ApplyPendingResize();
    void CreateSwapChainAndRTVs(UINT width, UINT height);
    void CreateDepthResources(UINT width, UINT height);
    void RefreshCurrentFrameCaches();
    // Async-compute step 1: the one-shot COMPUTE-lane probe (see render::g_computeLaneProbe).
    // Runs at the end of the first BeginFrame that has frame resources, then never again.
    void ProbeComputeLaneOnce();
    // Async-compute step 2: one empty COMPUTE list per frame (see render::g_asyncEmptySubmit), recorded with the frame
    // and submitted by rhi::Frame::Submit.
    ID3D12CommandList* RecordEmptyComputeWork();
    // Async-compute step 5/6: the emission-side queue-legality backstop, called from BOTH places
    // that emit a compiled barrier point (Transition and EmitPoint).
    void CheckCompiledPointOnQueue(ID3D12GraphicsCommandList* cl, const CompiledBarriers::Point& pt, int pass) const;
    // Async-compute step 6: dump one queue's submitted array by debug name (--dump-submit-order).
    static void DumpSubmitOrder(const char* queueName, const std::vector<ID3D12CommandList*>& lists);
    std::pair<UINT, UINT> ComputeScaledTextureSize(UINT referenceWidth, UINT referenceHeight, Math::float2 scale) const;
    std::pair<UINT, UINT> ComputeReflectionTextureSize(UINT referenceWidth, UINT referenceHeight) const;
    void ResetObjectIdPickState();
    void RecreateDeferredTargets();
    void UpdateRenderResolutionFromScale();


private:
    // See BeginListStats. One heap and one readback buffer, slot-major: frame slot f owns queries
    // [f * kListStatsPerFrame, (f + 1) * kListStatsPerFrame), read at BeginFrame after that slot's
    // fence -- which is the only moment its resolves are known to have landed.
    static constexpr uint32_t kListStatsPerFrame = 1024;
    void EnsureListStats();
    void ResolveListStats(ID3D12GraphicsCommandList* cl);
    void PublishListStats(uint32_t slot);
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> listStatsHeap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> listStatsReadback_;
    bool listStatsFailed_ = false;
    uint32_t listStatsSlot_ = 0;                    // the frame slot being recorded
    std::atomic<uint32_t> listStatsNext_{ 0 };      // queries handed out in that slot
    std::array<uint32_t, render::kFrameCount> listStatsUsed_{};  // per slot, frozen at BeginFrame
    std::array<bool, render::kFrameCount> listStatsArmed_{};     // the slot's queries were recorded
    std::vector<std::array<char, 48>> listStatsNames_; // [slot * kListStatsPerFrame + i]

    // R4.5e: the submission timeline, the per-slot segments, the cross-queue signals and the queues' half of a frame
    // (FrameSubmit, Submit) are rhi::Frame's (frame_).

    // Per-frame deferred render targets + their CPU descriptor heaps
    std::unique_ptr<RenderTargetManager> rtManager_; // R23.2: made in Renderer(), where the member stood

    // OS / dimensions
    HWND  hWnd_ = nullptr;
    UINT  width_ = 1600;
    UINT  height_ = 900;
    // The size WM_SIZE asked for, width in the high 32 bits: written by the window's thread (the game half pumps the
    // messages), taken by BeginFrame on the render thread -- one atomic word, so the two halves of a size never mix.
    std::atomic<std::uint64_t> pendingResize_{ 0 };
    float renderResolutionScale_ = 1.0f;
    UINT  renderWidth_ = width_;
    UINT  renderHeight_ = height_;

    Microsoft::WRL::ComPtr<ID3D12Resource> objectIdReadback_; // the object-id channel's pick (render::kObjectIdChannel)
    UINT objectIdPickX_ = 0;
    UINT objectIdPickY_ = 0;
    // The result and its flag are atomic: the gizmo asks every frame from the game half (ConsumeObjectIdPick) while
    // the render thread may be resolving it (plan G8b).
    std::atomic<uint32_t> objectIdPickResult_{0};
    bool objectIdPickRequested_ = false;
    bool objectIdPickInFlight_ = false;
    std::atomic<bool> objectIdPickResultValid_{false};

    // Reflection targets (this and the ocean's below) as a fraction of the RENDER resolution.
    Math::float2 reflectionTextureScale_ = Math::float2(0.5f, 0.5f);
    UINT fogGridPixels_ = render::kFogGridPixels; // volumetric fog cell size the CURRENT ring was built with
    UINT fogGridZ_ = render::kFogGridZ;           // ... and its slice count
    UINT cloudTraceMode_ = 1u;                    // the cloud trace mode the CURRENT ring was built with
    UINT reflectionTextureWidth_ = 1;
    UINT reflectionTextureHeight_ = 1;
    Math::float2 oceanReflectionTextureScale_ = Math::float2(0.5f, 0.5f);
    int targetBatchDepth_ = 0;          // BeginTargetBatch / EndTargetBatch
    bool targetBatchPending_ = false;   // a recreation noted inside the batch
    int targetRecreations_ = 0;
    UINT oceanReflectionTextureWidth_ = 1;
    UINT oceanReflectionTextureHeight_ = 1;

    bool wireframeMode_ = false;
    ExposureView exposureView_; // G8b: ExposureForGame, written at the hand-over

    float fps_ = 0.0f;
    float fpsAlpha_ = 0.99f; // exponential smoothing: 0..1 (higher is smoother)

    bool     shaderHotReloadEnabled_ = true;
    float    shaderWatchIntervalSec_ = 1.0f; // once per second
    float    shaderWatchAccumSec_ = 0.0f;
    bool     materialsHotReloaded_ = false;
    bool     rasterBindlessApplied_ = true;  // A6: render::g_rasterBindless as the material PSOs were last built

    // D3D12 core (device/queue), presentation surface, frame pacing
    bool computeLaneProbed_ = false;  // async-compute step 1: the probe runs at most once

    rhi::Device                       graphicsDevice_;
    SwapchainManager                  swapchain_;
    // R4.5d: the frame's synchronization (FrameScheduler, the RHI road, the tickets, the hand-over) -- after the
    // device it holds, destroyed before it.
    std::unique_ptr<rhi::Frame>       frame_; // R23.3: made in Renderer() with graphicsDevice_, where the member stood

    UINT                              currentFrameIndex_ = 0;                   // 0..render::kFrameCount-1
    UINT                              lastPresentedIndex_ = 0;                  // backbuffer last shown (screenshots)
    FrameResource*                    currentFrameResource_ = nullptr;
    render::DirectPassInputs          directInputs_{};                          // R4.4, see DirectInputs
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> vsmDummyHeap_;                 // Step 24b: inert VSM stand-in SRVs
    D3D12_CPU_DESCRIPTOR_HANDLE       vsmDummyBufferSrv_{};                     // null StructuredBuffer<uint> (t7/t9)
    D3D12_CPU_DESCRIPTOR_HANDLE       vsmDummyTexSrv_{};                        // null Texture2D (t8/t10)
    D3D12_CPU_DESCRIPTOR_HANDLE       nullMaterialTexSrv_{};                    // null Texture2D RGBA8 (G-buffer t0..t2)
    void EnsureVsmDummySrvs();                                                  // lazily create the three null SRVs
    // The passes that ask for these record on WORKER lists in parallel: two of them used to find the heap missing at the
    // same frame and both create it, the second CreateDescriptorHeap writing over the first through GetAddressOf()
    // without a Release -- the one "Live ID3D12DescriptorHeap ... VSM.DummySrvs" at exit, only now and then (it took
    // two passes racing on frame 1). Ready flag + lock, double-checked.
    std::atomic<bool>                 vsmDummyReady_{ false };
    std::mutex                        vsmDummyMtx_;
    static constexpr UINT             kFrameShaderVisibleHeapCount_ = 2;
    std::array<ID3D12DescriptorHeap*, kFrameShaderVisibleHeapCount_> currentFrameDescriptorHeaps_{};
    UINT                              currentFrameDescriptorHeapCount_ = 0;

    // Step 6/7: resource -> {canonical resting state, where the last compile left it}. This is ALL
    // the cross-frame resource-state the engine keeps now — one value per resource, written once
    // per frame by the single-threaded barrier compile. It replaced ResourceStateTracker's global
    // map, its per-command-list first-use/current maps, its per-thread lanes and its submit-time
    // barrier stitching.
    CanonicalStateRegistry canonicalStates_;
    // Reused by the frame-end check so the diagnostic does not allocate per frame.
    std::vector<std::pair<ID3D12Resource*, CanonicalStateRegistry::Entry>> canonicalScratch_;
    // Per-name high-water mark of live entries: a leak is growth PAST it, not a steady count.
    std::vector<std::pair<std::string, int>> canonicalNetScratch_;
    // MUST stay declared after canonicalStates_: ~ExposureMetering undeclares its buffers, and
    // members are destroyed in reverse declaration order, so this has to go first. Shutdown()
    // releases it explicitly anyway; this ordering only covers the path where Shutdown never ran.
    ExposureMetering exposureMetering_;
    robin_hood::unordered_map<std::string, int> canonicalNetPeak_;
    // --canonical-check reports STATE every frame; a line identical to one already written is
    // dropped so a standing condition does not bury the log (3779 lines, 7 distinct, in an
    // 8-second run). Keyed on the formatted text so any moving number still gets through; capped,
    // and past the cap everything prints again ("say too much", never "go quiet"). Scoped to this
    // subsystem on purpose — it is a bounded per-key cache, not a global dedupe table.
    void CanonicalLogOnce(logging::LogLevel level, const char* line);
    std::unordered_set<std::string> canonicalSeen_;
    unsigned canonicalLastDrift_ = ~0u;    // summary prints on change only — see the note there
    unsigned canonicalLastDeclared_ = ~0u;

    // A6: bindless G-buffer command signatures per root signature (see getter).
    struct BindlessCmdSig { ComPtr<ID3D12RootSignature> rs; ComPtr<ID3D12CommandSignature> sig; };
    std::unordered_map<ID3D12RootSignature*, BindlessCmdSig> bindlessCmdSigs_;
    std::mutex bindlessCmdSigMtx_; // the G-buffer passes record on worker lists

    // Streamline / DLSS integration
    sl::DLSSMode dlssMode_; // eBalanced, set in Renderer() (R23.2: the enum is only declared here)
    std::unique_ptr<DlssHandler> dlssHandler_;
    std::unique_ptr<streaming::TextureStreaming> textureStreaming_; // A2; created with the device
    render::BindlessHeap bindlessHeap_;                             // A6; created with the device, before the frame rings
    bool streamlineInitialized_ = false;
    bool shutdown_ = false;

    void UpdateDlssSettings();
    void AllocateDlssResourcesIfNeeded();


    // R4.1: the managers (RenderServices.h), where they stood as members -- constructed with the renderer, destroyed
    // after imgui_ and before bindlessHeap_.
    std::unique_ptr<RenderServices> services_;
    // R4.3: the UI's renderer, where the ImGui layer stood -- destroyed first of the renderer's members, as it was.
    std::unique_ptr<ui::ImGuiRenderer> imgui_;

    friend class DlssHandler;
};
