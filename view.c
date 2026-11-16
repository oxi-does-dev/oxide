/*
 * Oxide: A Wayland kiosk.
 *
 * Copyright (C) 2018-2021 Jente Hidskes
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include "sitoa.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "view.h"
#include "xdg_shell.h"
#if OXIDE_HAS_XWAYLAND
#include "xwayland.h"
#endif

char *
view_get_title(struct ox_view *view)
{
	const char *title = view->impl->get_title(view);
	if (!title) {
		return NULL;
	}
	return strndup(title, strlen(title));
}

char *
view_get_app_id(struct ox_view *view)
{
	const char *app_id = NULL;

	if (view->type == OXIDE_XDG_SHELL_VIEW) {
		struct ox_xdg_shell_view *xdg_shell_view = (struct ox_xdg_shell_view *) view;
		app_id = xdg_shell_view->xdg_toplevel->app_id;
	}
#if OXIDE_HAS_XWAYLAND
	else if (view->type == OXIDE_XWAYLAND_VIEW) {
		struct ox_xwayland_view *xwayland_view = (struct ox_xwayland_view *) view;
		app_id = xwayland_view->xwayland_surface->class;
	}
#endif
	if (app_id == NULL) {
		return NULL;
	}
	return strndup(app_id, strlen(app_id));
}

void
view_update_metadata(struct ox_view *view)
{
	if (view->foreign_toplevel_handle == NULL) {
		return;
	}

	char *title = view_get_title(view);
	char *app_id = view_get_app_id(view);

	wlr_foreign_toplevel_handle_v1_set_title(view->foreign_toplevel_handle,
						 title != NULL ? title : "");
	wlr_foreign_toplevel_handle_v1_set_app_id(view->foreign_toplevel_handle,
						  app_id != NULL ? app_id : "");

	free(title);
	free(app_id);
}

bool
view_is_primary(struct ox_view *view)
{
	return view->impl->is_primary(view);
}

bool
view_is_transient_for(struct ox_view *child, struct ox_view *parent)
{
	return child->impl->is_transient_for(child, parent);
}

bool
view_is_managed(struct ox_view *view)
{
#if OXIDE_HAS_XWAYLAND
	if (view->type == OXIDE_XWAYLAND_VIEW) {
		return xwayland_view_should_manage(view);
	}
#endif
	return true;
}

void
view_activate(struct ox_view *view, bool activate)
{
	view->impl->activate(view, activate);
	if (view->foreign_toplevel_handle != NULL) {
		wlr_foreign_toplevel_handle_v1_set_activated(view->foreign_toplevel_handle, activate);
	}
}

void
view_resize(struct ox_view *view, int width, int height)
{
	if (view->impl->resize != NULL) {
		view->impl->resize(view, width, height);
	} else {
		view->impl->maximize(view, width, height);
	}
}

/* Configure the view to a rectangle.  Sitoa sizes every managed window to
 * the usable area (or its floating/fullscreen box); the overview grid only
 * scales the scene, it does not reconfigure clients.  Repeated identical
 * configures are suppressed, so this is cheap to call from the layout code. */
void
view_set_core(struct ox_view *view, int x, int y, int width, int height, bool maximized)
{
	if (width <= 0 || height <= 0) {
		return;
	}

	view->lx = x;
	view->ly = y;

	if (view->conf_w == width && view->conf_h == height && view->conf_max == maximized) {
		return;
	}

	view->conf_w = width;
	view->conf_h = height;
	view->conf_max = maximized;

	if (maximized) {
		view->impl->maximize(view, width, height);
	} else {
		view_resize(view, width, height);
	}
}

void
view_set_fullscreen(struct ox_view *view, bool fullscreen)
{
	if (view->fullscreen == fullscreen) {
		return;
	}

	view->fullscreen = fullscreen;
	if (view->impl->set_fullscreen != NULL) {
		view->impl->set_fullscreen(view, fullscreen);
	}
	if (view->foreign_toplevel_handle != NULL) {
		wlr_foreign_toplevel_handle_v1_set_fullscreen(view->foreign_toplevel_handle, fullscreen);
	}
	sitoa_arrange(view->server);
}

void
view_position(struct ox_view *view)
{
	sitoa_place_view(view);
}

void
view_position_all(struct ox_server *server)
{
	sitoa_arrange(server);
}

static void
handle_view_surface_commit(struct wl_listener *listener, void *data)
{
	struct ox_view *view = wl_container_of(listener, view, surface_commit);
	sitoa_view_commit(view);
}

