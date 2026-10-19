/*
 * Oxide: small helpers for spawning apps and talking to the shell.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "util.h"

void
ox_spawn(const char *cmd)
{
	if (cmd == NULL || *cmd == '\0') {
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		return;
	}

	if (pid == 0) {
		/* Detach from the compositor: new session, and double-fork so
		 * that the grandchild is reparented away from us and we never
		 * have to reap it. */
		setsid();
		pid_t child = fork();
		if (child == 0) {
			execl("/bin/sh", "sh", "-c", cmd, (char *) NULL);
			_exit(127);
		}
		_exit(0);
	}

	/* Reap the short-lived intermediate child right away. */
	waitpid(pid, NULL, 0);
}

bool
ox_spawn_home(const char *rel, const char *args)
{
	const char *home = getenv("HOME");
	if (home == NULL || rel == NULL) {
		return false;
	}

	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", home, rel);
	if (access(path, X_OK) != 0) {
		return false;
	}

	char cmd[8192];
	snprintf(cmd, sizeof(cmd), "%s%s%s", path, (args != NULL && *args != '\0') ? " " : "",
		 (args != NULL) ? args : "");
	ox_spawn(cmd);
	return true;
}

bool
ox_signal(const char *name)
{
	return ox_spawn_home(".local/bin/driftshell-signal", name);
}
