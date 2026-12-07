/*
 * Oxide: a small master-stack tiler on top of Cage/wlroots.
 *
 * See tile.h for the model.  The code below owns the window scene tree,
 * the workspace state and the master/stack geometry.  Floating windows are
 * the deliberate exception: they keep a box of their own and may overlap.
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <ctype.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "suspend.h"
#include "tile.h"
#include "view.h"
#include "xdg_shell.h"

/* Rocksy geometry: sharp 2 px borders, a 10 px gap (6 px visually between
 * two bordered windows).  Override with OXIDE_BORDER and OXIDE_GAP. */
static int tile_gap = 10;
static int tile_border = 2;
static float color_focus[4] = {0.533f, 0.753f, 0.816f, 1.0f};  /* #88C0D0 */
static float color_normal[4] = {0.298f, 0.337f, 0.416f, 1.0f}; /* #4C566A */

static void
parse_color(const char *value, const char *fallback, float out[4])
{
	const char *s = (value != NULL && value[0] != '\0') ? value : fallback;
	if (*s == '#') {
		s++;
	}
	char *end = NULL;
	unsigned long rgb = strtoul(s, &end, 16);
	if (end == s) {
		rgb = strtoul(fallback + (fallback[0] == '#'), NULL, 16);
	}
	out[0] = (float) ((rgb >> 16) & 0xff) / 255.0f;
	out[1] = (float) ((rgb >> 8) & 0xff) / 255.0f;
	out[2] = (float) (rgb & 0xff) / 255.0f;
	out[3] = 1.0f;
}

static int
env_int(const char *name, int fallback)
{
	const char *value = getenv(name);
	if (value == NULL || value[0] == '\0') {
		return fallback;
	}
	char *end = NULL;
	long n = strtol(value, &end, 10);
	if (end == value || n < 0 || n > 200) {
		return fallback;
	}
	return (int) n;
}

bool
view_visible(struct ox_view *view)
{
	return view->on_stage && view->scene_tree != NULL && view_is_managed(view);
}

void
tile_geometry(struct ox_server *server, struct wlr_box *usable, struct wlr_box *full)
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

/* ── Scene helpers ─────────────────────────────────────────────────────── */

static void
view_set_border(struct ox_view *view, int width, int height, bool focused, bool visible)
{
	if (view->border == NULL) {
		return;
	}
	wlr_scene_node_set_enabled(&view->border->node, visible);
	if (!visible) {
		return;
	}
	wlr_scene_rect_set_size(view->border, width + 2 * tile_border, height + 2 * tile_border);
	wlr_scene_node_set_position(&view->border->node, -tile_border, -tile_border);
	wlr_scene_rect_set_color(view->border, focused ? color_focus : color_normal);
}

static void
view_reparent(struct ox_view *view, struct wlr_scene_tree *parent)
{
	if (view->scene_tree == NULL || parent == NULL) {
		return;
	}
	if (view->scene_tree->node.parent != parent) {
		wlr_scene_node_reparent(&view->scene_tree->node, parent);
	}
}

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec * 1000.0 + (double) ts.tv_nsec / 1000000.0;
}

/* Eased 0..1 progress of the workspace slide. */
static double
anim_eased(struct ox_server *server)
{
	if (server->anim_ms <= 0) {
		return 1.0;
	}
	double t = (now_ms() - server->anim_start_ms) / (double) server->anim_ms;
	if (t < 0.0) {
		t = 0.0;
	}
	if (t > 1.0) {
		t = 1.0;
	}
	return 1.0 - pow(1.0 - t, 3.0);
}

static int
anim_in_dx(struct ox_server *server)
{
	return (int) lround((double) server->anim_dir * server->anim_width * (1.0 - anim_eased(server)));
}

static int
anim_out_dx(struct ox_server *server)
{
	return (int) lround((double) -server->anim_dir * server->anim_width * anim_eased(server));
}

/* Offset for |workspace| during the slide: the incoming workspace starts
 * one screen away and the outgoing one leaves in the other direction. */
int
tile_anim_dx(struct ox_server *server, int workspace)
{
	if (!server->anim_active) {
		return 0;
	}
	if (workspace == server->workspace) {
		return anim_in_dx(server);
	}
	if (workspace == server->anim_old_ws) {
		return anim_out_dx(server);
	}
	return 0;
}

/* Move and resize a managed view, and draw its border.  The client is
 * reconfigured too; identical configures are suppressed in view_set_core. */
static void
apply_view(struct ox_server *server, struct ox_view *view, struct wlr_box box, bool maximized,
	   struct wlr_scene_tree *parent, bool border)
{
	if (box.width <= 0 || box.height <= 0 || view->scene_tree == NULL) {
		return;
	}

	int dx = 0;
	if (server->anim_active) {
		dx = tile_anim_dx(server, view->workspace);
	}

	view_set_core(view, box.x, box.y, box.width, box.height, maximized);
	view_reparent(view, parent);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	wlr_scene_node_set_position(&view->scene_tree->node, box.x + dx, box.y);
	view_set_border(view, box.width, box.height, view == server->focused, border);
}

static void
hide_view(struct ox_view *view)
{
	if (view->scene_tree != NULL) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, false);
	}
}

/* Stop the slide, snapping the incoming workspace to its boxes and
 * hiding the outgoing one. */
