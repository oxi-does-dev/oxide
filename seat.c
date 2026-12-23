/*
 * Oxide: A Wayland kiosk.
 *
 * Copyright (C) 2018-2020 Jente Hidskes
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <assert.h>
#include <ctype.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <xkbcommon/xkbcommon.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#if OXIDE_HAS_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "ipc.h"
#include "keybind.h"
#include "layer.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "suspend.h"
#include "tile.h"
#include "util.h"
#include "view.h"
#if OXIDE_HAS_XWAYLAND
#include "xwayland.h"
#endif

static void drag_icon_update_position(struct ox_drag_icon *drag_icon);
static void process_cursor_motion(struct ox_seat *seat, uint32_t time_msec, double dx, double dy, double dx_unaccel,
				  double dy_unaccel);

/* XDG toplevels may have nested surfaces, such as popup windows for context
 * menus or tooltips. This function tests if any of those are underneath the
 * coordinates lx and ly (in output Layout Coordinates). If so, it sets the
 * surface pointer to that wlr_surface and the sx and sy coordinates to the
 * coordinates relative to that surface's top-left corner.
 *
 * This function iterates over all of our surfaces and attempts to find one
 * under the cursor. If desktop_view_at returns a view, there is also a
 * surface. There cannot be a surface without a view, either. It's both or
 * nothing.
 */
static struct ox_view *
desktop_view_at(struct ox_server *server, double lx, double ly, struct wlr_surface **surface, double *sx, double *sy,
		struct wlr_scene_node **scene_node)
{
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}

	struct wlr_scene_node *hit_node = node;
	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
	if (!scene_surface) {
		return NULL;
	}

	*surface = scene_surface->surface;

	/* Walk up the tree until we find a node with a data pointer. When done,
	 * we've found the node representing the view. */
	while (!node->data) {
		if (!node->parent) {
			node = NULL;
			break;
		}

		node = &node->parent->node;
	}

	if (node == NULL) {
		return NULL;
	}
	if (scene_node != NULL) {
		*scene_node = hit_node;
	}
	return node->data;
}

static bool
pointer_client_buttons_held(struct ox_seat *seat)
{
	for (size_t i = 0; i < WLR_POINTER_BUTTONS_CAP; i++) {
		if (seat->pointer_buttons[i].down && !seat->pointer_buttons[i].swallowed) {
			return true;
		}
	}
	return false;
}

static struct ox_pointer_button *
pointer_button_add(struct ox_seat *seat, uint32_t button)
{
	for (size_t i = 0; i < WLR_POINTER_BUTTONS_CAP; i++) {
		if (!seat->pointer_buttons[i].down) {
			seat->pointer_buttons[i] = (struct ox_pointer_button){
				.button = button,
				.down = true,
				.swallowed = true,
			};
			return &seat->pointer_buttons[i];
		}
	}
	wlr_log(WLR_ERROR, "oxide: too many pointer buttons held, ignoring button %" PRIu32, button);
	return NULL;
}

static struct ox_pointer_button *
pointer_button_find(struct ox_seat *seat, uint32_t button)
{
	for (size_t i = 0; i < WLR_POINTER_BUTTONS_CAP; i++) {
		if (seat->pointer_buttons[i].down && seat->pointer_buttons[i].button == button) {
			return &seat->pointer_buttons[i];
		}
	}
	return NULL;
}

static void
pointer_focus_detach_node(struct ox_seat *seat)
{
	wl_list_remove(&seat->pointer_focus_node_destroy.link);
	wl_list_init(&seat->pointer_focus_node_destroy.link);
}

static void
handle_pointer_focus_node_destroy(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, pointer_focus_node_destroy);

	pointer_focus_detach_node(seat);
	seat->pointer_focus_surface = NULL;
	seat->pointer_focus_node = NULL;
	seat->pointer_grab_surface = NULL;
	seat->pointer_grab_node = NULL;

	/* The scene node is gone (unmapped/destroyed view): drop any stale
	 * pointer focus so the seat does not stay latched to it. */
	if (seat->seat != NULL) {
		wlr_seat_pointer_clear_focus(seat->seat);
	}
}

/* Send pointer enter to |surface| and remember the scene node used to
 * translate layout coordinates into surface-local ones for an implicit grab. */
static void
seat_pointer_enter(struct ox_seat *seat, struct wlr_surface *surface, struct wlr_scene_node *node, double sx,
		   double sy)
{
	wlr_seat_pointer_notify_enter(seat->seat, surface, sx, sy);

	if (seat->pointer_focus_surface == surface && seat->pointer_focus_node == node) {
		return;
	}

	pointer_focus_detach_node(seat);
	seat->pointer_focus_surface = surface;
	seat->pointer_focus_node = node;
	if (node != NULL) {
		seat->pointer_focus_node_destroy.notify = handle_pointer_focus_node_destroy;
		wl_signal_add(&node->events.destroy, &seat->pointer_focus_node_destroy);
	}
}

static void
seat_pointer_clear_focus_now(struct ox_seat *seat)
{
	pointer_focus_detach_node(seat);
	seat->pointer_focus_surface = NULL;
	seat->pointer_focus_node = NULL;
	wlr_seat_pointer_clear_focus(seat->seat);
}

void
seat_pointer_clear_focus(struct ox_seat *seat)
{
	if (seat == NULL || pointer_client_buttons_held(seat)) {
		/* An implicit grab keeps pointer focus even if the layout
		 * changes under the held button. */
		return;
	}
	seat_pointer_clear_focus_now(seat);
}

static void
seat_pointer_begin_implicit_grab(struct ox_seat *seat)
{
	struct wlr_surface *focused = seat->seat->pointer_state.focused_surface;

	if (focused != NULL && focused == seat->pointer_focus_surface && seat->pointer_focus_node != NULL) {
		seat->pointer_grab_surface = focused;
		seat->pointer_grab_node = seat->pointer_focus_node;
	} else {
		/* Press landed on bare desktop/lock screen: no client owns the
		 * grab, but keep pointer focus frozen until release so no
		 * unrelated surface receives a stray release. */
		seat->pointer_grab_surface = NULL;
		seat->pointer_grab_node = NULL;
	}
}

static void
seat_pointer_end_implicit_grab(struct ox_seat *seat)
{
	seat->pointer_grab_surface = NULL;
	seat->pointer_grab_node = NULL;
}

static void
press_cursor_button(struct ox_seat *seat, struct wlr_input_device *device, uint32_t time, uint32_t button,
		    uint32_t state, double lx, double ly)
{
	struct ox_server *server = seat->server;

	if (state == WLR_BUTTON_PRESSED) {
		double sx, sy;
		struct wlr_surface *surface;
		struct ox_view *view = desktop_view_at(server, lx, ly, &surface, &sx, &sy, NULL);
		struct ox_view *current = seat_get_focus(seat);
		if (view == current) {
			return;
		}

		/* Focus that client if the button was pressed and
		   it has no open dialogs. */
		if (view && (current == NULL || !view_is_transient_for(current, view))) {
			seat_set_focus(seat, view);
		}
	}
}

