/*
 * Oxide: Sitoa window model — the cassette.
 *
 * Windows are frames on a horizontal strip, each one the size of the
 * usable area, so neighbours never overlap.  Switching focus slides the
 * strip sideways; a new window opens as its own new frame and the strip
 * slides to it, like advancing a film.  Frames can be combined explicitly
 * (Super+Alt+Left/Right): windows sharing a frame are tiled side by side
 * inside it, and Super+Alt+Down splits one back out.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "seat.h"
#include "server.h"
#include "util.h"
#include "sitoa.h"
#include "view.h"

#define STRIP_TICK_MS 16     /* slide animation timer */
#define STRIP_SPEED 0.22     /* easing per tick */
#define OVERVIEW_MARGIN 24   /* space around the thumbnail grid */
#define OVERVIEW_GAP 16      /* space between thumbnails */
#define OVERVIEW_OTHER_SCALE 0.90
#define ASSIGN_TIMEOUT_MS 2500

#define MOD_MASK (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT)

static struct ox_view *slot_owner(struct ox_server *server, uint32_t mods, uint32_t keycode);
static void overview_layout(struct ox_server *server);

/* The physical letter keys, for human-readable slot labels. */
static const uint32_t letter_keys[SITOA_SLOTS] = {
	KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J,
	KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T,
	KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
};

static const char *
key_name(uint32_t keycode)
{
	static char buf[16];

	switch (keycode) {
	case KEY_1: return "1";
	case KEY_2: return "2";
	case KEY_3: return "3";
	case KEY_4: return "4";
	case KEY_5: return "5";
	case KEY_6: return "6";
	case KEY_7: return "7";
	case KEY_8: return "8";
	case KEY_9: return "9";
	case KEY_0: return "0";
	case KEY_SPACE: return "Space";
	case KEY_ESC: return "Esc";
	case KEY_TAB: return "Tab";
	case KEY_ENTER: case KEY_KPENTER: return "Enter";
	case KEY_UP: return "Up";
	case KEY_DOWN: return "Down";
	case KEY_LEFT: return "Left";
	case KEY_RIGHT: return "Right";
	case KEY_HOME: return "Home";
	case KEY_END: return "End";
	case KEY_PAGEUP: return "PgUp";
	case KEY_PAGEDOWN: return "PgDn";
	}
	for (int i = 0; i < SITOA_SLOTS; i++) {
		if (letter_keys[i] == keycode) {
			buf[0] = (char) ('a' + i);
			buf[1] = '\0';
			return buf;
		}
	}
	snprintf(buf, sizeof(buf), "key%u", keycode);
	return buf;
}

void
sitoa_slot_label(struct ox_view *view, char *out, size_t len)
{
	if (out == NULL || len == 0) {
		return;
	}
	out[0] = '\0';
	if (view == NULL || view->slot == 0) {
		return;
	}

	char *p = out;
	const char *end = out + len;
	uint32_t mods = view->slot_mods;
	if ((mods & WLR_MODIFIER_LOGO) != 0)  p = stpcpy(p, "Super+");
	if ((mods & WLR_MODIFIER_CTRL) != 0)  p = stpcpy(p, "Ctrl+");
	if ((mods & WLR_MODIFIER_ALT) != 0)   p = stpcpy(p, "Alt+");
	if ((mods & WLR_MODIFIER_SHIFT) != 0) p = stpcpy(p, "Shift+");

	snprintf(p, (size_t) (end - p), "%s", key_name(view->slot));
}

/* The layer code keeps the usable area up to date; fall back to the full
 * output layout before any surface or output exists. */
void
sitoa_geometry(struct ox_server *server, struct wlr_box *usable, struct wlr_box *full)
{
	*usable = server->usable_box;
	if (usable->width <= 0 || usable->height <= 0) {
		wlr_output_layout_get_box(server->output_layout, NULL, usable);
	}
	if (usable->width <= 0 || usable->height <= 0) {
		*usable = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 720};
	}

	*full = *usable;
	wlr_output_layout_get_box(server->output_layout, NULL, full);
	if (full->width <= 0 || full->height <= 0) {
		*full = *usable;
	}
}

/* Scale every surface buffer inside a view (including subsurfaces and
 * popups) to |scale|; a scale of 1 restores the natural size. */
static void
apply_node_scale(struct wlr_scene_node *node, double scale, double opacity)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
		struct wlr_scene_surface *surface = wlr_scene_surface_try_from_buffer(buffer);
		if (surface != NULL) {
			int w = surface->surface->current.width;
			int h = surface->surface->current.height;
			if (scale < 0.999 && w > 0 && h > 0) {
				wlr_scene_buffer_set_dest_size(buffer, (int) lround(w * scale),
							       (int) lround(h * scale));
			} else {
				wlr_scene_buffer_set_dest_size(buffer, 0, 0);
			}
		}
		wlr_scene_buffer_set_opacity(buffer, (float) opacity);
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each (child, &tree->children, link) {
			apply_node_scale(child, scale, opacity);
		}
	}
}