static void
anim_finish(struct ox_server *server)
{
	if (!server->anim_active) {
		return;
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (view->scene_tree == NULL) {
			continue;
		}
		if (view->workspace == server->workspace) {
			wlr_scene_node_set_position(&view->scene_tree->node, view->lx, view->ly);
			wlr_scene_node_set_enabled(&view->scene_tree->node, true);
		} else if (view->workspace == server->anim_old_ws) {
			hide_view(view);
		}
	}

	server->anim_active = false;
	server->anim_old_ws = -1;
	if (server->anim_timer != NULL) {
		wl_event_source_timer_update(server->anim_timer, 0);
	}
	suspend_set_animating(server, false);
}

static int
anim_timer_cb(void *data)
{
	struct ox_server *server = data;
	if (!server->anim_active) {
		return 0;
	}

	bool done = now_ms() - server->anim_start_ms >= (double) server->anim_ms;
	int in_dx = done ? 0 : anim_in_dx(server);
	int out_dx = anim_out_dx(server);

	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_is_managed(view) || !view->on_stage || view->scene_tree == NULL) {
			continue;
		}
		if (view->workspace == server->workspace) {
			wlr_scene_node_set_position(&view->scene_tree->node, view->lx + in_dx, view->ly);
		} else if (view->workspace == server->anim_old_ws) {
			wlr_scene_node_set_enabled(&view->scene_tree->node, true);
			wlr_scene_node_set_position(&view->scene_tree->node, view->lx + out_dx, view->ly);
		}
	}

	suspend_update(server);

	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		wlr_output_schedule_frame(output->wlr_output);
	}

	if (done) {
		anim_finish(server);
	} else if (server->anim_timer != NULL) {
		wl_event_source_timer_update(server->anim_timer, 8);
	}
	return 0;
}

/* Prepare a slide from |old_ws| to |new_ws|.  Called before the workspace
 * changes, so tile_arrange() can keep the outgoing views enabled. */
static void
anim_begin(struct ox_server *server, int old_ws, int new_ws)
{
	if (server->anim_ms <= 0 || server->anim_timer == NULL) {
		return;
	}
	if (server->anim_active) {
		anim_finish(server);
	}

	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	server->anim_active = true;
	server->anim_old_ws = old_ws;
	server->anim_dir = new_ws > old_ws ? 1 : -1;
	server->anim_width = usable.width > 0 ? usable.width : 1280;
	server->anim_start_ms = now_ms();
	wl_event_source_timer_update(server->anim_timer, 8);
}

static void
clamp_box(struct wlr_box *box, const struct wlr_box *usable)
{
	if (box->width > usable->width) {
		box->width = usable->width;
	}
	if (box->height > usable->height) {
		box->height = usable->height;
	}
	if (box->x < usable->x) {
		box->x = usable->x;
	}
	if (box->y < usable->y) {
		box->y = usable->y;
	}
	if (box->x + box->width > usable->x + usable->width) {
		box->x = usable->x + usable->width - box->width;
	}
	if (box->y + box->height > usable->y + usable->height) {
		box->y = usable->y + usable->height - box->height;
	}
}

static void
center_box(struct wlr_box *box, const struct wlr_box *area, int width, int height)
{
	int x = area->x + (area->width - width) / 2;
	int y = area->y + (area->height - height) / 2;
	*box = (struct wlr_box){.x = x, .y = y, .width = width, .height = height};
}

/* ── Master-stack geometry ─────────────────────────────────────────────── */

static bool
slot_box(struct ox_server *server, int index, int count, const struct wlr_box *usable,
	 struct wlr_box *out)
{
	if (index < 0 || count <= 0 || index >= count) {
		return false;
	}

	const int inset = tile_gap + tile_border;
	const int x0 = usable->x + inset;
	const int y0 = usable->y + inset;
	const int width = usable->width - 2 * inset;
	const int height = usable->height - 2 * inset;
	if (width <= 0 || height <= 0) {
		return false;
	}

	if (count == 1) {
		*out = (struct wlr_box){.x = x0, .y = y0, .width = width, .height = height};
		return true;
	}

	int master_w = (int) lround((double) (width - tile_gap) * server->master_ratio);
	int min_w = 160;
	if (master_w < min_w) {
		master_w = min_w;
	}
	if (master_w > width - tile_gap - min_w) {
		master_w = width - tile_gap - min_w;
	}
	if (master_w < 1) {
		master_w = width / 2;
	}

	if (index == 0) {
		*out = (struct wlr_box){.x = x0, .y = y0, .width = master_w, .height = height};
		return true;
	}

	const int stack_x = x0 + master_w + tile_gap;
	const int stack_w = width - master_w - tile_gap;
	const int slots = count - 1;
	const int slot_h = (height - tile_gap * (slots - 1)) / slots;
	int y = y0 + (index - 1) * (slot_h + tile_gap);
	int h = (index == count - 1) ? (y0 + height - y) : slot_h;
	*out = (struct wlr_box){.x = stack_x, .y = y, .width = stack_w, .height = h};
	return true;
}

/* Number of tiled (non-floating) windows on a workspace, including a
 * fullscreen one so its slot survives the fullscreen round-trip. */
static int
workspace_tiles(struct ox_server *server, int workspace)
{
	int n = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->tiles, tile_link) {
		if (view->workspace == workspace && view->on_stage && view_is_managed(view)) {
			n++;
		}
	}
	return n;
}

