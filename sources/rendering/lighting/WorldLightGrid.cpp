#include "rendering/lighting/WorldLightGrid.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#include "core/logging/Log.h"
#include "core/memory/MemTags.h"
#include "rhi/DeferredRelease.h"
#include "rhi/GpuAlloc.h"
#include "shaders/shared/shader_types.h"
#include "shaders/shared/world_light_grid.h" // WORLD_LIGHT_GRID_FIELDS and the counters' slots, once (R5.3)

namespace
{
// A consumer's tail: WORLD_LIGHT_GRID_FIELDS, four rows.
struct WorldLightGridConstants
{
    using float4 = shader_shared::float4;
    using uint4 = shader_shared::uint4;
    WORLD_LIGHT_GRID_FIELDS
};
static_assert(sizeof(WorldLightGridConstants) == WorldLightGrid::kConstantsBytes,
              "WorldLightGridConstants mirrors shaders/shared/world_light_grid.h");
static_assert(WORLD_LIGHT_GRID_COUNTER_COUNT == WorldLightGrid::kCounterCount,
              "the counters' slots: shaders/shared/world_light_grid.h");

constexpr UINT64 kCounterBytes = WorldLightGrid::kCounterCount * sizeof(std::uint32_t);
constexpr UINT kRegionViews = 2u; // a region's headers and list
constexpr UINT kCounterViewBase = kRegionViews * render::kFrameCount;
constexpr UINT kViewCount = kCounterViewBase + WorldLightGrid::kConsumerCount;

D3D12_RESOURCE_DESC BufferDesc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = std::max<UINT64>(bytes, 4u);
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES h{};
    h.Type = type;
    h.CreationNodeMask = 1;
    h.VisibleNodeMask = 1;
    return h;
}

// shaders/world_light_grid.hlsli WorldLightGridColumn, one axis: the same float arithmetic, clamped to the last cell.
std::uint32_t Column(float p, float lo, float invCell, std::uint32_t cells)
{
    const float f = (p - lo) * invCell;
    const std::uint32_t c = f > 0.0f ? static_cast<std::uint32_t>(std::min(f, 4.0e9f)) : 0u;
    return std::min(c, cells - 1u);
}

// The key's hash: 64-bit FNV-1a over 32-bit words (the lamps' bits as the buffers hold them).
struct KeyHash
{
    std::uint64_t h = 0xCBF29CE484222325ull;
    void Word(std::uint32_t w)
    {
        h ^= w;
        h *= 0x100000001B3ull;
    }
    void Floats(const float* f, size_t n)
    {
        for (size_t i = 0; i < n; ++i)
        {
            std::uint32_t w = 0u;
            std::memcpy(&w, &f[i], sizeof(w));
            Word(w);
        }
    }
};
} // namespace

WorldLightGrid::WorldLightGrid() = default;
WorldLightGrid::~WorldLightGrid()
{
    for (Region& r : regions_)
    {
        if (r.buffer && r.mapped) { r.buffer->Unmap(0, nullptr); }
        r.mapped = nullptr;
    }
}

WorldLightGrid::Params WorldLightGrid::ParamsFor(float minCell, std::uint32_t res, std::uint32_t maxEntries,
                                                 std::uint32_t dropLamp)
{
    // The rows' ranges (app/settings/LightSettingRows.cpp): a value past them never reaches here but a knob written by code.
    Params p;
    p.minCell = std::isfinite(minCell) ? std::clamp(minCell, kMinCellLow, kMinCellHigh) : Params{}.minCell;
    p.res = std::clamp(res, kMinRes, kMaxRes);
    p.maxEntries = std::clamp(maxEntries, kMinMaxEntries, kMaxMaxEntries);
    p.dropLamp = dropLamp;
    return p;
}

