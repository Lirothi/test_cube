#pragma once

#include "core/profiling/Profiler.h"

namespace ProfilerScopes {

// App
extern const Profiler::ScopeNameKey kWholeCycle;
extern const Profiler::ScopeNameKey kWinMessages;
// The stretch between the message pump and AppController::Tick used to be unattributed on the
// timeline — three calls with no scopes of their own.
extern const Profiler::ScopeNameKey kBeginImGuiFrame;
extern const Profiler::ScopeNameKey kProfilerTick;
extern const Profiler::ScopeNameKey kRendererTick;
extern const Profiler::ScopeNameKey kAppControllerTick;
extern const Profiler::ScopeNameKey kBuildDeveloperWindow;
extern const Profiler::ScopeNameKey kTextureDebugViewerDraw;

// Editor
extern const Profiler::ScopeNameKey kEditorDraw;
extern const Profiler::ScopeNameKey kEditorAssetRegistryPoll;
extern const Profiler::ScopeNameKey kEditorSyncSceneSelection;
extern const Profiler::ScopeNameKey kEditorPanelStateSync;
extern const Profiler::ScopeNameKey kEditorPanelStateCapture;
extern const Profiler::ScopeNameKey kEditorPanelStateBuildJson;
extern const Profiler::ScopeNameKey kEditorPanelStateSave;
extern const Profiler::ScopeNameKey kAssetRegistryRefresh;
extern const Profiler::ScopeNameKey kAssetRegistryHasChangedOnDisk;
extern const Profiler::ScopeNameKey kContentBrowserDraw;
extern const Profiler::ScopeNameKey kContentBrowserDrawSources;
extern const Profiler::ScopeNameKey kContentBrowserBuildVisibleEntries;
extern const Profiler::ScopeNameKey kContentBrowserDrawAssetView;
extern const Profiler::ScopeNameKey kAssetThumbnailRequest;
extern const Profiler::ScopeNameKey kAssetThumbnailPreflight;
extern const Profiler::ScopeNameKey kAssetThumbnailCommitPreflight;
extern const Profiler::ScopeNameKey kAssetThumbnailProcessPending;
extern const Profiler::ScopeNameKey kSceneOutlinerDraw;
extern const Profiler::ScopeNameKey kInspectorDraw;
extern const Profiler::ScopeNameKey kCommandHistoryDraw;
extern const Profiler::ScopeNameKey kViewportGizmoUpdate;
extern const Profiler::ScopeNameKey kEditorCommandExecute;
extern const Profiler::ScopeNameKey kEditorCommandUndo;
extern const Profiler::ScopeNameKey kEditorCommandRedo;
extern const Profiler::ScopeNameKey kEditorCommandMoveTo;

// Material
extern const Profiler::ScopeNameKey kMaterialFSProbe;

// Renderer
extern const Profiler::ScopeNameKey kRendererWaitForFrame;
extern const Profiler::ScopeNameKey kRendererBeginFrame;
extern const Profiler::ScopeNameKey kRendererBeginThreadCommandList;
extern const Profiler::ScopeNameKey kRendererEndThreadCommandList;
extern const Profiler::ScopeNameKey kRendererEndThreadCommandBundle;
extern const Profiler::ScopeNameKey kRendererExecuteTimelineAndPresent;
extern const Profiler::ScopeNameKey kRendererTransition;

// Scene
extern const Profiler::ScopeNameKey kSceneTick;
extern const Profiler::ScopeNameKey kSceneTickPointLights;
extern const Profiler::ScopeNameKey kSceneTickObjects;
extern const Profiler::ScopeNameKey kSceneTickPostObjects;
extern const Profiler::ScopeNameKey kSceneTickBuoyancy;
extern const Profiler::ScopeNameKey kSceneTickPhysics;
extern const Profiler::ScopeNameKey kRaceTick;
extern const Profiler::ScopeNameKey kRaceSound;
extern const Profiler::ScopeNameKey kPhysicsStep;
extern const Profiler::ScopeNameKey kPhysicsSyncPoses;
extern const Profiler::ScopeNameKey kPhysicsWaitStep;
extern const Profiler::ScopeNameKey kPhysicsAfterStep;
extern const Profiler::ScopeNameKey kShadowGpuUpdate;
extern const Profiler::ScopeNameKey kShadowGpuCasterMeta;
extern const Profiler::ScopeNameKey kSceneRenderLightCache;
extern const Profiler::ScopeNameKey kSceneRenderPolls;
extern const Profiler::ScopeNameKey kSceneTickWind;
extern const Profiler::ScopeNameKey kSceneRender;
extern const Profiler::ScopeNameKey kSceneSync; // game thread plan G1: the hand-over
extern const Profiler::ScopeNameKey kSceneSyncObjects; // G4: the objects' part of it
extern const Profiler::ScopeNameKey kImGuiEndFrame;    // G6: ImGui::Render + the draw lists' snapshot
extern const Profiler::ScopeNameKey kGameSimulate;     // G8: the game half's frame before it waits for the render thread
extern const Profiler::ScopeNameKey kRenderThreadWait; // G8: the game thread waiting for the render thread's frame
extern const Profiler::ScopeNameKey kRenderThreadFrame; // G8: the render thread's frame
extern const Profiler::ScopeNameKey kGameHandOver;     // G8: with a render thread, the frame start's upkeep and Sync
extern const Profiler::ScopeNameKey kRhiThreadOp;      // G10b: one queue operation on the RHI thread (a frame's submit)
extern const Profiler::ScopeNameKey kRhiThreadWait;    // G10b: a thread waiting for the RHI thread's ops
extern const Profiler::ScopeNameKey kGameParkRender;   // G8b: threading::WaitRenderForGame parking the render thread
extern const Profiler::ScopeNameKey kGpuIdleWait;      // R16.10: Renderer::WaitForPreviousFrame, from any thread
extern const Profiler::ScopeNameKey kPassPrologueClear;
extern const Profiler::ScopeNameKey kPassTextureStreaming;
extern const Profiler::ScopeNameKey kPassObjectCompute;
extern const Profiler::ScopeNameKey kPassGpuInstanceCompute;
extern const Profiler::ScopeNameKey kPassShoreWetness;
extern const Profiler::ScopeNameKey kPassOceanReadback;
extern const Profiler::ScopeNameKey kAsyncEmptySubmit; // step 3: populates the second GPU track
extern const Profiler::ScopeNameKey kPassShadowCull;
extern const Profiler::ScopeNameKey kPassVsmPageRequest;
extern const Profiler::ScopeNameKey kPassVsmPageRender;
// Sub-scope of Pass_VsmPageRender: the per-page instance cull / draw-arg setup compute (splits the
// pass's cull cost from its rasterization cost — they scale with different things).
extern const Profiler::ScopeNameKey kVsmPageSetup;
// A caster-set REBUILD. It resizes casterLod_, which reads as a LOD change, which sets VSM's
// forceAll -- so one rebuild costs a full page-pool re-render. If it shows up per frame in a
// trace, that is the bug, and without this scope it is invisible: the cost lands in
// Pass_VsmPageRender's draws, nowhere near the call that caused it.
extern const Profiler::ScopeNameKey kShadowCastersRebuild;
// Sub-scope: the spatial scatter cull (clear + scatter) that feeds the clipmap pages.
extern const Profiler::ScopeNameKey kVsmPageScatter;
extern const Profiler::ScopeNameKey kVsmHzbBuild;   // occlusion plan S5b.2: the pool pyramid after pass A
extern const Profiler::ScopeNameKey kVsmHzbPost;    // occlusion plan S5b.2: the deferred-pair retest + setup B
extern const Profiler::ScopeNameKey kVsmPageDrawB;  // occlusion plan S5b.2: pass B into the pages
extern const Profiler::ScopeNameKey kVsmTessyCull;  // Tessy N3: the cluster cull of the setup's runs
extern const Profiler::ScopeNameKey kVsmTessyDraw;  // Tessy N3: the surviving clusters into the pages
extern const Profiler::ScopeNameKey kPassCSM;
// S15 (SDSM): the depth reduction that produces this frame's partitions, and the depth pass that
// draws them. Separate scopes rather than one, because the acceptance criterion is a SUM against
// Legacy's Pass_CSM + Pass_ShadowCull and a sum whose terms are invisible cannot be argued with.
extern const Profiler::ScopeNameKey kPassSdsmAnalyze;
extern const Profiler::ScopeNameKey kPassSdsmShadow;
extern const Profiler::ScopeNameKey kPassSdsmMoments; // S16: depth -> EVSM4 moments
extern const Profiler::ScopeNameKey kPassCsmHzb;         // occlusion plan S5b
extern const Profiler::ScopeNameKey kPassShadowCullPost; // occlusion plan S5b
extern const Profiler::ScopeNameKey kPassCSMPost;        // occlusion plan S5b
extern const Profiler::ScopeNameKey kPassHzbA;           // occlusion plan S5: the pyramid of pass A's depth
extern const Profiler::ScopeNameKey kPassCamCullPost;    // occlusion plan S5: the deferred retest
extern const Profiler::ScopeNameKey kPassGBufferB;       // occlusion plan S5: pass B into the G-buffer
extern const Profiler::ScopeNameKey kPassShoreDepth;
extern const Profiler::ScopeNameKey kPassGBuffer;
extern const Profiler::ScopeNameKey kPassGtao;
extern const Profiler::ScopeNameKey kPassSkyDistant;
extern const Profiler::ScopeNameKey kPassSkyEnvironment;
extern const Profiler::ScopeNameKey kPassSkyAerial;
extern const Profiler::ScopeNameKey kPassSkyView;
extern const Profiler::ScopeNameKey kPassSkyAtmosphereLuts;
extern const Profiler::ScopeNameKey kPassCloudNoise;    // plan C1: the noise set (seed-dirty)
extern const Profiler::ScopeNameKey kPassSkyMoon;       // time-of-day N1: the moon's albedo + normal (once)
extern const Profiler::ScopeNameKey kPassSkyNight;      // time-of-day N2: the Milky Way's map (once)
extern const Profiler::ScopeNameKey kPassCloudShadow;   // plan C3: the cloud shadow map
extern const Profiler::ScopeNameKey kPassCloudTrace;    // plan C2: the half-res march + resolve
extern const Profiler::ScopeNameKey kCloudTraceMarch;   // ... its march dispatch
extern const Profiler::ScopeNameKey kCloudCapture;      // plan C4: the clouds composited into the sky environment (inside Pass_SkyEnvironment)
extern const Profiler::ScopeNameKey kCloudTraceTemporal; // ... and its temporal resolve
extern const Profiler::ScopeNameKey kPassVolumetricFog; // plan part A: the froxel volume
extern const Profiler::ScopeNameKey kPassLightShafts;   // plan A7: UE LightShaftBloom (5 dispatches)
extern const Profiler::ScopeNameKey kFogScatter;        // ... its per-cell lighting dispatch
extern const Profiler::ScopeNameKey kFogIntegrate;      // ... and the front-to-back integration
extern const Profiler::ScopeNameKey kPassHzb;
extern const Profiler::ScopeNameKey kPassOcclusionQueries; // occlusion plan S3a
extern const Profiler::ScopeNameKey kPassVisTest;          // occlusion plan S3b
extern const Profiler::ScopeNameKey kGBufferIndirect;      // occlusion plan S4 (CPU record + GPU)
extern const Profiler::ScopeNameKey kGBufferTessy;         // Tessy N5: the camera's clusters inside GBuffer_Indirect
extern const Profiler::ScopeNameKey kTessyCameraCull;      // Tessy N5 / the cluster view: the camera row's cluster cull
extern const Profiler::ScopeNameKey kVsmWaterMask;         // the page request's mask: which clipmap pages a caster's box touches
// The page request's parts (Pass_VsmPageRequest): last frame's marks cleared, the pixels' marks, the allocation (remap,
// touch, free list, map), the pages' rects per view, the clipmap's fallback pointers, the debug sample's copy.
extern const Profiler::ScopeNameKey kVsmRequestClear;
extern const Profiler::ScopeNameKey kVsmRequestMark;
extern const Profiler::ScopeNameKey kVsmRequestAlloc;
extern const Profiler::ScopeNameKey kVsmRequestBounds;
extern const Profiler::ScopeNameKey kVsmRequestPropagate;
extern const Profiler::ScopeNameKey kVsmRequestReadback;
extern const Profiler::ScopeNameKey kShadowCullClear;      // Pass_ShadowCull: the view rows' args seeded
extern const Profiler::ScopeNameKey kShadowCullCasters;    // ... and every (caster, view row) pair tested
extern const Profiler::ScopeNameKey kTessyCameraPost;      // Tessy N5: the deferred camera clusters' retest (pass B)
extern const Profiler::ScopeNameKey kTessySunCull;         // tessy.sdsm: the SDSM partitions' cluster cull (Main_SdsmCull)
extern const Profiler::ScopeNameKey kTessySunDraw;         // tessy.sdsm: a partition's cluster draw (Main_SdsmShadow)
extern const Profiler::ScopeNameKey kPassBloom;
extern const Profiler::ScopeNameKey kPassBloomConv;
extern const Profiler::ScopeNameKey kPassLighting;
extern const Profiler::ScopeNameKey kPassSpotShadow;
extern const Profiler::ScopeNameKey kPassPointShadow;
extern const Profiler::ScopeNameKey kPassLocalShadowCache; // local-light plan S7
extern const Profiler::ScopeNameKey kSpotShadowPerLight;
extern const Profiler::ScopeNameKey kPassSpotLights;
extern const Profiler::ScopeNameKey kPassPointLights;
extern const Profiler::ScopeNameKey kPassSkybox;
extern const Profiler::ScopeNameKey kPassBuildAS;
extern const Profiler::ScopeNameKey kPassReflectionSource;
extern const Profiler::ScopeNameKey kPassRTTrace;
extern const Profiler::ScopeNameKey kPassSkyVis; // plan S: the RT sky visibility
extern const Profiler::ScopeNameKey kSkyVisTrace;      // ...its rays (GPU, inside Pass_SkyVis)
extern const Profiler::ScopeNameKey kSkyVisAccumulate; // ...its spatial step and history (GPU, inside Pass_SkyVis)
extern const Profiler::ScopeNameKey kBloomConvFlares;   // the FFT bloom's steps (GPU, inside Pass_BloomConv): the flares' build
extern const Profiler::ScopeNameKey kBloomConvSetup;    // ...the scene into the grid
extern const Profiler::ScopeNameKey kBloomConvForward;  // ...its transform
extern const Profiler::ScopeNameKey kBloomConvMultiply; // ...times the kernel's spectrum
extern const Profiler::ScopeNameKey kBloomConvInverse;  // ...back
extern const Profiler::ScopeNameKey kBloomConvResolve;  // ...into the bloom target
extern const Profiler::ScopeNameKey kBloomConvComposite; // ...the flares and the sun glare onto it
extern const Profiler::ScopeNameKey kPassSkyOcclusionMap;    // plan S's fallback: the world drawn from above
extern const Profiler::ScopeNameKey kPassSkyOcclusionReduce; // ...reduced into its two levels
extern const Profiler::ScopeNameKey kPassSkyVisFallback;     // ...and traced into the sky visibility
extern const Profiler::ScopeNameKey kPassGiTrace;  // plan D: the GI probe volume's rays
extern const Profiler::ScopeNameKey kPassGiUpdate; // plan D: ...blended into its atlases
extern const Profiler::ScopeNameKey kPassGiTraceFar;  // plan D: the far cascade's rays (GPU, inside Main_GiTrace)
extern const Profiler::ScopeNameKey kPassGiUpdateFar; // plan D: ...and its blend (GPU, inside Main_GiUpdate)
extern const Profiler::ScopeNameKey kPassGiUsage;     // plan D: the probes the screen reads (GPU, head of Main_GiTrace)
extern const Profiler::ScopeNameKey kPassLightGrid;         // light grid L1: the cells' lists of lamps
extern const Profiler::ScopeNameKey kPassLightGridVerify;   // ...every pixel's lamps looked up in its cell (lights.gridVerify)
extern const Profiler::ScopeNameKey kPassLightGridCounters; // ...its counters copied back and zeroed
extern const Profiler::ScopeNameKey kPassLightGridDebug;    // ...the heat map (lights.gridDebug)
extern const Profiler::ScopeNameKey kLightGridWorld;        // light grid L8: the world grid's key, rebuild, upload (CPU)
extern const Profiler::ScopeNameKey kPassRTResolve;
extern const Profiler::ScopeNameKey kPassReflectionTemporal;
extern const Profiler::ScopeNameKey kWaterReflectionTemporal; // the water reflection's resolve (inside Main_WaterReflection)
extern const Profiler::ScopeNameKey kPassReflectionBlur;
extern const Profiler::ScopeNameKey kPassCompose;
extern const Profiler::ScopeNameKey kPassRTDebug;
extern const Profiler::ScopeNameKey kPassGlassReflGbuffer;
extern const Profiler::ScopeNameKey kPassGlassReflections;
extern const Profiler::ScopeNameKey kPassTransparent;
extern const Profiler::ScopeNameKey kPassWaterReflection;  // Main_WaterReflection (ocean G-buffer plan S3/S4)
extern const Profiler::ScopeNameKey kWaterReflectionTrace; // its ssr_cs dispatch
extern const Profiler::ScopeNameKey kWaterComposite;       // its composite into scene colour
extern const Profiler::ScopeNameKey kPassDebugDraw;
extern const Profiler::ScopeNameKey kPassExposureMetering;
extern const Profiler::ScopeNameKey kPassTonemap;
extern const Profiler::ScopeNameKey kPassDlss;
// P8C-2s: the three things Pass_Tonemap does AFTER the DLSS evaluate, none of which had a scope --
// so they read as an unnamed hole at the end of the pass, which is exactly how they were found.
// The bloom is already covered by kPassBloom / kPassBloomConv; these are the rest of it.
extern const Profiler::ScopeNameKey kTonemapCurve;
extern const Profiler::ScopeNameKey kTonemapFxaa;
extern const Profiler::ScopeNameKey kTonemapResolve;
// P8C-2s: and the CPU side of the same region, which is the one that was actually unnamed. The
// bloom is RECORDED inside Pass_Tonemap -- kernel resample, six FFT dispatches, the resolve and
// the flares, each staging descriptors and allocating a constant buffer -- so on the CPU timeline
// it is a wide unlabelled block sitting after DLSS::Evaluate returns.
extern const Profiler::ScopeNameKey kTonemapBloomRecord;
extern const Profiler::ScopeNameKey kTonemapCurveRecord;
extern const Profiler::ScopeNameKey kTonemapTailRecord;
// P8C-2y: inside the bloom recording, so an optimisation has something to aim at.
extern const Profiler::ScopeNameKey kBloomRecKernel;
extern const Profiler::ScopeNameKey kBloomRecFft;
extern const Profiler::ScopeNameKey kBloomRecResolve;
extern const Profiler::ScopeNameKey kBloomRecFlares;
extern const Profiler::ScopeNameKey kPassDebug;
extern const Profiler::ScopeNameKey kFrameAsyncWait;
extern const Profiler::ScopeNameKey kPassOverlay;
extern const Profiler::ScopeNameKey kOverlayAsyncWait;
extern const Profiler::ScopeNameKey kRenderObjectBatchAsync;
extern const Profiler::ScopeNameKey kCSMPerCascade;
extern const Profiler::ScopeNameKey kRenderObjectBatchGpu;
extern const Profiler::ScopeNameKey kGBufferDriver;
// Bundle execution. A bundle CANNOT carry a timestamp query (D3D12 forbids queries in bundles),
// and the bundles are appended to the driver list at GATHER time — after the pass body already
// closed its own scope. So all bundled geometry executed inside the driver list but outside every
// scope, and read as an 82 us HOLE in the GPU trace on 122 of 123 frames. This brackets the
// ExecuteBundle calls on the driver list, which is the one place a query is legal.
extern const Profiler::ScopeNameKey kExecuteBundles;
// The editor's missing-asset scan. It was unscoped, and a trace of an inspector stall showed
// 930 ms of a 946 ms frame inside EditorController::Draw with nothing named — this is why.
extern const Profiler::ScopeNameKey kEditorAssetErrorsScan;
// The ocean SURFACE draw. One fixed scope on the one object that dominates the transparent
// batch (measured: 88% of it, ~14% of the GPU frame), so the split is visible in every trace
// at no cost — instead of a general per-object mechanism that cost 17% of the frame to run.
extern const Profiler::ScopeNameKey kOceanSurface;

extern const Profiler::ScopeNameKey kTransparentDriver;
extern const Profiler::ScopeNameKey kOceanRender;
extern const Profiler::ScopeNameKey kOceanSurfSim;
extern const Profiler::ScopeNameKey kOceanWake;
extern const Profiler::ScopeNameKey kOceanWaterMask; // Main_WaterMask: the hulls' lids into the crossings the surface reads
extern const Profiler::ScopeNameKey kPrepareTransparentBuckets;
extern const Profiler::ScopeNameKey kAddPass;
extern const Profiler::ScopeNameKey kPrepareViews;
extern const Profiler::ScopeNameKey kPrepareViewsSetup;
extern const Profiler::ScopeNameKey kPrepareViewsBuildList;
extern const Profiler::ScopeNameKey kPrepareQueue;
extern const Profiler::ScopeNameKey kPrepareMainView;
extern const Profiler::ScopeNameKey kPrepareViewsDispatch;
extern const Profiler::ScopeNameKey kPrepareViewsJoin;
extern const Profiler::ScopeNameKey kUpdateCascades;
// Scene::Render between PrepareViews and the graph's first AddPass -- 0.54 ms a frame with no scope in it (owner's
// trace 2026-10-21, wind_test Release: a third of the main thread's cycle).
extern const Profiler::ScopeNameKey kRefreshCasterLods;
extern const Profiler::ScopeNameKey kRefreshCasterLodsWalk;    // the receiver LOD per caster slot
extern const Profiler::ScopeNameKey kRefreshCasterLodsUpload;  // the LOD tables into the ring (+ S7 movable bit)
extern const Profiler::ScopeNameKey kRefreshCasterLodsGroups;  // the virtual-group bases
extern const Profiler::ScopeNameKey kSceneEditorSelection;
extern const Profiler::ScopeNameKey kSceneShadowViewUpload;
extern const Profiler::ScopeNameKey kSceneSdsmFrameParams;
extern const Profiler::ScopeNameKey kSceneRendererEnsureResources;
extern const Profiler::ScopeNameKey kSceneRendererDecideFrame;
extern const Profiler::ScopeNameKey kTextureStreamingTick;
extern const Profiler::ScopeNameKey kTextureStreamingApply;     // the manager's stage 0 / final stage
extern const Profiler::ScopeNameKey kTextureStreamingSnapshot;
extern const Profiler::ScopeNameKey kTextureStreamingBounds;
extern const Profiler::ScopeNameKey kSceneRendererGraphSetup;
extern const Profiler::ScopeNameKey kSelectShadowedSpots;
extern const Profiler::ScopeNameKey kSelectShadowedPoints;
extern const Profiler::ScopeNameKey kSceneRenderQueueBucketize;
extern const Profiler::ScopeNameKey kSceneRenderQueueBucketizeCull;
extern const Profiler::ScopeNameKey kSceneRenderQueueCull;
extern const Profiler::ScopeNameKey kSceneRenderQueueSelectLods;
extern const Profiler::ScopeNameKey kSceneRenderQueueSortOpaque;
extern const Profiler::ScopeNameKey kSceneRenderQueueSortTransparent;

// DLSS/Streamline evaluate breakdown (diagnostic).
extern const Profiler::ScopeNameKey kDlssEvaluate;
extern const Profiler::ScopeNameKey kDlssSetTagsOptions;
extern const Profiler::ScopeNameKey kDlssEvaluateFeature;
extern const Profiler::ScopeNameKey kSceneRenderQueueBuildInstancedBatchesForBucket;

// TextManager
extern const Profiler::ScopeNameKey kTextManagerBuild;
extern const Profiler::ScopeNameKey kTextManagerDraw;
extern const Profiler::ScopeNameKey kTextManagerAddText;
extern const Profiler::ScopeNameKey kTextManagerBuildGlyphRun;
extern const Profiler::ScopeNameKey kTextManagerEmitImmediate;

// RenderGraph
extern const Profiler::ScopeNameKey kRenderGraphExecute;
extern const Profiler::ScopeNameKey kRenderGraphExecuteParallel;
// Barrier plan step 7: the two-phase prologue. Both are SERIAL by construction (see
// RenderGraph::RunPrepares / CompileBarriers) and run before any body records, so they are the
// one piece of the design that could become a bottleneck without showing up anywhere else.
//
// DO NOT ADD THESE TWO TOGETHER. `CompileBarriers` is called from the tail of `RunPrepares`, so
// the Prepares row is INCLUSIVE of the CompileBarriers row — `Prepares` alone is the whole
// prologue. (Summing them once turned a 0.012 ms cost into a reported 0.022 ms.)
extern const Profiler::ScopeNameKey kRenderGraphPrepares;
extern const Profiler::ScopeNameKey kRenderGraphCompileBarriers;

//Service
extern const Profiler::ScopeNameKey kService1;
extern const Profiler::ScopeNameKey kService2;
extern const Profiler::ScopeNameKey kService3;
extern const Profiler::ScopeNameKey kService4;

} // namespace ProfilerScopes