static bool
workspace_has_fullscreen(struct ox_server *server, int workspace)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->tiles, tile_link) {
		if (view->workspace == workspace && view->on_stage && view->fullscreen) {
			return true;
		}
	}
	return false;
}

static bool
view_slot_box(struct ox_server *server, struct ox_view *view, const struct wlr_box *usable,
	      struct wlr_box *out)
{
	int n = workspace_tiles(server, view->workspace);
	int index = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->tiles, tile_link) {
		if (v->workspace != view->workspace || !v->on_stage) {
			continue;
		}
		if (v == view) {
			return slot_box(server, index, n, usable, out);
		}
		index++;
	}
	return false;
}

/* ── Workspace focus helpers ───────────────────────────────────────────── */

static struct ox_view *
first_view_on(struct ox_server *server, int workspace)
{
	struct ox_view *view;

	wl_list_for_each (view, &server->tiles, tile_link) {
		if (view->workspace == workspace && view->on_stage && view_is_managed(view)) {
			return view;
		}
	}
	wl_list_for_each (view, &server->views, link) {
		if (view->workspace == workspace && view->on_stage && view_is_managed(view)) {
			return view;
		}
	}
	return NULL;
}

static void
focus_on(struct ox_server *server, int workspace)
{
	struct ox_view *target = server->ws_focus[workspace];
	if (target == NULL || !target->on_stage || target->workspace != workspace) {
		target = first_view_on(server, workspace);
	}
	if (target != NULL) {
		seat_set_focus(server->seat, target);
		return;
	}

	struct ox_view *prev = seat_get_focus(server->seat);
	if (prev != NULL) {
		view_activate(prev, false);
	}
	server->focused = NULL;
	server->ws_focus[workspace] = NULL;
	wlr_seat_keyboard_clear_focus(server->seat->seat);
	wlr_seat_pointer_clear_focus(server->seat->seat);
	tile_arrange(server);
}

/* ── Layout ────────────────────────────────────────────────────────────── */

void
tile_arrange(struct ox_server *server)
{
	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	server->usable_box = usable;

	const int ws = server->workspace;
	const int n = workspace_tiles(server, ws);

	/* Hide what belongs to another workspace and place the floating /
	 * fullscreen windows of this one. */
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_is_managed(view) || !view->on_stage) {
			continue;
		}
		if (view->workspace != ws) {
			/* Keep the outgoing workspace on screen while it
			 * slides away; everything else may be hidden now. */
			if (server->anim_active && view->workspace == server->anim_old_ws &&
			    view->scene_tree != NULL) {
				wlr_scene_node_set_enabled(&view->scene_tree->node, true);
			} else {
				hide_view(view);
			}
			continue;
		}
		if (view->fullscreen) {
			apply_view(server, view, full, false, server->fullscreen_tree, false);
		} else if (view->floating) {
			clamp_box(&view->float_box, &usable);
			apply_view(server, view, view->float_box, false, server->float_tree, true);
		}
	}

	/* Tiled windows: master on the left, one stack column on the right. */
	int index = 0;
	wl_list_for_each (view, &server->tiles, tile_link) {
		if (view->workspace != ws || !view->on_stage) {
			continue;
		}
		struct wlr_box box;
		if (view->fullscreen) {
			apply_view(server, view, full, false, server->fullscreen_tree, false);
			index++;
			continue;
		}
		if (slot_box(server, index, n, &usable, &box)) {
			apply_view(server, view, box, true, server->window_tree, true);
		}
		index++;
	}

	/* Floats above tiles, the focused one on top of its peers. */
	wl_list_for_each (view, &server->views, link) {
		if (view->workspace != ws || !view->on_stage || !view->floating || view->fullscreen) {
			continue;
		}
		wlr_scene_node_raise_to_top(&view->scene_tree->node);
	}
	wl_list_for_each (view, &server->views, link) {
		if (view->workspace == ws && view->on_stage && view->fullscreen) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}
	if (server->focused != NULL && server->focused->workspace == ws &&
	    server->focused->on_stage && server->focused->scene_tree != NULL) {
		wlr_scene_node_raise_to_top(&server->focused->scene_tree->node);
	}

	suspend_update(server);

	wlr_log(WLR_DEBUG, "tile: workspace %d, %d tile(s), usable %dx%d at %d,%d",
		ws + 1, n, usable.width, usable.height, usable.x, usable.y);
	ipc_broadcast(server);
}

/* ── Mapping ───────────────────────────────────────────────────────────── */

static struct ox_view *
transient_parent(struct ox_server *server, struct ox_view *view)
{
	struct ox_view *parent;
	wl_list_for_each (parent, &server->views, link) {
		if (parent == view || !parent->on_stage) {
			continue;
		}
		if (view_is_transient_for(view, parent)) {
			return parent;
		}
	}
	return NULL;
}

static const char *const FLOAT_APPS[] = {
	"thunar", "pcmanfm", "dolphin", "nautilus", "nemo", "caja",
	"zenity", "yad", "kdialog", "qpdfview", "evince", "xdg-desktop-portal-gtk",
};

static bool
should_float_app(const char *app_id)
{
	if (app_id == NULL) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(FLOAT_APPS) / sizeof(FLOAT_APPS[0]); i++) {
		if (strcasecmp(app_id, FLOAT_APPS[i]) == 0) {
			return true;
		}
	}
	return false;
}

/* The tile link is NULL after the first removal; wl_list_remove would
 * dereference NULL on a second call, so guard it. */
