/*
 * Oxide: A Wayland kiosk.
 *
 * Copyright (C) 2018-2020 Jente Hidskes
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200112L

#include "config.h"
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libinput.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/config.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#if OXIDE_HAS_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "idle_inhibit_v1.h"
#include "ipc.h"
#include "keybind.h"
#include "layer.h"
#include "tile.h"
#include "output.h"
#include "rocksy.h"
#include "seat.h"
#include "server.h"
#include "session.h"
#include "suspend.h"
#include "view.h"
#include "xdg_shell.h"
#if OXIDE_HAS_XWAYLAND
#include "xwayland.h"
#endif

void
server_terminate(struct ox_server *server)
{
	// Workaround for https://gitlab.freedesktop.org/wayland/wayland/-/merge_requests/421
	if (server->terminated) {
		return;
	}

	/* Persist the session on every clean shutdown, even when only
	 * suspended stand-ins are left: the file must not keep resurrecting
	 * windows the user already closed in this run. */
	session_save(server);

	wl_display_terminate(server->wl_display);
}

static void
handle_display_destroy(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, display_destroy);
	server->terminated = true;
}

#if WLR_HAS_DRM_BACKEND
static void
handle_drm_lease_request(struct wl_listener *listener, void *data)
{
	struct wlr_drm_lease_request_v1 *req = data;
	struct wlr_drm_lease_v1 *lease = wlr_drm_lease_request_v1_grant(req);
	if (!lease) {
		wlr_log(WLR_ERROR, "Failed to grant lease");
		wlr_drm_lease_request_v1_reject(req);
	}
}
#endif

static int
sigchld_handler(int fd, uint32_t mask, void *data)
{
	struct ox_server *server = data;

	/* Close Oxide's read pipe. */
	close(fd);

	if (mask & WL_EVENT_HANGUP) {
		wlr_log(WLR_DEBUG, "Child process closed normally");
	} else if (mask & WL_EVENT_ERROR) {
		wlr_log(WLR_DEBUG, "Connection closed by server");
	}

	server->return_app_code = true;
	server_terminate(server);
	return 0;
}

static bool
set_cloexec(int fd)
{
	int flags = fcntl(fd, F_GETFD);

	if (flags == -1) {
		wlr_log(WLR_ERROR, "Unable to set the CLOEXEC flag: fnctl failed");
		return false;
	}

	flags = flags | FD_CLOEXEC;
	if (fcntl(fd, F_SETFD, flags) == -1) {
		wlr_log(WLR_ERROR, "Unable to set the CLOEXEC flag: fnctl failed");
		return false;
	}

	return true;
}

static struct wlr_xcursor_manager *
create_xcursor_manager(struct ox_server *server)
{
	const char *theme = server->settings.cursor_theme[0] != '\0' ? server->settings.cursor_theme
									      : getenv("XCURSOR_THEME");
	int32_t size = XCURSOR_SIZE;
	if (server->settings.cursor_size > 0) {
		size = server->settings.cursor_size;
	} else {
		const char *size_str = getenv("XCURSOR_SIZE");
		if (size_str) {
			char *end_ptr = NULL;
			unsigned long value = strtoul(size_str, &end_ptr, 10);
			if (end_ptr != size_str && *end_ptr == '\0') {
				size = (int32_t) value;
			} else {
				wlr_log(WLR_ERROR, "Invalid value for XCURSOR_SIZE: '%s'", size_str);
			}
		}
	}

	return wlr_xcursor_manager_create(theme, size);
}

static bool
spawn_primary_client(struct ox_server *server, char *argv[], pid_t *pid_out, struct wl_event_source **sigchld_source)
{
	int fd[2];
	if (pipe(fd) != 0) {
		wlr_log(WLR_ERROR, "Unable to create pipe");
		return false;
	}

	pid_t pid = fork();
	if (pid == 0) {
		sigset_t set;
		sigemptyset(&set);
		sigprocmask(SIG_SETMASK, &set, NULL);
		/* Close read, we only need write in the primary client process. */
		close(fd[0]);
		execvp(argv[0], argv);
		/* execvp() returns only on failure */
		wlr_log_errno(WLR_ERROR, "Failed to spawn client");
		_exit(1);
	} else if (pid == -1) {
		wlr_log_errno(WLR_ERROR, "Unable to fork");
		return false;
	}

	/* Set this early so that if we fail, the client process will be cleaned up properly. */
	*pid_out = pid;

	if (!set_cloexec(fd[0]) || !set_cloexec(fd[1])) {
		return false;
	}

	/* Close write, we only need read in Oxide. */
	close(fd[1]);

	struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
	uint32_t mask = WL_EVENT_HANGUP | WL_EVENT_ERROR;
	*sigchld_source = wl_event_loop_add_fd(event_loop, fd[0], mask, sigchld_handler, server);

	wlr_log(WLR_DEBUG, "Child process created with pid %d", pid);
	return true;
}

static int
cleanup_primary_client(pid_t pid)
{
	int status;

	waitpid(pid, &status, 0);

	if (WIFEXITED(status)) {
		wlr_log(WLR_DEBUG, "Child exited normally with exit status %d", WEXITSTATUS(status));
		return WEXITSTATUS(status);
	} else if (WIFSIGNALED(status)) {
		/* Mimic Bash and other shells for the exit status */
		wlr_log(WLR_DEBUG, "Child was terminated by a signal (%d)", WTERMSIG(status));
		return 128 + WTERMSIG(status);
	}

	return 0;
}

