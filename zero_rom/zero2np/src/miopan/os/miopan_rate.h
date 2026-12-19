#ifndef MIOPAN_RATE_H
#define MIOPAN_RATE_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * How fast to tick, above one tick a field.
 *
 * The player's setting says how fast the game may go.  How fast it does go also
 * depends on the display, which cannot show more than its refresh rate and shows
 * evenly only what divides it, and on this machine: ticks that do not fit in
 * their time come out uneven, which is worse than fewer of them.  So the rate is
 * the fastest one that the last second or two of ticks would have fitted.
 *
 * Like miopan_step.cpp this knows nothing of the game or the renderer, and
 * tools/replay/rate_test.cpp drives it on its own.
 */

typedef struct
{
    int    most;        /* the setting: beats in a field, 1 for a tick a field   */
    double field_hz;
    double display_hz;  /* 0 where the display is no limit                       */
} MioPan_RateWish;

/* Beats in a field for the coming tick, 1 or more. */
int  MioPan_RateBeats(const MioPan_RateWish *wish);

/* The tick that has just done its work took `busy` seconds over it; `whole` says
 * it completed an original frame, which is a longer piece of work. */
void MioPan_RateWorked(double busy, int whole);

#ifdef __cplusplus
}
#endif

#endif /* MIOPAN_RATE_H */
