// FILE: ingame/camera/third_person_camera.c
//
// PORT ADDITION -- no ROM counterpart.  The over-the-shoulder view; the
// header's banner says how it hangs off the game's cameras.
//
// The shot is built from the player outwards: a pivot above her that eases
// after her, a step sideways to the shoulder, then a boom straight back along
// the view.  Both the step and the boom are cut short by the scenery.  The
// boom is cut at once, so the camera is never behind a wall, and let out again
// slowly after a moment, so a run of doorways does not pump it.
//
// Distances are world units: Y grows downwards, and Mio's eyes are 709 above
// her feet.  The tuning is ReiPan's, scaled to them.

#include "third_person_camera.h"

#include <math.h>
#include <string.h>

#include "eetypes.h"
#include "libvu0.h"

#include "../../common/variable.h"              /* plyr_wrk / opt_wrk / pad    */
#include "../../graphics/graph3d/gra3d.h"       /* gra3dcam*                   */
#include "../../miopan/io/miopan_input.h"       /* mouse look                  */
#include "../../miopan/miopan_config.h"         /* [game] third_person         */
#include "../../miopan/rendering/miopan_scenery.h"
#include "../../system/os/system.h"             /* GetPALMode                  */
#include "../../system/pad/pad.h"               /* pad                         */
#include "../plyr/unit_ctl.h"                   /* RotLimitChk                 */
#include "first_person_camera.h"                /* FirstPersonEnabled          */
#include "../../miopan/os/miopan_forecast.h"   /* PORT: MioPan_Forecasting */
#include "../../miopan/os/miopan_redraw.h"   /* PORT */

#define TP_PI               3.1415925f
#define TP_RAD(deg)         ((deg) * TP_PI / 180.0f)

/* The pivot's height over her feet and the step to the shoulder. */
#define TP_PIVOT_HEIGHT     730.0f
#define TP_SHOULDER         100.0f

/* Further down lifts the camera into low ceilings, further up puts it on the
 * floor; and where it settles behind her. */
#define TP_PITCH_MIN        TP_RAD(-40.0f)
#define TP_PITCH_MAX        TP_RAD(35.0f)
#define TP_PITCH_REST       TP_RAD(-8.0f)

/* The right stick at full tilt, per frame, its dead zone squared off as the
 * first-person view's is. */
#define TP_YAW_SPEED        TP_RAD(5.5f)
#define TP_PITCH_SPEED      TP_RAD(3.5f)
#define TP_STICK_DEAD_ZONE  0.2f
#define TP_STICK_AXIS_SNAP  0.1f

/* The camera as a sphere, how far off a wall it stops, and how narrow a thing
 * has to be to be looked past. */
#define TP_RADIUS           28.0f
#define TP_MARGIN           32.0f
#define TP_THIN             60.0f

/* Shares of the gap closed each frame, and how long the boom holds before it
 * is let out. */
#define TP_PIVOT_EASE       0.7f
#define TP_BOOM_EASE        0.12f
#define TP_BOOM_HOLD        10
#define TP_SHOULDER_EASE    0.10f
#define TP_RECENTRE_EASE    0.39f
#define TP_FOLLOW_EASE      0.06f

/* Frames without a look before the camera drifts behind her, how far she has
 * to move in one for that, and the turn past which she is walking towards the
 * camera on purpose. */
#define TP_FOLLOW_DELAY     23
#define TP_FOLLOW_STEP      2.0f
#define TP_FOLLOW_TURN      TP_RAD(135.0f)

/* She moved further than this in a frame: a door, a warp. */
#define TP_PIVOT_SNAP       400.0f

/* Coming back to the view, her standing this near and facing this much the
 * same way keeps the player's own angle. */
#define TP_RESUME_MOVE      300.0f
#define TP_RESUME_TURN      TP_RAD(25.0f)

/* How far from her body's axis the camera has to be for her to be drawn, with
 * a gap between the two so she does not flicker at the edge. */
#define TP_HIDE_DISTANCE    190.0f
#define TP_SHOW_DISTANCE    230.0f

/* Only the direction of the target matters. */
#define TP_LOOK_DISTANCE    1000.0f

#define TP_PAD_ID_ANALOG    0x79
#define TP_PAD_R3           0x0400              /* pad[0].one, system/pad.c   */

