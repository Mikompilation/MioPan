/* ==========================================================================
 *  miopan_step.cpp  (what share of an original frame a tick is)
 *
 *  Nothing here knows the game: the frame loop passes in what it needs, and
 *  tools/replay/step_test.cpp drives this file on its own.
 * ======================================================================== */

#include "miopan_step.h"

#include <cmath>
#include <cstdlib>

namespace
{

/* Shares are counted in 65536ths: halves and quarters are exact, so nothing
 * drifts however long the game runs. */
constexpr int kOne = 65536;

int g_divisions = 0;        /* 0 until first asked for */
int g_native = 1;           /* fields in an original frame, last planned */
int g_planned = 1;          /* fields the coming tick was to wait for    */
bool g_whole = true;        /* ... and whether it has to end the frame   */

int g_progress = 0;         /* how far into the original frame we are    */

/* The running tick.  Before the first wait it is a whole frame. */
int g_step = kOne;
int g_reached = kOne;
bool g_frame = true;
bool g_starts = true;
unsigned int g_frames = 0;

/* The one after it. */
int g_next_step = kOne;
bool g_next_frame = true;
unsigned int g_next_frames = 0;

int Divisions()
{
    if (g_divisions == 0)
    {
        const char *value = std::getenv("MIOPAN_STEP");
        g_divisions = value != nullptr && std::atoi(value) > 1 ? std::atoi(value) : 1;
    }
    return g_divisions;
}

int Share(int fields)
{
    return (int)((long long)fields * kOne / g_native);
}

/* Fields until the current original frame is complete, at least one.  Thirds do
 * not add up to a whole in 65536ths, so one that is all but complete is. */
int FieldsLeft()
{
    int fields = 1;
    while (fields < g_native && g_progress + Share(fields) < kOne - g_native)
    {
        fields++;
    }
    return fields;
}

} // namespace

extern "C" {

float MioPan_StepDelta(void)
{
    return (float)g_step / (float)kOne;
}

int MioPan_StepFrame(void)
{
    return g_frame ? 1 : 0;
}

unsigned int MioPan_StepFrameCount(void)
{
    return g_frames;
}

/* The early returns are the point: the original rate has to come out of these
 * bit for bit, and pow(x, 1) by way of 1 - (1 - x) does not. */
float MioPan_StepEase(float ease)
{
    if (g_step == kOne)
    {
        return ease;
    }
    if (ease >= 1.0f)
    {
        return 1.0f;
    }
    return 1.0f - std::pow(1.0f - ease, MioPan_StepDelta());
}

float MioPan_StepDecay(float keep)
{
    if (g_step == kOne || keep <= 0.0f)
    {
        return keep;
    }
    return std::pow(keep, MioPan_StepDelta());
}

void MioPan_StepSetDivisions(int divisions)
{
    g_divisions = divisions < 1 ? 1 : divisions;
}

int MioPan_StepGetDivisions(void)
{
    return Divisions();
}

int MioPan_StepPlan(int native, int fine, int pending)
{
    g_native = native < 1 ? 1 : native;

    /* A phase that only knows whole frames gets them, and so does the tick
     * that will enter another phase. */
    g_whole = fine == 0 || pending != 0 || Divisions() == 1;
    if (g_whole)
    {
        g_planned = FieldsLeft();
    }
    else
    {
        g_planned = g_native / Divisions();
        g_planned = g_planned < 1 ? 1 : g_planned;
    }
    return g_planned;
}

void MioPan_StepAdvance(int elapsed)
{
    if (g_whole)
    {
        /* However long it took.  Time past the frame is the game running
         * slow, which is what it has always done with it. */
        g_next_step = kOne - g_progress;
    }
    else
    {
        const int fields = elapsed > g_planned ? elapsed : g_planned;
        g_next_step = fields == FieldsLeft() ? kOne - g_progress : Share(fields);
        g_next_step = g_next_step > kOne ? kOne : g_next_step;
    }

    g_progress += g_next_step;
    g_next_frame = g_progress >= kOne;
    if (g_next_frame)
    {
        g_progress -= kOne;
        g_next_frames++;
    }
}

void MioPan_StepBeginTick(void)
{
    g_starts = g_frame;
    g_step = g_next_step;
    g_frame = g_next_frame;
    g_frames = g_next_frames;
    g_reached = g_frame ? kOne : g_progress;
}

void MioPan_StepCompleteFrame(void)
{
    if (g_frame)
    {
        return;
    }
    g_step += kOne - g_progress;
    g_progress = 0;
    g_reached = kOne;
    g_frame = true;
    g_next_frames++;
    g_frames = g_next_frames;
}

float MioPan_StepProgress(void)
{
    return (float)g_reached / (float)kOne;
}

int MioPan_StepStartsFrame(void)
{
    return g_starts ? 1 : 0;
}

} // extern "C"
