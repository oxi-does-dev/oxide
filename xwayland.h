#ifndef OX_XWAYLAND_H
#define OX_XWAYLAND_H

#include <wayland-server-core.h>
#include <wlr/xwayland.h>

#include "view.h"

struct ox_xwayland_view {
	struct ox_view view;
	struct wlr_xwayland_surface *xwayland_surface;
	struct wl_listener destroy;
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener unmap;
	struct wl_listener map;
	struct wl_listener request_fullscreen;
	struct wl_listener set_title;
	struct wl_listener set_class;
};

struct ox_xwayland_view *xwayland_view_from_view(struct ox_view *view);
bool xwayland_view_should_manage(struct ox_view *view);
void handle_xwayland_surface_new(struct wl_listener *listener, void *data);

#endif
