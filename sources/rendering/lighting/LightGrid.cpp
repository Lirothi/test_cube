#include "rendering/lighting/LightGrid.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

#include "core/logging/Log.h"
#include "core/memory/MemTags.h"
#include "materials/Material.h"
#include "rhi/DeferredRelease.h"
#include "rhi/GpuAlloc.h"
#include "shaders/shared/shader_types.h"
#include "shaders/shared/light_grid.h" // LightGridCB's fields and the counters' slots, once (R5.3)

namespace
{
// Mirrors `cbuffer LightGridCB` (light_grid_cs.hlsl, light_grid_verify_cs.hlsl): row-major, two matrices, then rows of 4.
struct LightGridConstants
{
    using float4 = shader_shared::float4;
    using float4x4 = shader_shared::float4x4;
    using uint4 = shader_shared::uint4;
    LIGHT_GRID_FIELDS
};
static_assert(sizeof(LightGridConstants) == 2 * 64 + 9 * 16, "LightGridConstants mirrors shaders/shared/light_grid.h");
static_assert(sizeof(LightGridConstants) == LightGrid::kReaderConstantsBytes, "a reader's LIGHT_GRID_FIELDS: the same list");
static_assert(sizeof(LightGridConstants) == LightGrid::kConstantsBytes, "the passes' cbuffer: LIGHT_GRID_FIELDS");
static_assert(LIGHT_GRID_COUNTER_COUNT == LightGrid::kCounterCount, "the counters' slots: shaders/shared/light_grid.h");

constexpr UINT64 kCounterBytes = LightGrid::kCounterCount * sizeof(std::uint32_t);
// The view heap's slots.
enum ViewSlot : UINT { kHeadersSrv, kListSrv, kHeadersUav, kListUav, kCountersUav, kViewSlots };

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
} // namespace

LightGrid::LightGrid() = default;
LightGrid::~LightGrid() = default;

LightGrid::Shape LightGrid::ShapeFor(std::uint32_t width, std::uint32_t height, std::uint32_t pixels, std::uint32_t slices,
                                     std::uint32_t budget)
{
    Shape s;
    s.width = std::max(width, 1u);
    s.height = std::max(height, 1u);
    // The rows' ranges (app/settings/LightSettingRows.cpp): a value past them never reaches here but a knob written by code.
    s.pixels = std::clamp(pixels, kMinPixels, kMaxPixels);
    s.slices = std::clamp(slices, kMinSlices, kMaxSlices);
    s.budget = std::clamp(budget, kMinBudget, kMaxBudget);
    return s;
}