bool
view_visible(struct ox_view *view)
{
	return view->on_stage && view->scene_tree != NULL && view_is_managed(view);
}

static int
count_views(struct ox_server *server)
{
	int count = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view)) {
			count++;
		}
	}
	return count;
}

static struct ox_view *
first_visible(struct ox_server *server)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view)) {
			return view;
		}
	}
	return NULL;
}

static struct ox_view *
current_view(struct ox_server *server)
{
	if (server->overview && server->overview_sel != NULL) {
		return server->overview_sel;
	}
	return server->focused;
}

/* ── Frames: windows sharing one frame are tiled inside it ─────────────── */

/* Views with the same frame_id form one frame.  Members are kept
 * contiguous on the strip, so frames can be walked by frame_id changes. */

int
frame_index(struct ox_server *server, struct ox_view *view)
{
	int idx = -1;
	uint32_t prev = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != prev) {
			idx++;
			prev = v->frame_id;
		}
		if (v == view) {
			return idx;
		}
	}
	return -1;
}

static int
frame_total(struct ox_server *server)
{
	int n = 0;
	uint32_t prev = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != prev) {
			n++;
			prev = v->frame_id;
		}
	}
	return n;
}

/* First member of the frame with index |target| in strip order. */
static struct ox_view *
frame_at(struct ox_server *server, int target)
{
	int idx = -1;
	uint32_t prev = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != prev) {
			idx++;
			prev = v->frame_id;
			if (idx == target) {
				return v;
			}
		}
	}
	return NULL;
}

static struct ox_view *
frame_last(struct ox_server *server, uint32_t id, struct ox_view *skip)
{
	struct ox_view *v, *last = NULL;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v != skip && v->frame_id == id) {
			last = v;
		}
	}
	return last;
}

static bool
view_tiled(struct ox_view *view)
{
	return view_visible(view) && !view->floating && !view->fullscreen;
}

static int
frame_tiled_count(struct ox_server *server, uint32_t id)
{
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == id && view_tiled(v)) {
			n++;
		}
	}
	return n;
}

static int
frame_visible_count(struct ox_server *server, uint32_t id)
{
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == id && view_visible(v)) {
			n++;
		}
	}
	return n;
}

static int
frame_visible_pos(struct ox_server *server, struct ox_view *view)
{
	int pos = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v == view) {
			return pos;
		}
		if (v->frame_id == view->frame_id && view_visible(v)) {
			pos++;
		}
	}
	return 0;
}

/* Cell of a tiled window inside its frame: members split the usable area
 * into equal columns.  A window alone in its frame gets the whole area. */
struct wlr_box
frame_cell(struct ox_server *server, struct ox_view *view, const struct wlr_box *usable)
{
	struct wlr_box cell = *usable;
	int n = frame_tiled_count(server, view->frame_id);
	if (n <= 1) {
		return cell;
	}
	/* Weighted columns: equal weights (1.0) give the old equal split,
	 * but a resize drag can skew the weights of two neighbours. */
	double total = 0.0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == view->frame_id && view_tiled(v)) {
			if (v->tile_weight <= 0.0) {
				v->tile_weight = 1.0;
			}
			total += v->tile_weight;
		}
	}
	if (total <= 0.0) {
		total = (double) n;
	}

	double before = 0.0;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != view->frame_id || !view_tiled(v)) {
			continue;
		}
		if (v == view) {
			break;
		}
		before += v->tile_weight;
	}

	double after = before + view->tile_weight;
	cell.x = usable->x + (int) lround(usable->width * before / total);
	int x2 = usable->x + (int) lround(usable->width * after / total);
	cell.width = x2 - cell.x;
	if (cell.width < 1) {
		cell.width = 1;
	}
	return cell;
}

/* Scene position of frame |i| taking the strip scroll offset into account. */
int
frame_scene_x(struct ox_server *server, int i, const struct wlr_box *usable)
{
	return usable->x + (int) nearbyint((double) i * usable->width - server->strip_offset);
}

static void
reparent(struct ox_view *view, struct wlr_scene_tree *parent)
{
	if (view->scene_tree->node.parent != parent) {
		wlr_scene_node_reparent(&view->scene_tree->node, parent);
	}
}

/* Translate a view to its current place: fullscreen covers the output,
 * floating keeps its own box (the deliberate exception), everything else
 * rides the strip at full usable size.  With |configure| the client is
 * reconfigured too; animation ticks call it with false. */
