#ifndef MIOPAN_REPLAY_H
#define MIOPAN_REPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Record and replay of a run, for comparing the simulation with itself.
 *
 * The game's own code is deterministic: one random stream from a fixed seed,
 * no clocks in the rules.  What differs between two runs is what reaches it
 * from outside -- the pad, the IOP's status block, how long a file took to
 * load, the depth read back from the GPU, the calendar.  So a recording is the
 * list of those values, tick by tick, and a replay hands the same ones back.
 *
 * A developer's tool, off unless one of these is set in the environment:
 *
 *   MIOPAN_RECORD=<file>          write a recording
 *   MIOPAN_REPLAY=<file>          play one back, then quit
 *   MIOPAN_STATE_LOG=<file>       write the game state of every tick (TSV)
 *   MIOPAN_REPLAY_FAST=1          do not wait for V-blanks
 *   MIOPAN_RECORD_CHAPTER=<0..>   start this chapter once the title is up
 *   MIOPAN_RECORD_SCRIPT=<file>   press buttons from a script while recording
 *   MIOPAN_RECORD_TICKS=<n>       stop and quit after n ticks of normal play
 *   MIOPAN_DRAW_CHECK=<file>      report what a tick that only draws changes, and
 *                                 what it draws differently (miopan_drawcheck.cpp)
 *   MIOPAN_DRAW_CHECK_WHOLE=1     report what a whole frame's drawing changes
 *                                 instead: what has to be named in
 *                                 miopan_redraw.h's list
 *   MIOPAN_USER_DIR=<dir>         settings and saves of their own (any run)
 *   MIOPAN_STEP=<n>               n ticks an original frame (miopan_step.h); a
 *                                 recording is always made at 1
 *
 * tools/replay/ has the driver and the comparison.
 */

/* Everything the simulation is told from outside.  Values are in the file:
 * add at the end. */
enum
{
    MIOPAN_REPLAY_PAD = 1,      /* scePadRead()'s report                     */
    MIOPAN_REPLAY_MOUSE_LOOK,   /* MioPan_InputMouseLook()                   */
    MIOPAN_REPLAY_AIM_LOOK,     /* MioPan_InputAimLook()                     */
    MIOPAN_REPLAY_FILM,         /* the wheel's film change                   */
    MIOPAN_REPLAY_IOP,          /* ee_iopMain()'s status block               */
    MIOPAN_REPLAY_MOVIE,        /* playPssMain()'s "finished"                */
    MIOPAN_REPLAY_MOVIE_READY,  /* playPssIsReady()                          */
    MIOPAN_REPLAY_DEPTH,        /* a point-visibility answer                 */
    MIOPAN_REPLAY_RTC,          /* the calendar                              */
    MIOPAN_REPLAY_TITLE_ROOM    /* the title backdrop's seed and clock       */
};

/* A recording or a replay is running. */
int MioPan_ReplayActive(void);

/* A replay is running: host input must not reach the game. */
int MioPan_ReplayPlaying(void);

/* V-blanks are not to be waited for. */
int MioPan_ReplayUnpaced(void);

/*
 * How a replay's ticks divide the frames up.  Evenly is the rule, however busy
 * the machine.  MIOPAN_REPLAY_TICKS=live lets them fall as they would in play,
 * late ones and changes of rate included, and =random makes both up: the game
 * has to come out the same whatever they do.  With nothing running it is LIVE.
 */
enum
{
    MIOPAN_REPLAY_TICKS_EVEN,
    MIOPAN_REPLAY_TICKS_LIVE,
    MIOPAN_REPLAY_TICKS_RANDOM,
};
int MioPan_ReplayTicks(void);
/* 0 up to but not including `below`, from a generator the game never sees. */
int MioPan_ReplayDice(int below);

/*
 * Pass a value from outside through the recording.  Recording, it is written
 * down; replaying, it is overwritten with the recorded one; otherwise nothing
 * happens.  Game thread only, and the same calls in the same order every run:
 * the k-th value of a channel in a tick answers the k-th request for it.
 */
void MioPan_ReplayValue(int channel, void *value, int size);

/* Around one GPhaseSysMain().  Rows and recorded values go by the original
 * frame, so runs at different rates line up. */
void MioPan_ReplayBeginTick(void);
void MioPan_ReplayEndTick(void);

/* The recording script's buttons, over a 32-byte pad report. */
void MioPan_ReplayScriptPad(unsigned char *rdata);

/*
 * The file loader's gate.
 *
 * The loader is a thread of its own and fires its callbacks -- game code --
 * whenever a file happens to be in.  While a recording or a replay runs it is
 * held at the gate during a tick and let through between ticks, until its
 * queue is empty, so a file asked for in tick N is always in at tick N + 1.
 */
void MioPan_ReplayLoaderEnter(void);    /* loader: about to serve a request   */
void MioPan_ReplayLoaderLeave(void);    /* loader: served, callbacks included */
void MioPan_ReplayGateOpen(void);
void MioPan_ReplayGateClose(void);
int  MioPan_ReplayLoaderBusy(void);
unsigned int MioPan_ReplayLoaderServed(void);

/* fopen() for a UTF-8 path, as a FILE *; the C runtime's own is not on
 * Windows. */
void *MioPan_ReplayOpenFile(const char *path, const char *mode);

/* miopan_drawcheck.cpp: around drawing, and once at the end of every tick. */
void MioPan_DrawCheckBefore(void);
void MioPan_DrawCheckAfter(void);
void MioPan_DrawCheckTick(void);
void MioPan_DrawCheckEnd(void);

/* miopan_statelog.cpp: one row for the tick that just ended. */
void MioPan_StateLogTick(unsigned int tick);

#ifdef __cplusplus
}
#endif

#endif /* MIOPAN_REPLAY_H */
