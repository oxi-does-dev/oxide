/*
 * Oxide: orbital window model.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "orbit.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "view.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923
#endif

#define ANIM_SPEED 0.22     /* cartesian/scale/opacity easing per tick */
#define ANGLE_SPEED 0.18    /* orbital easing per tick */
#define TICK_MS 16

#define TILE_GAP 8          /* gaps between tiled views and the usable area */
#define TILE_MASTER 0.58    /* master column, fraction of the tiled width */

struct orbit_geom {
	struct wlr_box usable;
	struct wlr_box full;
	struct wlr_box core;
	double cx, cy;      /* centre of the ring */
	double ea, eb;      /* ring semi-axes */
};

static bool
lerp(double *cur, double tgt, double eps, double speed)
{
	double d = tgt - *cur;
	if (fabs(d) <= eps) {
		*cur = tgt;
		return false;
	}
	*cur += d * speed;
	return true;
}

static void
orbit_geometry(struct ox_server *server, struct orbit_geom *g)
{
	/* The layer code keeps the usable area up to date; fall back to the
	 * full output layout before any surface or output exists. */
	g->usable = server->usable_box;
	if (g->usable.width <= 0 || g->usable.height <= 0) {
		wlr_output_layout_get_box(server->output_layout, NULL, &g->usable);
	}
	if (g->usable.width <= 0 || g->usable.height <= 0) {
		g->usable = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 720};
	}

	/* Fullscreen windows cover everything, including panels. */
	g->full = g->usable;
	wlr_output_layout_get_box(server->output_layout, NULL, &g->full);
	if (g->full.width <= 0 || g->full.height <= 0) {
		g->full = g->usable;
	}

	if (server->focus_mode) {
		g->core = g->usable;
	} else {
		g->core.width = (int) lround(g->usable.width * ORBIT_CORE_W);
		g->core.height = (int) lround(g->usable.height * ORBIT_CORE_H);
		g->core.x = g->usable.x + (g->usable.width - g->core.width) / 2;
		g->core.y = g->usable.y + (g->usable.height - g->core.height) / 2;
	}

	g->cx = g->usable.x + g->usable.width / 2.0;
	g->cy = g->usable.y + g->usable.height / 2.0;
	g->ea = server->focus_mode ? 0.0 : g->usable.width * ORBIT_RING_A;
	g->eb = server->focus_mode ? 0.0 : g->usable.height * ORBIT_RING_B;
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

static void
orbit_apply(struct ox_view *view)
{
	if (view->scene_tree == NULL) {
		return;
	}

	struct ox_server *server = view->server;
	/* Use the view's own configured box: ring satellites share the core
	 * size, while a fullscreen view is configured to the full output. */
	int cw = view->conf_w > 0 ? view->conf_w : server->core_box.width;
	int ch = view->conf_h > 0 ? view->conf_h : server->core_box.height;
	if (cw <= 0 || ch <= 0) {
		return;
	}

	double scale = view->anim_scale;
	int px = (int) lround(view->anim_x - cw * scale / 2.0);
	int py = (int) lround(view->anim_y - ch * scale / 2.0);
	wlr_scene_node_set_position(&view->scene_tree->node, px, py);
	apply_node_scale(&view->scene_tree->node, scale, view->anim_opacity);
}

/* Keep the depth sorting correct while the ring rotates.  Windows in front
 * (bottom half of the ring) are drawn above the core, the ones behind it
 * below. */
