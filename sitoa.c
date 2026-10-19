/*
 * Oxide: Sitoa window model ("to bind" in Finnish).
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
#include <wayland-server-core.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "seat.h"
#include "server.h"
#include "sitoa.h"
#include "view.h"

#define OVERVIEW_MARGIN 24      /* space around the thumbnail grid */
#define OVERVIEW_GAP 16         /* space between thumbnails */
#define OVERVIEW_OTHER_SCALE 0.90 /* unselected thumbnails are slightly smaller */

/* The physical letter keys that can hold a window (Super+Alt+<letter>).
 * Keycodes, not keysyms: the binding is the same key in us and ru. */
static const uint32_t slot_keys[SITOA_SLOTS] = {
	KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J,
	KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T,
	KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
};

static bool
slot_from_keycode(uint32_t keycode, int *slot)
{
	for (int i = 0; i < SITOA_SLOTS; i++) {
		if (slot_keys[i] == keycode) {
			*slot = i;
			return true;
		}
	}
	return false;
}

char
sitoa_slot_letter(int slot)
{
	return (slot >= 0 && slot < SITOA_SLOTS) ? (char) ('a' + slot) : '\0';
}

/* The layer code keeps the usable area up to date; fall back to the full
 * output layout before any surface or output exists. */
static void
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
 * popups) to |scale| and apply the view opacity.  A scale of 1 restores the
 * natural size. */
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

static bool
view_visible(struct ox_view *view)
{
	return view->on_stage && view->scene_tree != NULL && view_is_managed(view);
}

static int
count_views(struct ox_server *server)
{
	int count = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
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
	wl_list_for_each (view, &server->views, link) {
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

static void
reparent(struct ox_view *view, struct wlr_scene_tree *parent)
{
	if (view->scene_tree->node.parent != parent) {
		wlr_scene_node_reparent(&view->scene_tree->node, parent);
	}
}

void
sitoa_init(struct ox_server *server)
{
	server->focused = NULL;
	server->overview = false;
	server->overview_sel = NULL;
	server->axis_accum = 0.0;

	/* Layer-shell trees are created in stacking order around the window
	 * tree: background and bottom below windows, top above them, then the
	 * tree used by a focused fullscreen window (which must cover panels),
	 * and overlay above everything. */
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
	(void) server;
}

void
sitoa_view_mapped(struct ox_view *view)
{
	view->on_stage = true;
	if (view->scene_tree != NULL) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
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
	}
	if (box.width <= 0 || box.height <= 0) {
		return;
	}

	view_set_core(view, box.x, box.y, box.width, box.height, maximized);
	if (view->scene_tree != NULL) {
		wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
		apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
	}
}

/* Lay every window out as a live thumbnail in the overview grid. */
static void
overview_layout(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	int n = count_views(server);
	if (n == 0) {
		server->overview = false;
		server->overview_sel = NULL;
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

	int i = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_visible(view)) {
			continue;
		}

		int col = i % cols;
		int row = i / cols;
		int cell_x = grid_x + col * (cell_w + gap);
		int cell_y = grid_y + row * (cell_h + gap);

		int vw = view->conf_w > 0 ? view->conf_w : cell_w;
		int vh = view->conf_h > 0 ? view->conf_h : cell_h;
		double scale = fmin((double) cell_w / vw, (double) cell_h / vh);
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
		int x = cell_x + (cell_w - dw) / 2;
		int y = cell_y + (cell_h - dh) / 2;

		/* Even a focused fullscreen window lives in the normal tree
		 * while the grid is open, so the panel stays visible. */
		reparent(view, server->window_tree);
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
		wlr_scene_node_set_position(&view->scene_tree->node, x, y);
		apply_node_scale(&view->scene_tree->node, scale, 1.0);

		view->overview_box = (struct wlr_box){.x = x, .y = y, .width = dw, .height = dh};
		view->overview_scale = scale;
		i++;
	}

	/* Raise oldest first; the focused window ends up below the selection. */
	wl_list_for_each_reverse (view, &server->views, link) {
		if (view_visible(view)) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}
	if (sel != NULL && sel->scene_tree != NULL) {
		wlr_scene_node_raise_to_top(&sel->scene_tree->node);
	}

	wlr_log(WLR_DEBUG, "overview: %d windows, %d cols, cell %dx%d", n, cols, cell_w, cell_h);
}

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

	int count = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_visible(view)) {
			continue;
		}
		count++;

		struct wlr_box box = usable;
		bool maximized = true;
		if (view->fullscreen) {
			box = full;
			maximized = false;
		} else if (view->floating) {
			box = view->float_box;
			maximized = false;
		}
		if (box.width <= 0 || box.height <= 0) {
			continue;
		}

		view_set_core(view, box.x, box.y, box.width, box.height, maximized);

		/* Only the focused fullscreen window is raised above panels.
		 * An unfocused one stays in the normal tree, below the focused
		 * window, so switching away reveals it instead of leaving the
		 * fullscreen window on top of everything. */
		struct wlr_scene_tree *parent =
			(view->fullscreen && view == server->focused) ? server->fullscreen_tree : server->window_tree;
		reparent(view, parent);
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
		wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
		apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
	}

	/* The focused window is at the head of the list: raising in reverse
	 * order leaves it on top. */
	wl_list_for_each_reverse (view, &server->views, link) {
		if (view_visible(view)) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}

	wlr_log(WLR_DEBUG, "sitoa: %d windows, usable %dx%d at %d,%d", count, usable.width, usable.height,
		usable.x, usable.y);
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

	int count = count_views(server);
	if (count == 0) {
		return;
	}

	struct wl_list *cur = (server->focused != NULL) ? &server->focused->link : &server->views;
	for (int guard = 0; guard < count + 1; guard++) {
		struct wl_list *link = (dir >= 0) ? cur->next : cur->prev;
		if (link == &server->views) {
			link = (dir >= 0) ? server->views.next : server->views.prev;
		}
		if (link == &server->views) {
			return;
		}
		struct ox_view *candidate = wl_container_of(link, candidate, link);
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
	view->floating = false;
	sitoa_arrange(server);
}

