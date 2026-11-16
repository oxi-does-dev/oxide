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
#include "layer.h"
#include "sitoa.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "util.h"
#include "view.h"
#if OXIDE_HAS_XWAYLAND
#include "xwayland.h"
#endif

static void drag_icon_update_position(struct ox_drag_icon *drag_icon);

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
desktop_view_at(struct ox_server *server, double lx, double ly, struct wlr_surface **surface, double *sx, double *sy)
{
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
	if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}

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
	return node->data;
}

static void
press_cursor_button(struct ox_seat *seat, struct wlr_input_device *device, uint32_t time, uint32_t button,
		    uint32_t state, double lx, double ly)
{
	struct ox_server *server = seat->server;

	if (state == WLR_BUTTON_PRESSED) {
		double sx, sy;
		struct wlr_surface *surface;
		struct ox_view *view = desktop_view_at(server, lx, ly, &surface, &sx, &sy);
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
		wlr_cursor_set_xcursor(seat->cursor, seat->server->xcursor_manager, DEFAULT_XCURSOR);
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

	/* Apply the pointer acceleration settings requested on the command
	 * line, if the device supports libinput configuration. */
	if (wlr_input_device_is_libinput(&wlr_pointer->base)) {
		struct libinput_device *libinput_device =
			wlr_libinput_get_device_handle(&wlr_pointer->base);
		if (libinput_device != NULL &&
				libinput_device_config_accel_is_available(libinput_device)) {
			if (seat->server->accel_speed_set) {
				libinput_device_config_accel_set_speed(libinput_device,
					seat->server->accel_speed);
			}
			if (seat->server->accel_profile != LIBINPUT_CONFIG_ACCEL_PROFILE_NONE &&
					(libinput_device_config_accel_get_profiles(libinput_device) &
						(enum libinput_config_accel_profile) seat->server->accel_profile)) {
				libinput_device_config_accel_set_profile(libinput_device,
					(enum libinput_config_accel_profile) seat->server->accel_profile);
			}
		}
	}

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
layout_short_name(const char *name, xkb_layout_index_t index, char *buf, size_t buflen)
{
	const char *env = getenv("XKB_DEFAULT_LAYOUT");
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

	layout_short_name(name, layout, buf, buflen);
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
	seat->modifiers = wlr_keyboard_get_modifiers(keyboard);
	wlr_seat_set_keyboard(seat->seat, keyboard);
	wlr_seat_keyboard_notify_modifiers(seat->seat, &keyboard->modifiers);

	seat_sync_layout(seat);

	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

static const char *
terminal_cmd(void)
{
	const char *terminal = getenv("OXIDE_TERMINAL");
	return (terminal != NULL && *terminal != '\0') ? terminal : "kitty";
}

static bool
handle_media_keybinding(struct ox_server *server, xkb_keysym_t sym)
{
	(void) server;

	switch (sym) {
	case XKB_KEY_XF86AudioRaiseVolume:
		ox_spawn("wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%+");
		return true;
	case XKB_KEY_XF86AudioLowerVolume:
		ox_spawn("wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%-");
		return true;
	case XKB_KEY_XF86AudioMute:
		ox_spawn("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
		return true;
	default:
		return false;
	}
}

/* Super-based actions, mirroring the driftwm bindings the user is used to
 * (see ~/.config/driftwm/config.toml).  Bindings match evdev keycodes, so
 * the layout (us/ru) does not matter: the same physical keys always fire. */
static bool
handle_logo_keybinding(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	bool shift = (modifiers & WLR_MODIFIER_SHIFT) != 0;
	bool alt = (modifiers & WLR_MODIFIER_ALT) != 0;
	bool ctrl = (modifiers & WLR_MODIFIER_CTRL) != 0;

	/* Assigned window combos (Super+Alt+Z → combo) shadow the built-in
	 * bindings: Super+3 switches to the window bound to it. */
	if (sitoa_slot_press(server, keycode, modifiers)) {
		return true;
	}

	/* Super+Alt+Z arms the assignment mode (the next Super-combo binds
	 * the focused window); Super+Alt+Space toggles floating. */
	if (alt) {
		if (keycode == KEY_Z && !shift && !ctrl) {
			sitoa_arm_assignment(server);
			return true;
		}
		/* Super+Alt+<combo> moves the focused window into the frame
		 * of the window bound to Super+<combo>. */
		if (sitoa_move_to_slot(server, keycode, modifiers)) {
			return true;
		}
		if (keycode == KEY_SPACE) {
			sitoa_toggle_floating(server);
			return true;
		}
		/* Super+Alt+R — live reload: сохранить сессию и перезапустить
		 * композитор тем же PID, окна вернутся сами. */
		if (keycode == KEY_R && !shift && !ctrl) {
			sitoa_reload(server);
			return true;
		}
		/* Super+Alt+Left/Right moves the window into the neighbouring
		 * frame (two windows share it, tiled); Super+Alt+Down pulls it
		 * back out into a frame of its own. */
		if (!shift && !ctrl) {
			if (keycode == KEY_LEFT) {
				sitoa_merge(server, -1);
				return true;
			}
			if (keycode == KEY_RIGHT) {
				sitoa_merge(server, 1);
				return true;
			}
			if (keycode == KEY_DOWN) {
				sitoa_unmerge(server);
				return true;
			}
		}
	}

	switch (keycode) {
	case KEY_ENTER:
	case KEY_KPENTER:
		ox_spawn(terminal_cmd());
		return true;
	case KEY_T:
		if (shift) {
			ox_spawn("alacritty");
		} else {
			ox_spawn("kitty");
		}
		return true;
	case KEY_Q:
		if (shift) {
			server_terminate(server);
		} else {
			sitoa_close_current(server);
		}
		return true;
	case KEY_W:
		if (shift) {
			/* Rotate the shell wallpaper. */
			ox_signal("wallpaper");
		} else {
			sitoa_overview_toggle(server);
		}
		return true;
	case KEY_D:
		ox_signal("launcher");
		return true;
	case KEY_V:
		if (shift) {
			/* Диктовка: сказал — текст печатается в активное окно. */
			ox_spawn_home(".local/bin/vox-capture", "--wtype");
			return true;
		}
		ox_signal("clipboard");
		return true;
	case KEY_A:
		if (!shift) {
			ox_signal("ai");
			return true;
		}
		return false;
	case KEY_F:
		sitoa_toggle_fullscreen(server);
		return true;
	case KEY_C:
		if (shift) {
			ox_spawn_home(".local/bin/rocksy-picker", "-a -f hex -q");
		} else if (server->overview) {
			/* In the grid, Super+C commits the selection. */
			sitoa_overview_close(server, true);
		} else {
			sitoa_maximize(server);
		}
		return true;
	case KEY_S:
		if (shift) {
			/* Сетку (Super+W) — долой: slurp читает экран как есть,
			 * миниатюры попадут в скрин с украденными координатами. */
			if (server->overview) {
				sitoa_overview_close(server, false);
			}
			ox_spawn_home(".local/bin/driftshell-shot", NULL);
			return true;
		}
		ox_signal("dash");
		return true;
	case KEY_R:
		if (shift) {
			if (server->overview) {
				sitoa_overview_close(server, false);
			}
			ox_spawn_home(".local/bin/driftshell-record", NULL);
			return true;
		}
		return false;
	case KEY_G:
		if (shift) {
			ox_signal("drawclear");
			return true;
		}
		if (ctrl) {
			ox_signal("drawcolor");
			return true;
		}
		return false;
	case KEY_L:
		/* Rice-lock: integrated shell draws the lock surface
		 * (ext_session_lock_v1 + PAM).  If the shell is down, fall back
		 * to swaylock. */
		if (server->shell_pid > 0 && kill(server->shell_pid, 0) == 0) {
			ox_signal("lock");
		} else {
			ox_spawn("swaylock -f -c 0a0f0f --grace-sec 2 -K");
		}
		return true;
	case KEY_LEFT:
	case KEY_K:
		sitoa_cycle(server, -1);
		return true;
	case KEY_RIGHT:
	case KEY_J:
		sitoa_cycle(server, shift ? -1 : 1);
		return true;
	default:
		return false;
	}
}

static bool
handle_keybinding(struct ox_server *server, uint32_t keycode, const xkb_keysym_t *syms, int nsyms,
		  uint32_t modifiers)
{
	/* The overview grid is modal for navigation: arrows/hjkl move the
	 * selection, Enter switches to it, Escape closes the grid. */
	if (server->overview && (modifiers & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL)) == 0) {
		switch (keycode) {
		case KEY_ESC:
			sitoa_overview_close(server, false);
			return true;
		case KEY_ENTER:
		case KEY_KPENTER:
			sitoa_overview_close(server, true);
			return true;
		case KEY_LEFT:
		case KEY_H:
			sitoa_overview_move(server, -1, 0);
			return true;
		case KEY_RIGHT:
		case KEY_L:
			sitoa_overview_move(server, 1, 0);
			return true;
		case KEY_UP:
		case KEY_K:
			sitoa_overview_move(server, 0, -1);
			return true;
		case KEY_DOWN:
		case KEY_J:
			sitoa_overview_move(server, 0, 1);
			return true;
		case KEY_TAB:
			sitoa_overview_move(server, 1, 0);
			return true;
		default:
			break;
		}
	}

	if ((modifiers & WLR_MODIFIER_LOGO) != 0) {
		return handle_logo_keybinding(server, keycode, modifiers);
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
			if (tap) {
				if (seat->server->assign_armed) {
					/* A bare Super tap cancels waiting. */
					sitoa_disarm_assignment(seat->server, "assign-off");
				} else {
					ox_signal("launcher");
				}
			}
		}
	} else if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		seat->logo_tap = false;
	}

	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		/* Assignment mode swallows the next Super-combo. */
		if (sitoa_assign_key(seat->server, event->keycode, modifiers)) {
			handled = true;
		} else {
			handled = handle_keybinding(seat->server, event->keycode, syms, nsyms, modifiers);
		}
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

	wlr_keyboard_set_repeat_info(&ox_group->wlr_group->keyboard, keyboard->repeat_info.rate,
				     keyboard->repeat_info.delay);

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

static void
handle_new_keyboard(struct ox_seat *seat, struct wlr_keyboard *keyboard, bool virtual)
{
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!context) {
		wlr_log(WLR_ERROR, "Unable to create XKB context");
		return;
	}

	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!keymap) {
		wlr_log(WLR_ERROR, "Unable to configure keyboard: keymap does not exist");
		xkb_context_unref(context);
		return;
	}

	wlr_log(WLR_DEBUG, "new keyboard: XKB_DEFAULT_LAYOUT=%s layouts=%u",
		getenv("XKB_DEFAULT_LAYOUT") != NULL ? getenv("XKB_DEFAULT_LAYOUT") : "(unset)",
		xkb_keymap_num_layouts(keymap));

	wlr_keyboard_set_keymap(keyboard, keymap);

	xkb_keymap_unref(keymap);
	xkb_context_unref(context);
	wlr_keyboard_set_repeat_info(keyboard, 25, 600);

	ox_keyboard_group_add(keyboard, seat, virtual);

	wlr_seat_set_keyboard(seat->seat, keyboard);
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
	struct ox_view *view = desktop_view_at(seat->server, lx, ly, &surface, &sx, &sy);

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
	struct ox_view *view = desktop_view_at(seat->server, lx, ly, &surface, &sx, &sy);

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

	/* In the grid, scrolling moves the selection.  Outside it, Super+scroll
	 * (or a horizontal two-finger swipe on the touchpad) cycles windows. */
	double threshold = (event->source == WL_POINTER_AXIS_SOURCE_FINGER) ? 60.0 : 12.0;

	if (server->overview) {
		server->axis_accum += event->delta;
		while (server->axis_accum >= threshold) {
			server->axis_accum -= threshold;
			sitoa_overview_move(server, 0, 1);
		}
		while (server->axis_accum <= -threshold) {
			server->axis_accum += threshold;
			sitoa_overview_move(server, 0, -1);
		}
		if (fabs(server->axis_accum) > 4.0 * threshold) {
			server->axis_accum = 0.0;
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	bool rotate = (seat->modifiers & WLR_MODIFIER_LOGO) != 0;
	/* Без Super НЕ крутим: горизонтальный свайп двумя пальцами
	 * срабатывал от случайных касаний у края тачпада — окна
	 * «сами» перескакивали. */

	if (rotate) {
		server->axis_accum += event->delta;
		while (server->axis_accum >= threshold) {
			server->axis_accum -= threshold;
			sitoa_cycle(server, 1);
		}
		while (server->axis_accum <= -threshold) {
			server->axis_accum += threshold;
			sitoa_cycle(server, -1);
		}
		if (fabs(server->axis_accum) > 4.0 * threshold) {
			server->axis_accum = 0.0;
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	wlr_seat_pointer_notify_axis(seat->seat, event->time_msec, event->orientation, event->delta,
				     event->delta_discrete, event->source, event->relative_direction);
	wlr_idle_notifier_v1_notify_activity(seat->server->idle, seat->seat);
}

/* ── Tiled-frame resize/move helpers ─────────────────────────────────── */

static void
tile_view_rect(struct ox_server *server, struct ox_view *view, struct wlr_box *out)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);
	struct wlr_box cell = frame_cell(server, view, &usable);
	int i = frame_index(server, view);
	int x = (i >= 0) ? frame_scene_x(server, i, &usable) : usable.x;
	x += cell.x - usable.x;
	out->x = x;
	out->y = usable.y;
	out->width = cell.width;
	out->height = usable.height;
}

/* Is the pointer over the vertical divider between two tiled windows in
 * the same frame?  Returns the left and right neighbours. */
static bool
tile_resize_pair(struct ox_server *server, double x, struct ox_view **left, struct ox_view **right)
{
	*left = NULL;
	*right = NULL;
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view) || view->floating || view->fullscreen) {
			continue;
		}
		struct wlr_box box;
		tile_view_rect(server, view, &box);
		if (x < box.x + box.width - 6 || x > box.x + box.width + 6) {
			continue;
		}
		struct ox_view *next = NULL;
		struct ox_view *v;
		bool found = false;
		wl_list_for_each (v, &server->strip, strip_link) {
			if (v == view) {
				found = true;
				continue;
			}
			if (!found) {
				continue;
			}
			if (!view_visible(v) || v->floating || v->fullscreen) {
				continue;
			}
			if (v->frame_id != view->frame_id) {
				break;
			}
			next = v;
			break;
		}
		if (next != NULL) {
			struct wlr_box lb, rb;
			tile_view_rect(server, view, &lb);
			tile_view_rect(server, next, &rb);
			wlr_log(WLR_INFO, "tile_resize_pair: FOUND left=%d (rightedge=%d) right=%d (leftedge=%d)",
				view->id, lb.x + lb.width, next->id, rb.x);
			*left = view;
			*right = next;
			return true;
		}
	}
	return false;
}

