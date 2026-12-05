#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "core/math/Math.h"
#include "rendering/core/RenderConstants.h"
#include "rhi/ResourceDeclarations.h"

// The world light grid (docs/light_grid_plan.md, step L8): UE's ray tracing light grid (RayTracingLightCullingCommon.ush),
// for the ray hits the screen grid cannot see -- the RT reflection trace, the glass reflections, the GI probe trace. Flat
// cells over XZ of the box of every lamp's reach (Y in the box too: a hit above or below every lamp gets an empty list),
// each a list of the lamps whose reach touches the cell's column. Built on the CPU, where the lamps' buffers are filled
// (SceneRenderer::EnsureFrameResources), only when the lamps changed (a key: their counts, a hash of their positions and
// reaches, the knobs); held in an upload ring of render::kFrameCount regions, each rewritten when its version lags. No
// pass, so no wait between the queues (the RT trace runs on the async queue, GI and the glass on the graphics one).
// The shader side: shaders/shared/world_light_grid.h (the fields, the counters' slots), shaders/world_light_grid.hlsli
// (the reader); CellOf below mirrors its arithmetic.
//
// A list is the points (ascending), then the spots (ascending) -- the order the consumers' walk over every lamp added
// them. A lamp is in a cell when the square of its sphere in XZ, with the margin r x 1.001 + 1 mm, touches the cell. No
// cell walks every lamp: past lights.worldGridMaxEntries the build doubles the cell and counts again (a Warning).
// Walking every lamp is the whole grid's state: lights.worldGrid 0, or a consumer whose lamp counts are not the ones
// the grid was built from.
//
// lights.gridVerify: each consumer adds into its own counters (WORLD_LIGHT_GRID_COUNTER_*, one raw UAV buffer a
// consumer), which Main_LightGridCounters copies to the readback of its frame slot and zeroes; Poll reads them.
class WorldLightGrid
{
public:
    static constexpr std::uint32_t kCounterCount = 8u; // shaders/shared/world_light_grid.h WORLD_LIGHT_GRID_COUNTER_COUNT
    // The consumers, each with its counters (and its readout: lightGrid.verifyMisses.rt / glass / gi).
    enum Consumer : std::uint32_t { kConsumerRt = 0u, kConsumerGlass = 1u, kConsumerGi = 2u, kConsumerCount = 3u };
    static constexpr const char* kConsumerNames[kConsumerCount] = { "rt", "glass", "gi" };
    // The counters rest as a UAV: the consumers add into them; Main_LightGridCounters takes them away to copy and zero.
    static constexpr D3D12_RESOURCE_STATES kCountersRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // The margin a lamp's reach is taken with (the screen grid's and the fog masks': r x 1.001 + 1 mm).
    static constexpr float kMarginScale = 1.001f;
    static constexpr float kMarginMetres = 0.001f;
    // The knobs' ranges (lights.worldGridMinCell / worldGridRes / worldGridMaxEntries rows use them).
    static constexpr float kMinCellLow = 0.25f, kMinCellHigh = 256.0f;
    static constexpr std::uint32_t kMinRes = 1u, kMaxRes = 1024u;
    static constexpr std::uint32_t kMinMaxEntries = 1024u, kMaxMaxEntries = 16u * 1024u * 1024u;
    // The debug view's lamps a cell at full red (world_light_grid.hlsli WorldLightGridHeat).
    static constexpr std::uint32_t kHeatMapFullRed = 16u;

    // What the build is made from besides the lamps: the knobs (clamped to their ranges) and the self-test's arm.
    struct Params
    {
        float minCell = 4.0f;            // lights.worldGridMinCell (m)
        std::uint32_t res = 128u;        // lights.worldGridRes: cells a side at most
        std::uint32_t maxEntries = 1u << 20; // lights.worldGridMaxEntries
        std::uint32_t dropLamp = ~0u;    // --light-grid-selftest=world-drop: this lamp (points, then spots) in no cell
        bool operator==(const Params& o) const
        {
            return minCell == o.minCell && res == o.res && maxEntries == o.maxEntries && dropLamp == o.dropLamp;
        }
    };
    static Params ParamsFor(float minCell, std::uint32_t res, std::uint32_t maxEntries, std::uint32_t dropLamp);