bool WorldLightGrid::Cpu::CellOf(const Math::float3& p, std::uint32_t& cx, std::uint32_t& cz) const
{
    // WorldLightGridInBox: every axis (a NaN point is outside).
    if (!(p.x >= boxMin.x && p.y >= boxMin.y && p.z >= boxMin.z && p.x <= boxMax.x && p.y <= boxMax.y && p.z <= boxMax.z))
    {
        return false;
    }
    cx = Column(p.x, boxMin.x, invCell, cellsX);
    cz = Column(p.z, boxMin.z, invCell, cellsZ);
    return true;
}

bool WorldLightGrid::MakeViews(ID3D12Device* device)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kViewCount;
    if (FAILED(gpu::CreateDescriptorHeap(device, &hd, MemTag::LightsGrid, L"WorldLightGrid.Views", IID_PPV_ARGS(&viewHeap_))))
    {
        viewHeap_.Reset();
        return false;
    }
    viewStep_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE WorldLightGrid::HeadersSrv(std::uint32_t slot) const
{
    if (!viewHeap_ || slot >= render::kFrameCount) { return {}; }
    return { viewHeap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(kRegionViews * slot) * viewStep_ };
}

D3D12_CPU_DESCRIPTOR_HANDLE WorldLightGrid::ListSrv(std::uint32_t slot) const
{
    if (!viewHeap_ || slot >= render::kFrameCount) { return {}; }
    return { viewHeap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(kRegionViews * slot + 1u) * viewStep_ };
}

D3D12_CPU_DESCRIPTOR_HANDLE WorldLightGrid::CountersUav(Consumer c) const
{
    if (!viewHeap_ || !countersMade_ || c >= kConsumerCount) { return {}; }
    return { viewHeap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(kCounterViewBase + c) * viewStep_ };
}

void WorldLightGrid::Release()
{
    for (Region& r : regions_)
    {
        if (r.buffer)
        {
            if (r.mapped) { r.buffer->Unmap(0, nullptr); }
            // Frames in flight may still read it: released once their frame NUMBER completed (rhi/DeferredRelease.h).
            render::deferred::Retire(std::move(r.buffer), "worldlightgrid.region");
        }
        r = Region{};
    }
    cpu_ = Cpu{};
    keyValid_ = false;
    ready_ = false;
}

bool WorldLightGrid::Update(const Host& host, bool wanted, std::uint32_t slot, const std::vector<Math::float4>& points,
                            const std::vector<Math::float4>& spots, const Params& params)
{
    ready_ = false;
    if (!wanted)
    {
        if (cpu_.built)
        {
            LOG_INFO(logging::LogCategory::Render, "world light grid: freed ({} x {} cells, {} entries) -- lights.worldGrid is 0",
                     cpu_.cellsX, cpu_.cellsZ, cpu_.Entries());
        }
        bool anyRegion = false;
        for (const Region& r : regions_) { anyRegion = anyRegion || r.buffer != nullptr; }
        if (cpu_.built || anyRegion || keyValid_) { Release(); }
        stats_.built = false;
        return false;
    }
    if (!host.device || slot >= render::kFrameCount) { return false; }
    if (!viewHeap_)
    {
        if (viewsFailed_) { return false; }
        if (!MakeViews(host.device))
        {
            viewsFailed_ = true;
            LOG_ERROR(logging::LogCategory::Render, "world light grid: its descriptor heap failed -- the ray hits walk every lamp");
            return false;
        }
    }

    // The key: the counts, every lamp's bits, the params. A camera move changes none of it (the reaches are the authored
    // ones), so a still scene builds once.
    KeyHash k;
    k.Word(static_cast<std::uint32_t>(points.size()));
    k.Word(static_cast<std::uint32_t>(spots.size()));
    if (!points.empty()) { k.Floats(&points[0].x, points.size() * 4u); }
    if (!spots.empty()) { k.Floats(&spots[0].x, spots.size() * 4u); }
    k.Floats(&params.minCell, 1u);
    k.Word(params.res);
    k.Word(params.maxEntries);
    k.Word(params.dropLamp);
    if (!keyValid_ || k.h != key_) // a build that failed (logged) is not retried until the lamps or the knobs move
    {
        Build(points, spots, params);
        key_ = k.h;
        keyValid_ = true;
    }
    if (!cpu_.built || !FillRegion(host, slot)) { return false; }
    ready_ = true;
    return true;
}

