/*
 * Oxide: A Wayland kiosk.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "rocksy.h"
#include "tile.h"
#include "seat.h"
#include "server.h"
#include "session.h"
#include "util.h"
#include "view.h"

#define IPC_PATH_MAX 108
#define IPC_HEAD 24

struct ipc_client {
	struct wl_list link; // ox_server::ipc_clients
	struct ox_server *server;
	int fd;
	struct wl_event_source *source;
	bool subscribed;
	char buf[2048];
	size_t len;
};

struct ox_buf {
	char *data;
	size_t len;
	size_t cap;
	bool oom;
};

static void
buf_reserve(struct ox_buf *b, size_t extra)
{
	if (b->oom) {
		return;
	}
	if (b->len + extra + 1 <= b->cap) {
		return;
	}

	size_t cap = b->cap > 0 ? b->cap : 1024;
	while (cap < b->len + extra + 1) {
		cap *= 2;
	}

	char *data = realloc(b->data, cap);
	if (data == NULL) {
		b->oom = true;
		return;
	}
	b->data = data;
	b->cap = cap;
}

static void
buf_append(struct ox_buf *b, const char *s, size_t n)
{
	buf_reserve(b, n);
	if (b->oom) {
		return;
	}
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void
buf_puts(struct ox_buf *b, const char *s)
{
	buf_append(b, s, strlen(s));
}

static void
buf_putc(struct ox_buf *b, char c)
{
	buf_append(b, &c, 1);
}

static void
buf_printf(struct ox_buf *b, const char *fmt, ...)
{
	va_list ap, ap2;
	va_start(ap, fmt);
	va_copy(ap2, ap);
	int n = vsnprintf(NULL, 0, fmt, ap2);
	va_end(ap2);
	if (n < 0) {
		b->oom = true;
		va_end(ap);
		return;
	}
	buf_reserve(b, (size_t) n);
	if (!b->oom) {
		vsnprintf(b->data + b->len, (size_t) n + 1, fmt, ap);
		b->len += (size_t) n;
	}
	va_end(ap);
}

/* Escape a string for JSON.  Control characters (including the unit and
 * record separators used by driftshell-state) are escaped, so titles can be
 * passed through unchanged. */
static void
buf_json_string(struct ox_buf *b, const char *s)
{
	buf_putc(b, '"');
	for (const unsigned char *p = (const unsigned char *) s; p != NULL && *p != '\0'; p++) {
		switch (*p) {
		case '"':
			buf_puts(b, "\\\"");
			break;
		case '\\':
			buf_puts(b, "\\\\");
			break;
		case '\n':
			buf_puts(b, "\\n");
			break;
		case '\r':
			buf_puts(b, "\\r");
			break;
		case '\t':
			buf_puts(b, "\\t");
			break;
		default:
			if (*p < 0x20) {
				buf_printf(b, "\\u%04x", *p);
			} else {
				buf_putc(b, (char) *p);
			}
			break;
		}
	}
	buf_putc(b, '"');
}

static bool
ipc_socket_path_for(const char *display, char *buf, size_t buflen)
{
	const char *override = getenv("OXIDE_SOCKET");
	if (override != NULL && override[0] != '\0') {
		int n = snprintf(buf, buflen, "%s", override);
		return n > 0 && (size_t) n < buflen &&
		       (size_t) n < sizeof(((struct sockaddr_un *) 0)->sun_path);
	}

	if (display == NULL || display[0] == '\0') {
		return false;
	}

	int n;
	if (display[0] == '/') {
		const char *slash = strrchr(display, '/');
		if (slash == NULL) {
			return false;
		}
		n = snprintf(buf, buflen, "%.*s/oxide-%s.sock", (int) (slash - display), display, slash + 1);
	} else {
		const char *xdg = getenv("XDG_RUNTIME_DIR");
		if (xdg == NULL || xdg[0] == '\0') {
			return false;
		}
		n = snprintf(buf, buflen, "%s/oxide-%s.sock", xdg, display);
	}
	return n > 0 && (size_t) n < buflen &&
	       (size_t) n < sizeof(((struct sockaddr_un *) 0)->sun_path);
}

/* Fallback for clients started without WAYLAND_DISPLAY: look for the one
 * oxide socket in the runtime directory. */
