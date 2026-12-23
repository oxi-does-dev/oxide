/*
 * Oxide: durable session and live reload.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "server.h"
#include "session.h"
#include "suspend.h"
#include "tile.h"
#include "view.h"

/* ── Live reload: session save / restore (Super+Alt+R) ─────────────────── */

static bool
contains_ci(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	size_t n = strlen(needle);
	if (n == 0) {
		return true;
	}
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < n && p[i] && tolower((unsigned char) p[i]) == tolower((unsigned char) needle[i])) {
			i++;
		}
		if (i == n) {
			return true;
		}
	}
	return false;
}

static bool
restore_app_skip(const char *app_id)
{
	static const char *const SKIP[] = {
		"rocksy", "roksi",    "quickshell", "launcher", "wofi",	   "fuzzel",
		"waybar", "swaylock", "portal",	    "xcursor",	"blueman", "nm-",
	};
	for (unsigned i = 0; i < sizeof(SKIP) / sizeof(SKIP[0]); i++) {
		if (contains_ci(app_id, SKIP[i])) {
			return true;
		}
	}
	return false;
}

static void
mdelay(long ms)
{
	struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

static void
ensure_dir(const char *path)
{
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *p = buf + 1; *p != '\0'; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		mkdir(buf, 0755);
		*p = '/';
	}
	mkdir(buf, 0755);
}

static void
restore_paths(struct ox_server *server, char *session, size_t session_len, char *apps, size_t apps_len)
{
	if (session != NULL) {
		snprintf(session, session_len, "%s", server->settings.session_path);
		char *slash = strrchr(session, '/');
		if (slash != NULL && slash != session) {
			char dir[512];
			size_t len = (size_t) (slash - session);
			if (len < sizeof(dir)) {
				memcpy(dir, session, len);
				dir[len] = '\0';
				ensure_dir(dir);
			}
		}
	}
	if (apps != NULL) {
		snprintf(apps, apps_len, "%s", server->settings.restore_apps_path);
	}
}

static void
sanitize_field(char *dst, size_t len, const char *src)
{
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t j = 0;
	for (size_t i = 0; src[i] != '\0' && j + 1 < len; i++) {
		char c = src[i];
		dst[j++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
	}
	dst[j] = '\0';
}

static void
save_line(FILE *f, const char *app_id, const char *title, int workspace, bool floating, bool fullscreen, bool focused,
	  const struct wlr_box *box)
{
	char clean[128];
	sanitize_field(clean, sizeof(clean), title);
	fprintf(f, "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\n", app_id, workspace, floating ? 1 : 0, fullscreen ? 1 : 0,
		focused ? 1 : 0, box->x, box->y, box->width, box->height, clean);
}

static void
save_entry(FILE *f, struct ox_server *server, struct ox_view *view)
{
	if (!view_visible(view)) {
		return;
	}
	char *app_id = view_get_app_id(view);
	if (app_id == NULL || restore_app_skip(app_id)) {
		free(app_id);
		return;
	}
	char *title = view_get_title(view);

	struct wlr_box box;
	if (view->floating && view->float_box.width > 0 && view->float_box.height > 0) {
		box = view->float_box;
	} else if (view->conf_w > 0 && view->conf_h > 0) {
		box = (struct wlr_box){.x = view->lx, .y = view->ly, .width = view->conf_w, .height = view->conf_h};
	} else {
		box = server->usable_box;
	}
	save_line(f, app_id, title, view->workspace, view->floating, view->fullscreen, view == server->focused, &box);
	free(title);
	free(app_id);
}

void
session_save(struct ox_server *server)
{
	if (!server->settings.restore_session) {
		return;
	}
	char path[512], apps[512];
	restore_paths(server, path, sizeof(path), apps, sizeof(apps));

	FILE *f = fopen(path, "w");
	if (f == NULL) {
		wlr_log_errno(WLR_ERROR, "oxide: cannot save session to %s", path);
		return;
	}

	/* Stand-ins that were never relaunched, then the live windows.  Tiled
	 * windows first, in layout order, so the master/stack order survives;
	 * floating windows follow. */
	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->used) {
			continue;
		}
		bool focused = server->focused == NULL && i == server->suspend_focus;
		save_line(f, entry->app_id, entry->title, entry->workspace, entry->floating, entry->fullscreen, focused,
			  &entry->box);
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->tiles, tile_link) {
		save_entry(f, server, view);
	}
	wl_list_for_each (view, &server->views, link) {
		if (view->floating) {
			save_entry(f, server, view);
		}
	}
	fclose(f);
	wlr_log(WLR_INFO, "oxide: session saved to %s", path);
}