static bool
drop_permissions(void)
{
	if (getuid() == 0 || getgid() == 0) {
		wlr_log(WLR_INFO, "Running as root user, this is dangerous");
		return true;
	}
	if (getuid() != geteuid() || getgid() != getegid()) {
		wlr_log(WLR_INFO, "setuid/setgid bit detected, dropping permissions");
		// Set the gid and uid in the correct order.
		if (setgid(getgid()) != 0 || setuid(getuid()) != 0) {
			wlr_log(WLR_ERROR, "Unable to drop root, refusing to start");
			return false;
		}
	}

	if (setgid(0) != -1 || setuid(0) != -1) {
		wlr_log(WLR_ERROR,
			"Unable to drop root (we shouldn't be able to restore it after setuid), refusing to start");
		return false;
	}

	return true;
}

static int
handle_signal(int signal, void *data)
{
	struct ox_server *server = data;

	switch (signal) {
	case SIGINT:
		/* Fallthrough */
	case SIGTERM:
		server_terminate(server);
		return 0;
	default:
		return 0;
	}
}

static void
usage(FILE *file, const char *oxide)
{
	fprintf(file,
		"Usage: %s [OPTIONS] [--] [APPLICATION...]\n"
		"\n"
		" -a <speed> Set pointer acceleration speed, between -1.0 and 1.0 (default 0.0)\n"
		" -A <profile> Set pointer acceleration profile, 'adaptive' or 'flat'\n"
		" -d\t Don't draw client side decorations, when possible\n"
		" -D\t Enable debug logging\n"
		" -h\t Display this help message\n"
		" -m extend Extend the display across all connected outputs (default)\n"
		" -m last Use only the last connected output\n"
		" -s\t Allow VT switching\n"
		" -v\t Show the version number and exit\n"
		" -x\t Disable XWayland\n"
		"\n"
		" Use -- when you want to pass arguments to APPLICATION\n",
		oxide);
}

static int
accel_profile_from_name(const char *name)
{
	if (strcmp(name, "adaptive") == 0) {
		return LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
	}
	if (strcmp(name, "flat") == 0) {
		return LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT;
	}
	return LIBINPUT_CONFIG_ACCEL_PROFILE_NONE;
}

static const char *
accel_profile_name_from_int(int profile)
{
	if (profile == LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT) {
		return "flat";
	}
	if (profile == LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE) {
		return "adaptive";
	}
	return "default";
}

static enum wlr_log_importance
log_level_from_name(const char *name)
{
	if (strcmp(name, "error") == 0) {
		return WLR_ERROR;
	}
	if (strcmp(name, "debug") == 0) {
		return WLR_DEBUG;
	}
	return WLR_INFO; /* "info" and "warn" */
}

static const char *
log_level_name(enum wlr_log_importance level)
{
	if (level == WLR_DEBUG) {
		return "debug";
	}
	if (level == WLR_ERROR) {
		return "error";
	}
	return "info";
}

/* Copy the effective runtime fields from settings, honouring the
 * command-line overrides recorded by parse_args(). */
static void
sync_runtime_from_settings(struct ox_server *server)
{
	struct ox_settings *settings = &server->settings;

	if (server->accel_speed_cli_set) {
		settings->accel_speed = server->accel_speed;
		settings->accel_speed_set = true;
	} else {
		server->accel_speed = settings->accel_speed;
		server->accel_speed_set = settings->accel_speed_set;
	}
	if (server->accel_profile_cli_set) {
		snprintf(settings->accel_profile, sizeof(settings->accel_profile), "%s",
			 accel_profile_name_from_int(server->accel_profile));
	} else {
		server->accel_profile = accel_profile_from_name(settings->accel_profile);
	}
	if (server->output_mode_cli_set) {
		snprintf(settings->output_mode, sizeof(settings->output_mode), "%s",
			 server->output_mode == OXIDE_MULTI_OUTPUT_MODE_LAST ? "last" : "extend");
	} else {
		server->output_mode = strcmp(settings->output_mode, "last") == 0
			? OXIDE_MULTI_OUTPUT_MODE_LAST
			: OXIDE_MULTI_OUTPUT_MODE_EXTEND;
	}
	if (server->xdg_decoration_cli_set) {
		settings->server_decoration = server->xdg_decoration;
	} else {
		server->xdg_decoration = settings->server_decoration;
	}
	if (server->log_level_cli_set) {
		snprintf(settings->log_level, sizeof(settings->log_level), "%s",
			 log_level_name(server->log_level));
	} else {
		server->log_level = log_level_from_name(settings->log_level);
	}
	if (server->vt_switch_cli_set) {
		settings->allow_vt_switch = server->allow_vt_switch;
	} else {
		server->allow_vt_switch = settings->allow_vt_switch;
	}
	if (server->xwayland_cli_set) {
		settings->xwayland = server->enable_xwayland;
	} else {
		server->enable_xwayland = settings->xwayland;
	}
}