static void
apply_view(struct ox_server *server, struct ox_view *view, bool configure)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	struct wlr_box box = usable;
	bool maximized = true;
	if (view->fullscreen) {
		box = full;
		maximized = false;
	} else if (view->floating) {
		box = view->float_box;
		maximized = false;
	} else {
		box = frame_cell(server, view, &usable);
	}

	if (configure && box.width > 0 && box.height > 0) {
		view_set_core(view, box.x, box.y, box.width, box.height, maximized);
	}

	struct wlr_scene_tree *parent =
		(view->fullscreen && view == server->focused) ? server->fullscreen_tree : server->window_tree;
	reparent(view, parent);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);

	if (view->fullscreen) {
		wlr_scene_node_set_position(&view->scene_tree->node, full.x, full.y);
	} else if (view->floating) {
		wlr_scene_node_set_position(&view->scene_tree->node, view->float_box.x, view->float_box.y);
	} else {
		int i = frame_index(server, view);
		int x = (i >= 0) ? frame_scene_x(server, i, &usable) : usable.x;
		x += box.x - usable.x;
		wlr_scene_node_set_position(&view->scene_tree->node, x, usable.y);
	}
	apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
}

void
sitoa_init(struct ox_server *server)
{
	wl_list_init(&server->strip);
	server->strip_offset = 0.0;
	server->strip_timer = NULL;
	server->assign_armed = false;
	server->assign_view = NULL;
	server->assign_timer = NULL;
	server->focused = NULL;
	server->overview = false;
	server->overview_sel = NULL;
	server->overview_hover_origin = NULL;
	server->overview_hover_armed = false;
	server->overview_hover_armed = false;
	server->axis_accum = 0.0;

	/* Layer-shell trees in stacking order around the strip tree. */
	server->layer_background_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_bottom_tree = wlr_scene_tree_create(&server->scene->tree);
	server->window_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_top_tree = wlr_scene_tree_create(&server->scene->tree);
	server->fullscreen_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_overlay_tree = wlr_scene_tree_create(&server->scene->tree);
	if (server->layer_background_tree == NULL || server->layer_bottom_tree == NULL ||
	    server->window_tree == NULL || server->layer_top_tree == NULL ||
	    server->fullscreen_tree == NULL || server->layer_overlay_tree == NULL) {
		wlr_log(WLR_ERROR, "Failed to create the scene trees");
	}
}

void
sitoa_destroy(struct ox_server *server)
{
	if (server->strip_timer != NULL) {
		wl_event_source_remove(server->strip_timer);
		server->strip_timer = NULL;
	}
	if (server->assign_timer != NULL) {
		wl_event_source_remove(server->assign_timer);
		server->assign_timer = NULL;
	}
}

void
sitoa_view_mapped(struct ox_view *view)
{
	struct ox_server *server = view->server;

	view->on_stage = true;
	if (view->scene_tree != NULL) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	}

	/* The new window opens as its own new frame at the end of the strip. */
	view->frame_id = ++server->next_frame_id;
	wl_list_init(&view->strip_link);
	wl_list_insert(server->strip.prev, &view->strip_link);

	/* Auto-assign a Super+<digit> combo: the frame number if it is
	 * still free, otherwise the first free digit. */
	int idx = frame_index(server, view);
	uint32_t chosen = 0;
	uint32_t preferred = (idx >= 0 && idx < 9) ? KEY_1 + (uint32_t) idx : 0;
	if (preferred != 0 && slot_owner(server, WLR_MODIFIER_LOGO, preferred) == NULL) {
		chosen = preferred;
	} else {
		for (int d = 0; d < 9; d++) {
			uint32_t key = KEY_1 + (uint32_t) d;
			if (slot_owner(server, WLR_MODIFIER_LOGO, key) == NULL) {
				chosen = key;
				break;
			}
		}
	}
	if (chosen != 0) {
		view->slot = (int) chosen;
		view->slot_mods = WLR_MODIFIER_LOGO;
		view->slot_auto = true;
	}

	sitoa_place_view(view);
}

void
sitoa_place_view(struct ox_view *view)
{
	struct ox_server *server = view->server;
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	struct wlr_box box = usable;
	bool maximized = true;
	if (view->fullscreen) {
		box = full;
		maximized = false;
	} else if (view->floating) {
		box = view->float_box;
		maximized = false;
	} else {
		box = frame_cell(server, view, &usable);
	}
	if (box.width <= 0 || box.height <= 0) {
		return;
	}

	view_set_core(view, box.x, box.y, box.width, box.height, maximized);
	if (view->scene_tree != NULL) {
		if (view->floating || view->fullscreen) {
			wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
		} else {
			/* On the initial commit the view is not on the strip
			 * yet; it will become the last frame. */
			int i = frame_index(server, view);
			if (i < 0) {
				i = frame_total(server);
			}
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, i, &usable) + box.x - usable.x,
						    usable.y);
		}
		apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
	}
}