void WorldLightGrid::Build(const std::vector<Math::float4>& points, const std::vector<Math::float4>& spots,
                           const Params& params)
{
    const auto start = std::chrono::steady_clock::now();
    Cpu& g = cpu_;
    g.built = false;
    g.points = static_cast<std::uint32_t>(points.size());
    g.spots = static_cast<std::uint32_t>(spots.size());
    g.params = params;
    g.pointLamps = points;
    g.spotLamps = spots;
    g.headers.clear();
    g.list.clear();
    g.maxInCell = 0u;
    g.doublings = 0u;

    // Each lamp's square in XZ (and its Y span, for the box), computed once in float: the box is the union of exactly
    // these, so a square's low corner is never below the box's (its column never negative).
    struct Square
    {
        float x0, z0, x1, z1;
        std::uint32_t id;  // the lamp's index within its type
        bool spot;
    };
    std::vector<Square> squares;
    squares.reserve(points.size() + spots.size());
    float bmin[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
    float bmax[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max() };
    bool any = false;
    const auto add = [&](const Math::float4& l, std::uint32_t id, bool spot, std::uint32_t lampId) {
        if (!(l.w > 0.0f) || !std::isfinite(l.w) || !std::isfinite(l.x) || !std::isfinite(l.y) || !std::isfinite(l.z)) { return; }
        const float r = l.w * kMarginScale + kMarginMetres;
        const float lo[3] = { l.x - r, l.y - r, l.z - r };
        const float hi[3] = { l.x + r, l.y + r, l.z + r };
        for (int a = 0; a < 3; ++a)
        {
            bmin[a] = std::min(bmin[a], lo[a]);
            bmax[a] = std::max(bmax[a], hi[a]);
        }
        any = true;
        // --light-grid-selftest=world-drop: in the box (the same box as the other arm), in no cell.
        if (lampId == params.dropLamp) { return; }
        squares.push_back(Square{ lo[0], lo[2], hi[0], hi[2], id, spot });
    };
    for (std::uint32_t i = 0u; i < g.points; ++i) { add(points[i], i, false, i); }
    for (std::uint32_t j = 0u; j < g.spots; ++j) { add(spots[j], j, true, g.points + j); }

    if (!any)
    {
        // No lamp has a reach: a box no point is in (min > max), one empty cell.
        g.boxMin = Math::float3(1.0f, 1.0f, 1.0f);
        g.boxMax = Math::float3(0.0f, 0.0f, 0.0f);
        g.cell = 1.0f;
        g.invCell = 1.0f;
        g.cellsX = g.cellsZ = 1u;
        g.headers.assign(2u, 0u);
    }
    else
    {
        g.boxMin = Math::float3(bmin[0], bmin[1], bmin[2]);
        g.boxMax = Math::float3(bmax[0], bmax[1], bmax[2]);
        const float extentX = bmax[0] - bmin[0];
        const float extentZ = bmax[2] - bmin[2];
        float cell = std::max(params.minCell, std::max(extentX, extentZ) / static_cast<float>(params.res));
        std::uint64_t firstTotal = 0u;
        std::uint64_t total = 0u;
        for (;;)
        {
            g.cell = cell;
            g.invCell = 1.0f / cell;
            g.cellsX = std::clamp(static_cast<std::uint32_t>(std::ceil(extentX / cell)), 1u, params.res);
            g.cellsZ = std::clamp(static_cast<std::uint32_t>(std::ceil(extentZ / cell)), 1u, params.res);
            total = 0u;
            for (const Square& s : squares)
            {
                const std::uint64_t nx = Column(s.x1, bmin[0], g.invCell, g.cellsX) - Column(s.x0, bmin[0], g.invCell, g.cellsX) + 1u;
                const std::uint64_t nz = Column(s.z1, bmin[2], g.invCell, g.cellsZ) - Column(s.z0, bmin[2], g.invCell, g.cellsZ) + 1u;
                total += nx * nz;
            }
            if (g.doublings == 0u) { firstTotal = total; }
            // Past the ceiling the cell doubles (~3.5x fewer entries; one cell holds each lamp once), never "walk all".
            if (total <= params.maxEntries || (g.cellsX == 1u && g.cellsZ == 1u)) { break; }
            cell *= 2.0f;
            ++g.doublings;
        }
        if (g.doublings != 0u)
        {
            LOG_WARNING_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Render,
                                  "world light grid: {} entries at {:.2f} m cells past lights.worldGridMaxEntries {} -- the "
                                  "cell doubled {} times to {:.2f} m ({} x {} cells, {} entries)", firstTotal,
                                  std::max(params.minCell, std::max(extentX, extentZ) / static_cast<float>(params.res)),
                                  params.maxEntries, g.doublings, g.cell, g.cellsX, g.cellsZ, total);
        }

        // The counts, a cell's points and spots apart; then the starts; then the entries, each type ascending (the
        // squares are in lamp order, points first).
        const std::uint32_t cells = g.cellsX * g.cellsZ;
        std::vector<std::uint32_t> count(size_t(cells) * 2u, 0u);
        const auto forCells = [&](const Square& s, auto&& fn) {
            const std::uint32_t x0 = Column(s.x0, bmin[0], g.invCell, g.cellsX), x1 = Column(s.x1, bmin[0], g.invCell, g.cellsX);
            const std::uint32_t z0 = Column(s.z0, bmin[2], g.invCell, g.cellsZ), z1 = Column(s.z1, bmin[2], g.invCell, g.cellsZ);
            for (std::uint32_t z = z0; z <= z1; ++z)
            {
                for (std::uint32_t x = x0; x <= x1; ++x) { fn(z * g.cellsX + x); }
            }
        };
        for (const Square& s : squares)
        {
            forCells(s, [&](std::uint32_t c) { ++count[2u * c + (s.spot ? 1u : 0u)]; });
        }
        g.headers.resize(size_t(cells) * 2u);
        std::uint32_t running = 0u;
        bool tooMany = false;
        for (std::uint32_t c = 0u; c < cells; ++c)
        {
            const std::uint32_t np = count[2u * c], ns = count[2u * c + 1u];
            tooMany = tooMany || np > 0xFFFFu || ns > 0xFFFFu;
            g.headers[2u * c] = running;
            g.headers[2u * c + 1u] = (np & 0xFFFFu) | (ns << 16);
            g.maxInCell = std::max(g.maxInCell, np + ns);
            count[2u * c] = running;            // the cursor of its points
            count[2u * c + 1u] = running + np;  // ...and of its spots
            running += np + ns;
        }
        if (tooMany)
        {
            LOG_ERROR(logging::LogCategory::Render, "world light grid: a cell holds more than 65535 lamps of a type (the "
                      "header's 16 bits) -- no grid: the ray hits walk every lamp");
            g.headers.clear();
            stats_.built = false;
            return;
        }
        g.list.resize(running);
        for (const Square& s : squares)
        {
            forCells(s, [&](std::uint32_t c) { g.list[count[2u * c + (s.spot ? 1u : 0u)]++] = s.id; });
        }
    }

    g.built = true;
    ++g.version;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    stats_.built = true;
    stats_.cellsX = g.cellsX;
    stats_.cellsZ = g.cellsZ;
    stats_.cell = g.cell;
    stats_.boxMin = g.boxMin;
    stats_.boxMax = g.boxMax;
    stats_.entries = g.Entries();
    stats_.maxInCell = g.maxInCell;
    stats_.doublings = g.doublings;
    stats_.points = g.points;
    stats_.spots = g.spots;
    ++stats_.rebuilds;
    stats_.lastBuildMs = ms;
    if (stats_.rebuilds == 1u || g.doublings != 0u)
    {
        LOG_INFO(logging::LogCategory::Render, "world light grid: built {} x {} cells of {:.2f} m over {:.1f} x {:.1f} m, {} "
                 "points + {} spots, {} entries (max {} a cell) in {:.3f} ms", g.cellsX, g.cellsZ, g.cell,
                 g.boxMax.x - g.boxMin.x, g.boxMax.z - g.boxMin.z, g.points, g.spots, g.Entries(), g.maxInCell, ms);
    }
}