static bool
parse_args(struct ox_server *server, int argc, char *argv[])
{
	int c;
	while ((c = getopt(argc, argv, "a:A:dDhm:svx")) != -1) {
		switch (c) {
		case 'a': {
			char *end;
			errno = 0;
			server->accel_speed = strtod(optarg, &end);
			if (errno != 0 || *end != '\0' ||
					server->accel_speed < -1.0 || server->accel_speed > 1.0) {
				wlr_log(WLR_ERROR,
					"Invalid acceleration speed %s, expected a value between -1.0 and 1.0",
					optarg);
				return false;
			}
			server->accel_speed_set = true;
			server->accel_speed_cli_set = true;
			break;
		}
		case 'A':
			server->accel_profile = accel_profile_from_name(optarg);
			if (server->accel_profile == LIBINPUT_CONFIG_ACCEL_PROFILE_NONE) {
				wlr_log(WLR_ERROR,
					"Invalid acceleration profile %s, expected 'adaptive' or 'flat'",
					optarg);
				return false;
			}
			server->accel_profile_cli_set = true;
			break;
		case 'd':
			server->xdg_decoration = true;
			server->xdg_decoration_cli_set = true;
			break;
		case 'D':
			server->log_level = WLR_DEBUG;
			server->log_level_cli_set = true;
			break;
		case 'h':
			usage(stdout, argv[0]);
			return false;
		case 'm':
			if (strcmp(optarg, "last") == 0) {
				server->output_mode = OXIDE_MULTI_OUTPUT_MODE_LAST;
				server->output_mode_cli_set = true;
			} else if (strcmp(optarg, "extend") == 0) {
				server->output_mode = OXIDE_MULTI_OUTPUT_MODE_EXTEND;
				server->output_mode_cli_set = true;
			}
			break;
		case 's':
			server->allow_vt_switch = true;
			server->vt_switch_cli_set = true;
			break;
		case 'v':
			fprintf(stdout, "Oxide version " OXIDE_VERSION "\n");
			exit(0);
		case 'x':
			server->enable_xwayland = false;
			server->xwayland_cli_set = true;
			break;
		default:
			usage(stderr, argv[0]);
			return false;
		}
	}

	return true;
}

/* Spawn a shell command detached from the compositor: double-fork + setsid,
 * so the process is reparented to init and never becomes a zombie. */
static void
spawn_detached(const char *command)
{
	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "Cannot fork for autostart");
		return;
	}
	if (pid == 0) {
		setsid();
		pid_t child = fork();
		if (child != 0) {
			_exit(child < 0 ? 127 : 0);
		}
		execl("/bin/sh", "sh", "-c", command, (char *) NULL);
		_exit(127);
	}

	int status;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
}

/* Run ~/.config/oxide/autostart (one sh -c command per line), then the
 * config file's exec_once list.  Runs after WAYLAND_DISPLAY and the IPC
 * socket exist, so the shell finds us. */
static void
run_autostart(struct ox_server *server)
{
	const char *path = server->settings.autostart_path;

	FILE *file = path[0] != '\0' ? fopen(path, "r") : NULL;
	if (file == NULL) {
		if (path[0] != '\0') {
			wlr_log(WLR_DEBUG, "No autostart file at %s", path);
		}
	} else {
		char line[2048];
		while (fgets(line, sizeof line, file) != NULL) {
			char *start = line;
			while (*start == ' ' || *start == '\t') {
				start++;
			}
			char *end = start + strlen(start);
			while (end > start && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' ||
					       end[-1] == '\t')) {
				*--end = '\0';
			}
			if (*start == '\0' || *start == '#') {
				continue;
			}
			wlr_log(WLR_INFO, "Autostart: %s", start);
			spawn_detached(start);
		}
		fclose(file);
	}

	for (int i = 0; i < server->settings.exec_once_len; i++) {
		wlr_log(WLR_INFO, "exec-once: %s", server->settings.exec_once[i]);
		spawn_detached(server->settings.exec_once[i]);
	}
}

void
server_apply_settings(struct ox_server *server)
{
	sync_runtime_from_settings(server);

	if (server->log_level != wlr_log_get_verbosity()) {
		wlr_log_init(server->log_level, NULL);
	}
	if (server->server_decoration_manager != NULL) {
		wlr_server_decoration_manager_set_default_mode(server->server_decoration_manager,
			server->xdg_decoration ? WLR_SERVER_DECORATION_MANAGER_MODE_SERVER
					       : WLR_SERVER_DECORATION_MANAGER_MODE_CLIENT);
	}
	if (server->seat != NULL) {
		seat_apply_input_settings(server->seat);
	}
	tile_apply_settings(server);
	if (server->output_layout != NULL) {
		output_apply_settings(server);
	}
}