static void
orbit_update_z(struct ox_server *server)
{
	struct ox_view *ordered[ORBIT_MAX_SATS + 1];
	double keys[ORBIT_MAX_SATS + 1];
	int n = 0;

	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view->on_stage || view->scene_tree == NULL) {
			continue;
		}
		if (view->tgt_opacity <= 0.01) {
			continue;
		}
		double key;
		if (view->fullscreen) {
			key = -2.0;
		} else if (view == server->focused) {
			key = 2.0;
		} else if (view->floating) {
			key = 1.0;
		} else {
			key = sin(view->tgt_angle);
		}
		if (n >= ORBIT_MAX_SATS + 1) {
			break;
		}
		ordered[n] = view;
		keys[n] = key;
		n++;
	}

	for (int i = 1; i < n; i++) {
		struct ox_view *v = ordered[i];
		double k = keys[i];
		int j = i - 1;
		while (j >= 0 && keys[j] > k) {
			ordered[j + 1] = ordered[j];
			keys[j + 1] = keys[j];
			j--;
		}
		ordered[j + 1] = v;
		keys[j + 1] = k;
	}

	for (int i = 0; i < n; i++) {
		wlr_scene_node_raise_to_top(&ordered[i]->scene_tree->node);
	}
}

static void
orbit_kick(struct ox_server *server)
{
	if (server->orbit_timer != NULL) {
		wl_event_source_timer_update(server->orbit_timer, TICK_MS);
	}
}

static int
orbit_tick(void *data)
{
	struct ox_server *server = data;
	struct orbit_geom g;
	orbit_geometry(server, &g);

	bool active = false;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view->on_stage || view->scene_tree == NULL) {
			continue;
		}

		bool moving = false;
		if (view == server->focused) {
			moving |= lerp(&view->anim_x, view->tgt_x, 0.4, ANIM_SPEED);
			moving |= lerp(&view->anim_y, view->tgt_y, 0.4, ANIM_SPEED);
		} else if (view->in_ring) {
			double d = view->tgt_angle - view->anim_angle;
			if (fabs(d) > 0.002) {
				view->anim_angle += d * ANGLE_SPEED;
				moving = true;
			} else {
				view->anim_angle = view->tgt_angle;
			}
			view->anim_x = g.cx + g.ea * cos(view->anim_angle);
			view->anim_y = g.cy + g.eb * sin(view->anim_angle);
		} else {
			moving |= lerp(&view->anim_x, view->tgt_x, 0.4, ANIM_SPEED);
			moving |= lerp(&view->anim_y, view->tgt_y, 0.4, ANIM_SPEED);
			if (view->tgt_opacity > 0.01 && view->want_ring && fabs(view->tgt_x - view->anim_x) < 1.0 &&
			    fabs(view->tgt_y - view->anim_y) < 1.0) {
				view->in_ring = true;
				view->anim_angle = view->tgt_angle;
			}
		}
		moving |= lerp(&view->anim_scale, view->tgt_scale, 0.0015, ANIM_SPEED);
		moving |= lerp(&view->anim_opacity, view->tgt_opacity, 0.004, ANIM_SPEED);

		orbit_apply(view);

		if (view->tgt_opacity <= 0.005 && view->anim_opacity < 0.02) {
			wlr_scene_node_set_enabled(&view->scene_tree->node, false);
		}

		active |= moving;
	}

	orbit_update_z(server);

	if (active) {
		/* Scene damage alone does not keep the output clock running:
		 * request a frame for every animation tick. */
		struct ox_output *output;
		wl_list_for_each (output, &server->outputs, link) {
			if (output->wlr_output->enabled) {
				wlr_output_schedule_frame(output->wlr_output);
			}
		}
		wl_event_source_timer_update(server->orbit_timer, TICK_MS);
	}
	return 0;
}

void
orbit_init(struct ox_server *server)
{
	server->focused = NULL;
	server->focus_mode = false;
	server->tile_mode = false;
	server->axis_accum = 0.0;

	/* Layer-shell trees are created in stacking order around the window
	 * tree: background and bottom below windows, top and overlay above. */
	server->layer_background_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_bottom_tree = wlr_scene_tree_create(&server->scene->tree);
	server->window_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_top_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_overlay_tree = wlr_scene_tree_create(&server->scene->tree);
	if (server->layer_background_tree == NULL || server->layer_bottom_tree == NULL ||
	    server->window_tree == NULL || server->layer_top_tree == NULL ||
	    server->layer_overlay_tree == NULL) {
		wlr_log(WLR_ERROR, "Failed to create the scene trees");
		return;
	}

	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
	server->orbit_timer = wl_event_loop_add_timer(loop, orbit_tick, server);
	if (server->orbit_timer == NULL) {
		wlr_log(WLR_ERROR, "Failed to create the orbit animation timer");
	}

	struct orbit_geom g;
	orbit_geometry(server, &g);
	server->usable_box = g.usable;
	server->core_box = g.core;
}