bool LightGrid::MakeFixed(const Host& host)
{
    ID3D12Device* device = host.device;
    Material::ComputeDesc cd{};
    cd.shaderFile = L"shaders/light_grid_cs.hlsl";
    cd.csEntry = "CSBuild";
    buildMaterial_ = host.materials->GetOrCreateCompute(host.renderer, cd);
    cd.shaderFile = L"shaders/light_grid_verify_cs.hlsl";
    cd.csEntry = "CSVerify";
    cd.defines = { { "LIGHT_GRID_READ_PASS", "0" } };
    verifyMaterial_ = host.materials->GetOrCreateCompute(host.renderer, cd);
    cd.csEntry = "CSHeatMap";
    cd.defines = { { "LIGHT_GRID_READ_PASS", "1" } };
    heatMaterial_ = host.materials->GetOrCreateCompute(host.renderer, cd);
    if (!buildMaterial_ || !buildMaterial_->GetPipelineState() || !verifyMaterial_ ||
        !verifyMaterial_->GetPipelineState() || !heatMaterial_ || !heatMaterial_->GetPipelineState())
    {
        LOG_ERROR(logging::LogCategory::Render, "light grid: a pipeline failed (light_grid_cs.hlsl / light_grid_verify_cs.hlsl) "
                  "-- no grid: its readers walk every lamp");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kViewSlots;
    if (FAILED(gpu::CreateDescriptorHeap(device, &hd, MemTag::LightsGrid, L"LightGrid.Views", IID_PPV_ARGS(&viewHeap_))))
    {
        LOG_ERROR(logging::LogCategory::Render, "light grid: its descriptor heap failed -- no grid");
        return false;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE base = viewHeap_->GetCPUDescriptorHandleForHeapStart();
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto at = [&](UINT slot) { return D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + SIZE_T(slot) * step }; };
    headersSrv_ = at(kHeadersSrv);
    listSrv_ = at(kListSrv);
    headersUav_ = at(kHeadersUav);
    listUav_ = at(kListUav);
    countersUav_ = at(kCountersUav);

    // The counters: created zero (a committed buffer is), zeroed again by every frame's Main_LightGridCounters.
    {
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_DEFAULT);
        const D3D12_RESOURCE_DESC d = BufferDesc(kCounterBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                MemTag::LightsGrid, L"LightGrid.Counters",
                                                IID_PPV_ARGS(counters_.GetAddressOfForCreate()))) || !counters_)
        {
            LOG_ERROR(logging::LogCategory::Render, "light grid: its counters failed -- no grid");
            return false;
        }
        counters_.DeclareCreated(host.declarations, kCountersRest, L"LightGrid.Counters");
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = kCounterCount;
        ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(counters_.Get(), nullptr, &ud, countersUav_);
    }
    // What zeroes them: kCounterCount zeros in an upload buffer (a copy source as it is).
    {
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_RESOURCE_DESC d = BufferDesc(kCounterBytes, D3D12_RESOURCE_FLAG_NONE);
        void* mapped = nullptr;
        const D3D12_RANGE none{ 0, 0 };
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, MemTag::LightsGrid, L"LightGrid.Zero", IID_PPV_ARGS(&zero_))) ||
            FAILED(zero_->Map(0, &none, &mapped)) || !mapped)
        {
            LOG_ERROR(logging::LogCategory::Render, "light grid: its zero buffer failed -- no grid");
            return false;
        }
        std::memset(mapped, 0, static_cast<size_t>(kCounterBytes));
        zero_->Unmap(0, nullptr);
    }
    // The counters' readback: a slot a frame in flight.
    {
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_READBACK);
        const D3D12_RESOURCE_DESC d = BufferDesc(kCounterBytes * render::kFrameCount, D3D12_RESOURCE_FLAG_NONE);
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                MemTag::LightsGrid, L"LightGrid.CountersReadback",
                                                IID_PPV_ARGS(&countersReadback_))))
        {
            LOG_ERROR(logging::LogCategory::Render, "light grid: its counters' readback failed -- no grid");
            return false;
        }
    }
    return true;
}

bool LightGrid::MakeSized(const Host& host, const Shape& shape)
{
    ID3D12Device* device = host.device;
    const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_DEFAULT);
    const auto make = [&](GpuResource& out, UINT64 bytes, const wchar_t* name) {
        const D3D12_RESOURCE_DESC d = BufferDesc(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                MemTag::LightsGrid, name, IID_PPV_ARGS(out.GetAddressOfForCreate()))) || !out)
        {
            out.Reset();
            return false;
        }
        out.DeclareCreated(host.declarations, kListRest, name);
        return true;
    };
    const UINT cells = shape.Cells();
    const UINT capacity = shape.Capacity();
    if (!make(headers_, UINT64(cells) * 8u, L"LightGrid.Headers") || !make(list_, UINT64(capacity) * 4u, L"LightGrid.List"))
    {
        LOG_ERROR(logging::LogCategory::Render, "light grid: its buffers failed ({} cells, {} entries) -- no grid", cells, capacity);
        ReleaseSized();
        return false;
    }
    const auto structured = [&](ID3D12Resource* res, UINT count, UINT stride, D3D12_CPU_DESCRIPTOR_HANDLE srv,
                                D3D12_CPU_DESCRIPTOR_HANDLE uav) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = count;
        sd.Buffer.StructureByteStride = stride;
        device->CreateShaderResourceView(res, &sd, srv);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = count;
        ud.Buffer.StructureByteStride = stride;
        device->CreateUnorderedAccessView(res, nullptr, &ud, uav);
    };
    structured(headers_.Get(), cells, 8u, headersSrv_, headersUav_);
    structured(list_.Get(), capacity, 4u, listSrv_, listUav_);
    shape_ = shape;
    LOG_INFO(logging::LogCategory::Render, "light grid: made {} x {} x {} cells ({} px, {} slices), a list of {} entries: {:.2f} MB",
             shape.CellsX(), shape.CellsY(), shape.slices, shape.pixels, shape.slices, capacity,
             (double(cells) * 8.0 + double(capacity) * 4.0) / (1024.0 * 1024.0));
    return true;
}