bool
server_reload_config(struct ox_server *server)
{
	if (server == NULL || server->wl_display == NULL) {
		return false;
	}

	char old_shell[OX_COMMAND_MAX];
	bool old_xwayland = server->settings.xwayland;
	char old_cursor_theme[128];
	int old_cursor_size = server->settings.cursor_size;
	char old_cursor_name[128];
	snprintf(old_shell, sizeof(old_shell), "%s", server->settings.shell_command);
	snprintf(old_cursor_theme, sizeof(old_cursor_theme), "%s", server->settings.cursor_theme);
	snprintf(old_cursor_name, sizeof(old_cursor_name), "%s", server->settings.cursor_name);

	/* Drop exports from the previous [env] list before replacing it. */
	for (int i = 0; i < server->settings.env_vars_len; i++) {
		unsetenv(server->settings.env_vars[i].name);
	}

	settings_free(&server->settings);
	settings_defaults(&server->settings);
	settings_load(&server->settings);
	settings_apply_env(&server->settings);

	server_apply_settings(server);
	keybind_reload(server);
	tile_arrange(server);

	if (strcmp(old_shell, server->settings.shell_command) != 0) {
		rocksy_reload(server);
	}
	if (old_xwayland != server->settings.xwayland) {
		wlr_log(WLR_INFO, "oxide: xwayland change needs a restart (Super+Alt+R) to take effect");
	}
	if (strcmp(old_cursor_theme, server->settings.cursor_theme) != 0 ||
	    old_cursor_size != server->settings.cursor_size ||
	    strcmp(old_cursor_name, server->settings.cursor_name) != 0) {
		wlr_log(WLR_INFO, "oxide: cursor theme/size change needs a restart (Super+Alt+R) to take effect");
	}

	wlr_log(WLR_INFO, "oxide: config reloaded from %s", server->settings.config_path);
	ipc_broadcast(server);
	return true;
}

