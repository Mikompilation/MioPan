/* ==========================================================================
 *  miopan/miopan_memory.cpp
 *
 *  Where each EE address really lives on the host.  The model is described in
 *  miopan_memory.h; in short, the buffers the game loads files into end to
 *  end have host blocks of their own, larger than the PS2's, the heaps grow
 *  into further blocks this file hands out, and the rest of the EE window
 *  keeps one flat image laid out as on the PS2.
 *
 *  Everything here is standard C: calloc() for the blocks, getenv() for the
 *  A/B switch.  No host block may share a value with an EE address, and the
 *  allocator, not this file, decides where a block lands -- so a block that
 *  lands too low is held aside while the next is asked for (AllocateBlock).
 *
 *  Why the heaps grow rather than start big: a debug C runtime fills every
 *  byte it hands out (MSVC's writes calloc()'s zeroes itself), so a region
 *  reserved "just in case" costs its whole size in RAM the moment it exists.
 *  Measured: 0.7 GB of generous up-front heaps took the Debug build's working
 *  set at the title from 263 MB to 970 MB.  Growing on demand spends nothing
 *  until the PS2's own limit is actually reached.
 * ======================================================================== */

#include "miopan_memory.h"

#include "../system/os/system.h"    /* the EE memory map the regions name */

#include <SDL3/SDL_log.h>

#include <stdlib.h>
#include <string.h>

/* The EE window: from the bottom of the game's memory to one megabyte past
 * the devkit's 80 MB -- effect_sub.c's InitEffectSub() parks the Z-buffer
 * stash at EFFECT_ZBUF_ADDR (0x5000000, 0x46000 bytes), which the prototype
 * could only have run with TOOL memory present. */
#define MIOPAN_PS2_RAM_BASE       0x00400000u
#define MIOPAN_PS2_RAM_END        0x05100000u
#define MIOPAN_PS2_RAM_SIZE       (MIOPAN_PS2_RAM_END - MIOPAN_PS2_RAM_BASE)
#define MIOPAN_SCRATCHPAD_BASE    0x70000000u
#define MIOPAN_SCRATCHPAD_SIZE    0x00004000u

/* The cache-mode bits.  The ROM ORs 0x20000000 (uncached) or 0x30000000
 * (uncached accelerated) into an address it hands to DMA; the RAM behind it
 * is the same. */
#define MIOPAN_EE_CACHE_BITS      0x30000000u

/* No host block may start below this.  Every value an EE address can take --
 * the window, its cache-mode aliases, the port's own region names above the
 * window -- is under 1 GB, and a host pointer in that range could be taken
 * for one and resolved a second time. */
#define MIOPAN_HOST_FLOOR         0x40000000u

#define MIOPAN_MB(n)              ((unsigned int)(n) << 20)

typedef struct
{
    const char    *name;
    uintptr_t      ee_base;     /* its EE name                                */
    unsigned int   ps2_size;    /* the PS2's size; EE addresses resolve inside */
    unsigned int   host_size;   /* the size it is meant to have on the host   */
    int            port_only;   /* no PS2 counterpart: the A/B leaves it be   */
    unsigned int   size;        /* the size it got                            */
    unsigned char *host;        /* its base, 64-byte aligned                  */
    void          *block;       /* what calloc() returned, NULL if borrowed   */
} MioPanRegion;

/* The buffers files are loaded into end to end.  A few times the PS2's size
 * each: room for a pak bigger than the disc's (a translation's message pak, a
 * modded room) without reserving memory nobody will touch -- in a debug
 * build every byte here is written once at boot.  The heaps are not here:
 * they grow instead (common/my_malloc.c). */