static bool
ipc_find_socket(char *buf, size_t buflen)
{
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	if (xdg == NULL || xdg[0] == '\0') {
		return false;
	}

	DIR *dir = opendir(xdg);
	if (dir == NULL) {
		return false;
	}

	bool found = false;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "oxide-", 6) != 0) {
			continue;
		}
		size_t len = strlen(de->d_name);
		if (len < 11 || strcmp(de->d_name + len - 5, ".sock") != 0) {
			continue;
		}
		int n = snprintf(buf, buflen, "%s/%s", xdg, de->d_name);
		if (n > 0 && (size_t) n < buflen) {
			found = true;
			break;
		}
	}
	closedir(dir);
	return found;
}

static bool
ipc_send(struct ipc_client *client, const char *data, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(client->fd, data + off, len - off);
		if (n > 0) {
			off += (size_t) n;
			continue;
		}
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd = {.fd = client->fd, .events = POLLOUT};
			int pr;
			do {
				pr = poll(&pfd, 1, 250);
			} while (pr < 0 && errno == EINTR);
			if (pr > 0 && (pfd.revents & POLLOUT) != 0) {
				continue;
			}
		}
		return false;
	}
	return true;
}

static void
ipc_client_destroy(struct ipc_client *client)
{
	if (client->source != NULL) {
		wl_event_source_remove(client->source);
		client->source = NULL;
	}
	if (client->fd >= 0) {
		close(client->fd);
		client->fd = -1;
	}
	wl_list_remove(&client->link);
	free(client);
}

static const char *
ipc_layout_name(struct ox_server *server, char *buf, size_t buflen)
{
	if (!seat_layout_name(server->seat, buf, buflen)) {
		snprintf(buf, buflen, "us");
	}
	return buf;
}

static void
ipc_snapshot(struct ox_server *server, struct ox_buf *b)
{
	char layout[32];
	ipc_layout_name(server, layout, sizeof layout);

	buf_puts(b, "{\"State\":{\"layout_short\":");
	buf_json_string(b, layout);
	/* Snapshot format version: consumers (Rocksy's driftshell-state)
	 * append it as a trailing field and can reject unknown layouts
	 * instead of parsing garbage after a format change. */
	buf_puts(b, ",\"version\":1,\"mode\":\"tile\",\"overview\":false,\"assigning\":false");
	/* Active workspace (1-based) and total count: the shell bar draws a
	 * full 1..N strip, including empty workspaces, so it needs both. */
	buf_printf(b, ",\"workspace\":%d,\"workspace_count\":%d",
		   server->workspace + 1, server->settings.workspaces);
	buf_printf(b, ",\"accel_speed\":%.2f,\"accel_profile\":", server->accel_speed);
	buf_json_string(b, seat_accel_profile_name(server->seat));
	/* Rocksy canvas coordinates (driftwm parity): origin at the centre
	 * of the output layout box, Y up, camera fixed at 0,0 zoom 1 (Oxide
	 * has no pan/zoom camera).  The shell hit-tests winAt() and anchors
	 * drawing strokes to window centres in exactly this convention;
	 * raw lx/ly (top-left, Y down) made strokes miss their windows. */
	struct wlr_box usable, full;
	tile_geometry(server, &usable, &full);
	double center_x = (double) full.x + (double) full.width / 2.0;
	double center_y = (double) full.y + (double) full.height / 2.0;
	(void) usable;
	buf_puts(b, ",\"camera\":[0,0],\"zoom\":1");
	buf_puts(b, ",\"windows\":[");

	bool first = true;
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_is_managed(view)) {
			continue;
		}

		char *title = view_get_title(view);
		char *app_id = view_get_app_id(view);

		if (!first) {
			buf_putc(b, ',');
		}
		first = false;

		buf_printf(b, "{\"id\":%u,\"app_id\":", view->id);
		buf_json_string(b, app_id != NULL && app_id[0] != '\0' ? app_id : "-");
		buf_puts(b, ",\"title\":");
		buf_json_string(b, title != NULL ? title : "");
		buf_puts(b, ",\"is_focused\":");
		buf_puts(b, view == server->focused ? "true" : "false");
		buf_puts(b, ",\"floating\":");
		buf_puts(b, view->floating ? "true" : "false");
		buf_puts(b, ",\"fullscreen\":");
		buf_puts(b, view->fullscreen ? "true" : "false");
		buf_puts(b, ",\"maximized\":");
		buf_puts(b, view->maximized ? "true" : "false");
		buf_puts(b, ",\"slot\":null");
		buf_puts(b, ",\"frame\":");
		buf_printf(b, "%d", tile_workspace_number(view));
		buf_puts(b, ",\"frame_size\":");
		buf_printf(b, "%d", tile_workspace_size(view));
		buf_puts(b, ",\"position\":[");
		int px = (int) lround((double) view->lx + (double) view->conf_w / 2.0 - center_x);
		int py = (int) lround(center_y - ((double) view->ly + (double) view->conf_h / 2.0));
		buf_printf(b, "%d,%d]", px, py);
		buf_puts(b, ",\"size\":[");
		buf_printf(b, "%d,%d]", view->conf_w, view->conf_h);
		buf_putc(b, '}');

		free(title);
		free(app_id);
	}

	buf_puts(b, "]}}\n");
}

