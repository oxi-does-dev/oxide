#ifndef OX_XDG_SHELL_H
#define OX_XDG_SHELL_H

#include <wayland-server-core.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "view.h"

struct ox_xdg_shell_view {
	struct ox_view view;
	struct wlr_xdg_toplevel *xdg_toplevel;

	struct wl_listener destroy;
	struct wl_listener commit;
	struct wl_listener unmap;
	struct wl_listener map;
	struct wl_listener request_fullscreen;
	struct wl_listener set_title;
	struct wl_listener set_app_id;
};

struct ox_xdg_decoration {
	struct wlr_xdg_toplevel_decoration_v1 *wlr_decoration;
	struct ox_server *server;
	struct wl_listener destroy;
	struct wl_listener commit;
	struct wl_listener request_mode;
};

struct ox_xdg_popup {
	struct wlr_xdg_popup *xdg_popup;

	struct wl_listener destroy;
	struct wl_listener commit;
	struct wl_listener reposition;
};

void handle_new_xdg_toplevel(struct wl_listener *listener, void *data);
void
handle_new_xdg_popup(struct wl_listener *listener, void *data);

/* App-id окна (NULL, если не xdg): «всегда-плавающие» классы по нему
 * флоатят, не занимая кадр ленты. */
const char *ox_view_app_id(struct ox_view *view);

void handle_xdg_toplevel_decoration(struct wl_listener *listener, void *data);

#endif