/* ── The strip slide ───────────────────────────────────────────────────── */

static int
strip_tick(void *data)
{
	struct ox_server *server = data;
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	int idx = frame_index(server, server->focused);
	double target = (idx > 0) ? (double) idx * usable.width : 0.0;

	if (fabs(target - server->strip_offset) < 1.0) {
		server->strip_offset = target;
	} else {
		server->strip_offset += (target - server->strip_offset) * STRIP_SPEED;
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view) || view->floating || view->fullscreen) {
			continue;
		}
		int i = frame_index(server, view);
		struct wlr_box cell = frame_cell(server, view, &usable);
		wlr_scene_node_set_position(&view->scene_tree->node,
					    frame_scene_x(server, i, &usable) + cell.x - usable.x,
					    usable.y);
	}

	if (idx >= 0 && fabs(target - server->strip_offset) < 1.0) {
		server->strip_offset = target;
		wlr_log(WLR_DEBUG, "sitoa: slide settled at %.0f (frame %d)", server->strip_offset, idx);
		return 0; /* settled; the source stays for the next slide */
	}
	wl_event_source_timer_update(server->strip_timer, STRIP_TICK_MS);
	return 0;
}

static void
strip_slide_start(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);
	int idx = frame_index(server, server->focused);
	double target = (idx > 0) ? (double) idx * usable.width : 0.0;

	if (idx < 0 || fabs(target - server->strip_offset) < 0.5) {
		return;
	}

	if (server->strip_timer == NULL) {
		struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
		server->strip_timer = wl_event_loop_add_timer(loop, strip_tick, server);
		if (server->strip_timer == NULL) {
			server->strip_offset = target;
			return;
		}
	}
	wl_event_source_timer_update(server->strip_timer, STRIP_TICK_MS);
}

/* ── Assignments (Super+Alt+Z → combo) ─────────────────────────────────── */

static bool
slot_own(struct ox_view *view, uint32_t mods, uint32_t keycode)
{
	return view->slot != 0 && view->slot == (int) keycode && view->slot_mods == mods;
}

static struct ox_view *
slot_owner(struct ox_server *server, uint32_t mods, uint32_t keycode)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (slot_own(view, mods, keycode)) {
			return view;
		}
	}
	return NULL;
}

/* The window that represents a frame in the auto Super+1..9 numbering:
 * the first member that does not keep a manually assigned combo. */
static struct ox_view *
frame_rep(struct ox_server *server, uint32_t id)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view->frame_id != id) {
			continue;
		}
		if (view->slot != 0 && !view->slot_auto) {
			continue;
		}
		return view;
	}
	return NULL;
}

void
sitoa_strip_renumber(struct ox_server *server)
{
	/* Auto combos are always derived from the current frame order: drop
	 * them all, then give each frame the digit of its position.  Windows
	 * with manual combos keep those, and frames whose members all have
	 * manual combos simply get no auto digit. */
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view->slot_auto) {
			view->slot = 0;
			view->slot_mods = 0;
			view->slot_auto = false;
		}
	}

	int idx = -1;
	uint32_t prev = 0;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view->frame_id == prev) {
			continue;
		}
		prev = view->frame_id;
		idx++;
		if (idx >= 9) {
			continue;
		}
		uint32_t key = KEY_1 + (uint32_t) idx;
		if (slot_owner(server, WLR_MODIFIER_LOGO, key) != NULL) {
			continue;
		}
		struct ox_view *rep = frame_rep(server, view->frame_id);
		if (rep != NULL) {
			rep->slot = (int) key;
			rep->slot_mods = WLR_MODIFIER_LOGO;
			rep->slot_auto = true;
		}
	}
}

/* Called by view_unmap: the frame leaves the strip at once. */
void
sitoa_view_unmapped(struct ox_view *view)
{
	wl_list_remove(&view->strip_link);
	wl_list_init(&view->strip_link);
	sitoa_strip_renumber(view->server);
}

void
sitoa_disarm_assignment(struct ox_server *server, const char *signal_word)
{
	if (!server->assign_armed) {
		return;
	}
	server->assign_armed = false;
	server->assign_view = NULL;
	if (signal_word != NULL) {
		ox_signal(signal_word);
		if (strcmp(signal_word, "assigned") == 0) {
			sitoa_arrange(server); /* broadcasts the new slot state */
		} else {
			ipc_broadcast(server);
		}
	}
}

static int
assign_timeout(void *data)
{
	sitoa_disarm_assignment((struct ox_server *) data, "assign-off");
	return 0;
}

