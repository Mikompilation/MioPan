#ifndef MIOPAN_MEMORY_H
#define MIOPAN_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 *  The emulated EE memory.
 *
 *  The PS2 build splits 32 MB of RAM into regions at fixed addresses with
 *  fixed sizes (the map in system/os/system.h).  Those addresses cannot simply
 *  go away: the ROM code is written against them, and the game's own files
 *  and its saves carry them too (the event scripts' cursors, the message
 *  pak).  So on the host an EE address is a NAME for a place, not the place,
 *  and no region is limited to the size the PS2 could spare:
 *
 *    * The heaps (system, mem_util, model/outgame, debug, effects) keep their
 *      PS2 base and size, and GROW: an allocation the PS2's heap could not
 *      have satisfied takes a further host block instead of failing
 *      (common/my_malloc.c).  Memory is spent only once something needs it.
 *    * The buffers the game loads files into end to end -- the room area and
 *      the event and message paks -- cannot grow that way, so each has a host
 *      block of its own, a few times the PS2's size.  An EE address inside
 *      the PS2's span of such a region resolves into its block; the room
 *      loader reaches the rest through host pointers.
 *    * Everything else -- DMA rings, the photo and 2D texture areas, the
 *      effects' frame stash, the heaps' bases -- keeps one flat image laid out
 *      as on the PS2.  Regions the PS2 time-shared still share here.
 *
 *  Every block is a calloc() placed where no EE address can collide with it
 *  (see AllocateBlock() in the .cpp); there is no platform-specific code.
 *
 *  MIOPAN_PS2_MEMORY=1 in the environment puts every limit back: regions at
 *  the PS2's sizes, heaps that do not grow, and the SPU's sound RAM at 2 MB
 *  rather than 8 (MioPan_SpuRamSize(), sdk/iop_libsd.cpp).  It is the A/B for
 *  "does this also happen with the PS2's memory?".
 * ------------------------------------------------------------------------ */
typedef enum
{
    MIOPAN_REGION_EVENT_DATA = 0,   /* EVENT_DATA_ADDR     event macro pak    */
    MIOPAN_REGION_MSG_DATA,         /* MSG_DATA_ADDR       message pak        */
    MIOPAN_REGION_ROOM_DATA,        /* ROOM1_DATA_ADDR     the room area      */
    MIOPAN_REGION_RESIDENT_2D,      /* port: the resident 2D pak (below)     */
    MIOPAN_REGION_COUNT
} MioPan_MemRegion;

/* The resident 2D pak's EE name.  The ROM loads that pak to PACKET2D_ADDR,
 * which the photo codec, the effects' frame stash and the photo capture all
 * reuse as scratch -- harmless on the PS2, where the pak only has to last
 * until it is in VRAM, but the port reads it again later (the RmlUi menus'
 * window art).  So it gets a region of its own, under an address no ROM code
 * or file uses: above the EE window, below the cache-mode bits. */
#define MIOPAN_RESIDENT_2D_ADDR     0x06000000u

void  MioPan_InitPs2Memory(void);
int   MioPan_TryGetHostPointer(uintptr_t address, void **host_ptr);
void *MioPan_GetHostPointer(uintptr_t address);
int   MioPan_IsPs2Address(uintptr_t address);

/* Inverse of MioPan_GetHostPointer: host pointer -> EE address, 0 if the
 * pointer is not inside emulated memory, or lies past the PS2's size of its
 * region and so has no EE address.  Needed by anything that has to persist a
 * pointer outside the process -- see the save-block fixups in
 * system/mc/prg/mc_set_data.c. */
uintptr_t MioPan_GetPs2Address(const void *host_ptr);

/* A region's host block and its size there, and the size the PS2 gave it.
 * Bound a load with MioPan_RegionSize(), never with the gap between two
 * entries of the memory map. */
void        *MioPan_RegionHost(MioPan_MemRegion region);
unsigned int MioPan_RegionSize(MioPan_MemRegion region);
unsigned int MioPan_RegionPs2Size(MioPan_MemRegion region);

/* Non-zero while MIOPAN_PS2_MEMORY is set: the heaps must not grow, and SPU RAM
 * is the PS2's 2 MB. */
int MioPan_MemoryPs2Limits(void);

/* A zero-filled, 64-byte aligned host block of `size` bytes for a heap to
 * grow into, placed where no EE address can collide with it; NULL if the host
 * has none.  Never freed: a heap keeps the blocks it grew into for reuse. */
void *MioPan_MemoryAllocateBlock(size_t size);

/* Bytes from `address` (EE or host) to the end of the emulated block holding
 * it; 0 if it is not emulated memory.  Lets a writer refuse to run off the
 * end of a region rather than corrupt whatever sits after it. */
size_t MioPan_MemoryBytesAvailable(uintptr_t address);

#ifdef __cplusplus
}
#endif

#endif /* MIOPAN_MEMORY_H */
