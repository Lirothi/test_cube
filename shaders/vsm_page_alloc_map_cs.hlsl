// Rung 2 / Step 20, pass 3 (allocate): one thread per word of the request's summary (see the touch pass). For a page requested this
// frame that is NOT resident, pop a free physical page from the free list (atomic decrement of
// FreeCount) and map it: write the page-table entry, claim the physical page's owner + last-frame,
// and append the physical page to the needs-render list (Step 22 will rasterize casters into it).
// If the pool is full (free list empty) the page stays not-resident and FailCount is bumped.
// The list ends with the empty pages and then the cached ones nobody asked for this frame, least recently requested
// last (vsm_page_alloc_freelist_cs.hlsl): a popped page that still holds a mapping is evicted first, as UE's
// AllocateNewPageMappings clears the previous owner's entry. That owner was not requested this frame (touch would have
// kept it out of the list) or, at the list's bottom, only as a coarse page -- which the pixels' pass does not map and the
// coarse pass never pops (MapPage) -- so no other thread of this pass maps it.
#include "vsm_page_alloc_common.hlsli"

#define VSM_PAGE_ALLOC_MAP_RS \
    "CBV(b0), " \
    "DescriptorTable(UAV(u0, numDescriptors=7, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))"

RWStructuredBuffer<uint> Request       : register(u0); // request bitfield (read)
RWStructuredBuffer<uint> PageTable     : register(u1); // virtual -> packed entry (rw)
RWStructuredBuffer<uint> PhysOwner     : register(u2); // physical -> virtual owner (write)
RWStructuredBuffer<uint> PhysLastFrame : register(u3); // physical -> last requested frame (write)
RWStructuredBuffer<uint> FreeList      : register(u4); // free physical indices (read/pop)
RWStructuredBuffer<uint> NeedsRender   : register(u5); // physical pages to render this frame (append)
RWStructuredBuffer<uint> AllocCounters : register(u6); // FREE (pop) / NEEDS / FAIL / COARSE_*

// Two dispatches (gMapPhase), a UAV barrier between them -- the light grid plan's L3, found item 1: the pages PIXELS asked
// for first, then those asked for only as coarse ones. The free list is [coarse in use | available | empty] (the free list
// pass): the pixels' pass pops from the end down to the bottom, evicting a coarse page in use when nothing else is left (its
// owner is no pixel's page, so no thread of that pass maps it); the coarse pass takes only what the pixels' pass left above
// the coarse pages in use -- a coarse page never evicts another one asked for this frame. FREE is the pixels' pass's alone,
// so the dynamic resolution (UpdateDynamicResolution) reads the pixels' load: the coarse pages are one a view whatever the
// bias, and counted with the rest they drove the bias to its ceiling and still overflowed.
void MapPage(uint i)
{
    const uint entry = PageTable[i];
    if ((entry & VSM_RESIDENT_BIT) != 0u) { return; } // already resident (touched)

    uint slot; // the free list's entry this page takes
    if (gMapPhase == 0u)
    {
        // Pop a free page: decrement FreeCount, use the pre-decrement value as a 1-based cursor.
        uint prevFree;
        InterlockedAdd(AllocCounters[VSM_CNT_FREE], 0xFFFFFFFFu, prevFree);
        if (prevFree == 0u || prevFree > gNumPages)
        {
            // Pool full (or underflow past empty) — leave not resident; sampling falls back.
            uint dummy;
            InterlockedAdd(AllocCounters[VSM_CNT_FAIL], 1u, dummy);
            return;
        }
        slot = prevFree - 1u;
    }
    else
    {
        // What the pixels' pass left (nothing writes FREE in this pass), above the coarse pages in use.
        const int left = (int)AllocCounters[VSM_CNT_FREE] - (int)AllocCounters[VSM_CNT_COARSE_LISTED];
        uint n;
        InterlockedAdd(AllocCounters[VSM_CNT_COARSE_POP], 1u, n);
        if (left <= 0 || n >= (uint)left)
        {
            uint dummy;
            InterlockedAdd(AllocCounters[VSM_CNT_COARSE_FAIL], 1u, dummy);
            return;
        }
        slot = AllocCounters[VSM_CNT_FREE] - 1u - n;
    }

    const uint phys = FreeList[slot];
    const uint previousOwner = PhysOwner[phys];
    if (previousOwner != VSM_INVALID && previousOwner < gNumEntries)
    {
        PageTable[previousOwner] = 0u;
        uint resident;
        InterlockedAdd(AllocCounters[VSM_CNT_RESIDENT], 0xFFFFFFFFu, resident); // it is no longer carried over
    }
    // ANY_LOD is set on a mapped page too: "mapped here" implies "resolvable here", so a sampler
    // tests one bit instead of two. The LOD offset field stays 0, which is what marks it as this
    // level's own page rather than a pointer to a coarser one.
    PageTable[i] = VSM_RESIDENT_BIT | VSM_ANY_LOD_BIT | (phys & VSM_PHYS_MASK);
    PhysOwner[phys] = i;
    PhysLastFrame[phys] = gCurFrame;

    uint nr;
    InterlockedAdd(AllocCounters[VSM_CNT_NEEDS], 1u, nr);
    if (nr < gNumPages) { NeedsRender[nr] = phys; }
}

[numthreads(64, 1, 1)]
[RootSignature(VSM_PAGE_ALLOC_MAP_RS)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    const uint t = dtid.x;
    if (t >= VsmSummaryWords()) { return; }
    uint summary = Request[gSummaryBase + t];
    while (summary != 0u)
    {
        const uint word = t * 32u + firstbitlow(summary);
        summary &= summary - 1u;
        const uint pixels = Request[word];
        uint bits = gMapPhase == 0u ? pixels : (Request[gCoarseBase + word] & ~pixels);
        while (bits != 0u)
        {
            const uint i = word * 32u + firstbitlow(bits);
            bits &= bits - 1u;
            MapPage(i);
        }
    }
}
