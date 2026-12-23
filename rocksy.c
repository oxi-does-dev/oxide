#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "rocksy.h"
#include <wlr/util/log.h>

/* Spawn the shell again after this many ms (then double up to the cap). */
#define SHELL_BACKOFF 500
#define SHELL_BACKOFF_MAX 15000
/* A shell that lived longer than this is healthy: a fresh crash resets the
 * backoff instead of growing it. */
#define SHELL_HEALTHY_MS 15000

static char qml_path[PATH_MAX];
static char rocksy_path[PATH_MAX];
static char shell_cmd[2 * PATH_MAX];

/* Path to the Rocksy QML config, or NULL when there is nowhere to look. */
static const char *
find_qml(void)
{
	const char *config = getenv("XDG_CONFIG_HOME");
	if (config == NULL || config[0] == '\0') {
		const char *home = getenv("HOME");
		if (home == NULL || home[0] == '\0') {
			return NULL;
		}
		snprintf(qml_path, sizeof qml_path, "%s/.config/quickshell/roksi/shell.qml", home);
	} else {
		snprintf(qml_path, sizeof qml_path, "%s/quickshell/roksi/shell.qml", config);
	}
	return qml_path;
}

/* The command to run for the integrated shell (NULL → disabled).
 *
 * Default is the rocksy wrapper: its no-argument branch holds a startup
 * lock and refuses a second instance, so a manual `rocksy reload` and a
 * builtin respawn never produce two shells on one display. */
static const char *
shell_command(struct ox_server *server)
{
	const char *env = server->settings.shell_command;
	if (env != NULL && env[0] != '\0') {
		/* Override: `off`/`none`/`0`/`no`/`disabled` removes the shell,
		 * anything else runs with sh -c. */
		if (strcmp(env, "0") == 0 ||
				strcasecmp(env, "off") == 0 ||
				strcasecmp(env, "none") == 0 ||
				strcasecmp(env, "no") == 0 ||
				strcasecmp(env, "disabled") == 0) {
			return NULL;
		}
		return env;
	}

	const char *qml = find_qml();
	if (qml == NULL || access(qml, F_OK) != 0) {
		wlr_log(WLR_INFO, "Rocksy shell config not found; integrated shell disabled");
		return NULL;
	}

	const char *home = getenv("HOME");
	if (home != NULL && home[0] != '\0') {
		snprintf(rocksy_path, sizeof rocksy_path, "%s/bin/rocksy", home);
		if (access(rocksy_path, X_OK) == 0) {
			/* `exec` replaces sh with the wrapper before it starts
			 * quickshell, so the tracked pid stays the shell itself.
			 * The log is the same file `rocksy reload` writes: the
			 * builtin's own attempts (and the wrapper's) all end up
			 * visible post-mortem, instead of lost on tty1. */
			snprintf(shell_cmd, sizeof shell_cmd,
				 "exec %s >> \"$HOME/.cache/roksi/shell.log\" 2>&1",
				 rocksy_path);
			return shell_cmd;
		}
	}

	/* Fallback without the wrapper: the same quickshell incantation the
	 * wrapper uses (-n refuses a second instance of the config). */
	snprintf(shell_cmd, sizeof shell_cmd, "quickshell -n -p %s", qml);
	return shell_cmd;
}

static void
shell_launch(struct ox_server *server)
{
	const char *cmd = shell_command(server);
	if (cmd == NULL) {
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "Cannot fork for the integrated shell");
		return;
	}
	if (pid == 0) {
		/* Own session: killing the pgid on shutdown reaches quickshell
		 * and its driftshell-* helpers in one go. */
		setsid();
		sigset_t set;
		sigemptyset(&set);
		sigprocmask(SIG_SETMASK, &set, NULL);
		execl("/bin/sh", "sh", "-c", cmd, (char *) NULL);
		wlr_log_errno(WLR_ERROR, "Cannot exec the integrated shell");
		_exit(127);
	}

	server->shell_pid = pid;
	clock_gettime(CLOCK_MONOTONIC, &server->shell_started);
	wlr_log(WLR_INFO, "Integrated shell spawned (pid %d): %s", (int)pid, cmd);
}

/* Fires when the tracked shell died: reap it and schedule a respawn with
 * doubling backoff (reset when the previous run was long-lived). */