int
main(int argc, char *argv[])
{
	struct ox_server server = {.log_level = WLR_INFO, .xdg_decoration = true};
	struct wl_event_source *sigchld_source = NULL;
	pid_t pid = 0;
	int ret = 0, app_ret = 0;

	/* `oxide msg ...` talks to the running compositor and must not try to
	 * start a new one. */
	if (argc > 1 && strcmp(argv[1], "msg") == 0) {
		return ipc_client(argc - 1, argv + 1);
	}

	/* Remember the real executable path now: after a rebuild it may be
	 * unlinked, and /proc/self/exe would point at the old inode.  A
	 * reload should pick up the fresh binary at this path. */
	ssize_t exelen = readlink("/proc/self/exe", server.exe_path, sizeof(server.exe_path) - 1);
	if (exelen > 0) {
		server.exe_path[exelen] = '\0';
		static const char deleted[] = " (deleted)";
		size_t dlen = sizeof(deleted) - 1;
		if (exelen > (ssize_t) dlen &&
		    strcmp(server.exe_path + exelen - dlen, deleted) == 0) {
			server.exe_path[exelen - dlen] = '\0';
		}
	} else {
		snprintf(server.exe_path, sizeof(server.exe_path), "%s", argv[0]);
	}

	/* Did we start as a client of another compositor?  If not, the
	 * WAYLAND_DISPLAY/DISPLAY set later by this process (own socket,
	 * Xwayland) must not leak into a reload of a TTY session. */
	server.started_nested = getenv("WAYLAND_DISPLAY") != NULL || getenv("WAYLAND_SOCKET") != NULL;

	/* Proxy mode: публичный Wayland-сокет держит oxide-proxy, oxide
	 * слушает backend-сокет из окружения и не создаёт публичный. */
	const char *backend_sock = getenv("OXIDE_BACKEND_SOCKET");
	if (backend_sock != NULL && backend_sock[0] != '\0') {
		const char *public_disp = getenv("OXIDE_PUBLIC_DISPLAY");
		server.proxy_mode = true;
		snprintf(server.backend_socket, sizeof(server.backend_socket), "%s", backend_sock);
		snprintf(server.public_display, sizeof(server.public_display), "%s",
			 (public_disp != NULL && public_disp[0] != '\0') ? public_disp : "wayland-1");
	}

	/* All tunables in one place: defaults, then ~/.config/oxide/config,
	 * then OXIDE_* environment overrides.  Command-line flags still win
	 * (parse_args runs afterwards and records them as CLI overrides). */
	settings_defaults(&server.settings);
	settings_load(&server.settings);
	sync_runtime_from_settings(&server);

#ifdef DEBUG
	server.log_level = WLR_DEBUG;
	server.log_level_cli_set = true;
#endif

	if (!parse_args(&server, argc, argv)) {
		return 1;
	}
	/* Re-sync so a flag that parse_args overrode also lands in settings
	 * (getoption and friends read the settings copy). */
	sync_runtime_from_settings(&server);

	wlr_log_init(server.log_level, NULL);
	settings_apply_env(&server.settings);

	/* IPC subscribers (the shell's state streams, status bars) vanish all
	 * the time — on restart, on a crash, when a pipe closes. A broadcast
	 * racing with such a disconnect must not take the whole compositor
	 * down: ignore SIGPIPE so write() returns EPIPE and ipc_broadcast()
	 * just drops that client. */
	signal(SIGPIPE, SIG_IGN);

	/* Live reload: previous instance left stale wayland-N socket files
	 * behind (bind'd but nobody listens — the process exec'd away).
	 * Free them before wl_display_add_socket_auto tries wayland-0. */
	if (getenv("OXIDE_RESTORE") != NULL) {
		const char *runtime = server.settings.runtime_dir;
		if (runtime[0] != '\0') {
			char path[512];
			struct sockaddr_un addr = {.sun_family = AF_UNIX};
			for (int n = 0; n <= 32; n++) {
				snprintf(path, sizeof(path), "%.*s/wayland-%d",
					 (int) (sizeof(path) - 16), runtime, n);
				struct stat st;
				if (stat(path, &st) != 0) {
					continue;
				}
				snprintf(addr.sun_path, sizeof(addr.sun_path), "%.*s",
					 (int) sizeof(addr.sun_path) - 1, path);
				int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
				if (fd < 0) {
					break;
				}
				int rc = connect(fd, (struct sockaddr *) &addr, sizeof(addr));
				close(fd);
				if (rc == 0) {
					continue; /* за файлом живой композитор */
				}
				unlink(path);
				wlr_log(WLR_INFO, "oxide: removed stale socket %s", path);
			}
		}
	}

	/* Wayland requires XDG_RUNTIME_DIR to be set. */
	if (server.settings.runtime_dir[0] == '\0') {
		wlr_log(WLR_ERROR, "XDG_RUNTIME_DIR is not set in the environment");
		return 1;
	}

	server.wl_display = wl_display_create();
	if (!server.wl_display) {
		wlr_log(WLR_ERROR, "Cannot allocate a Wayland display");
		return 1;
	}

	wl_display_set_default_max_buffer_size(server.wl_display, 1024 * 1024);
	server.display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(server.wl_display, &server.display_destroy);

	struct wl_event_loop *event_loop = wl_display_get_event_loop(server.wl_display);
	struct wl_event_source *sigint_source = wl_event_loop_add_signal(event_loop, SIGINT, handle_signal, &server);
	struct wl_event_source *sigterm_source = wl_event_loop_add_signal(event_loop, SIGTERM, handle_signal, &server);

	server.backend = wlr_backend_autocreate(event_loop, &server.session);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots backend");
		ret = 1;
		goto end;
	}

	if (!drop_permissions()) {
		ret = 1;
		goto end;
	}

	server.renderer = wlr_renderer_autocreate(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots renderer");
		ret = 1;
		goto end;
	}

	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots allocator");
		ret = 1;
		goto end;
	}

	if (!wlr_renderer_init_wl_shm(server.renderer, server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to initialize wlr renderer with shm");
		ret = 1;
		goto end;
	}

	struct wlr_linux_dmabuf_v1 *linux_dmabuf = NULL;
	if (wlr_renderer_get_texture_formats(server.renderer, WLR_BUFFER_CAP_DMABUF) != 0 &&
	    wlr_renderer_get_drm_fd(server.renderer) >= 0) {
		if (wlr_drm_create(server.wl_display, server.renderer) == NULL) {
			wlr_log(WLR_ERROR, "Unable to initialize wlr_drm");
			ret = 1;
			goto end;
		}
		linux_dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(server.wl_display, 4, server.renderer);
		if (linux_dmabuf == NULL) {
			wlr_log(WLR_ERROR, "Unable to initialize wlr_linux_dmabuf_v1");
			ret = 1;
			goto end;
		}
	} else {
		wlr_log(WLR_DEBUG, "Not initialising dmabufs");
	}

	wl_list_init(&server.views);
	wl_list_init(&server.outputs);

	server.output_layout = wlr_output_layout_create(server.wl_display);
	if (!server.output_layout) {
		wlr_log(WLR_ERROR, "Unable to create output layout");
		ret = 1;
		goto end;
	}
	server.output_layout_change.notify = handle_output_layout_change;
	wl_signal_add(&server.output_layout->events.change, &server.output_layout_change);

	server.scene = wlr_scene_create();
	if (!server.scene) {
		wlr_log(WLR_ERROR, "Unable to create scene");
		ret = 1;
		goto end;
	}

	if (linux_dmabuf) {
		wlr_scene_set_linux_dmabuf_v1(server.scene, linux_dmabuf);
	}

	server.scene_output_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);

	/* The master-stack tiler owns the window scene tree. */
	tile_init(&server);
	keybind_init(&server);

	if (!layer_init(&server)) {
		ret = 1;
		goto end;
	}

	struct wlr_compositor *compositor = wlr_compositor_create(server.wl_display, 6, server.renderer);
	if (!compositor) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots compositor");
		ret = 1;
		goto end;
	}

	if (!wlr_subcompositor_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots subcompositor");
		ret = 1;
		goto end;
	}

	if (!wlr_data_device_manager_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the data device manager");
		ret = 1;
		goto end;
	}

	if (!wlr_primary_selection_v1_device_manager_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create primary selection device manager");
		ret = 1;
		goto end;
	}

	/* zwlr_data_control: Морская windовский путь обмена буфером обмена
	 * с обычными утилитами (wl-copy/wl-paste --watch/cliphist). Без него
	 * клипборд-демон fallиться в restart-loop. */
	if (!wlr_data_control_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the data control manager");
		ret = 1;
		goto end;
	}

	/* ext-session-lock: rice-лок Super+L у шелла. Без этого менеджера
	 * WlSessionLock в rocksy падает «compositor does not support». */
	if (!wlr_session_lock_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the session lock manager");
		ret = 1;
		goto end;
	}

	/* Configure a listener to be notified when new outputs are
	 * available on the backend. We use this only to detect the
	 * first output and ignore subsequent outputs. */
	server.new_output.notify = handle_new_output;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);

	server.xcursor_manager = create_xcursor_manager(&server);
	if (!server.xcursor_manager) {
		wlr_log(WLR_ERROR, "Unable to create XCursor manager");
		ret = 1;
		goto end;
	}

	server.cursor_shape_manager_v1 = wlr_cursor_shape_manager_v1_create(server.wl_display, 2);
	if (!server.cursor_shape_manager_v1) {
		wlr_log(WLR_ERROR, "Unable to create cursor shape manager");
		ret = 1;
		goto end;
	}
	server.cursor_shape_manager_set_shape.notify = handle_request_set_shape;
	wl_signal_add(&server.cursor_shape_manager_v1->events.request_set_shape,
		      &server.cursor_shape_manager_set_shape);

	server.seat = seat_create(&server, server.backend);
	if (!server.seat) {
		wlr_log(WLR_ERROR, "Unable to create the seat");
		ret = 1;
		goto end;
	}

	server.idle = wlr_idle_notifier_v1_create(server.wl_display);
	if (!server.idle) {
		wlr_log(WLR_ERROR, "Unable to create the idle tracker");
		ret = 1;
		goto end;
	}

	server.idle_inhibit_v1 = wlr_idle_inhibit_v1_create(server.wl_display);
	if (!server.idle_inhibit_v1) {
		wlr_log(WLR_ERROR, "Cannot create the idle inhibitor");
		ret = 1;
		goto end;
	}
	server.new_idle_inhibitor_v1.notify = handle_idle_inhibitor_v1_new;
	wl_signal_add(&server.idle_inhibit_v1->events.new_inhibitor, &server.new_idle_inhibitor_v1);
	wl_list_init(&server.inhibitors);

	struct wlr_xdg_shell *xdg_shell = wlr_xdg_shell_create(server.wl_display, 5);
	if (!xdg_shell) {
		wlr_log(WLR_ERROR, "Unable to create the XDG shell interface");
		ret = 1;
		goto end;
	}
	server.new_xdg_toplevel.notify = handle_new_xdg_toplevel;
	wl_signal_add(&xdg_shell->events.new_toplevel, &server.new_xdg_toplevel);
	server.new_xdg_popup.notify = handle_new_xdg_popup;
	wl_signal_add(&xdg_shell->events.new_popup, &server.new_xdg_popup);

	struct wlr_xdg_decoration_manager_v1 *xdg_decoration_manager =
		wlr_xdg_decoration_manager_v1_create(server.wl_display);
	if (!xdg_decoration_manager) {
		wlr_log(WLR_ERROR, "Unable to create the XDG decoration manager");
		ret = 1;
		goto end;
	}
	wl_signal_add(&xdg_decoration_manager->events.new_toplevel_decoration, &server.xdg_toplevel_decoration);
	server.xdg_toplevel_decoration.notify = handle_xdg_toplevel_decoration;

	struct wlr_server_decoration_manager *server_decoration_manager =
		wlr_server_decoration_manager_create(server.wl_display);
	if (!server_decoration_manager) {
		wlr_log(WLR_ERROR, "Unable to create the server decoration manager");
		ret = 1;
		goto end;
	}
	server.server_decoration_manager = server_decoration_manager;
	wlr_server_decoration_manager_set_default_mode(
		server_decoration_manager, server.xdg_decoration ? WLR_SERVER_DECORATION_MANAGER_MODE_SERVER
								 : WLR_SERVER_DECORATION_MANAGER_MODE_CLIENT);

	if (!wlr_viewporter_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the viewporter interface");
		ret = 1;
		goto end;
	}

	/* Fractional scaling (wp_fractional_scale_manager_v1): with the
	 * wlr_scene graph the manager alone is enough — outputs already
	 * carry a scale from the monitor config, clients may now request
	 * fractional scales instead of integer-only viewporter sizes. */
	if (!wlr_fractional_scale_manager_v1_create(server.wl_display, 1)) {
		wlr_log(WLR_ERROR, "Unable to create the fractional scale manager");
		ret = 1;
		goto end;
	}

	struct wlr_presentation *presentation = wlr_presentation_create(server.wl_display, server.backend, 2);
	if (!presentation) {
		wlr_log(WLR_ERROR, "Unable to create the presentation interface");
		ret = 1;
		goto end;
	}

	if (!wlr_export_dmabuf_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the export DMABUF manager");
		ret = 1;
		goto end;
	}

	if (!wlr_screencopy_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the screencopy manager");
		ret = 1;
		goto end;
	}

	/* Modern capture path (ext-image-copy-capture): what current
	 * xdg-desktop-portal-wlr/Discord WebRTC actually negotiates.
	 * The legacy screencopy manager above makes grim-style tools work,
	 * but XDPW 0.8 fails its target negotiation on it ("No supported
	 * targets specified").  The output source manager exposes one
	 * capture source per output automatically. */
	if (!wlr_ext_output_image_capture_source_manager_v1_create(server.wl_display, 1)) {
		wlr_log(WLR_ERROR, "Unable to create the ext output image capture source manager");
		ret = 1;
		goto end;
	}
	if (!wlr_ext_image_copy_capture_manager_v1_create(server.wl_display, 1)) {
		wlr_log(WLR_ERROR, "Unable to create the ext image copy capture manager");
		ret = 1;
		goto end;
	}

	if (!wlr_single_pixel_buffer_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the single pixel buffer manager");
		ret = 1;
		goto end;
	}

	if (!wlr_xdg_output_manager_v1_create(server.wl_display, server.output_layout)) {
		wlr_log(WLR_ERROR, "Unable to create the output manager");
		ret = 1;
		goto end;
	}

	server.output_manager_v1 = wlr_output_manager_v1_create(server.wl_display);
	if (!server.output_manager_v1) {
		wlr_log(WLR_ERROR, "Unable to create the output manager");
		ret = 1;
		goto end;
	}
	server.output_manager_apply.notify = handle_output_manager_apply;
	wl_signal_add(&server.output_manager_v1->events.apply, &server.output_manager_apply);
	server.output_manager_test.notify = handle_output_manager_test;
	wl_signal_add(&server.output_manager_v1->events.test, &server.output_manager_test);