void
orbit_destroy(struct ox_server *server)
{
	if (server->orbit_timer != NULL) {
		wl_event_source_remove(server->orbit_timer);
		server->orbit_timer = NULL;
	}
}

void
orbit_view_mapped(struct ox_view *view)
{
	struct ox_server *server = view->server;
	struct orbit_geom g;
	orbit_geometry(server, &g);

	view->on_stage = true;
	view->in_ring = false;
	view->want_ring = false;
	view->floating = false;
	view->float_box = g.core;
	server->usable_box = g.usable;
	server->core_box = g.core;
	view->anim_x = g.core.x + g.core.width / 2.0;
	view->anim_y = g.core.y + g.core.height / 2.0;
	view->tgt_x = view->anim_x;
	view->tgt_y = view->anim_y;
	view->anim_scale = 0.70;
	view->tgt_scale = 1.0;
	view->anim_opacity = 0.0;
	view->tgt_opacity = 1.0;
	view->anim_angle = M_PI_2;
	view->tgt_angle = M_PI_2;

	if (view->scene_tree != NULL) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
		orbit_apply(view);
	}
}

void
orbit_place_view(struct ox_view *view)
{
	struct ox_server *server = view->server;
	struct orbit_geom g;
	orbit_geometry(server, &g);
	server->core_box = g.core;
	view_set_core(view, g.core.x, g.core.y, g.core.width, g.core.height, server->focus_mode);
}

/* Tiling layout: the focused view is the master column on the left, the
 * other views are stacked vertically on the right.  Floating and
 * fullscreen views stay as they are. */
static void
orbit_arrange_tile(struct ox_server *server, struct orbit_geom *g)
{
	int ntile = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (orbit_view_is_tiled(view) && view->on_stage) {
			ntile++;
		}
	}

	struct ox_view **tiled = NULL;
	if (ntile > 0) {
		tiled = calloc((size_t) ntile, sizeof(*tiled));
		if (tiled == NULL) {
			return;
		}

		int n = 0;
		if (server->focused != NULL && orbit_view_is_tiled(server->focused) &&
		    server->focused->on_stage) {
			tiled[n++] = server->focused;
		}
		wl_list_for_each (view, &server->views, link) {
			if (!orbit_view_is_tiled(view) || !view->on_stage || view == server->focused) {
				continue;
			}
			if (n < ntile) {
				tiled[n++] = view;
			}
		}
		ntile = n;
	}

	int gap = TILE_GAP;
	int x = g->usable.x + gap;
	int y = g->usable.y + gap;
	int w = g->usable.width - 2 * gap;
	int h = g->usable.height - 2 * gap;
	if (w < 64 || h < 64) {
		gap = 0;
		x = g->usable.x;
		y = g->usable.y;
		w = g->usable.width;
		h = g->usable.height;
	}

	int mw = 0;
	if (ntile > 1) {
		mw = (int) lround(w * TILE_MASTER);
		if (mw > w - 160) {
			mw = w - 160;
		}
		if (mw < w / 2) {
			mw = w / 2;
		}
	}

	for (int i = 0; i < ntile; i++) {
		struct ox_view *tv = tiled[i];
		struct wlr_box box;

		if (ntile == 1) {
			box = (struct wlr_box){.x = x, .y = y, .width = w, .height = h};
		} else if (i == 0) {
			box = (struct wlr_box){.x = x, .y = y, .width = mw, .height = h};
		} else {
			int s = ntile - 1;
			int idx = i - 1;
			int sh = (h - gap * (s - 1)) / s;
			if (sh <= 0) {
				sh = 1;
			}
			int sy = y + idx * (sh + gap);
			box = (struct wlr_box){
				.x = x + mw + gap,
				.y = sy,
				.width = w - mw - gap,
				.height = sh,
			};
		}

		tv->floating = false;
		tv->in_ring = false;
		tv->want_ring = false;
		view_set_core(tv, box.x, box.y, box.width, box.height, false);
		wlr_log(WLR_DEBUG, "tile view %u: %dx%d at %d,%d (conf %dx%d)", tv->id, box.width, box.height,
			box.x, box.y, tv->conf_w, tv->conf_h);
		tv->tgt_x = box.x + box.width / 2.0;
		tv->tgt_y = box.y + box.height / 2.0;
		tv->tgt_scale = 1.0;
		tv->tgt_opacity = 1.0;
		if (tv->scene_tree != NULL) {
			wlr_scene_node_set_enabled(&tv->scene_tree->node, true);
		}
	}

	free(tiled);
}