static void
update_capabilities(struct ox_seat *seat)
{
	uint32_t caps = 0;

	if (!wl_list_empty(&seat->keyboard_groups)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	if (!wl_list_empty(&seat->pointers)) {
		caps |= WL_SEAT_CAPABILITY_POINTER;
	}
	if (!wl_list_empty(&seat->touch)) {
		caps |= WL_SEAT_CAPABILITY_TOUCH;
	}
	wlr_seat_set_capabilities(seat->seat, caps);

	/* Hide cursor if the seat doesn't have pointer capability. */
	if ((caps & WL_SEAT_CAPABILITY_POINTER) == 0) {
		wlr_cursor_unset_image(seat->cursor);
	} else {
		wlr_cursor_set_xcursor(seat->cursor, seat->server->xcursor_manager,
		seat->server->settings.cursor_name[0] != '\0' ? seat->server->settings.cursor_name
							     : DEFAULT_XCURSOR);
	}
}

static void
map_input_device_to_output(struct ox_seat *seat, struct wlr_input_device *device, const char *output_name)
{
	if (!output_name) {
		wlr_log(WLR_INFO, "Input device %s cannot be mapped to an output device\n", device->name);
		return;
	}

	struct ox_output *output;
	wl_list_for_each (output, &seat->server->outputs, link) {
		if (strcmp(output_name, output->wlr_output->name) == 0) {
			wlr_log(WLR_INFO, "Mapping input device %s to output device %s\n", device->name,
				output->wlr_output->name);
			wlr_cursor_map_input_to_output(seat->cursor, device, output->wlr_output);
			return;
		}
	}

	wlr_log(WLR_INFO, "Couldn't map input device %s to an output\n", device->name);
}

static void
handle_touch_destroy(struct wl_listener *listener, void *data)
{
	struct ox_touch *touch = wl_container_of(listener, touch, destroy);
	struct ox_seat *seat = touch->seat;

	wl_list_remove(&touch->link);
	wlr_cursor_detach_input_device(seat->cursor, &touch->touch->base);
	wl_list_remove(&touch->destroy.link);
	free(touch);

	update_capabilities(seat);
}

static void
handle_new_touch(struct ox_seat *seat, struct wlr_touch *wlr_touch)
{
	struct ox_touch *touch = calloc(1, sizeof(struct ox_touch));
	if (!touch) {
		wlr_log(WLR_ERROR, "Cannot allocate touch");
		return;
	}

	touch->seat = seat;
	touch->touch = wlr_touch;
	wlr_cursor_attach_input_device(seat->cursor, &wlr_touch->base);

	wl_list_insert(&seat->touch, &touch->link);
	touch->destroy.notify = handle_touch_destroy;
	wl_signal_add(&wlr_touch->base.events.destroy, &touch->destroy);

	map_input_device_to_output(seat, &wlr_touch->base, wlr_touch->output_name);
}

static void
handle_pointer_destroy(struct wl_listener *listener, void *data)
{
	struct ox_pointer *pointer = wl_container_of(listener, pointer, destroy);
	struct ox_seat *seat = pointer->seat;

	wl_list_remove(&pointer->link);
	wlr_cursor_detach_input_device(seat->cursor, &pointer->pointer->base);
	wl_list_remove(&pointer->destroy.link);
	free(pointer);

	update_capabilities(seat);
}

/* Apply the configured pointer settings to one device.  Virtual pointers
 * and devices without libinput support are skipped; every knob is only
 * applied when the config actually sets it (-1 = device default). */
static void
pointer_apply_settings(struct ox_seat *seat, struct wlr_pointer *wlr_pointer)
{
	struct ox_server *server = seat->server;
	struct ox_settings *settings = &server->settings;

	if (!wlr_input_device_is_libinput(&wlr_pointer->base)) {
		return;
	}
	struct libinput_device *device = wlr_libinput_get_device_handle(&wlr_pointer->base);
	if (device == NULL) {
		return;
	}

	if (libinput_device_config_accel_is_available(device)) {
		if (server->accel_speed_set) {
			libinput_device_config_accel_set_speed(device, server->accel_speed);
		}
		if (server->accel_profile != LIBINPUT_CONFIG_ACCEL_PROFILE_NONE &&
		    (libinput_device_config_accel_get_profiles(device) &
		     (enum libinput_config_accel_profile) server->accel_profile)) {
			libinput_device_config_accel_set_profile(device,
				(enum libinput_config_accel_profile) server->accel_profile);
		}
	}
	if (settings->input_natural_scroll >= 0 &&
	    libinput_device_config_scroll_has_natural_scroll(device)) {
		libinput_device_config_scroll_set_natural_scroll_enabled(device, settings->input_natural_scroll);
	}
	if (settings->input_left_handed >= 0 && libinput_device_config_left_handed_is_available(device)) {
		libinput_device_config_left_handed_set(device, settings->input_left_handed);
	}
	if (libinput_device_config_tap_get_finger_count(device) > 0) {
		if (settings->input_tap_to_click >= 0) {
			libinput_device_config_tap_set_enabled(device,
				(enum libinput_config_tap_state) settings->input_tap_to_click);
		}
		if (settings->input_tap_drag >= 0) {
			libinput_device_config_tap_set_drag_enabled(device,
				(enum libinput_config_drag_state) settings->input_tap_drag);
		}
		if (settings->input_tap_drag_lock >= 0) {
			libinput_device_config_tap_set_drag_lock_enabled(device,
				(enum libinput_config_drag_lock_state) settings->input_tap_drag_lock);
		}
		if (settings->input_tap_button_map >= 0) {
			libinput_device_config_tap_set_button_map(device,
				(enum libinput_config_tap_button_map) settings->input_tap_button_map);
		}
	}
	if (settings->input_dwt >= 0 && libinput_device_config_dwt_is_available(device)) {
		libinput_device_config_dwt_set_enabled(device,
			(enum libinput_config_dwt_state) settings->input_dwt);
	}
	if (settings->input_middle_emulation >= 0 &&
	    libinput_device_config_middle_emulation_is_available(device)) {
		libinput_device_config_middle_emulation_set_enabled(device,
			(enum libinput_config_middle_emulation_state) settings->input_middle_emulation);
	}
	if (settings->input_click_method >= 0) {
		enum libinput_config_click_method method =
			(enum libinput_config_click_method) settings->input_click_method;
		enum libinput_config_click_method methods = libinput_device_config_click_get_methods(device);
		if (method == LIBINPUT_CONFIG_CLICK_METHOD_NONE || (methods & method) != 0) {
			libinput_device_config_click_set_method(device, method);
		}
	}
	if (settings->input_clickfinger_button_map >= 0 &&
	    settings->input_click_method == LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER) {
		libinput_device_config_click_set_clickfinger_button_map(device,
			(enum libinput_config_clickfinger_button_map) settings->input_clickfinger_button_map);
	}
	if (settings->input_scroll_method >= 0) {
		enum libinput_config_scroll_method method =
			(enum libinput_config_scroll_method) settings->input_scroll_method;
		enum libinput_config_scroll_method methods = libinput_device_config_scroll_get_methods(device);
		if (method == LIBINPUT_CONFIG_SCROLL_NO_SCROLL || (methods & method) != 0) {
			libinput_device_config_scroll_set_method(device, method);
		}
	}
	if (settings->input_scroll_button > 0 &&
	    (libinput_device_config_scroll_get_methods(device) & LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN) != 0) {
		libinput_device_config_scroll_set_button(device, (uint32_t) settings->input_scroll_button);
	}
}

/* Runtime acceleration: the value is kept on the server so pointers
 * plugged in later inherit it.  These are what the IPC and key bindings
 * call, unlike the -a/-A command-line options which only run at startup. */
bool
seat_set_accel_speed(struct ox_seat *seat, double speed)
{
	/* Written this way so a NaN is rejected too. */
	if (!(speed >= -1.0 && speed <= 1.0)) {
		return false;
	}

	seat->server->accel_speed = speed;
	seat->server->accel_speed_set = true;
	seat->server->settings.accel_speed = speed;
	seat->server->settings.accel_speed_set = true;
	wlr_log(WLR_INFO, "oxide: pointer acceleration speed set to %.2f", speed);

	struct ox_pointer *pointer;
	wl_list_for_each (pointer, &seat->pointers, link) {
		pointer_apply_settings(seat, pointer->pointer);
	}
	return true;
}

bool
seat_adjust_accel(struct ox_seat *seat, double delta)
{
	double speed = seat->server->accel_speed + delta;
	if (speed < -1.0) {
		speed = -1.0;
	} else if (speed > 1.0) {
		speed = 1.0;
	}
	return seat_set_accel_speed(seat, speed);
}

bool
seat_set_accel_profile(struct ox_seat *seat, int profile)
{
	if (profile != LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE &&
			profile != LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT) {
		return false;
	}

	seat->server->accel_profile = profile;
	snprintf(seat->server->settings.accel_profile, sizeof(seat->server->settings.accel_profile), "%s",
		 profile == LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT ? "flat" : "adaptive");
	wlr_log(WLR_INFO, "oxide: pointer acceleration profile set to %s",
		profile == LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT ? "flat" : "adaptive");

	struct ox_pointer *pointer;
	wl_list_for_each (pointer, &seat->pointers, link) {
		pointer_apply_settings(seat, pointer->pointer);
	}
	return true;
}

bool
seat_set_accel_profile_name(struct ox_seat *seat, const char *name)
{
	if (strcasecmp(name, "adaptive") == 0) {
		return seat_set_accel_profile(seat, LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE);
	}
	if (strcasecmp(name, "flat") == 0) {
		return seat_set_accel_profile(seat, LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT);
	}
	return false;
}

const char *
seat_accel_profile_name(struct ox_seat *seat)
{
	switch (seat->server->accel_profile) {
	case LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE:
		return "adaptive";
	case LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT:
		return "flat";
	default:
		return "default";
	}
}

static void
handle_new_pointer(struct ox_seat *seat, struct wlr_pointer *wlr_pointer)
{
	struct ox_pointer *pointer = calloc(1, sizeof(struct ox_pointer));
	if (!pointer) {
		wlr_log(WLR_ERROR, "Cannot allocate pointer");
		return;
	}

	pointer->seat = seat;
	pointer->pointer = wlr_pointer;
	wlr_cursor_attach_input_device(seat->cursor, &wlr_pointer->base);

	pointer_apply_settings(seat, wlr_pointer);

	wl_list_insert(&seat->pointers, &pointer->link);
	pointer->destroy.notify = handle_pointer_destroy;
	wl_signal_add(&wlr_pointer->base.events.destroy, &pointer->destroy);

	map_input_device_to_output(seat, &wlr_pointer->base, wlr_pointer->output_name);
}

static void
handle_virtual_pointer(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, new_virtual_pointer);
	struct ox_seat *seat = server->seat;
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	struct wlr_virtual_pointer_v1 *pointer = event->new_pointer;
	struct wlr_pointer *wlr_pointer = &pointer->pointer;

	/* We'll want to map the device back to an output later, this is a bit
	 * sub-optimal (we could just keep the suggested_output), but just copy
	 * its name so we do like other devices
	 */
	if (event->suggested_output != NULL) {
		wlr_pointer->output_name = strdup(event->suggested_output->name);
	}
	/* TODO: event->suggested_seat should be checked if we handle multiple seats */
	handle_new_pointer(seat, wlr_pointer);
	update_capabilities(seat);
}

static struct wlr_keyboard *
seat_primary_keyboard(struct ox_seat *seat)
{
	struct ox_keyboard_group *group;

	/* Prefer a physical keyboard. Virtual keyboards (wtype, on-screen
	 * keyboards) often install a single, unnamed layout; taking one of
	 * those would mask the real us,ru layout in the shell. */
	wl_list_for_each (group, &seat->keyboard_groups, link) {
		if (!group->is_virtual && group->wlr_group->keyboard.keymap != NULL) {
			return &group->wlr_group->keyboard;
		}
	}
	wl_list_for_each (group, &seat->keyboard_groups, link) {
		if (group->wlr_group->keyboard.keymap != NULL) {
			return &group->wlr_group->keyboard;
		}
	}
	return NULL;
}

/* Turn an XKB layout description ("English (US)") into the short code the
 * shell expects ("us").  XKB_DEFAULT_LAYOUT, when set, lists the codes in the
 * same order as the layouts in the keymap, so prefer it. */
static void
layout_short_name(struct ox_server *server, const char *name, xkb_layout_index_t index, char *buf, size_t buflen)
{
	const char *env = server != NULL && server->settings.kb_layout[0] != '\0'
		? server->settings.kb_layout
		: getenv("XKB_DEFAULT_LAYOUT");
	if (env != NULL && env[0] != '\0') {
		unsigned i = 0;
		const char *start = env;
		while (*start != '\0') {
			const char *end = strchr(start, ',');
			size_t len = end != NULL ? (size_t) (end - start) : strlen(start);
			const char *colon = memchr(start, ':', len);
			if (colon != NULL) {
				len = (size_t) (colon - start);
			}
			while (len > 0 && (*start == ' ' || *start == '\t')) {
				start++;
				len--;
			}
			while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
				len--;
			}
			if (i == index && len > 0) {
				snprintf(buf, buflen, "%.*s", (int) len, start);
				return;
			}
			if (end == NULL) {
				break;
			}
			start = end + 1;
			i++;
		}
	}

	/* "English (US)" -> "us". */
	const char *open = strchr(name, '(');
	const char *close = open != NULL ? strchr(open, ')') : NULL;
	if (close != NULL && close > open + 1) {
		size_t len = (size_t) (close - open - 1);
		if (len >= buflen) {
			len = buflen - 1;
		}
		for (size_t i = 0; i < len; i++) {
			buf[i] = (char) tolower((unsigned char) open[1 + i]);
		}
		buf[len] = '\0';
		return;
	}

	/* Common descriptive names. */
	static const struct {
		const char *name;
		const char *code;
	} table[] = {
		{"Russian", "ru"}, {"Ukrainian", "ua"}, {"English", "us"}, {"German", "de"},
		{"French", "fr"},  {"Spanish", "es"},   {"Italian", "it"}, {"Polish", "pl"},
		{"Czech", "cz"},   {"Turkish", "tr"},
	};
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		if (strcmp(name, table[i].name) == 0) {
			snprintf(buf, buflen, "%s", table[i].code);
			return;
		}
	}

	size_t len = strlen(name);
	if (len >= 2) {
		buf[0] = (char) tolower((unsigned char) name[0]);
		buf[1] = (char) tolower((unsigned char) name[1]);
		buf[2] = '\0';
	} else {
		snprintf(buf, buflen, "%s", name);
	}
}