void
sitoa_arm_assignment(struct ox_server *server)
{
	if (server->assign_armed) {
		/* The chord pressed again cancels the mode. */
		sitoa_disarm_assignment(server, "assign-off");
		return;
	}
	if (current_view(server) == NULL) {
		return;
	}

	server->assign_armed = true;
	server->assign_view = current_view(server);

	if (server->assign_timer == NULL) {
		struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
		server->assign_timer = wl_event_loop_add_timer(loop, assign_timeout, server);
	} else {
		wl_event_source_timer_update(server->assign_timer, ASSIGN_TIMEOUT_MS);
	}

	ox_signal("assign");
	ipc_broadcast(server);
	wlr_log(WLR_INFO, "assign: armed — press a combo (Escape or the chord cancels)");
}

bool
sitoa_assign_key(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	if (!server->assign_armed) {
		return false;
	}

	/* Modifier-only presses must neither cancel nor get assigned.  Caps
	 * Lock switches the layout in this setup, so ignore it too. */
	switch (keycode) {
	case KEY_LEFTCTRL: case KEY_RIGHTCTRL:
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT:
	case KEY_LEFTALT: case KEY_RIGHTALT:
	case KEY_LEFTMETA: case KEY_RIGHTMETA:
	case KEY_CAPSLOCK:
		return true;
	}

	uint32_t mods = modifiers & MOD_MASK;

	if (keycode == KEY_ESC) {
		sitoa_disarm_assignment(server, "assign-off");
		return true;
	}
	if (keycode == KEY_Z && mods == (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT)) {
		/* The arm chord toggles the mode off. */
		sitoa_disarm_assignment(server, "assign-off");
		return true;
	}
	if ((mods & WLR_MODIFIER_LOGO) == 0) {
		/* Bare key press: leave the mode silently and forward the key. */
		sitoa_disarm_assignment(server, "assign-off");
		return false;
	}

	struct ox_view *view = server->assign_view;
	if (view == NULL || !view_visible(view)) {
		sitoa_disarm_assignment(server, "assign-off");
		return true;
	}

	struct ox_view *owner = slot_owner(server, mods, keycode);
	if (owner != NULL && owner != view) {
		owner->slot = 0;
		owner->slot_auto = false;
	}
	view->slot = (int) keycode;
	view->slot_mods = mods;
	view->slot_auto = false;

	char label[64];
	sitoa_slot_label(view, label, sizeof(label));
	wlr_log(WLR_INFO, "assign: window %u bound to %s", view->id, label);

	sitoa_disarm_assignment(server, "assigned");
	return true;
}

bool
sitoa_slot_press(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	uint32_t mods = modifiers & MOD_MASK;
	if (mods == 0) {
		return false;
	}
	if (keycode == KEY_Z && mods == (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT)) {
		return false; /* the arm chord always wins */
	}

	struct ox_view *owner = slot_owner(server, mods, keycode);
	if (owner == NULL) {
		return false;
	}

	if (owner == server->focused) {
		/* The window's own combo unbinds it. */
		owner->slot = 0;
		owner->slot_auto = false;
		wlr_log(WLR_INFO, "assign: cleared %s", key_name(keycode));
		sitoa_arrange(server);
		return true;
	}

	if (server->overview) {
		server->overview = false;
		server->overview_sel = NULL;
		server->overview_hover_origin = NULL;
		server->overview_hover_armed = false;
	}
	seat_set_focus(server->seat, owner);
	sitoa_arrange(server);
	return true;
}

/* ── Layout and focus ──────────────────────────────────────────────────── */

void
sitoa_arrange(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);
	server->usable_box = usable;

	if (server->overview) {
		overview_layout(server);
		ipc_broadcast(server);
		return;
	}

	/* An armed window that is gone or no longer in focus cancels the
	 * mode; nobody wants to assign a combo to a surprise target. */
	if (server->assign_armed) {
		struct ox_view *v = server->assign_view;
		bool on_target = v != NULL && view_visible(v) &&
			(server->overview ? v == server->overview_sel : v == server->focused);
		if (!on_target) {
			sitoa_disarm_assignment(server, "assign-off");
		}
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}
		apply_view(server, view, true);
	}

	/* In-strip frames never overlap; floating windows go above them. */
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view) && !view->floating && !view->fullscreen) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view) && view->floating) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}

	strip_slide_start(server);

	wlr_log(WLR_DEBUG, "sitoa: offset %.0f, usable %dx%d at %d,%d",
		server->strip_offset, usable.width, usable.height, usable.x, usable.y);
	ipc_broadcast(server);
}

void
sitoa_focus(struct ox_server *server, struct ox_view *view)
{
	if (view == NULL) {
		return;
	}

	if (server->views.next != &view->link) {
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
	}
	server->focused = view;
	sitoa_arrange(server);
}