void LightGrid::ReleaseSized()
{
    // Frames in flight may still read them: released once their frame NUMBER completed (rhi/DeferredRelease.h).
    if (headers_) { render::deferred::Retire(std::move(headers_), "lightgrid.headers"); }
    if (list_) { render::deferred::Retire(std::move(list_), "lightgrid.list"); }
    if (dumpReadback_) { render::deferred::Retire(std::move(dumpReadback_), "lightgrid.dump"); }
    dumpRequest_ = 0u; // a dump on its way is lost with its buffers: the asker sees no answer and asks again
    dumpFrame_ = 0u;
    shape_ = Shape{};
    ready_ = false;
}

bool LightGrid::MakeOneCell(ID3D12Device* device)
{
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2u;
    // The cell's header (0, LIGHT_GRID_WALK_ALL) and a list of one entry: read where the GPU reads, written once here.
    const std::uint32_t data[3] = { 0u, LIGHT_GRID_WALK_ALL, 0u };
    const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC d = BufferDesc(sizeof(data), D3D12_RESOURCE_FLAG_NONE);
    void* mapped = nullptr;
    const D3D12_RANGE none{ 0, 0 };
    if (FAILED(gpu::CreateDescriptorHeap(device, &hd, MemTag::LightsGrid, L"LightGrid.OneCellViews",
                                         IID_PPV_ARGS(&oneCellHeap_))) ||
        FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            MemTag::LightsGrid, L"LightGrid.OneCell", IID_PPV_ARGS(&oneCell_))) ||
        FAILED(oneCell_->Map(0, &none, &mapped)) || !mapped)
    {
        oneCell_.Reset();
        oneCellHeap_.Reset();
        return false;
    }
    std::memcpy(mapped, data, sizeof(data));
    oneCell_->Unmap(0, nullptr);
    const D3D12_CPU_DESCRIPTOR_HANDLE base = oneCellHeap_->GetCPUDescriptorHandleForHeapStart();
    oneCellHeadersSrv_ = base;
    oneCellListSrv_ = { base.ptr + device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) };
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.NumElements = 1u;
    sd.Buffer.StructureByteStride = 8u; // uint2
    device->CreateShaderResourceView(oneCell_.Get(), &sd, oneCellHeadersSrv_);
    sd.Buffer.FirstElement = 2u;        // the third uint
    sd.Buffer.StructureByteStride = 4u; // uint
    device->CreateShaderResourceView(oneCell_.Get(), &sd, oneCellListSrv_);
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE LightGrid::ReaderHeadersSrv(bool built) const
{
    return built && ready_ ? headersSrv_ : oneCellHeadersSrv_;
}

D3D12_CPU_DESCRIPTOR_HANDLE LightGrid::ReaderListSrv(bool built) const
{
    return built && ready_ ? listSrv_ : oneCellListSrv_;
}