void
orbit_arrange(struct ox_server *server)
{
	struct orbit_geom g;
	orbit_geometry(server, &g);
	server->usable_box = g.usable;
	server->core_box = g.core;
	wlr_log(WLR_DEBUG, "arrange: usable %dx%d at %d,%d core %dx%d at %d,%d", g.usable.width,
		g.usable.height, g.usable.x, g.usable.y, g.core.width, g.core.height, g.core.x, g.core.y);

	if (server->tile_mode) {
		/* Non-tiled views (floats, fullscreen) keep their own boxes. */
		struct ox_view *view;
		wl_list_for_each (view, &server->views, link) {
			if (!view_is_managed(view) || !view->on_stage) {
				continue;
			}
			if (view->fullscreen) {
				view_set_core(view, g.full.x, g.full.y, g.full.width, g.full.height, false);
				view->in_ring = false;
				view->want_ring = false;
				view->tgt_x = g.full.x + g.full.width / 2.0;
				view->tgt_y = g.full.y + g.full.height / 2.0;
				view->tgt_scale = 1.0;
				view->tgt_opacity = 1.0;
			} else if (view->floating) {
				struct wlr_box box = view->float_box;
				view_set_core(view, box.x, box.y, box.width, box.height, false);
				view->in_ring = false;
				view->want_ring = false;
				view->tgt_x = box.x + box.width / 2.0;
				view->tgt_y = box.y + box.height / 2.0;
				view->tgt_scale = 1.0;
				view->tgt_opacity = 1.0;
			}
			if (view->scene_tree != NULL) {
				wlr_scene_node_set_enabled(&view->scene_tree->node, true);
			}
		}
		orbit_arrange_tile(server, &g);
		orbit_update_z(server);
		orbit_kick(server);
		ipc_broadcast(server);
		return;
	}

	int count = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (view_is_managed(view) && view->on_stage) {
			count++;
		}
	}

	int nring = count - (server->focused != NULL ? 1 : 0);
	if (nring < 0) {
		nring = 0;
	}
	if (nring > ORBIT_MAX_SATS) {
		nring = ORBIT_MAX_SATS;
	}
	double step = nring > 0 ? 2.0 * M_PI / nring : 0.0;

	if (server->focused != NULL && view_is_managed(server->focused) && server->focused->on_stage) {
		struct ox_view *focused = server->focused;
		struct wlr_box box;
		if (focused->fullscreen) {
			box = g.full;
		} else if (focused->floating) {
			box = focused->float_box;
		} else {
			box = g.core;
		}
		bool maximized = (focused->fullscreen || focused->floating) ? false : server->focus_mode;
		if (!focused->fullscreen) {
			focused->float_box = box;
		}
		view_set_core(focused, box.x, box.y, box.width, box.height, maximized);
		focused->in_ring = false;
		focused->want_ring = false;
		focused->tgt_x = box.x + box.width / 2.0;
		focused->tgt_y = box.y + box.height / 2.0;
		focused->tgt_scale = 1.0;
		focused->tgt_opacity = 1.0;
		if (focused->scene_tree != NULL) {
			wlr_scene_node_set_enabled(&focused->scene_tree->node, true);
		}
	}

	int i = 0;
	wl_list_for_each (view, &server->views, link) {
		if (view == server->focused || !view_is_managed(view) || !view->on_stage) {
			continue;
		}

		if (view->fullscreen) {
			view_set_core(view, g.full.x, g.full.y, g.full.width, g.full.height, false);
			if (view->scene_tree != NULL) {
				wlr_scene_node_set_enabled(&view->scene_tree->node, true);
			}
			view->in_ring = false;
			view->want_ring = false;
			view->tgt_x = g.full.x + g.full.width / 2.0;
			view->tgt_y = g.full.y + g.full.height / 2.0;
			view->tgt_scale = 1.0;
			view->tgt_opacity = 1.0;
			continue;
		}

		if (server->focus_mode) {
			/* Fade out in place: do not disturb the ring. */
			view->tgt_x = view->anim_x;
			view->tgt_y = view->anim_y;
			view->tgt_scale = 0.85;
			view->tgt_opacity = 0.0;
			view->want_ring = false;
			continue;
		}

		if (view->floating) {
			struct wlr_box box = view->float_box;
			view_set_core(view, box.x, box.y, box.width, box.height, false);
			if (view->scene_tree != NULL) {
				wlr_scene_node_set_enabled(&view->scene_tree->node, true);
			}
			view->in_ring = false;
			view->want_ring = false;
			view->tgt_x = box.x + box.width / 2.0;
			view->tgt_y = box.y + box.height / 2.0;
			view->tgt_scale = 1.0;
			view->tgt_opacity = 1.0;
			continue;
		}

		view_set_core(view, g.core.x, g.core.y, g.core.width, g.core.height, false);
		if (view->scene_tree != NULL) {
			wlr_scene_node_set_enabled(&view->scene_tree->node, true);
		}

		if (i >= nring) {
			/* Fade out in place: do not disturb the ring. */
			view->tgt_x = view->anim_x;
			view->tgt_y = view->anim_y;
			view->tgt_scale = 0.85;
			view->tgt_opacity = 0.0;
			view->want_ring = false;
			continue;
		}

		double base = M_PI_2 - i * step;
		double tgt = base;
		while (tgt - view->anim_angle > M_PI) {
			tgt -= 2.0 * M_PI;
		}
		while (tgt - view->anim_angle < -M_PI) {
			tgt += 2.0 * M_PI;
		}

		view->tgt_angle = tgt;
		view->tgt_x = g.cx + g.ea * cos(tgt);
		view->tgt_y = g.cy + g.eb * sin(tgt);
		view->want_ring = true;

		double depth = (sin(tgt) + 1.0) / 2.0; /* 0 = far, 1 = front */
		view->tgt_scale = ORBIT_SAT_SCALE_MIN + (ORBIT_SAT_SCALE_MAX - ORBIT_SAT_SCALE_MIN) * depth;
		view->tgt_opacity = ORBIT_OPACITY_MIN + (1.0 - ORBIT_OPACITY_MIN) * depth;
		i++;
	}

	orbit_update_z(server);
	orbit_kick(server);
	ipc_broadcast(server);
}

