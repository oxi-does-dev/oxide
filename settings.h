#ifndef OX_SETTINGS_H
#define OX_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>

/* Runtime configuration: one place for every tunable default, the config
 * file (~/.config/oxide/config) and the OXIDE_* environment overrides.
 * Nothing in the compositor should read these values with getenv() itself.
 */

#define OX_WORKSPACES_MAX 32
#define OX_PATH_MAX 512
#define OX_COMMAND_MAX 1024
#define OX_COLOR_MAX 16

struct ox_settings {
	int workspaces;
	int gap;
	int border;
	double master_ratio;
	int anim_ms;
	char color_focus[OX_COLOR_MAX];
	char color_normal[OX_COLOR_MAX];

	/* Commands are shell snippets, run through /bin/sh. */
	char terminal[OX_COMMAND_MAX];
	char terminal_alt[OX_COMMAND_MAX];
	char lock_command[OX_COMMAND_MAX];
	char volume_up[OX_COMMAND_MAX];
	char volume_down[OX_COMMAND_MAX];
	char volume_mute[OX_COMMAND_MAX];

	/* Empty means "use the built-in rocksy wrapper". */
	char shell_command[OX_COMMAND_MAX];

	char runtime_dir[OX_PATH_MAX];
	char config_path[OX_PATH_MAX];
	char autostart_path[OX_PATH_MAX];
	char restore_apps_path[OX_PATH_MAX];
	char session_path[OX_PATH_MAX];
	char legacy_session_path[OX_PATH_MAX];

	bool xwayland;

	/* Raw lines from the [keys] section; parsed by keybind.c so that this
	 * module does not need to know about xkb or evdev keycodes. */
	char **key_bindings;
	int key_bindings_len;
	int key_bindings_cap;
};

/* Fill every field with the built-in default (including XDG paths). */
void settings_defaults(struct ox_settings *settings);

/* Overlay ~/.config/oxide/config, then the OXIDE_* environment.  Safe to
 * call before wlr_log_init(): it reports problems on stderr. */
void settings_load(struct ox_settings *settings);

void settings_free(struct ox_settings *settings);

#endif
