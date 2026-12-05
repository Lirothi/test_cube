// Rung 2 / Step 20: shared constants + constant buffer for the VSM page-allocation compute
// passes (init / touch / build-free / allocate). Mirrors the vsm:: packing in VirtualShadowMap.h
// and the VsmAllocConstants CPU struct. The page table maps a virtual page -> a packed entry:
//   bit 31     : resident
//   bits 0..15 : physical page index (0..kPoolPageCount-1)
#ifndef VSM_PAGE_ALLOC_COMMON_HLSLI
#define VSM_PAGE_ALLOC_COMMON_HLSLI
// The entry bit layout lives in vsm_addressing.hlsli -- ONE definition shared with the samplers,
// because a page-table format that is spelled out in two places is a format that will drift.
#include "vsm_addressing.hlsli"

static const uint VSM_RESIDENT_BIT = VSM_RESIDENT_BIT_C;
static const uint VSM_PHYS_MASK    = VSM_PHYS_MASK_C;
static const uint VSM_INVALID      = 0xFFFFFFFFu; // "no owner" sentinel for a free physical page

// AllocCounters[] slot layout (a small RWStructuredBuffer<uint>). Reset each frame in the touch
// pass; freeCount is built by build-free and consumed (atomic pop) by allocate.
static const uint VSM_CNT_FREE     = 0u; // # free physical pages this frame (free-list length / the pixels' pages' pop cursor)
static const uint VSM_CNT_NEEDS    = 1u; // # pages newly allocated this frame (needs-render list length)
static const uint VSM_CNT_FAIL     = 2u; // # pages PIXELS asked for that could not allocate (pool full)
static const uint VSM_CNT_RESIDENT = 3u; // # resident pages carried over (build-free survivors); + NEEDS = total resident
// The light grid plan's L3, found item 1 (2026-12-05): the coarse pages yield to the pixels' pages. 512 shadowed points
// mark 3072 coarse pages into a pool of 2048; walked in one pass with the pixels' pages they took it first, refused 1346
// pages, and the dynamic resolution, reading that as the pixels' load, coarsened every lamp (requested ~1010 -> ~200).
static const uint VSM_CNT_COARSE_FAIL   = 4u; // # pages asked for only as coarse ones that found no room
static const uint VSM_CNT_COARSE_LISTED = 5u; // # resident pages asked for only as coarse ones: the free list's first entries
static const uint VSM_CNT_COARSE_POP    = 6u; // the coarse pass's pop cursor, counted up from the pixels' pass's end
static const uint VSM_CNT_COUNT    = 7u; // number of counter slots (the buffer holds 8: vsm::kAllocCounterWords)

cbuffer VsmAllocCB : register(b0)
{
    uint gNumEntries;    // kPageTableEntries (virtual pages across all views×levels)
    uint gNumPages;      // kPoolPageCount (physical pages)
    uint gCurFrame;      // renderer total frame number (low 32 bits) — LRU clock
    uint gLruThreshold;  // free a resident page unrequested for >= this many frames
    // ...or for >= this many frames when the last render found it dirty (0 = off): the setup redraws every dirty resident
    // page, so a page nobody asks for would be redrawn every frame under wind for all of gLruThreshold.
    uint gRedrawUnrequestedFrames;
    uint gCoarseBase;    // the coarse pages' bitfield in the request buffer (vsm_page_request_cs.hlsl MarkCoarsePages)
    uint gCoarseCache;   // vsm::g_coarseCacheDynamic: a page asked for only as a coarse one is a kind of its own
    uint gSummaryBase;   // the summary in the request buffer: a bit per word of the bitfields (vsm_page_request_cs.hlsl MarkBit)
    uint gNumViews;      // the views the page table holds
    // The views in use this frame (vsm::ActiveViews, the light grid plan's «Попутная правка»): [0, gViewsLowEnd) and
    // [gViewsHighBegin, gViewsHighEnd); the extra spot views between hold no light. All 0 = every view of gNumViews.
    uint gViewsLowEnd;
    uint gViewsHighBegin;
    uint gViewsHighEnd;
    // vsm_page_alloc_map_cs.hlsl's pass: 0 the pages pixels asked for, 1 then those asked for only as coarse ones (the
    // other passes ignore it).
    uint gMapPhase;
};

// The views in use: how many, the r-th of them, and whether a view is one.
uint VsmActiveViewCount() { return gViewsLowEnd == 0u ? gNumViews : gViewsLowEnd + (gViewsHighEnd - gViewsHighBegin); }
uint VsmActiveView(uint r) { return r < gViewsLowEnd ? r : gViewsHighBegin + (r - gViewsLowEnd); }
bool VsmViewActive(uint view)
{
    return gViewsLowEnd == 0u || view < gViewsLowEnd || (view >= gViewsHighBegin && view < gViewsHighEnd);
}

// The summary's words: what touch and allocate walk, one thread a word. The bits of a word of it name the bitfields' words with marks.
uint VsmSummaryWords() { return (((gNumEntries + 31u) / 32u) + 31u) / 32u; }

// Is virtual page `page` set in the request bitfield -- asked for by a pixel (the coarse marks lie at gCoarseBase)?
bool VsmRequested(RWStructuredBuffer<uint> req, uint page)
{
    return (req[page >> 5u] & (1u << (page & 31u))) != 0u;
}

#endif // VSM_PAGE_ALLOC_COMMON_HLSLI