static MioPanRegion regions[MIOPAN_REGION_COUNT] =
{
    /* MIOPAN_REGION_EVENT_DATA / MSG_DATA: the two paks the game keeps
     * resident by EE address, cursors into the first going into saves.  Both
     * address their contents as offsets from the base (EvBinChangeAddr4), so
     * a bigger pak works unchanged. */
    { "event data",      EVENT_DATA_ADDR,
      MSG_DATA_ADDR - EVENT_DATA_ADDR,          MIOPAN_MB(2),  0 },
    { "message data",    MSG_DATA_ADDR,
      ROOM1_DATA_ADDR - MSG_DATA_ADDR,          MIOPAN_MB(2),  0 },
    /* MIOPAN_REGION_ROOM_DATA: MapLoadInit() lays the door and sky data and
     * both room buffers over everything from ROOM1_DATA_ADDR up to the next
     * region and splits what is left in half -- ROOM2_DATA_ADDR is a label.
     * Four times the PS2's 0x820000: about 16 MB a room. */
    { "room data",       ROOM1_DATA_ADDR,
      MEM_UTIL_HEAP_ADDR - ROOM1_DATA_ADDR,     MIOPAN_MB(32), 0 },
    /* MIOPAN_REGION_RESIDENT_2D: see MIOPAN_RESIDENT_2D_ADDR.  The pak is at
     * most 0x118000 bytes on the disc -- the PS2 loaded it over the effects'
     * two 0x8c000 work areas. */
    { "resident 2D pak", MIOPAN_RESIDENT_2D_ADDR,
      MIOPAN_MB(2),                             MIOPAN_MB(2),  1 },
};

static unsigned char *ee_image;           /* the rest of the window, PS2 layout */
static void          *ee_image_block;
static unsigned char  ps2_scratchpad[MIOPAN_SCRATCHPAD_SIZE];
static int            ps2_memory_initialized;
static int            ps2_sizes;          /* MIOPAN_PS2_MEMORY=1 */

/* The span covering every host block, so a value that is in none of them is
 * turned away with two compares. */
static uintptr_t      host_lo;
static uintptr_t      host_hi;

/* One compare: an address below `base` wraps round to more than `size`. */
static int InSpan(uintptr_t address, uintptr_t base, size_t size)
{
    return address - base < size;
}

static void NoteHostSpan(const unsigned char *base, size_t size)
{
    if (base == NULL || size == 0)
    {
        return;
    }

    if (host_lo == 0 || (uintptr_t)base < host_lo)
    {
        host_lo = (uintptr_t)base;
    }
    if ((uintptr_t)base + size > host_hi)
    {
        host_hi = (uintptr_t)base + size;
    }
}

/* A block at `base` that some EE address could be mistaken for a pointer
 * into: anything under the floor, or across the scratchpad's EE address. */
static int CollidesWithEe(uintptr_t base, size_t size)
{
    return base < MIOPAN_HOST_FLOOR ||
           (base < MIOPAN_SCRATCHPAD_BASE + MIOPAN_SCRATCHPAD_SIZE &&
            base + size > MIOPAN_SCRATCHPAD_BASE);
}

/* calloc() `size` bytes, 64-byte aligned, where no EE address can collide
 * with them.  The allocator chooses the address, so a block that lands too
 * low is held aside while the next is asked for -- which forces that one
 * elsewhere -- and the rejects are released after.
 *
 * A release C runtime takes a block this size straight from the OS, already
 * zero and untouched; a debug one writes every byte of it.  Either way it is
 * only ever asked for what the game is about to use (see the file banner). */
static unsigned char *AllocateBlock(const char *name, size_t size,
                                    void **block_out)
{
    void          *reject[8];
    int            rejected = 0;
    void          *block;
    unsigned char *base = NULL;

    for (;;)
    {
        block = calloc(1, size + 64);
        if (block == NULL)
        {
            break;
        }

        base = (unsigned char *)(((uintptr_t)block + 63) & ~(uintptr_t)63);
        if (CollidesWithEe((uintptr_t)base, size) == 0)
        {
            break;
        }

        if (rejected == (int)(sizeof(reject) / sizeof(reject[0])))
        {
            SDL_Log("[port] memory: the %s landed at %p, where EE addresses "
                    "live -- address translation is unreliable",
                    name, (void *)base);
            break;
        }
        reject[rejected++] = block;
    }

    while (rejected > 0)
    {
        free(reject[--rejected]);
    }

    *block_out = block;
    return (block != NULL) ? base : NULL;
}