static bool
send_snapshot(struct ipc_client *client)
{
	struct ox_buf b = {0};
	ipc_snapshot(client->server, &b);
	bool ok = !b.oom && ipc_send(client, b.data, b.len);
	free(b.data);
	return ok;
}

static struct ox_view *
find_view_by_id(struct ox_server *server, uint32_t id)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (view->id == id && view_is_managed(view)) {
			return view;
		}
	}
	return NULL;
}

static struct ox_view *
find_view_by_query(struct ox_server *server, const char *query)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_is_managed(view)) {
			continue;
		}
		char *app_id = view_get_app_id(view);
		char *title = view_get_title(view);
		bool match = (app_id != NULL && strstr(app_id, query) != NULL) ||
			     (title != NULL && strstr(title, query) != NULL);
		free(app_id);
		free(title);
		if (match) {
			return view;
		}
	}
	return NULL;
}

static void
reply_focused(struct ox_buf *b, struct ox_view *view, bool json)
{
	if (!json) {
		if (view == NULL) {
			buf_puts(b, "(none)\n");
			return;
		}
		char *title = view_get_title(view);
		char *app_id = view_get_app_id(view);
		buf_printf(b, "%u: %s\n", view->id, title != NULL && title[0] != '\0' ? title
											 : (app_id != NULL ? app_id : ""));
		free(title);
		free(app_id);
		return;
	}

	buf_puts(b, "{\"Ok\":{\"Focused\":");
	if (view == NULL) {
		buf_puts(b, "null}}\n");
		return;
	}
	char *title = view_get_title(view);
	char *app_id = view_get_app_id(view);
	buf_printf(b, "{\"id\":%u,\"app_id\":", view->id);
	buf_json_string(b, app_id != NULL ? app_id : "");
	buf_puts(b, ",\"title\":");
	buf_json_string(b, title != NULL ? title : "");
	buf_puts(b, "}}}\n");
	free(title);
	free(app_id);
}

/* A runtime `setoption` wins over the flag the session was launched
 * with, for that key only; everything else keeps its CLI override. */
static void
clear_cli_override_for_key(struct ox_server *server, const char *key)
{
	if (strcasecmp(key, "accel_speed") == 0 || strcasecmp(key, "sensitivity") == 0) {
		server->accel_speed_cli_set = false;
	} else if (strcasecmp(key, "accel_profile") == 0 || strcasecmp(key, "profile") == 0) {
		server->accel_profile_cli_set = false;
	} else if (strcasecmp(key, "output_mode") == 0 || strcasecmp(key, "multi_output_mode") == 0) {
		server->output_mode_cli_set = false;
	} else if (strcasecmp(key, "server_decoration") == 0 || strcasecmp(key, "decoration") == 0) {
		server->xdg_decoration_cli_set = false;
	} else if (strcasecmp(key, "log_level") == 0 || strcasecmp(key, "debug") == 0) {
		server->log_level_cli_set = false;
	} else if (strcasecmp(key, "allow_vt_switch") == 0 || strcasecmp(key, "vt_switch") == 0) {
		server->vt_switch_cli_set = false;
	} else if (strcasecmp(key, "xwayland") == 0) {
		server->xwayland_cli_set = false;
	}
}

