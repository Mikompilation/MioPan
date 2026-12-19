/* ==========================================================================
 *  miopan_pacing.cpp  (host frame-pacing override)
 * ======================================================================== */

#include "miopan_pacing.h"

#include "miopan_thread.h"

#include <atomic>
#include <cmath>

/* Written from the UI thread's frame (inside the game loop, between ticks) and
 * read by vfunc() on the same thread, so no synchronisation is needed -- the
 * V-blank thread never looks at this. */
static int s_vblank_wait_override;
static int s_last_resolved_wait;

/*
 * Constructed at static-init time, long before sceGsSyncVCallback() starts the
 * V-blank thread, so the signaller and the waiter never race to create it.
 */
static MioPan_Sema *const s_field_sema = MioPan_SemaCreate(0);
static std::atomic<uint64_t> s_field_signals{0};
static std::atomic<uint64_t> s_field_counter{0};
static std::atomic<int> s_beats{1};

/* Written by the presenter, read by the V-blank thread.  Read halfway through a
 * change they are a refresh apart, which is no difference. */
static std::atomic<uint64_t> s_display_slot{0};
static std::atomic<uint64_t> s_display_refresh{0};
static std::atomic<uint64_t> s_display_lead{0};
static std::atomic<int> s_display_steady{0};    /* fields in step, in a row */
static std::atomic<int> s_display_matches{0};
static constexpr int kDisplaySteady = 8;

/* Set by the game thread, polled by the V-blank and IOP timer threads. */
static std::atomic<int> s_host_hold{0};

extern "C" {

void MioPan_SetVBlankWaitOverride(int fields)
{
    if (fields <= 0)
    {
        s_vblank_wait_override = 0;
        return;
    }

    /* Eight fields is 7.5 fps; past that the loop stops being a measurement
     * and starts being a hang that looks like one. */
    s_vblank_wait_override = fields > 8 ? 8 : fields;
}

int MioPan_GetVBlankWaitOverride(void)
{
    return s_vblank_wait_override;
}

int MioPan_PacingLastVBlankWait(void)
{
    return s_last_resolved_wait;
}

int MioPan_ResolveVBlankWait(int game_requested)
{
    if (s_vblank_wait_override > 0)
    {
        s_last_resolved_wait = s_vblank_wait_override;
        return s_vblank_wait_override;
    }

    /* vfunc()'s wait loop divides by nothing but does subtract, and a zero or
     * negative request would turn its `do { remain--; } while (remain != 0)`
     * into a very long wait.  The game never asks for one; a future caller
     * might. */
    s_last_resolved_wait = game_requested > 0 ? game_requested : 1;
    return s_last_resolved_wait;
}

void MioPan_PacingSignalField(unsigned long long scheduled_counter)
{
    /* Before the semaphore check: the timestamp is useful on its own. */
    s_field_counter.store(scheduled_counter, std::memory_order_release);

    if (s_field_sema == 0)
    {
        return;
    }

    s_field_signals.fetch_add(1, std::memory_order_relaxed);
    MioPan_SemaSignal(s_field_sema);
}

void MioPan_PacingSignalBeat(unsigned long long scheduled_counter)
{
    s_field_counter.store(scheduled_counter, std::memory_order_release);
}

void MioPan_PacingSetBeats(int per_field)
{
    s_beats.store(per_field < 1 ? 1 : per_field, std::memory_order_relaxed);
}

int MioPan_PacingGetBeats(void)
{
    return s_beats.load(std::memory_order_relaxed);
}

void MioPan_PacingWaitField(void)
{
    if (s_field_sema == 0 ||
        s_field_signals.load(std::memory_order_relaxed) == 0)
    {
        return;
    }

    while (MioPan_SemaTryWait(s_field_sema))
    {
    }
    MioPan_SemaWait(s_field_sema);
}

unsigned long long MioPan_PacingLastFieldCounter(void)
{
    return s_field_counter.load(std::memory_order_acquire);
}

void MioPan_PacingNoteDisplay(unsigned long long slot, unsigned long long refresh,
                              unsigned long long lead)
{
    s_display_refresh.store(refresh, std::memory_order_relaxed);
    s_display_lead.store(lead, std::memory_order_relaxed);
    s_display_slot.store(slot, std::memory_order_release);
}

void MioPan_PacingForgetDisplay(void)
{
    s_display_slot.store(0, std::memory_order_release);
    s_display_steady.store(0, std::memory_order_release);
}

int MioPan_PacingDisplayMatches(void)
{
    return s_display_matches.load(std::memory_order_acquire);
}

int MioPan_PacingDisplayLocked(void)
{
    return s_display_steady.load(std::memory_order_acquire) >= kDisplaySteady ? 1 : 0;
}

unsigned long long MioPan_PacingFieldTicks(unsigned long long start,
                                           unsigned long long nominal,
                                           unsigned long long frequency)
{
    const uint64_t slot = s_display_slot.load(std::memory_order_acquire);
    const double refresh = (double)s_display_refresh.load(std::memory_order_relaxed);
    const double lead = (double)s_display_lead.load(std::memory_order_relaxed);
    const double refreshes = refresh > 0.0 ? std::floor((double)nominal / refresh + 0.5) : 0.0;
    const double field = refreshes * refresh;

    if (slot == 0 || refreshes < 1.0 ||
        std::fabs(field - (double)nominal) > 0.002 * (double)nominal ||
        (start > slot && start - slot > frequency / 4u))
    {
        s_display_steady.store(0, std::memory_order_release);
        s_display_matches.store(0, std::memory_order_release);
        return nominal;
    }
    s_display_matches.store(1, std::memory_order_release);

    /* How far past the nearest refresh the frame would be ready. */
    double off = (double)(int64_t)(start - slot) + field + lead;
    off -= std::floor(off / refresh + 0.5) * refresh;

    const int steady = s_display_steady.load(std::memory_order_relaxed);
    const double enough = (steady >= kDisplaySteady ? 0.2 : 0.1) * refresh;
    s_display_steady.store(std::fabs(off) >= enough        ? 0
                           : steady < kDisplaySteady ? steady + 1
                                                     : steady,
                           std::memory_order_release);

    /* A sixteenth of it at a time and never a change of pace to notice. */
    const double most = 0.01 * field;
    double nudge = off / 16.0;
    nudge = nudge > most ? most : (nudge < -most ? -most : nudge);
    return (unsigned long long)(field - nudge + 0.5);
}

void MioPan_PacingSetHostHold(int held)
{
    s_host_hold.store(held != 0 ? 1 : 0, std::memory_order_release);
}

int MioPan_PacingHostHeld(void)
{
    return s_host_hold.load(std::memory_order_acquire);
}

}
