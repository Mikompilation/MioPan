#ifndef MIOPAN_FORECAST_H
#define MIOPAN_FORECAST_H

/*
 * Mio and the camera between two original frames (miopan_step.h).
 *
 * A tick that does not complete an original frame cannot run the game's logic:
 * every count in it is a count of frames.  But the next frame of what the
 * player steers is known well enough to show it on the way: the same code, run
 * ahead from the last whole frame on this tick's stick and mouse, says where it
 * is going.  That is the forecast.  What is drawn is the share of the way there
 * that has passed, and then all of it is put back (miopan_redraw.h), so the tick
 * that completes the frame runs the ROM's code from the frame before, on its own
 * input, as it always has.
 *
 * Nothing here can therefore change what happens in the game, only when it is
 * seen.  If the stick moves in between, the frame simply ends somewhere else
 * than was forecast, by half a frame's difference at 60 Hz.
 *
 * Code the forecast runs asks MioPan_Forecasting() before anything that reaches
 * past the saved state: a sound, a load, an effect, a vertex buffer.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* The running code is the forecast's. */
int MioPan_Forecasting(void);

/* For the views the port adds and for aiming, which are placed where they are
 * now rather than blended: how much of the frame's turn has happened.  1 when
 * not forecasting, so `rate * share` is the rate itself. */
float MioPan_ForecastShare(void);

/* The same for a per-frame `x *= keep`. */
float MioPan_ForecastKeep(float keep);

/* And for an angle code has just turned by a whole frame's worth. */
void MioPan_ForecastTurn(float *angle, float from);

/* Run something drawing needs a frame ahead as part of the forecast: between
 * these, MioPan_Forecasting() answers 1.  Only in a tick in between. */
void MioPan_ForecastEnter(void);
void MioPan_ForecastLeave(void);

/* Blend the orientation, row lengths and position of `from` and `to`. */
void MioPan_ForecastBlendMatrix(float (*out)[4], const float (*from)[4],
                                const float (*to)[4], float share);

/* In a tick in between, inside MioPan_RedrawBegin() / End(): set everybody and
 * the camera to where they are now.  Who moves depends on the phase. */
enum
{
    MIOPAN_FORECAST_PLAY,       /* everybody does as they please             */
    MIOPAN_FORECAST_MESSAGE,    /* Mio finishes her step; passive ghosts move */
    MIOPAN_FORECAST_READING,    /* the same, but she stands                  */
    MIOPAN_FORECAST_DAMAGE,     /* Mio goes by her animation                 */
    MIOPAN_FORECAST_DOOR,       /* so too, and the ghosts are held           */
    MIOPAN_FORECAST_GHOST_DIES, /* the ghosts move, the sisters only breathe */
    MIOPAN_FORECAST_SCENE       /* a cutscene sees to it all itself          */
};
void MioPan_ForecastRun(int during);

/* Top of a tick: the renderer still looks through the forecast's camera.  Give
 * it the game's own again, for the frames the game leaves it alone. */
void MioPan_ForecastSettle(void);

/* Whoever is posed by an ANI_CTRL: remember the pose its model is in, cloth and
 * hair included, and once the next one is in place go back part of the way to it.
 * One put somewhere else meanwhile stays there.  A slot holds one pose. */
#define MIOPAN_POSE_MIO    0
#define MIOPAN_POSE_MAYU   1
#define MIOPAN_POSE_OTHER  2
struct ANI_CTRL;
void MioPan_ForecastKeepPose(int slot, struct ANI_CTRL *ani_ctrl);
void MioPan_ForecastBlendPose(int slot, struct ANI_CTRL *ani_ctrl, float share);

#ifdef __cplusplus
}
#endif

#endif /* MIOPAN_FORECAST_H */