static int         tp_view;
static float       tp_yaw;
static float       tp_pitch;
static float       tp_pivot[3];
static float       tp_boom;
static int         tp_boom_hold;
static float       tp_shoulder;                 /* share of the step in use   */
static int         tp_look_idle;
static int         tp_recentre;
static int         tp_hide;
static int         tp_seen;                     /* tp_last_* are set          */
static float       tp_last_pos[3];
static float       tp_last_rot;
static GRA3DCAMERA tp_game_camera;
static int         tp_game_camera_held;

/* In a forecast (miopan_forecast.h), what is left of the frame's turn.  The
 * view is drawn without it; what follows the view goes by where it will be. */
static float       tp_ahead_yaw;
static float       tp_ahead_pitch;

int ThirdPersonEnabled(void)
{
    return miopan_config.game.third_person != 0 && FirstPersonEnabled() == 0;
}

int ThirdPersonViewActive(void)
{
    return ThirdPersonEnabled() != 0 && tp_view != 0;
}

float ThirdPersonGetYaw(void)
{
    float yaw = tp_yaw + tp_ahead_yaw;

    RotLimitChk(&yaw);
    return MioPan_Forecasting() != 0 ? yaw : tp_yaw;
}

float ThirdPersonGetPitch(void)
{
    return tp_pitch + tp_ahead_pitch;
}

int ThirdPersonHidesPlayer(void)
{
    return ThirdPersonViewActive() != 0 && tp_hide != 0;
}

static float TpTurn(float from, float to)
{
    float turn = to - from;

    RotLimitChk(&turn);
    return turn;
}

static float TpClamp(float v, float lo, float hi)
{
    return v < lo ? lo : (hi < v ? hi : v);
}

static float TpDistance(const float *a, const float *b)
{
    const float x = a[0] - b[0];
    const float y = a[1] - b[1];
    const float z = a[2] - b[2];

    return sqrtf(x * x + y * y + z * z);
}

/* --------------------------------------------------------------------------
 *  The look.
 * ------------------------------------------------------------------------ */

/* The right stick's turn this frame. */
static void TpStickLook(float *yaw, float *pitch)
{
    float x;
    float y;
    float mag;
    float scale;

    *yaw   = 0.0f;
    *pitch = 0.0f;
    if (pad[0].id != TP_PAD_ID_ANALOG)
    {
        return;
    }

    x   = ((float)pad[0].analog[0] - 128.0f) / 127.0f;
    y   = ((float)pad[0].analog[1] - 128.0f) / 127.0f;
    x   = fabsf(x) < TP_STICK_AXIS_SNAP ? 0.0f : x;
    y   = fabsf(y) < TP_STICK_AXIS_SNAP ? 0.0f : y;
    mag = sqrtf(x * x + y * y);
    if (mag <= TP_STICK_DEAD_ZONE)
    {
        return;
    }

    scale = TpClamp((mag - TP_STICK_DEAD_ZONE) / (1.0f - TP_STICK_DEAD_ZONE),
                    0.0f, 1.0f);
    scale = scale * scale / mag;

    /* 50 frames a second turn less per second. */
    if (GetPALMode() != 0)
    {
        scale *= 1.2f;
    }
    scale *= MioPan_ForecastShare();

    /* Stick up is a negative y, and looks up -- unless the game's own
     * "viewfinder vertical" says otherwise. */
    *yaw   = x * scale * TP_YAW_SPEED;
    *pitch = -y * scale * TP_PITCH_SPEED;
    if (opt_wrk.view_vertical == 1)
    {
        *pitch = -*pitch;
    }
}

