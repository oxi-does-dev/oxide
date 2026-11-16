#ifndef OX_SITOA_H
#define OX_SITOA_H

#include <stdbool.h>
#include <stdint.h>

#include "server.h"
#include "view.h"

/*
 * Sitoa — the window model of oxide ("to bind" in Finnish).
 *
 * Windows live on a horizontal strip, one frame per window, like frames on
 * a cassette tape.  A frame is the size of the usable area, so two windows
 * never overlap by default: switching focus slides the strip sideways so
 * the next frame is in view.  A new window opens as its own new frame
 * ("its own workspace") and the strip slides to it.
 *
 * Frames can be combined on purpose: Super+Alt+2 moves the focused window
 * into the frame bound to Super+2 (or Super+Alt+Left/Right for the
 * neighbouring frame).  Windows sharing a frame are tiled side by side;
 * Super+Alt+Down splits one back out into a fresh frame.
 *
 * Key assignments: Super+Alt+Z arms "assign" mode; the next modified key
 * combo (say Super+3) binds the focused window, and later pressing Super+3
 * slides to that window.  By default every window gets the first free
 * Super+1..9 combo that matches its frame number; closing a window
 * renumbers the remaining auto-assigned ones, manually bound windows keep
 * their combo.
 *
 * Super+F is true fullscreen above panels, Super+Alt+Space detaches a
 * window into floating (the only state allowed to overlap), Super+C puts a
 * floating window back into its frame.  Super+W shows the grid of all
 * frames as live thumbnails.
 */

#define SITOA_SLOTS 26 /* legacy letter table, kept for the name field */

void sitoa_init(struct ox_server *server);
void sitoa_destroy(struct ox_server *server);

/* Called when a view is mapped: appends it as a new strip frame. */
void sitoa_view_mapped(struct ox_view *view);

/* Called when a view is unmapped: drops it from the strip at once and
 * renumbers the remaining auto-assigned combos. */
void sitoa_view_unmapped(struct ox_view *view);

/* Configure a view to its box (used on the initial commit). */
void sitoa_place_view(struct ox_view *view);

/* Принять натуральный размер плавающего окна с пустой геометрией на
 * карте: вызывается из commit-путей xdg/xwayland. */
void sitoa_float_adopt_natural(struct ox_view *view);

/* Live reload: сохранение сессии, exec-перезапуск и восстановление. */
void sitoa_session_save(struct ox_server *server);
void sitoa_restore_load(struct ox_server *server);
void sitoa_restore_spawn_all(struct ox_server *server);
bool sitoa_restore_consume(struct ox_view *view);
void sitoa_reload(struct ox_server *server);

/* Recompute the layout (frame positions) and broadcast the state. */
void sitoa_arrange(struct ox_server *server);

/* Focus a view: raise and slide the strip to its frame. */
void sitoa_focus(struct ox_server *server, struct ox_view *view);

/* Focus the next (dir > 0) or previous (dir < 0) frame; while the grid is
 * open, move the selection instead. */
void sitoa_cycle(struct ox_server *server, int dir);

/* Toggle floating (free move/resize, the only allowed overlap). */
void sitoa_toggle_floating(struct ox_server *server);

/* Toggle true fullscreen (covers panels too) for the focused window. */
void sitoa_toggle_fullscreen(struct ox_server *server);

/* Put the focused window back into its strip frame. */
void sitoa_maximize(struct ox_server *server);

/* Merge: move the focused window into the neighbouring frame (dir < 0 to
 * the left, dir > 0 to the right).  Both windows then share that frame,
 * tiled side by side.  Returns true if a neighbouring frame existed. */
bool sitoa_merge(struct ox_server *server, int dir);

/* Move the focused window into the frame of the window bound to
 * Super+<combo>, e.g. Super+Alt+2 moves it into the frame on Super+2.
 * Returns true if such a window exists. */
bool sitoa_move_to_slot(struct ox_server *server, uint32_t keycode, uint32_t modifiers);

/* Split the focused window out of its frame into a new frame right after
 * it.  Returns true if the frame had other windows. */
bool sitoa_unmerge(struct ox_server *server);

/* 0-based frame number of the view, -1 if it is not on the strip. */
int sitoa_frame_number(struct ox_view *view);

/* How many windows share the view's frame (0 if not on the strip). */
int sitoa_frame_size(struct ox_view *view);

/* Close the focused window (or the selected one in the grid). */
void sitoa_close_current(struct ox_server *server);

/* Assignments: Super+Alt+Z arms the mode, the next modified combo binds
 * the focused window.  sitoa_assign_key feeds key presses while armed and
 * returns true if the key was consumed. */
void sitoa_arm_assignment(struct ox_server *server);
void sitoa_disarm_assignment(struct ox_server *server, const char *signal_word);
bool sitoa_assign_key(struct ox_server *server, uint32_t keycode, uint32_t modifiers);

/* Pressing an assigned combo slides to its window; returns true if this
 * (mods, keycode) belongs to some window. */
bool sitoa_slot_press(struct ox_server *server, uint32_t keycode, uint32_t modifiers);

/* Human-readable combo for the IPC state, e.g. "Super+3" or "". */
void sitoa_slot_label(struct ox_view *view, char *buf, size_t len);

/* Grid overview (Super+W). */
bool sitoa_overview_active(struct ox_server *server);
void sitoa_overview_toggle(struct ox_server *server);
/* Pick under the cursor: hovered thumbnail embiggens (grows to the
 * selected size) and becomes the selection; NULL shrinks back. */
void sitoa_overview_hover(struct ox_server *server, struct ox_view *view);
void sitoa_overview_close(struct ox_server *server, bool focus_selected);
void sitoa_overview_move(struct ox_server *server, int dx, int dy);
bool sitoa_overview_click(struct ox_server *server, double lx, double ly);

/* Interactive move/resize: keep the given box and mark the view floating. */
void sitoa_float_begin(struct ox_view *view, struct wlr_box box);
void sitoa_float_update(struct ox_view *view, struct wlr_box box);
void sitoa_float_end(struct ox_view *view);

/* Re-apply the current transform after a surface commit. */
void sitoa_view_commit(struct ox_view *view);

bool view_visible(struct ox_view *view);

/* Layout helpers used by seat.c for tile resize/move. */
void sitoa_geometry(struct ox_server *server, struct wlr_box *usable, struct wlr_box *full);
struct wlr_box frame_cell(struct ox_server *server, struct ox_view *view, const struct wlr_box *usable);
int frame_index(struct ox_server *server, struct ox_view *view);
int frame_scene_x(struct ox_server *server, int i, const struct wlr_box *usable);


#endif
