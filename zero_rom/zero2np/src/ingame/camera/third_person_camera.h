/* ==========================================================================
 *  ingame/camera/third_person_camera.h
 *
 *  PORT ADDITION -- no ROM counterpart.  The over-the-shoulder view: a camera
 *  that follows Mio from behind in place of the game's fixed room angles, as
 *  MikuPan and ReiPan have.  Options > Special switches it ([game]
 *  third_person in miopan.ini); the first-person view wins if both are on.
 *
 *  It hangs off the game's cameras exactly as first_person_camera.h does, and
 *  for the same reasons: the map camera runs as ever and this one is put over
 *  it afterwards, only when nothing else holds the view, and taken off again
 *  before the game's camera next runs.
 *
 *  The right stick and the mouse orbit it, R3 brings it back behind her, and
 *  while she walks with neither touched it drifts there by itself.  She heads
 *  where the stick points as seen through it.  The torch, the right stick's in
 *  the ROM, shines where the view looks, as far as her arm goes.  Raising the
 *  Camera Obscura keeps the aim.
 *
 *  It collides with the rooms and furniture as they are drawn
 *  (miopan/rendering/miopan_scenery.h), so it looks over a low table and stops
 *  at a wall, a ceiling or a shut door.
 * ======================================================================== */

#ifndef _INGAME_CAMERA_THIRD_PERSON_CAMERA_H
#define _INGAME_CAMERA_THIRD_PERSON_CAMERA_H

/* 1 while the player has asked for this view, and not the first-person one. */
int   ThirdPersonEnabled(void);

/* 1 while the last CameraMain() put this camera on screen. */
int   ThirdPersonViewActive(void);

/* Where it looks: the heading as mbox.rot[1] has it, and the pitch, + up. */
float ThirdPersonGetYaw(void);
float ThirdPersonGetPitch(void);

/* 1 when it is so close that Mio would fill the view: do not draw her. */
int   ThirdPersonHidesPlayer(void);

/* Player side, from PlyrNModeCtrl() while the view is active: the right stick,
 * the mouse and R3 turn it.  Asks for the mouse each tick. */
void  ThirdPersonLookCtrl(void);

/* Camera side, all from CameraMain(), as first_person_camera.h's. */
void  ThirdPersonCameraRestore(void);
void  ThirdPersonCameraCtrl(int may_take);
void  ThirdPersonCameraYield(void);

#endif /* _INGAME_CAMERA_THIRD_PERSON_CAMERA_H */
