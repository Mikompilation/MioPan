// FILE: ingame/photo/finder_mouse.c
//
// PORT ADDITION -- no ROM counterpart.  The Camera Obscura on the mouse's
// buttons.  The header's banner says what it does for the player.
//
// The game acts on a press -- a hold count of exactly 1 -- so raising and
// lowering are presses of one read with the button up for at least one after
// (fm_press), while the shutter is simply down for as long as the mouse button
// is.
//
// In hold mode fm_up says the camera is up because the mouse raised it.  Once
// the button is let go it is lowered, and as the game refuses to for a while
// (a shot just taken, a ghost's hold on her, a script's hold), the press is
// repeated until it does.  Anything else that takes the camera down -- a hit,
// an event, the pad's own button -- ends the hold with it: it takes a fresh
// click to raise it again.

#include "finder_mouse.h"

#include <SDL3/SDL_mouse.h>

#include "eetypes.h"

#include "../../common/variable.h"              /* plyr_wrk / pad              */
#include "../../main/gphase.h"                  /* GPhaseIsActive              */
#include "../../miopan/io/miopan_input.h"       /* the mouse's own state       */
#include "../../miopan/miopan_config.h"         /* [game] finder_mouse         */
#include "../../miopan/replay/miopan_replay.h"  /* MioPan_ReplayValue          */
#include "../../system/pad/pad.h"               /* paddat                      */
#include "finder_dpad.h"                        /* FinderFilmStep              */

/* plyr_wrk.cmn_wrk.mode: 0 walking, 5 raising, 6 up. */
#define FM_MODE_WALK        0
#define FM_MODE_RAISING     5
#define FM_MODE_UP          6

/* paddat[] actions, as player.c reads them. */
#define FM_ACT_RAISE        6
#define FM_ACT_SHUTTER      13
#define FM_ACT_LOWER        15
#define FM_ACT_POWER        16

/* How many reads the press that raises the camera may take to do it; past
 * that the game refused it (no camera yet, a locked finder). */
#define FM_RAISE_WAIT       3

static int fm_right;                        /* held last read                */
static int fm_left;
static int fm_middle;
static int fm_shutter;                      /* the left button is the shutter */
static int fm_up;                           /* hold mode: raised by the mouse */
static int fm_wait;                         /* reads left for the raise      */
static int fm_press = -1;                   /* logical button pressed now    */
static int fm_film;                         /* -1 previous, 1 next, 0 none   */

/* The logical button the controller type puts an action on. */
static int FmButton(int action)
{
    return (int)(paddat[action] - &pad[0].cnt[0]);
}

static int FmButtonDown(int button)
{
    return MioPan_InputSourceBound(MIOPAN_SRC_MOUSE_BUTTON, button) == 0 &&
           MioPan_InputMouseButtonHeld(button) != 0;
}

static int FmNotch(int direction)
{
    return MioPan_InputSourceBound(MIOPAN_SRC_MOUSE_WHEEL, direction) == 0 &&
           MioPan_InputWheelNotch(direction) != 0;
}

static void FmCameraCtrl(int clicked, int down, int may_press)
{
    const int mode = plyr_wrk.cmn_wrk.mode;

    if (fm_up != 0)
    {
        if (mode == FM_MODE_WALK && fm_wait > 0)
        {
            fm_wait--;                      /* pressed, and not acted on yet */
        }
        else if (mode != FM_MODE_RAISING && mode != FM_MODE_UP)
        {
            fm_up = 0;
        }
    }

    if (may_press == 0)
    {
        return;
    }

    if (clicked != 0 && mode == FM_MODE_WALK && fm_up == 0)
    {
        fm_press = FmButton(FM_ACT_RAISE);
        fm_up    = miopan_config.game.finder_mouse == FINDER_MOUSE_HOLD;
        fm_wait  = FM_RAISE_WAIT;
    }
    else if (mode == FM_MODE_UP && plyr_wrk.finder_tm == 0)
    {
        if (miopan_config.game.finder_mouse == FINDER_MOUSE_TOGGLE
                ? clicked != 0
                : fm_up != 0 && down == 0)
        {
            fm_press = FmButton(FM_ACT_LOWER);
        }
    }
}

void FinderMousePoll(void)
{
    const int pressed_last = fm_press >= 0;
    const int normal       = GPhaseIsActive(GID_STORY_NORMAL);
    int       right;
    int       left;
    int       middle;

    fm_press = -1;
    fm_film  = 0;

    if (miopan_config.game.finder_mouse == FINDER_MOUSE_OFF ||
        (normal == 0 && GPhaseIsActive(GID_STORY_PHOTO) == 0))
    {
        /* A button carried in from elsewhere is not a click.  fm_up stays: a
         * message or a menu may come and go with the camera up. */
        fm_right   = 1;
        fm_left    = 1;
        fm_middle  = 1;
        fm_shutter = 0;
        return;
    }

    right  = FmButtonDown(SDL_BUTTON_RIGHT);
    left   = FmButtonDown(SDL_BUTTON_LEFT);
    middle = FmButtonDown(SDL_BUTTON_MIDDLE);

    FmCameraCtrl(right != 0 && fm_right == 0, right,
                 normal != 0 && pressed_last == 0);

    if (plyr_wrk.cmn_wrk.mode == FM_MODE_UP)
    {
        if (left != 0 && fm_left == 0)
        {
            fm_shutter = 1;
        }
        if (middle != 0 && fm_middle == 0 && fm_press < 0 && pressed_last == 0)
        {
            fm_press = FmButton(FM_ACT_POWER);
        }
        if (FmNotch(MIOPAN_WHEEL_UP) != 0)
        {
            fm_film = -1;
        }
        else if (FmNotch(MIOPAN_WHEEL_DOWN) != 0)
        {
            fm_film = 1;
        }
    }
    else
    {
        fm_shutter = 0;
    }
    if (left == 0)
    {
        fm_shutter = 0;
    }

    fm_right  = right;
    fm_left   = left;
    fm_middle = middle;
}

int FinderMouseHeld(int index)
{
    return (fm_press >= 0 && fm_press == index) ||
                   (fm_shutter != 0 && index == FmButton(FM_ACT_SHUTTER))
               ? 1
               : 0;
}

void FinderMouseFilmCtrl(void)
{
    MioPan_ReplayValue(MIOPAN_REPLAY_FILM, &fm_film, sizeof(fm_film));
    if (fm_film != 0)
    {
        FinderFilmStep(fm_film);
        fm_film = 0;
    }
}
