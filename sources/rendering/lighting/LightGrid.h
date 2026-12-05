#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "core/math/Math.h"
#include "rendering/core/RenderConstants.h"
#include "rhi/ResourceDeclarations.h"

class Renderer;
class Material;
class MaterialManager;

// The light grid (docs/light_grid_plan.md, step L1): UE's LightGridInjection -- the camera's froxels, `pixels` a side by
// `slices` in depth, each a list of the lamps whose reach touches it, built on the GPU at the frame's start
// (Main_LightGrid, shaders/light_grid_cs.hlsl) and read by the passes that light a pixel with the lamps
// (shaders/light_grid.hlsli). This class owns what the grid is made of: the cells' headers and the list, the counters
// the build and its verify pass add into, their readback, the pipelines, and the record of the frame the grid was built
// for (FrameParams: the camera, the slices, the lamps' counts) -- the scene renderer computes that record
// (SceneRenderer_Lighting.cpp: it owns the slices' function), registers the passes and records their dispatches from
// this class's pipelines, views and constants. What the grid needs of the renderer comes in a Host, so this file reaches
// no hub header (rendering/core/Renderer.h: tools/arch_reach_limits.txt; the plan's "Где живёт").
//
// Lifetime: the buffers are written and read by the GPU inside one frame, on the graphics queue, so they have no ring;
// a new size (the render resolution, lights.gridPixels / gridZ / gridBudget) retires the old ones (render::deferred) at
// the frame's reconcile. The counters' readback has a slot a frame in flight, each with its frame's number.
class LightGrid
{
public:
    static constexpr std::uint32_t kCounterCount = 16u; // shaders/shared/light_grid.h LIGHT_GRID_COUNTER_COUNT
    // Where the cells and the list rest: read by compute (the verify pass, the heat map) and, from L2, by pixel shaders.
    static constexpr D3D12_RESOURCE_STATES kListRest =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // The counters rest as a UAV: the build, the verify pass (and later the consumers) add into them; only
    // Main_LightGridCounters takes them away -- to copy them, then to zero them.
    static constexpr D3D12_RESOURCE_STATES kCountersRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // The margins of the cells (§3 "Запас"): a lamp's reach x 1.001 + 1 mm (the fog masks'), a cell's depths widened
    // by 0.1 % each way. The self-test's wide list doubles them.
    static constexpr float kMarginScale = 1.001f;
    static constexpr float kMarginMetres = 0.001f;
    static constexpr float kSliceWiden = 0.001f;
    // UE's light grid slices: GetLightGridZParams (LightGridInjection.cpp) -- S = 4.05, the last of `slices` past the
    // furthest lamp; +10 cm on that lamp (UE's FarPlane + 10).
    static constexpr float kDepthDistributionScale = 4.05f;
    static constexpr float kFarPad = 0.1f;
    // The heat map's lamps a cell at full red.
    static constexpr float kHeatMapFullRed = 16.0f;
    // The knobs' ranges (lights.gridPixels / gridZ / gridBudget rows use them).
    static constexpr std::uint32_t kMinPixels = 8u, kMaxPixels = 256u;
    static constexpr std::uint32_t kMinSlices = 4u, kMaxSlices = 64u;
    static constexpr std::uint32_t kMinBudget = 1u, kMaxBudget = 256u;

    // The grid's size: from the render resolution and the knobs (ShapeFor clamps them).
    struct Shape
    {
        std::uint32_t width = 0u, height = 0u; // render pixels
        std::uint32_t pixels = 64u, slices = 32u, budget = 32u;
        std::uint32_t CellsX() const { return pixels ? (width + pixels - 1u) / pixels : 0u; }
        std::uint32_t CellsY() const { return pixels ? (height + pixels - 1u) / pixels : 0u; }
        std::uint32_t Cells() const { return CellsX() * CellsY() * slices; }
        std::uint32_t Capacity() const { return Cells() * budget; }
        bool operator==(const Shape& o) const
        {
            return width == o.width && height == o.height && pixels == o.pixels && slices == o.slices && budget == o.budget;
        }
        bool operator!=(const Shape& o) const { return !(*this == o); }
    };
    static Shape ShapeFor(std::uint32_t width, std::uint32_t height, std::uint32_t pixels, std::uint32_t slices,
                          std::uint32_t budget);

    // What a frame's grid was built from -- every input of its cells. The self-test's CPU lists are computed from it.
    struct FrameParams
    {
        Math::mat4 view = Math::mat4::Identity();
        Math::mat4 invView = Math::mat4::Identity();
        Math::float4 proj{};    // the jittered projection's _11, _22, _31, _32
        Math::float4 projZ{};   // _33, _43, _34, _44
        Math::float3 zParams{}; // the slices' (B, O, S)
        float farDepth = 0.0f;     // the furthest lamp's reach along the view axis + kFarPad (m)
        Shape shape{};
        std::uint32_t points = 0u, spots = 0u; // the lamps the build walks (LightManager's buffers)
        std::uint32_t selfTestArm = 0u, selfTestLamp = 0u;
        std::uint64_t frame = 0u; // Renderer::GetTotalFrameNumber when it was decided
    };