static void
tile_unlink(struct ox_view *view)
{
	if (view->tile_link.prev != NULL) {
		wl_list_remove(&view->tile_link);
	}
}

static void
insert_tile(struct ox_view *view)
{
	tile_unlink(view);
	wl_list_insert(view->server->tiles.prev, &view->tile_link);
}

static void
place_float_over(struct ox_view *view, struct ox_view *parent)
{
	struct ox_server *server = view->server;
	struct wlr_box usable, full, area;
	tile_geometry(server, &usable, &full);

	int w = 0, h = 0;
	if (view->impl->get_geometry != NULL) {
		view->impl->get_geometry(view, &w, &h);
	}
	bool adopt = (w <= 0 || h <= 0);
	if (w <= 0 || w > usable.width * 9 / 10) {
		w = usable.width / 2;
	}
	if (h <= 0 || h > usable.height * 9 / 10) {
		h = usable.height / 2;
	}

	if (parent != NULL) {
		if (parent->floating) {
			area = parent->float_box;
		} else if (!view_slot_box(server, parent, &usable, &area)) {
			area = usable;
		}
	} else {
		area = usable;
	}
	center_box(&view->float_box, &area, w, h);
	clamp_box(&view->float_box, &usable);

	view->floating = true;
	view->float_adopt = adopt;
	tile_unlink(view);
	apply_view(server, view, view->float_box, false, server->float_tree, true);
}

void
tile_view_mapped(struct ox_view *view)
{
	struct ox_server *server = view->server;

	view->on_stage = true;
	view->workspace = server->workspace;
	if (view->scene_tree != NULL) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	}

	if (tile_restore_consume(view)) {
		if (view->floating) {
			tile_float_begin(view, view->float_box);
		} else {
			insert_tile(view);
		}
		tile_arrange(server);
		return;
	}

	struct ox_view *parent = transient_parent(server, view);
	if (parent == NULL) {
		char *app_id = view_get_app_id(view);
		if (should_float_app(app_id)) {
			parent = server->focused;
		}
		free(app_id);
	}
	if (parent != NULL) {
		view->workspace = parent->workspace;
		place_float_over(view, parent);
		return;
	}

	view->floating = false;
	insert_tile(view);
	tile_arrange(server);
}

void
tile_place_view(struct ox_view *view)
{
	tile_arrange(view->server);
}

void
tile_view_unmapped(struct ox_view *view)
{
	view->on_stage = false;
	tile_unlink(view);
	for (int i = 0; i < OX_WORKSPACES; i++) {
		if (view->server->ws_focus[i] == view) {
			view->server->ws_focus[i] = NULL;
		}
	}
}

/* ── Floating ──────────────────────────────────────────────────────────── */

void
tile_float_begin(struct ox_view *view, struct wlr_box box)
{
	if (view == NULL || view->scene_tree == NULL || box.width <= 0 || box.height <= 0) {
		return;
	}

	struct wlr_box usable, full;
	tile_geometry(view->server, &usable, &full);
	clamp_box(&box, &usable);

	view->floating = true;
	view->float_box = box;
	tile_unlink(view);
	view_set_core(view, box.x, box.y, box.width, box.height, false);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	view_reparent(view, view->server->float_tree);
	wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
	view_set_border(view, box.width, box.height, view == view->server->focused, true);
}

void
tile_float_update(struct ox_view *view, struct wlr_box box)
{
	tile_float_begin(view, box);
}

void
tile_float_end(struct ox_view *view)
{
	if (view != NULL) {
		tile_arrange(view->server);
	}
}

/* ── Focus and workspace navigation ────────────────────────────────────── */

void
tile_focus(struct ox_server *server, struct ox_view *view)
{
	if (view == NULL) {
		return;
	}

	if (view->workspace != server->workspace) {
		server->workspace = view->workspace;
	}
	server->ws_focus[view->workspace] = view;

	if (server->views.next != &view->link) {
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
	}
	server->focused = view;
	tile_arrange(server);
}

void
tile_cycle(struct ox_server *server, int dir)
{
	const int ws = server->workspace;
	int n = workspace_tiles(server, ws);
	if (n == 0) {
		return;
	}

	struct ox_view *current = server->focused;
	if (current == NULL || current->workspace != ws || current->floating) {
		struct ox_view *first = first_view_on(server, ws);
		if (first != NULL) {
			seat_set_focus(server->seat, first);
		}
		return;
	}

	for (int guard = 0; guard < n + 1; guard++) {
		struct wl_list *link = (dir >= 0) ? current->tile_link.next : current->tile_link.prev;
		if (link == &server->tiles) {
			link = (dir >= 0) ? server->tiles.next : server->tiles.prev;
		}
		if (link == &server->tiles) {
			return;
		}
		struct ox_view *candidate = wl_container_of(link, candidate, tile_link);
		current = candidate;
		if (candidate == server->focused || candidate->workspace != ws || !candidate->on_stage) {
			continue;
		}
		seat_set_focus(server->seat, candidate);
		return;
	}
}