void LightGrid::WriteReaderConstants(std::uint8_t* dest, bool built, std::uint32_t points, std::uint32_t spots) const
{
    if (built && ready_)
    {
        WriteConstants(dest, 0u, 1.0f);
        return;
    }
    // One cell over the whole screen and every depth, marked LIGHT_GRID_WALK_ALL: the reader walks `points` and `spots`.
    // The slices' (B, O, S) = (0, 1, 0) put every depth in slice 0 (log2(1) x 0); a cell of 65536 pixels holds any screen.
    LightGridConstants c{};
    c.lgZParams = Math::float4(0.0f, 1.0f, 0.0f, 0.0f);
    c.lgGrid = shader_shared::uint4(1u, 1u, 1u, 65536u);
    c.lgCounts = shader_shared::uint4(points, spots, 1u, 0u);
    c.lgMargin = Math::float4(kMarginScale, kMarginMetres, kSliceWiden, kHeatMapFullRed);
    std::memcpy(dest, &c, sizeof(c));
}

bool LightGrid::Reconcile(const Host& host, bool wanted, const Shape& shape)
{
    if (!host.device || !host.materials) { return false; }
    // What a reader binds while there is no grid (lights.grid 0, a failed one): made first, whatever is wanted.
    if (!oneCell_ && !oneCellFailed_ && !MakeOneCell(host.device))
    {
        oneCellFailed_ = true;
        LOG_ERROR(logging::LogCategory::Render, "light grid: the one-cell grid failed -- its readers (glass) skip their draws");
    }
    if (!wanted)
    {
        if (headers_ || list_)
        {
            LOG_INFO(logging::LogCategory::Render, "light grid: freed ({} cells) -- lights.grid is 0", shape_.Cells());
            ReleaseSized();
        }
        return true;
    }
    if (failed_) { return false; }
    if (!fixedMade_)
    {
        if (!MakeFixed(host))
        {
            failed_ = true;
            return false;
        }
        fixedMade_ = true;
    }
    if (ready_ && shape == shape_) { return true; }
    ReleaseSized();
    if (!MakeSized(host, shape))
    {
        failed_ = true;
        return false;
    }
    ready_ = true;
    return true;
}

void LightGrid::WriteConstants(std::uint8_t* dest, std::uint32_t heatMode, float colourScale) const
{
    const FrameParams& f = frame_;
    const float w = static_cast<float>(f.shape.width);
    const float h = static_cast<float>(f.shape.height);
    LightGridConstants c{};
    c.lgView = f.view;
    c.lgInvView = f.invView;
    c.lgProj = f.proj;
    c.lgProjZ = f.projZ;
    c.lgZParams = Math::float4(f.zParams.x, f.zParams.y, f.zParams.z, f.farDepth);
    c.lgGrid = shader_shared::uint4(f.shape.CellsX(), f.shape.CellsY(), f.shape.slices, f.shape.pixels);
    c.lgCounts = shader_shared::uint4(f.points, f.spots, f.shape.Capacity(), heatMode);
    c.lgScreen = Math::float4(w, h, 1.0f / std::max(w, 1.0f), 1.0f / std::max(h, 1.0f));
    c.lgMargin = Math::float4(kMarginScale, kMarginMetres, kSliceWiden, kHeatMapFullRed);
    c.lgSelfTest = shader_shared::uint4(f.selfTestArm, f.selfTestLamp, static_cast<std::uint32_t>(f.frame), 0u);
    c.lgDebug = Math::float4(colourScale, 0.0f, 0.0f, 0.0f);
    std::memcpy(dest, &c, sizeof(c));
}

void LightGrid::RecordCountersCopy(ID3D12GraphicsCommandList* cl, std::uint32_t slot, bool dump) const
{
    cl->CopyBufferRegion(countersReadback_.Get(), UINT64(slot) * kCounterBytes, counters_.Get(), 0, kCounterBytes);
    if (dump && dumpReadback_)
    {
        const UINT64 headerBytes = UINT64(shape_.Cells()) * 8u;
        const UINT64 listBytes = UINT64(shape_.Capacity()) * 4u;
        cl->CopyBufferRegion(dumpReadback_.Get(), 0, headers_.Get(), 0, headerBytes);
        cl->CopyBufferRegion(dumpReadback_.Get(), headerBytes, list_.Get(), 0, listBytes);
        cl->CopyBufferRegion(dumpReadback_.Get(), headerBytes + listBytes, counters_.Get(), 0, kCounterBytes);
    }
}