void
session_load(struct ox_server *server)
{
	char path[512], apps[512];
	restore_paths(server, path, sizeof(path), apps, sizeof(apps));

	FILE *f = fopen(path, "r");
	if (f == NULL) {
		/* Migrate the old runtime-only session file, if any. */
		const char *legacy = server->settings.legacy_session_path;
		if (legacy[0] != '\0') {
			f = fopen(legacy, "r");
		}
	}
	if (f == NULL) {
		return;
	}

	free(server->restore);
	server->restore_cap = 64;
	server->restore_n = 0;
	server->restore = calloc(server->restore_cap, sizeof(struct ox_restore_entry));
	if (server->restore == NULL) {
		server->restore_cap = 0;
		fclose(f);
		return;
	}

	char line[1024];
	while (fgets(line, sizeof(line), f) != NULL) {
		char id[96], title[128] = "";
		int ws = 0, fl = 0, fs = 0, fo = 0, x = 0, y = 0, w = 0, h = 0;
		int n = sscanf(line, "%94[^\t]\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%127[^\n]", id, &ws, &fl, &fs, &fo, &x,
			       &y, &w, &h, title);
		if (n < 1 || id[0] == '\0' || restore_app_skip(id)) {
			continue;
		}
		if (server->restore_n >= server->restore_cap) {
			struct ox_restore_entry *grown =
				realloc(server->restore, (unsigned) server->restore_cap * 2 * sizeof(*grown));
			if (grown == NULL) {
				break;
			}
			server->restore = grown;
			server->restore_cap *= 2;
		}
		struct ox_restore_entry e = {0};
		snprintf(e.app_id, sizeof(e.app_id), "%s", id);
		sanitize_field(e.title, sizeof(e.title), title);
		e.workspace = ws;
		if (e.workspace < 0 || e.workspace >= server->settings.workspaces) {
			e.workspace = 0;
		}
		e.floating = fl != 0;
		e.fullscreen = fs != 0;
		e.focused = fo != 0;
		e.box = (struct wlr_box){.x = x, .y = y, .width = w, .height = h};
		server->restore[server->restore_n++] = e;
	}
	fclose(f);
	wlr_log(WLR_INFO, "oxide: restoring %d saved window(s)", server->restore_n);
}

void
session_spawn(struct ox_server *server, const char *app_id)
{
	char apps[512], cmd[768];
	bool mapped = false;
	restore_paths(server, NULL, 0, apps, sizeof(apps));

	FILE *f = fopen(apps, "r");
	if (f != NULL) {
		char line[1024];
		while (fgets(line, sizeof(line), f) != NULL) {
			if (line[0] == '#') {
				continue;
			}
			char id[96];
			int off = 0;
			if (sscanf(line, "%94[^ \t]%n", id, &off) == 1 && strcasecmp(id, app_id) == 0) {
				while (line[off] == ' ' || line[off] == '\t') {
					off++;
				}
				size_t len = strlen(line);
				while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == ' ')) {
					line[--len] = '\0';
				}
				snprintf(cmd, sizeof(cmd), "%s", line + off);
				mapped = cmd[0] != '\0';
				break;
			}
		}
		fclose(f);
	}
	if (!mapped) {
		snprintf(cmd, sizeof(cmd), "%s", app_id);
	}

	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "oxide: restore fork failed for %s", app_id);
		return;
	}
	if (pid == 0) {
		setsid();
		execl("/bin/sh", "sh", "-c", cmd, (char *) NULL);
		_exit(127);
	}
	wlr_log(WLR_DEBUG, "oxide: restore spawn '%s' for %s", cmd, app_id);
}

void
session_spawn_all(struct ox_server *server)
{
	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->used || entry->launching) {
			continue;
		}
		entry->launching = true;
		session_spawn(server, entry->app_id);
		mdelay(60);
	}
}

bool
session_consume(struct ox_view *view)
{
	struct ox_server *server = view->server;
	if (server->restore == NULL || server->restore_n <= 0) {
		return false;
	}

	char *app_id = view_get_app_id(view);
	if (app_id == NULL) {
		return false;
	}

	/* Only a window that was explicitly relaunched from its stand-in
	 * (or by the live-reload spawner) takes over a saved slot.  An app
	 * the user starts by hand is just a new window and leaves the
	 * remaining suspended copies alone. */
	int match_index = -1;
	for (int i = 0; i < server->restore_n; i++) {
		if (server->restore[i].used || !server->restore[i].launching) {
			continue;
		}
		if (strcasecmp(server->restore[i].app_id, app_id) == 0) {
			match_index = i;
			break;
		}
	}
	free(app_id);
	if (match_index < 0) {
		return false;
	}

	struct ox_restore_entry *match = &server->restore[match_index];
	match->used = true;
	match->launching = false;
	suspend_remove(server, match_index);

	view->workspace = match->workspace;
	if (match->floating) {
		view->floating = true;
		view->float_adopt = false;
		view->float_box = match->box;
		tile_unlink(view);
	} else {
		view->floating = false;
	}
	if (match->fullscreen) {
		view->fullscreen = true;
		if (view->impl->set_fullscreen != NULL) {
			view->impl->set_fullscreen(view, true);
		}
	}
	if (match->focused) {
		server->restore_focus = view;
	}
	wlr_log(WLR_DEBUG, "oxide: restored %s on workspace %d", match->app_id, match->workspace + 1);
	return true;
}

void
session_reload(struct ox_server *server)
{
	if (server == NULL || server->reload_pending) {
		return;
	}
	if (server->proxy_mode) {
		/* Клиенты живут в oxide-proxy и мигрируют сами: сохранять
		 * сессию и спавнить заново не нужно и вредно (дубли окон). */
		wlr_log(WLR_INFO, "oxide: reload requested (proxy mode, session not saved)");
	} else {
		wlr_log(WLR_INFO, "oxide: reload requested, saving session");
		session_save(server);
	}

	setenv("OXIDE_RESTORE", "1", true);
	/* The old instance exported its own Wayland socket and Xwayland
	 * DISPLAY.  On a TTY these are stale the moment we re-exec, and
	 * wlroots prefers the Wayland/X11 backend over the DRM session
	 * when they are set.  A genuinely nested instance keeps them. */
	if (!server->started_nested) {
		unsetenv("WAYLAND_DISPLAY");
		unsetenv("WAYLAND_SOCKET");
		unsetenv("DISPLAY");
	}

	/* Shut down cleanly (this releases DRM master and the libseat
	 * session) and let main() exec the fresh binary.  Exec'ing in place
	 * while still holding the seat made the new instance fail to start. */
	server->reload_pending = true;
	wl_display_terminate(server->wl_display);
}
