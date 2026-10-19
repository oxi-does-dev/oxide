#ifndef OX_SITOA_H
#define OX_SITOA_H

#include <stdbool.h>
#include <stdint.h>

#include "server.h"
#include "view.h"

/*
 * Sitoa — the window model of oxide ("to bind" in Finnish).
 *
 * Every managed window fills the usable area by default.  Switching windows
 * means raising another one, not rearranging them: the focused window covers
 * the desktop, the rest stay stacked underneath at full size.
 *
 * Super+Alt+<letter> binds the focused window to a slot ("on the go"):
 * pressing the combo on an unbound slot binds the current window, pressing
 * it on another window's slot switches to that window, and pressing it on
 * the focused window's own slot unbinds it.  Bindings are matched by evdev
 * keycode, so the letter is the physical QWERTY key, independent of the XKB
 * layout (us/ru).
 *
 * Super+W opens the grid: every window becomes a live thumbnail, laid out
 * in a grid.  Click a thumbnail or press Enter to switch to it; press
 * Super+Alt+<letter> to bind the selected window.
 */

#define SITOA_SLOTS 26

void sitoa_init(struct ox_server *server);
void sitoa_destroy(struct ox_server *server);

/* Called when a view is mapped: initialises its Sitoa state. */
void sitoa_view_mapped(struct ox_view *view);

/* Configure a view to its box (used on the initial commit). */
void sitoa_place_view(struct ox_view *view);

/* Recompute the layout (or the overview grid) and broadcast the state. */
void sitoa_arrange(struct ox_server *server);

/* Focus a view (raise it above the stack). */
void sitoa_focus(struct ox_server *server, struct ox_view *view);

/* Focus the next (dir > 0) or previous (dir < 0) window; while the grid is
 * open, move the selection instead. */
void sitoa_cycle(struct ox_server *server, int dir);

/* Toggle floating (free move/resize) for the focused window. */
void sitoa_toggle_floating(struct ox_server *server);

/* Toggle true fullscreen (covers panels too) for the focused window. */
void sitoa_toggle_fullscreen(struct ox_server *server);

/* Put the focused window back into the default full-area state. */
void sitoa_maximize(struct ox_server *server);

/* Close the focused window (or the selected one in the grid). */
void sitoa_close_current(struct ox_server *server);

/* Super+Alt+<letter>: bind/switch/unbind.  Returns false when the keycode
 * is not one of the 26 slot keys. */
bool sitoa_slot_key(struct ox_server *server, uint32_t keycode);

/* Letter shown in the IPC state for a slot, or '\0'. */
char sitoa_slot_letter(int slot);

/* Grid overview (Super+W). */
bool sitoa_overview_active(struct ox_server *server);
void sitoa_overview_toggle(struct ox_server *server);
void sitoa_overview_close(struct ox_server *server, bool focus_selected);
void sitoa_overview_move(struct ox_server *server, int dx, int dy);
bool sitoa_overview_click(struct ox_server *server, double lx, double ly);

/* Interactive move/resize: keep the given box and mark the view floating. */
void sitoa_float_begin(struct ox_view *view, struct wlr_box box);
void sitoa_float_update(struct ox_view *view, struct wlr_box box);
void sitoa_float_end(struct ox_view *view);

/* Re-apply the current transform after a surface commit. */
void sitoa_view_commit(struct ox_view *view);

#endif
