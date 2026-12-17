#ifndef MIOPAN_SCENERY_H
#define MIOPAN_SCENERY_H

#include "graphics/graph3d/gra3dTypes.h"
#include "graphics/graph3d/sgd_types.h"

/*
 * The rooms' own triangles on the CPU, for a camera to collide with.
 *
 * The game has no collision for a camera that hangs behind the player: its map
 * hit data says where she may walk, so a low table stops it as a wall does and
 * a ceiling is not there at all.  What a camera must not pass through is what
 * is drawn, so this reads the models themselves: the resident rooms and every
 * placed model -- furniture, shut doors -- that MapPutDraw() would draw.  It
 * reads them whether or not they are on screen, as the wall the camera is
 * backing into is behind it.
 *
 * Each model is decoded once, in its own space (MioPan_SceneryForget() drops
 * it when sgdRemap() puts something else there); where its parts stand is read
 * again by every MioPan_SceneryGather().
 */

/* Take the scenery as it stands now.  Once a tick, before casting. */
void MioPan_SceneryGather(void);

/* How far a sphere of `radius` gets from `from` along the unit vector `dir`
 * before it meets the scenery, `length` at most.  It is five rays, not a true
 * sphere.  Pieces narrower than `thin` both ways across the floor -- a rope, a
 * pole, a candle -- are looked past. */
float MioPan_SceneryCast(const float from[3], const float dir[3], float length,
                         float radius, float thin);

/* The model at `owner` is about to be something else. */
void MioPan_SceneryForget(const SGDFILEHEADER *owner);

#endif