bool WorldLightGrid::FillRegion(const Host& host, std::uint32_t slot)
{
    Region& r = regions_[slot];
    const UINT64 headerBytes = UINT64(cpu_.headers.size()) * 4u;
    const UINT64 listEntries = std::max<UINT64>(cpu_.list.size(), 1u);
    const UINT64 need = headerBytes + listEntries * 4u;
    if (r.buffer && r.version == cpu_.version && r.bytes >= need) { return true; }
    if (!r.buffer || r.bytes < need)
    {
        // Grown by doubling; the old region retired (frames in flight read it until their number completes).
        const UINT64 bytes = std::max<UINT64>({ need, r.bytes * 2u, 4096u });
        if (r.buffer)
        {
            if (r.mapped) { r.buffer->Unmap(0, nullptr); }
            render::deferred::Retire(std::move(r.buffer), "worldlightgrid.region");
        }
        r = Region{};
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_RESOURCE_DESC d = BufferDesc(bytes, D3D12_RESOURCE_FLAG_NONE);
        void* mapped = nullptr;
        const D3D12_RANGE none{ 0, 0 };
        if (FAILED(gpu::CreateCommittedResource(host.device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, MemTag::LightsGrid, L"WorldLightGrid.Region",
                                                IID_PPV_ARGS(&r.buffer))) ||
            FAILED(r.buffer->Map(0, &none, &mapped)) || !mapped)
        {
            LOG_ERROR_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Render,
                                "world light grid: its upload region ({} bytes) failed -- the ray hits walk every lamp", bytes);
            r = Region{};
            return false;
        }
        r.mapped = static_cast<std::uint8_t*>(mapped);
        r.bytes = bytes;
    }
    // This slot's fence was waited at BeginFrame: no frame in flight reads the region.
    std::memcpy(r.mapped, cpu_.headers.data(), static_cast<size_t>(headerBytes));
    if (!cpu_.list.empty()) { std::memcpy(r.mapped + headerBytes, cpu_.list.data(), cpu_.list.size() * 4u); }
    else { std::memset(r.mapped + headerBytes, 0, 4u); }

    ID3D12Device* device = host.device;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.FirstElement = 0u;
    sd.Buffer.NumElements = static_cast<UINT>(cpu_.headers.size() / 2u);
    sd.Buffer.StructureByteStride = 8u; // uint2
    device->CreateShaderResourceView(r.buffer.Get(), &sd, HeadersSrv(slot));
    sd.Buffer.FirstElement = headerBytes / 4u; // the list follows the headers
    sd.Buffer.NumElements = static_cast<UINT>(listEntries);
    sd.Buffer.StructureByteStride = 4u; // uint
    device->CreateShaderResourceView(r.buffer.Get(), &sd, ListSrv(slot));
    r.version = cpu_.version;
    stats_.capacity = static_cast<std::uint32_t>(std::min<UINT64>((r.bytes - headerBytes) / 4u, 0xFFFFFFFFu));
    return true;
}