/* Returns true when the connection should stay open. */
static bool
handle_command(struct ipc_client *client, char *line)
{
	struct ox_server *server = client->server;

	char *argv[24];
	int argc = 0;
	char *save = NULL;
	for (char *tok = strtok_r(line, "\x1f", &save); tok != NULL && argc < 24;
	     tok = strtok_r(NULL, "\x1f", &save)) {
		argv[argc++] = tok;
	}
	if (argc == 0) {
		return false;
	}

	const char *cmd = argv[0];
	struct ox_buf b = {0};

	if (strcmp(cmd, "state") == 0) {
		bool ok = send_snapshot(client);
		(void) ok;
		return false;
	}

	if (strcmp(cmd, "subscribe") == 0) {
		client->subscribed = true;
		if (!send_snapshot(client)) {
			return false;
		}
		return true;
	}

	if (strcmp(cmd, "layout") == 0) {
		char layout[32];
		ipc_layout_name(server, layout, sizeof layout);
		bool json = argc > 1 && strcmp(argv[1], "--json") == 0;
		if (json) {
			buf_puts(&b, "{\"State\":{\"layout_short\":");
			buf_json_string(&b, layout);
			buf_puts(&b, "}}\n");
		} else {
			buf_printf(&b, "%s\n", layout);
		}
		bool ok = !b.oom && ipc_send(client, b.data, b.len);
		(void) ok;
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "accel") == 0) {
		if (argc == 1) {
			buf_printf(&b, "%.2f %s\n", server->accel_speed,
				   seat_accel_profile_name(server->seat));
		} else {
			char *end = NULL;
			double speed = strtod(argv[1], &end);
			if (end == argv[1] || *end != '\0' ||
					!seat_set_accel_speed(server->seat, speed)) {
				buf_puts(&b, "{\"Err\":\"invalid acceleration speed, expected -1.0..1.0\"}\n");
			} else {
				buf_puts(&b, "{\"Ok\":true}\n");
			}
		}
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "accel-profile") == 0) {
		if (argc == 1) {
			buf_printf(&b, "%s\n", seat_accel_profile_name(server->seat));
		} else if (seat_set_accel_profile_name(server->seat, argv[1])) {
			buf_puts(&b, "{\"Ok\":true}\n");
		} else {
			buf_puts(&b, "{\"Err\":\"invalid acceleration profile, expected adaptive or flat\"}\n");
		}
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "reload-config") == 0) {
		if (server_reload_config(server)) {
			buf_puts(&b, "{\"Ok\":true}\n");
		} else {
			buf_puts(&b, "{\"Err\":\"config reload failed\"}\n");
		}
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "getoption") == 0 || strcmp(cmd, "get") == 0) {
		char value[OX_COMMAND_MAX];
		if (argc < 2) {
			buf_puts(&b, "{\"Err\":\"option missing\"}\n");
		} else if (settings_get_value(&server->settings, argv[1], value, sizeof(value))) {
			buf_printf(&b, "%s\n", value);
		} else {
			buf_puts(&b, "{\"Err\":\"unknown option\"}\n");
		}
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "setoption") == 0 || strcmp(cmd, "set") == 0 || strcmp(cmd, "keyword") == 0) {
		if (argc < 3) {
			buf_puts(&b, "{\"Err\":\"option and value required\"}\n");
		} else if (settings_set_value(&server->settings, argv[1], argv[2])) {
			clear_cli_override_for_key(server, argv[1]);
			server_apply_settings(server);
			if (strcasecmp(argv[1], "shell") == 0 || strcasecmp(argv[1], "shell_command") == 0) {
				rocksy_reload(server);
			}
			buf_puts(&b, "{\"Ok\":true}\n");
		} else {
			buf_puts(&b, "{\"Err\":\"invalid or unknown option\"}\n");
		}
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "focus") == 0) {
		if (argc == 1 || strcmp(argv[1], "--json") == 0) {
			reply_focused(&b, server->focused, argc > 1);
			(void) (!b.oom && ipc_send(client, b.data, b.len));
			free(b.data);
			return false;
		}

		struct ox_view *target = NULL;
		if (strcmp(argv[1], "--id") == 0 && argc > 2) {
			char *end = NULL;
			unsigned long id = strtoul(argv[2], &end, 10);
			if (end != NULL && *end == '\0') {
				target = find_view_by_id(server, (uint32_t) id);
			}
		} else {
			target = find_view_by_query(server, argv[1]);
		}

		if (target == NULL) {
			buf_puts(&b, "{\"Err\":\"window not found\"}\n");
			(void) (!b.oom && ipc_send(client, b.data, b.len));
			free(b.data);
			return false;
		}

		seat_set_focus(server->seat, target);
		buf_printf(&b, "{\"Ok\":{\"id\":%u}}\n", target->id);
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	if (strcmp(cmd, "action") == 0) {
		if (argc < 2) {
			buf_puts(&b, "{\"Err\":\"action missing\"}\n");
			(void) (!b.oom && ipc_send(client, b.data, b.len));
			free(b.data);
			return false;
		}

		const char *action = argv[1];
		bool ok = false;
		bool known = true;

		if (strcmp(action, "switch-layout") == 0) {
			const char *dir = argc > 2 ? argv[2] : "next";
			int step = strcmp(dir, "prev") == 0 ? -1 : 1;
			ok = seat_switch_layout(server->seat, step);
			seat_sync_layout(server->seat);
		} else if (strcmp(action, "cycle") == 0) {
			const char *dir = argc > 2 ? argv[2] : "next";
			tile_cycle(server, strcmp(dir, "prev") == 0 ? -1 : 1);
			ok = true;
		} else if (strcmp(action, "close-window") == 0) {
			if (server->focused != NULL) {
				tile_close_current(server);
				ok = true;
			}
		} else if (strcmp(action, "fullscreen") == 0) {
			const char *mode = argc > 2 ? argv[2] : "toggle";
			if (strcmp(mode, "on") == 0) {
				if (server->focused != NULL) {
					view_set_fullscreen(server->focused, true);
				}
			} else if (strcmp(mode, "off") == 0) {
				if (server->focused != NULL) {
					view_set_fullscreen(server->focused, false);
				}
			} else {
				tile_toggle_fullscreen(server);
			}
			ok = true;
		} else if (strcmp(action, "maximize-window") == 0) {
			/* Super+Alt+F: fill the usable area, panels stay
			 * visible (not fullscreen).  Optional on|off|toggle. */
			const char *mode = argc > 2 ? argv[2] : "toggle";
			if (server->focused != NULL) {
				if (strcmp(mode, "on") == 0) {
					tile_set_maximized(server->focused, true);
				} else if (strcmp(mode, "off") == 0) {
					tile_set_maximized(server->focused, false);
				} else {
					tile_toggle_maximized(server);
				}
				ok = true;
			}
		} else if (strcmp(action, "maximize") == 0 || strcmp(action, "master") == 0) {
			tile_zoom_master(server);
			ok = true;
		} else if (strcmp(action, "swap") == 0) {
			const char *dir = argc > 2 ? argv[2] : "next";
			tile_swap(server, strcmp(dir, "prev") == 0 ? -1 : 1);
			ok = true;
		} else if (strcmp(action, "float-toggle") == 0) {
			tile_toggle_floating(server);
			ok = true;
		} else if (strcmp(action, "tile") == 0) {
			tile_tile_current(server);
			ok = true;
		} else if (strcmp(action, "workspace") == 0) {
			int n = argc > 2 ? atoi(argv[2]) : 1;
			tile_set_workspace(server, n - 1);
			ok = true;
		} else if (strcmp(action, "move-workspace") == 0) {
			int n = argc > 2 ? atoi(argv[2]) : 1;
			tile_move_to_workspace(server, n - 1);
			ok = true;
		} else if (strcmp(action, "wallpaper") == 0) {
			/* The shell rotates ~/Pictures/wallpapers on this signal. */
			ox_signal("wallpaper");
			ok = true;
		} else if (strcmp(action, "accel") == 0) {
			if (argc > 2) {
				char *end = NULL;
				double speed = strtod(argv[2], &end);
				ok = end != argv[2] && *end == '\0' &&
				     seat_set_accel_speed(server->seat, speed);
			}
		} else if (strcmp(action, "accel-profile") == 0) {
			ok = argc > 2 && seat_set_accel_profile_name(server->seat, argv[2]);
		} else if (strcmp(action, "reload") == 0) {
			/* Live reload: сохранить сессию и exec себя заново. */
			session_reload(server);
			ok = true;
		} else if (strcmp(action, "reload-config") == 0) {
			ok = server_reload_config(server);
		} else if (strcmp(action, "quit") == 0) {
			server_terminate(server);
			ok = true;
		} else {
			known = false;
		}

		if (ok) {
			buf_puts(&b, "{\"Ok\":true}\n");
		} else if (known) {
			buf_puts(&b, "{\"Err\":\"action failed\"}\n");
		} else {
			buf_puts(&b, "{\"Err\":\"unknown action\"}\n");
		}
		(void) (!b.oom && ipc_send(client, b.data, b.len));
		free(b.data);
		return false;
	}

	buf_puts(&b, "{\"Err\":\"unknown command\"}\n");
	(void) (!b.oom && ipc_send(client, b.data, b.len));
	free(b.data);
	return false;
}

