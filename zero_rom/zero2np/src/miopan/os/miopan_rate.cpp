/* ==========================================================================
 *  miopan_rate.cpp  (the fastest rate that fits)
 * ======================================================================== */

#include "miopan_rate.h"

#include <cmath>

namespace
{

constexpr int kWindow = 64;

/* The last ticks' work.  The ones between two original frames and the ones that
 * complete one do different things, and either being late shows. */
struct Work
{
    double busy[kWindow];
    int count;

    void Note(double seconds) { busy[count++ % kWindow] = seconds; }
    int Seen() const { return count < kWindow ? count : kWindow; }

    /* The share of them that took longer than `seconds`. */
    double Over(double seconds) const
    {
        int over = 0;
        for (int i = 0; i < Seen(); i++)
        {
            over += busy[i] > seconds ? 1 : 0;
        }
        return Seen() != 0 ? (double)over / Seen() : 1.0;
    }
};
Work g_between;
Work g_whole;

int g_beats = 1;
int g_frames = 0;           /* original frames since the rate last changed */
int g_hold = 60;            /* ... and how many to sit out before a rise   */
bool g_rose = false;        /* the last change was a rise                  */

constexpr int kShortHold = 60;
constexpr int kLongHold = 1800;

bool Allowed(const MioPan_RateWish &wish, int beats)
{
    if (beats == 1 || wish.display_hz <= 0.0)
    {
        return beats <= wish.most;
    }
    const double refreshes = wish.display_hz / wish.field_hz;
    if (beats > wish.most || beats > refreshes * 1.01)
    {
        return false;
    }
    /* A display that runs at a multiple of the field rate shows every tick for
     * as long as the next, if the ticks divide it too. */
    const double nearest = std::floor(refreshes + 0.5);
    return std::fabs(refreshes - nearest) > 0.01 * refreshes ||
           (int)nearest % beats == 0;
}

bool Fits(double beat, double room, double late)
{
    return g_between.Over(beat * room) <= late && g_whole.Over(beat * room) <= late * 2.0;
}

void Change(int beats)
{
    g_rose = beats > g_beats;
    g_beats = beats;
    g_frames = 0;
}

} // namespace

extern "C" {

void MioPan_RateWorked(double busy, int whole)
{
    (whole != 0 ? g_whole : g_between).Note(busy);
    g_frames += whole != 0 ? 1 : 0;
}

int MioPan_RateBeats(const MioPan_RateWish *wish)
{
    const double field = 1.0 / wish->field_hz;

    if (!Allowed(*wish, g_beats))
    {
        int beats = g_beats;
        while (beats > 1 && !Allowed(*wish, beats))
        {
            beats--;
        }
        Change(beats);
    }

    if (g_beats > 1 && g_frames >= 8 && !Fits(field / g_beats, 1.0, 0.1))
    {
        int beats = g_beats - 1;
        while (beats > 1 && (!Allowed(*wish, beats) || !Fits(field / beats, 0.9, 0.05)))
        {
            beats--;
        }
        /* One that did not last is not worth trying again soon. */
        g_hold = g_rose && g_frames < 300 ? g_hold * 2 : kShortHold;
        g_hold = g_hold > kLongHold ? kLongHold : g_hold;
        Change(beats);
    }
    else if (g_frames >= g_hold && g_between.Seen() == kWindow && g_whole.Seen() == kWindow)
    {
        for (int beats = wish->most; beats > g_beats; beats--)
        {
            if (Allowed(*wish, beats) && Fits(field / beats, 0.8, 0.03))
            {
                Change(beats);
                break;
            }
        }
    }
    return g_beats;
}

} // extern "C"
