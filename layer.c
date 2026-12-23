/*
 * Oxide: A Wayland kiosk.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "layer.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "view.h"

#define OX_LAYER_SHELL_VERSION 4

static struct wlr_output *
default_output(struct ox_server *server)
{
	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		if (output->wlr_output->enabled) {
			return output->wlr_output;
		}
	}
	wl_list_for_each (output, &server->outputs, link) {
		return output->wlr_output;
	}
	return NULL;
}

static struct wlr_scene_tree *
tree_for_layer(struct ox_server *server, enum zwlr_layer_shell_v1_layer layer)
{
	switch (layer) {
	case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
		return server->layer_background_tree;
	case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
		return server->layer_bottom_tree;
	case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
		return server->layer_top_tree;
	case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
		return server->layer_overlay_tree;
	}
	return server->layer_top_tree;
}

/* Reconfigure all layer surfaces, then shrink the usable box by the
 * exclusive zones.  The Sitoa model uses the first enabled output. */
void
layer_arrange(struct ox_server *server)
{
	if (server->output_layout == NULL) {
		return;
	}

	struct wlr_box primary = {0};
	bool have_primary = false;

	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		if (!output->wlr_output->enabled) {
			continue;
		}

		struct wlr_box full;
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &full);
		struct wlr_box usable = full;

		for (int layer = (int) ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
		     layer <= (int) ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; layer++) {
			struct ox_layer_surface *ls;
			wl_list_for_each (ls, &server->layers, link) {
				if (ls->layer_surface == NULL || ls->scene == NULL) {
					continue;
				}
				if (ls->layer_surface->output != output->wlr_output) {
					continue;
				}
				if ((int) ls->layer_surface->current.layer != layer) {
					continue;
				}
				if (!ls->layer_surface->initialized && !ls->layer_surface->initial_commit) {
					continue;
				}

				if (ls->layer_surface->surface->mapped) {
					wlr_scene_layer_surface_v1_configure(ls->scene, &full, &usable);
				} else {
					/* Position it, but do not reserve space for
					 * a surface that is not shown. */
					struct wlr_box scratch = full;
					wlr_scene_layer_surface_v1_configure(ls->scene, &full, &scratch);
				}
			}
		}

		if (!have_primary && usable.width > 0 && usable.height > 0) {
			primary = usable;
			have_primary = true;
		}
	}

	if (!have_primary) {
		return;
	}

	if (primary.x != server->usable_box.x || primary.y != server->usable_box.y ||
	    primary.width != server->usable_box.width || primary.height != server->usable_box.height) {
		wlr_log(WLR_DEBUG, "usable area: %dx%d at %d,%d", primary.width, primary.height, primary.x,
			primary.y);
	}

	server->usable_box = primary;
	view_position_all(server);
}

static bool
layer_state_changed(struct ox_layer_surface *ls)
{
	struct wlr_layer_surface_v1_state *state = &ls->layer_surface->current;

	return state->exclusive_zone != ls->last_exclusive ||
	       state->anchor != ls->last_anchor ||
	       state->desired_width != ls->last_desired_width ||
	       state->desired_height != ls->last_desired_height ||
	       state->margin.top != ls->last_margin_top ||
	       state->margin.right != ls->last_margin_right ||
	       state->margin.bottom != ls->last_margin_bottom ||
	       state->margin.left != ls->last_margin_left ||
	       state->layer != ls->last_layer;
}

static void
layer_state_save(struct ox_layer_surface *ls)
{
	struct wlr_layer_surface_v1_state *state = &ls->layer_surface->current;

	ls->last_exclusive = state->exclusive_zone;
	ls->last_anchor = state->anchor;
	ls->last_desired_width = state->desired_width;
	ls->last_desired_height = state->desired_height;
	ls->last_margin_top = state->margin.top;
	ls->last_margin_right = state->margin.right;
	ls->last_margin_bottom = state->margin.bottom;
	ls->last_margin_left = state->margin.left;
	ls->last_layer = state->layer;
}

static void
layer_surface_destroy(struct wl_listener *listener, void *data)
{
	struct ox_layer_surface *ls = wl_container_of(listener, ls, destroy);
	struct ox_server *server = ls->server;

	if (ls->layer_surface != NULL && server->seat != NULL &&
	    server->seat->seat->keyboard_state.focused_surface == ls->layer_surface->surface) {
		seat_restore_view_focus(server->seat);
	}

	wl_list_remove(&ls->destroy.link);
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->unmap.link);
	wl_list_remove(&ls->commit.link);
	wl_list_remove(&ls->link);

	if (ls->layer_surface != NULL) {
		ls->layer_surface->data = NULL;
	}
	free(ls);

	layer_arrange(server);
	ipc_broadcast(server);
}

static void
layer_surface_map(struct wl_listener *listener, void *data)
{
	struct ox_layer_surface *ls = wl_container_of(listener, ls, map);
	ls->mapped = true;

	wlr_log(WLR_DEBUG, "layer surface '%s' mapped: layer=%d exclusive=%d keyboard=%d",
		ls->layer_surface->namespace != NULL ? ls->layer_surface->namespace : "?", ls->layer,
		ls->layer_surface->current.exclusive_zone, ls->layer_surface->current.keyboard_interactive);

	if (ls->layer_surface->current.keyboard_interactive ==
	    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
		seat_focus_layer(ls->server->seat, ls->layer_surface);
	}

	layer_arrange(ls->server);
}