#if WLR_HAS_DRM_BACKEND
	server.drm_lease_v1 = wlr_drm_lease_v1_manager_create(server.wl_display, server.backend);
	if (server.drm_lease_v1) {
		server.drm_lease_request.notify = handle_drm_lease_request;
		wl_signal_add(&server.drm_lease_v1->events.request, &server.drm_lease_request);
	} else {
		wlr_log(WLR_INFO, "Failed to create wlr_drm_lease_manager_v1");
	}
#endif

	if (!wlr_gamma_control_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the gamma control manager");
		ret = 1;
		goto end;
	}

	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard =
		wlr_virtual_keyboard_manager_v1_create(server.wl_display);
	if (!virtual_keyboard) {
		wlr_log(WLR_ERROR, "Unable to create the virtual keyboard manager");
		ret = 1;
		goto end;
	}
	wl_signal_add(&virtual_keyboard->events.new_virtual_keyboard, &server.new_virtual_keyboard);

	struct wlr_virtual_pointer_manager_v1 *virtual_pointer =
		wlr_virtual_pointer_manager_v1_create(server.wl_display);
	if (!virtual_pointer) {
		wlr_log(WLR_ERROR, "Unable to create the virtual pointer manager");
		ret = 1;
		goto end;
	}
	wl_signal_add(&virtual_pointer->events.new_virtual_pointer, &server.new_virtual_pointer);

	server.relative_pointer_manager = wlr_relative_pointer_manager_v1_create(server.wl_display);
	if (!server.relative_pointer_manager) {
		wlr_log(WLR_ERROR, "Unable to create the relative pointer manager");
		ret = 1;
		goto end;
	}

	server.pointer_constraints = wlr_pointer_constraints_v1_create(server.wl_display);
	if (!server.pointer_constraints) {
		wlr_log(WLR_ERROR, "Unable to create the pointer constraints manager");
		ret = 1;
		goto end;
	}
	server.new_pointer_constraint.notify = handle_new_pointer_constraint;
	wl_signal_add(&server.pointer_constraints->events.new_constraint, &server.new_pointer_constraint);

	server.foreign_toplevel_manager = wlr_foreign_toplevel_manager_v1_create(server.wl_display);
	if (!server.foreign_toplevel_manager) {
		wlr_log(WLR_ERROR, "Unable to create the foreign toplevel manager");
		ret = 1;
		goto end;
	}