static int
handle_client_read(int fd, uint32_t mask, void *data)
{
	struct ipc_client *client = data;

	if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) != 0) {
		ipc_client_destroy(client);
		return 0;
	}

	ssize_t n = read(fd, client->buf + client->len, sizeof(client->buf) - 1 - client->len);
	if (n == 0) {
		ipc_client_destroy(client);
		return 0;
	}
	if (n < 0) {
		if (errno == EINTR || errno == EAGAIN) {
			return 0;
		}
		ipc_client_destroy(client);
		return 0;
	}

	client->len += (size_t) n;
	client->buf[client->len] = '\0';

	char *newline = strchr(client->buf, '\n');
	if (newline == NULL) {
		if (client->len >= sizeof(client->buf) - 1) {
			ipc_client_destroy(client);
		}
		return 0;
	}
	*newline = '\0';

	if (!handle_command(client, client->buf)) {
		ipc_client_destroy(client);
	} else {
		client->len = 0;
		client->buf[0] = '\0';
	}
	return 0;
}

static int
handle_accept(int fd, uint32_t mask, void *data)
{
	struct ox_server *server = data;
	if ((mask & WL_EVENT_READABLE) == 0) {
		return 0;
	}

	for (;;) {
		int cfd = accept(fd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				break;
			}
			wlr_log_errno(WLR_ERROR, "IPC accept failed");
			break;
		}

		fcntl(cfd, F_SETFD, FD_CLOEXEC);
		int flags = fcntl(cfd, F_GETFL, 0);
		if (flags >= 0) {
			fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
		}

		struct ipc_client *client = calloc(1, sizeof(*client));
		if (client == NULL) {
			close(cfd);
			continue;
		}
		client->server = server;
		client->fd = cfd;
		client->source = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), cfd,
						      WL_EVENT_READABLE, handle_client_read, client);
		if (client->source == NULL) {
			close(cfd);
			free(client);
			continue;
		}
		wl_list_insert(&server->ipc_clients, &client->link);
	}
	return 0;
}