void WorldLightGrid::WriteConstants(std::uint8_t* dest, const Binding& b, std::uint32_t points, std::uint32_t spots) const
{
    WorldLightGridConstants c{};
    if (b.grid && ServesCounts(points, spots))
    {
        c.wlgBoxMin = Math::float4(cpu_.boxMin.x, cpu_.boxMin.y, cpu_.boxMin.z, cpu_.cell);
        c.wlgBoxMax = Math::float4(cpu_.boxMax.x, cpu_.boxMax.y, cpu_.boxMax.z, cpu_.invCell);
        c.wlgGrid = shader_shared::uint4(cpu_.cellsX, cpu_.cellsZ, 0u, b.countersIndex != 0u ? 1u : 0u);
        c.wlgIndex = shader_shared::uint4(b.headersIndex, b.listIndex, b.countersIndex, b.debugMode);
    }
    else
    {
        // No grid for these lamps: walk every one (a uniform loop), nothing verified; an empty box.
        c.wlgBoxMin = Math::float4(1.0f, 1.0f, 1.0f, 1.0f);
        c.wlgBoxMax = Math::float4(0.0f, 0.0f, 0.0f, 1.0f);
        c.wlgGrid = shader_shared::uint4(1u, 1u, 1u, 0u);
        c.wlgIndex = shader_shared::uint4(0u, 0u, 0u, b.debugMode);
    }
    std::memcpy(dest, &c, sizeof(c));
}

