#ifndef OX_ORBIT_H
#define OX_ORBIT_H

#include <stdbool.h>

#include "server.h"
#include "view.h"

/*
 * Orbit — the window model of oxide.
 *
 * The focused window sits in the middle of the screen ("the core"). Every
 * other window is a live miniature on the ring around it, scaled and dimmed
 * by depth: windows near the bottom of the ring are the closest to the
 * viewer.  Cycling rotates the ring by one slot: the window at the front
 * flies into the core, the old core drops back into the tail of the ring.
 */

#define ORBIT_CORE_W 0.60       /* core width,  fraction of the usable area */
#define ORBIT_CORE_H 0.56       /* core height, fraction of the usable area */
#define ORBIT_RING_A 0.40       /* ring semi-axis X, fraction of usable width */
#define ORBIT_RING_B 0.37       /* ring semi-axis Y, fraction of usable height */
#define ORBIT_MAX_SATS 8        /* live miniatures visible on the ring */
#define ORBIT_SAT_SCALE_MIN 0.20
#define ORBIT_SAT_SCALE_MAX 0.30
#define ORBIT_OPACITY_MIN 0.80

struct ox_server;
struct ox_view;

void orbit_init(struct ox_server *server);
void orbit_destroy(struct ox_server *server);

/* Called when a view is mapped: initialises its orbit state. */
void orbit_view_mapped(struct ox_view *view);

/* Configure a view to the core box (used on the initial commit). */
void orbit_place_view(struct ox_view *view);

/* Recompute the ring and start the animation towards the new layout. */
void orbit_arrange(struct ox_server *server);

/* Focus a view (and rotate it into the core). */
void orbit_focus(struct ox_server *server, struct ox_view *view);

/* Focus the next (dir > 0) or previous (dir < 0) view on the ring. */
void orbit_cycle(struct ox_server *server, int dir);

/* Toggle between "orbit" (ring visible) and focus (core fills the screen). */
void orbit_toggle_focus_mode(struct ox_server *server);

/* Toggle the tiling layout (master + stack) on and off. */
void orbit_toggle_tile_mode(struct ox_server *server);

/* Interactive move/resize: detach a view from the ring or the grid and
 * keep the given box until it is put back by a later arrange. */
void orbit_float_begin(struct ox_view *view, struct wlr_box box);
void orbit_float_update(struct ox_view *view, struct wlr_box box);
void orbit_float_end(struct ox_view *view);

/* Put the focused view back into the orbit/tile layout (or detach it). */
void orbit_toggle_floating(struct ox_server *server);

/* True when the view takes part in the current layout (not floating). */
bool orbit_view_is_tiled(struct ox_view *view);

/* Re-apply the current transform after a surface commit. */
void orbit_view_commit(struct ox_view *view);

#endif