void LightGrid::RecordCountersZero(ID3D12GraphicsCommandList* cl) const
{
    cl->CopyBufferRegion(counters_.Get(), 0, zero_.Get(), 0, kCounterBytes);
}

void LightGrid::NoteCounters(std::uint32_t slot, std::uint64_t frame, bool verifyRan)
{
    if (slot >= pending_.size()) { return; }
    pending_[slot] = Pending{ frame, verifyRan, frame_.shape.Cells(), frame_.shape.Capacity(), frame_.points, frame_.spots,
                              frame_.farDepth };
}

bool LightGrid::NoteDump(ID3D12Device* device, std::uint32_t request, std::uint64_t frame, std::vector<Math::float4> points,
                         std::vector<Math::float4> spots, bool verifyRan)
{
    if (!device || !ready_) { return false; }
    const UINT64 bytes = UINT64(shape_.Cells()) * 8u + UINT64(shape_.Capacity()) * 4u + kCounterBytes;
    if (dumpReadback_ && dumpReadback_->GetDesc().Width < bytes)
    {
        render::deferred::Retire(std::move(dumpReadback_), "lightgrid.dump");
    }
    if (!dumpReadback_)
    {
        const D3D12_HEAP_PROPERTIES hp = Heap(D3D12_HEAP_TYPE_READBACK);
        const D3D12_RESOURCE_DESC d = BufferDesc(bytes, D3D12_RESOURCE_FLAG_NONE);
        if (FAILED(gpu::CreateCommittedResource(device, &hp, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MemTag::LightsGrid,
                                                L"LightGrid.DumpReadback", IID_PPV_ARGS(&dumpReadback_))))
        {
            LOG_ERROR(logging::LogCategory::Render, "light grid: the dump's readback ({} bytes) failed", bytes);
            return false;
        }
    }
    dumpRequest_ = request;
    dumpFrame_ = frame;
    dumpParams_ = frame_;
    dumpPoints_ = std::move(points);
    dumpSpots_ = std::move(spots);
    dumpVerify_ = verifyRan;
    return true;
}

