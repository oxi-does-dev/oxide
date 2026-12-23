#ifndef OX_TILE_H
#define OX_TILE_H

#include <stdbool.h>
#include <stdint.h>

#include "server.h"
#include "view.h"

/*
 * The oxide tiler.
 *
 * Every workspace is a plain master-stack layout: the first window takes the
 * master column on the left, every other window is stacked in a single column
 * on the right.  New windows join the bottom of the stack; Super+J/K (or the
 * arrows) moves focus, Super+Shift+J/K moves a window inside the stack,
 * Super+M makes the focused window the master, Super+H/L adjust the master
 * width by five percent.  Dragging the divider with the mouse does the same.
 *
 * Super+1..9 switches workspace, Super+Alt+1..9 moves the focused window
 * to one.  Super+Alt+Space detaches a window into floating mode (the only
 * state where windows may overlap), Super+C puts it back into the layout.
 * Super+F is true fullscreen above the panels; Super+Alt+F maximizes the
 * window over the usable area (panels stay visible) and toggles back.
 *
 * Geometry follows Rocksy: Nord-coloured 2 px borders, sharp corners, a
 * 10 px gap and no client-side decorations.
 */

void tile_init(struct ox_server *server);
void tile_destroy(struct ox_server *server);

/* Re-read gap/border/colours/ratio/animation from settings (init + reload). */
void tile_apply_settings(struct ox_server *server);

/* Called when a view is mapped: joins the focused workspace, or floats. */
void tile_view_mapped(struct ox_view *view);

/* Called when a view is unmapped: drops it from the layout. */
void tile_view_unmapped(struct ox_view *view);

/* Configure a view to its box (used on the initial commit). */
void tile_place_view(struct ox_view *view);

/* Принять натуральный размер плавающего окна с пустой геометрией на
 * карте: вызывается из commit-путей xdg/xwayland. */
void tile_float_adopt_natural(struct ox_view *view);

/* Remove a view from the tiled list (NULL-safe). */
void tile_unlink(struct ox_view *view);

/* Recompute the layout and broadcast the state. */
void tile_arrange(struct ox_server *server);

/* During a workspace slide, the pixel offset of |workspace|; 0 when idle. */
int tile_anim_dx(struct ox_server *server, int workspace);

/* Focus a view (on its workspace) and raise it. */
void tile_focus(struct ox_server *server, struct ox_view *view);

/* Focus the next (dir > 0) or previous (dir < 0) tiled window. */
void tile_cycle(struct ox_server *server, int dir);

/* Move the focused tiled window one slot down (dir > 0) or up. */
void tile_swap(struct ox_server *server, int dir);

/* Swap the focused window with the master (make it the master). */
void tile_zoom_master(struct ox_server *server);

/* Adjust the master width by |delta| (0.05 = five percent). */
void tile_resize_master(struct ox_server *server, double delta);

/* Toggle floating (free move/resize, the only allowed overlap). */
void tile_toggle_floating(struct ox_server *server);

/* Toggle true fullscreen (covers panels too) for the focused window. */
void tile_toggle_fullscreen(struct ox_server *server);

/* Maximize the view over the usable area (panels stay visible; this is
 * not fullscreen).  Maximizing a fullscreen view first leaves fullscreen. */
void tile_set_maximized(struct ox_view *view, bool maximized);

/* Toggle maximize for the focused window. */
void tile_toggle_maximized(struct ox_server *server);

/* Put the focused window back into the master-stack layout. */
void tile_tile_current(struct ox_server *server);

/* Switch to / move the focused window to a 0-based workspace. */
void tile_set_workspace(struct ox_server *server, int workspace);
void tile_move_to_workspace(struct ox_server *server, int workspace);

/* Close the focused window. */
void tile_close_current(struct ox_server *server);

/* Interactive move/resize: keep the given box and mark the view floating. */
void tile_float_begin(struct ox_view *view, struct wlr_box box);
void tile_float_update(struct ox_view *view, struct wlr_box box);
void tile_float_end(struct ox_view *view);

/* Re-apply the current transform after a surface commit. */
void tile_view_commit(struct ox_view *view);

bool view_visible(struct ox_view *view);

/* Layout helpers used by seat.c for the master divider. */
void tile_geometry(struct ox_server *server, struct wlr_box *usable, struct wlr_box *full);
bool tile_divider_hit(struct ox_server *server, double x, double y);
void tile_divider_set(struct ox_server *server, double x);

/* 1-based workspace number of the view, or 0 if it is not mapped. */
int tile_workspace_number(struct ox_view *view);

/* How many windows (tiled, floating or fullscreen) share the workspace. */
int tile_workspace_size(struct ox_view *view);

#endif
