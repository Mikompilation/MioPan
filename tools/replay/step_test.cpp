/*
 * Drives miopan_step.cpp without the game.
 *
 *   cd tools/replay
 *   g++ -O2 -o step_test step_test.cpp ../../zero_rom/zero2np/src/miopan/os/miopan_step.cpp
 *   ./step_test
 */

#include "../../zero_rom/zero2np/src/miopan/os/miopan_step.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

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

static void Tick(int native, int fine, int pending, int late)
{
    const int fields = MioPan_StepPlan(native, fine, pending);
    CHECK(fields >= 1 && fields <= native);
    const float before = MioPan_StepDelta();
    const int frame = MioPan_StepFrame();
    MioPan_StepAdvance(fields + late);
    /* The rest of the old tick still gets the old answers. */
    CHECK(MioPan_StepDelta() == before && MioPan_StepFrame() == frame);
    MioPan_StepBeginTick();
}

/* Before any wait: the first tick is a whole frame. */
static void FirstTick()
{
    CHECK(MioPan_StepFrame() && MioPan_StepStartsFrame());
    CHECK(MioPan_StepDelta() == 1.0f);
}

/* Whatever happens, the original rate is one frame a tick, exactly. */
static void OriginalRate()
{
    MioPan_StepSetDivisions(1);
    const unsigned int start = MioPan_StepFrameCount();
    for (int i = 0; i < 10000; i++)
    {
        Tick(i % 700 < 100 ? 1 : 2, i & 1, i % 50 == 0, i % 13 == 0 ? 3 : 0);
        CHECK(MioPan_StepFrame() && MioPan_StepStartsFrame());
        CHECK(MioPan_StepDelta() == 1.0f);
        CHECK(MioPan_StepEase(0.12f) == 0.12f && MioPan_StepDecay(0.95f) == 0.95f);
    }
    CHECK(MioPan_StepFrameCount() - start == 10000u);
}

/* Two ticks a frame: halves, the second of which completes it. */
static void TwiceTheRate()
{
    MioPan_StepSetDivisions(2);
    const unsigned int start = MioPan_StepFrameCount();
    float value = 0.0f;
    float whole = 0.0f;
    for (int i = 0; i < 10000; i++)
    {
        Tick(2, 1, 0, 0);
        CHECK(MioPan_StepDelta() == 0.5f);
        CHECK(MioPan_StepFrame() == (i & 1));
        CHECK(MioPan_StepStartsFrame() == !(i & 1));
        value += (100.0f - value) * MioPan_StepEase(0.1f);
        if (i & 1)
        {
            whole += (100.0f - whole) * 0.1f;
            CHECK(std::fabs(value - whole) < 1e-3f);
        }
    }
    CHECK(MioPan_StepFrameCount() - start == 5000u);

    /* A missed field makes a fuller tick, not a slower game. */
    Tick(2, 1, 0, 1);
    CHECK(MioPan_StepDelta() == 1.0f && MioPan_StepFrame());
    Tick(2, 1, 0, 5);
    CHECK(MioPan_StepDelta() == 1.0f && MioPan_StepFrame());

    /* A movie's frame is one field and cannot be split. */
    Tick(1, 1, 0, 0);
    CHECK(MioPan_StepDelta() == 1.0f && MioPan_StepFrame());

    /* A phase that only knows whole frames gets them. */
    Tick(2, 0, 0, 0);
    CHECK(MioPan_StepDelta() == 1.0f && MioPan_StepFrame());

    /* A change queued half way through a frame waits for the other half. */
    Tick(2, 1, 0, 0);
    CHECK(!MioPan_StepFrame());
    Tick(2, 1, 1, 0);
    CHECK(MioPan_StepDelta() == 0.5f && MioPan_StepFrame());

    /* One queued after the wait completes the frame on the spot. */
    Tick(2, 1, 0, 0);
    CHECK(!MioPan_StepFrame());
    const unsigned int before = MioPan_StepFrameCount();
    MioPan_StepCompleteFrame();
    MioPan_StepCompleteFrame();
    CHECK(MioPan_StepDelta() == 1.0f && MioPan_StepFrame());
    CHECK(MioPan_StepFrameCount() - before == 1u);
    Tick(2, 0, 0, 0);
    CHECK(MioPan_StepDelta() == 1.0f && MioPan_StepFrame() && MioPan_StepStartsFrame());
}

/* Fields divided into beats: so many even ticks, the last of which completes the
 * frame, thirds and sevenths as well as halves. */
static void BeatsOfAField()
{
    for (int beats = 1; beats <= MIOPAN_STEP_BEATS_MAX; beats++)
    {
        const int ticks = 2 * beats;
        MioPan_StepSetDivisions(ticks);
        for (int i = 0; i < 100 * ticks; i++)
        {
            Tick(ticks, 1, 0, 0);
            CHECK(std::fabs(MioPan_StepDelta() - 1.0f / ticks) < 1e-3f);
            CHECK(MioPan_StepFrame() == (i % ticks == ticks - 1));
            CHECK(std::fabs(MioPan_StepProgress() - (float)(i % ticks + 1) / ticks) < 1e-3f);
        }
        /* Asked for more than the beats there are, it takes one at a time. */
        MioPan_StepSetDivisions(MIOPAN_STEP_DISPLAY);
        Tick(ticks, 1, 0, 0);
        CHECK(std::fabs(MioPan_StepDelta() - 1.0f / ticks) < 1e-3f);
        while (!MioPan_StepFrame())
        {
            Tick(ticks, 1, 0, 0);
        }
    }
}

/* Everything at once: shares add up to the frames counted, phase changes land
 * on whole frames, and whole-frame phases never see a part of one. */
static void AnyOrder()
{
    std::srand(1);
    double shares = 0.0;
    int fine = 0;
    while (!MioPan_StepFrame())
    {
        MioPan_StepCompleteFrame();
    }
    Tick(2, 0, 0, 0);
    const unsigned int start = MioPan_StepFrameCount();
    for (int i = 0; i < 1000000; i++)
    {
        const int pending = std::rand() % 20 == 0;
        const int native = 1 + std::rand() % 4;
        if (std::rand() % 5000 == 0)
        {
            MioPan_StepSetDivisions(1 + std::rand() % 4);
        }
        Tick(native, fine, pending, std::rand() % 10 == 0 ? std::rand() % 4 : 0);
        shares += MioPan_StepDelta();
        CHECK(MioPan_StepDelta() > 0.0f && MioPan_StepDelta() <= 1.0f);
        if (pending)
        {
            CHECK(MioPan_StepFrame());
            fine = std::rand() & 1;
        }
        else if (!fine)
        {
            CHECK(MioPan_StepFrame() && MioPan_StepDelta() == 1.0f);
        }
        if (g_failed > 10)
        {
            return;
        }
    }
    const double frames = (double)(MioPan_StepFrameCount() - start);
    CHECK(shares - frames >= 0.0 && shares - frames < 1.0);
    std::printf("%.0f frames from shares adding up to %.4f\n", frames, shares);
}

int main()
{
    FirstTick();
    OriginalRate();
    TwiceTheRate();
    BeatsOfAField();
    AnyOrder();
    std::printf(g_failed ? "%d checks FAILED\n" : "all checks pass\n", g_failed);
    return g_failed != 0;
}