bool
seat_layout_name(struct ox_seat *seat, char *buf, size_t buflen)
{
	struct wlr_keyboard *keyboard = seat_primary_keyboard(seat);
	if (keyboard == NULL || keyboard->xkb_state == NULL || keyboard->keymap == NULL) {
		wlr_log(WLR_DEBUG, "layout: no usable keyboard (kb=%p state=%p keymap=%p)", (void *) keyboard,
			keyboard != NULL ? (void *) keyboard->xkb_state : NULL,
			keyboard != NULL ? (void *) keyboard->keymap : NULL);
		return false;
	}

	xkb_layout_index_t layout =
		xkb_state_serialize_layout(keyboard->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
	const char *name = xkb_keymap_layout_get_name(keyboard->keymap, layout);
	if (name == NULL) {
		wlr_log(WLR_DEBUG, "layout: no name for index %u", layout);
		return false;
	}

	layout_short_name(seat->server, name, layout, buf, buflen);
	wlr_log(WLR_DEBUG, "layout: index %u name '%s' short '%s'", layout, name, buf);
	return true;
}

static void
keyboard_switch_layout(struct wlr_keyboard *keyboard, int direction)
{
	if (keyboard->xkb_state == NULL || keyboard->keymap == NULL) {
		return;
	}

	xkb_layout_index_t layouts = xkb_keymap_num_layouts(keyboard->keymap);
	wlr_log(WLR_DEBUG, "layout switch: %u layouts", layouts);
	if (layouts < 2) {
		return;
	}

	xkb_layout_index_t current =
		xkb_state_serialize_layout(keyboard->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
	xkb_layout_index_t next;
	if (direction >= 0) {
		next = (current + 1) % layouts;
	} else {
		next = (current + layouts - 1) % layouts;
	}

	xkb_mod_mask_t depressed =
		xkb_state_serialize_mods(keyboard->xkb_state, XKB_STATE_MODS_DEPRESSED);
	xkb_mod_mask_t latched = xkb_state_serialize_mods(keyboard->xkb_state, XKB_STATE_MODS_LATCHED);
	xkb_mod_mask_t locked = xkb_state_serialize_mods(keyboard->xkb_state, XKB_STATE_MODS_LOCKED);

	wlr_log(WLR_DEBUG, "layout switch: current %u next %u", current, next);
	xkb_state_update_mask(keyboard->xkb_state, depressed, latched, locked, 0, 0, next);

	keyboard->modifiers.depressed = depressed;
	keyboard->modifiers.latched = latched;
	keyboard->modifiers.locked = locked;
	keyboard->modifiers.group = next;
}

bool
seat_switch_layout(struct ox_seat *seat, int direction)
{
	struct wlr_keyboard *first = NULL;
	struct ox_keyboard_group *group;

	/* Switch the physical keyboards; virtual ones usually have a single
	 * layout and must not decide where the real keyboard goes. */
	wl_list_for_each (group, &seat->keyboard_groups, link) {
		if (group->is_virtual) {
			continue;
		}
		struct wlr_keyboard *keyboard = &group->wlr_group->keyboard;
		keyboard_switch_layout(keyboard, direction);
		if (first == NULL) {
			first = keyboard;
		}
	}

	if (first == NULL) {
		wl_list_for_each (group, &seat->keyboard_groups, link) {
			struct wlr_keyboard *keyboard = &group->wlr_group->keyboard;
			keyboard_switch_layout(keyboard, direction);
			if (first == NULL) {
				first = keyboard;
			}
		}
	}

	if (first == NULL) {
		wlr_log(WLR_DEBUG, "layout switch: no keyboard groups");
		return false;
	}

	wlr_seat_set_keyboard(seat->seat, first);
	wlr_seat_keyboard_notify_modifiers(seat->seat, &first->modifiers);
	return true;
}

void
seat_sync_layout(struct ox_seat *seat)
{
	char layout[32];
	if (!seat_layout_name(seat, layout, sizeof layout)) {
		return;
	}

	struct ox_server *server = seat->server;
	if (server->layout_valid && strcmp(layout, server->layout_name) == 0) {
		return;
	}

	snprintf(server->layout_name, sizeof(server->layout_name), "%s", layout);
	server->layout_valid = true;
	ipc_broadcast(server);
}

static void
handle_modifier_event(struct wlr_keyboard *keyboard, struct ox_seat *seat)
{
	uint32_t old = seat->modifiers;
	seat->modifiers = wlr_keyboard_get_modifiers(keyboard);

	/* Do not carry wheel travel between Super and Super+Alt gestures;
	 * otherwise a leftover half threshold would fling the window away. */
	if (((old ^ seat->modifiers) & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT)) != 0) {
		seat->server->axis_accum = 0.0;
	}

	wlr_seat_set_keyboard(seat->seat, keyboard);
	wlr_seat_keyboard_notify_modifiers(seat->seat, &keyboard->modifiers);

	seat_sync_layout(seat);

	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static bool
handle_media_keybinding(struct ox_server *server, xkb_keysym_t sym)
{
	switch (sym) {
	case XKB_KEY_XF86AudioRaiseVolume:
		ox_spawn(server->settings.volume_up);
		return true;
	case XKB_KEY_XF86AudioLowerVolume:
		ox_spawn(server->settings.volume_down);
		return true;
	case XKB_KEY_XF86AudioMute:
		ox_spawn(server->settings.volume_mute);
		return true;
	default:
		return false;
	}
}

/* Super-based actions are table-driven: see keybind.c and the [keys]
 * section of ~/.config/oxide/config.  This handler only keeps the pieces
 * that must react to keysyms rather than evdev keycodes (suspended-window
 * Enter, VT switches, media keys). */
static bool
handle_keybinding(struct ox_server *server, uint32_t keycode, const xkb_keysym_t *syms, int nsyms,
		  uint32_t modifiers)
{
	/* A saved (suspended) window is relaunched with Enter while no
	 * application or layer surface holds the keyboard.  Super+Enter is
	 * still the "open a terminal" binding.  The keysym is used rather
	 * than the raw keycode so virtual keyboards (wtype) work too. */
	bool enter = false;
	for (int i = 0; i < nsyms; i++) {
		if (syms[i] == XKB_KEY_Return || syms[i] == XKB_KEY_KP_Enter) {
			enter = true;
			break;
		}
	}
	if (enter && (modifiers & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL)) == 0 &&
	    server->focused == NULL && server->seat->seat->keyboard_state.focused_surface == NULL &&
	    suspend_has_focus(server)) {
		if (suspend_activate(server)) {
			return true;
		}
	}

	if ((modifiers & WLR_MODIFIER_LOGO) != 0) {
		return keybind_handle(server, keycode, modifiers);
	}

	/* Tab (with or without Alt/Super) is deliberately NOT a window-switch
	 * binding: games use Tab for inventory and Alt for offhand, so every
	 * Tab combo falls through to the client.  Windows are cycled with
	 * Super+J/K or Super+arrows only. */

	for (int i = 0; i < nsyms; i++) {
		xkb_keysym_t sym = syms[i];
		if (server->allow_vt_switch && sym >= XKB_KEY_XF86Switch_VT_1 &&
		    sym <= XKB_KEY_XF86Switch_VT_12) {
			if (wlr_backend_is_multi(server->backend)) {
				if (server->session) {
					unsigned vt = sym - XKB_KEY_XF86Switch_VT_1 + 1;
					wlr_session_change_vt(server->session, vt);
				}
			}
			wlr_idle_notifier_v1_notify_activity(server->idle, server->seat->seat);
			return true;
		}
	}

	/* Media keys stay symbol-based (their keysyms do not depend on the
	 * layout) but must ignore lock modifiers such as Caps or Num. */
	if ((modifiers & (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)) == 0) {
		for (int i = 0; i < nsyms; i++) {
			if (handle_media_keybinding(server, syms[i])) {
				return true;
			}
		}
	}
	return false;
}

static void
handle_key_event(struct wlr_keyboard *keyboard, struct ox_seat *seat, void *data)
{
	struct wlr_keyboard_key_event *event = data;

	/* Translate from libinput keycode to an xkbcommon keycode. */
	xkb_keycode_t keycode = event->keycode + 8;

	const xkb_keysym_t *syms;
	int nsyms = xkb_state_key_get_syms(keyboard->xkb_state, keycode, &syms);

	bool handled = false;
	uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard);
	seat->modifiers = modifiers;

	/* Bare Super tap (press and release without any other key) opens the
	 * launcher, like in driftwm. */
	bool logo = event->keycode == KEY_LEFTMETA || event->keycode == KEY_RIGHTMETA;
	if (logo) {
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
			if (!seat->logo_held) {
				seat->logo_held = true;
				seat->logo_tap = true;
			}
		} else if (seat->logo_held) {
			bool tap = seat->logo_tap;
			seat->logo_held = false;
			seat->logo_tap = false;
			if (tap && seat->server->settings.super_tap_launcher) {
				ox_signal("launcher");
			}
		}
	} else if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		seat->logo_tap = false;
	}

	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		handled = handle_keybinding(seat->server, event->keycode, syms, nsyms, modifiers);
	}

	if (!handled) {
		/* Otherwise, we pass it along to the client. */
		wlr_seat_set_keyboard(seat->seat, keyboard);
		wlr_seat_keyboard_notify_key(seat->seat, event->time_msec, event->keycode, event->state);
	}

	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_keyboard_group_key(struct wl_listener *listener, void *data)
{
	struct ox_keyboard_group *ox_group = wl_container_of(listener, ox_group, key);
	handle_key_event(&ox_group->wlr_group->keyboard, ox_group->seat, data);
}

static void
handle_keyboard_group_modifiers(struct wl_listener *listener, void *data)
{
	struct ox_keyboard_group *group = wl_container_of(listener, group, modifiers);
	handle_modifier_event(&group->wlr_group->keyboard, group->seat);
}