void ThirdPersonLookCtrl(void)
{
    const float facing = plyr_wrk.cmn_wrk.mbox.rot[1];
    float       yaw;
    float       pitch;
    float       mouse_yaw;
    float       mouse_pitch;

    /* Asked every tick: the capture lapses by itself once the asking stops. */
    MioPan_InputRequestWalkLook();

    TpStickLook(&yaw, &pitch);
    if (MioPan_InputMouseLook(&mouse_yaw, &mouse_pitch) != 0)
    {
        yaw   += mouse_yaw;
        pitch += mouse_pitch;
    }

    if (yaw != 0.0f || pitch != 0.0f)
    {
        tp_look_idle = 0;
        tp_recentre  = 0;
    }
    else if (tp_look_idle < TP_FOLLOW_DELAY)
    {
        tp_look_idle++;
    }

    if ((pad[0].one & TP_PAD_R3) != 0)
    {
        tp_recentre = 1;
    }
    if (tp_recentre != 0)
    {
        const float turn = TpTurn(tp_yaw, facing);

        yaw   = turn * TP_RECENTRE_EASE * MioPan_ForecastShare();
        pitch = (TP_PITCH_REST - tp_pitch) * TP_RECENTRE_EASE * MioPan_ForecastShare();
        if (fabsf(turn) < TP_RAD(0.5f))
        {
            tp_recentre = 0;
        }
    }
    else if (tp_look_idle >= TP_FOLLOW_DELAY && tp_seen != 0 &&
             TpDistance(plyr_wrk.cmn_wrk.mbox.pos, tp_last_pos) > TP_FOLLOW_STEP)
    {
        const float turn = TpTurn(tp_yaw, facing);

        if (fabsf(turn) < TP_FOLLOW_TURN)
        {
            yaw = turn * TP_FOLLOW_EASE * MioPan_ForecastShare();
        }
    }

    tp_yaw += yaw;
    RotLimitChk(&tp_yaw);
    tp_pitch = TpClamp(tp_pitch + pitch, TP_PITCH_MIN, TP_PITCH_MAX);

    if (MioPan_Forecasting() != 0)
    {
        const float left = 1.0f / MioPan_ForecastShare() - 1.0f;

        tp_ahead_yaw   = yaw * left;
        tp_ahead_pitch = TpClamp(tp_pitch + pitch * left, TP_PITCH_MIN, TP_PITCH_MAX) -
                         tp_pitch;
    }
}

/* --------------------------------------------------------------------------
 *  The camera.
 * ------------------------------------------------------------------------ */

/* The view starts: behind her, unless she is as it last left her. */
static void TpBegin(const MOVE_BOX *mb)
{
    if (tp_seen == 0 || TpDistance(mb->pos, tp_last_pos) > TP_RESUME_MOVE ||
        fabsf(TpTurn(mb->rot[1], tp_last_rot)) > TP_RESUME_TURN)
    {
        tp_yaw      = mb->rot[1];
        tp_pitch    = TP_PITCH_REST;
        tp_boom     = miopan_config.game.third_person_distance;
        tp_shoulder = 1.0f;
        tp_hide     = 0;
    }
    tp_pivot[0]  = mb->pos[0];
    tp_pivot[1]  = mb->pos[1] - TP_PIVOT_HEIGHT;
    tp_pivot[2]  = mb->pos[2];
    tp_boom_hold = 0;
    tp_look_idle = 0;
    tp_recentre  = 0;
}

static void TpFollowPivot(const MOVE_BOX *mb)
{
    const float to[3] = { mb->pos[0], mb->pos[1] - TP_PIVOT_HEIGHT, mb->pos[2] };
    const float ease  = TpDistance(tp_pivot, to) > TP_PIVOT_SNAP
                                 ? 1.0f : TP_PIVOT_EASE * MioPan_ForecastShare();
    int         i;

    for (i = 0; i < 3; i++)
    {
        tp_pivot[i] += (to[i] - tp_pivot[i]) * ease;
    }
}

/* From the pivot to the shoulder: as much of the step as there is room for. */
static void TpShoulderPoint(float *out)
{
    const float side = miopan_config.game.third_person_left != 0 ? -1.0f : 1.0f;
    const float dir[3] = { cosf(tp_yaw) * side, 0.0f, -sinf(tp_yaw) * side };
    const float free   = MioPan_SceneryCast(tp_pivot, dir, TP_SHOULDER + TP_MARGIN,
                                            TP_RADIUS, TP_THIN) - TP_MARGIN;
    const float room   = TpClamp(free / TP_SHOULDER, 0.0f, 1.0f);
    int         i;

    if (room < tp_shoulder)
    {
        tp_shoulder = room;
    }
    else
    {
        tp_shoulder += (room - tp_shoulder) * TP_SHOULDER_EASE * MioPan_ForecastShare();
    }

    for (i = 0; i < 3; i++)
    {
        out[i] = tp_pivot[i] + dir[i] * TP_SHOULDER * tp_shoulder;
    }
}

