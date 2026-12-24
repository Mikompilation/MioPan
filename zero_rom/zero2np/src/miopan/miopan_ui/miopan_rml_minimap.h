#ifndef MIOPAN_RML_MINIMAP_H
#define MIOPAN_RML_MINIMAP_H

/*
 * PORT ADDITION -- no ROM counterpart.  A small map in the corner of the
 * screen during play, as the game's later releases have one: the ground round
 * Mio, close up, with her arrow in the middle and north up.  Options > Game
 * switches it ([game] minimap in miopan.ini).
 *
 * It is the menu's Map page (menu_map.c) seen through a small window: the same
 * sheets, doors and save points out of the game's own files, and the same rule
 * for what is drawn -- a room she has not been in is not there.  The files are
 * read into memory of the port's own, so neither the game's heap nor its
 * loader knows of it.
 *
 * It is decoration: it takes no input, and it changes nothing the game reads.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Put the map up for this tick, from where Mio is now.  A tick that does not
 * ask hides it, which is how it leaves with the phase of play. */
void MioPan_RmlMinimapShow(void);

#ifdef __cplusplus
}

namespace Rml
{
class Context;
}

namespace MioPanRmlMinimap
{
bool Init(Rml::Context *context);
void Shutdown();
void Frame();
}
#endif

#endif
