#ifndef OX_VIEW_H
#define OX_VIEW_H

#include "config.h"

#include <stdbool.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#if OXIDE_HAS_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "server.h"

enum ox_view_type {
	OXIDE_XDG_SHELL_VIEW,
#if OXIDE_HAS_XWAYLAND
	OXIDE_XWAYLAND_VIEW,
#endif
};

struct ox_view {
	struct ox_server *server;
	struct wl_list link; // server::views
	uint32_t id;
	struct wlr_surface *wlr_surface;
	/* Container node: holds the border rect and the surface subtree, so a
	 * window can move as one piece.  node.data points at the view. */
	struct wlr_scene_tree *scene_tree;
	struct wlr_scene_tree *surface_tree;
	struct wlr_scene_rect *border;

	/* The view has a position in layout coordinates. */
	int lx, ly;

	/* Master-stack state (see tile.c). */
	struct wl_list tile_link; // server::tiles, master first
	int workspace;            /* 0-based, one per Super+1..9 */
	bool on_stage;
	bool fullscreen;
	/* User-toggled maximize (Super+Alt+F): the window occupies the whole
	 * usable area (panels stay visible, unlike fullscreen) until toggled
	 * off, floated, tiled back or dragged.  Distinct from conf_max, which
	 * is only the maximized state last told to the client. */
	bool maximized;
	/* Freely placed by the user (mouse move/resize): the view keeps its
	 * own box instead of taking a slot in the master/stack layout. */
	bool floating;
	/* Плавающее окно ждёт натуральный размер клиента (геометрия на
	 * карте была пустой — не загоняли его в fallback-бокс configure'м). */
	bool float_adopt;
	struct wlr_box float_box;

	int conf_w, conf_h;
	bool conf_max;
	struct wl_listener surface_commit;

	enum ox_view_type type;
	const struct ox_view_impl *impl;

	struct wlr_foreign_toplevel_handle_v1 *foreign_toplevel_handle;
	struct wl_listener request_activate;
	struct wl_listener request_close;
};

struct ox_view_impl {
	char *(*get_title)(struct ox_view *view);
	void (*get_geometry)(struct ox_view *view, int *width_out, int *height_out);
	bool (*is_primary)(struct ox_view *view);
	bool (*is_transient_for)(struct ox_view *child, struct ox_view *parent);
	void (*activate)(struct ox_view *view, bool activate);
	void (*maximize)(struct ox_view *view, int output_width, int output_height);
	void (*resize)(struct ox_view *view, int width, int height);
	void (*set_fullscreen)(struct ox_view *view, bool fullscreen);
	void (*close)(struct ox_view *view);
	void (*destroy)(struct ox_view *view);
};

char *view_get_title(struct ox_view *view);
char *view_get_app_id(struct ox_view *view);
void view_update_metadata(struct ox_view *view);
bool view_is_primary(struct ox_view *view);
bool view_is_transient_for(struct ox_view *child, struct ox_view *parent);
bool view_is_managed(struct ox_view *view);
void view_activate(struct ox_view *view, bool activate);
void view_resize(struct ox_view *view, int width, int height);
void view_set_fullscreen(struct ox_view *view, bool fullscreen);
void view_set_core(struct ox_view *view, int x, int y, int width, int height, bool maximized);
void view_position(struct ox_view *view);
void view_position_all(struct ox_server *server);
void view_unmap(struct ox_view *view);
void view_map(struct ox_view *view, struct wlr_surface *surface);
void view_destroy(struct ox_view *view);
void view_init(struct ox_view *view, struct ox_server *server, enum ox_view_type type, const struct ox_view_impl *impl);

struct ox_view *view_from_wlr_surface(struct wlr_surface *surface);

#endif