void
sitoa_cycle(struct ox_server *server, int dir)
{
	if (server->overview) {
		sitoa_overview_move(server, dir > 0 ? 1 : -1, 0);
		return;
	}

	if (count_views(server) == 0) {
		return;
	}

	struct wl_list *cur = (server->focused != NULL) ? &server->focused->strip_link : &server->strip;
	for (int guard = 0; guard < count_views(server) + 1; guard++) {
		struct wl_list *link = (dir >= 0) ? cur->next : cur->prev;
		if (link == &server->strip) {
			link = (dir >= 0) ? server->strip.next : server->strip.prev;
		}
		if (link == &server->strip) {
			return;
		}
		struct ox_view *candidate = wl_container_of(link, candidate, strip_link);
		cur = link;
		if (candidate == server->focused) {
			continue;
		}
		if (view_visible(candidate)) {
			seat_set_focus(server->seat, candidate);
			return;
		}
	}
}

/* ── Window states ─────────────────────────────────────────────────────── */

void
sitoa_toggle_floating(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_is_managed(view)) {
		return;
	}

	if (view->floating) {
		view->floating = false;
	} else {
		if (view->fullscreen) {
			view_set_fullscreen(view, false);
		}
		int w = view->conf_w > 0 ? view->conf_w : server->usable_box.width;
		int h = view->conf_h > 0 ? view->conf_h : server->usable_box.height;
		struct wlr_box usable, full;
		sitoa_geometry(server, &usable, &full);
		int x = usable.x + (usable.width - w) / 2;
		int y = usable.y + (usable.height - h) / 2;
		view->floating = true;
		view->float_box = (struct wlr_box){.x = x, .y = y, .width = w, .height = h};
	}
	sitoa_arrange(server);
}

void
sitoa_toggle_fullscreen(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	view_set_fullscreen(view, !view->fullscreen);
}

void
sitoa_maximize(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	view->floating = false; /* back into its strip frame */
	sitoa_arrange(server);
}

/* ── Combining frames ──────────────────────────────────────────────────── */

/* Dock |view| into the frame |frame_id|: its windows end up tiled next to
 * the view.  Floating/fullscreen views are dropped back to tiled first. */
static bool
merge_into_frame(struct ox_server *server, struct ox_view *view, uint32_t frame_id)
{
	if (view == NULL || !view_visible(view) || frame_id == 0) {
		return false;
	}
	if (view->frame_id == frame_id) {
		return false; /* already in that frame */
	}

	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	view->floating = false;
	view->frame_id = frame_id;

	/* Keep the members of a frame contiguous on the strip: park the
	 * moved view after the last window of its new frame. */
	struct ox_view *last = frame_last(server, frame_id, view);
	if (last != NULL) {
		wl_list_remove(&view->strip_link);
		wl_list_insert(&last->strip_link, &view->strip_link);
	}

	sitoa_strip_renumber(server);
	seat_set_focus(server->seat, view);
	sitoa_arrange(server);
	return true;
}

bool
sitoa_merge(struct ox_server *server, int dir)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_visible(view)) {
		return false;
	}

	int idx = frame_index(server, view);
	if (idx < 0) {
		return false;
	}
	struct ox_view *neighbour = frame_at(server, idx + dir);
	if (neighbour == NULL || neighbour->frame_id == view->frame_id) {
		return false; /* no frame in that direction */
	}

	if (!merge_into_frame(server, view, neighbour->frame_id)) {
		return false;
	}
	wlr_log(WLR_INFO, "sitoa: window %u merged into the frame on the %s",
		view->id, dir < 0 ? "left" : "right");
	return true;
}

bool
sitoa_move_to_slot(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_visible(view)) {
		return false;
	}

	/* Super+Alt+<combo> targets the window bound to Super+<combo>. */
	uint32_t mods = (modifiers & MOD_MASK) & ~(uint32_t) WLR_MODIFIER_ALT;
	if ((mods & WLR_MODIFIER_LOGO) == 0) {
		return false;
	}

	struct ox_view *target = slot_owner(server, mods, keycode);
	if (target == NULL) {
		return false;
	}
	if (target == view || target->floating || target->fullscreen) {
		return true; /* nothing sensible to merge into */
	}
	if (target->frame_id == view->frame_id) {
		return true; /* already sharing that frame */
	}
	if (!merge_into_frame(server, view, target->frame_id)) {
		return true;
	}

	char label[64];
	sitoa_slot_label(target, label, sizeof(label));
	wlr_log(WLR_INFO, "sitoa: window %u moved into the %s frame", view->id, label);
	return true;
}