static void
layer_surface_unmap(struct wl_listener *listener, void *data)
{
	struct ox_layer_surface *ls = wl_container_of(listener, ls, unmap);
	struct ox_server *server = ls->server;

	ls->mapped = false;

	if (server->seat != NULL &&
	    server->seat->seat->keyboard_state.focused_surface == ls->layer_surface->surface) {
		seat_restore_view_focus(server->seat);
	}

	layer_arrange(server);
}

static void
layer_surface_commit(struct wl_listener *listener, void *data)
{
	struct ox_layer_surface *ls = wl_container_of(listener, ls, commit);
	struct wlr_layer_surface_v1 *layer_surface = ls->layer_surface;
	if (layer_surface == NULL) {
		return;
	}

	bool initial = layer_surface->initial_commit;
	if (!initial && !layer_state_changed(ls)) {
		return;
	}

	enum zwlr_layer_shell_v1_layer layer = layer_surface->current.layer;
	if (layer != ls->layer) {
		ls->layer = layer;
		if (ls->scene != NULL) {
			wlr_scene_node_reparent(&ls->scene->tree->node, tree_for_layer(ls->server, layer));
		}
	}

	layer_state_save(ls);
	layer_arrange(ls->server);
}

static void
handle_new_layer_surface(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, new_layer_surface);
	struct wlr_layer_surface_v1 *layer_surface = data;

	if (layer_surface->output == NULL) {
		layer_surface->output = default_output(server);
	}
	if (layer_surface->output == NULL) {
		wlr_log(WLR_ERROR, "Layer surface without an output");
		wlr_layer_surface_v1_destroy(layer_surface);
		return;
	}

	struct ox_layer_surface *ls = calloc(1, sizeof(*ls));
	if (ls == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate a layer surface");
		wlr_layer_surface_v1_destroy(layer_surface);
		return;
	}

	ls->server = server;
	ls->layer_surface = layer_surface;
	ls->layer = layer_surface->current.layer;
	wlr_log(WLR_DEBUG, "new layer surface '%s' (layer %d)",
		layer_surface->namespace != NULL ? layer_surface->namespace : "?", ls->layer);

	struct wlr_scene_tree *tree = tree_for_layer(server, ls->layer);
	if (tree == NULL) {
		free(ls);
		wlr_layer_surface_v1_destroy(layer_surface);
		return;
	}

	ls->scene = wlr_scene_layer_surface_v1_create(tree, layer_surface);
	if (ls->scene == NULL) {
		wlr_log(WLR_ERROR, "Failed to create the layer scene tree");
		free(ls);
		wlr_layer_surface_v1_destroy(layer_surface);
		return;
	}

	layer_surface->data = ls;

	ls->destroy.notify = layer_surface_destroy;
	wl_signal_add(&layer_surface->events.destroy, &ls->destroy);
	ls->map.notify = layer_surface_map;
	wl_signal_add(&layer_surface->surface->events.map, &ls->map);
	ls->unmap.notify = layer_surface_unmap;
	wl_signal_add(&layer_surface->surface->events.unmap, &ls->unmap);
	ls->commit.notify = layer_surface_commit;
	wl_signal_add(&layer_surface->surface->events.commit, &ls->commit);

	wl_list_insert(&server->layers, &ls->link);
}

struct ox_layer_surface *
layer_surface_at(struct ox_server *server, double lx, double ly, struct wlr_surface **surface, double *sx, double *sy,
		 struct wlr_scene_node **scene_node)
{
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}

	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
	if (scene_surface == NULL) {
		return NULL;
	}

	struct ox_layer_surface *ls;
	wl_list_for_each (ls, &server->layers, link) {
		if (ls->scene == NULL || ls->layer_surface == NULL) {
			continue;
		}
		struct wlr_scene_node *ancestor = node;
		while (ancestor != NULL) {
			if (ancestor == &ls->scene->tree->node) {
				*surface = scene_surface->surface;
				if (scene_node != NULL) {
					*scene_node = node;
				}
				return ls;
			}
			ancestor = ancestor->parent != NULL ? &ancestor->parent->node : NULL;
		}
	}

	return NULL;
}

bool
layer_init(struct ox_server *server)
{
	wl_list_init(&server->layers);

	server->layer_shell = wlr_layer_shell_v1_create(server->wl_display, OX_LAYER_SHELL_VERSION);
	if (server->layer_shell == NULL) {
		wlr_log(WLR_ERROR, "Unable to create the layer shell");
		return false;
	}

	server->new_layer_surface.notify = handle_new_layer_surface;
	wl_signal_add(&server->layer_shell->events.new_surface, &server->new_layer_surface);

	return true;
}

void
layer_destroy(struct ox_server *server)
{
	if (server->layer_shell != NULL) {
		wl_list_remove(&server->new_layer_surface.link);
		server->layer_shell = NULL;
	}

	if (server->layers.next == NULL) {
		/* layer_init() never ran (early startup failure). */
		return;
	}

	struct ox_layer_surface *ls, *tmp;
	wl_list_for_each_safe (ls, tmp, &server->layers, link) {
		wl_list_remove(&ls->destroy.link);
		wl_list_remove(&ls->map.link);
		wl_list_remove(&ls->unmap.link);
		wl_list_remove(&ls->commit.link);
		wl_list_remove(&ls->link);
		free(ls);
	}
}