static struct xkb_keymap *
keyboard_keymap_from_settings(struct ox_server *server)
{
	struct ox_settings *settings = &server->settings;
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (context == NULL) {
		wlr_log(WLR_ERROR, "Unable to create XKB context");
		return NULL;
	}

	struct xkb_keymap *keymap = NULL;
	bool any_rules = settings->kb_layout[0] != '\0' || settings->kb_variant[0] != '\0' ||
			 settings->kb_options[0] != '\0' || settings->kb_model[0] != '\0' ||
			 settings->kb_rules[0] != '\0';
	if (any_rules) {
		struct xkb_rule_names rules = {
			.rules = settings->kb_rules[0] != '\0' ? settings->kb_rules : NULL,
			.model = settings->kb_model[0] != '\0' ? settings->kb_model : NULL,
			.layout = settings->kb_layout[0] != '\0' ? settings->kb_layout : NULL,
			.variant = settings->kb_variant[0] != '\0' ? settings->kb_variant : NULL,
			.options = settings->kb_options[0] != '\0' ? settings->kb_options : NULL,
		};
		keymap = xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
	} else {
		keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	}
	xkb_context_unref(context);
	if (keymap == NULL) {
		wlr_log(WLR_ERROR, "Unable to configure keyboard from kb_layout='%s'", settings->kb_layout);
	}
	return keymap;
}

static void
keyboard_apply_numlock(struct wlr_keyboard *keyboard, bool enable)
{
	if (keyboard == NULL || keyboard->keymap == NULL || keyboard->xkb_state == NULL) {
		return;
	}
	xkb_mod_index_t index = xkb_keymap_mod_get_index(keyboard->keymap, XKB_MOD_NAME_NUM);
	if (index == XKB_MOD_INVALID) {
		return;
	}
	xkb_mod_mask_t mask = (xkb_mod_mask_t) (1u << index);
	xkb_mod_mask_t depressed =
		xkb_state_serialize_mods(keyboard->xkb_state, XKB_STATE_MODS_DEPRESSED);
	xkb_mod_mask_t latched = xkb_state_serialize_mods(keyboard->xkb_state, XKB_STATE_MODS_LATCHED);
	xkb_mod_mask_t locked = xkb_state_serialize_mods(keyboard->xkb_state, XKB_STATE_MODS_LOCKED);
	xkb_layout_index_t layout =
		xkb_state_serialize_layout(keyboard->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
	locked = enable ? (locked | mask) : (locked & ~mask);
	xkb_state_update_mask(keyboard->xkb_state, depressed, latched, locked, 0, 0, layout);
	keyboard->modifiers.locked = locked;
}

void
seat_apply_input_settings(struct ox_seat *seat)
{
	if (seat == NULL) {
		return;
	}
	struct ox_server *server = seat->server;
	struct ox_settings *settings = &server->settings;

	struct ox_pointer *pointer;
	wl_list_for_each (pointer, &seat->pointers, link) {
		pointer_apply_settings(seat, pointer->pointer);
	}

	struct ox_keyboard_group *group;
	wl_list_for_each (group, &seat->keyboard_groups, link) {
		struct xkb_keymap *keymap = keyboard_keymap_from_settings(server);
		if (keymap != NULL) {
			wlr_keyboard_set_keymap(&group->wlr_group->keyboard, keymap);
			xkb_keymap_unref(keymap);
		}
		wlr_keyboard_set_repeat_info(&group->wlr_group->keyboard, settings->kb_repeat_rate,
					     settings->kb_repeat_delay);
		keyboard_apply_numlock(&group->wlr_group->keyboard, settings->numlock_by_default);
	}

	struct wlr_keyboard *primary = seat_primary_keyboard(seat);
	if (primary != NULL) {
		wlr_seat_set_keyboard(seat->seat, primary);
		wlr_seat_keyboard_notify_modifiers(seat->seat, &primary->modifiers);
	}
	seat_sync_layout(seat);
}

static void
ox_keyboard_group_add(struct wlr_keyboard *keyboard, struct ox_seat *seat, bool virtual)
{
	/* We apparently should not group virtual keyboards,
	 * so create a new group with it
	 */
	if (!virtual) {
		struct ox_keyboard_group *group;
		wl_list_for_each (group, &seat->keyboard_groups, link) {
			if (group->is_virtual)
				continue;
			struct wlr_keyboard_group *wlr_group = group->wlr_group;
			if (wlr_keyboard_group_add_keyboard(wlr_group, keyboard)) {
				wlr_log(WLR_DEBUG, "Added new keyboard to existing group");
				return;
			}
		}
	}

	/* This is reached if and only if the keyboard could not be inserted into
	 * any group */
	struct ox_keyboard_group *ox_group = calloc(1, sizeof(struct ox_keyboard_group));
	if (ox_group == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate keyboard group.");
		return;
	}
	ox_group->seat = seat;
	ox_group->is_virtual = virtual;
	ox_group->wlr_group = wlr_keyboard_group_create();
	if (ox_group->wlr_group == NULL) {
		wlr_log(WLR_ERROR, "Failed to create wlr keyboard group.");
		goto cleanup;
	}

	ox_group->wlr_group->data = ox_group;
	wlr_log(WLR_DEBUG, "group: source keymap layouts=%u",
		keyboard->keymap != NULL ? xkb_keymap_num_layouts(keyboard->keymap) : 0);
	wlr_keyboard_set_keymap(&ox_group->wlr_group->keyboard, keyboard->keymap);
	wlr_log(WLR_DEBUG, "group: group keymap layouts=%u",
		ox_group->wlr_group->keyboard.keymap != NULL
			? xkb_keymap_num_layouts(ox_group->wlr_group->keyboard.keymap)
			: 0);

	wlr_keyboard_set_repeat_info(&ox_group->wlr_group->keyboard, seat->server->settings.kb_repeat_rate,
				     seat->server->settings.kb_repeat_delay);
	keyboard_apply_numlock(&ox_group->wlr_group->keyboard,
			       seat->server->settings.numlock_by_default);

	wlr_log(WLR_DEBUG, "Created keyboard group");

	wlr_keyboard_group_add_keyboard(ox_group->wlr_group, keyboard);
	wl_list_insert(&seat->keyboard_groups, &ox_group->link);

	wl_signal_add(&ox_group->wlr_group->keyboard.events.key, &ox_group->key);
	ox_group->key.notify = handle_keyboard_group_key;
	wl_signal_add(&ox_group->wlr_group->keyboard.events.modifiers, &ox_group->modifiers);
	ox_group->modifiers.notify = handle_keyboard_group_modifiers;

	return;

cleanup:
	if (ox_group && ox_group->wlr_group) {
		wlr_keyboard_group_destroy(ox_group->wlr_group);
	}
	free(ox_group);
}

static void
keyboard_group_destroy(struct ox_keyboard_group *keyboard_group)
{
	wl_list_remove(&keyboard_group->key.link);
	wl_list_remove(&keyboard_group->modifiers.link);
	wlr_keyboard_group_destroy(keyboard_group->wlr_group);
	wl_list_remove(&keyboard_group->link);
	free(keyboard_group);
}

/* A keyboard can vanish while a modifier is still depressed on it (a
 * virtual keyboard exiting, a device being unplugged): wlroots groups
 * keep the stale mask and no further modifiers event arrives to clear
 * ours.  Recompute from the remaining source keyboards, or LOGO stays
 * latched and every later click on a floating window starts a
 * Super+drag instead of reaching the client. */
static void
handle_keyboard_destroy(struct wl_listener *listener, void *data)
{
	struct ox_keyboard *kb = wl_container_of(listener, kb, destroy);
	struct ox_seat *seat = kb->seat;

	wl_list_remove(&kb->link);
	wl_list_remove(&kb->destroy.link);
	free(kb);

	uint32_t old = seat->modifiers;
	uint32_t mods = 0;
	struct ox_keyboard *it;
	wl_list_for_each (it, &seat->keyboards, link) {
		mods |= wlr_keyboard_get_modifiers(it->keyboard);
	}
	seat->modifiers = mods;
	if ((mods & WLR_MODIFIER_LOGO) == 0) {
		seat->logo_held = false;
		seat->logo_tap = false;
	}
	if (((old ^ mods) & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT)) != 0) {
		seat->server->axis_accum = 0.0;
	}

	struct wlr_keyboard *primary = seat_primary_keyboard(seat);
	if (primary != NULL) {
		wlr_seat_set_keyboard(seat->seat, primary);
	}
	if (wl_list_empty(&seat->keyboards)) {
		struct wlr_keyboard_modifiers zeroed = {0};
		wlr_seat_keyboard_notify_modifiers(seat->seat, &zeroed);
	} else if (primary != NULL) {
		wlr_seat_keyboard_notify_modifiers(seat->seat, &primary->modifiers);
	}
}

static void
handle_new_keyboard(struct ox_seat *seat, struct wlr_keyboard *keyboard, bool virtual)
{
	struct xkb_keymap *keymap = keyboard_keymap_from_settings(seat->server);
	if (!keymap) {
		wlr_log(WLR_ERROR, "Unable to configure keyboard: keymap does not exist");
		return;
	}

	wlr_log(WLR_DEBUG, "new keyboard: kb_layout='%s' layouts=%u",
		seat->server->settings.kb_layout[0] != '\0' ? seat->server->settings.kb_layout
							   : "(env/default)",
		xkb_keymap_num_layouts(keymap));

	wlr_keyboard_set_keymap(keyboard, keymap);

	xkb_keymap_unref(keymap);
	wlr_keyboard_set_repeat_info(keyboard, seat->server->settings.kb_repeat_rate,
				     seat->server->settings.kb_repeat_delay);
	keyboard_apply_numlock(keyboard, seat->server->settings.numlock_by_default);

	ox_keyboard_group_add(keyboard, seat, virtual);

	wlr_seat_set_keyboard(seat->seat, keyboard);

	/* Track the source keyboard so its destruction can recompute the
	 * modifier state (see handle_keyboard_destroy).  Registered after
	 * the group so wlroots removes it from the group first. */
	struct ox_keyboard *kb = calloc(1, sizeof(struct ox_keyboard));
	if (kb == NULL) {
		wlr_log(WLR_ERROR, "Cannot allocate keyboard");
	} else {
		kb->seat = seat;
		kb->keyboard = keyboard;
		wl_list_insert(&seat->keyboards, &kb->link);
		kb->destroy.notify = handle_keyboard_destroy;
		wl_signal_add(&keyboard->base.events.destroy, &kb->destroy);
	}
}

static void
handle_virtual_keyboard(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, new_virtual_keyboard);
	struct ox_seat *seat = server->seat;
	struct wlr_virtual_keyboard_v1 *keyboard = data;
	struct wlr_keyboard *wlr_keyboard = &keyboard->keyboard;

	/* TODO: If multiple seats are supported, check keyboard->seat
	 * to select the appropriate one */

	handle_new_keyboard(seat, wlr_keyboard, true);
	update_capabilities(seat);
}

