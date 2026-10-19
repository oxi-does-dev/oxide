#ifndef OX_UTIL_H
#define OX_UTIL_H

#include <stdbool.h>

/* Run a command through the shell, detached from oxide (double-fork). */
void ox_spawn(const char *cmd);

/* Spawn "$HOME/<rel>" (if it exists and is executable) with optional args. */
bool ox_spawn_home(const char *rel, const char *args);

/* Append a toggle signal for the Rocksy shell (~/.local/bin/driftshell-signal). */
bool ox_signal(const char *name);

#endif
