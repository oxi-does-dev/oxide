#ifndef OX_SEAT_H
#define OX_SEAT_H

#include <wayland-server-core.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_seat.h>

#include "server.h"
#include "view.h"

struct wlr_layer_surface_v1;

#define DEFAULT_XCURSOR "left_ptr"
#define XCURSOR_SIZE 24

struct ox_seat {
	struct wlr_seat *seat;
	struct ox_server *server;
	struct wl_listener destroy;

	struct wl_list keyboards;
	struct wl_list keyboard_groups;
	struct wl_list pointers;
	struct wl_list touch;
	struct wl_listener new_input;

	struct wlr_cursor *cursor;
	struct wl_listener cursor_motion_relative;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;

	/* Last known modifier state, for axis-driven window cycling. */
	uint32_t modifiers;
	/* A press on a thumbnail or in the overview is swallowed, and so is
	 * its release. */
	bool swallow_button;
	/* Bare Super tap opens the launcher (driftwm parity).  Any other key
	 * or a pointer button cancels the tap. */
	bool logo_held;
	bool logo_tap;

	/* Super+drag interactive move/resize of a view. */
	enum ox_grab_mode {
		OX_GRAB_NONE,
		OX_GRAB_MOVE,
		OX_GRAB_RESIZE,
		OX_GRAB_TILE_RESIZE,
		OX_GRAB_TILE_MOVE,
	} grab_mode;
	struct ox_view *grab_view;
	uint32_t grab_button;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t grab_edges;
	/* Tile-resize state (OX_GRAB_TILE_RESIZE). */
	struct ox_view *grab_tile_left;
	struct ox_view *grab_tile_right;
	double grab_tile_left_edge;
	double grab_tile_combined;
	double grab_tile_weight_sum;
	/* Tile-move state (OX_GRAB_TILE_MOVE). */
	struct ox_view *grab_tile_moved;
	struct ox_view *grab_tile_last_target;

	int32_t touch_id;
	double touch_lx;
	double touch_ly;
	struct wl_listener touch_down;
	struct wl_listener touch_up;
	struct wl_listener touch_motion;
	struct wl_listener touch_frame;

	struct wl_list drag_icons;
	struct wl_listener request_start_drag;
	struct wl_listener start_drag;

	struct wl_listener request_set_cursor;
	struct wl_listener request_set_selection;
	struct wl_listener request_set_primary_selection;

	/* Wayland pointer lock/confine.  A locked pointer is what games
	 * (Minecraft/GLFW) use to hide the cursor and get unbounded relative
	 * motion.  Without it the cursor walks to the screen edge and the
	 * camera stops turning. */
	struct wlr_pointer_constraint_v1 *active_constraint;
	struct wl_list constraints; // ox_pointer_constraint::link
};

struct ox_keyboard_group {
	struct wlr_keyboard_group *wlr_group;
	struct ox_seat *seat;
	struct wl_listener key;
	struct wl_listener modifiers;
	struct wl_list link; // ox_seat::keyboard_groups
	bool is_virtual;
};

struct ox_pointer {
	struct wl_list link; // seat::pointers
	struct ox_seat *seat;
	struct wlr_pointer *pointer;

	struct wl_listener destroy;
};

struct ox_touch {
	struct wl_list link; // seat::touch
	struct ox_seat *seat;
	struct wlr_touch *touch;

	struct wl_listener destroy;
};

struct ox_drag_icon {
	struct wl_list link; // seat::drag_icons
	struct ox_seat *seat;
	struct wlr_drag_icon *wlr_drag_icon;
	struct wlr_scene_tree *scene_tree;

	/* The drag icon has a position in layout coordinates. */
	double lx, ly;

	struct wl_listener destroy;
};

struct ox_seat *seat_create(struct ox_server *server, struct wlr_backend *backend);
void seat_destroy(struct ox_seat *seat);
struct ox_view *seat_get_focus(struct ox_seat *seat);
void seat_set_focus(struct ox_seat *seat, struct ox_view *view);
void seat_cancel_grab(struct ox_seat *seat, struct ox_view *view);
void seat_center_cursor(struct ox_seat *seat);
void seat_focus_layer(struct ox_seat *seat, struct wlr_layer_surface_v1 *layer_surface);
void seat_restore_view_focus(struct ox_seat *seat);
bool seat_layout_name(struct ox_seat *seat, char *buf, size_t buflen);
bool seat_switch_layout(struct ox_seat *seat, int direction);
void seat_sync_layout(struct ox_seat *seat);

void handle_request_set_shape(struct wl_listener *listener, void *data);
void handle_new_pointer_constraint(struct wl_listener *listener, void *data);
#endif