static void
handle_new_input(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, new_input);
	struct wlr_input_device *device = data;

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		handle_new_keyboard(seat, wlr_keyboard_from_input_device(device), false);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		handle_new_pointer(seat, wlr_pointer_from_input_device(device));
		break;
	case WLR_INPUT_DEVICE_TOUCH:
		handle_new_touch(seat, wlr_touch_from_input_device(device));
		break;
	case WLR_INPUT_DEVICE_SWITCH:
		wlr_log(WLR_DEBUG, "Switch input is not implemented");
		return;
	case WLR_INPUT_DEVICE_TABLET:
	case WLR_INPUT_DEVICE_TABLET_PAD:
		wlr_log(WLR_DEBUG, "Tablet input is not implemented");
		return;
	}

	update_capabilities(seat);
}

static void
handle_request_set_primary_selection(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, request_set_primary_selection);
	struct wlr_seat_request_set_primary_selection_event *event = data;

	wlr_seat_set_primary_selection(seat->seat, event->source, event->serial);
}

static void
handle_request_set_selection(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, request_set_selection);
	struct wlr_seat_request_set_selection_event *event = data;

	wlr_seat_set_selection(seat->seat, event->source, event->serial);
}

static bool
client_has_pointer_focus(struct ox_seat *seat, struct wl_client *client)
{
	struct wlr_surface *focused_surface = seat->seat->pointer_state.focused_surface;
	bool has_focused = focused_surface != NULL && focused_surface->resource != NULL;
	struct wl_client *focused_client = NULL;
	if (has_focused) {
		focused_client = wl_resource_get_client(focused_surface->resource);
	}

	return focused_client == client;
}

static void
handle_request_set_cursor(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, request_set_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;

	/* This can be sent by any client, so we check to make sure
	 * this one actually has pointer focus first. */
	if (client_has_pointer_focus(seat, event->seat_client->client) &&
	    (seat->seat->capabilities & WL_SEAT_CAPABILITY_POINTER) != 0) {
		wlr_cursor_set_surface(seat->cursor, event->surface, event->hotspot_x, event->hotspot_y);
	}
}

void
handle_request_set_shape(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, cursor_shape_manager_set_shape);
	struct ox_seat *seat = server->seat;
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;

	/* This can be sent by any client, so we check to make sure
	 * this one actually has pointer focus first. */
	if (client_has_pointer_focus(seat, event->seat_client->client) &&
	    (seat->seat->capabilities & WL_SEAT_CAPABILITY_POINTER) != 0) {
		const char *shape_name = wlr_cursor_shape_v1_name(event->shape);
		wlr_cursor_set_xcursor(seat->cursor, seat->server->xcursor_manager, shape_name);
	}
}