void
view_unmap(struct ox_view *view)
{
	struct ox_server *server = view->server;

	seat_cancel_grab(server->seat, view);

	wl_list_remove(&view->link);

	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->request_close.link);
	wlr_foreign_toplevel_handle_v1_destroy(view->foreign_toplevel_handle);
	view->foreign_toplevel_handle = NULL;

	if (view->wlr_surface != NULL) {
		wl_list_remove(&view->surface_commit.link);
		view->wlr_surface->data = NULL;
		view->wlr_surface = NULL;
	}

	if (view->scene_tree != NULL) {
		wlr_scene_node_destroy(&view->scene_tree->node);
		view->scene_tree = NULL;
	}

	view->on_stage = false;
	sitoa_view_unmapped(view);

	if (server->focused == view) {
		server->focused = NULL;
	}

	sitoa_arrange(server);
}

void
handle_surface_request_activate(struct wl_listener *listener, void *data)
{
	struct ox_view *view = wl_container_of(listener, view, request_activate);

	if (view_is_managed(view)) {
		seat_set_focus(view->server->seat, view);
	}
}

void
handle_surface_request_close(struct wl_listener *listener, void *data)
{
	struct ox_view *view = wl_container_of(listener, view, request_close);
	view->impl->close(view);
}

void
view_map(struct ox_view *view, struct wlr_surface *surface)
{
	struct ox_server *server = view->server;
	struct wlr_scene_tree *parent = server->window_tree != NULL ? server->window_tree : &server->scene->tree;

	view->scene_tree = wlr_scene_subsurface_tree_create(parent, surface);
	if (!view->scene_tree) {
		goto fail;
	}
	view->scene_tree->node.data = view;

	view->wlr_surface = surface;
	surface->data = view;

	view->surface_commit.notify = handle_view_surface_commit;
	wl_signal_add(&surface->events.commit, &view->surface_commit);

#if OXIDE_HAS_XWAYLAND
	/* We shouldn't position override-redirect windows. They set
	   their own (x,y) coordinates in handle_wayland_surface_map. */
	if (view->type == OXIDE_XWAYLAND_VIEW && !xwayland_view_should_manage(view)) {
		wlr_scene_node_set_position(&view->scene_tree->node, view->lx, view->ly);
	} else
#endif
	{
		sitoa_view_mapped(view);
	}

	wl_list_insert(&server->views, &view->link);

	if (server->restore_focus == view) {
		server->restore_focus = NULL;
		sitoa_focus(server, view);
	}

	view->foreign_toplevel_handle = wlr_foreign_toplevel_handle_v1_create(server->foreign_toplevel_manager);
	if (!view->foreign_toplevel_handle) {
		goto fail;
	}

	view->request_activate.notify = handle_surface_request_activate;
	wl_signal_add(&view->foreign_toplevel_handle->events.request_activate, &view->request_activate);
	view->request_close.notify = handle_surface_request_close;
	wl_signal_add(&view->foreign_toplevel_handle->events.request_close, &view->request_close);

	view_update_metadata(view);

	seat_set_focus(server->seat, view);
	return;

fail:
	wl_resource_post_no_memory(surface->resource);
}

void
view_destroy(struct ox_view *view)
{
	struct ox_server *server = view->server;

	if (view->wlr_surface != NULL) {
		view_unmap(view);
	}

	view->impl->destroy(view);

	/* Focus the most recent remaining view; the layout is recomputed
	 * afterwards. */
	if (server->focused == view) {
		server->focused = NULL;
	}

	struct ox_view *candidate;
	wl_list_for_each (candidate, &server->views, link) {
		if (view_is_managed(candidate)) {
			seat_set_focus(server->seat, candidate);
			break;
		}
	}

	sitoa_arrange(server);
}

void
view_init(struct ox_view *view, struct ox_server *server, enum ox_view_type type, const struct ox_view_impl *impl)
{
	view->server = server;
	view->type = type;
	view->impl = impl;
	view->id = ++server->next_view_id;
	wl_list_init(&view->strip_link);
	view->frame_id = 0;
	view->slot = 0;
	view->slot_mods = 0;
	view->slot_auto = false;
	view->overview_scale = 1.0;
	view->anim_cur_scale = 1.0;
	view->animating = false;
	view->floating = false;
	view->fullscreen = false;
	view->tile_weight = 1.0;
}

struct ox_view *
view_from_wlr_surface(struct wlr_surface *surface)
{
	assert(surface);
	return surface->data;
}