static void AllocateRegion(MioPanRegion *r)
{
    unsigned int want = r->host_size;

    if (ps2_sizes != 0 && r->port_only == 0)
    {
        want = r->ps2_size;
    }
    if (want < r->ps2_size)
    {
        want = r->ps2_size;
    }

    r->host = AllocateBlock(r->name, want, &r->block);
    r->size = want;

    if (r->host == NULL && want > r->ps2_size)
    {
        SDL_Log("[port] memory: no 0x%x bytes for the %s; trying the PS2's 0x%x",
                want, r->name, r->ps2_size);
        r->host = AllocateBlock(r->name, r->ps2_size, &r->block);
        r->size = r->ps2_size;
    }

    if (r->host == NULL)
    {
        /* Last resort for a region inside the window: borrow its span of the
         * flat image, which is exactly what the PS2 gave it. */
        if (ee_image != NULL &&
            InSpan(r->ee_base, MIOPAN_PS2_RAM_BASE, MIOPAN_PS2_RAM_SIZE) &&
            r->ee_base + r->ps2_size <= MIOPAN_PS2_RAM_END)
        {
            r->host = ee_image + (r->ee_base - MIOPAN_PS2_RAM_BASE);
            r->size = r->ps2_size;
            SDL_Log("[port] memory: the %s falls back to its PS2 span", r->name);
        }
        else
        {
            r->size = 0;
            SDL_Log("[port] memory: the %s could not be allocated", r->name);
        }
        return;
    }

    NoteHostSpan(r->host, r->size);
}

static void LogMemoryMap(void)
{
    int i;

    SDL_Log("[port] memory: EE image 0x%08x..0x%08x at %p%s",
            MIOPAN_PS2_RAM_BASE, MIOPAN_PS2_RAM_END, (void *)ee_image,
            ps2_sizes != 0 ? " (MIOPAN_PS2_MEMORY: the PS2's limits)" : "");

    for (i = 0; i < MIOPAN_REGION_COUNT; i++)
    {
        const MioPanRegion *r = &regions[i];

        SDL_Log("[port] memory: %-15s EE 0x%08x  PS2 0x%07x  host 0x%08x at %p",
                r->name, (unsigned int)r->ee_base, r->ps2_size, r->size,
                (void *)r->host);
    }
}

void MioPan_InitPs2Memory(void)
{
    if (ps2_memory_initialized == 0)
    {
        const char *env = getenv("MIOPAN_PS2_MEMORY");
        int         i;

        ps2_sizes = (env != NULL && env[0] == '1');

        ee_image = AllocateBlock("EE image", MIOPAN_PS2_RAM_SIZE, &ee_image_block);
        if (ee_image == NULL)
        {
            SDL_Log("[port] memory: the EE image (0x%x bytes) could not be "
                    "allocated", MIOPAN_PS2_RAM_SIZE);
        }
        NoteHostSpan(ee_image, MIOPAN_PS2_RAM_SIZE);

        for (i = 0; i < MIOPAN_REGION_COUNT; i++)
        {
            AllocateRegion(&regions[i]);
        }

        ps2_memory_initialized = 1;
        LogMemoryMap();
    }
    else if (ee_image != NULL)
    {
        // Re-entry (InitSystemON runs after something resolved an address
        // early): wipe rather than realloc, so existing translated pointers
        // stay valid.
        memset(ee_image, 0, MIOPAN_PS2_RAM_SIZE);

        for (int i = 0; i < MIOPAN_REGION_COUNT; i++)
        {
            if (regions[i].block != NULL)
            {
                memset(regions[i].host, 0, regions[i].size);
            }
        }
    }

    memset(ps2_scratchpad, 0, sizeof(ps2_scratchpad));
}