static void
handle_touch_down(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, touch_down);
	struct wlr_touch_down_event *event = data;

	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(seat->cursor, &event->touch->base, event->x, event->y, &lx, &ly);

	double sx, sy;
	struct wlr_surface *surface;
	struct ox_view *view = desktop_view_at(seat->server, lx, ly, &surface, &sx, &sy, NULL);

	uint32_t serial = 0;
	if (view) {
		serial = wlr_seat_touch_notify_down(seat->seat, surface, event->time_msec, event->touch_id, sx, sy);
	}

	if (serial && wlr_seat_touch_num_points(seat->seat) == 1) {
		seat->touch_id = event->touch_id;
		seat->touch_lx = lx;
		seat->touch_ly = ly;
		press_cursor_button(seat, &event->touch->base, event->time_msec, BTN_LEFT, WLR_BUTTON_PRESSED, lx, ly);
	}

	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_touch_up(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, touch_up);
	struct wlr_touch_up_event *event = data;

	if (!wlr_seat_touch_get_point(seat->seat, event->touch_id)) {
		return;
	}

	if (wlr_seat_touch_num_points(seat->seat) == 1) {
		press_cursor_button(seat, &event->touch->base, event->time_msec, BTN_LEFT, WLR_BUTTON_RELEASED,
				    seat->touch_lx, seat->touch_ly);
	}

	wlr_seat_touch_notify_up(seat->seat, event->time_msec, event->touch_id);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_touch_motion(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, touch_motion);
	struct wlr_touch_motion_event *event = data;

	if (!wlr_seat_touch_get_point(seat->seat, event->touch_id)) {
		return;
	}

	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(seat->cursor, &event->touch->base, event->x, event->y, &lx, &ly);

	double sx, sy;
	struct wlr_surface *surface;
	struct ox_view *view = desktop_view_at(seat->server, lx, ly, &surface, &sx, &sy, NULL);

	if (view) {
		wlr_seat_touch_point_focus(seat->seat, surface, event->time_msec, event->touch_id, sx, sy);
		wlr_seat_touch_notify_motion(seat->seat, event->time_msec, event->touch_id, sx, sy);
	} else {
		wlr_seat_touch_point_clear_focus(seat->seat, event->time_msec, event->touch_id);
	}

	if (event->touch_id == seat->touch_id) {
		seat->touch_lx = lx;
		seat->touch_ly = ly;
	}

	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_touch_frame(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, touch_frame);

	wlr_seat_touch_notify_frame(seat->seat);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_cursor_frame(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, cursor_frame);

	wlr_seat_pointer_notify_frame(seat->seat);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_cursor_axis(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, cursor_axis);
	struct wlr_pointer_axis_event *event = data;
	struct ox_server *server = seat->server;

	/* Super+vertical scroll switches workspaces: wheel up — the previous
	 * one, wheel down — the next.  With Alt held the same gesture sends
	 * the focused window to that workspace instead, matching
	 * Super+Alt+1..9: the view leaves, focus stays here.  Super+horizontal
	 * swipe keeps cycling the windows of the current workspace. */
	double threshold = (event->source == WL_POINTER_AXIS_SOURCE_FINGER) ? 60.0 : 12.0;

	bool logo_held = (seat->modifiers & WLR_MODIFIER_LOGO) != 0;
	bool rotate = logo_held && server->settings.wheel_workspace;
	bool move = rotate && (seat->modifiers & WLR_MODIFIER_ALT) != 0;
	bool horizontal = event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
	/* Без Super НЕ крутим: горизонтальный свайп двумя пальцами
	 * срабатывал от случайных касаний у края тачпада — окна
	 * «сами» перескакивали. */

	if (logo_held) {
		/* Any Super+scroll gesture cancels the bare-tap launcher. */
		seat->logo_tap = false;
	}

	if (rotate) {
		/* A wheel gesture is not a bare Super tap: releasing Super after
		 * switching workspaces must not open the launcher. */
		seat->logo_tap = false;

		/* A pause ends the gesture: drop the leftover fraction so the
		 * first notch always acts and never completes an old one. */
		if (event->time_msec - server->axis_time > 250) {
			server->axis_accum = 0.0;
		}
		server->axis_time = event->time_msec;

		/* At most one action per event, and no leftover after it: a
		 * standard wheel notch (15) with a 12 threshold used to leave 3
		 * behind, so every fourth notch switched twice and the first
		 * notch after a pause did nothing. */
		server->axis_accum += event->delta;
		if (server->axis_accum >= threshold) {
			server->axis_accum = 0.0;
			if (horizontal) {
				tile_cycle(server, 1);
			} else if (move) {
				tile_move_to_workspace(server, server->workspace + 1);
			} else {
				tile_set_workspace(server, server->workspace + 1);
			}
		} else if (server->axis_accum <= -threshold) {
			server->axis_accum = 0.0;
			if (horizontal) {
				tile_cycle(server, -1);
			} else if (move) {
				tile_move_to_workspace(server, server->workspace - 1);
			} else {
				tile_set_workspace(server, server->workspace - 1);
			}
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	wlr_seat_pointer_notify_axis(seat->seat, event->time_msec, event->orientation, event->delta,
				     event->delta_discrete, event->source, event->relative_direction);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

/* ── Interactive move/resize and the master divider ─────────────────── */

static bool
seat_begin_grab(struct ox_seat *seat, struct ox_view *view, uint32_t button)
{
	struct ox_server *server = seat->server;
	if (view == NULL || view->scene_tree == NULL || !view_is_managed(view)) {
		return false;
	}

	/* Only floating windows can be moved or resized: a tiled window is
	 * pinned to its master/stack slot.  The divider is dragged with a
	 * bare left click instead. */
	if (!view->floating) {
		return false;
	}

	if (view != server->focused) {
		seat_set_focus(seat, view);
	}

	/* Dragging a fullscreen float drops fullscreen first. */
	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}

	struct wlr_box box = view->float_box;
	if (box.width <= 0 || box.height <= 0) {
		int w = view->conf_w > 0 ? view->conf_w : server->usable_box.width;
		int h = view->conf_h > 0 ? view->conf_h : server->usable_box.height;
		box = (struct wlr_box){.x = view->lx, .y = view->ly, .width = w, .height = h};
	}

	seat->grab_mode = (button == BTN_RIGHT) ? OX_GRAB_RESIZE : OX_GRAB_MOVE;
	seat->grab_view = view;
	seat->grab_button = button;
	seat->grab_x = seat->cursor->x;
	seat->grab_y = seat->cursor->y;
	seat->grab_box = box;
	seat->grab_edges = 0;
	if (seat->grab_mode == OX_GRAB_RESIZE) {
		/* Drag the corner nearest to the pointer; the opposite corner
		 * stays anchored. */
		bool left = seat->cursor->x < box.x + box.width / 2.0;
		bool top = seat->cursor->y < box.y + box.height / 2.0;
		seat->grab_edges = (left ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT) |
				   (top ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
	}

	tile_float_begin(view, box);
	return true;
}

static void
seat_begin_divider(struct ox_seat *seat)
{
	seat->grab_mode = OX_GRAB_DIVIDER;
	seat->grab_view = NULL;
	seat->grab_button = BTN_LEFT;
	seat->grab_x = seat->cursor->x;
	seat->grab_y = seat->cursor->y;
	seat->grab_edges = 0;
}

static void
seat_update_grab(struct ox_seat *seat)
{
	struct ox_server *server = seat->server;

	if (seat->grab_mode == OX_GRAB_DIVIDER) {
		tile_divider_set(server, seat->cursor->x);
		return;
	}

	struct ox_view *view = seat->grab_view;
	if (view == NULL || view->scene_tree == NULL) {
		seat->grab_mode = OX_GRAB_NONE;
		seat->grab_view = NULL;
		return;
	}

	double dx = seat->cursor->x - seat->grab_x;
	double dy = seat->cursor->y - seat->grab_y;
	struct wlr_box box = seat->grab_box;

	if (seat->grab_mode == OX_GRAB_MOVE) {
		box.x += (int) lround(dx);
		box.y += (int) lround(dy);
	} else if (seat->grab_mode == OX_GRAB_RESIZE) {
		if (seat->grab_edges & WLR_EDGE_LEFT) {
			box.x += (int) lround(dx);
			box.width -= (int) lround(dx);
		} else if (seat->grab_edges & WLR_EDGE_RIGHT) {
			box.width += (int) lround(dx);
		}
		if (seat->grab_edges & WLR_EDGE_TOP) {
			box.y += (int) lround(dy);
			box.height -= (int) lround(dy);
		} else if (seat->grab_edges & WLR_EDGE_BOTTOM) {
			box.height += (int) lround(dy);
		}
		int min_w = seat->server->settings.float_min_width;
		int min_h = seat->server->settings.float_min_height;
		if (box.width < min_w) {
			if (seat->grab_edges & WLR_EDGE_LEFT) {
				box.x -= min_w - box.width;
			}
			box.width = min_w;
		}
		if (box.height < min_h) {
			if (seat->grab_edges & WLR_EDGE_TOP) {
				box.y -= min_h - box.height;
			}
			box.height = min_h;
		}
	} else {
		return;
	}

	if (box.x == view->float_box.x && box.y == view->float_box.y && box.width == view->float_box.width &&
	    box.height == view->float_box.height) {
		return;
	}
	tile_float_update(view, box);
}

static void
seat_end_grab(struct ox_seat *seat)
{
	struct ox_view *view = seat->grab_view;
	enum ox_grab_mode mode = seat->grab_mode;
	seat->grab_mode = OX_GRAB_NONE;
	seat->grab_view = NULL;
	seat->grab_button = 0;
	seat->grab_edges = 0;
	if (mode == OX_GRAB_DIVIDER) {
		tile_divider_set(seat->server, seat->cursor->x);
		tile_arrange(seat->server);
		return;
	}
	if (view != NULL && view->on_stage) {
		if (mode == OX_GRAB_MOVE || mode == OX_GRAB_RESIZE) {
			tile_float_end(view);
		} else {
			tile_arrange(seat->server);
		}
	}
}

/* The view is going away: forget the grab without touching it. */
void
seat_cancel_grab(struct ox_seat *seat, struct ox_view *view)
{
	if (seat == NULL || seat->grab_view != view) {
		return;
	}
	seat->grab_mode = OX_GRAB_NONE;
	seat->grab_view = NULL;
	seat->grab_button = 0;
	seat->grab_edges = 0;
}

static void
handle_cursor_button(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, cursor_button);
	struct wlr_pointer_button_event *event = data;
	struct ox_server *server = seat->server;

	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		seat->logo_tap = false;

		struct ox_pointer_button *slot = pointer_button_add(seat, event->button);
		if (slot == NULL) {
			/* The slot array is only a safety net; a real mouse cannot
			 * have 16 buttons held at once.  Drop the event rather than
			 * leaking a release into a client. */
			return;
		}

		if (seat->grab_mode != OX_GRAB_NONE) {
			/* The compositor owns the pointer until the drag ends;
			 * swallow this button's press and its matching release. */
			return;
		}

		/* Wayland implicit grab: once a press went to a client, keep
		 * routing all pointer events to that surface until every such
		 * button is released.  In particular do not re-run hit-testing
		 * or start another compositor drag here. */
		if (pointer_client_buttons_held(seat)) {
			slot->swallowed = false;
			wlr_seat_pointer_notify_button(seat->seat, event->time_msec, event->button,
						       WL_POINTER_BUTTON_STATE_PRESSED);
			wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
			return;
		}

		/* The master divider can be dragged with a bare left click. */
		if (event->button == BTN_LEFT &&
		    tile_divider_hit(server, seat->cursor->x, seat->cursor->y)) {
			seat_begin_divider(seat);
			wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
			return;
		}

		/* Super+left drags a floating view around, Super+right resizes it. */
		if ((seat->modifiers & WLR_MODIFIER_LOGO) != 0 &&
		    (event->button == BTN_LEFT || event->button == BTN_RIGHT)) {
			double sx, sy;
			struct wlr_surface *surface = NULL;
			struct wlr_surface *layer_surface = NULL;
			struct ox_layer_surface *layer =
				layer_surface_at(server, seat->cursor->x, seat->cursor->y, &layer_surface, &sx, &sy,
						 NULL);
			struct ox_view *view = NULL;
			if (layer == NULL) {
				view = desktop_view_at(server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy,
						       NULL);
			}
			if (view != NULL && view_is_managed(view) && view->floating) {
				if (seat_begin_grab(seat, view, event->button)) {
					wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
					return;
				}
			}
		}

		double sx, sy;
		struct wlr_surface *surface = NULL;
		struct wlr_surface *layer_surface = NULL;
		struct ox_layer_surface *layer =
			layer_surface_at(server, seat->cursor->x, seat->cursor->y, &layer_surface, &sx, &sy, NULL);

		if (layer != NULL) {
			if (layer->layer_surface != NULL &&
			    layer->layer_surface->current.keyboard_interactive !=
				    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
				seat_focus_layer(seat, layer->layer_surface);
			}
		} else {
			struct ox_view *view =
				desktop_view_at(server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy, NULL);
			if (view != NULL && view != server->focused) {
				/* Click-to-focus; the click itself is forwarded
				 * to the application as usual. */
				seat_set_focus(seat, view);
			} else if (view == NULL && event->button == BTN_LEFT &&
				   suspend_click(server, seat->cursor->x, seat->cursor->y)) {
				/* A suspended-window card was clicked: launch the
				 * app and swallow the press (and its release). */
				wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
				return;
			}
		}

		/* Make sure pointer focus is on the exact surface under the
		 * cursor (popup/subsurface, layer surface or view) before the
		 * client sees the press. */
		process_cursor_motion(seat, event->time_msec, 0, 0, 0, 0);

		slot->swallowed = false;
		wlr_seat_pointer_notify_button(seat->seat, event->time_msec, event->button,
					       WL_POINTER_BUTTON_STATE_PRESSED);
		seat_pointer_begin_implicit_grab(seat);
		press_cursor_button(seat, &event->pointer->base, event->time_msec, event->button,
				    WL_POINTER_BUTTON_STATE_PRESSED, seat->cursor->x, seat->cursor->y);
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	struct ox_pointer_button *slot = pointer_button_find(seat, event->button);
	if (slot == NULL) {
		/* A release without a tracked press must not be injected into a
		 * client: it would end a drag that the client never started. */
		if (event->button == seat->grab_button && seat->grab_mode != OX_GRAB_NONE) {
			seat_end_grab(seat);
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	bool swallowed = slot->swallowed;
	slot->down = false;
	slot->button = 0;
	slot->swallowed = false;

	if (swallowed) {
		if (event->button == seat->grab_button && seat->grab_mode != OX_GRAB_NONE) {
			seat_end_grab(seat);
		}
		if (!pointer_client_buttons_held(seat) && seat->grab_mode == OX_GRAB_NONE) {
			process_cursor_motion(seat, event->time_msec, 0, 0, 0, 0);
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	wlr_seat_pointer_notify_button(seat->seat, event->time_msec, event->button,
				       WL_POINTER_BUTTON_STATE_RELEASED);
	if (!pointer_client_buttons_held(seat)) {
		seat_pointer_end_implicit_grab(seat);
		if (seat->grab_mode == OX_GRAB_NONE) {
			/* Re-evaluate hover focus at the release position: the
			 * drag may have ended over another window or the desktop. */
			process_cursor_motion(seat, event->time_msec, 0, 0, 0, 0);
		}
	}
	wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
}

/* ── Pointer constraints (games / remote desktops) ────────────────────
 *
 * Wayland clients cannot warp the pointer themselves.  A game that wants
 * mouse-look asks for a locked pointer: it hides the cursor and consumes
 * relative motion.  The compositor has to keep the pointer inside the
 * constraint region, otherwise the cursor reaches an output edge and the
 * camera stops turning.  We also use the client's cursor hint (or the
 * surface centre) when the lock is released, so opening Minecraft's
 * inventory puts the cursor in the middle of the screen again. */

struct ox_pointer_constraint {
	struct ox_seat *seat;
	struct wlr_pointer_constraint_v1 *constraint;
	struct wl_list link; // ox_seat::constraints
	struct wl_listener destroy;
	struct wl_listener set_region;
};

static void
seat_warp_to_constraint(struct ox_seat *seat, struct wlr_pointer_constraint_v1 *constraint)
{
	if (constraint == NULL || constraint->surface == NULL) {
		return;
	}

	struct ox_view *view = view_from_wlr_surface(constraint->surface);
	if (view == NULL || view->wlr_surface != constraint->surface) {
		return;
	}

	double sx, sy;
	if (constraint->current.cursor_hint.enabled) {
		sx = constraint->current.cursor_hint.x;
		sy = constraint->current.cursor_hint.y;
	} else {
		sx = constraint->surface->current.width / 2.0;
		sy = constraint->surface->current.height / 2.0;
	}

	double lx = view->lx + sx;
	double ly = view->ly + sy;
	wlr_log(WLR_INFO, "ox: warp-constraint %p %s hint %s (%.0f, %.0f) -> (%.0f, %.0f)",
		constraint,
		constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED ? "locked" : "confined",
		constraint->current.cursor_hint.enabled ? "on" : "off",
		constraint->current.cursor_hint.x,
		constraint->current.cursor_hint.y,
		sx, sy);
	if (!wlr_cursor_warp(seat->cursor, NULL, lx, ly)) {
		/* The hint can be outside the output during a resize; fall
		 * back to the middle of the view. */
		lx = view->lx + constraint->surface->current.width / 2.0;
		ly = view->ly + constraint->surface->current.height / 2.0;
		wlr_cursor_warp(seat->cursor, NULL, lx, ly);
		sx = constraint->surface->current.width / 2.0;
		sy = constraint->surface->current.height / 2.0;
	}

	/* Keep the seat's idea of the pointer position in sync without
	 * emitting a synthetic motion event to the client. */
	wlr_seat_pointer_warp(constraint->seat, sx, sy);
}

static void
seat_constrain(struct ox_seat *seat, struct wlr_pointer_constraint_v1 *constraint)
{
	if (seat->active_constraint == constraint) {
		return;
	}

	if (seat->active_constraint != NULL) {
		wlr_pointer_constraint_v1_send_deactivated(seat->active_constraint);
	}

	seat->active_constraint = constraint;
	if (constraint == NULL) {
		return;
	}

	wlr_pointer_constraint_v1_send_activated(constraint);
	seat_warp_to_constraint(seat, constraint);
}

static void
handle_pointer_constraint_set_region(struct wl_listener *listener, void *data)
{
	struct ox_pointer_constraint *pc = wl_container_of(listener, pc, set_region);
	if (pc->seat->active_constraint == pc->constraint &&
	    pc->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		seat_warp_to_constraint(pc->seat, pc->constraint);
	}
}

static void
handle_pointer_constraint_destroy(struct wl_listener *listener, void *data)
{
	struct ox_pointer_constraint *pc = wl_container_of(listener, pc, destroy);
	struct ox_seat *seat = pc->seat;
	struct wlr_pointer_constraint_v1 *constraint = pc->constraint;

	wl_list_remove(&pc->set_region.link);
	wl_list_remove(&pc->destroy.link);
	wl_list_remove(&pc->link);

	wlr_log(WLR_INFO, "ox: constraint %p destroyed (%s)",
		constraint, seat->active_constraint == constraint ? "was active" : "not active");

	if (seat->active_constraint == constraint) {
		/* Opening the inventory destroys the lock; leave the cursor
		 * where the game expects it (usually the centre). */
		seat_warp_to_constraint(seat, constraint);
		seat->active_constraint = NULL;
	}

	free(pc);
}

void
handle_new_pointer_constraint(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, new_pointer_constraint);
	struct wlr_pointer_constraint_v1 *constraint = data;
	struct ox_seat *seat = server->seat;

	if (seat == NULL || constraint->seat != seat->seat) {
		return;
	}

	struct ox_pointer_constraint *pc = calloc(1, sizeof(*pc));
	if (pc == NULL) {
		return;
	}
	pc->seat = seat;
	pc->constraint = constraint;
	pc->destroy.notify = handle_pointer_constraint_destroy;
	wl_signal_add(&constraint->events.destroy, &pc->destroy);
	pc->set_region.notify = handle_pointer_constraint_set_region;
	wl_signal_add(&constraint->events.set_region, &pc->set_region);
	wl_list_insert(&seat->constraints, &pc->link);

	wlr_log(WLR_INFO, "ox: new constraint %p %s surface=%p %dx%d focused=%s",
		constraint,
		constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED ? "locked" : "confined",
		(void *)constraint->surface,
		constraint->surface ? constraint->surface->current.width : 0,
		constraint->surface ? constraint->surface->current.height : 0,
		seat->seat->keyboard_state.focused_surface == constraint->surface ? "yes" : "no");

	/* Closing the inventory creates a fresh lock while the game is
	 * already focused; activate it immediately instead of waiting for
	 * another focus change. */
	if (seat->seat->keyboard_state.focused_surface == constraint->surface) {
		seat_constrain(seat, constraint);
	}
}

static void
seat_drop_constraints(struct ox_seat *seat)
{
	struct ox_pointer_constraint *pc, *tmp;
	wl_list_for_each_safe (pc, tmp, &seat->constraints, link) {
		wl_list_remove(&pc->destroy.link);
		wl_list_remove(&pc->set_region.link);
		wl_list_remove(&pc->link);
		free(pc);
	}
	seat->active_constraint = NULL;
}

static void
process_cursor_motion(struct ox_seat *seat, uint32_t time_msec, double dx, double dy, double dx_unaccel,
		      double dy_unaccel)
{
	if (seat->grab_mode != OX_GRAB_NONE) {
		seat_update_grab(seat);
		wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
		return;
	}

	/* A locked pointer must never reach an output edge.  Warp back to
	 * the client's hint before hit-testing, so the game stays under the
	 * pointer and the bar does not get spurious hover events. */
	if (seat->active_constraint != NULL &&
	    seat->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
	    (dx != 0 || dy != 0)) {
		seat_warp_to_constraint(seat, seat->active_constraint);
	}

	struct wlr_seat *wlr_seat = seat->seat;

	if (pointer_client_buttons_held(seat)) {
		/* Implicit pointer grab: keep sending motion to the surface
		 * that received the press, even after the cursor leaves its
		 * window.  Without this a drag outside the window loses
		 * pointer focus and the release never reaches the client. */
		struct wlr_surface *grab_surface = seat->pointer_grab_surface;
		struct wlr_scene_node *grab_node = seat->pointer_grab_node;
		if (grab_surface != NULL && grab_node != NULL &&
		    wlr_seat->pointer_state.focused_surface == grab_surface) {
			int origin_x, origin_y;
			if (wlr_scene_node_coords(grab_node, &origin_x, &origin_y) &&
			    time_msec != (uint32_t) -1) {
				double sx = seat->cursor->x - origin_x;
				double sy = seat->cursor->y - origin_y;
				wlr_seat_pointer_notify_motion(wlr_seat, time_msec, sx, sy);
			}
		} else if (grab_surface != NULL &&
			   wlr_seat->pointer_state.focused_surface != grab_surface) {
			/* Surface vanished while a button was held. */
			seat_pointer_end_implicit_grab(seat);
		}
	} else {
		double sx, sy;
		struct wlr_surface *surface = NULL;
		struct wlr_surface *layer_surface = NULL;
		struct wlr_scene_node *scene_node = NULL;
		struct ox_layer_surface *layer =
			layer_surface_at(seat->server, seat->cursor->x, seat->cursor->y, &layer_surface, &sx, &sy,
					 &scene_node);
		if (layer != NULL) {
			seat_pointer_enter(seat, layer_surface, scene_node, sx, sy);
			wlr_seat_pointer_notify_motion(wlr_seat, time_msec, sx, sy);
		} else {
			struct ox_view *view = desktop_view_at(seat->server, seat->cursor->x, seat->cursor->y,
							       &surface, &sx, &sy, &scene_node);
			if (!view) {
				seat_pointer_clear_focus_now(seat);
			} else {
				/* Фокус — только по клику и клавишам. Hover-фокус
				 * возвращал фокус окну под курсором от любого дрожания
				 * тачпада — переключение «не срабатывало». */
				struct ox_server *server = seat->server;
				seat_pointer_enter(seat, surface, scene_node, sx, sy);
				wlr_seat_pointer_notify_motion(wlr_seat, time_msec, sx, sy);

				/* Default is click-to-focus (hover used to steal focus from
				 * touchpad jitter); follow_mouse opts into Hyprland-style
				 * focus-under-cursor.  Pointer locks (games) never steal. */
				if (server->settings.follow_mouse > 0 && seat->active_constraint == NULL &&
				    view != server->focused) {
					seat_set_focus(seat, view);
				}

				/* Resize affordance on the master divider. */
				if (tile_divider_hit(server, seat->cursor->x, seat->cursor->y)) {
					wlr_cursor_set_xcursor(seat->cursor, server->xcursor_manager, "ew-resize");
				}
			}
		}
	}

	if (dx != 0 || dy != 0) {
		wlr_relative_pointer_manager_v1_send_relative_motion(seat->server->relative_pointer_manager, wlr_seat,
								     (uint64_t) time_msec * 1000, dx, dy, dx_unaccel,
								     dy_unaccel);
	}

	struct ox_drag_icon *drag_icon;
	wl_list_for_each (drag_icon, &seat->drag_icons, link) {
		drag_icon_update_position(drag_icon);
	}

	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_cursor_motion_absolute(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;

	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(seat->cursor, &event->pointer->base, event->x, event->y, &lx, &ly);

	double dx = lx - seat->cursor->x;
	double dy = ly - seat->cursor->y;

	wlr_cursor_warp_absolute(seat->cursor, &event->pointer->base, event->x, event->y);
	process_cursor_motion(seat, event->time_msec, dx, dy, dx, dy);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
handle_cursor_motion_relative(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, cursor_motion_relative);
	struct wlr_pointer_motion_event *event = data;

	wlr_cursor_move(seat->cursor, &event->pointer->base, event->delta_x, event->delta_y);
	process_cursor_motion(seat, event->time_msec, event->delta_x, event->delta_y, event->unaccel_dx,
			      event->unaccel_dy);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static void
drag_icon_update_position(struct ox_drag_icon *drag_icon)
{
	struct wlr_drag_icon *wlr_icon = drag_icon->wlr_drag_icon;
	struct ox_seat *seat = drag_icon->seat;
	struct wlr_touch_point *point;

	switch (wlr_icon->drag->grab_type) {
	case WLR_DRAG_GRAB_KEYBOARD:
		return;
	case WLR_DRAG_GRAB_KEYBOARD_POINTER:
		drag_icon->lx = seat->cursor->x;
		drag_icon->ly = seat->cursor->y;
		break;
	case WLR_DRAG_GRAB_KEYBOARD_TOUCH:
		point = wlr_seat_touch_get_point(seat->seat, wlr_icon->drag->touch_id);
		if (!point) {
			return;
		}
		drag_icon->lx = seat->touch_lx;
		drag_icon->ly = seat->touch_ly;
		break;
	}

	wlr_scene_node_set_position(&drag_icon->scene_tree->node, drag_icon->lx, drag_icon->ly);
}

static void
handle_drag_icon_destroy(struct wl_listener *listener, void *data)
{
	struct ox_drag_icon *drag_icon = wl_container_of(listener, drag_icon, destroy);

	wl_list_remove(&drag_icon->link);
	wl_list_remove(&drag_icon->destroy.link);
	wlr_scene_node_destroy(&drag_icon->scene_tree->node);
	free(drag_icon);
}

static void
handle_request_start_drag(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, request_start_drag);
	struct wlr_seat_request_start_drag_event *event = data;

	if (wlr_seat_validate_pointer_grab_serial(seat->seat, event->origin, event->serial)) {
		wlr_seat_start_pointer_drag(seat->seat, event->drag, event->serial);
		return;
	}

	struct wlr_touch_point *point;
	if (wlr_seat_validate_touch_grab_serial(seat->seat, event->origin, event->serial, &point)) {
		wlr_seat_start_touch_drag(seat->seat, event->drag, event->serial, point);
		return;
	}

	// TODO: tablet grabs
	wlr_log(WLR_DEBUG, "Ignoring start_drag request: could not validate pointer/touch serial %" PRIu32,
		event->serial);
	wlr_data_source_destroy(event->drag->source);
}

static void
handle_start_drag(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, start_drag);
	struct wlr_drag *wlr_drag = data;
	struct wlr_drag_icon *wlr_drag_icon = wlr_drag->icon;
	if (wlr_drag_icon == NULL) {
		return;
	}

	struct ox_drag_icon *drag_icon = calloc(1, sizeof(struct ox_drag_icon));
	if (!drag_icon) {
		return;
	}
	drag_icon->seat = seat;
	drag_icon->wlr_drag_icon = wlr_drag_icon;
	drag_icon->scene_tree = wlr_scene_subsurface_tree_create(&seat->server->scene->tree, wlr_drag_icon->surface);
	if (!drag_icon->scene_tree) {
		free(drag_icon);
		return;
	}

	drag_icon->destroy.notify = handle_drag_icon_destroy;
	wl_signal_add(&wlr_drag_icon->events.destroy, &drag_icon->destroy);

	wl_list_insert(&seat->drag_icons, &drag_icon->link);

	drag_icon_update_position(drag_icon);
}

static void
handle_destroy(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, destroy);
	wl_list_remove(&seat->destroy.link);
	wl_list_remove(&seat->cursor_motion_relative.link);
	wl_list_remove(&seat->cursor_motion_absolute.link);
	wl_list_remove(&seat->cursor_button.link);
	wl_list_remove(&seat->cursor_axis.link);
	wl_list_remove(&seat->cursor_frame.link);
	wl_list_remove(&seat->touch_down.link);
	wl_list_remove(&seat->touch_up.link);
	wl_list_remove(&seat->touch_motion.link);
	wl_list_remove(&seat->touch_frame.link);
	wl_list_remove(&seat->request_set_cursor.link);
	wl_list_remove(&seat->request_set_selection.link);
	wl_list_remove(&seat->request_set_primary_selection.link);

	struct ox_keyboard *kb, *kb_tmp;
	wl_list_for_each_safe (kb, kb_tmp, &seat->keyboards, link) {
		wl_list_remove(&kb->link);
		wl_list_remove(&kb->destroy.link);
		free(kb);
	}
	struct ox_keyboard_group *group, *group_tmp;
	wl_list_for_each_safe (group, group_tmp, &seat->keyboard_groups, link) {
		wlr_keyboard_group_destroy(group->wlr_group);
		free(group);
	}
	struct ox_pointer *pointer, *pointer_tmp;
	wl_list_for_each_safe (pointer, pointer_tmp, &seat->pointers, link) {
		handle_pointer_destroy(&pointer->destroy, NULL);
	}
	struct ox_touch *touch, *touch_tmp;
	wl_list_for_each_safe (touch, touch_tmp, &seat->touch, link) {
		handle_touch_destroy(&touch->destroy, NULL);
	}
	seat_drop_constraints(seat);
	pointer_focus_detach_node(seat);
	wl_list_remove(&seat->new_input.link);

	if (seat->cursor) {
		wlr_cursor_destroy(seat->cursor);
	}
	free(seat);
}

struct ox_seat *
seat_create(struct ox_server *server, struct wlr_backend *backend)
{
	struct ox_seat *seat = calloc(1, sizeof(struct ox_seat));
	if (!seat) {
		wlr_log(WLR_ERROR, "Cannot allocate seat");
		return NULL;
	}

	seat->seat = wlr_seat_create(server->wl_display, "default");
	if (!seat->seat) {
		wlr_log(WLR_ERROR, "Cannot allocate seat");
		free(seat);
		return NULL;
	}
	seat->server = server;
	seat->seat->data = seat;
	seat->destroy.notify = handle_destroy;
	wl_signal_add(&seat->seat->events.destroy, &seat->destroy);

	seat->cursor = wlr_cursor_create();
	if (!seat->cursor) {
		wlr_log(WLR_ERROR, "Unable to create cursor");
		wl_list_remove(&seat->destroy.link);
		free(seat);
		return NULL;
	}
	wlr_cursor_attach_output_layout(seat->cursor, server->output_layout);

	seat->cursor_motion_relative.notify = handle_cursor_motion_relative;
	wl_signal_add(&seat->cursor->events.motion, &seat->cursor_motion_relative);
	seat->cursor_motion_absolute.notify = handle_cursor_motion_absolute;
	wl_signal_add(&seat->cursor->events.motion_absolute, &seat->cursor_motion_absolute);
	seat->cursor_button.notify = handle_cursor_button;
	wl_signal_add(&seat->cursor->events.button, &seat->cursor_button);
	seat->cursor_axis.notify = handle_cursor_axis;
	wl_signal_add(&seat->cursor->events.axis, &seat->cursor_axis);
	seat->cursor_frame.notify = handle_cursor_frame;
	wl_signal_add(&seat->cursor->events.frame, &seat->cursor_frame);

	seat->touch_down.notify = handle_touch_down;
	wl_signal_add(&seat->cursor->events.touch_down, &seat->touch_down);
	seat->touch_up.notify = handle_touch_up;
	wl_signal_add(&seat->cursor->events.touch_up, &seat->touch_up);
	seat->touch_motion.notify = handle_touch_motion;
	wl_signal_add(&seat->cursor->events.touch_motion, &seat->touch_motion);
	seat->touch_frame.notify = handle_touch_frame;
	wl_signal_add(&seat->cursor->events.touch_frame, &seat->touch_frame);

	seat->request_set_cursor.notify = handle_request_set_cursor;
	wl_signal_add(&seat->seat->events.request_set_cursor, &seat->request_set_cursor);
	seat->request_set_selection.notify = handle_request_set_selection;
	wl_signal_add(&seat->seat->events.request_set_selection, &seat->request_set_selection);
	seat->request_set_primary_selection.notify = handle_request_set_primary_selection;
	wl_signal_add(&seat->seat->events.request_set_primary_selection, &seat->request_set_primary_selection);

	wl_list_init(&seat->keyboards);
	wl_list_init(&seat->keyboard_groups);
	wl_list_init(&seat->pointers);
	wl_list_init(&seat->touch);
	wl_list_init(&seat->constraints);
	wl_list_init(&seat->pointer_focus_node_destroy.link);

	seat->new_input.notify = handle_new_input;
	wl_signal_add(&backend->events.new_input, &seat->new_input);

	server->new_virtual_keyboard.notify = handle_virtual_keyboard;
	server->new_virtual_pointer.notify = handle_virtual_pointer;

	wl_list_init(&seat->drag_icons);
	seat->request_start_drag.notify = handle_request_start_drag;
	wl_signal_add(&seat->seat->events.request_start_drag, &seat->request_start_drag);
	seat->start_drag.notify = handle_start_drag;
	wl_signal_add(&seat->seat->events.start_drag, &seat->start_drag);

	return seat;
}

void
seat_focus_layer(struct ox_seat *seat, struct wlr_layer_surface_v1 *layer_surface)
{
	if (layer_surface == NULL || layer_surface->surface == NULL) {
		return;
	}

	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat->seat);
	if (keyboard != NULL) {
		wlr_seat_keyboard_notify_enter(seat->seat, layer_surface->surface, keyboard->keycodes,
					       keyboard->num_keycodes, &keyboard->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(seat->seat, layer_surface->surface, NULL, 0, NULL);
	}

	/* A layer surface (bar, launcher, lock screen) takes keyboard focus:
	 * release any game pointer lock while it is up. */
	seat_constrain(seat, NULL);
}

void
seat_restore_view_focus(struct ox_seat *seat)
{
	struct ox_view *view = seat->server->focused;
	if (view == NULL || view->wlr_surface == NULL) {
		wlr_seat_keyboard_notify_clear_focus(seat->seat);
		return;
	}

	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat->seat);
	if (keyboard != NULL) {
		wlr_seat_keyboard_notify_enter(seat->seat, view->wlr_surface, keyboard->keycodes,
					       keyboard->num_keycodes, &keyboard->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(seat->seat, view->wlr_surface, NULL, 0, NULL);
	}

	if (seat->server->pointer_constraints != NULL) {
		struct wlr_pointer_constraint_v1 *constraint =
			wlr_pointer_constraints_v1_constraint_for_surface(seat->server->pointer_constraints,
									  view->wlr_surface, seat->seat);
		seat_constrain(seat, constraint);
	}
}

void
seat_destroy(struct ox_seat *seat)
{
	if (!seat) {
		return;
	}

	wl_list_remove(&seat->request_start_drag.link);
	wl_list_remove(&seat->start_drag.link);

	struct ox_keyboard_group *keyboard_group, *keyboard_group_tmp;
	wl_list_for_each_safe (keyboard_group, keyboard_group_tmp, &seat->keyboard_groups, link) {
		keyboard_group_destroy(keyboard_group);
	}

	// Destroying the wlr seat will trigger the destroy handler on our seat,
	// which will in turn free it.
	wlr_seat_destroy(seat->seat);
}

struct ox_view *
seat_get_focus(struct ox_seat *seat)
{
	struct wlr_surface *prev_surface = seat->seat->keyboard_state.focused_surface;
	if (!prev_surface) {
		return NULL;
	}
	return view_from_wlr_surface(prev_surface);
}

void
seat_set_focus(struct ox_seat *seat, struct ox_view *view)
{
	struct ox_server *server = seat->server;
	struct wlr_seat *wlr_seat = seat->seat;
	struct ox_view *prev_view = seat_get_focus(seat);

	if (!view || prev_view == view) {
		return;
	}

#if OXIDE_HAS_XWAYLAND
	if (view->type == OXIDE_XWAYLAND_VIEW) {
		struct ox_xwayland_view *xwayland_view = xwayland_view_from_view(view);
		if (!wlr_xwayland_surface_override_redirect_wants_focus(xwayland_view->xwayland_surface)) {
			return;
		}
	}
#endif

	if (prev_view) {
		view_activate(prev_view, false);
	}

	tile_focus(server, view);

	view_activate(view, true);
	char *title = view_get_title(view);
	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		output_set_window_title(output, title);
	}
	free(title);

	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(wlr_seat);
	if (keyboard) {
		wlr_seat_keyboard_notify_enter(wlr_seat, view->wlr_surface, keyboard->keycodes, keyboard->num_keycodes,
					       &keyboard->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(wlr_seat, view->wlr_surface, NULL, 0, NULL);
	}

	if (server->pointer_constraints != NULL) {
		struct wlr_pointer_constraint_v1 *constraint =
			wlr_pointer_constraints_v1_constraint_for_surface(server->pointer_constraints,
									  view->wlr_surface, wlr_seat);
		seat_constrain(seat, constraint);
	}

	process_cursor_motion(seat, -1, 0, 0, 0, 0);
}

void
seat_center_cursor(struct ox_seat *seat)
{
	/* Place the cursor in the center of the output layout. */
	struct wlr_box layout_box;
	wlr_output_layout_get_box(seat->server->output_layout, NULL, &layout_box);
	wlr_cursor_warp(seat->cursor, NULL, layout_box.width / 2, layout_box.height / 2);
}