bool WorldLightGrid::EnsureCounters(const Host& host)
{
    if (countersMade_) { return true; }
    if (countersFailed_ || !host.device) { return false; }
    ID3D12Device* device = host.device;
    if (!viewHeap_ && !MakeViews(device))
    {
        countersFailed_ = true;
        LOG_ERROR(logging::LogCategory::Render, "world light grid: its descriptor heap failed -- no verify counters");
        return false;
    }
    const auto fail = [&](const char* what) {
        countersFailed_ = true;
        for (GpuResource& r : counters_) { r.Reset(); }
        zero_.Reset();
        countersReadback_.Reset();
        LOG_ERROR(logging::LogCategory::Render, "world light grid: {} failed -- lights.gridVerify counts nothing for the ray hits", what);
        return false;
    };
    static const wchar_t* const kNames[kConsumerCount] = { L"WorldLightGrid.CountersRt", L"WorldLightGrid.CountersGlass",
                                                           L"WorldLightGrid.CountersGi" };
    for (std::uint32_t c = 0u; c < kConsumerCount; ++c)
    {
        // Created zero (a committed buffer is), zeroed again by every frame's Main_LightGridCounters that copies them.
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_DEFAULT);
        const D3D12_RESOURCE_DESC d = BufferDesc(kCounterBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                MemTag::LightsGrid, kNames[c],
                                                IID_PPV_ARGS(counters_[c].GetAddressOfForCreate()))) || !counters_[c])
        {
            return fail("a consumer's counters");
        }
        counters_[c].DeclareCreated(host.declarations, kCountersRest, kNames[c]);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = kCounterCount;
        ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(counters_[c].Get(), nullptr, &ud,
            D3D12_CPU_DESCRIPTOR_HANDLE{ viewHeap_->GetCPUDescriptorHandleForHeapStart().ptr +
                                         SIZE_T(kCounterViewBase + c) * viewStep_ });
    }
    {
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_RESOURCE_DESC d = BufferDesc(kCounterBytes, D3D12_RESOURCE_FLAG_NONE);
        void* mapped = nullptr;
        const D3D12_RANGE none{ 0, 0 };
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, MemTag::LightsGrid, L"WorldLightGrid.Zero", IID_PPV_ARGS(&zero_))) ||
            FAILED(zero_->Map(0, &none, &mapped)) || !mapped)
        {
            return fail("its zero buffer");
        }
        std::memset(mapped, 0, static_cast<size_t>(kCounterBytes));
        zero_->Unmap(0, nullptr);
    }
    {
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_READBACK);
        const D3D12_RESOURCE_DESC d = BufferDesc(kCounterBytes * kConsumerCount * render::kFrameCount, D3D12_RESOURCE_FLAG_NONE);
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                MemTag::LightsGrid, L"WorldLightGrid.CountersReadback",
                                                IID_PPV_ARGS(&countersReadback_))))
        {
            return fail("its counters' readback");
        }
    }
    countersMade_ = true;
    return true;
}

void WorldLightGrid::RecordCountersCopy(ID3D12GraphicsCommandList* cl, std::uint32_t slot) const
{
    if (!countersMade_) { return; }
    for (std::uint32_t c = 0u; c < kConsumerCount; ++c)
    {
        cl->CopyBufferRegion(countersReadback_.Get(), (UINT64(slot) * kConsumerCount + c) * kCounterBytes, counters_[c].Get(),
                             0, kCounterBytes);
    }
}

