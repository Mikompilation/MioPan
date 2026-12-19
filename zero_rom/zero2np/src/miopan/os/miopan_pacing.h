#ifndef MIOPAN_PACING_H
#define MIOPAN_PACING_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Host override for the game loop's per-frame V-blank wait.
 *
 * The game paces itself in vfunc() by waiting SYSTEM_VBLANK_WAIT_NUM CRTC
 * fields per logical frame -- 2, so 30 fps against a 60 Hz field rate.  That
 * value is the game's, not the port's: movie.c drops it to 1 for the duration
 * of a PSS movie and puts it back afterwards, so it cannot simply be edited.
 *
 * This is a *measurement harness*, not a setting, and it is deliberately not
 * persisted to miopan.ini.  One field per frame runs the whole game at double
 * speed, because every timer, animation step and movement integration in the
 * engine is a fixed per-frame increment with no delta time -- the point is not
 * that it is playable, it is that the profiler's workload figures are then
 * taken at the frame rate you are asking about instead of inferred from a
 * 30 Hz sample.
 *
 * Read the answer off the profiler overlay: `vblank_deadline_misses` rising at
 * one field per frame means the workload does not fit in 16.7 ms, and the
 * per-phase breakdown says what to do about it.
 */

/* Fields to wait per frame, or 0 to follow whatever the game asked for.
 * Values are clamped to 1..8. */
void MioPan_SetVBlankWaitOverride(int fields);

/* The current override, or 0 when the game is in charge. */
int MioPan_GetVBlankWaitOverride(void);

/* What vfunc() should actually wait for: the override when one is set,
 * otherwise the value the game requested. */
int MioPan_ResolveVBlankWait(int game_requested);

/*
 * The CRTC field, as a signal the host can pace against.
 *
 * Separate from the game's V-blank semaphore on purpose.  vfunc() measures the
 * logical frame by *draining* that semaphore and counting how many fields went
 * by, so a field spent here is one it finds already banked and does not wait
 * for again -- which is what lets the renderer put an interpolated in-between
 * frame on screen between two of the game's own without lengthening the tick.
 * Consuming the game's semaphore instead would add a field per frame and slow
 * the simulation down.
 *
 * MioPan_PacingSignalField() is called from the V-blank thread, once per field,
 * with the performance-counter value the field was *scheduled* for -- not when
 * the thread happened to wake.  MioPan_PacingWaitField() blocks until the
 * *next* one -- it drains the backlog first, because fields signalled while
 * the game was busy have already elapsed and returning on one of those would
 * let no time pass at all.  It returns immediately if no field has ever been
 * signalled, so a caller running before the V-blank thread exists degrades to
 * no wait rather than to a hang.
 */
void MioPan_PacingSignalField(unsigned long long scheduled_counter);
void MioPan_PacingWaitField(void);

/*
 * The game's clock, finer than a field.
 *
 * A tick that covers less than a field (miopan_step.h) needs something to wait
 * for.  While this is above 1 the V-blank thread divides every field into that
 * many beats and signals the game's semaphore on each, so vfunc() waits for
 * beats exactly as it waits for fields.  A field still ends where it would have,
 * and MioPan_PacingSignalField()'s semaphore still counts fields only.
 *
 * Set by the game thread, taken up by the V-blank thread at its next beat.
 */
void MioPan_PacingSetBeats(int per_field);
int  MioPan_PacingGetBeats(void);

/* A beat that is not the end of a field: the counter it was scheduled for. */
void MioPan_PacingSignalBeat(unsigned long long scheduled_counter);

/*
 * The scheduled counter of the most recent field or beat, or 0 before the first.
 *
 * vfunc() always ends on a WaitSema() for a fresh field, so read right after
 * it -- at the top of MioPan_RendererEndFrame() -- this is the moment the
 * tick's frame would have gone on screen on the PS2, on a grid that does not
 * jitter with CPU load.  The display-rate presenter times its in-betweens
 * against it.
 */
unsigned long long MioPan_PacingLastFieldCounter(void);

/*
 * Keeping time with the display.
 *
 * Fields come from the host's clock and refreshes from the monitor's.  Where one
 * is a multiple of the other but for a fraction of a percent (59.94 against 60),
 * the fields are paced by the refreshes instead, and placed so that a tick's
 * frame is ready `lead` ahead of a refresh, every time.  Nothing then drifts in
 * and out of step, and a tick can be shown on the refresh it was made for.
 *
 * The presenter says when it got its image for a refresh (`slot`), all in
 * performance-counter ticks; a few missing and the host's clock is back in
 * charge.
 */
void MioPan_PacingNoteDisplay(unsigned long long slot, unsigned long long refresh,
                              unsigned long long lead);
void MioPan_PacingForgetDisplay(void);
int  MioPan_PacingDisplayLocked(void);
/* ... and whether it can be: the rates are near enough multiples. */
int  MioPan_PacingDisplayMatches(void);

/* For the V-blank thread: how long the field that starts at `start` lasts, which
 * by the host's clock would be `nominal`. */
unsigned long long MioPan_PacingFieldTicks(unsigned long long start,
                                           unsigned long long nominal,
                                           unsigned long long frequency);

/* The CRTC field period in nanoseconds: 1/60 s, or 1/50 s once the game has
 * reset the GS for PAL.  Defined in sdk/libgraph.cpp, which owns the clock. */
unsigned long long MioPan_PacingFieldPeriodNs(void);

/*
 * The field count vfunc() last resolved, or 0 before the first frame.
 *
 * How many fields the host may spend on its own follows directly from it, and
 * it is one *less*: after draining, vfunc() performs an unconditional
 * WaitSema() no matter how many fields are already banked --
 *
 *     remain = (wait_num - count) - 1;
 *     if (0 < remain) { ...wait remain times... }
 *     WaitSema(vblank_sema);          <-- always
 *
 * -- so the last field of every tick is one vfunc() insists on waiting for and
 * cannot be borrowed.  At the game's usual 2 that leaves exactly 1, which is
 * why 60 Hz presentation is the ceiling for a 30 Hz tick.  Spending more does
 * not raise the frame rate; it lengthens the tick and slows the game down.
 */
int MioPan_PacingLastVBlankWait(void);

/*
 * Stop the host's clocks, for the pause the renderer takes while the window is
 * in the background.
 *
 * Holding the game thread alone is not a pause.  Two host threads keep time
 * of their own: the V-blank thread, whose fields would bank up for vfunc() to
 * drain on resume, and the IOP's hard timer, which steps iopSndMain()'s volume
 * ramps -- so a fade in flight would finish while nobody could hear it.  Both
 * poll this and sit still while it is set, and both restart their schedule
 * from "now" when it clears rather than firing the backlog at once.
 *
 * The SPU2's own clock is the audio device; iop_voice.h's
 * MioPan_VoiceSetOutputPaused() is its half of the same pause.
 */
void MioPan_PacingSetHostHold(int held);
int  MioPan_PacingHostHeld(void);

#ifdef __cplusplus
}
#endif

#endif /* MIOPAN_PACING_H */