bool
ipc_init(struct ox_server *server, const char *display)
{
	wl_list_init(&server->ipc_clients);
	server->ipc_source = NULL;
	server->layout_valid = false;

	if (!ipc_socket_path_for(display, server->ipc_path, sizeof(server->ipc_path))) {
		wlr_log(WLR_ERROR, "Cannot determine the IPC socket path");
		return false;
	}

	unlink(server->ipc_path);

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		wlr_log_errno(WLR_ERROR, "Cannot create the IPC socket");
		return false;
	}

	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", server->ipc_path);
	if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
		wlr_log_errno(WLR_ERROR, "Cannot bind the IPC socket %s", server->ipc_path);
		close(fd);
		return false;
	}
	chmod(server->ipc_path, 0600);

	if (listen(fd, 16) < 0) {
		wlr_log_errno(WLR_ERROR, "Cannot listen on the IPC socket");
		close(fd);
		unlink(server->ipc_path);
		return false;
	}

	server->ipc_source = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), fd,
						  WL_EVENT_READABLE, handle_accept, server);
	if (server->ipc_source == NULL) {
		close(fd);
		unlink(server->ipc_path);
		return false;
	}

	wlr_log(WLR_INFO, "IPC socket at %s", server->ipc_path);
	return true;
}

void
ipc_destroy(struct ox_server *server)
{
	/* Never initialized (early startup failure): the lists are zeroed and
	 * must not be walked. */
	if (server->ipc_source == NULL) {
		return;
	}

	wl_event_source_remove(server->ipc_source);
	server->ipc_source = NULL;

	struct ipc_client *client, *tmp;
	wl_list_for_each_safe (client, tmp, &server->ipc_clients, link) {
		ipc_client_destroy(client);
	}

	if (server->ipc_path[0] != '\0') {
		unlink(server->ipc_path);
		server->ipc_path[0] = '\0';
	}
}