void
tile_swap(struct ox_server *server, int dir)
{
	struct ox_view *view = server->focused;
	if (view == NULL || view->floating || view->workspace != server->workspace) {
		return;
	}

	struct wl_list *link = (dir >= 0) ? view->tile_link.next : view->tile_link.prev;
	while (link != &server->tiles) {
		struct ox_view *candidate = wl_container_of(link, candidate, tile_link);
		if (candidate->workspace == view->workspace) {
			if (dir >= 0) {
				/* Move view after its neighbour. */
				tile_unlink(view);
				wl_list_insert(&candidate->tile_link, &view->tile_link);
			} else {
				/* Move view before its neighbour. */
				tile_unlink(view);
				wl_list_insert(candidate->tile_link.prev, &view->tile_link);
			}
			tile_arrange(server);
			return;
		}
		link = (dir >= 0) ? link->next : link->prev;
	}
}

void
tile_zoom_master(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view == NULL || view->floating || view->workspace != server->workspace) {
		return;
	}

	struct ox_view *head = NULL;
	struct ox_view *v;
	wl_list_for_each (v, &server->tiles, tile_link) {
		if (v->workspace == view->workspace && v->on_stage) {
			head = v;
			break;
		}
	}
	if (head == NULL || head == view) {
		return;
	}
	tile_unlink(view);
	wl_list_insert(head->tile_link.prev, &view->tile_link);
	tile_arrange(server);
}

void
tile_resize_master(struct ox_server *server, double delta)
{
	server->master_ratio += delta;
	if (server->master_ratio < 0.15) {
		server->master_ratio = 0.15;
	}
	if (server->master_ratio > 0.85) {
		server->master_ratio = 0.85;
	}
	tile_arrange(server);
}

void
tile_set_workspace(struct ox_server *server, int workspace)
{
	if (workspace < 0 || workspace >= OX_WORKSPACES || workspace == server->workspace) {
		return;
	}
	anim_begin(server, server->workspace, workspace);
	server->workspace = workspace;
	if (server->anim_active) {
		suspend_set_animating(server, true);
	}
	focus_on(server, workspace);
	tile_arrange(server);
}

void
tile_move_to_workspace(struct ox_server *server, int workspace)
{
	struct ox_view *view = server->focused;
	if (view == NULL || workspace < 0 || workspace >= OX_WORKSPACES ||
	    workspace == view->workspace) {
		return;
	}

	const int old = view->workspace;
	view->workspace = workspace;
	if (!view->floating) {
		tile_unlink(view);
		wl_list_insert(server->tiles.prev, &view->tile_link);
	}
	if (server->ws_focus[old] == view) {
		server->ws_focus[old] = NULL;
	}
	server->ws_focus[workspace] = view;
	server->focused = NULL;
	focus_on(server, old);
	tile_arrange(server);
}

/* ── Window states ─────────────────────────────────────────────────────── */

void
tile_toggle_floating(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view == NULL || !view_is_managed(view) || view->workspace != server->workspace) {
		return;
	}

	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}

	if (view->floating) {
		view->floating = false;
		view->float_adopt = false;
		insert_tile(view);
	} else {
		struct wlr_box usable, full, box;
		tile_geometry(server, &usable, &full);
		if (view->float_box.width > 0 && view->float_box.height > 0) {
			/* Reuse the last floating box. */
			box = view->float_box;
		} else {
			/* First float: 60% of the area, centred on the slot the
			 * window occupied, so it does not cover everything. */
			int w = usable.width * 3 / 5;
			int h = usable.height * 3 / 5;
			int cx = view->lx + (view->conf_w > 0 ? view->conf_w / 2 : usable.width / 2);
			int cy = view->ly + (view->conf_h > 0 ? view->conf_h / 2 : usable.height / 2);
			box = (struct wlr_box){.x = cx - w / 2, .y = cy - h / 2, .width = w, .height = h};
		}
		clamp_box(&box, &usable);
		view->floating = true;
		view->float_box = box;
		tile_unlink(view);
	}
	tile_arrange(server);
}

void
tile_toggle_fullscreen(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	view_set_fullscreen(view, !view->fullscreen);
}

void
tile_tile_current(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	if (view->floating) {
		view->floating = false;
		view->float_adopt = false;
		insert_tile(view);
	}
	tile_arrange(server);
}

void
tile_close_current(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view != NULL && view_is_managed(view)) {
		view->impl->close(view);
	}
}

int
tile_workspace_number(struct ox_view *view)
{
	if (view == NULL || !view->on_stage) {
		return 0;
	}
	return view->workspace + 1;
}

int
tile_workspace_size(struct ox_view *view)
{
	if (view == NULL || view->server == NULL) {
		return 0;
	}
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &view->server->views, link) {
		if (v->on_stage && view_is_managed(v) && v->workspace == view->workspace) {
			n++;
		}
	}
	return n;
}

/* ── Master divider (mouse) ────────────────────────────────────────────── */

bool
tile_divider_hit(struct ox_server *server, double x, double y)
{
	const int ws = server->workspace;
	if (workspace_has_fullscreen(server, ws) || workspace_tiles(server, ws) < 2) {
		return false;
	}

	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	const int inset = tile_gap + tile_border;
	const int x0 = usable.x + inset;
	const int y0 = usable.y + inset;
	const int width = usable.width - 2 * inset;
	const int height = usable.height - 2 * inset;
	if (width <= 0 || height <= 0 || y < y0 || y > y0 + height) {
		return false;
	}

	int master_w = (int) lround((double) (width - tile_gap) * server->master_ratio);
	const double divider = x0 + master_w + tile_gap / 2.0;
	return fabs(x - divider) <= 7.0;
}