void WorldLightGrid::RecordCountersZero(ID3D12GraphicsCommandList* cl) const
{
    if (!countersMade_) { return; }
    for (std::uint32_t c = 0u; c < kConsumerCount; ++c)
    {
        cl->CopyBufferRegion(counters_[c].Get(), 0, zero_.Get(), 0, kCounterBytes);
    }
}

void WorldLightGrid::NoteCounters(std::uint32_t slot, std::uint64_t frame, std::uint32_t verified)
{
    if (slot >= pending_.size()) { return; }
    pending_[slot] = Pending{ frame, verified };
}

void WorldLightGrid::Poll(const std::function<bool(std::uint64_t)>& frameComplete)
{
    if (!frameComplete || !countersMade_) { return; }
    // Oldest frame first (LightGrid::Poll's reason: two can land between polls).
    std::array<std::uint32_t, render::kFrameCount> order{};
    std::uint32_t ready = 0u;
    for (std::uint32_t slot = 0u; slot < pending_.size(); ++slot)
    {
        if (pending_[slot].frame != 0u && frameComplete(pending_[slot].frame)) { order[ready++] = slot; }
    }
    std::sort(order.begin(), order.begin() + ready,
              [this](std::uint32_t a, std::uint32_t b) { return pending_[a].frame < pending_[b].frame; });
    constexpr UINT64 kSlotBytes = kCounterBytes * kConsumerCount;
    for (std::uint32_t k = 0u; k < ready; ++k)
    {
        const std::uint32_t slot = order[k];
        const Pending was = pending_[slot];
        pending_[slot] = Pending{};
        if (was.frame <= verify_.sampleFrame) { continue; }
        const D3D12_RANGE range{ SIZE_T(slot * kSlotBytes), SIZE_T((slot + 1u) * kSlotBytes) };
        void* mapped = nullptr;
        if (FAILED(countersReadback_->Map(0, &range, &mapped)) || !mapped) { continue; }
        std::uint32_t words[kConsumerCount][kCounterCount];
        std::memcpy(words, static_cast<const std::uint8_t*>(mapped) + slot * kSlotBytes, sizeof(words));
        const D3D12_RANGE noWrite{ 0, 0 };
        countersReadback_->Unmap(0, &noWrite);

        verify_.valid = true;
        verify_.sampleFrame = was.frame;
        ++verify_.framesRead;
        for (std::uint32_t c = 0u; c < kConsumerCount; ++c)
        {
            VerifyStats::PerConsumer& v = verify_.consumer[c];
            v.ran = (was.verified & (1u << c)) != 0u;
            v.misses = words[c][WORLD_LIGHT_GRID_COUNTER_MISSES];
            v.hits = words[c][WORLD_LIGHT_GRID_COUNTER_HITS];
            v.points = words[c][WORLD_LIGHT_GRID_COUNTER_POINTS];
            for (std::uint32_t i = 0u; i < 4u; ++i) { v.firstMiss[i] = words[c][WORLD_LIGHT_GRID_COUNTER_FIRST_MISS + i]; }
            if (!v.ran) { continue; }
            ++v.frames;
            v.missFrames += v.misses != 0u ? 1u : 0u;
            v.missesTotal += v.misses;
            v.pointsTotal += v.points;
            if (v.misses != 0u)
            {
                float p[3] = {};
                std::memcpy(p, &v.firstMiss[1], sizeof(p));
                const bool spot = (v.firstMiss[0] & WORLD_LIGHT_GRID_SPOT_BIT) != 0u;
                LOG_ERROR_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Render,
                                    "world light grid verify ({}): {} lamps reach a ray hit but are not in its cell's list "
                                    "(frame {}, {} hits verified); the first: {} #{} at ({:.3f}, {:.3f}, {:.3f})",
                                    kConsumerNames[c], v.misses, was.frame, v.points, spot ? "spot" : "point",
                                    v.firstMiss[0] & ~WORLD_LIGHT_GRID_SPOT_BIT, p[0], p[1], p[2]);
            }
        }
    }
}