static void
seat_begin_tile_resize(struct ox_seat *seat, struct ox_view *left, struct ox_view *right)
{
	struct ox_server *server = seat->server;
	struct wlr_box lbox, rbox;
	tile_view_rect(server, left, &lbox);
	tile_view_rect(server, right, &rbox);

	seat->grab_mode = OX_GRAB_TILE_RESIZE;
	seat->grab_view = left;
	seat->grab_button = BTN_LEFT;
	seat->grab_x = seat->cursor->x;
	seat->grab_y = seat->cursor->y;
	seat->grab_tile_left = left;
	seat->grab_tile_right = right;
	seat->grab_tile_left_edge = lbox.x;
	seat->grab_tile_combined = (rbox.x + rbox.width) - lbox.x;
	double S = left->tile_weight + right->tile_weight;
	if (S <= 0.0) {
		S = 2.0;
	}
	seat->grab_tile_weight_sum = S;
	seat->grab_edges = 0;
	if (left != server->focused) {
		seat_set_focus(seat, left);
	}
}

static void
seat_begin_tile_move(struct ox_seat *seat, struct ox_view *view)
{
	seat->grab_mode = OX_GRAB_TILE_MOVE;
	seat->grab_view = view;
	seat->grab_button = BTN_LEFT;
	seat->grab_x = seat->cursor->x;
	seat->grab_y = seat->cursor->y;
	seat->grab_tile_moved = view;
	seat->grab_tile_last_target = NULL;
	seat->grab_edges = 0;
	if (view != seat->server->focused) {
		seat_set_focus(seat, view);
	}
}