void
sitoa_close_current(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view != NULL && view_is_managed(view)) {
		view->impl->close(view);
	}
}

bool
sitoa_slot_key(struct ox_server *server, uint32_t keycode)
{
	int slot;
	if (!slot_from_keycode(keycode, &slot)) {
		return false;
	}

	struct ox_view *cur = current_view(server);
	if (cur == NULL || !view_is_managed(cur)) {
		return true;
	}

	struct ox_view *owner = NULL;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (view_visible(view) && view->slot == slot) {
			owner = view;
			break;
		}
	}

	if (owner == NULL) {
		cur->slot = slot;
		wlr_log(WLR_INFO, "sitoa: window %u bound to slot %c", cur->id, sitoa_slot_letter(slot));
	} else if (owner == cur) {
		cur->slot = -1;
		wlr_log(WLR_INFO, "sitoa: slot %c cleared", sitoa_slot_letter(slot));
	} else {
		if (server->overview) {
			server->overview = false;
			server->overview_sel = NULL;
		}
		seat_set_focus(server->seat, owner);
		sitoa_arrange(server);
	}
	ipc_broadcast(server);
	return true;
}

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

	int n = count_views(server);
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

	int idx = 0;
	bool found = false;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_visible(view)) {
			continue;
		}
		if (view == server->overview_sel) {
			found = true;
			break;
		}
		idx++;
	}

	int target = 0;
	if (found) {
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

	struct ox_view *next = NULL;
	int i = 0;
	wl_list_for_each (view, &server->views, link) {
		if (!view_visible(view)) {
			continue;
		}
		if (i == target) {
			next = view;
			break;
		}
		i++;
	}

	if (next != NULL && next != server->overview_sel) {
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
	wl_list_for_each (view, &server->views, link) {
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
