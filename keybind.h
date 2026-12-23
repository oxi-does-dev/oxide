#ifndef OX_KEYBIND_H
#define OX_KEYBIND_H

#include <stdbool.h>
#include <stdint.h>

struct ox_server;

/* Table-driven key bindings (see keybind.c).
 *
 * The built-in table mirrors the driftwm chords; a [keys] section in
 * ~/.config/oxide/config overrides them:
 *
 *   [keys]
 *   super+Return = terminal
 *   super+shift+t = terminal-alt
 *   super+p = spawn wofi --show drun
 *   super+alt+1 = move-workspace 1
 *
 * Chord = modifiers (super/alt/ctrl/shift) + a key name, matched against
 * evdev keycodes so the layout does not matter.  The last binding for a
 * chord wins.  Actions are documented in the README. */

void keybind_init(struct ox_server *server);
void keybind_destroy(struct ox_server *server);
/* Rebuild the binding table from the (already reloaded) settings. */
void keybind_reload(struct ox_server *server);
bool keybind_handle(struct ox_server *server, uint32_t keycode, uint32_t modifiers);

#endif