    // The counters of the newest finished frame (get_readouts lightGrid).
    struct Stats
    {
        bool valid = false;            // a frame's counters arrived
        std::uint64_t sampleFrame = 0; // ...that frame's number
        std::uint32_t cells = 0u, capacity = 0u, points = 0u, spots = 0u;
        std::uint32_t entries = 0u;    // entries the cells asked for (past the capacity too)
        std::uint32_t overflowCells = 0u, maxInCell = 0u;
        float farDepth = 0.0f;
        bool verifyRan = false;        // the verify pass ran in that frame
        std::uint32_t verifyMisses = 0u, verifyPoints = 0u, verifyHits = 0u;
        std::uint32_t firstMiss[4] = {}; // pixel x | y << 16, cell, lamp, depth (float bits)
        // Every frame read back since the grid was first made, in frame order (none skipped): a series judges every
        // frame by the difference of two reads, not by the frames its reads happened to sample.
        std::uint64_t framesRead = 0u, overflowFrames = 0u;
        std::uint64_t verifyFrames = 0u, verifyMissFrames = 0u, verifyMissesTotal = 0u;
    };

    // A whole frame's grid copied back (lightgrid::g_dumpRequest; the self-test's input).
    struct Dump
    {
        std::uint32_t request = 0u;  // the request it answers
        FrameParams params{};
        std::vector<std::uint32_t> headers; // two a cell
        std::vector<std::uint32_t> list;    // the capacity's entries
        std::array<std::uint32_t, kCounterCount> counters{};
        bool verifyRan = false;
        // The lamps as the GPU read them that frame (LightManager's upload ring): xyz position, w reach (0 = off).
        std::vector<Math::float4> points, spots;
    };

    // What the grid needs of the renderer to make its resources (the scene renderer fills it).
    struct Host
    {
        ID3D12Device* device = nullptr;
        MaterialManager* materials = nullptr;
        Renderer* renderer = nullptr; // only handed on to MaterialManager::GetOrCreateCompute
        ResourceDeclarations declarations{};
    };

    LightGrid();
    ~LightGrid();
    LightGrid(const LightGrid&) = delete;
    LightGrid& operator=(const LightGrid&) = delete;

    // The frame's reconcile: makes the buffers for `shape` when wanted (the old ones retired), frees them when not. The
    // pipelines and the small buffers are made once. False when wanted and something failed (logged once).
    bool Reconcile(const Host& host, bool wanted, const Shape& shape);
    // Everything the build needs exists, at the shape Reconcile was given.
    bool Ready() const { return ready_; }
    const Shape& GetShape() const { return shape_; }

    // The record of this frame's grid (SceneRenderer::DecideLightGrid), read by every pass that records it.
    void SetFrame(const FrameParams& params) { frame_ = params; }
    const FrameParams& Frame() const { return frame_; }

    ID3D12Resource* Headers() const { return headers_.Get(); }
    ID3D12Resource* List() const { return list_.Get(); }
    ID3D12Resource* Counters() const { return counters_.Get(); }

    // What a reader binds (docs/light_grid_plan.md, L2: glass's t15 / t16; L7 the water): this frame's grid when `built`
    // (DecideLightGrid registered its build), else the one-cell grid marked LIGHT_GRID_WALK_ALL -- lights.grid 0, a grid
    // that failed -- so the shader binds one layout (it asks LightGridIsOneCell and walks every lamp there, a uniform
    // loop). Null handles while neither exists (before the first reconcile).
    D3D12_CPU_DESCRIPTOR_HANDLE ReaderHeadersSrv(bool built) const;
    D3D12_CPU_DESCRIPTOR_HANDLE ReaderListSrv(bool built) const;
    // ...and its LIGHT_GRID_FIELDS (kReaderConstantsBytes) at `dest`, appended to the reader's own cbuffer: the frame's
    // record when `built`, else the one cell, whose walk covers `points` / `spots` lamps (the reader's own counts).
    static constexpr std::uint32_t kReaderConstantsBytes = 2u * 64u + 9u * 16u;
    void WriteReaderConstants(std::uint8_t* dest, bool built, std::uint32_t points, std::uint32_t spots) const;