static unsigned char *RegionEeSpanToHost(uintptr_t clean)
{
    int i;

    for (i = 0; i < MIOPAN_REGION_COUNT; i++)
    {
        const MioPanRegion *r = &regions[i];

        if (r->host != NULL && InSpan(clean, r->ee_base, r->ps2_size))
        {
            return r->host + (clean - r->ee_base);
        }
    }

    return NULL;
}

int MioPan_IsPs2Address(uintptr_t address)
{
    uintptr_t clean;
    int       i;

    clean = address & ~(uintptr_t)MIOPAN_EE_CACHE_BITS;
    if (InSpan(clean, MIOPAN_PS2_RAM_BASE, MIOPAN_PS2_RAM_SIZE))
    {
        return 1;
    }

    for (i = 0; i < MIOPAN_REGION_COUNT; i++)
    {
        if (InSpan(clean, regions[i].ee_base, regions[i].ps2_size))
        {
            return 1;
        }
    }

    return InSpan(address, MIOPAN_SCRATCHPAD_BASE, MIOPAN_SCRATCHPAD_SIZE);
}

int MioPan_TryGetHostPointer(uintptr_t address, void **host_ptr)
{
    unsigned char *host;
    uintptr_t      clean;
    int            i;

    if (host_ptr == 0)
    {
        return 0;
    }

    if (address == 0)
    {
        *host_ptr = 0;
        return 1;
    }

    if (InSpan(address, MIOPAN_SCRATCHPAD_BASE, MIOPAN_SCRATCHPAD_SIZE))
    {
        *host_ptr = ps2_scratchpad + (address - MIOPAN_SCRATCHPAD_BASE);
        return 1;
    }

    if (ps2_memory_initialized == 0)
    {
        MioPan_InitPs2Memory();
    }

    // Already a host pointer into emulated memory (a heap hands out host
    // pointers: my_mallocInit translates its base once).  Tested before the
    // EE spans, so nothing is ever translated twice.
    if (InSpan(address, host_lo, host_hi - host_lo))
    {
        if (ee_image != NULL &&
            InSpan(address, (uintptr_t)ee_image, MIOPAN_PS2_RAM_SIZE))
        {
            *host_ptr = (void *)address;
            return 1;
        }

        for (i = 0; i < MIOPAN_REGION_COUNT; i++)
        {
            const MioPanRegion *r = &regions[i];

            if (r->block != NULL && InSpan(address, (uintptr_t)r->host, r->size))
            {
                *host_ptr = (void *)address;
                return 1;
            }
        }
    }

    // An EE address: a region's own block if it has one, else the image.
    clean = address & ~(uintptr_t)MIOPAN_EE_CACHE_BITS;

    host = RegionEeSpanToHost(clean);
    if (host != NULL)
    {
        *host_ptr = host;
        return 1;
    }

    if (ee_image != NULL &&
        InSpan(clean, MIOPAN_PS2_RAM_BASE, MIOPAN_PS2_RAM_SIZE))
    {
        *host_ptr = ee_image + (clean - MIOPAN_PS2_RAM_BASE);
        return 1;
    }

    return 0;
}

void *MioPan_GetHostPointer(uintptr_t address)
{
    void *host_ptr;

    if (MioPan_TryGetHostPointer(address, &host_ptr) != 0)
    {
        return host_ptr;
    }

    return (void *)address;
}

