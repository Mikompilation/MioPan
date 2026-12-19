#ifndef MIOPAN_REDRAW_H
#define MIOPAN_REDRAW_H

/*
 * Drawing an original frame more than once (miopan_step.h).
 *
 * The ROM's drawing advances as it goes: an effect steps its counter and puts
 * up the result in one function, a particle is moved by the code that draws it,
 * a one-frame request is cleared by the draw that answers it.  Run twice in a
 * frame it would go at twice the speed.
 *
 * It is deterministic, though.  So what drawing changes is named here and saved
 * before a whole frame draws.  To draw that frame again it is put back, the same
 * code runs and puts up the same picture, and then everything is set to how the
 * first drawing left it, so that nothing the second one did or was told can
 * reach the game's logic.  The functions themselves stay the ROM's.
 *
 * What cannot be put back asks MioPan_Redrawing() and stays out of it: a sound,
 * a file, the rumble, and what is written into a loaded model in place.
 *
 * miopan/replay/miopan_drawcheck.cpp finds what is missing from the list.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Name a block drawing changes.  May be called from inside the drawing, as long
 * as that is before the block is first changed. */
int MioPan_RedrawKeep(void *data, unsigned int size);

/* A block whose address is only known once the game is running, or changes:
 * `data` points at the pointer. */
int MioPan_RedrawKeepHeap(void *const *data, unsigned int size);

/* Blocks that come and go: `list` is asked for them whenever a frame's state is
 * saved, and answers by calling MioPan_RedrawKeepNow() for each. */
int  MioPan_RedrawKeepList(void (*list)(void));
void MioPan_RedrawKeepNow(void *data, unsigned int size);

/* The same three for what poses somebody or places the camera, which a tick in
 * between sets itself (miopan_forecast.h).  The state is kept alike; only
 * MioPan_RedrawAhead() tells them apart. */
int  MioPan_RedrawKeepPose(void *data, unsigned int size);
int  MioPan_RedrawKeepPoseList(void (*list)(void));

/* Around the drawing.  In a tick that completes a frame, Begin() saves if the
 * frame may be drawn again; in any other, the pair goes back and returns. */
void MioPan_RedrawBegin(int may_redraw);
void MioPan_RedrawEnd(void);

/* This frame has been drawn before. */
int MioPan_Redrawing(void);

/* Between Begin() and End() of a tick in between, once the frame is drawn: set
 * what drawing changes to how the frame left it, so that running the drawing
 * again gives the *next* frame's picture.  Poses and the camera stay as this
 * tick has them.  MioPan_DrawingAhead() is nonzero from here to End().  What
 * comes of it is not shown; see MioPan_RendererBlendAhead(). */
void MioPan_RedrawAhead(void);
int  MioPan_DrawingAhead(void);

#ifdef __cplusplus
}
#endif

#define MIOPAN_REDRAW_JOIN2(a, b) a##b
#define MIOPAN_REDRAW_JOIN(a, b)  MIOPAN_REDRAW_JOIN2(a, b)

/* After the declaration of a static, in a file or in a function. */
#define MIOPAN_REDRAWN(variable)                                              \
    [[maybe_unused]] static const int MIOPAN_REDRAW_JOIN(miopan_redrawn_, __LINE__) = \
        MioPan_RedrawKeep((void *)&(variable), (unsigned int)sizeof(variable))

#define MIOPAN_POSED(variable)                                                \
    [[maybe_unused]] static const int MIOPAN_REDRAW_JOIN(miopan_redrawn_, __LINE__) = \
        MioPan_RedrawKeepPose((void *)&(variable), (unsigned int)sizeof(variable))

#endif /* MIOPAN_REDRAW_H */