void LightGrid::Poll(const std::function<bool(std::uint64_t)>& frameComplete)
{
    if (!frameComplete) { return; }
    // The slots whose frames completed, oldest frame first: two can land between polls (the GPU a frame behind), and
    // taken in slot order the older would read as stale behind the newer and never be counted.
    std::array<std::uint32_t, render::kFrameCount> order{};
    std::uint32_t ready = 0u;
    for (std::uint32_t slot = 0u; slot < pending_.size(); ++slot)
    {
        const Pending& p = pending_[slot];
        if (p.frame != 0u && frameComplete(p.frame)) { order[ready++] = slot; }
    }
    std::sort(order.begin(), order.begin() + ready,
              [this](std::uint32_t a, std::uint32_t b) { return pending_[a].frame < pending_[b].frame; });
    for (std::uint32_t k = 0u; k < ready; ++k)
    {
        const std::uint32_t slot = order[k];
        Pending& p = pending_[slot];
        const Pending was = p;
        const std::uint64_t frame = was.frame;
        const bool verifyRan = was.verifyRan;
        p = Pending{};
        if (frame <= stats_.sampleFrame || !countersReadback_) { continue; }
        const D3D12_RANGE range{ SIZE_T(slot * kCounterBytes), SIZE_T((slot + 1u) * kCounterBytes) };
        void* mapped = nullptr;
        if (FAILED(countersReadback_->Map(0, &range, &mapped)) || !mapped) { continue; }
        std::uint32_t c[kCounterCount];
        std::memcpy(c, static_cast<const std::uint8_t*>(mapped) + slot * kCounterBytes, sizeof(c));
        const D3D12_RANGE noWrite{ 0, 0 };
        countersReadback_->Unmap(0, &noWrite);

        stats_.valid = true;
        stats_.sampleFrame = frame;
        stats_.cells = was.cells;
        stats_.capacity = was.capacity;
        stats_.points = was.points;
        stats_.spots = was.spots;
        stats_.farDepth = was.farDepth;
        stats_.entries = c[LIGHT_GRID_COUNTER_ENTRIES];
        stats_.overflowCells = c[LIGHT_GRID_COUNTER_OVERFLOW];
        stats_.maxInCell = c[LIGHT_GRID_COUNTER_MAX_IN_CELL];
        stats_.verifyRan = verifyRan;
        stats_.verifyMisses = c[LIGHT_GRID_COUNTER_MISS_SCREEN];
        stats_.verifyPoints = c[LIGHT_GRID_COUNTER_VERIFY_POINTS];
        stats_.verifyHits = c[LIGHT_GRID_COUNTER_VERIFY_HITS];
        for (std::uint32_t i = 0u; i < 4u; ++i) { stats_.firstMiss[i] = c[LIGHT_GRID_COUNTER_FIRST_MISS + i]; }
        ++stats_.framesRead;
        stats_.overflowFrames += stats_.overflowCells != 0u ? 1u : 0u;
        if (verifyRan)
        {
            ++stats_.verifyFrames;
            stats_.verifyMissFrames += stats_.verifyMisses != 0u ? 1u : 0u;
            stats_.verifyMissesTotal += stats_.verifyMisses;
        }
        if (stats_.overflowCells != 0u)
        {
            LOG_WARNING_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Render,
                                  "light grid: {} cells' lists did not fit the budget ({} entries asked of {}): they walk "
                                  "every lamp -- raise lights.gridBudget", stats_.overflowCells, stats_.entries, stats_.capacity);
        }
        if (verifyRan && stats_.verifyMisses != 0u)
        {
            float depth = 0.0f;
            std::memcpy(&depth, &stats_.firstMiss[3], sizeof(depth));
            LOG_ERROR_THROTTLED(std::chrono::seconds(5), logging::LogCategory::Render,
                                "light grid verify: {} lamps reach a point but are not in its cell's list (frame {}); the "
                                "first: pixel ({}, {}) at depth {:.3f} m, cell {}, lamp {}", stats_.verifyMisses, frame,
                                stats_.firstMiss[0] & 0xFFFFu, stats_.firstMiss[0] >> 16, depth, stats_.firstMiss[1],
                                stats_.firstMiss[2]);
        }
    }

    if (dumpRequest_ != 0u && dumpFrame_ != 0u && frameComplete(dumpFrame_) && dumpReadback_)
    {
        const Shape& s = dumpParams_.shape;
        const size_t headerWords = size_t(s.Cells()) * 2u;
        const size_t listWords = size_t(s.Capacity());
        const D3D12_RANGE range{ 0, SIZE_T((headerWords + listWords) * 4u + kCounterBytes) };
        void* mapped = nullptr;
        if (SUCCEEDED(dumpReadback_->Map(0, &range, &mapped)) && mapped)
        {
            const auto* words = static_cast<const std::uint32_t*>(mapped);
            dump_.request = dumpRequest_;
            dump_.params = dumpParams_;
            dump_.headers.assign(words, words + headerWords);
            dump_.list.assign(words + headerWords, words + headerWords + listWords);
            std::memcpy(dump_.counters.data(), words + headerWords + listWords, kCounterBytes);
            dump_.verifyRan = dumpVerify_;
            dump_.points = std::move(dumpPoints_);
            dump_.spots = std::move(dumpSpots_);
            const D3D12_RANGE noWrite{ 0, 0 };
            dumpReadback_->Unmap(0, &noWrite);
            LOG_INFO(logging::LogCategory::Render, "light grid: frame {} copied back ({} cells, {} points, {} spots)",
                     dumpFrame_, s.Cells(), dump_.points.size(), dump_.spots.size());
        }
        dumpRequest_ = 0u;
        dumpFrame_ = 0u;
    }
}