void
ipc_broadcast(struct ox_server *server)
{
	if (server->ipc_source == NULL || wl_list_empty(&server->ipc_clients)) {
		return;
	}

	struct ox_buf b = {0};
	ipc_snapshot(server, &b);
	if (b.oom) {
		free(b.data);
		return;
	}

	struct ipc_client *client, *tmp;
	wl_list_for_each_safe (client, tmp, &server->ipc_clients, link) {
		if (!client->subscribed) {
			continue;
		}
		if (!ipc_send(client, b.data, b.len)) {
			ipc_client_destroy(client);
		}
	}
	free(b.data);
}

int
ipc_client(int argc, char *argv[])
{
	if (argc < 2) {
		fprintf(stderr, "usage: oxide msg <command> [args...]\n");
		return 2;
	}

	char path[IPC_PATH_MAX];
	const char *display = getenv("WAYLAND_DISPLAY");
	bool have_path = ipc_socket_path_for(display, path, sizeof path);

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		fprintf(stderr, "oxide msg: cannot create a socket: %s\n", strerror(errno));
		return 1;
	}

	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", have_path ? path : "");
	bool connected = have_path && connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0;
	if (!connected) {
		close(fd);
		fd = -1;
		if (ipc_find_socket(path, sizeof path)) {
			fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
			if (fd >= 0) {
				snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
				connected = connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0;
			}
		}
	}
	if (!connected) {
		if (fd >= 0) {
			close(fd);
		}
		fprintf(stderr, "oxide msg: cannot connect to the compositor\n");
		return 1;
	}

	struct ox_buf b = {0};
	/* argv[0] is "msg" itself. */
	for (int i = 1; i < argc; i++) {
		if (i > 1) {
			buf_putc(&b, '\x1f');
		}
		buf_puts(&b, argv[i]);
	}
	buf_putc(&b, '\n');
	if (b.oom) {
		free(b.data);
		close(fd);
		fprintf(stderr, "oxide msg: out of memory\n");
		return 1;
	}

	size_t off = 0;
	while (off < b.len) {
		ssize_t n = write(fd, b.data + off, b.len - off);
		if (n > 0) {
			off += (size_t) n;
			continue;
		}
		if (n < 0 && errno == EINTR) {
			continue;
		}
		free(b.data);
		close(fd);
		fprintf(stderr, "oxide msg: cannot send the request\n");
		return 1;
	}
	free(b.data);

	char head[IPC_HEAD];
	size_t head_len = 0;
	bool error = false;
	char buf[4096];

	for (;;) {
		ssize_t n = read(fd, buf, sizeof buf);
		if (n > 0) {
			size_t take = (size_t) n;
			if (head_len < sizeof(head) - 1) {
				size_t room = sizeof(head) - 1 - head_len;
				size_t copy = take < room ? take : room;
				memcpy(head + head_len, buf, copy);
				head_len += copy;
				head[head_len] = '\0';
				if (strstr(head, "\"Err\"") != NULL) {
					error = true;
				}
			}

			size_t written = 0;
			while (written < take) {
				ssize_t w = write(STDOUT_FILENO, buf + written, take - written);
				if (w > 0) {
					written += (size_t) w;
					continue;
				}
				if (w < 0 && errno == EINTR) {
					continue;
				}
				close(fd);
				return 1;
			}
			continue;
		}
		if (n == 0) {
			break;
		}
		if (errno == EINTR) {
			continue;
		}
		close(fd);
		fprintf(stderr, "oxide msg: connection lost: %s\n", strerror(errno));
		return 1;
	}

	close(fd);
	return error ? 1 : 0;
}
