#ifndef OX_SETTINGS_H
#define OX_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>

/* Runtime configuration: one place for every tunable default, the config
 * file (~/.config/oxide/config) and the OXIDE_* environment overrides.
 *
 * The file format is Hyprland-flavoured: key = value lines in sections
 * ([general], [decoration], [animations], [input], [misc], [keys]),
 * $variables, source = <file> includes, monitor = ..., env = ...,
 * exec_once = ... and Hypr-style bind = MODS, KEY, DISPATCHER, args lines.
 * The original flat keys (gap = 10, anim_ms = 170, ...) keep working, and
 * -a/-A/-m/-d/-D/-s/-x on the command line still win over the file.
 *
 * Nothing in the compositor should read these values with getenv() itself;
 * subsystems read struct ox_settings and re-apply it on reload.
 */

#define OX_WORKSPACES_MAX 32
#define OX_PATH_MAX 512
#define OX_COMMAND_MAX 1024
#define OX_COLOR_MAX 16

/* Workspace slide easing (settings.workspace_easing). */
enum ox_anim_easing {
	OX_ANIM_EASING_LINEAR = 0,
	OX_ANIM_EASING_OUT = 1, /* cubic ease-out (the original look) */
	OX_ANIM_EASING_OUT_QUAD = 2,
	OX_ANIM_EASING_IN_OUT = 3,
};

struct ox_env_var {
	char *name;
	char *value;
};

struct ox_settings {
	/* [general] / legacy flat keys */
	int workspaces;
	int gap; /* legacy: sets gaps_in and gaps_out together */
	int gaps_in;
	int gaps_out;
	int border; /* legacy alias of border_size, kept in sync */
	int border_size;
	bool border_enabled;
	double master_ratio;
	char master_side[16]; /* "left" or "right" */
	char layout[32];	/* only "master" today */
	bool smart_gaps;
	char new_window_position[16]; /* "bottom", "top" or "master" */
	int master_min_width;
	double float_ratio;
	double float_max_ratio;
	int float_min_width;
	int float_min_height;
	int divider_hit_width;

	/* [animations] */
	int anim_ms;
	bool animations_enabled;
	int workspace_easing; /* enum ox_anim_easing */

	/* Pointer acceleration (also driven live by oxide msg accel). */
	double accel_speed;
	bool accel_speed_set;
	char accel_profile[16]; /* "", "adaptive" or "flat" */

	/* [input] */
	int follow_mouse; /* 0 off, 1/2 on */
	char kb_layout[128];
	char kb_variant[128];
	char kb_options[256];
	char kb_model[128];
	char kb_rules[512];
	int kb_repeat_rate;
	int kb_repeat_delay;
	bool numlock_by_default;
	/* libinput pointer knobs; -1 means "leave the device default". */
	int input_natural_scroll;
	int input_left_handed;
	int input_tap_to_click;
	int input_tap_drag;
	int input_tap_drag_lock;
	int input_dwt;
	int input_middle_emulation;
	int input_click_method; /* libinput_config_click_method, -1 unset */
	int input_scroll_method; /* libinput_config_scroll_method, -1 unset */
	int input_scroll_button; /* 0 unset */
	int input_tap_button_map; /* libinput_config_tap_button_map, -1 unset */
	int input_clickfinger_button_map;

	/* [decoration] */
	char color_focus[OX_COLOR_MAX];
	char color_normal[OX_COLOR_MAX];

	/* [misc] behaviour */
	bool allow_vt_switch;
	bool server_decoration;
	char output_mode[16]; /* "extend" or "last" */
	char log_level[16];   /* "error", "warn", "info" or "debug" */
	bool restore_session;
	char cursor_theme[128];
	int cursor_size; /* 0 = unset (env/default) */
	char cursor_name[128];
	char float_apps[OX_COMMAND_MAX]; /* comma separated app ids */
	bool float_transient; /* dialogs/transients float over their parent */
	bool divider_drag;
	bool super_tap_launcher;
	bool wheel_workspace;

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

	/* Hypr-style rule lists, kept in file order. */
	char **monitor_rules; /* raw "monitor = ..." specs */
	int monitor_rules_len;
	int monitor_rules_cap;
	char **exec_once; /* run once at startup */
	int exec_once_len;
	int exec_once_cap;
	char **window_rules; /* raw Hypr windowrule specs */
	int window_rules_len;
	int window_rules_cap;
	struct ox_env_var *env_vars; /* [env] / env = NAME, value */
	int env_vars_len;
	int env_vars_cap;
};

/* Fill every field with the built-in default (including XDG paths). */
void settings_defaults(struct ox_settings *settings);

/* Overlay ~/.config/oxide/config, then the OXIDE_* environment.  Safe to
 * call before wlr_log_init(): it reports problems on stderr. */
void settings_load(struct ox_settings *settings);

/* Apply the [env] entries to the process environment (for children). */
void settings_apply_env(const struct ox_settings *settings);

/* Free every heap list owned by the settings (used before a reload). */
void settings_free(struct ox_settings *settings);

/* Set one canonical key (used by `oxide msg setoption`).  Section-less
 * Hypr spellings (border_size, active_border_color, ...) are accepted. */
bool settings_set_value(struct ox_settings *settings, const char *key, const char *value);

/* Read one canonical key back as text (used by `oxide msg getoption`). */
bool settings_get_value(const struct ox_settings *settings, const char *key, char *buf, size_t len);

#endif