    // The grid on the CPU: what the build made and the upload ring holds -- the self-test's input (read with the render
    // half waited) and the readout's numbers.
    struct Cpu
    {
        bool built = false;          // a grid stands (lights.worldGrid on, built at least once since)
        std::uint64_t version = 0u;  // the build's number (each rebuild one more)
        std::uint32_t points = 0u, spots = 0u; // the lamps it was built from (LightManager's counts)
        Math::float3 boxMin{}, boxMax{};       // the lamps' box with the margin; min > max when no lamp has a reach
        float cell = 0.0f, invCell = 0.0f;     // a cell's side (m) and its inverse
        std::uint32_t cellsX = 1u, cellsZ = 1u;
        std::vector<std::uint32_t> headers;    // two a cell: the first entry; points | spots << 16
        std::vector<std::uint32_t> list;
        std::uint32_t maxInCell = 0u;
        std::uint32_t doublings = 0u;          // the cell doubled past lights.worldGridMaxEntries
        Params params{};
        std::vector<Math::float4> pointLamps, spotLamps; // what it was built from: xyz position, w reach (0 = no lamp)
        std::uint32_t Entries() const { return static_cast<std::uint32_t>(list.size()); }
        // A point's cell (shaders/world_light_grid.hlsli WorldLightGridCellAt's arithmetic, in float): false outside
        // the box -- no lamp reaches there.
        bool CellOf(const Math::float3& p, std::uint32_t& cx, std::uint32_t& cz) const;
    };

    // The CPU numbers for the readout (get_readouts lightGrid.world) and Developer Controls.
    struct Stats
    {
        bool built = false;
        std::uint32_t cellsX = 0u, cellsZ = 0u;
        float cell = 0.0f;
        Math::float3 boxMin{}, boxMax{};
        std::uint32_t entries = 0u, capacity = 0u, maxInCell = 0u, doublings = 0u;
        std::uint32_t points = 0u, spots = 0u;
        std::uint64_t rebuilds = 0u;   // builds since the grid was first made (the key moved)
        double lastBuildMs = 0.0;      // the last rebuild's CPU time
    };

    // The consumers' verify counters of the newest finished frame (lights.gridVerify).
    struct VerifyStats
    {
        bool valid = false;
        std::uint64_t sampleFrame = 0u;
        struct PerConsumer
        {
            bool ran = false;          // the consumer was told to verify in that frame
            std::uint32_t misses = 0u, hits = 0u, points = 0u;
            std::uint32_t firstMiss[4] = {}; // the lamp (a spot | WORLD_LIGHT_GRID_SPOT_BIT), the point's x, y, z (bits)
            std::uint64_t frames = 0u, missFrames = 0u, missesTotal = 0u, pointsTotal = 0u;
        };
        std::array<PerConsumer, kConsumerCount> consumer{};
        std::uint64_t framesRead = 0u;
    };

    // What the grid needs of the renderer to make its resources.
    struct Host
    {
        ID3D12Device* device = nullptr;
        ResourceDeclarations declarations{};
    };

    WorldLightGrid();
    ~WorldLightGrid();
    WorldLightGrid(const WorldLightGrid&) = delete;
    WorldLightGrid& operator=(const WorldLightGrid&) = delete;

    // EnsureFrameResources, after the lamps' buffers of frame slot `slot` are filled: rebuilds the grid when the lamps
    // or the params moved, then brings the slot's region of the ring up to it. `points` / `spots`: xyz position, w reach
    // (<= 0 = no lamp) -- the reaches as authored, before the frame's occlusion zeroes some (a superset: the key does not
    // move with the camera). `wanted` false: no grid, the ring freed. True when this frame's grid stands in `slot`.
    bool Update(const Host& host, bool wanted, std::uint32_t slot, const std::vector<Math::float4>& points,
                const std::vector<Math::float4>& spots, const Params& params);
    // This frame's grid stands in the slot Update was given last (its views valid).
    bool Ready() const { return ready_; }
    const Cpu& GetCpu() const { return cpu_; }
    const Stats& GetStats() const { return stats_; }