void
tile_divider_set(struct ox_server *server, double x)
{
	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	const int inset = tile_gap + tile_border;
	const int x0 = usable.x + inset;
	const int width = usable.width - 2 * inset;
	if (width <= tile_gap) {
		return;
	}
	double ratio = (x - x0 - tile_gap / 2.0) / (double) (width - tile_gap);
	if (ratio < 0.15) {
		ratio = 0.15;
	}
	if (ratio > 0.85) {
		ratio = 0.85;
	}
	server->master_ratio = ratio;
	tile_arrange(server);
}

/* ── Surface commits ───────────────────────────────────────────────────── */

void
tile_float_adopt_natural(struct ox_view *view)
{
	if (view == NULL || !view->floating || !view->float_adopt) {
		return;
	}
	struct ox_server *server = view->server;
	struct wlr_box usable, full;

	int w = 0, h = 0;
	if (view->impl->get_geometry != NULL) {
		view->impl->get_geometry(view, &w, &h);
	}
	if (w <= 0 || h <= 0) {
		return;
	}
	tile_geometry(server, &usable, &full);
	if (w > usable.width * 9 / 10) {
		w = usable.width * 9 / 10;
	}
	if (h > usable.height * 9 / 10) {
		h = usable.height * 9 / 10;
	}

	struct ox_view *parent = transient_parent(server, view);
	struct wlr_box area = usable;
	if (parent != NULL && parent != view) {
		if (parent->floating) {
			area = parent->float_box;
		} else if (!view_slot_box(server, parent, &usable, &area)) {
			area = usable;
		}
	}
	center_box(&view->float_box, &area, w, h);
	clamp_box(&view->float_box, &usable);
	view->float_adopt = false;
	tile_arrange(server);
}

void
tile_view_commit(struct ox_view *view)
{
	if (view != NULL && view->on_stage && view->floating && view->float_adopt) {
		tile_float_adopt_natural(view);
	}
}

/* ── Live reload: session save / restore (Super+Alt+R) ─────────────────── */

static bool
contains_ci(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	size_t n = strlen(needle);
	if (n == 0) {
		return true;
	}
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < n && p[i] && tolower((unsigned char) p[i]) == tolower((unsigned char) needle[i])) {
			i++;
		}
		if (i == n) {
			return true;
		}
	}
	return false;
}

static bool
restore_app_skip(const char *app_id)
{
	static const char *const SKIP[] = {
		"rocksy", "roksi", "quickshell", "launcher", "wofi", "fuzzel",
		"waybar", "swaylock", "portal", "xcursor", "blueman", "nm-",
	};
	for (unsigned i = 0; i < sizeof(SKIP) / sizeof(SKIP[0]); i++) {
		if (contains_ci(app_id, SKIP[i])) {
			return true;
		}
	}
	return false;
}

static void
mdelay(long ms)
{
	struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

static void
ensure_dir(const char *path)
{
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *p = buf + 1; *p != '\0'; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		mkdir(buf, 0755);
		*p = '/';
	}
	mkdir(buf, 0755);
}

static void
runtime_session_path(char *session, size_t session_len)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime != NULL && runtime[0] != '\0') {
		snprintf(session, session_len, "%s/oxide/session.tsv", runtime);
	} else if (session_len > 0) {
		session[0] = '\0';
	}
}

static void
restore_paths(char *session, size_t session_len, char *apps, size_t apps_len)
{
	const char *home = getenv("HOME");
	const char *state = getenv("XDG_STATE_HOME");
	if (session != NULL) {
		/* Durable, like driftwm: the session survives a logout. */
		if (state != NULL && state[0] == '/') {
			snprintf(session, session_len, "%s/oxide/session.tsv", state);
		} else if (home != NULL) {
			snprintf(session, session_len, "%s/.local/state/oxide/session.tsv", home);
		} else {
			snprintf(session, session_len, "/tmp/oxide-session.tsv");
		}
		char *slash = strrchr(session, '/');
		if (slash != NULL && slash != session) {
			char dir[512];
			size_t len = (size_t) (slash - session);
			if (len < sizeof(dir)) {
				memcpy(dir, session, len);
				dir[len] = '\0';
				ensure_dir(dir);
			}
		}
	}
	if (apps != NULL) {
		snprintf(apps, apps_len, "%s/.config/oxide/restore-apps",
			 home != NULL ? home : "/tmp");
	}
}

