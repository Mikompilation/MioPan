/* ==========================================================================
 *  ingame/photo/finder_mouse.h
 *
 *  PORT ADDITION -- no ROM counterpart.  The mouse's buttons on the Camera
 *  Obscura, the same ones MikuPan and ReiPan give it:
 *
 *    Right     raise the camera -- held to keep it up, or a click each way
 *    Left      the shutter, while it is up
 *    Middle    the power shot, while it is up
 *    Wheel     the previous / the next film, while it is up
 *
 *  Options > Controls switches it ([game] finder_mouse in miopan.ini).
 *
 *  They press the game's own buttons, whichever the controller type in force
 *  (opt_wrk.pad_type) puts the action on, so the game runs the code it runs
 *  for the pad.  The film goes through finder_dpad.h's step, as the d-pad's
 *  does.  A mouse button or wheel direction the player has bound to something
 *  in Options > Bindings is that binding's alone, and does nothing here.
 * ======================================================================== */

#ifndef _INGAME_PHOTO_FINDER_MOUSE_H
#define _INGAME_PHOTO_FINDER_MOUSE_H

/* [game] finder_mouse */
#define FINDER_MOUSE_OFF    0
#define FINDER_MOUSE_HOLD   1               /* up while the button is held   */
#define FINDER_MOUSE_TOGGLE 2               /* a click raises, a click lowers */

/* Once per pad read, from MioPan_InputUpdate(), after the mouse's own state
 * has moved on: what the buttons press this read. */
void FinderMousePoll(void);

/* 1 while the mouse holds logical button `index` (MioPan_InputButtonHeld()'s
 * indices) down. */
int  FinderMouseHeld(int index);

/* One finder frame's wheel, from PlyrFinderCtrl(). */
void FinderMouseFilmCtrl(void);

#endif /* _INGAME_PHOTO_FINDER_MOUSE_H */
