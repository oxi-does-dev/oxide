#ifndef OX_SERVER_H
#define OX_SERVER_H

#include "config.h"

#include <time.h>
#include <wayland-server-core.h>
#include <wlr/config.h>
#include <wlr/types/wlr_drm_lease_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#if OXIDE_HAS_XWAYLAND
#include <wlr/xwayland.h>
#endif

enum ox_multi_output_mode {
	OXIDE_MULTI_OUTPUT_MODE_EXTEND,
	OXIDE_MULTI_OUTPUT_MODE_LAST,
};

struct ox_view;

struct ox_server {
	struct wl_display *wl_display;
	struct wl_list views; // ox_view::link

	/* Layer shell (see layer.c). */
	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_list layers; // ox_layer_surface::link
	struct wl_listener new_layer_surface;
	struct wlr_scene_tree *layer_background_tree;
	struct wlr_scene_tree *layer_bottom_tree;
	struct wlr_scene_tree *layer_top_tree;
	struct wlr_scene_tree *layer_overlay_tree;

	/* Sitoa window model (see sitoa.c): the cassette strip. */
	struct wlr_scene_tree *window_tree;
	struct wlr_scene_tree *fullscreen_tree;
	struct ox_view *focused;
	struct wl_list strip; // ox_view::strip_link, creation order
	/* Current horizontal scroll of the strip in layout pixels. */
	double strip_offset;
	struct wl_event_source *strip_timer;
	/* Super+Alt+Z armed "assign a combo" mode. */
	bool assign_armed;
	struct ox_view *assign_view;
	struct wl_event_source *assign_timer;
	bool overview;
	struct ox_view *overview_sel;
	/* Thumbnail under the cursor in the overview, and the wall-clock ms
	 * of its first hover frame: activation needs a short dwell on the
	 * same thumbnail, so twitching across gaps does not close the grid. */
	struct ox_view *overview_hover_target;
	uint32_t overview_hover_since;
	double axis_accum;
	struct wlr_box usable_box;
	/* Next id handed out to a cassette frame (see view::frame_id). */
	uint32_t next_frame_id;

	/* Integrated shell (see rocksy.c): quickshell as a tracked child,
	 * respawned on exit with a backoff. */
	pid_t shell_pid;
	struct wl_event_source *shell_sigchld;
	struct wl_event_source *shell_respawn_timer;
	struct timespec shell_started;
	int shell_backoff;
	bool shell_stopping;

	/* IPC: `oxide msg` (see ipc.c). */
	struct wl_event_source *ipc_source;
	struct wl_list ipc_clients;
	char ipc_path[108];
	char layout_name[32];
	bool layout_valid;
	uint32_t next_view_id;

	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_session *session;
	struct wl_listener display_destroy;

	struct ox_seat *seat;
	struct wlr_idle_notifier_v1 *idle;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit_v1;
	struct wl_listener new_idle_inhibitor_v1;
	struct wl_list inhibitors;

	enum ox_multi_output_mode output_mode;
	struct wlr_output_layout *output_layout;
	struct wlr_scene_output_layout *scene_output_layout;

	struct wlr_scene *scene;
	/* Includes disabled outputs; depending on the output_mode
	 * some outputs may be disabled. */
	struct wl_list outputs; // ox_output::link
	struct wl_listener new_output;
	struct wl_listener output_layout_change;

	struct wl_listener xdg_toplevel_decoration;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;

	struct wl_listener new_virtual_keyboard;
	struct wl_listener new_virtual_pointer;
#if OXIDE_HAS_XWAYLAND
	struct wl_listener new_xwayland_surface;
#endif
	struct wlr_output_manager_v1 *output_manager_v1;
	struct wl_listener output_manager_apply;
	struct wl_listener output_manager_test;

#if WLR_HAS_DRM_BACKEND
	struct wlr_drm_lease_v1_manager *drm_lease_v1;
	struct wl_listener drm_lease_request;
#endif

	struct wlr_relative_pointer_manager_v1 *relative_pointer_manager;

	struct wlr_foreign_toplevel_manager_v1 *foreign_toplevel_manager;

	struct wlr_xcursor_manager *xcursor_manager;

	struct wlr_cursor_shape_manager_v1 *cursor_shape_manager_v1;
	struct wl_listener cursor_shape_manager_set_shape;

	bool xdg_decoration;
	bool allow_vt_switch;
	bool enable_xwayland;
	bool return_app_code;
	bool terminated;

	/* Pointer acceleration for libinput devices, set from the command
	 * line. accel_profile is a libinput accel profile; it stays at
	 * LIBINPUT_CONFIG_ACCEL_PROFILE_NONE (0) when unset. */
	double accel_speed;
	bool accel_speed_set;
	int accel_profile;

	enum wlr_log_importance log_level;
};

void server_terminate(struct ox_server *server);

#endif