static void
sanitize_field(char *dst, size_t len, const char *src)
{
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t j = 0;
	for (size_t i = 0; src[i] != '\0' && j + 1 < len; i++) {
		char c = src[i];
		dst[j++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
	}
	dst[j] = '\0';
}

static void
save_line(FILE *f, const char *app_id, const char *title, int workspace, bool floating, bool fullscreen,
	  bool focused, const struct wlr_box *box)
{
	char clean[128];
	sanitize_field(clean, sizeof(clean), title);
	fprintf(f, "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\n", app_id, workspace, floating ? 1 : 0,
		fullscreen ? 1 : 0, focused ? 1 : 0, box->x, box->y, box->width, box->height, clean);
}

static void
save_entry(FILE *f, struct ox_server *server, struct ox_view *view)
{
	if (!view_visible(view)) {
		return;
	}
	char *app_id = view_get_app_id(view);
	if (app_id == NULL || restore_app_skip(app_id)) {
		free(app_id);
		return;
	}
	char *title = view_get_title(view);

	struct wlr_box box;
	if (view->floating && view->float_box.width > 0 && view->float_box.height > 0) {
		box = view->float_box;
	} else if (view->conf_w > 0 && view->conf_h > 0) {
		box = (struct wlr_box){.x = view->lx, .y = view->ly, .width = view->conf_w, .height = view->conf_h};
	} else {
		box = server->usable_box;
	}
	save_line(f, app_id, title, view->workspace, view->floating, view->fullscreen,
		  view == server->focused, &box);
	free(title);
	free(app_id);
}

void
tile_session_save(struct ox_server *server)
{
	char path[512], apps[512];
	restore_paths(path, sizeof(path), apps, sizeof(apps));

	FILE *f = fopen(path, "w");
	if (f == NULL) {
		wlr_log_errno(WLR_ERROR, "oxide: cannot save session to %s", path);
		return;
	}

	/* Stand-ins that were never relaunched, then the live windows.  Tiled
	 * windows first, in layout order, so the master/stack order survives;
	 * floating windows follow. */
	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->used) {
			continue;
		}
		bool focused = server->focused == NULL && i == server->suspend_focus;
		save_line(f, entry->app_id, entry->title, entry->workspace, entry->floating,
			  entry->fullscreen, focused, &entry->box);
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->tiles, tile_link) {
		save_entry(f, server, view);
	}
	wl_list_for_each (view, &server->views, link) {
		if (view->floating) {
			save_entry(f, server, view);
		}
	}
	fclose(f);
	wlr_log(WLR_INFO, "oxide: session saved to %s", path);
}

void
tile_restore_load(struct ox_server *server)
{
	char path[512], apps[512];
	restore_paths(path, sizeof(path), apps, sizeof(apps));

	FILE *f = fopen(path, "r");
	if (f == NULL) {
		/* Migrate the old runtime-only session file, if any. */
		char legacy[512];
		runtime_session_path(legacy, sizeof(legacy));
		if (legacy[0] != '\0') {
			f = fopen(legacy, "r");
		}
	}
	if (f == NULL) {
		return;
	}

	free(server->restore);
	server->restore_cap = 64;
	server->restore_n = 0;
	server->restore = calloc(server->restore_cap, sizeof(struct ox_restore_entry));
	if (server->restore == NULL) {
		server->restore_cap = 0;
		fclose(f);
		return;
	}

	char line[1024];
	while (fgets(line, sizeof(line), f) != NULL) {
		char id[96], title[128] = "";
		int ws = 0, fl = 0, fs = 0, fo = 0, x = 0, y = 0, w = 0, h = 0;
		int n = sscanf(line, "%94[^\t]\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%127[^\n]", id, &ws, &fl, &fs,
			       &fo, &x, &y, &w, &h, title);
		if (n < 1 || id[0] == '\0' || restore_app_skip(id)) {
			continue;
		}
		if (server->restore_n >= server->restore_cap) {
			struct ox_restore_entry *grown =
				realloc(server->restore, (unsigned) server->restore_cap * 2 * sizeof(*grown));
			if (grown == NULL) {
				break;
			}
			server->restore = grown;
			server->restore_cap *= 2;
		}
		struct ox_restore_entry e = {0};
		snprintf(e.app_id, sizeof(e.app_id), "%s", id);
		sanitize_field(e.title, sizeof(e.title), title);
		e.workspace = ws;
		if (e.workspace < 0 || e.workspace >= OX_WORKSPACES) {
			e.workspace = 0;
		}
		e.floating = fl != 0;
		e.fullscreen = fs != 0;
		e.focused = fo != 0;
		e.box = (struct wlr_box){.x = x, .y = y, .width = w, .height = h};
		server->restore[server->restore_n++] = e;
	}
	fclose(f);
	wlr_log(WLR_INFO, "oxide: restoring %d saved window(s)", server->restore_n);
}

void
tile_restore_spawn(const char *app_id)
{
	char apps[512], cmd[768];
	bool mapped = false;
	restore_paths(NULL, 0, apps, sizeof(apps));

	FILE *f = fopen(apps, "r");
	if (f != NULL) {
		char line[1024];
		while (fgets(line, sizeof(line), f) != NULL) {
			if (line[0] == '#') {
				continue;
			}
			char id[96];
			int off = 0;
			if (sscanf(line, "%94[^ \t]%n", id, &off) == 1 && strcasecmp(id, app_id) == 0) {
				while (line[off] == ' ' || line[off] == '\t') {
					off++;
				}
				size_t len = strlen(line);
				while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == ' ')) {
					line[--len] = '\0';
				}
				snprintf(cmd, sizeof(cmd), "%s", line + off);
				mapped = cmd[0] != '\0';
				break;
			}
		}
		fclose(f);
	}
	if (!mapped) {
		snprintf(cmd, sizeof(cmd), "%s", app_id);
	}

	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "oxide: restore fork failed for %s", app_id);
		return;
	}
	if (pid == 0) {
		setsid();
		execl("/bin/sh", "sh", "-c", cmd, (char *) NULL);
		_exit(127);
	}
	wlr_log(WLR_DEBUG, "oxide: restore spawn '%s' for %s", cmd, app_id);
}

void
tile_restore_spawn_all(struct ox_server *server)
{
	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->used || entry->launching) {
			continue;
		}
		entry->launching = true;
		tile_restore_spawn(entry->app_id);
		mdelay(60);
	}
}