// The inverse of MioPan_TryGetHostPointer, and the reason it exists: the
// emulated EE memory is ordinary allocations whose bases differ in every
// process.  A host pointer into it is therefore meaningless once it leaves
// the process -- which is exactly what happens when a memory-card save block
// stores one (see mc_set_data.c's pointer fixups).  Converting back to the EE
// address the PS2 would have held makes the value stable across runs and makes
// the save file hold what the ROM's file held.
//
// Returns 0 for a pointer that is not inside emulated memory, and for one past
// the PS2's size of its region, which no EE address can name; callers treat
// that as "not a translatable pointer" and leave it alone.
uintptr_t MioPan_GetPs2Address(const void *host_ptr)
{
    uintptr_t p = (uintptr_t)host_ptr;
    int       i;

    if (host_ptr == 0)
    {
        return 0;
    }

    if (ee_image != NULL && InSpan(p, (uintptr_t)ee_image, MIOPAN_PS2_RAM_SIZE))
    {
        return MIOPAN_PS2_RAM_BASE + (p - (uintptr_t)ee_image);
    }

    for (i = 0; i < MIOPAN_REGION_COUNT; i++)
    {
        const MioPanRegion *r = &regions[i];

        if (r->block != NULL && InSpan(p, (uintptr_t)r->host, r->size))
        {
            static int warned[MIOPAN_REGION_COUNT];
            uintptr_t  offset = p - (uintptr_t)r->host;

            if (offset < r->ps2_size)
            {
                return r->ee_base + offset;
            }

            if (warned[i] == 0)
            {
                warned[i] = 1;
                SDL_Log("[port] memory: %p is 0x%x into the %s, past the PS2's "
                        "0x%x -- it has no EE address", host_ptr,
                        (unsigned int)offset, r->name, r->ps2_size);
            }
            return 0;
        }
    }

    if (InSpan(p, (uintptr_t)ps2_scratchpad, MIOPAN_SCRATCHPAD_SIZE))
    {
        return MIOPAN_SCRATCHPAD_BASE + (p - (uintptr_t)ps2_scratchpad);
    }

    return 0;
}

void *MioPan_RegionHost(MioPan_MemRegion region)
{
    if (ps2_memory_initialized == 0)
    {
        MioPan_InitPs2Memory();
    }

    return regions[region].host;
}

unsigned int MioPan_RegionSize(MioPan_MemRegion region)
{
    if (ps2_memory_initialized == 0)
    {
        MioPan_InitPs2Memory();
    }

    return regions[region].size;
}

unsigned int MioPan_RegionPs2Size(MioPan_MemRegion region)
{
    return regions[region].ps2_size;
}

int MioPan_MemoryPs2Limits(void)
{
    if (ps2_memory_initialized == 0)
    {
        MioPan_InitPs2Memory();
    }

    return ps2_sizes;
}

void *MioPan_MemoryAllocateBlock(size_t size)
{
    void *block;

    if (ps2_memory_initialized == 0)
    {
        MioPan_InitPs2Memory();
    }

    // The block itself is never freed, so its calloc() result is dropped once
    // the aligned base is in hand.
    return AllocateBlock("heap growth", size, &block);
}

size_t MioPan_MemoryBytesAvailable(uintptr_t address)
{
    void     *host;
    uintptr_t p;
    int       i;

    if (MioPan_TryGetHostPointer(address, &host) == 0 || host == NULL)
    {
        return 0;
    }

    p = (uintptr_t)host;

    for (i = 0; i < MIOPAN_REGION_COUNT; i++)
    {
        const MioPanRegion *r = &regions[i];

        if (r->host != NULL && InSpan(p, (uintptr_t)r->host, r->size))
        {
            return (size_t)((uintptr_t)r->host + r->size - p);
        }
    }

    if (ee_image != NULL && InSpan(p, (uintptr_t)ee_image, MIOPAN_PS2_RAM_SIZE))
    {
        return (size_t)((uintptr_t)ee_image + MIOPAN_PS2_RAM_SIZE - p);
    }

    if (InSpan(p, (uintptr_t)ps2_scratchpad, MIOPAN_SCRATCHPAD_SIZE))
    {
        return (size_t)((uintptr_t)ps2_scratchpad + MIOPAN_SCRATCHPAD_SIZE - p);
    }

    return 0;
}