static int
shell_sigchld(int signal, void *data)
{
	struct ox_server *server = data;
	if (server->shell_pid == 0) {
		return 0;
	}

	int status;
	pid_t pid = waitpid(server->shell_pid, &status, WNOHANG);
	if (pid != server->shell_pid) {
		/* Not ours (autostart leftovers) or not dead yet. */
		return 0;
	}
	server->shell_pid = 0;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	long uptime = (now.tv_sec - server->shell_started.tv_sec) * 1000 +
		      (now.tv_nsec - server->shell_started.tv_nsec) / 1000000;

	if (WIFSIGNALED(status)) {
		int sig = WTERMSIG(status);
		wlr_log(WLR_ERROR, "Rocksy shell died from signal %d after %ld ms",
			sig, uptime);
		/* SIGTERM/SIGINT/SIGHUP mean `rocksy stop` or `rocksy reload`,
		 * not a crash. Respawning would fight the user (and reload
		 * starts its own shell right after). */
		if (sig == SIGTERM || sig == SIGINT || sig == SIGHUP) {
			return 0;
		}
	} else if (WIFEXITED(status)) {
		int code = WEXITSTATUS(status);
		wlr_log(WLR_ERROR, "Rocksy shell exited with status %d after %ld ms",
			code, uptime);
		/* Clean exit: `rocksy stop`, or the wrapper found a shell already
		 * running (manual `rocksy` / `rocksy reload`) and exited 0.
		 * Respawn only on abnormal exits, otherwise this spins forever:
		 * each respawn sees the live shell, exits 0, and is respawned. */
		if (code == 0) {
			return 0;
		}
	}

	if (server->shell_stopping) {
		return 0;
	}

	/* A shell that survived a while is healthy: start over gently.
	 * One crashing immediately means something is broken: back off. */
	server->shell_backoff = uptime > SHELL_HEALTHY_MS
		? SHELL_BACKOFF
		: (server->shell_backoff * 2 < SHELL_BACKOFF_MAX
			   ? server->shell_backoff * 2
			   : SHELL_BACKOFF_MAX);
	wlr_log(WLR_INFO, "Respawning the shell in %d ms", server->shell_backoff);
	if (server->shell_respawn_timer != NULL) {
		wl_event_source_timer_update(server->shell_respawn_timer, server->shell_backoff);
	}
	return 0;
}

static int
shell_respawn_tick(void *data)
{
	struct ox_server *server = data;
	if (server->shell_pid == 0 && !server->shell_stopping) {
		shell_launch(server);
	}
	return 0;
}

/* A `rocksy`/`quickshell` line in autostart means the user manages the
 * shell themselves (spawned detached, we cannot track it): the builtin
 * spawn must not run a second copy on top of theirs. */
static bool
autostart_manages_shell(void)
{
	const char *config_home = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	char path[PATH_MAX];

	if (config_home != NULL && config_home[0] != '\0') {
		snprintf(path, sizeof path, "%s/oxide/autostart", config_home);
	} else if (home != NULL && home[0] != '\0') {
		snprintf(path, sizeof path, "%s/.config/oxide/autostart", home);
	} else {
		return false;
	}

	FILE *file = fopen(path, "r");
	if (file == NULL) {
		return false;
	}

	char line[2048];
	while (fgets(line, sizeof line, file) != NULL) {
		/* Skip whitespace and comments: a commented-out `rocksy reload`
		 * is a documentation, not a running shell. */
		char *p = line;
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '#' || *p == '\0') {
			continue;
		}
		if (strstr(p, "rocksy") != NULL || strstr(p, "quickshell") != NULL) {
			fclose(file);
			return true;
		}
	}

	fclose(file);
	return false;
}

void
rocksy_startup(struct ox_server *server)
{
	if (server->shell_sigchld != NULL) {
		return; /* already integrated */
	}
	if (autostart_manages_shell()) {
		wlr_log(WLR_DEBUG, "Integrated shell skipped: autostart manages the shell");
		return;
	}

	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
	server->shell_sigchld = wl_event_loop_add_signal(loop, SIGCHLD, shell_sigchld, server);
	server->shell_respawn_timer = wl_event_loop_add_timer(loop, shell_respawn_tick, server);
	server->shell_backoff = SHELL_BACKOFF;
	shell_launch(server);
}

void
rocksy_shutdown(struct ox_server *server)
{
	if (server->shell_pid > 0) {
		server->shell_stopping = true;

		/* The shell runs in its own session (setsid in shell_launch),
		 * so the pgid signal reaches quickshell and its helpers. */
		kill(-server->shell_pid, SIGTERM);
		kill(server->shell_pid, SIGTERM);

		int status;
		struct timespec nap = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};
		for (int i = 0; i < 50; i++) {
			if (waitpid(server->shell_pid, &status, WNOHANG) == server->shell_pid) {
				server->shell_pid = 0;
				break;
			}
			nanosleep(&nap, NULL);
		}
		if (server->shell_pid > 0) {
			wlr_log(WLR_INFO, "The shell ignores SIGTERM; sending SIGKILL");
			kill(-server->shell_pid, SIGKILL);
			kill(server->shell_pid, SIGKILL);
			waitpid(server->shell_pid, &status, 0);
			server->shell_pid = 0;
		}
	}

	if (server->shell_sigchld != NULL) {
		wl_event_source_remove(server->shell_sigchld);
		server->shell_sigchld = NULL;
	}
	if (server->shell_respawn_timer != NULL) {
		wl_event_source_remove(server->shell_respawn_timer);
		server->shell_respawn_timer = NULL;
	}
	if (server->shell_stopping) {
		server->shell_stopping = false;
	}
}

void
rocksy_reload(struct ox_server *server)
{
	rocksy_shutdown(server);
	rocksy_startup(server);
}

