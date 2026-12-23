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
struct wlr_scene_node;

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
	/* Bare Super tap opens the launcher (driftwm parity).  Any other key
	 * or a pointer button cancels the tap. */
	bool logo_held;
	bool logo_tap;

	/* Super+drag interactive move/resize of a floating view, and a bare
	 * left-drag on the master divider. */
	enum ox_grab_mode {
		OX_GRAB_NONE,
		OX_GRAB_MOVE,
		OX_GRAB_RESIZE,
		OX_GRAB_DIVIDER,
	} grab_mode;
	struct ox_view *grab_view;
	uint32_t grab_button;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t grab_edges;

	/* Physical pointer buttons currently held.  A swallowed button was
	 * consumed by a compositor action (divider, Super+drag, suspended
	 * card) or ignored during such a drag: its release must be swallowed
	 * too.  Forwarded buttons pin pointer focus to the surface they were
	 * pressed on (Wayland implicit grab) until every forwarded button is
	 * released. */
	struct ox_pointer_button {
		uint32_t button;
		bool down;
		bool swallowed;
	} pointer_buttons[WLR_POINTER_BUTTONS_CAP];
	struct wlr_surface *pointer_grab_surface;
	struct wlr_scene_node *pointer_grab_node;

	/* Pointer focus last sent to the seat and its scene node (used to
	 * translate motion into surface-local coordinates during an implicit
	 * grab). */
	struct wlr_surface *pointer_focus_surface;
	struct wlr_scene_node *pointer_focus_node;
	struct wl_listener pointer_focus_node_destroy;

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

struct ox_keyboard {
	struct wl_list link; // seat::keyboards
	struct ox_seat *seat;
	struct wlr_keyboard *keyboard;

	struct wl_listener destroy;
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
void seat_pointer_clear_focus(struct ox_seat *seat);
void seat_center_cursor(struct ox_seat *seat);
void seat_focus_layer(struct ox_seat *seat, struct wlr_layer_surface_v1 *layer_surface);
void seat_restore_view_focus(struct ox_seat *seat);
bool seat_layout_name(struct ox_seat *seat, char *buf, size_t buflen);
bool seat_switch_layout(struct ox_seat *seat, int direction);
void seat_sync_layout(struct ox_seat *seat);

/* Runtime pointer acceleration.  The profile is a libinput
 * libinput_config_accel_profile value (the enum lives in libinput.h, which
 * this header deliberately does not pull in). */
bool seat_set_accel_speed(struct ox_seat *seat, double speed);
bool seat_adjust_accel(struct ox_seat *seat, double delta);
bool seat_set_accel_profile(struct ox_seat *seat, int profile);
bool seat_set_accel_profile_name(struct ox_seat *seat, const char *name);
const char *seat_accel_profile_name(struct ox_seat *seat);

/* Re-apply every [input] setting to the live devices (config reload). */
void seat_apply_input_settings(struct ox_seat *seat);

void handle_request_set_shape(struct wl_listener *listener, void *data);
void handle_new_pointer_constraint(struct wl_listener *listener, void *data);
#endif
