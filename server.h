#ifndef OX_SERVER_H
#define OX_SERVER_H

#include "config.h"
#include "settings.h"

#include <ctype.h>
#include <wayland-server-core.h>
#include <wlr/config.h>
#include <wlr/util/box.h>
#include <wlr/types/wlr_drm_lease_v1.h>

/* Runtime settings and workspace count live in settings.h: the tiler sizes
 * its per-workspace focus table for the maximum and honours the configured
 * count from |settings.workspaces|. */

/* One window of the saved session (see tile.c and suspend.c).  On a
 * normal start it is drawn as a clickable stand-in; after a live reload
 * the app is respawned and the new client consumes the entry by app id. */
struct ox_restore_entry {
	char app_id[96];
	char title[128];
	int workspace;         /* 0-based workspace */
	bool floating;
	bool fullscreen;
	bool focused;
	struct wlr_box box;    /* last frame geometry (float box for floats) */
	bool used;
	/* Suspended-window stand-in drawn by suspend.c. */
	bool launching;
	struct wlr_scene_tree *suspend_tree;
	struct wlr_scene_buffer *suspend_buffer;
	struct wlr_scene_rect *suspend_border;
};

#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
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
struct wlr_server_decoration_manager;

struct ox_server {
	struct wl_display *wl_display;
	struct wl_list views; // ox_view::link

	/* Every tunable (config file + OXIDE_* overrides), loaded once in
	 * main().  Subsystems read it instead of calling getenv(). */
	struct ox_settings settings;

	/* Saved session (see tile.c): loaded on every start and either shown
	 * as stand-ins or respawned after a live reload. */
	struct ox_restore_entry *restore;
	int restore_n;
	int restore_cap;

	/* Отложенный фокус ресторнутого окна: применяется в view_map
	 * ПОСЛЕ wl_list_insert (иначе wl_list_remove по не-вставленному
	 * view = segfault в libwayland-server). */
	struct ox_view *restore_focus;

	/* Live reload (Super+Alt+R): the old instance shuts down cleanly,
	 * then main() re-execs |exe_path| with the original arguments.  A
	 * TTY instance must drop WAYLAND_DISPLAY/DISPLAY inherited from
	 * itself, otherwise wlroots picks the Wayland backend, finds our own
	 * stale socket already gone and dies. */
	bool started_nested;
	bool reload_pending;
	char exe_path[4096];

	/* Proxy mode (OXIDE_BACKEND_SOCKET): oxide слушает только приватный
	 * backend-сокет, клиенты ходят через oxide-proxy на публичном
	 * (OXIDE_PUBLIC_DISPLAY). Сессию при этом не сохраняем и не
	 * спавним заново: клиентов держит прокси через reload/exec. */
	bool proxy_mode;
	char backend_socket[256];
	char public_display[64];

	/* Layer shell (see layer.c). */
	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_list layers; // ox_layer_surface::link
	struct wl_listener new_layer_surface;
	struct wlr_scene_tree *layer_background_tree;
	struct wlr_scene_tree *layer_bottom_tree;
	struct wlr_scene_tree *layer_top_tree;
	struct wlr_scene_tree *layer_overlay_tree;

	/* Master-stack tiler (see tile.c).  Tiled windows live in |tiles| in
	 * layout order: the first window of a workspace is the master, the
	 * rest form the stack.  Floating and fullscreen windows stay in
	 * |views| only. */
	struct wlr_scene_tree *window_tree;
	struct wlr_scene_tree *float_tree;
	struct wlr_scene_tree *suspend_tree; /* saved windows, see suspend.c */
	struct wlr_scene_tree *fullscreen_tree;
	int suspend_focus;                   /* index into |restore|, -1 = none */
	bool suspend_animating;
	struct ox_view *focused;
	struct wl_list tiles; // ox_view::tile_link, master first
	/* Last focused window per workspace, restored on Super+1..9.  Sized
	 * for the maximum; only the first settings.workspaces entries are
	 * meaningful. */
	struct ox_view *ws_focus[OX_WORKSPACES_MAX];
	int workspace;         /* current workspace, 0-based */
	double master_ratio;   /* master column width, 0.15 .. 0.85 */
	struct wlr_box usable_box;
	/* Accumulator for Super+scroll workspace switching (see seat.c). */
	double axis_accum;
	uint32_t axis_time; /* time_msec of the last axis event */

	/* Workspace switch slide animation (see tile.c).  While it runs,
	 * the outgoing workspace slides out and the incoming one slides in;
	 * both keep their layout boxes and are drawn with an offset. */
	struct wl_event_source *anim_timer;
	bool anim_active;
	int anim_old_ws;       /* workspace sliding out, -1 when idle */
	int anim_dir;          /* +1 next workspace, -1 previous */
	int anim_width;        /* slide distance, pixels */
	int anim_ms;           /* duration; 0 disables the animation */
	double anim_start_ms;  /* CLOCK_MONOTONIC, milliseconds */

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
	struct wlr_pointer_constraints_v1 *pointer_constraints;
	struct wl_listener new_pointer_constraint;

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

	/* Command-line overrides (-a/-A/-m/-d/-D/-s/-x).  They win over the
	 * config file at startup and are re-applied on a config reload, so
	 * editing the file does not silently drop the launcher's flags. */
	bool accel_speed_cli_set;
	bool accel_profile_cli_set;
	bool output_mode_cli_set;
	bool xdg_decoration_cli_set;
	bool log_level_cli_set;
	bool vt_switch_cli_set;
	bool xwayland_cli_set;
	struct wlr_server_decoration_manager *server_decoration_manager;

	enum wlr_log_importance log_level;
};

void server_terminate(struct ox_server *server);

/* Push the current settings into every subsystem (tile, seat, outputs,
 * decorations, logging).  Command-line overrides still win. */
void server_apply_settings(struct ox_server *server);

/* Re-read the config file and apply it live.  A few things (XWayland,
 * cursor theme) can only take effect at the next full restart and are
 * logged as such. */
bool server_reload_config(struct ox_server *server);

#endif
