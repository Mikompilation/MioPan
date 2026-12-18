/* ==========================================================================
 *  miopan_drawcheck.cpp  (does drawing twice draw the same -- miopan_replay.h)
 *
 *  A tick that does not complete an original frame draws and does nothing
 *  else, so it must leave the game as it found it and put up what the last
 *  whole frame did.  Two checks, both blind to what the code means:
 *
 *  mem   The program's own variables and, every 16th time, the emulated RAM
 *        (listed as ram, by PS2 address), before and after such a tick's drawing.
 *        One that changed is logic running in the draw path.
 *  draw  The draw list, against the whole frames' on either side of it.
 *        FLICKER: a kind of draw both of those have more of.  ODD: a draw
 *        neither has, so something moved that should have stood still.
 *
 *  MIOPAN_DRAW_CHECK=<file> turns it on; tools/replay/drawcheck.py puts names
 *  to the addresses.  Needs the linker's section symbols: MinGW only.
 * ======================================================================== */

#include "miopan_replay.h"

#include "../miopan_memory.h"
#include "../os/miopan_step.h"
#include "../rendering/miopan_renderer.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__MINGW32__)
extern "C" char __data_start__, __data_end__, __bss_start__, __bss_end__, __ImageBase;
#endif

namespace
{

struct Seen
{
    unsigned int count = 0;
    unsigned int first = 0;
};

const char *g_path = nullptr;
bool g_whole = false;           /* check whole frames' drawing instead */
unsigned int g_ticks = 0;       /* checked ticks in between */

#if defined(__MINGW32__)
struct Region
{
    char *start;
    char *end;
    std::vector<char> before;
};
Region g_regions[3] = {
    {&__data_start__, &__data_end__, {}},
    {&__bss_start__, &__bss_end__, {}},
    {nullptr, nullptr, {}},
};
unsigned int g_checks = 0;
#endif
std::map<uint64_t, Seen> g_memory;

using Draws = std::vector<MioPan_DrawSignature>;
Draws g_last_whole;
std::vector<Draws> g_between;
std::map<std::string, Seen> g_draws;

bool On()
{
    static bool read = false;
    if (!read)
    {
        read = true;
        const char *path = SDL_getenv("MIOPAN_DRAW_CHECK");
        g_path = path != nullptr && path[0] != '\0' ? path : nullptr;
        g_whole = SDL_getenv("MIOPAN_DRAW_CHECK_WHOLE") != nullptr;
    }
    return g_path != nullptr;
}

void Note(Seen &seen)
{
    if (seen.count++ == 0)
    {
        seen.first = MioPan_StepFrameCount();
    }
}

void Write()
{
    FILE *file = static_cast<FILE *>(MioPan_ReplayOpenFile(g_path, "wb"));
    if (file == nullptr)
    {
        return;
    }
    std::fprintf(file, "ticks\t%u\n", g_ticks);
    for (const auto &[address, seen] : g_memory)
    {
        std::fprintf(file, "%s\t%llx\t%u\t%u\n", address >> 63 ? "ram" : "mem",
                     (unsigned long long)(address & ~(1ull << 63)), seen.count,
                     seen.first);
    }
    for (const auto &[what, seen] : g_draws)
    {
        std::fprintf(file, "draw\t%s\t%u\t%u\n", what.c_str(), seen.count, seen.first);
    }
    std::fclose(file);
}

/* What kind of draw it is, leaving out everything that moves. */
std::string Kind(const MioPan_DrawSignature &draw)
{
    char text[96];
    SDL_snprintf(text, sizeof(text), "%s verts %u tex %dx%d blend %d",
                 draw.kind == 0 ? "2D" : draw.kind == 1 ? "3D" : "shadow",
                 draw.vertices, draw.texture_width, draw.texture_height, draw.blend);
    return text;
}

void Compare(const Draws &before, const Draws &now, const Draws &after)
{
    std::unordered_map<uint64_t, int> known;
    std::map<std::string, int> count_before;
    std::map<std::string, int> count_now;
    std::map<std::string, int> count_after;
    for (const auto &draw : before)
    {
        known[draw.hash]++;
        count_before[Kind(draw)]++;
    }
    for (const auto &draw : after)
    {
        known[draw.hash]++;
        count_after[Kind(draw)]++;
    }
    for (const auto &draw : now)
    {
        const std::string kind = Kind(draw);
        count_now[kind]++;
        if (known.find(draw.hash) == known.end())
        {
            /* Say what is new about it, next to its own kind. */
            bool place = false;
            bool data = false;
            for (const Draws *whole : {&before, &after})
            {
                for (const auto &other : *whole)
                {
                    if (Kind(other) == kind)
                    {
                        place = place || other.place == draw.place;
                        data = data || other.data == draw.data;
                    }
                }
            }
            Note(g_draws["ODD " + kind + (place ? "" : " place") + (data ? "" : " data")]);
        }
    }
    for (const auto &[kind, count] : count_before)
    {
        const auto later = count_after.find(kind);
        const int both = later == count_after.end() ? 0 : std::min(count, later->second);
        if (count_now[kind] < both)
        {
            Note(g_draws["FLICKER " + kind]);
        }
    }
}

} // namespace

extern "C" {

void MioPan_DrawCheckBefore(void)
{
#if defined(__MINGW32__)
    if (!On() || (MioPan_StepFrame() != 0) != g_whole)
    {
        return;
    }
    Region &ram = g_regions[2];
    ram.start = static_cast<char *>(MioPan_GetHostPointer(0x00400000));
    ram.end = ram.start + (g_checks++ % 16 == 0 ? 0x05000000 - 0x00400000 : 0);
    for (Region &region : g_regions)
    {
        region.before.assign(region.start, region.end);
    }
#endif
}

void MioPan_DrawCheckAfter(void)
{
#if defined(__MINGW32__)
    if (!On() || (MioPan_StepFrame() != 0) != g_whole)
    {
        return;
    }
    for (const Region &region : g_regions)
    {
        const size_t size = region.before.size();
        for (size_t page = 0; page < size; page += 4096)
        {
            const size_t length = std::min<size_t>(4096, size - page);
            if (std::memcmp(region.before.data() + page, region.start + page, length) == 0)
            {
                continue;
            }
            for (size_t at = page; at < page + length; at += 4)
            {
                if (std::memcmp(region.before.data() + at, region.start + at, 4) != 0)
                {
                    const bool is_ram = &region == &g_regions[2];
                    Note(g_memory[is_ram
                        ? 0x8000000000000000ull | (0x00400000 + (at & ~(size_t)0xff))
                        : (uint64_t)(region.start + at - &__ImageBase)]);
                }
            }
        }
    }
#endif
}

void MioPan_DrawCheckTick(void)
{
    if (!On())
    {
        return;
    }

    Draws now((size_t)MioPan_RendererDrawSignatures(nullptr, 0));
    MioPan_RendererDrawSignatures(now.data(), (int)now.size());
    if (MioPan_StepFrame() == 0)
    {
        g_between.push_back(std::move(now));
        g_ticks++;
        return;
    }
    for (const Draws &between : g_between)
    {
        Compare(g_last_whole, between, now);
    }
    if (!g_between.empty() && g_ticks % 256 < g_between.size())
    {
        Write();
    }
    g_between.clear();
    g_last_whole = std::move(now);
}

void MioPan_DrawCheckEnd(void)
{
    if (On())
    {
        Write();
    }
}

} // extern "C"