void
orbit_focus(struct ox_server *server, struct ox_view *view)
{
	if (view == NULL) {
		return;
	}

	if (server->views.next != &view->link) {
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
	}
	server->focused = view;
	orbit_arrange(server);
}

void
orbit_cycle(struct ox_server *server, int dir)
{
	struct ox_view *view;
	int count = 0;
	wl_list_for_each (view, &server->views, link) {
		count++;
	}
	if (count == 0) {
		return;
	}

	struct wl_list *cur = (server->focused != NULL) ? &server->focused->link : &server->views;
	struct ox_view *candidate = NULL;

	for (int guard = 0; guard < count + 1; guard++) {
		struct wl_list *link = (dir >= 0) ? cur->next : cur->prev;
		if (link == &server->views) {
			link = (dir >= 0) ? server->views.next : server->views.prev;
		}
		if (link == &server->views) {
			return;
		}
		candidate = wl_container_of(link, candidate, link);
		cur = link;
		if (candidate == server->focused) {
			break;
		}
		if (view_is_managed(candidate)) {
			seat_set_focus(server->seat, candidate);
			return;
		}
	}
}

void
orbit_toggle_focus_mode(struct ox_server *server)
{
	server->focus_mode = !server->focus_mode;
	if (server->focus_mode) {
		server->tile_mode = false;
	}
	orbit_arrange(server);
}