#define OX_GRAB_MIN_W 160
#define OX_GRAB_MIN_H 100

static void
seat_begin_grab(struct ox_seat *seat, struct ox_view *view, uint32_t button)
{
	struct ox_server *server = seat->server;
	if (view == NULL || view->scene_tree == NULL || !view_is_managed(view)) {
		return;
	}

	/* Only floating windows can be moved or resized: a window in its strip
	 * frame is pinned to the frame and never overlaps its neighbours. */
	if (!view->floating) {
		return;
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

	sitoa_float_begin(view, box);
}

static void
seat_update_grab(struct ox_seat *seat)
{
	struct ox_view *view = seat->grab_view;
	if (view == NULL || view->scene_tree == NULL) {
		seat->grab_mode = OX_GRAB_NONE;
		seat->grab_view = NULL;
		return;
	}

	if (seat->grab_mode == OX_GRAB_TILE_RESIZE) {
		struct ox_server *server = seat->server;
		struct ox_view *l = seat->grab_tile_left;
		struct ox_view *r = seat->grab_tile_right;
		if (l == NULL || r == NULL) {
			return;
		}
		double left_edge = seat->grab_tile_left_edge;
		double combined = seat->grab_tile_combined;
		double min_px = 80.0;
		double border = seat->cursor->x;
		if (border < left_edge + min_px) {
			border = left_edge + min_px;
		}
		if (border > left_edge + combined - min_px) {
			border = left_edge + combined - min_px;
		}
		double new_left = border - left_edge;
		if (combined <= 0.0) {
			return;
		}
		double f = new_left / combined;
		double S = seat->grab_tile_weight_sum;
		l->tile_weight = S * f;
		r->tile_weight = S * (1.0 - f);
		if (l->tile_weight < 0.1) {
			l->tile_weight = 0.1;
		}
		if (r->tile_weight < 0.1) {
			r->tile_weight = 0.1;
		}
		sitoa_arrange(server);
		return;
	}

	if (seat->grab_mode == OX_GRAB_TILE_MOVE) {
		struct ox_server *server = seat->server;
		struct ox_view *moved = seat->grab_tile_moved;
		if (moved == NULL) {
			return;
		}
		double sx, sy;
		struct wlr_surface *surface = NULL;
		struct ox_view *hit = desktop_view_at(server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy);
		if (hit != NULL && view_visible(hit) && hit != moved && hit->frame_id == moved->frame_id &&
		    hit != seat->grab_tile_last_target) {
			wl_list_remove(&moved->strip_link);
			wl_list_insert(&hit->strip_link, &moved->strip_link);
			seat->grab_tile_last_target = hit;
			sitoa_arrange(server);
		}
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
		if (box.width < OX_GRAB_MIN_W) {
			if (seat->grab_edges & WLR_EDGE_LEFT) {
				box.x -= OX_GRAB_MIN_W - box.width;
			}
			box.width = OX_GRAB_MIN_W;
		}
		if (box.height < OX_GRAB_MIN_H) {
			if (seat->grab_edges & WLR_EDGE_TOP) {
				box.y -= OX_GRAB_MIN_H - box.height;
			}
			box.height = OX_GRAB_MIN_H;
		}
	} else {
		return;
	}

	if (box.x == view->float_box.x && box.y == view->float_box.y && box.width == view->float_box.width &&
	    box.height == view->float_box.height) {
		return;
	}
	sitoa_float_update(view, box);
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
	seat->grab_tile_left = NULL;
	seat->grab_tile_right = NULL;
	seat->grab_tile_moved = NULL;
	seat->grab_tile_last_target = NULL;
	if (view != NULL && view->on_stage) {
		if (mode == OX_GRAB_MOVE || mode == OX_GRAB_RESIZE) {
			sitoa_float_end(view);
		} else if (mode == OX_GRAB_TILE_RESIZE) {
			sitoa_arrange(seat->server);
		} else {
			sitoa_arrange(seat->server);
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
	seat->grab_tile_left = NULL;
	seat->grab_tile_right = NULL;
	seat->grab_tile_moved = NULL;
	seat->grab_tile_last_target = NULL;
}

static void
handle_cursor_button(struct wl_listener *listener, void *data)
{
	struct ox_seat *seat = wl_container_of(listener, seat, cursor_button);
	struct wlr_pointer_button_event *event = data;
	struct ox_server *server = seat->server;

	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		seat->logo_tap = false;
		/* A click is an explicit leave-the-mode gesture. */
		sitoa_disarm_assignment(server, "assign-off");
	}

	/* The grid is modal: a click picks a thumbnail, nothing is forwarded
	 * to the clients.  The release is swallowed as well. */
	if (server->overview) {
		if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
			sitoa_overview_click(server, seat->cursor->x, seat->cursor->y);
			seat->swallow_button = true;
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		/* Tile resize: drag the divider between two tiled windows in the
		 * same frame (no modifier needed). */
		if (event->button == BTN_LEFT && seat->grab_mode == OX_GRAB_NONE) {
			struct ox_view *tl = NULL, *tr = NULL;
			if (tile_resize_pair(server, seat->cursor->x, &tl, &tr)) {
				seat_begin_tile_resize(seat, tl, tr);
				seat->swallow_button = true;
				wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
				return;
			}
		}
		/* Tile move: Super+left on a tiled window reorders it within
		 * its frame. */
		if ((seat->modifiers & WLR_MODIFIER_LOGO) != 0 && event->button == BTN_LEFT &&
		    seat->grab_mode == OX_GRAB_NONE) {
			double sx, sy;
			struct wlr_surface *surface = NULL;
			struct ox_view *view = desktop_view_at(server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy);
			if (view != NULL && view_is_managed(view) && !view->floating && !view->fullscreen) {
				seat_begin_tile_move(seat, view);
				seat->swallow_button = true;
				wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
				return;
			}
		}
		/* Super+left drags a view around, Super+right resizes it. */
		if ((seat->modifiers & WLR_MODIFIER_LOGO) != 0 && seat->grab_mode == OX_GRAB_NONE &&
		    (event->button == BTN_LEFT || event->button == BTN_RIGHT)) {
			double sx, sy;
			struct wlr_surface *surface = NULL;
			struct wlr_surface *layer_surface = NULL;
			struct ox_layer_surface *layer =
				layer_surface_at(server, seat->cursor->x, seat->cursor->y, &layer_surface, &sx, &sy);
			struct ox_view *view = NULL;
			if (layer == NULL) {
				view = desktop_view_at(server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy);
			}
			if (view != NULL && view_is_managed(view) && view->floating) {
				seat_begin_grab(seat, view, event->button);
				wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
				return;
			}
		}

		if (seat->grab_mode != OX_GRAB_NONE) {
			/* Ignore other buttons while moving or resizing. */
			return;
		}

		double sx, sy;
		struct wlr_surface *surface = NULL;
		struct wlr_surface *layer_surface = NULL;
		struct ox_layer_surface *layer =
			layer_surface_at(server, seat->cursor->x, seat->cursor->y, &layer_surface, &sx, &sy);

		if (layer != NULL) {
			if (layer->layer_surface != NULL &&
			    layer->layer_surface->current.keyboard_interactive !=
				    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
				seat_focus_layer(seat, layer->layer_surface);
			}
		} else {
			struct ox_view *view =
				desktop_view_at(server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy);
			if (view != NULL && view != server->focused) {
				/* Click-to-focus; the click itself is forwarded
				 * to the application as usual. */
				seat_set_focus(seat, view);
			}
		}
	}

	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && seat->grab_mode != OX_GRAB_NONE) {
		if (event->button == seat->grab_button) {
			seat_end_grab(seat);
		}
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && seat->swallow_button) {
		seat->swallow_button = false;
		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

	wlr_seat_pointer_notify_button(seat->seat, event->time_msec, event->button, event->state);
	press_cursor_button(seat, &event->pointer->base, event->time_msec, event->button, event->state, seat->cursor->x,
			    seat->cursor->y);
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
	/* The grid does not forward pointer motion to the clients: the pointer
	 * in the overview is a pick cursor — windows activate on click, not
	 * on hover/hover-dwell, so simple cursor movement can never close the
	 * grid. */
	if (seat->server->overview) {
		struct ox_server *server = seat->server;
		wlr_seat_pointer_clear_focus(seat->seat);

		if (!server->assign_armed) {
			double sx, sy;
			struct wlr_surface *surface = NULL;
			struct ox_view *hit = desktop_view_at(server, seat->cursor->x,
							     seat->cursor->y, &surface, &sx, &sy);
			sitoa_overview_hover(server, hit);
		}

		wlr_idle_notifier_v1_notify_activity(server->idle, seat->seat);
		return;
	}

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

	double sx, sy;
	struct wlr_seat *wlr_seat = seat->seat;
	struct wlr_surface *surface = NULL;

	struct wlr_surface *layer_surface = NULL;
	struct ox_layer_surface *layer =
		layer_surface_at(seat->server, seat->cursor->x, seat->cursor->y, &layer_surface, &sx, &sy);
	if (layer != NULL) {
		wlr_seat_pointer_notify_enter(wlr_seat, layer_surface, sx, sy);
		wlr_seat_pointer_notify_motion(wlr_seat, time_msec, sx, sy);
	} else {
		struct ox_view *view =
			desktop_view_at(seat->server, seat->cursor->x, seat->cursor->y, &surface, &sx, &sy);
		if (!view) {
			wlr_seat_pointer_clear_focus(wlr_seat);
		} else {
			/* Фокус — только по клику и клавишам. Hover-фокус
			 * возвращал фокус окну под курсором от любого дрожания
			 * тачпада — переключение «не срабатывало». */
			struct ox_server *server = seat->server;
			wlr_seat_pointer_notify_enter(wlr_seat, surface, sx, sy);
			wlr_seat_pointer_notify_motion(wlr_seat, time_msec, sx, sy);

			/* Resize affordance on the divider between two tiled
			 * windows in the same frame. */
			if (!server->overview) {
				struct ox_view *tl = NULL, *tr = NULL;
				if (tile_resize_pair(server, seat->cursor->x, &tl, &tr)) {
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

	sitoa_focus(server, view);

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