bool
sitoa_unmerge(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_visible(view) || view->floating || view->fullscreen) {
		return false;
	}

	uint32_t old_id = view->frame_id;
	int members = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == old_id) {
			members++;
		}
	}
	if (members <= 1) {
		return false; /* already alone in its frame */
	}

	view->frame_id = ++server->next_frame_id;

	/* The new frame takes the place right after the old one. */
	struct ox_view *last = frame_last(server, old_id, view);
	wl_list_remove(&view->strip_link);
	if (last != NULL) {
		wl_list_insert(&last->strip_link, &view->strip_link);
	} else {
		wl_list_insert(server->strip.prev, &view->strip_link);
	}

	sitoa_strip_renumber(server);
	seat_set_focus(server->seat, view);
	sitoa_arrange(server);
	wlr_log(WLR_INFO, "sitoa: window %u split out of its frame", view->id);
	return true;
}

int
sitoa_frame_number(struct ox_view *view)
{
	if (view == NULL || view->server == NULL) {
		return -1;
	}
	return frame_index(view->server, view);
}

int
sitoa_frame_size(struct ox_view *view)
{
	if (view == NULL || view->server == NULL) {
		return 0;
	}
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &view->server->strip, strip_link) {
		if (v->frame_id == view->frame_id) {
			n++;
		}
	}
	return n;
}

void
sitoa_close_current(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view != NULL && view_is_managed(view)) {
		view->impl->close(view);
	}
}

/* ── Overview grid ─────────────────────────────────────────────────────── */

bool
sitoa_overview_active(struct ox_server *server)
{
	return server->overview;
}

void
sitoa_overview_toggle(struct ox_server *server)
{
	if (server->overview) {
		sitoa_overview_close(server, false);
		return;
	}
	if (count_views(server) == 0) {
		return;
	}

	server->overview = true;
	server->overview_sel = server->focused;
	if (server->overview_sel == NULL || !view_visible(server->overview_sel)) {
		server->overview_sel = first_visible(server);
	}

	/* Hover-activation: the origin thumbnail is captured on the first
	 * pointer motion after the grid opens (see process_cursor_motion), so
	 * the grid never closes the instant it appears. */
	server->overview_hover_origin = NULL;
	server->overview_hover_armed = false;

	/* Thumbnails do not get clicks forwarded to them. */
	wlr_seat_pointer_clear_focus(server->seat->seat);

	wlr_log(WLR_INFO, "overview: on");
	sitoa_arrange(server);
}

void
sitoa_overview_close(struct ox_server *server, bool focus_selected)
{
	if (!server->overview) {
		return;
	}

	struct ox_view *sel = server->overview_sel;
	server->overview = false;
	server->overview_sel = NULL;
	server->overview_hover_origin = NULL;

	if (focus_selected && sel != NULL && view_visible(sel)) {
		seat_set_focus(server->seat, sel);
	}
	sitoa_arrange(server);
	wlr_log(WLR_INFO, "overview: off");
}

void
sitoa_overview_move(struct ox_server *server, int dx, int dy)
{
	if (!server->overview) {
		return;
	}

	int n = frame_total(server);
	if (n == 0) {
		return;
	}
	int cols = (int) ceil(sqrt((double) n));
	if (cols < 1) {
		cols = 1;
	}
	if (cols > n) {
		cols = n;
	}

	int idx = frame_index(server, server->overview_sel);
	int target = 0;
	if (idx >= 0) {
		int col = idx % cols;
		int row = idx / cols;
		int ncol = col + dx;
		int nrow = row + dy;
		int maxrow = (n - 1) / cols;
		if (ncol < 0) {
			ncol = 0;
		}
		if (ncol >= cols) {
			ncol = cols - 1;
		}
		if (nrow < 0) {
			nrow = 0;
		}
		if (nrow > maxrow) {
			nrow = maxrow;
		}
		target = nrow * cols + ncol;
		if (target >= n) {
			target = n - 1;
		}
	}

	if (target == idx) {
		return;
	}

	struct ox_view *next = frame_at(server, target);
	if (next != NULL) {
		server->overview_sel = next;
		sitoa_arrange(server);
	}
}

bool
sitoa_overview_click(struct ox_server *server, double lx, double ly)
{
	if (!server->overview) {
		return false;
	}

	struct ox_view *hit = NULL;
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}
		struct wlr_box box = view->overview_box;
		if (box.width <= 0 || box.height <= 0) {
			continue;
		}
		if (lx >= box.x && lx < box.x + box.width && ly >= box.y && ly < box.y + box.height) {
			hit = view;
			break;
		}
	}

	if (hit == NULL) {
		return false;
	}

	server->overview_sel = hit;
	sitoa_overview_close(server, true);
	return true;
}