#if OXIDE_HAS_XWAYLAND
	struct wlr_xwayland *xwayland = NULL;
	if (server.enable_xwayland) {
		xwayland = wlr_xwayland_create(server.wl_display, compositor, true);
		if (!xwayland) {
			wlr_log(WLR_ERROR, "Cannot create XWayland server");
		} else {
			server.new_xwayland_surface.notify = handle_xwayland_surface_new;
			wl_signal_add(&xwayland->events.new_surface, &server.new_xwayland_surface);

			if (setenv("DISPLAY", xwayland->display_name, true) < 0) {
				wlr_log_errno(WLR_ERROR,
					      "Unable to set DISPLAY for XWayland. Clients may not be able to connect");
			} else {
				wlr_log(WLR_DEBUG, "XWayland is running on display %s", xwayland->display_name);
			}

			if (!wlr_xcursor_manager_load(server.xcursor_manager, 1)) {
				wlr_log(WLR_ERROR, "Cannot load XWayland XCursor theme");
			}
			struct wlr_xcursor *xcursor = wlr_xcursor_manager_get_xcursor(
				server.xcursor_manager,
				server.settings.cursor_name[0] != '\0' ? server.settings.cursor_name : DEFAULT_XCURSOR, 1);
			if (xcursor) {
				struct wlr_xcursor_image *image = xcursor->images[0];
				wlr_xwayland_set_cursor(xwayland, wlr_xcursor_image_get_buffer(image), image->hotspot_x,
							image->hotspot_y);
			}
		}
	}
