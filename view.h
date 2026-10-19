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
	struct wlr_scene_tree *scene_tree;

	/* The view has a position in layout coordinates. */
	int lx, ly;

	/* Orbit animation state; positions are window centres in layout
	 * coordinates. */
	double anim_x, anim_y;
	double anim_scale, anim_opacity;
	double tgt_x, tgt_y;
	double tgt_scale, tgt_opacity;
	double anim_angle, tgt_angle;
	bool in_ring;
	bool want_ring;
	bool on_stage;
	bool fullscreen;
	/* Freely placed by the user (mouse move/resize): the view keeps its
	 * own box instead of following the orbit ring or the tile grid. */
	bool floating;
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
void view_set_core(struct ox_view *view, int x, int y, int width, int height, bool maximized);
void view_position(struct ox_view *view);
void view_position_all(struct ox_server *server);
void view_unmap(struct ox_view *view);
void view_map(struct ox_view *view, struct wlr_surface *surface);
void view_destroy(struct ox_view *view);
void view_init(struct ox_view *view, struct ox_server *server, enum ox_view_type type, const struct ox_view_impl *impl);

struct ox_view *view_from_wlr_surface(struct wlr_surface *surface);

#endif