/* Lay every window out as a live thumbnail in the overview grid. */
static void
overview_layout(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	int n = frame_total(server);
	if (n == 0) {
		server->overview = false;
		server->overview_sel = NULL;
		server->overview_hover_origin = NULL;
		server->overview_hover_armed = false;
		return;
	}

	struct ox_view *sel = server->overview_sel;
	if (sel == NULL || !view_visible(sel)) {
		sel = server->focused;
	}
	if (sel == NULL || !view_visible(sel)) {
		sel = first_visible(server);
	}
	server->overview_sel = sel;

	int cols = (int) ceil(sqrt((double) n));
	if (cols < 1) {
		cols = 1;
	}
	if (cols > n) {
		cols = n;
	}
	int rows = (n + cols - 1) / cols;

	int margin = OVERVIEW_MARGIN;
	int gap = OVERVIEW_GAP;
	int cell_w = (usable.width - 2 * margin - gap * (cols - 1)) / cols;
	int cell_h = (usable.height - 2 * margin - gap * (rows - 1)) / rows;
	if (cell_w < 32 || cell_h < 32) {
		margin = 0;
		gap = 0;
		cell_w = usable.width / cols;
		cell_h = usable.height / rows;
	}
	if (cell_w < 1) {
		cell_w = 1;
	}
	if (cell_h < 1) {
		cell_h = 1;
	}

	int grid_w = cols * cell_w + gap * (cols - 1);
	int grid_h = rows * cell_h + gap * (rows - 1);
	int grid_x = usable.x + (usable.width - grid_w) / 2;
	int grid_y = usable.y + (usable.height - grid_h) / 2;

	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}

		int fi = frame_index(server, view);
		if (fi < 0) {
			continue;
		}
		int col = fi % cols;
		int row = fi / cols;
		int cell_x = grid_x + col * (cell_w + gap);
		int cell_y = grid_y + row * (cell_h + gap);

		/* Windows sharing a frame share its thumbnail cell, split into
		 * equal columns like on the strip itself. */
		int members = frame_visible_count(server, view->frame_id);
		int member = frame_visible_pos(server, view);
		if (members < 1) {
			members = 1;
		}
		int sub_x = cell_x + cell_w * member / members;
		int sub_w = cell_x + cell_w * (member + 1) / members - sub_x;

		int vw = view->conf_w > 0 ? view->conf_w : sub_w;
		int vh = view->conf_h > 0 ? view->conf_h : cell_h;
		double scale = fmin((double) sub_w / vw, (double) cell_h / vh);
		if (scale > 1.0) {
			scale = 1.0;
		}
		if (view != sel) {
			scale *= OVERVIEW_OTHER_SCALE;
		}
		if (scale < 0.01) {
			scale = 0.01;
		}

		int dw = (int) lround(vw * scale);
		int dh = (int) lround(vh * scale);
		int x = sub_x + (sub_w - dw) / 2;
		int y = cell_y + (cell_h - dh) / 2;

		reparent(view, server->window_tree);
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
		wlr_scene_node_set_position(&view->scene_tree->node, x, y);
		apply_node_scale(&view->scene_tree->node, scale, 1.0);

		view->overview_box = (struct wlr_box){.x = x, .y = y, .width = dw, .height = dh};
		view->overview_scale = scale;
	}

	/* Raise oldest first; the selected window ends up on top. */
	wl_list_for_each_reverse (view, &server->strip, strip_link) {
		if (view_visible(view)) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}
	if (sel != NULL && sel->scene_tree != NULL) {
		wlr_scene_node_raise_to_top(&sel->scene_tree->node);
	}

	wlr_log(WLR_DEBUG, "overview: %d frames, %d cols, cell %dx%d", n, cols, cell_w, cell_h);
}

/* ── Interactive float and surface commits ─────────────────────────────── */

void
sitoa_float_begin(struct ox_view *view, struct wlr_box box)
{
	if (view == NULL || view->scene_tree == NULL || box.width <= 0 || box.height <= 0) {
		return;
	}

	view->floating = true;
	view->float_box = box;
	view_set_core(view, box.x, box.y, box.width, box.height, false);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
	apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
}

void
sitoa_float_update(struct ox_view *view, struct wlr_box box)
{
	sitoa_float_begin(view, box);
}

void
sitoa_float_end(struct ox_view *view)
{
	if (view == NULL) {
		return;
	}
	sitoa_arrange(view->server);
}

void
sitoa_view_commit(struct ox_view *view)
{
	if (view == NULL || view->scene_tree == NULL || !view->on_stage) {
		return;
	}

	struct ox_server *server = view->server;
	if (server->overview && view->overview_box.width > 0 && view->overview_box.height > 0) {
		wlr_scene_node_set_position(&view->scene_tree->node, view->overview_box.x,
					    view->overview_box.y);
		apply_node_scale(&view->scene_tree->node, view->overview_scale, 1.0);
	}
}