    // The passes' pipelines and views, which the scene renderer records its dispatches with (the build: the lamps ->
    // HeadersUav, ListUav, CountersUav; the verify pass: the depth, the lamps, HeadersSrv, ListSrv -> CountersUav; the
    // heat map: the depth, HeadersSrv -> the scene), each with the constants of this frame's record: kConstantsBytes
    // written by WriteConstants (`heatMode` 0 but the heat map's, `colourScale` 1 but the heat map's).
    static constexpr std::uint32_t kConstantsBytes = kReaderConstantsBytes; // the passes' cbuffer: the same field list
    void WriteConstants(std::uint8_t* dest, std::uint32_t heatMode, float colourScale) const;
    Material* BuildMaterial() const { return buildMaterial_.get(); }
    Material* VerifyMaterial() const { return verifyMaterial_.get(); }
    Material* HeatMaterial() const { return heatMaterial_.get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE HeadersSrv() const { return headersSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE ListSrv() const { return listSrv_; }
    D3D12_CPU_DESCRIPTOR_HANDLE HeadersUav() const { return headersUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE ListUav() const { return listUav_; }
    D3D12_CPU_DESCRIPTOR_HANDLE CountersUav() const { return countersUav_; }
    // Main_LightGridCounters' two copies, the scene renderer's barrier points around them: the counters (and, with
    // `dump`, the cells and the list -- all in COPY_SOURCE) to the readback of frame slot `slot`; then the counters
    // (COPY_DEST) zeroed.
    void RecordCountersCopy(ID3D12GraphicsCommandList* cl, std::uint32_t slot, bool dump) const;
    void RecordCountersZero(ID3D12GraphicsCommandList* cl) const;

    // The decide's side of the readback: this frame's slot will hold its counters (and the dump, when asked).
    void NoteCounters(std::uint32_t slot, std::uint64_t frame, bool verifyRan);
    // A dump asked for (request != the last one): this frame's cells, list and counters go to the dump's readback (made
    // here, at the grid's size). `points` / `spots`: the lamps as this frame's build reads them. False: no dump.
    bool NoteDump(ID3D12Device* device, std::uint32_t request, std::uint64_t frame, std::vector<Math::float4> points,
                  std::vector<Math::float4> spots, bool verifyRan);
    std::uint32_t DumpAsked() const { return dumpRequest_; }
    // Reads every slot whose frame finished (`frameComplete`: Renderer::IsFrameNumberComplete) into the stats (the newest
    // wins) and the dump; logs a verify miss.
    void Poll(const std::function<bool(std::uint64_t)>& frameComplete);
    const Stats& GetStats() const { return stats_; }
    // The newest dump, or null.
    const Dump* GetDump() const { return dump_.request != 0u ? &dump_ : nullptr; }

private:
    bool MakeFixed(const Host& host);
    bool MakeOneCell(ID3D12Device* device);
    bool MakeSized(const Host& host, const Shape& shape);
    void ReleaseSized();

    bool fixedMade_ = false;
    bool failed_ = false;
    bool ready_ = false;
    Shape shape_{};
    FrameParams frame_{};

    std::shared_ptr<Material> buildMaterial_;
    std::shared_ptr<Material> verifyMaterial_;
    std::shared_ptr<Material> heatMaterial_;

    GpuResource headers_;  // uint2 a cell
    GpuResource list_;     // uint a list entry
    GpuResource counters_; // kCounterCount uints, raw
    Microsoft::WRL::ComPtr<ID3D12Resource> zero_;            // kCounterCount zeros (upload): what zeroes the counters
    Microsoft::WRL::ComPtr<ID3D12Resource> countersReadback_; // a slot of kCounterCount uints a frame in flight
    Microsoft::WRL::ComPtr<ID3D12Resource> dumpReadback_;     // the cells, the list, the counters of one frame
    // Non-shader-visible: the passes' tables are staged from them (Renderer::StageSrvUavTable).
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> viewHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE headersSrv_{}, listSrv_{}, headersUav_{}, listUav_{}, countersUav_{};
    // The one-cell grid (an upload buffer: its header, then a list of one) and its two views; made at the first reconcile.
    Microsoft::WRL::ComPtr<ID3D12Resource> oneCell_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> oneCellHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE oneCellHeadersSrv_{}, oneCellListSrv_{};
    bool oneCellFailed_ = false;

    struct Pending
    {
        std::uint64_t frame = 0u; // 0 = nothing waits in the slot
        bool verifyRan = false;
        std::uint32_t cells = 0u, capacity = 0u, points = 0u, spots = 0u; // that frame's grid
        float farDepth = 0.0f;
    };
    std::array<Pending, render::kFrameCount> pending_{};
    Stats stats_{};
    // The dump on its way: the request, its frame, the slot's copy of the shape; and the last one that arrived.
    std::uint32_t dumpRequest_ = 0u;
    std::uint64_t dumpFrame_ = 0u;
    FrameParams dumpParams_{};
    std::vector<Math::float4> dumpPoints_, dumpSpots_;
    bool dumpVerify_ = false;
    Dump dump_{};
};
