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
#include <regex.h>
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
#include "session.h"
#include "suspend.h"
#include "tile.h"
#include "view.h"
#include "xdg_shell.h"

/* Geometry and colours come from settings (config file + OXIDE_* env).
 * The defaults below are only a fallback for an unparsable colour.
 * tile_gap_out is the space between the usable edge and the border;
 * tile_gap_in is the space between two windows. */
static int tile_gap_in = 10;
static int tile_gap_out = 10;
static int tile_border = 2;
static float color_focus[4] = {0.533f, 0.753f, 0.816f, 1.0f};  /* #88C0D0 */
static float color_normal[4] = {0.298f, 0.337f, 0.416f, 1.0f}; /* #4C566A */

static bool
all_hex(const char *s, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (!isxdigit((unsigned char) s[i])) {
			return false;
		}
	}
	return true;
}

/* Accepts #RRGGBB, #RRGGBBAA, RRGGBB[AA] and Hyprland's 0xAARRGGBB. */
static void
parse_color(const char *value, float out[4])
{
	const char *s = (value != NULL && value[0] != '\0') ? value : "#FFFFFF";
	bool alpha_first = false;
	bool has_alpha = false;

	if ((s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))) {
		s += 2;
		size_t len = strlen(s);
		if (len == 8) {
			alpha_first = true;
			has_alpha = true;
		} else if (len != 6) {
			s = "FFFFFF";
		}
	} else {
		if (*s == '#') {
			s++;
		}
		size_t len = strlen(s);
		if (len == 8) {
			has_alpha = true;
		} else if (len != 6) {
			s = "FFFFFF";
		}
	}
	if (!all_hex(s, strlen(s))) {
		s = "FFFFFF";
		has_alpha = false;
		alpha_first = false;
	}

	unsigned long v = strtoul(s, NULL, 16);
	unsigned long r, g, b, a = 0xff;
	if (alpha_first) {
		a = (v >> 24) & 0xff;
		r = (v >> 16) & 0xff;
		g = (v >> 8) & 0xff;
		b = v & 0xff;
	} else if (has_alpha) {
		r = (v >> 24) & 0xff;
		g = (v >> 16) & 0xff;
		b = (v >> 8) & 0xff;
		a = v & 0xff;
	} else {
		r = (v >> 16) & 0xff;
		g = (v >> 8) & 0xff;
		b = v & 0xff;
	}
	out[0] = (float) r / 255.0f;
	out[1] = (float) g / 255.0f;
	out[2] = (float) b / 255.0f;
	out[3] = (float) a / 255.0f;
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
	if (!visible || tile_border <= 0) {
		wlr_scene_node_set_enabled(&view->border->node, false);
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
	switch (server->settings.workspace_easing) {
	case OX_ANIM_EASING_LINEAR:
		return t;
	case OX_ANIM_EASING_OUT_QUAD:
		return 1.0 - (1.0 - t) * (1.0 - t);
	case OX_ANIM_EASING_IN_OUT:
		return t < 0.5 ? 4.0 * t * t * t : 1.0 - pow(-2.0 * t + 2.0, 3.0) / 2.0;
	default:
		return 1.0 - pow(1.0 - t, 3.0);
	}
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

	const int inset = (server->settings.smart_gaps && count == 1) ? 0 : tile_gap_out + tile_border;
	const int gap_in = tile_gap_in;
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

	int master_w = (int) lround((double) (width - gap_in) * server->master_ratio);
	int min_w = server->settings.master_min_width;
	if (master_w < min_w) {
		master_w = min_w;
	}
	if (master_w > width - gap_in - min_w) {
		master_w = width - gap_in - min_w;
	}
	if (master_w < 1) {
		master_w = width / 2;
	}

	const bool master_right = strcmp(server->settings.master_side, "right") == 0;
	if (index == 0) {
		int master_x = master_right ? x0 + (width - master_w) : x0;
		*out = (struct wlr_box){.x = master_x, .y = y0, .width = master_w, .height = height};
		return true;
	}

	const int stack_w = width - master_w - gap_in;
	const int stack_x = master_right ? x0 : x0 + master_w + gap_in;
	const int slots = count - 1;
	const int slot_h = (height - gap_in * (slots - 1)) / slots;
	int y = y0 + (index - 1) * (slot_h + gap_in);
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

/* Maximized views may float, so they are not all in the tile list:
 * scan every view (managed ones only). */
static bool
workspace_has_maximized(struct ox_server *server, int workspace)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (view->workspace == workspace && view->on_stage && view_is_managed(view) &&
		    view->maximized) {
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
	seat_pointer_clear_focus(server->seat);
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
		} else if (view->maximized) {
			/* Whole usable area (panels stay visible), sized exactly
			 * like a sole tiled window.  Stays on the window tree:
			 * maximized is not fullscreen. */
			struct wlr_box box;
			if (slot_box(server, 0, 1, &usable, &box)) {
				apply_view(server, view, box, true, server->window_tree, true);
			}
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
		if (view->maximized) {
			/* Placed over the usable area by the loop above; its slot
			 * (index) is preserved for the unmaximize round-trip. */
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
		if (view->workspace == ws && view->on_stage && (view->fullscreen || view->maximized)) {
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

static char *
rule_trim(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t')) {
		*--end = '\0';
	}
	return s;
}

static char *
copy_trimmed_token(const char *start, size_t len)
{
	while (len > 0 && (*start == ' ' || *start == '\t')) {
		start++;
		len--;
	}
	while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
		len--;
	}
	char *copy = malloc(len + 1);
	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, start, len);
	copy[len] = '\0';
	return copy;
}

static bool
split_rule_tokens(const char *rule, char ***out_tokens, int *out_count)
{
	size_t cap = 8;
	size_t count = 0;
	char **tokens = calloc(cap, sizeof(*tokens));
	if (tokens == NULL) {
		return false;
	}
	const char *start = rule;
	int depth = 0;
	for (size_t i = 0;; i++) {
		char c = rule[i];
		if (c == '(') {
			depth++;
		} else if (c == ')' && depth > 0) {
			depth--;
		}
		if ((c == ',' && depth == 0) || c == '\0') {
			char *token = copy_trimmed_token(start, i - (size_t) (start - rule));
			if (token == NULL) {
				goto oom;
			}
			if (*token != '\0') {
				if (count == cap) {
					cap *= 2;
					char **grown = realloc(tokens, cap * sizeof(*grown));
					if (grown == NULL) {
						free(token);
						goto oom;
					}
					tokens = grown;
				}
				tokens[count++] = token;
			} else {
				free(token);
			}
			if (c == '\0') {
				break;
			}
			start = rule + i + 1;
		}
	}
	*out_tokens = tokens;
	*out_count = (int) count;
	return true;

oom:
	for (size_t i = 0; i < count; i++) {
		free(tokens[i]);
	}
	free(tokens);
	return false;
}

static void
free_tokens(char **tokens, int count)
{
	for (int i = 0; i < count; i++) {
		free(tokens[i]);
	}
	free(tokens);
}

static bool
regex_match(const char *pattern, const char *subject)
{
	regex_t regex;
	if (regcomp(&regex, pattern, REG_EXTENDED | REG_NOSUB) != 0) {
		return strstr(subject, pattern) != NULL;
	}
	int rc = regexec(&regex, subject, 0, NULL, 0);
	regfree(&regex);
	return rc == 0;
}

struct ox_window_rule_effect {
	bool has_float;
	bool has_tile;
	bool has_fullscreen;
	bool has_workspace;
	int workspace; /* 1-based */
};

/* One Hyprland windowrule/v2 line: effects first, then class:/title:/
 * workspace:/floating: criteria with POSIX-extended regexes. */
static bool
rule_effect_for(struct ox_view *view, const char *rule, struct ox_window_rule_effect *effect)
{
	char **tokens = NULL;
	int count = 0;
	if (!split_rule_tokens(rule, &tokens, &count)) {
		return false;
	}
	memset(effect, 0, sizeof(*effect));
	char *app_id = view_get_app_id(view);
	char *title = view_get_title(view);
	bool matched = true;

	for (int i = 0; i < count; i++) {
		char *token = tokens[i];
		int workspace_num;
		if (strncasecmp(token, "workspace ", 10) == 0 &&
		    sscanf(token + 10, "%d", &workspace_num) == 1) {
			effect->has_workspace = true;
			effect->workspace = workspace_num;
			continue;
		}
		if (strcasecmp(token, "float") == 0) {
			effect->has_float = true;
			continue;
		}
		if (strcasecmp(token, "tile") == 0) {
			effect->has_tile = true;
			continue;
		}
		if (strcasecmp(token, "fullscreen") == 0) {
			effect->has_fullscreen = true;
			continue;
		}
		/* Effects Oxide does not implement (opacity, size, pin, ...). */
		if (strcasecmp(token, "immediate") == 0 || strcasecmp(token, "opacity") == 0 ||
		    strcasecmp(token, "size") == 0 || strcasecmp(token, "pin") == 0 ||
		    strcasecmp(token, "stayfocused") == 0 || strcasecmp(token, "nofocus") == 0 ||
		    strcasecmp(token, "noanim") == 0 || strcasecmp(token, "animation") == 0 ||
		    strcasecmp(token, "noborder") == 0 || strcasecmp(token, "bordercolor") == 0 ||
		    strcasecmp(token, "rounding") == 0 || strcasecmp(token, "shadow") == 0 ||
		    strcasecmp(token, "dimaround") == 0) {
			continue;
		}

		char *colon = strchr(token, ':');
		if (colon == NULL) {
			continue;
		}
		*colon = '\0';
		const char *key = rule_trim(token);
		const char *pattern = rule_trim(colon + 1);
		bool ok = false;
		if (strcasecmp(key, "class") == 0 || strcasecmp(key, "app_id") == 0 ||
		    strcasecmp(key, "appid") == 0 || strcasecmp(key, "initialclass") == 0) {
			ok = regex_match(pattern, app_id != NULL ? app_id : "");
		} else if (strcasecmp(key, "title") == 0 || strcasecmp(key, "initialtitle") == 0) {
			ok = regex_match(pattern, title != NULL ? title : "");
		} else if (strcasecmp(key, "workspace") == 0) {
			char *end = NULL;
			long n = strtol(pattern, &end, 10);
			ok = end != pattern && *end == '\0' && n == view->workspace + 1;
		} else if (strcasecmp(key, "floating") == 0) {
			bool want = strcasecmp(pattern, "1") == 0 || strcasecmp(pattern, "true") == 0 ||
				    strcasecmp(pattern, "yes") == 0 || strcasecmp(pattern, "on") == 0;
			ok = want == view->floating;
		} else if (strcasecmp(key, "fullscreen") == 0) {
			bool want = strcasecmp(pattern, "1") == 0 || strcasecmp(pattern, "true") == 0 ||
				    strcasecmp(pattern, "yes") == 0 || strcasecmp(pattern, "on") == 0;
			ok = want == view->fullscreen;
		}
		if (!ok) {
			matched = false;
			break;
		}
	}

	free(app_id);
	free(title);
	free_tokens(tokens, count);
	return matched;
}

static bool
find_window_rule(struct ox_server *server, struct ox_view *view, struct ox_window_rule_effect *effect)
{
	bool any = false;
	memset(effect, 0, sizeof(*effect));
	for (int i = 0; i < server->settings.window_rules_len; i++) {
		struct ox_window_rule_effect one;
		if (!rule_effect_for(view, server->settings.window_rules[i], &one)) {
			continue;
		}
		any = true;
		effect->has_float = effect->has_float || one.has_float;
		effect->has_tile = effect->has_tile || one.has_tile;
		effect->has_fullscreen = effect->has_fullscreen || one.has_fullscreen;
		if (one.has_workspace) {
			effect->has_workspace = true;
			effect->workspace = one.workspace;
		}
	}
	return any;
}

static bool
should_float_app(struct ox_server *server, const char *app_id)
{
	if (app_id == NULL || app_id[0] == '\0' || server->settings.float_apps[0] == '\0') {
		return false;
	}
	char list[OX_COMMAND_MAX];
	snprintf(list, sizeof(list), "%s", server->settings.float_apps);
	char *save = NULL;
	for (char *token = strtok_r(list, ",", &save); token != NULL; token = strtok_r(NULL, ",", &save)) {
		char *name = rule_trim(token);
		if (*name != '\0' && strcasecmp(app_id, name) == 0) {
			return true;
		}
	}
	return false;
}

/* The tile link is NULL after the first removal; wl_list_remove would
 * dereference NULL on a second call, so guard it.  session.c uses this to
 * detach a restored floating window. */
void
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

/* New windows honour new_window_position; restored and un-floated windows
 * keep the historical append-at-bottom behaviour via insert_tile(). */
static void
insert_tile_for_new(struct ox_view *view)
{
	struct ox_server *server = view->server;
	const char *position = server->settings.new_window_position;
	if (strcmp(position, "top") != 0 && strcmp(position, "master") != 0) {
		insert_tile(view);
		return;
	}

	struct ox_view *first = NULL;
	struct ox_view *second = NULL;
	struct ox_view *v;
	wl_list_for_each (v, &server->tiles, tile_link) {
		if (v->workspace != view->workspace || !v->on_stage || !view_is_managed(v)) {
			continue;
		}
		if (first == NULL) {
			first = v;
		} else if (second == NULL) {
			second = v;
			break;
		}
	}

	tile_unlink(view);
	if (strcmp(position, "master") == 0 && first != NULL) {
		wl_list_insert(first->tile_link.prev, &view->tile_link);
	} else if (strcmp(position, "top") == 0 && first != NULL) {
		/* Just below the master (after the first tile). */
		wl_list_insert(&first->tile_link, &view->tile_link);
		(void) second;
	} else {
		wl_list_insert(server->tiles.prev, &view->tile_link);
	}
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
	int max_w = (int) lround((double) usable.width * server->settings.float_max_ratio);
	int max_h = (int) lround((double) usable.height * server->settings.float_max_ratio);
	if (w <= 0 || w > max_w) {
		w = (int) lround((double) usable.width * server->settings.float_ratio);
	}
	if (h <= 0 || h > max_h) {
		h = (int) lround((double) usable.height * server->settings.float_ratio);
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

	if (session_consume(view)) {
		if (view->floating) {
			tile_float_begin(view, view->float_box);
		} else {
			insert_tile(view);
		}
		tile_arrange(server);
		return;
	}

	struct ox_window_rule_effect rule;
	bool ruled = find_window_rule(server, view, &rule);
	if (ruled && rule.has_workspace && rule.workspace >= 1 &&
	    rule.workspace <= server->settings.workspaces) {
		view->workspace = rule.workspace - 1;
	}
	if (ruled && rule.has_tile && !rule.has_float) {
		view->floating = false;
		insert_tile_for_new(view);
		tile_arrange(server);
		if (rule.has_fullscreen) {
			view_set_fullscreen(view, true);
		}
		return;
	}
	if (ruled && rule.has_float) {
		struct ox_view *parent = server->settings.float_transient ? transient_parent(server, view) : NULL;
		if (parent == NULL) {
			parent = server->focused;
		}
		if (parent != NULL && !rule.has_workspace) {
			view->workspace = parent->workspace;
		} else if (parent != NULL && parent->workspace != view->workspace) {
			parent = NULL;
		}
		place_float_over(view, parent);
		if (rule.has_fullscreen) {
			view_set_fullscreen(view, true);
		}
		return;
	}
	if (ruled && rule.has_fullscreen) {
		view->floating = false;
		insert_tile_for_new(view);
		tile_arrange(server);
		view_set_fullscreen(view, true);
		return;
	}

	struct ox_view *parent = server->settings.float_transient ? transient_parent(server, view) : NULL;
	if (parent == NULL) {
		char *app_id = view_get_app_id(view);
		if (should_float_app(server, app_id)) {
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
	insert_tile_for_new(view);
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
	for (int i = 0; i < view->server->settings.workspaces; i++) {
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
	view->maximized = false; /* dragging a maximized window unmaximizes it */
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
	server->settings.master_ratio = server->master_ratio;
	tile_arrange(server);
}

void
tile_set_workspace(struct ox_server *server, int workspace)
{
	if (workspace < 0 || workspace >= server->settings.workspaces ||
	    workspace == server->workspace) {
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
	if (view == NULL || workspace < 0 || workspace >= server->settings.workspaces ||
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
	view->maximized = false;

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
			/* First float: float_ratio of the area, centred on the slot
			 * the window occupied, so it does not cover everything. */
			int w = (int) lround((double) usable.width * server->settings.float_ratio);
			int h = (int) lround((double) usable.height * server->settings.float_ratio);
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
tile_set_maximized(struct ox_view *view, bool maximized)
{
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	/* Maximize is not fullscreen: asking to maximize a fullscreen
	 * window (Super+Alt+F while Super+F is active) leaves fullscreen
	 * and maximizes over the usable area instead. */
	if (maximized && view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	if (view->maximized == maximized) {
		return;
	}
	view->maximized = maximized;
	tile_arrange(view->server);
}

void
tile_toggle_maximized(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	tile_set_maximized(view, !view->maximized);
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
	view->maximized = false;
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
	if (!server->settings.divider_drag || workspace_has_fullscreen(server, ws) ||
	    workspace_has_maximized(server, ws) || workspace_tiles(server, ws) < 2) {
		return false;
	}

	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	const int inset = tile_gap_out + tile_border;
	const int x0 = usable.x + inset;
	const int y0 = usable.y + inset;
	const int width = usable.width - 2 * inset;
	const int height = usable.height - 2 * inset;
	if (width <= 0 || height <= 0 || y < y0 || y > y0 + height) {
		return false;
	}

	int master_w = (int) lround((double) (width - tile_gap_in) * server->master_ratio);
	double divider;
	if (strcmp(server->settings.master_side, "right") == 0) {
		int stack_w = width - tile_gap_in - master_w;
		divider = x0 + stack_w + tile_gap_in / 2.0;
	} else {
		divider = x0 + master_w + tile_gap_in / 2.0;
	}
	return fabs(x - divider) <= (double) server->settings.divider_hit_width;
}

void
tile_divider_set(struct ox_server *server, double x)
{
	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	const int inset = tile_gap_out + tile_border;
	const int x0 = usable.x + inset;
	const int width = usable.width - 2 * inset;
	if (width <= tile_gap_in) {
		return;
	}
	double ratio;
	if (strcmp(server->settings.master_side, "right") == 0) {
		ratio = ((double) (x0 + width) - x - tile_gap_in / 2.0) / (double) (width - tile_gap_in);
	} else {
		ratio = (x - x0 - tile_gap_in / 2.0) / (double) (width - tile_gap_in);
	}
	if (ratio < 0.15) {
		ratio = 0.15;
	}
	if (ratio > 0.85) {
		ratio = 0.85;
	}
	server->master_ratio = ratio;
	server->settings.master_ratio = ratio;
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
	int max_w = (int) lround((double) usable.width * server->settings.float_max_ratio);
	int max_h = (int) lround((double) usable.height * server->settings.float_max_ratio);
	if (w > max_w) {
		w = max_w;
	}
	if (h > max_h) {
		h = max_h;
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

/* ── Init / destroy ────────────────────────────────────────────────────── */

void
tile_apply_settings(struct ox_server *server)
{
	if (server->anim_active) {
		anim_finish(server);
	}
	tile_gap_in = server->settings.gaps_in;
	tile_gap_out = server->settings.gaps_out;
	tile_border = server->settings.border_enabled ? server->settings.border_size : 0;
	parse_color(server->settings.color_focus, color_focus);
	parse_color(server->settings.color_normal, color_normal);
	server->master_ratio = server->settings.master_ratio;
	server->anim_ms = server->settings.animations_enabled ? server->settings.anim_ms : 0;
	if (server->workspace < 0) {
		server->workspace = 0;
	}
	if (server->workspace >= server->settings.workspaces) {
		server->workspace = server->settings.workspaces - 1;
	}
}

void
tile_init(struct ox_server *server)
{
	wl_list_init(&server->tiles);
	wl_list_init(&server->views);
	server->focused = NULL;
	server->workspace = 0;
	server->axis_accum = 0.0;
	server->usable_box = (struct wlr_box){0};
	server->anim_active = false;
	server->anim_old_ws = -1;
	tile_apply_settings(server);
	server->anim_timer =
		wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display), anim_timer_cb, server);
	for (int i = 0; i < OX_WORKSPACES_MAX; i++) {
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