void
orbit_toggle_tile_mode(struct ox_server *server)
{
	server->tile_mode = !server->tile_mode;
	if (server->tile_mode) {
		server->focus_mode = false;
	}
	orbit_arrange(server);
}

bool
orbit_view_is_tiled(struct ox_view *view)
{
	return view_is_managed(view) && view->on_stage && !view->floating && !view->fullscreen;
}

void
orbit_float_begin(struct ox_view *view, struct wlr_box box)
{
	if (view == NULL || view->scene_tree == NULL || box.width <= 0 || box.height <= 0) {
		return;
	}

	view->floating = true;
	view->float_box = box;
	view->in_ring = false;
	view->tgt_x = box.x + box.width / 2.0;
	view->tgt_y = box.y + box.height / 2.0;
	view->tgt_scale = 1.0;
	view->tgt_opacity = 1.0;
	/* A grab may start on a miniature: jump to the real size at once so
	 * that the drag feels immediate. */
	view->anim_x = view->tgt_x;
	view->anim_y = view->tgt_y;
	view->anim_scale = 1.0;
	view->anim_opacity = 1.0;
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	view_set_core(view, box.x, box.y, box.width, box.height, false);
	orbit_apply(view);
}

void
orbit_float_update(struct ox_view *view, struct wlr_box box)
{
	if (view == NULL || view->scene_tree == NULL || box.width <= 0 || box.height <= 0) {
		return;
	}

	view->floating = true;
	view->float_box = box;
	view->in_ring = false;
	view->tgt_x = box.x + box.width / 2.0;
	view->tgt_y = box.y + box.height / 2.0;
	view->tgt_scale = 1.0;
	view->tgt_opacity = 1.0;
	view->anim_x = view->tgt_x;
	view->anim_y = view->tgt_y;
	view->anim_scale = 1.0;
	view->anim_opacity = 1.0;
	view_set_core(view, box.x, box.y, box.width, box.height, false);
	orbit_apply(view);
}

void
orbit_float_end(struct ox_view *view)
{
	if (view == NULL) {
		return;
	}
	orbit_arrange(view->server);
}

void
orbit_toggle_floating(struct ox_server *server)
{
	struct ox_view *view = server->focused;
	if (view == NULL || !view_is_managed(view)) {
		return;
	}

	if (view->floating) {
		view->floating = false;
	} else {
		int w = view->conf_w > 0 ? view->conf_w : server->core_box.width;
		int h = view->conf_h > 0 ? view->conf_h : server->core_box.height;
		struct wlr_box box = {
			.x = (int) lround(view->tgt_x - w / 2.0),
			.y = (int) lround(view->tgt_y - h / 2.0),
			.width = w,
			.height = h,
		};
		orbit_float_begin(view, box);
	}
	orbit_arrange(server);
}

void
orbit_view_commit(struct ox_view *view)
{
	if (view->scene_tree == NULL || !view->on_stage) {
		return;
	}
	if (view->anim_scale < 0.995 || view->anim_opacity < 0.995) {
		orbit_apply(view);
	}
}