#endif

	const char *socket;
	if (server.proxy_mode) {
		socket = server.public_display;
		if (wl_display_add_socket(server.wl_display, server.backend_socket) != 0) {
			wlr_log_errno(WLR_ERROR, "Unable to open backend socket %s", server.backend_socket);
			ret = 1;
			goto end;
		}
		wlr_log(WLR_INFO, "oxide: proxy mode, backend socket %s, public display %s (oxide-proxy)",
			server.backend_socket, server.public_display);
	} else {
		socket = wl_display_add_socket_auto(server.wl_display);
		if (!socket) {
			wlr_log_errno(WLR_ERROR, "Unable to open Wayland socket");
			ret = 1;
			goto end;
		}
	}

	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "Unable to start the wlroots backend");
		ret = 1;
		goto end;
	}

	if (setenv("WAYLAND_DISPLAY", socket, true) < 0) {
		wlr_log_errno(WLR_ERROR, "Unable to set WAYLAND_DISPLAY. Clients may not be able to connect");
	} else {
		wlr_log(WLR_DEBUG, "Oxide " OXIDE_VERSION " is running on Wayland display %s", socket);
	}

	if (!ipc_init(&server, socket)) {
		wlr_log(WLR_ERROR, "IPC is unavailable; `oxide msg` will not work");
	}

	/* The integrated Rocksy Shell: spawned under the socket we just set,
	 * respawned when it dies, killed on shutdown. */
	rocksy_startup(&server);

	run_autostart(&server);

	/* The saved session is read on every start.  A live reload brings
	 * the apps back immediately; a normal start (after logout or a
	 * reboot) shows clickable stand-ins instead, so the desktop is not
	 * flooded with every app the user had open last time. */
	if (server.proxy_mode) {
		/* Клиентов держит oxide-proxy: они пережили и exec, и полный
		 * перезапуск композитора. Спавнить/показывать stand-ins нельзя —
		 * окна уже на месте, прокси сделает им replay. */
		wlr_log(WLR_INFO, "oxide: proxy mode, session restore skipped (clients held by oxide-proxy)");
		tile_arrange(&server);
	} else if (server.settings.restore_session) {
		session_load(&server);
		if (getenv("OXIDE_RESTORE") != NULL) {
			session_spawn_all(&server);
		} else {
			suspend_build_all(&server);
			tile_arrange(&server);
		}
	} else {
		wlr_log(WLR_INFO, "oxide: session restore disabled by config");
		tile_arrange(&server);
	}

#if OXIDE_HAS_XWAYLAND
	if (xwayland) {
		wlr_xwayland_set_seat(xwayland, server.seat->seat);
	}
#endif

	if (optind < argc && !spawn_primary_client(&server, argv + optind, &pid, &sigchld_source)) {
		ret = 1;
		goto end;
	}

	seat_center_cursor(server.seat);
	wl_display_run(server.wl_display);

#if OXIDE_HAS_XWAYLAND
	if (xwayland) {
		wl_list_remove(&server.new_xwayland_surface.link);
	}
	wlr_xwayland_destroy(xwayland);
#endif
	wl_display_destroy_clients(server.wl_display);
	rocksy_shutdown(&server);

#if WLR_HAS_DRM_BACKEND
	if (server.drm_lease_v1) {
		wl_list_remove(&server.drm_lease_request.link);
	}
#endif
	if (server.pointer_constraints != NULL) {
		wl_list_remove(&server.new_pointer_constraint.link);
	}
	wl_list_remove(&server.new_virtual_pointer.link);
	wl_list_remove(&server.new_virtual_keyboard.link);
	wl_list_remove(&server.output_manager_apply.link);
	wl_list_remove(&server.output_manager_test.link);
	wl_list_remove(&server.xdg_toplevel_decoration.link);
	wl_list_remove(&server.new_xdg_toplevel.link);
	wl_list_remove(&server.new_xdg_popup.link);
	wl_list_remove(&server.cursor_shape_manager_set_shape.link);
	wl_list_remove(&server.new_idle_inhibitor_v1.link);
	wl_list_remove(&server.new_output.link);
	wl_list_remove(&server.output_layout_change.link);

end:
	if (pid != 0)
		app_ret = cleanup_primary_client(pid);
	if (!ret && server.return_app_code)
		ret = app_ret;

	wl_event_source_remove(sigint_source);
	wl_event_source_remove(sigterm_source);
	if (sigchld_source) {
		wl_event_source_remove(sigchld_source);
	}
	layer_destroy(&server);
	ipc_destroy(&server);
	tile_destroy(&server);
	keybind_destroy(&server);
	seat_destroy(server.seat);
	/* This function is not null-safe, but we only ever get here
	   with a proper wl_display. */
	wl_display_destroy(server.wl_display);
	wlr_xcursor_manager_destroy(server.xcursor_manager);
	if (server.scene != NULL) {
		wlr_scene_node_destroy(&server.scene->tree.node);
	}
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);

	/* Live reload: everything (backend, session, display, clients) is
	 * gone now, so the fresh instance can take the DRM seat again.  The
	 * original argv is preserved, so -s/-A/profile flags survive. */
	if (server.reload_pending) {
		char **args = calloc((size_t) argc + 1, sizeof(char *));
		if (args != NULL) {
			args[0] = server.exe_path;
			for (int i = 1; i < argc; i++) {
				args[i] = argv[i];
			}
			execv(server.exe_path, args);
			wlr_log_errno(WLR_ERROR, "oxide: reload exec failed: %s", server.exe_path);
			free(args);
		}
		return 1;
	}
	return ret;
}