    // The region of `slot`: its cells' headers (StructuredBuffer<uint2>) and its list (StructuredBuffer<uint>).
    D3D12_CPU_DESCRIPTOR_HANDLE HeadersSrv(std::uint32_t slot) const;
    D3D12_CPU_DESCRIPTOR_HANDLE ListSrv(std::uint32_t slot) const;

    // A consumer's WORLD_LIGHT_GRID_FIELDS (kConstantsBytes at `dest`, the tail of its cbuffer).
    struct Binding
    {
        bool grid = false;                   // this frame's grid is in the consumer's table
        std::uint32_t headersIndex = 0u, listIndex = 0u; // its heap indices
        std::uint32_t countersIndex = 0u;    // the consumer's counters' raw UAV (heap index); 0 = no verify
        std::uint32_t debugMode = 0u;        // the RT debug view's (lights.worldGridDebug)
    };
    static constexpr std::uint32_t kConstantsBytes = 4u * 16u;
    // The grid when `b.grid` and it was built from the consumer's own counts (`points`, `spots`), else every lamp
    // walked (wlgGrid.z = 1).
    void WriteConstants(std::uint8_t* dest, const Binding& b, std::uint32_t points, std::uint32_t spots) const;
    // The grid stands for a consumer walking `points` / `spots`.
    bool ServesCounts(std::uint32_t points, std::uint32_t spots) const
    {
        return ready_ && cpu_.built && cpu_.points == points && cpu_.spots == spots;
    }

    // The verify counters: made at the first frame that verifies (false: they failed, logged once).
    bool EnsureCounters(const Host& host);
    bool CountersReady() const { return countersMade_; }
    ID3D12Resource* Counters(Consumer c) const { return counters_[c].Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE CountersUav(Consumer c) const;
    // Main_LightGridCounters: every consumer's counters (COPY_SOURCE) to the readback of `slot`; then (COPY_DEST) zeroed.
    void RecordCountersCopy(ID3D12GraphicsCommandList* cl, std::uint32_t slot) const;
    void RecordCountersZero(ID3D12GraphicsCommandList* cl) const;
    // The decide's side: this frame's slot will hold the counters of the consumers in `verified` (a bit a consumer).
    void NoteCounters(std::uint32_t slot, std::uint64_t frame, std::uint32_t verified);
    // Reads every slot whose frame finished into the verify stats (the newest wins); logs a miss.
    void Poll(const std::function<bool(std::uint64_t)>& frameComplete);
    const VerifyStats& GetVerifyStats() const { return verify_; }

private:
    void Build(const std::vector<Math::float4>& points, const std::vector<Math::float4>& spots, const Params& params);
    bool MakeViews(ID3D12Device* device);
    bool FillRegion(const Host& host, std::uint32_t slot);
    void Release();

    Cpu cpu_{};
    Stats stats_{};
    std::uint64_t key_ = 0u;
    bool keyValid_ = false;
    bool ready_ = false;
    bool viewsFailed_ = false;

    // Non-shader-visible views: two a region (headers, list), then a counters UAV a consumer. Copied into the RT
    // bindless table's scene slots by the scene renderer.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> viewHeap_;
    UINT viewStep_ = 0u;
    struct Region
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer; // upload heap: the headers, then the list
        std::uint8_t* mapped = nullptr;
        std::uint64_t bytes = 0u;
        std::uint64_t version = 0u; // the build it holds (0 = none)
    };
    std::array<Region, render::kFrameCount> regions_{};

    bool countersMade_ = false;
    bool countersFailed_ = false;
    std::array<GpuResource, kConsumerCount> counters_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> zero_;              // kCounterCount zeros (upload)
    Microsoft::WRL::ComPtr<ID3D12Resource> countersReadback_; // kFrameCount slots x consumers x kCounterCount uints
    struct Pending
    {
        std::uint64_t frame = 0u; // 0 = nothing waits in the slot
        std::uint32_t verified = 0u;
    };
    std::array<Pending, render::kFrameCount> pending_{};
    VerifyStats verify_{};
};