static void TpBoom(const float *from, const float *back)
{
    const float want  = miopan_config.game.third_person_distance;
    const float clear = MioPan_SceneryCast(from, back, want + TP_MARGIN,
                                           TP_RADIUS, TP_THIN) - TP_MARGIN;
    const float room  = clear < 0.0f ? 0.0f : clear;

    if (room < tp_boom)
    {
        tp_boom      = room;
        tp_boom_hold = TP_BOOM_HOLD;
    }
    else if (tp_boom_hold > 0)
    {
        tp_boom_hold--;
    }
    else
    {
        tp_boom += (room - tp_boom) * TP_BOOM_EASE * MioPan_ForecastShare();
    }
}

void ThirdPersonCameraRestore(void)
{
    if (tp_game_camera_held != 0)
    {
        *gra3dGetCamera()   = tp_game_camera;
        tp_game_camera_held = 0;
    }
}

void ThirdPersonCameraCtrl(int may_take)
{
    const MOVE_BOX *mb = &plyr_wrk.cmn_wrk.mbox;
    float           forward[3];
    float           back[3];
    float           from[3];
    float           eye[4];
    float           target[4];
    float           axis[3];
    float           distance;
    int             i;

    if (ThirdPersonEnabled() == 0 || may_take == 0)
    {
        tp_view = 0;
        return;
    }

    if (tp_view == 0)
    {
        TpBegin(mb);
    }
    TpFollowPivot(mb);
    MioPan_SceneryGather();

    forward[0] = sinf(tp_yaw) * cosf(tp_pitch);
    forward[1] = -sinf(tp_pitch);
    forward[2] = cosf(tp_yaw) * cosf(tp_pitch);
    for (i = 0; i < 3; i++)
    {
        back[i] = -forward[i];
    }

    TpShoulderPoint(from);
    TpBoom(from, back);
    for (i = 0; i < 3; i++)
    {
        eye[i]    = from[i] + back[i] * tp_boom;
        target[i] = eye[i] + forward[i] * TP_LOOK_DISTANCE;
    }
    eye[3]    = 1.0f;
    target[3] = 1.0f;

    /* Beside her rather than behind, however short the boom. */
    axis[0]  = mb->pos[0];
    axis[1]  = eye[1];
    axis[2]  = mb->pos[2];
    distance = TpDistance(eye, axis);
    tp_hide  = distance < (tp_hide != 0 ? TP_SHOW_DISTANCE : TP_HIDE_DISTANCE);

    tp_game_camera      = *gra3dGetCamera();
    tp_game_camera_held = 1;
    gra3dcamSetPosition(eye);
    gra3dcamSetTarget(target, 1);
    gra3dcamSetFov(TP_RAD(miopan_config.game.third_person_fov));
    gra3dApplyCamera(NULL, 1);

    for (i = 0; i < 3; i++)
    {
        tp_last_pos[i] = mb->pos[i];
    }
    tp_last_rot = mb->rot[1];
    tp_seen     = 1;
    tp_view     = 1;
}

void ThirdPersonCameraYield(void)
{
    tp_view             = 0;
    tp_game_camera_held = 0;
}

/* PORT: what drawing changes here, saved to draw a frame again. */
MIOPAN_REDRAWN(tp_view);
MIOPAN_REDRAWN(tp_yaw);
MIOPAN_REDRAWN(tp_pitch);
MIOPAN_REDRAWN(tp_pivot);
MIOPAN_REDRAWN(tp_boom);
MIOPAN_REDRAWN(tp_boom_hold);
MIOPAN_REDRAWN(tp_shoulder);
MIOPAN_REDRAWN(tp_look_idle);
MIOPAN_REDRAWN(tp_recentre);
MIOPAN_REDRAWN(tp_hide);
MIOPAN_REDRAWN(tp_seen);
MIOPAN_REDRAWN(tp_last_pos);
MIOPAN_REDRAWN(tp_last_rot);
MIOPAN_REDRAWN(tp_game_camera);
MIOPAN_REDRAWN(tp_game_camera_held);
MIOPAN_REDRAWN(tp_ahead_yaw);
MIOPAN_REDRAWN(tp_ahead_pitch);