bool
tile_restore_consume(struct ox_view *view)
{
	struct ox_server *server = view->server;
	if (server->restore == NULL || server->restore_n <= 0) {
		return false;
	}

	char *app_id = view_get_app_id(view);
	if (app_id == NULL) {
		return false;
	}

	/* Only a window that was explicitly relaunched from its stand-in
	 * (or by the live-reload spawner) takes over a saved slot.  An app
	 * the user starts by hand is just a new window and leaves the
	 * remaining suspended copies alone. */
	int match_index = -1;
	for (int i = 0; i < server->restore_n; i++) {
		if (server->restore[i].used || !server->restore[i].launching) {
			continue;
		}
		if (strcasecmp(server->restore[i].app_id, app_id) == 0) {
			match_index = i;
			break;
		}
	}
	free(app_id);
	if (match_index < 0) {
		return false;
	}

	struct ox_restore_entry *match = &server->restore[match_index];
	match->used = true;
	match->launching = false;
	suspend_remove(server, match_index);

	view->workspace = match->workspace;
	if (match->floating) {
		view->floating = true;
		view->float_adopt = false;
		view->float_box = match->box;
		tile_unlink(view);
	} else {
		view->floating = false;
	}
	if (match->fullscreen) {
		view->fullscreen = true;
		if (view->impl->set_fullscreen != NULL) {
			view->impl->set_fullscreen(view, true);
		}
	}
	if (match->focused) {
		server->restore_focus = view;
	}
	wlr_log(WLR_DEBUG, "oxide: restored %s on workspace %d", match->app_id, match->workspace + 1);
	return true;
}

void
tile_reload(struct ox_server *server)
{
	if (server == NULL || server->reload_pending) {
		return;
	}
	wlr_log(WLR_INFO, "oxide: reload requested, saving session");
	tile_session_save(server);

	setenv("OXIDE_RESTORE", "1", true);
	/* The old instance exported its own Wayland socket and Xwayland
	 * DISPLAY.  On a TTY these are stale the moment we re-exec, and
	 * wlroots prefers the Wayland/X11 backend over the DRM session
	 * when they are set.  A genuinely nested instance keeps them. */
	if (!server->started_nested) {
		unsetenv("WAYLAND_DISPLAY");
		unsetenv("WAYLAND_SOCKET");
		unsetenv("DISPLAY");
	}

	/* Shut down cleanly (this releases DRM master and the libseat
	 * session) and let main() exec the fresh binary.  Exec'ing in place
	 * while still holding the seat made the new instance fail to start. */
	server->reload_pending = true;
	wl_display_terminate(server->wl_display);
}

/* ── Init / destroy ────────────────────────────────────────────────────── */

void
tile_init(struct ox_server *server)
{
	tile_gap = env_int("OXIDE_GAP", 10);
	tile_border = env_int("OXIDE_BORDER", 2);
	parse_color(getenv("OXIDE_COLOR_FOCUS"), "#88C0D0", color_focus);
	parse_color(getenv("OXIDE_COLOR_NORMAL"), "#4C566A", color_normal);

	server->master_ratio = 0.6;
	const char *ratio = getenv("OXIDE_MASTER_RATIO");
	if (ratio != NULL && ratio[0] != '\0') {
		char *end = NULL;
		double value = strtod(ratio, &end);
		if (end != ratio && value >= 0.15 && value <= 0.85) {
			server->master_ratio = value;
		}
	}

	wl_list_init(&server->tiles);
	wl_list_init(&server->views);
	server->focused = NULL;
	server->workspace = 0;
	server->axis_accum = 0.0;
	server->usable_box = (struct wlr_box){0};
	server->anim_active = false;
	server->anim_old_ws = -1;
	server->anim_ms = 170;
	const char *anim = getenv("OXIDE_ANIM_MS");
	if (anim != NULL && anim[0] != '\0') {
		char *end = NULL;
		long value = strtol(anim, &end, 10);
		if (end != anim && value >= 0 && value <= 2000) {
			server->anim_ms = (int) value;
		}
	}
	server->anim_timer =
		wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display), anim_timer_cb, server);
	for (int i = 0; i < OX_WORKSPACES; i++) {
		server->ws_focus[i] = NULL;
	}

	server->layer_background_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_bottom_tree = wlr_scene_tree_create(&server->scene->tree);
	server->suspend_tree = wlr_scene_tree_create(&server->scene->tree);
	server->window_tree = wlr_scene_tree_create(&server->scene->tree);
	server->float_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_top_tree = wlr_scene_tree_create(&server->scene->tree);
	server->fullscreen_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_overlay_tree = wlr_scene_tree_create(&server->scene->tree);
	if (server->layer_background_tree == NULL || server->layer_bottom_tree == NULL ||
	    server->window_tree == NULL || server->float_tree == NULL || server->suspend_tree == NULL ||
	    server->layer_top_tree == NULL || server->fullscreen_tree == NULL ||
	    server->layer_overlay_tree == NULL) {
		wlr_log(WLR_ERROR, "Failed to create the scene trees");
	}
	server->suspend_focus = -1;
	server->suspend_animating = false;
}

void
tile_destroy(struct ox_server *server)
{
	if (server->anim_timer != NULL) {
		wl_event_source_remove(server->anim_timer);
		server->anim_timer = NULL;
	}
	/* The scene owns every node; nothing to free here. */
}
