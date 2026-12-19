/*
 * Drives miopan_rate.cpp without the game.
 *
 *   cd tools/replay
 *   g++ -O2 -o rate_test rate_test.cpp ../../zero_rom/zero2np/src/miopan/os/miopan_rate.cpp
 *   ./rate_test
 */

#include "../../zero_rom/zero2np/src/miopan/os/miopan_rate.h"

#include <cstdio>

static int g_failed;

#define CHECK(condition)                                                      \
    do                                                                        \
    {                                                                         \
        if (!(condition))                                                     \
        {                                                                     \
            g_failed++;                                                       \
            std::printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #condition); \
        }                                                                     \
    } while (0)

static int g_tick;
static int g_beats = 1;

/* Plays `frames` original frames of ticks that take these many milliseconds,
 * and says how often the rate changed. */
static int Play(const MioPan_RateWish &wish, int frames, double between, double whole,
                int spike_every = 0)
{
    int changes = 0;
    for (int done = 0; done < frames;)
    {
        g_tick++;
        const bool last = g_tick % (2 * g_beats) == 0;
        double busy = last ? whole : between;
        if (spike_every != 0 && g_tick % spike_every == 0)
        {
            busy *= 5.0;
        }
        MioPan_RateWorked(busy / 1000.0, last);
        const int beats = MioPan_RateBeats(&wish);
        changes += beats != g_beats ? 1 : 0;
        g_beats = beats;
        done += last ? 1 : 0;
    }
    return changes;
}

int main()
{
    const MioPan_RateWish free240 = {4, 60.0, 0.0};
    const MioPan_RateWish on240 = {8, 60.0, 239.76};
    const MioPan_RateWish on144 = {8, 60.0, 143.9};
    const MioPan_RateWish on165 = {8, 60.0, 165.0};
    const MioPan_RateWish on60 = {8, 60.0, 59.94};
    const MioPan_RateWish on360 = {8, 60.0, 360.0};
    const MioPan_RateWish pal100 = {8, 50.0, 100.0};

    Play(free240, 400, 1.0, 1.5);
    CHECK(g_beats == 4);
    Play(free240, 30, 6.0, 6.5);        /* a heavy room: 120 Hz at once */
    CHECK(g_beats == 2);
    Play(free240, 30, 12.0, 13.0);
    CHECK(g_beats == 1);
    CHECK(Play(free240, 600, 1.0, 1.5) == 1 && g_beats == 4);

    /* Only what divides the refresh rate evenly. */
    Play(on240, 600, 3.0, 4.6);         /* 180 would fit, 240 does not */
    CHECK(g_beats == 2);
    Play(on240, 4000, 1.0, 1.2);
    CHECK(g_beats == 4);
    Play(on144, 4000, 1.0, 1.2);
    CHECK(g_beats == 2);
    Play(on165, 4000, 1.0, 1.2);
    CHECK(g_beats == 2);
    Play(on60, 4000, 1.0, 1.2);
    CHECK(g_beats == 1);
    Play(on360, 4000, 0.5, 0.6);
    CHECK(g_beats == 6);
    Play(pal100, 4000, 1.0, 1.2);
    CHECK(g_beats == 2);

    /* A hitch now and then is not a reason to change. */
    CHECK(Play(pal100, 3000, 4.0, 5.0, 97) == 0 && g_beats == 2);

    /* Work that is heavier at the faster rate than it looked from the slower:
     * it may be tried again, but less and less often. */
    Play(on60, 2000, 1.0, 1.2);
    int changes = 0;
    for (int i = 0; i < 18000; i++)     /* ten minutes */
    {
        changes += Play(pal100, 1, g_beats == 1 ? 5.0 : 11.0, g_beats == 1 ? 6.0 : 12.0);
    }
    std::printf("%d changes in ten minutes of work that never settles\n", changes);
    CHECK(changes < 60);

    std::printf(g_failed == 0 ? "all checks pass\n" : "%d checks failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
