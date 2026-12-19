#ifndef MIOPAN_STEP_H
#define MIOPAN_STEP_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * How much of an original frame a tick is.
 *
 * The game's tick is its unit of time: every timer counts ticks, every mover
 * adds a velocity once a tick.  An *original frame* is that tick as the ROM
 * paced it -- SYSTEM_VBLANK_WAIT_NUM fields, two in play and one in a movie.
 * To tick more often without rescaling the game's constants, each tick is told
 * what share of an original frame it covers, and code asks one of two things:
 *
 *   MioPan_StepDelta()  the share, 1 at the original rate and 0.5 at twice it.
 *                       For what moves smoothly: position += speed * delta.
 *   MioPan_StepFrame()  nonzero in the tick that completes an original frame.
 *                       For what happens in counts: timers, scripts, random
 *                       draws.  They run there, as the ROM wrote them.
 *
 * At the original rate every tick answers 1 to both.
 *
 * Two rules the rest leans on:
 *   - a tick never covers more than one original frame.  A game that cannot
 *     keep up takes fuller ticks first and only then slows down, as it always
 *     did.
 *   - a tick that enters a new phase completes an original frame.
 */

/* ---- for game code ------------------------------------------------------ */

float        MioPan_StepDelta(void);
int          MioPan_StepFrame(void);

/* Original frames completed so far: sys_wrk.count for anything that measures
 * time.  sys_wrk.count itself goes on counting ticks, which is what picks
 * between the two frame buffers. */
unsigned int MioPan_StepFrameCount(void);

/* How much of the original frame has passed at the end of this tick: 1 in the
 * tick that completes it. */
float        MioPan_StepProgress(void);

/* A per-frame `x += (to - x) * ease`, and a per-frame `x *= keep`, for this
 * tick's share.  Both give back the argument itself at the original rate. */
float        MioPan_StepEase(float ease);
float        MioPan_StepDecay(float keep);

/* ---- for the frame loop ------------------------------------------------- */

/* How many ticks to take in an original frame, where the running phase can:
 * 1 is the original rate, 2 is 60 Hz, 4 is 120.  Above 2 it is the most there
 * may be: miopan_rate.h says how many there are.  MIOPAN_STEP_DISPLAY is as many
 * as the display shows.  MIOPAN_STEP in the environment sets it for one run. */
#define MIOPAN_STEP_DISPLAY 64
#define MIOPAN_STEP_BEATS_MAX 8
void MioPan_StepSetDivisions(int divisions);
int  MioPan_StepGetDivisions(void);

/*
 * How many fields the coming tick should wait for.  `native` is what the game
 * asked for, `fine` whether the running phase can take less than that, and
 * `pending` whether a phase change is queued, which has to fall on a whole
 * frame.  Where a field is divided into beats (miopan_pacing.h) all of these
 * count beats, and MioPan_StepAdvance() does too.
 */
int  MioPan_StepPlan(int native, int fine, int pending);

/* The wait is over and took `elapsed` fields: settle what the next tick
 * covers.  The running one is not over -- the wait is in the middle of
 * after_super() -- so its answers stand until MioPan_StepBeginTick(). */
void MioPan_StepAdvance(int elapsed);

/* Top of a tick: what was settled applies from here. */
void MioPan_StepBeginTick(void);

/* Make the tick that has just begun complete its frame after all: something
 * queued a phase change after the wait. */
void MioPan_StepCompleteFrame(void);

/* Nonzero in the first tick of an original frame. */
int  MioPan_StepStartsFrame(void);

#ifdef __cplusplus
}
#endif

#endif /* MIOPAN_STEP_H */
