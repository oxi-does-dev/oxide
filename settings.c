/*
 * Oxide: runtime settings.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <libinput.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "settings.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static char *
trim(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) {
		*--end = '\0';
	}
	return s;
}

static void
copy_string(char *dst, size_t len, const char *src)
{
	if (len == 0) {
		return;
	}
	snprintf(dst, len, "%s", src != NULL ? src : "");
}

static bool
copy_checked(char *dst, size_t len, const char *src)
{
	if (src == NULL || strlen(src) >= len) {
		return false;
	}
	memcpy(dst, src, strlen(src) + 1);
	return true;
}

static bool
parse_bool(const char *value, bool *out)
{
	if (strcasecmp(value, "1") == 0 || strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0 ||
	    strcasecmp(value, "on") == 0) {
		*out = true;
		return true;
	}
	if (strcasecmp(value, "0") == 0 || strcasecmp(value, "false") == 0 || strcasecmp(value, "no") == 0 ||
	    strcasecmp(value, "off") == 0) {
		*out = false;
		return true;
	}
	return false;
}

/* Tri-state input booleans: -1 unset, 0 false, 1 true. */
static bool
parse_bool_tri(const char *value, int *out)
{
	bool b;
	if (!parse_bool(value, &b)) {
		return false;
	}
	*out = b ? 1 : 0;
	return true;
}

static bool
parse_int(const char *value, int min, int max, int *out)
{
	char *end = NULL;
	errno = 0;
	long n = strtol(value, &end, 10);
	if (errno != 0 || end == value || *end != '\0' || n < min || n > max) {
		return false;
	}
	*out = (int) n;
	return true;
}

static bool
parse_double(const char *value, double min, double max, double *out)
{
	char *end = NULL;
	errno = 0;
	double n = strtod(value, &end);
	if (errno != 0 || end == value || *end != '\0' || n < min || n > max) {
		return false;
	}
	*out = n;
	return true;
}

/* Canonical key spelling: lower case, '-' folds to '_'. */
static void
normalize_key(char *key)
{
	for (char *p = key; *p != '\0'; p++) {
		if (*p == '-') {
			*p = '_';
		} else {
			*p = (char) tolower((unsigned char) *p);
		}
	}
}

static bool
ci_contains(const char *haystack, const char *needle)
{
	size_t n = strlen(needle);
	if (n == 0) {
		return true;
	}
	for (const char *p = haystack; *p != '\0'; p++) {
		size_t i = 0;
		while (i < n && p[i] != '\0' && tolower((unsigned char) p[i]) == tolower((unsigned char) needle[i])) {
			i++;
		}
		if (i == n) {
			return true;
		}
	}
	return false;
}

static bool
strlist_add(char ***list, int *len, int *cap, const char *value)
{
	if (*len >= *cap) {
		int new_cap = *cap > 0 ? *cap * 2 : 16;
		char **grown = realloc(*list, (size_t) new_cap * sizeof(*grown));
		if (grown == NULL) {
			return false;
		}
		*list = grown;
		*cap = new_cap;
	}
	char *copy = strdup(value != NULL ? value : "");
	if (copy == NULL) {
		return false;
	}
	(*list)[(*len)++] = copy;
	return true;
}

static bool
settings_add_env(struct ox_settings *settings, const char *name, const char *value)
{
	for (int i = 0; i < settings->env_vars_len; i++) {
		if (strcmp(settings->env_vars[i].name, name) == 0) {
			char *copy = strdup(value != NULL ? value : "");
			if (copy == NULL) {
				return false;
			}
			free(settings->env_vars[i].value);
			settings->env_vars[i].value = copy;
			return true;
		}
	}
	if (settings->env_vars_len >= settings->env_vars_cap) {
		int cap = settings->env_vars_cap > 0 ? settings->env_vars_cap * 2 : 16;
		struct ox_env_var *grown = realloc(settings->env_vars, (size_t) cap * sizeof(*grown));
		if (grown == NULL) {
			return false;
		}
		settings->env_vars = grown;
		settings->env_vars_cap = cap;
	}
	char *name_copy = strdup(name);
	char *value_copy = strdup(value != NULL ? value : "");
	if (name_copy == NULL || value_copy == NULL) {
		free(name_copy);
		free(value_copy);
		return false;
	}
	settings->env_vars[settings->env_vars_len].name = name_copy;
	settings->env_vars[settings->env_vars_len].value = value_copy;
	settings->env_vars_len++;
	return true;
}

void
settings_apply_env(const struct ox_settings *settings)
{
	for (int i = 0; i < settings->env_vars_len; i++) {
		setenv(settings->env_vars[i].name, settings->env_vars[i].value, 1);
	}
}

static void
config_base(char *buf, size_t len)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");

	if (xdg != NULL && xdg[0] == '/') {
		snprintf(buf, len, "%s/oxide", xdg);
	} else if (home != NULL && home[0] != '\0') {
		snprintf(buf, len, "%s/.config/oxide", home);
	} else {
		snprintf(buf, len, "/tmp/oxide");
	}
}

void
settings_defaults(struct ox_settings *settings)
{
	memset(settings, 0, sizeof(*settings));

	settings->workspaces = 9;
	settings->gap = 10;
	settings->gaps_in = 10;
	settings->gaps_out = 10;
	settings->border = 2;
	settings->border_size = 2;
	settings->border_enabled = true;
	settings->master_ratio = 0.6;
	copy_string(settings->master_side, sizeof(settings->master_side), "left");
	copy_string(settings->layout, sizeof(settings->layout), "master");
	settings->smart_gaps = false;
	copy_string(settings->new_window_position, sizeof(settings->new_window_position), "bottom");
	settings->master_min_width = 160;
	settings->float_ratio = 0.6;
	settings->float_max_ratio = 0.9;
	settings->float_min_width = 160;
	settings->float_min_height = 100;
	settings->divider_hit_width = 7;
	settings->anim_ms = 170;
	settings->animations_enabled = true;
	settings->workspace_easing = OX_ANIM_EASING_OUT;
	settings->accel_speed = 0.0;
	settings->accel_speed_set = false;
	settings->accel_profile[0] = '\0';
	settings->follow_mouse = 0;
	settings->kb_repeat_rate = 25;
	settings->kb_repeat_delay = 600;
	settings->numlock_by_default = false;
	settings->input_natural_scroll = -1;
	settings->input_left_handed = -1;
	settings->input_tap_to_click = -1;
	settings->input_tap_drag = -1;
	settings->input_tap_drag_lock = -1;
	settings->input_dwt = -1;
	settings->input_middle_emulation = -1;
	settings->input_click_method = -1;
	settings->input_scroll_method = -1;
	settings->input_scroll_button = 0;
	settings->input_tap_button_map = -1;
	settings->input_clickfinger_button_map = -1;
	copy_string(settings->color_focus, sizeof(settings->color_focus), "#88C0D0");
	copy_string(settings->color_normal, sizeof(settings->color_normal), "#4C566A");
	settings->allow_vt_switch = false;
	settings->server_decoration = true;
	copy_string(settings->output_mode, sizeof(settings->output_mode), "extend");
	copy_string(settings->log_level, sizeof(settings->log_level), "info");
	settings->restore_session = true;
	settings->cursor_size = 0;
	copy_string(settings->cursor_name, sizeof(settings->cursor_name), "left_ptr");
	copy_string(settings->float_apps, sizeof(settings->float_apps),
		    "thunar,pcmanfm,dolphin,nautilus,nemo,caja,zenity,yad,kdialog,"
		    "qpdfview,evince,xdg-desktop-portal-gtk");
	settings->float_transient = true;
	settings->divider_drag = true;
	settings->super_tap_launcher = true;
	settings->wheel_workspace = true;

	copy_string(settings->terminal, sizeof(settings->terminal), "kitty");
	copy_string(settings->terminal_alt, sizeof(settings->terminal_alt), "alacritty");
	copy_string(settings->lock_command, sizeof(settings->lock_command), "swaylock -f -c 0a0f0f --grace-sec 2 -K");
	copy_string(settings->volume_up, sizeof(settings->volume_up), "wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%+");
	copy_string(settings->volume_down, sizeof(settings->volume_down), "wpctl set-volume @DEFAULT_AUDIO_SINK@ 2%-");
	copy_string(settings->volume_mute, sizeof(settings->volume_mute), "wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
	settings->xwayland = true;

	char base[OX_PATH_MAX];
	config_base(base, sizeof(base));
	snprintf(settings->config_path, sizeof(settings->config_path), "%.*s/config",
		 (int) (sizeof(settings->config_path) - sizeof("/config")), base);
	snprintf(settings->autostart_path, sizeof(settings->autostart_path), "%.*s/autostart",
		 (int) (sizeof(settings->autostart_path) - sizeof("/autostart")), base);
	snprintf(settings->restore_apps_path, sizeof(settings->restore_apps_path), "%.*s/restore-apps",
		 (int) (sizeof(settings->restore_apps_path) - sizeof("/restore-apps")), base);

	const char *home = getenv("HOME");
	const char *state = getenv("XDG_STATE_HOME");
	if (state != NULL && state[0] == '/') {
		snprintf(settings->session_path, sizeof(settings->session_path), "%s/oxide/session.tsv", state);
	} else if (home != NULL && home[0] != '\0') {
		snprintf(settings->session_path, sizeof(settings->session_path), "%s/.local/state/oxide/session.tsv",
			 home);
	} else {
		snprintf(settings->session_path, sizeof(settings->session_path), "/tmp/oxide-session.tsv");
	}

	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime != NULL && runtime[0] != '\0') {
		copy_string(settings->runtime_dir, sizeof(settings->runtime_dir), runtime);
		snprintf(settings->legacy_session_path, sizeof(settings->legacy_session_path), "%s/oxide/session.tsv",
			 runtime);
	}
}

static bool
parse_easing(const char *value, int *out)
{
	if (strcasecmp(value, "linear") == 0) {
		*out = OX_ANIM_EASING_LINEAR;
	} else if (strcasecmp(value, "ease_out") == 0 || strcasecmp(value, "ease-out") == 0 ||
		   strcasecmp(value, "ease_out_cubic") == 0 || strcasecmp(value, "cubic") == 0 ||
		   strcasecmp(value, "default") == 0) {
		*out = OX_ANIM_EASING_OUT;
	} else if (strcasecmp(value, "ease_out_quad") == 0 || strcasecmp(value, "quad") == 0) {
		*out = OX_ANIM_EASING_OUT_QUAD;
	} else if (strcasecmp(value, "ease_in_out") == 0 || strcasecmp(value, "ease_in_out_cubic") == 0) {
		*out = OX_ANIM_EASING_IN_OUT;
	} else {
		return false;
	}
	return true;
}

static const char *
easing_name(int easing)
{
	switch (easing) {
	case OX_ANIM_EASING_LINEAR:
		return "linear";
	case OX_ANIM_EASING_OUT_QUAD:
		return "ease_out_quad";
	case OX_ANIM_EASING_IN_OUT:
		return "ease_in_out";
	default:
		return "ease_out";
	}
}

static bool
parse_click_method(const char *value, int *out)
{
	if (strcasecmp(value, "none") == 0) {
		*out = LIBINPUT_CONFIG_CLICK_METHOD_NONE;
	} else if (strcasecmp(value, "button_areas") == 0 || strcasecmp(value, "button-areas") == 0 ||
		   strcasecmp(value, "areas") == 0) {
		*out = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
	} else if (strcasecmp(value, "clickfinger") == 0 || strcasecmp(value, "finger") == 0) {
		*out = LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER;
	} else {
		return false;
	}
	return true;
}

static bool
parse_scroll_method(const char *value, int *out)
{
	if (strcasecmp(value, "none") == 0 || strcasecmp(value, "no_scroll") == 0 ||
	    strcasecmp(value, "disabled") == 0) {
		*out = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
	} else if (strcasecmp(value, "two_finger") == 0 || strcasecmp(value, "2fg") == 0) {
		*out = LIBINPUT_CONFIG_SCROLL_2FG;
	} else if (strcasecmp(value, "edge") == 0) {
		*out = LIBINPUT_CONFIG_SCROLL_EDGE;
	} else if (strcasecmp(value, "on_button_down") == 0 || strcasecmp(value, "on_button_click") == 0 ||
		   strcasecmp(value, "button") == 0) {
		*out = LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN;
	} else if (strcasecmp(value, "circular") == 0) {
		*out = LIBINPUT_CONFIG_SCROLL_CIRCULAR;
	} else {
		return false;
	}
	return true;
}

static bool
parse_tap_button_map(const char *value, int *out)
{
	if (strcasecmp(value, "lrm") == 0 || strcasecmp(value, "left_right_middle") == 0) {
		*out = LIBINPUT_CONFIG_TAP_MAP_LRM;
	} else if (strcasecmp(value, "lmr") == 0 || strcasecmp(value, "left_middle_right") == 0) {
		*out = LIBINPUT_CONFIG_TAP_MAP_LMR;
	} else {
		return false;
	}
	return true;
}

/* Apply one config-file or environment value.  Returns false when the key
 * is unknown or the value is out of range. */
static bool
settings_apply_key(struct ox_settings *settings, const char *section, const char *raw_key, const char *value)
{
	char keybuf[256];
	snprintf(keybuf, sizeof(keybuf), "%s", raw_key != NULL ? raw_key : "");
	normalize_key(keybuf);
	const char *k = keybuf;
	const char *sec = section != NULL ? section : "";

	/* Section-local spellings translate to one canonical key. */
	if (strcmp(sec, "input") == 0) {
		if (strcmp(k, "layout") == 0) k = "kb_layout";
		else if (strcmp(k, "variant") == 0) k = "kb_variant";
		else if (strcmp(k, "options") == 0) k = "kb_options";
		else if (strcmp(k, "model") == 0) k = "kb_model";
		else if (strcmp(k, "rules") == 0) k = "kb_rules";
		else if (strcmp(k, "sensitivity") == 0) k = "accel_speed";
		else if (strcmp(k, "profile") == 0) k = "accel_profile";
		else if (strcmp(k, "repeat_rate") == 0) k = "kb_repeat_rate";
		else if (strcmp(k, "repeat_delay") == 0) k = "kb_repeat_delay";
		else if (strcmp(k, "disable_while_typing") == 0) k = "dwt";
	} else if (strcmp(sec, "general") == 0) {
		if (strcmp(k, "workspace_count") == 0) k = "workspaces";
		else if (strcmp(k, "border") == 0) k = "border_size";
		else if (strcmp(k, "master_width_ratio") == 0) k = "master_ratio";
		else if (strcmp(k, "master_position") == 0) k = "master_side";
		else if (strcmp(k, "open_new_windows_at") == 0) k = "new_window_position";
	} else if (strcmp(sec, "decoration") == 0) {
		if (strcmp(k, "active_border_color") == 0 || strcmp(k, "active_color") == 0 ||
		    strcmp(k, "color_focus") == 0) {
			k = "color_focus";
		} else if (strcmp(k, "inactive_border_color") == 0 || strcmp(k, "inactive_color") == 0 ||
			   strcmp(k, "color_normal") == 0) {
			k = "color_normal";
		} else if (strcmp(k, "border") == 0) {
			k = "border_size";
		} else if (strcmp(k, "enabled") == 0) {
			k = "border_enabled";
		}
	} else if (strcmp(sec, "animations") == 0 || strcmp(sec, "animation") == 0) {
		if (strcmp(k, "enabled") == 0) k = "animations_enabled";
		else if (strcmp(k, "workspace_ms") == 0 || strcmp(k, "duration") == 0) k = "anim_ms";
		else if (strcmp(k, "easing") == 0) k = "workspace_easing";
	} else if (strcmp(sec, "misc") == 0) {
		if (strcmp(k, "decoration") == 0) k = "server_decoration";
		else if (strcmp(k, "multi_output_mode") == 0) k = "output_mode";
		else if (strcmp(k, "session_restore") == 0) k = "restore_session";
		else if (strcmp(k, "float_dialogs") == 0) k = "float_transient";
	}

	if (strcmp(k, "workspaces") == 0 || strcmp(k, "workspace_count") == 0) {
		return parse_int(value, 1, OX_WORKSPACES_MAX, &settings->workspaces);
	}
	if (strcmp(k, "gap") == 0) {
		int n;
		if (!parse_int(value, 0, 200, &n)) return false;
		settings->gap = n;
		settings->gaps_in = n;
		settings->gaps_out = n;
		return true;
	}
	if (strcmp(k, "gaps_in") == 0) {
		return parse_int(value, 0, 200, &settings->gaps_in);
	}
	if (strcmp(k, "gaps_out") == 0) {
		return parse_int(value, 0, 200, &settings->gaps_out);
	}
	if (strcmp(k, "border") == 0 || strcmp(k, "border_size") == 0) {
		int n;
		if (!parse_int(value, 0, 64, &n)) return false;
		settings->border = n;
		settings->border_size = n;
		return true;
	}
	if (strcmp(k, "border_enabled") == 0) {
		return parse_bool(value, &settings->border_enabled);
	}
	if (strcmp(k, "master_ratio") == 0) {
		return parse_double(value, 0.15, 0.85, &settings->master_ratio);
	}
	if (strcmp(k, "master_side") == 0 || strcmp(k, "master_position") == 0) {
		if (strcasecmp(value, "left") == 0) {
			copy_string(settings->master_side, sizeof(settings->master_side), "left");
		} else if (strcasecmp(value, "right") == 0) {
			copy_string(settings->master_side, sizeof(settings->master_side), "right");
		} else {
			return false;
		}
		return true;
	}
	if (strcmp(k, "layout") == 0) {
		if (strcasecmp(value, "master") == 0 || strcasecmp(value, "master-stack") == 0 ||
		    strcasecmp(value, "master_stack") == 0) {
			copy_string(settings->layout, sizeof(settings->layout), "master");
			return true;
		}
		return false;
	}
	if (strcmp(k, "smart_gaps") == 0) {
		return parse_bool(value, &settings->smart_gaps);
	}
	if (strcmp(k, "new_window_position") == 0 || strcmp(k, "open_new_windows_at") == 0) {
		if (strcasecmp(value, "bottom") == 0) {
			copy_string(settings->new_window_position, sizeof(settings->new_window_position), "bottom");
		} else if (strcasecmp(value, "top") == 0) {
			copy_string(settings->new_window_position, sizeof(settings->new_window_position), "top");
		} else if (strcasecmp(value, "master") == 0) {
			copy_string(settings->new_window_position, sizeof(settings->new_window_position), "master");
		} else {
			return false;
		}
		return true;
	}
	if (strcmp(k, "master_min_width") == 0) {
		return parse_int(value, 0, 2000, &settings->master_min_width);
	}
	if (strcmp(k, "float_ratio") == 0) {
		return parse_double(value, 0.05, 0.95, &settings->float_ratio);
	}
	if (strcmp(k, "float_max_ratio") == 0) {
		return parse_double(value, 0.1, 1.0, &settings->float_max_ratio);
	}
	if (strcmp(k, "float_min_width") == 0) {
		return parse_int(value, 0, 2000, &settings->float_min_width);
	}
	if (strcmp(k, "float_min_height") == 0) {
		return parse_int(value, 0, 2000, &settings->float_min_height);
	}
	if (strcmp(k, "divider_hit_width") == 0) {
		return parse_int(value, 0, 100, &settings->divider_hit_width);
	}
	if (strcmp(k, "anim_ms") == 0 || strcmp(k, "workspace_ms") == 0) {
		return parse_int(value, 0, 2000, &settings->anim_ms);
	}
	if (strcmp(k, "animations_enabled") == 0 || strcmp(k, "animation_enabled") == 0) {
		return parse_bool(value, &settings->animations_enabled);
	}
	if (strcmp(k, "workspace_easing") == 0 || strcmp(k, "animation_easing") == 0 || strcmp(k, "easing") == 0) {
		return parse_easing(value, &settings->workspace_easing);
	}
	if (strcmp(k, "accel_speed") == 0 || strcmp(k, "sensitivity") == 0) {
		if (!parse_double(value, -1.0, 1.0, &settings->accel_speed)) {
			return false;
		}
		settings->accel_speed_set = true;
		return true;
	}
	if (strcmp(k, "accel_profile") == 0 || strcmp(k, "profile") == 0) {
		if (strcasecmp(value, "adaptive") == 0) {
			copy_string(settings->accel_profile, sizeof(settings->accel_profile), "adaptive");
		} else if (strcasecmp(value, "flat") == 0) {
			copy_string(settings->accel_profile, sizeof(settings->accel_profile), "flat");
		} else if (strcasecmp(value, "default") == 0) {
			settings->accel_profile[0] = '\0';
		} else {
			return false;
		}
		return true;
	}
	if (strcmp(k, "follow_mouse") == 0) {
		int n;
		if (parse_int(value, 0, 2, &n)) {
			settings->follow_mouse = n;
			return true;
		}
		bool b;
		if (!parse_bool(value, &b)) return false;
		settings->follow_mouse = b ? 1 : 0;
		return true;
	}
	if (strcmp(k, "color_focus") == 0 || strcmp(k, "active_border_color") == 0 ||
	    strcmp(k, "active_color") == 0) {
		return copy_checked(settings->color_focus, sizeof(settings->color_focus), value);
	}
	if (strcmp(k, "color_normal") == 0 || strcmp(k, "inactive_border_color") == 0 ||
	    strcmp(k, "inactive_color") == 0) {
		return copy_checked(settings->color_normal, sizeof(settings->color_normal), value);
	}
	if (strcmp(k, "kb_layout") == 0) {
		return copy_checked(settings->kb_layout, sizeof(settings->kb_layout), value);
	}
	if (strcmp(k, "kb_variant") == 0) {
		return copy_checked(settings->kb_variant, sizeof(settings->kb_variant), value);
	}
	if (strcmp(k, "kb_options") == 0) {
		return copy_checked(settings->kb_options, sizeof(settings->kb_options), value);
	}
	if (strcmp(k, "kb_model") == 0) {
		return copy_checked(settings->kb_model, sizeof(settings->kb_model), value);
	}
	if (strcmp(k, "kb_rules") == 0) {
		return copy_checked(settings->kb_rules, sizeof(settings->kb_rules), value);
	}
	if (strcmp(k, "kb_repeat_rate") == 0) {
		return parse_int(value, 0, 1000, &settings->kb_repeat_rate);
	}
	if (strcmp(k, "kb_repeat_delay") == 0) {
		return parse_int(value, 0, 60000, &settings->kb_repeat_delay);
	}
	if (strcmp(k, "numlock_by_default") == 0) {
		return parse_bool(value, &settings->numlock_by_default);
	}
	if (strcmp(k, "natural_scroll") == 0) {
		return parse_bool_tri(value, &settings->input_natural_scroll);
	}
	if (strcmp(k, "left_handed") == 0) {
		return parse_bool_tri(value, &settings->input_left_handed);
	}
	if (strcmp(k, "tap_to_click") == 0) {
		return parse_bool_tri(value, &settings->input_tap_to_click);
	}
	if (strcmp(k, "tap_drag") == 0) {
		return parse_bool_tri(value, &settings->input_tap_drag);
	}
	if (strcmp(k, "tap_drag_lock") == 0) {
		return parse_bool_tri(value, &settings->input_tap_drag_lock);
	}
	if (strcmp(k, "dwt") == 0 || strcmp(k, "disable_while_typing") == 0) {
		return parse_bool_tri(value, &settings->input_dwt);
	}
	if (strcmp(k, "middle_emulation") == 0) {
		return parse_bool_tri(value, &settings->input_middle_emulation);
	}
	if (strcmp(k, "click_method") == 0) {
		return parse_click_method(value, &settings->input_click_method);
	}
	if (strcmp(k, "scroll_method") == 0) {
		return parse_scroll_method(value, &settings->input_scroll_method);
	}
	if (strcmp(k, "scroll_button") == 0) {
		return parse_int(value, 0, 1000, &settings->input_scroll_button);
	}
	if (strcmp(k, "tap_button_map") == 0) {
		return parse_tap_button_map(value, &settings->input_tap_button_map);
	}
	if (strcmp(k, "clickfinger_button_map") == 0) {
		return parse_tap_button_map(value, &settings->input_clickfinger_button_map);
	}
	if (strcmp(k, "allow_vt_switch") == 0 || strcmp(k, "vt_switch") == 0) {
		return parse_bool(value, &settings->allow_vt_switch);
	}
	if (strcmp(k, "server_decoration") == 0) {
		return parse_bool(value, &settings->server_decoration);
	}
	if (strcmp(k, "output_mode") == 0 || strcmp(k, "multi_output_mode") == 0) {
		if (strcasecmp(value, "extend") == 0) {
			copy_string(settings->output_mode, sizeof(settings->output_mode), "extend");
		} else if (strcasecmp(value, "last") == 0) {
			copy_string(settings->output_mode, sizeof(settings->output_mode), "last");
		} else {
			return false;
		}
		return true;
	}
	if (strcmp(k, "log_level") == 0) {
		if (strcasecmp(value, "error") == 0) {
			copy_string(settings->log_level, sizeof(settings->log_level), "error");
		} else if (strcasecmp(value, "warn") == 0 || strcasecmp(value, "warning") == 0) {
			copy_string(settings->log_level, sizeof(settings->log_level), "warn");
		} else if (strcasecmp(value, "info") == 0) {
			copy_string(settings->log_level, sizeof(settings->log_level), "info");
		} else if (strcasecmp(value, "debug") == 0) {
			copy_string(settings->log_level, sizeof(settings->log_level), "debug");
		} else {
			return false;
		}
		return true;
	}
	if (strcmp(k, "debug") == 0) {
		bool b;
		if (!parse_bool(value, &b)) return false;
		copy_string(settings->log_level, sizeof(settings->log_level), b ? "debug" : "info");
		return true;
	}
	if (strcmp(k, "restore_session") == 0 || strcmp(k, "session_restore") == 0) {
		return parse_bool(value, &settings->restore_session);
	}
	if (strcmp(k, "cursor_theme") == 0) {
		return copy_checked(settings->cursor_theme, sizeof(settings->cursor_theme), value);
	}
	if (strcmp(k, "cursor_size") == 0) {
		return parse_int(value, 1, 512, &settings->cursor_size);
	}
	if (strcmp(k, "cursor_name") == 0) {
		return copy_checked(settings->cursor_name, sizeof(settings->cursor_name), value);
	}
	if (strcmp(k, "float_apps") == 0) {
		return copy_checked(settings->float_apps, sizeof(settings->float_apps), value);
	}
	if (strcmp(k, "float_transient") == 0 || strcmp(k, "float_dialogs") == 0) {
		return parse_bool(value, &settings->float_transient);
	}
	if (strcmp(k, "divider_drag") == 0) {
		return parse_bool(value, &settings->divider_drag);
	}
	if (strcmp(k, "super_tap_launcher") == 0) {
		return parse_bool(value, &settings->super_tap_launcher);
	}
	if (strcmp(k, "wheel_workspace") == 0 || strcmp(k, "workspace_wheel") == 0) {
		return parse_bool(value, &settings->wheel_workspace);
	}
	if (strcmp(k, "xwayland") == 0) {
		return parse_bool(value, &settings->xwayland);
	}
	if (strcmp(k, "autostart_path") == 0 || strcmp(k, "autostart") == 0) {
		if (value[0] == '\0' || strcasecmp(value, "off") == 0 || strcasecmp(value, "none") == 0 ||
		    strcmp(value, "0") == 0 || strcasecmp(value, "false") == 0) {
			settings->autostart_path[0] = '\0';
			return true;
		}
		return copy_checked(settings->autostart_path, sizeof(settings->autostart_path), value);
	}

	if (strcmp(k, "terminal") == 0) {
		copy_string(settings->terminal, sizeof(settings->terminal), value);
		return true;
	}
	if (strcmp(k, "terminal_alt") == 0) {
		copy_string(settings->terminal_alt, sizeof(settings->terminal_alt), value);
		return true;
	}
	if (strcmp(k, "lock") == 0 || strcmp(k, "lock_command") == 0) {
		copy_string(settings->lock_command, sizeof(settings->lock_command), value);
		return true;
	}
	if (strcmp(k, "volume_up") == 0) {
		copy_string(settings->volume_up, sizeof(settings->volume_up), value);
		return true;
	}
	if (strcmp(k, "volume_down") == 0) {
		copy_string(settings->volume_down, sizeof(settings->volume_down), value);
		return true;
	}
	if (strcmp(k, "volume_mute") == 0) {
		copy_string(settings->volume_mute, sizeof(settings->volume_mute), value);
		return true;
	}
	if (strcmp(k, "shell") == 0 || strcmp(k, "shell_command") == 0) {
		copy_string(settings->shell_command, sizeof(settings->shell_command), value);
		return true;
	}
	return false;
}

bool
settings_set_value(struct ox_settings *settings, const char *key, const char *value)
{
	if (settings == NULL || key == NULL || value == NULL) {
		return false;
	}
	return settings_apply_key(settings, "", key, value);
}

static bool
get_bool_value(bool value, char *buf, size_t len)
{
	snprintf(buf, len, "%s", value ? "true" : "false");
	return true;
}

static bool
get_tri_value(int value, char *buf, size_t len)
{
	snprintf(buf, len, "%s", value < 0 ? "unset" : (value != 0 ? "true" : "false"));
	return true;
}

bool
settings_get_value(const struct ox_settings *settings, const char *raw_key, char *buf, size_t len)
{
	char keybuf[256];
	snprintf(keybuf, sizeof(keybuf), "%s", raw_key != NULL ? raw_key : "");
	normalize_key(keybuf);
	const char *k = keybuf;

	if (strcmp(k, "workspaces") == 0 || strcmp(k, "workspace_count") == 0) {
		snprintf(buf, len, "%d", settings->workspaces);
	} else if (strcmp(k, "gap") == 0) {
		snprintf(buf, len, "%d", settings->gaps_in);
	} else if (strcmp(k, "gaps_in") == 0) {
		snprintf(buf, len, "%d", settings->gaps_in);
	} else if (strcmp(k, "gaps_out") == 0) {
		snprintf(buf, len, "%d", settings->gaps_out);
	} else if (strcmp(k, "border") == 0 || strcmp(k, "border_size") == 0) {
		snprintf(buf, len, "%d", settings->border_size);
	} else if (strcmp(k, "border_enabled") == 0) {
		return get_bool_value(settings->border_enabled, buf, len);
	} else if (strcmp(k, "master_ratio") == 0) {
		snprintf(buf, len, "%g", settings->master_ratio);
	} else if (strcmp(k, "master_side") == 0 || strcmp(k, "master_position") == 0) {
		snprintf(buf, len, "%s", settings->master_side);
	} else if (strcmp(k, "layout") == 0) {
		snprintf(buf, len, "%s", settings->layout);
	} else if (strcmp(k, "smart_gaps") == 0) {
		return get_bool_value(settings->smart_gaps, buf, len);
	} else if (strcmp(k, "new_window_position") == 0) {
		snprintf(buf, len, "%s", settings->new_window_position);
	} else if (strcmp(k, "master_min_width") == 0) {
		snprintf(buf, len, "%d", settings->master_min_width);
	} else if (strcmp(k, "float_ratio") == 0) {
		snprintf(buf, len, "%g", settings->float_ratio);
	} else if (strcmp(k, "float_max_ratio") == 0) {
		snprintf(buf, len, "%g", settings->float_max_ratio);
	} else if (strcmp(k, "float_min_width") == 0) {
		snprintf(buf, len, "%d", settings->float_min_width);
	} else if (strcmp(k, "float_min_height") == 0) {
		snprintf(buf, len, "%d", settings->float_min_height);
	} else if (strcmp(k, "divider_hit_width") == 0) {
		snprintf(buf, len, "%d", settings->divider_hit_width);
	} else if (strcmp(k, "anim_ms") == 0 || strcmp(k, "workspace_ms") == 0) {
		snprintf(buf, len, "%d", settings->anim_ms);
	} else if (strcmp(k, "animations_enabled") == 0 || strcmp(k, "animation_enabled") == 0) {
		return get_bool_value(settings->animations_enabled, buf, len);
	} else if (strcmp(k, "workspace_easing") == 0 || strcmp(k, "easing") == 0) {
		snprintf(buf, len, "%s", easing_name(settings->workspace_easing));
	} else if (strcmp(k, "accel_speed") == 0 || strcmp(k, "sensitivity") == 0) {
		snprintf(buf, len, "%g", settings->accel_speed);
	} else if (strcmp(k, "accel_profile") == 0 || strcmp(k, "profile") == 0) {
		snprintf(buf, len, "%s", settings->accel_profile[0] != '\0' ? settings->accel_profile : "default");
	} else if (strcmp(k, "follow_mouse") == 0) {
		snprintf(buf, len, "%d", settings->follow_mouse);
	} else if (strcmp(k, "color_focus") == 0 || strcmp(k, "active_border_color") == 0) {
		snprintf(buf, len, "%s", settings->color_focus);
	} else if (strcmp(k, "color_normal") == 0 || strcmp(k, "inactive_border_color") == 0) {
		snprintf(buf, len, "%s", settings->color_normal);
	} else if (strcmp(k, "kb_layout") == 0) {
		snprintf(buf, len, "%s", settings->kb_layout);
	} else if (strcmp(k, "kb_variant") == 0) {
		snprintf(buf, len, "%s", settings->kb_variant);
	} else if (strcmp(k, "kb_options") == 0) {
		snprintf(buf, len, "%s", settings->kb_options);
	} else if (strcmp(k, "kb_model") == 0) {
		snprintf(buf, len, "%s", settings->kb_model);
	} else if (strcmp(k, "kb_rules") == 0) {
		snprintf(buf, len, "%s", settings->kb_rules);
	} else if (strcmp(k, "kb_repeat_rate") == 0) {
		snprintf(buf, len, "%d", settings->kb_repeat_rate);
	} else if (strcmp(k, "kb_repeat_delay") == 0) {
		snprintf(buf, len, "%d", settings->kb_repeat_delay);
	} else if (strcmp(k, "numlock_by_default") == 0) {
		return get_bool_value(settings->numlock_by_default, buf, len);
	} else if (strcmp(k, "natural_scroll") == 0) {
		return get_tri_value(settings->input_natural_scroll, buf, len);
	} else if (strcmp(k, "left_handed") == 0) {
		return get_tri_value(settings->input_left_handed, buf, len);
	} else if (strcmp(k, "tap_to_click") == 0) {
		return get_tri_value(settings->input_tap_to_click, buf, len);
	} else if (strcmp(k, "tap_drag") == 0) {
		return get_tri_value(settings->input_tap_drag, buf, len);
	} else if (strcmp(k, "tap_drag_lock") == 0) {
		return get_tri_value(settings->input_tap_drag_lock, buf, len);
	} else if (strcmp(k, "dwt") == 0 || strcmp(k, "disable_while_typing") == 0) {
		return get_tri_value(settings->input_dwt, buf, len);
	} else if (strcmp(k, "middle_emulation") == 0) {
		return get_tri_value(settings->input_middle_emulation, buf, len);
	} else if (strcmp(k, "click_method") == 0) {
		const char *name = "unset";
		if (settings->input_click_method == LIBINPUT_CONFIG_CLICK_METHOD_NONE) name = "none";
		else if (settings->input_click_method == LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS) name = "button_areas";
		else if (settings->input_click_method == LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER) name = "clickfinger";
		snprintf(buf, len, "%s", name);
	} else if (strcmp(k, "scroll_method") == 0) {
		const char *name = "unset";
		if (settings->input_scroll_method == LIBINPUT_CONFIG_SCROLL_NO_SCROLL) name = "none";
		else if (settings->input_scroll_method == LIBINPUT_CONFIG_SCROLL_2FG) name = "two_finger";
		else if (settings->input_scroll_method == LIBINPUT_CONFIG_SCROLL_EDGE) name = "edge";
		else if (settings->input_scroll_method == LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN) name = "on_button_down";
		else if (settings->input_scroll_method == LIBINPUT_CONFIG_SCROLL_CIRCULAR) name = "circular";
		snprintf(buf, len, "%s", name);
	} else if (strcmp(k, "scroll_button") == 0) {
		snprintf(buf, len, "%d", settings->input_scroll_button);
	} else if (strcmp(k, "tap_button_map") == 0) {
		const char *name = "unset";
		if (settings->input_tap_button_map == LIBINPUT_CONFIG_TAP_MAP_LRM) name = "lrm";
		else if (settings->input_tap_button_map == LIBINPUT_CONFIG_TAP_MAP_LMR) name = "lmr";
		snprintf(buf, len, "%s", name);
	} else if (strcmp(k, "clickfinger_button_map") == 0) {
		const char *name = "unset";
		if (settings->input_clickfinger_button_map == LIBINPUT_CONFIG_TAP_MAP_LRM) name = "lrm";
		else if (settings->input_clickfinger_button_map == LIBINPUT_CONFIG_TAP_MAP_LMR) name = "lmr";
		snprintf(buf, len, "%s", name);
	} else if (strcmp(k, "allow_vt_switch") == 0 || strcmp(k, "vt_switch") == 0) {
		return get_bool_value(settings->allow_vt_switch, buf, len);
	} else if (strcmp(k, "server_decoration") == 0) {
		return get_bool_value(settings->server_decoration, buf, len);
	} else if (strcmp(k, "output_mode") == 0) {
		snprintf(buf, len, "%s", settings->output_mode);
	} else if (strcmp(k, "log_level") == 0) {
		snprintf(buf, len, "%s", settings->log_level);
	} else if (strcmp(k, "restore_session") == 0) {
		return get_bool_value(settings->restore_session, buf, len);
	} else if (strcmp(k, "cursor_theme") == 0) {
		snprintf(buf, len, "%s", settings->cursor_theme);
	} else if (strcmp(k, "cursor_size") == 0) {
		snprintf(buf, len, "%d", settings->cursor_size);
	} else if (strcmp(k, "cursor_name") == 0) {
		snprintf(buf, len, "%s", settings->cursor_name);
	} else if (strcmp(k, "float_apps") == 0) {
		snprintf(buf, len, "%s", settings->float_apps);
	} else if (strcmp(k, "float_transient") == 0 || strcmp(k, "float_dialogs") == 0) {
		return get_bool_value(settings->float_transient, buf, len);
	} else if (strcmp(k, "divider_drag") == 0) {
		return get_bool_value(settings->divider_drag, buf, len);
	} else if (strcmp(k, "super_tap_launcher") == 0) {
		return get_bool_value(settings->super_tap_launcher, buf, len);
	} else if (strcmp(k, "wheel_workspace") == 0) {
		return get_bool_value(settings->wheel_workspace, buf, len);
	} else if (strcmp(k, "xwayland") == 0) {
		return get_bool_value(settings->xwayland, buf, len);
	} else if (strcmp(k, "terminal") == 0) {
		snprintf(buf, len, "%s", settings->terminal);
	} else if (strcmp(k, "terminal_alt") == 0) {
		snprintf(buf, len, "%s", settings->terminal_alt);
	} else if (strcmp(k, "lock") == 0 || strcmp(k, "lock_command") == 0) {
		snprintf(buf, len, "%s", settings->lock_command);
	} else if (strcmp(k, "volume_up") == 0) {
		snprintf(buf, len, "%s", settings->volume_up);
	} else if (strcmp(k, "volume_down") == 0) {
		snprintf(buf, len, "%s", settings->volume_down);
	} else if (strcmp(k, "volume_mute") == 0) {
		snprintf(buf, len, "%s", settings->volume_mute);
	} else if (strcmp(k, "shell") == 0 || strcmp(k, "shell_command") == 0) {
		snprintf(buf, len, "%s", settings->shell_command);
	} else {
		return false;
	}
	return true;
}

/* ── Config file parser ─────────────────────────────────────────────── */

struct ox_var {
	char *name;
	char *value;
};

struct settings_parser {
	struct ox_var *vars;
	int vars_len;
	int vars_cap;
};

static bool
parser_set_var(struct settings_parser *parser, const char *name, const char *value)
{
	for (int i = 0; i < parser->vars_len; i++) {
		if (strcmp(parser->vars[i].name, name) == 0) {
			char *copy = strdup(value != NULL ? value : "");
			if (copy == NULL) {
				return false;
			}
			free(parser->vars[i].value);
			parser->vars[i].value = copy;
			return true;
		}
	}
	if (parser->vars_len >= parser->vars_cap) {
		int cap = parser->vars_cap > 0 ? parser->vars_cap * 2 : 16;
		struct ox_var *grown = realloc(parser->vars, (size_t) cap * sizeof(*grown));
		if (grown == NULL) {
			return false;
		}
		parser->vars = grown;
		parser->vars_cap = cap;
	}
	char *name_copy = strdup(name);
	char *value_copy = strdup(value != NULL ? value : "");
	if (name_copy == NULL || value_copy == NULL) {
		free(name_copy);
		free(value_copy);
		return false;
	}
	parser->vars[parser->vars_len].name = name_copy;
	parser->vars[parser->vars_len].value = value_copy;
	parser->vars_len++;
	return true;
}

static void
parser_free_vars(struct settings_parser *parser)
{
	for (int i = 0; i < parser->vars_len; i++) {
		free(parser->vars[i].name);
		free(parser->vars[i].value);
	}
	free(parser->vars);
	parser->vars = NULL;
	parser->vars_len = 0;
	parser->vars_cap = 0;
}

static bool
buf_append(char **data, size_t *len, size_t *cap, const char *s, size_t n)
{
	if (*len + n + 1 > *cap) {
		size_t new_cap = *cap > 0 ? *cap : 256;
		while (new_cap < *len + n + 1) {
			new_cap *= 2;
		}
		char *grown = realloc(*data, new_cap);
		if (grown == NULL) {
			return false;
		}
		*data = grown;
		*cap = new_cap;
	}
	memcpy(*data + *len, s, n);
	*len += n;
	(*data)[*len] = '\0';
	return true;
}

/* Expand $name references defined earlier in the file(s).  Unknown
 * variables ($HOME in spawn commands, ...) are left untouched. */
static char *
parser_expand(struct settings_parser *parser, const char *text)
{
	char *out = NULL;
	size_t len = 0, cap = 0;

	for (size_t i = 0; text[i] != '\0'; i++) {
		if (text[i] == '$' && (isalpha((unsigned char) text[i + 1]) || text[i + 1] == '_')) {
			size_t end = i + 1;
			while (isalnum((unsigned char) text[end]) || text[end] == '_') {
				end++;
			}
			size_t name_len = end - (i + 1);
			const char *value = NULL;
			for (int v = 0; v < parser->vars_len; v++) {
				if (strlen(parser->vars[v].name) == name_len &&
				    strncmp(parser->vars[v].name, text + i + 1, name_len) == 0) {
					value = parser->vars[v].value;
					break;
				}
			}
			if (value != NULL) {
				if (!buf_append(&out, &len, &cap, value, strlen(value))) {
					free(out);
					return NULL;
				}
				i = end - 1;
				continue;
			}
		}
		if (!buf_append(&out, &len, &cap, text + i, 1)) {
			free(out);
			return NULL;
		}
	}
	if (out == NULL) {
		out = strdup("");
	}
	return out;
}

static bool
section_recognized(const char *section)
{
	static const char *const sections[] = {
		"general", "decoration", "animations", "animation", "input", "misc",
		"keys", "bind", "binds", "env", "monitor", "windowrule", "windowrules",
	};
	for (size_t i = 0; i < ARRAY_LEN(sections); i++) {
		if (strcmp(section, sections[i]) == 0) {
			return true;
		}
	}
	return false;
}

static void
lower_copy(char *dst, size_t len, const char *src)
{
	snprintf(dst, len, "%s", src != NULL ? src : "");
	for (char *p = dst; *p != '\0'; p++) {
		*p = (char) tolower((unsigned char) *p);
	}
}

/* Hyprland-style trailing comment: "value # comment" (a '#' at the very
 * start of a value, e.g. a colour, is kept). */
static void
strip_trailing_comment(char *line)
{
	for (size_t i = 1; line[i] != '\0'; i++) {
		if (line[i] == '#' && (line[i - 1] == ' ' || line[i - 1] == '\t')) {
			line[i - 1] = '\0';
			return;
		}
	}
}

static bool
starts_with_ci(const char *text, const char *prefix)
{
	while (*prefix != '\0') {
		if (*text == '\0' || tolower((unsigned char) *text) != tolower((unsigned char) *prefix)) {
			return false;
		}
		text++;
		prefix++;
	}
	return true;
}

/* Hyprland bind line -> internal "chord = action" binding line. */
static bool
convert_hypr_bind(const char *line, char *out, size_t out_len)
{
	char buf[OX_COMMAND_MAX];
	snprintf(buf, sizeof(buf), "%s", line);
	char *spec = buf;

	if (starts_with_ci(spec, "bind")) {
		char after = spec[4];
		if (after != '\0' && after != '=' && after != ' ' && after != '\t') {
			return false; /* bindm/binde/bindr/... are not keyboard binds */
		}
		spec += 4;
		while (*spec == ' ' || *spec == '\t') spec++;
		if (*spec == '=') spec++;
	}

	char *c1 = strchr(spec, ',');
	if (c1 == NULL) return false;
	*c1 = '\0';
	char *key = c1 + 1;
	char *c2 = strchr(key, ',');
	if (c2 == NULL) return false;
	*c2 = '\0';
	char *dispatcher = c2 + 1;
	char *args = "";
	char *c3 = strchr(dispatcher, ',');
	if (c3 != NULL) {
		*c3 = '\0';
		args = c3 + 1;
	}
	char *mods = trim(spec);
	key = trim(key);
	dispatcher = trim(dispatcher);
	args = trim(args);
	if (*key == '\0' || *dispatcher == '\0') return false;
	if (starts_with_ci(key, "mouse:")) return false;

	char chord[512];
	chord[0] = '\0';
	char mods_copy[256];
	snprintf(mods_copy, sizeof(mods_copy), "%s", mods);
	char *save = NULL;
	for (char *tok = strtok_r(mods_copy, " +\t", &save); tok != NULL; tok = strtok_r(NULL, " +\t", &save)) {
		const char *mod = NULL;
		if (strcasecmp(tok, "super") == 0 || strcasecmp(tok, "logo") == 0 || strcasecmp(tok, "win") == 0 ||
		    strcasecmp(tok, "meta") == 0 || strcasecmp(tok, "mod4") == 0) {
			mod = "super";
		} else if (strcasecmp(tok, "alt") == 0 || strcasecmp(tok, "mod1") == 0) {
			mod = "alt";
		} else if (strcasecmp(tok, "ctrl") == 0 || strcasecmp(tok, "control") == 0) {
			mod = "ctrl";
		} else if (strcasecmp(tok, "shift") == 0) {
			mod = "shift";
		} else if (strcasecmp(tok, "none") == 0) {
			continue;
		} else {
			return false;
		}
		if (chord[0] != '\0') {
			strncat(chord, "+", sizeof(chord) - strlen(chord) - 1);
		}
		strncat(chord, mod, sizeof(chord) - strlen(chord) - 1);
	}
	if (chord[0] != '\0') {
		strncat(chord, "+", sizeof(chord) - strlen(chord) - 1);
	}
	strncat(chord, key, sizeof(chord) - strlen(chord) - 1);

	char action[OX_COMMAND_MAX];
	int action_len;
	if (strcasecmp(dispatcher, "exec") == 0) {
		if (*args == '\0') return false;
		action_len = snprintf(action, sizeof(action), "spawn %s", args);
	} else if (strcasecmp(dispatcher, "exit") == 0) {
		action_len = snprintf(action, sizeof(action), "quit");
	} else if (strcasecmp(dispatcher, "killactive") == 0) {
		action_len = snprintf(action, sizeof(action), "close");
	} else if (strcasecmp(dispatcher, "workspace") == 0) {
		if (*args == '\0') return false;
		action_len = snprintf(action, sizeof(action), "workspace %s", args);
	} else if (strcasecmp(dispatcher, "movetoworkspace") == 0) {
		if (*args == '\0') return false;
		action_len = snprintf(action, sizeof(action), "move-workspace %s", args);
	} else if (strcasecmp(dispatcher, "togglefloating") == 0) {
		action_len = snprintf(action, sizeof(action), "float");
	} else if (strcasecmp(dispatcher, "fullscreen") == 0) {
		action_len = snprintf(action, sizeof(action), "fullscreen");
	} else if (strcasecmp(dispatcher, "maximize") == 0) {
		action_len = snprintf(action, sizeof(action), "maximize");
	} else if (strcasecmp(dispatcher, "cyclenext") == 0) {
		action_len = snprintf(action, sizeof(action), "%s", ci_contains(args, "prev") ? "cycle-prev" : "cycle-next");
	} else if (strcasecmp(dispatcher, "cycleprev") == 0) {
		action_len = snprintf(action, sizeof(action), "cycle-prev");
	} else if (strcasecmp(dispatcher, "swapnext") == 0) {
		action_len = snprintf(action, sizeof(action), "%s", ci_contains(args, "prev") ? "swap-prev" : "swap-next");
	} else if (strcasecmp(dispatcher, "swapprev") == 0) {
		action_len = snprintf(action, sizeof(action), "swap-prev");
	} else if (strcasecmp(dispatcher, "swapwindow") == 0) {
		bool prev = ci_contains(args, "l") || ci_contains(args, "u") || ci_contains(args, "left") ||
			    ci_contains(args, "up");
		action_len = snprintf(action, sizeof(action), "%s", prev ? "swap-prev" : "swap-next");
	} else if (strcasecmp(dispatcher, "movefocus") == 0) {
		bool prev = ci_contains(args, "l") || ci_contains(args, "u") || ci_contains(args, "left") ||
			    ci_contains(args, "up");
		action_len = snprintf(action, sizeof(action), "%s", prev ? "cycle-prev" : "cycle-next");
	} else if (strcasecmp(dispatcher, "forcerendererreload") == 0) {
		action_len = snprintf(action, sizeof(action), "reload-config");
	} else {
		return false;
	}
	if (action_len < 0 || (size_t) action_len >= sizeof(action)) {
		return false;
	}
	int written = snprintf(out, out_len, "%s = %s", chord, action);
	return written >= 0 && (size_t) written < out_len;
}

static void
resolve_source_path(const char *current_path, const char *value, char *out, size_t out_len)
{
	if (value[0] == '~' && value[1] == '/') {
		const char *home = getenv("HOME");
		snprintf(out, out_len, "%s/%s", home != NULL ? home : "", value + 2);
		return;
	}
	if (value[0] == '/') {
		snprintf(out, out_len, "%s", value);
		return;
	}
	const char *slash = strrchr(current_path, '/');
	if (slash != NULL) {
		snprintf(out, out_len, "%.*s/%s", (int) (slash - current_path), current_path, value);
	} else {
		snprintf(out, out_len, "%s", value);
	}
}

static void
settings_load_file_path(struct ox_settings *settings, const char *path, struct settings_parser *parser, int depth)
{
	if (depth > 8) {
		fprintf(stderr, "oxide: %s: source nesting too deep\n", path);
		return;
	}
	FILE *file = fopen(path, "r");
	if (file == NULL) {
		if (depth > 0) {
			fprintf(stderr, "oxide: %s: cannot open sourced config\n", path);
		}
		return;
	}

	char section[32] = "";
	char raw[2048];
	int lineno = 0;
	while (fgets(raw, sizeof(raw), file) != NULL) {
		lineno++;
		char *text = trim(raw);
		if (*text == '\0' || *text == '#') {
			continue;
		}

		/* $name = value */
		if (text[0] == '$') {
			char *equals = strchr(text, '=');
			if (equals != NULL) {
				char name[128];
				size_t name_len = (size_t) (equals - (text + 1));
				if (name_len >= sizeof(name)) {
					continue;
				}
				memcpy(name, text + 1, name_len);
				name[name_len] = '\0';
				char *name_trimmed = trim(name);
				if (*name_trimmed != '\0') {
					char *var_value = trim(equals + 1);
					strip_trailing_comment(var_value);
					char *expanded = parser_expand(parser, trim(var_value));
					if (expanded != NULL) {
						parser_set_var(parser, name_trimmed, expanded);
						free(expanded);
					}
				}
				continue;
			}
		}

		char *line = parser_expand(parser, text);
		if (line == NULL) {
			continue;
		}
		char *trimmed_line = trim(line);

		if (*trimmed_line == '[') {
			char *close = strchr(trimmed_line, ']');
			if (close != NULL) {
				char name[64];
				size_t name_len = (size_t) (close - (trimmed_line + 1));
				if (name_len >= sizeof(name)) {
					name_len = sizeof(name) - 1;
				}
				memcpy(name, trimmed_line + 1, name_len);
				name[name_len] = '\0';
				lower_copy(section, sizeof(section), trim(name));
				if (!section_recognized(section)) {
					fprintf(stderr, "oxide: %s:%d: unknown section '[%s]'\n", path, lineno, section);
				}
			}
			free(line);
			continue;
		}

		bool in_keys = strcmp(section, "keys") == 0 || strcmp(section, "bind") == 0 ||
			       strcmp(section, "binds") == 0;
		if (in_keys) {
			/* `bind = MODS, KEY, dispatcher, args`, a bare Hypr spec, or
			 * the original `chord = action` line. */
			bool bind_keyword = starts_with_ci(trimmed_line, "bind") &&
					    (trimmed_line[4] == '\0' || trimmed_line[4] == '=' ||
					     trimmed_line[4] == ' ' || trimmed_line[4] == '\t' ||
					     isalpha((unsigned char) trimmed_line[4]));
			bool hypr_spec = strchr(trimmed_line, '=') == NULL && strchr(trimmed_line, ',') != NULL;
			char converted[OX_COMMAND_MAX];
			if (bind_keyword || hypr_spec) {
				if (convert_hypr_bind(trimmed_line, converted, sizeof(converted)) &&
				    strlist_add(&settings->key_bindings, &settings->key_bindings_len,
						&settings->key_bindings_cap, converted)) {
					/* converted */
				} else {
					fprintf(stderr, "oxide: %s:%d: invalid binding '%s'\n", path, lineno, trimmed_line);
				}
			} else if (strchr(trimmed_line, '=') != NULL) {
				strlist_add(&settings->key_bindings, &settings->key_bindings_len,
					    &settings->key_bindings_cap, trimmed_line);
			} else {
				fprintf(stderr, "oxide: %s:%d: expected 'chord = action'\n", path, lineno);
			}
			free(line);
			continue;
		}

		if (strcmp(section, "windowrule") == 0 || strcmp(section, "windowrules") == 0) {
			const char *rule = trimmed_line;
			if (starts_with_ci(rule, "windowrule")) {
				char *equals = strchr(rule, '=');
				if (equals != NULL) {
					rule = trim(equals + 1);
				}
			}
			strlist_add(&settings->window_rules, &settings->window_rules_len,
				    &settings->window_rules_cap, rule);
			free(line);
			continue;
		}

		if (strcmp(section, "monitor") == 0 && strchr(trimmed_line, '=') == NULL) {
			strip_trailing_comment(trimmed_line);
			strlist_add(&settings->monitor_rules, &settings->monitor_rules_len,
				    &settings->monitor_rules_cap, trim(trimmed_line));
			free(line);
			continue;
		}

		char *equals = strchr(trimmed_line, '=');
		if (equals == NULL) {
			fprintf(stderr, "oxide: %s:%d: expected 'key = value'\n", path, lineno);
			free(line);
			continue;
		}
		*equals = '\0';
		char *key_raw = trim(trimmed_line);
		char *value = trim(equals + 1);
		/* Value-local trailing comment ("gaps_in = 10 # tighter");
		 * a leading '#' (colours) is preserved by the helper. */
		strip_trailing_comment(value);
		value = trim(value);

		char key_norm[256];
		snprintf(key_norm, sizeof(key_norm), "%s", key_raw);
		normalize_key(key_norm);

		if (strcmp(key_norm, "source") == 0) {
			char resolved[OX_PATH_MAX];
			resolve_source_path(path, value, resolved, sizeof(resolved));
			settings_load_file_path(settings, resolved, parser, depth + 1);
			free(line);
			continue;
		}
		if (strcmp(key_norm, "monitor") == 0) {
			strlist_add(&settings->monitor_rules, &settings->monitor_rules_len,
				    &settings->monitor_rules_cap, value);
			free(line);
			continue;
		}
		if (strcmp(section, "monitor") == 0) {
			char spec[OX_COMMAND_MAX];
			snprintf(spec, sizeof(spec), "%s, %s", key_raw, value);
			strlist_add(&settings->monitor_rules, &settings->monitor_rules_len,
				    &settings->monitor_rules_cap, spec);
			free(line);
			continue;
		}
		if (strcmp(section, "env") == 0) {
			settings_add_env(settings, key_raw, value);
			free(line);
			continue;
		}
		if (strcmp(key_norm, "env") == 0) {
			char name[256] = "";
			char parsed_value[OX_COMMAND_MAX] = "";
			char *comma = strchr(value, ',');
			if (comma != NULL) {
				snprintf(name, sizeof(name), "%.*s", (int) (comma - value), value);
				snprintf(parsed_value, sizeof(parsed_value), "%s", trim(comma + 1));
				char *name_trimmed = trim(name);
				settings_add_env(settings, name_trimmed, parsed_value);
			} else {
				char *value_equals = strchr(value, '=');
				if (value_equals != NULL) {
					snprintf(name, sizeof(name), "%.*s", (int) (value_equals - value), value);
					snprintf(parsed_value, sizeof(parsed_value), "%s", trim(value_equals + 1));
					char *name_trimmed = trim(name);
					settings_add_env(settings, name_trimmed, parsed_value);
				} else {
					fprintf(stderr, "oxide: %s:%d: expected 'env = NAME, value'\n", path, lineno);
				}
			}
			free(line);
			continue;
		}
		if (strcmp(key_norm, "exec_once") == 0 || strcmp(key_norm, "exec") == 0) {
			strlist_add(&settings->exec_once, &settings->exec_once_len, &settings->exec_once_cap, value);
			free(line);
			continue;
		}
		if (strcmp(key_norm, "windowrule") == 0 || strcmp(key_norm, "windowrulev2") == 0) {
			strlist_add(&settings->window_rules, &settings->window_rules_len,
				    &settings->window_rules_cap, value);
			free(line);
			continue;
		}

		if (!settings_apply_key(settings, section, key_norm, value)) {
			fprintf(stderr, "oxide: %s:%d: unknown setting '%s'\n", path, lineno, key_raw);
		}
		free(line);
	}
	fclose(file);
}

static void
settings_load_file(struct ox_settings *settings)
{
	struct settings_parser parser = {0};
	settings_load_file_path(settings, settings->config_path, &parser, 0);
	parser_free_vars(&parser);
}

static void
settings_load_env(struct ox_settings *settings)
{
	static const struct {
		const char *name;
		const char *key;
	} env_keys[] = {
		{"OXIDE_WORKSPACES", "workspaces"},
		{"OXIDE_GAP", "gap"},
		{"OXIDE_GAPS_IN", "gaps_in"},
		{"OXIDE_GAPS_OUT", "gaps_out"},
		{"OXIDE_BORDER", "border"},
		{"OXIDE_BORDER_SIZE", "border_size"},
		{"OXIDE_BORDER_ENABLED", "border_enabled"},
		{"OXIDE_MASTER_RATIO", "master_ratio"},
		{"OXIDE_MASTER_SIDE", "master_side"},
		{"OXIDE_SMART_GAPS", "smart_gaps"},
		{"OXIDE_NEW_WINDOW_POSITION", "new_window_position"},
		{"OXIDE_MASTER_MIN_WIDTH", "master_min_width"},
		{"OXIDE_FLOAT_RATIO", "float_ratio"},
		{"OXIDE_FLOAT_MAX_RATIO", "float_max_ratio"},
		{"OXIDE_FLOAT_MIN_WIDTH", "float_min_width"},
		{"OXIDE_FLOAT_MIN_HEIGHT", "float_min_height"},
		{"OXIDE_DIVIDER_HIT_WIDTH", "divider_hit_width"},
		{"OXIDE_ANIM_MS", "anim_ms"},
		{"OXIDE_ANIMATIONS_ENABLED", "animations_enabled"},
		{"OXIDE_WORKSPACE_EASING", "workspace_easing"},
		{"OXIDE_ACCEL", "accel_speed"},
		{"OXIDE_ACCEL_PROFILE", "accel_profile"},
		{"OXIDE_FOLLOW_MOUSE", "follow_mouse"},
		{"OXIDE_TERMINAL", "terminal"},
		{"OXIDE_TERMINAL_ALT", "terminal_alt"},
		{"OXIDE_LOCK", "lock"},
		{"OXIDE_VOLUME_UP", "volume_up"},
		{"OXIDE_VOLUME_DOWN", "volume_down"},
		{"OXIDE_VOLUME_MUTE", "volume_mute"},
		{"OXIDE_SHELL", "shell"},
		{"OXIDE_COLOR_FOCUS", "color_focus"},
		{"OXIDE_COLOR_NORMAL", "color_normal"},
		{"OXIDE_XWAYLAND", "xwayland"},
		{"OXIDE_ALLOW_VT_SWITCH", "allow_vt_switch"},
		{"OXIDE_SERVER_DECORATION", "server_decoration"},
		{"OXIDE_OUTPUT_MODE", "output_mode"},
		{"OXIDE_LOG_LEVEL", "log_level"},
		{"OXIDE_RESTORE_SESSION", "restore_session"},
		{"OXIDE_CURSOR_THEME", "cursor_theme"},
		{"OXIDE_CURSOR_SIZE", "cursor_size"},
		{"OXIDE_CURSOR_NAME", "cursor_name"},
		{"OXIDE_FLOAT_APPS", "float_apps"},
		{"OXIDE_FLOAT_TRANSIENT", "float_transient"},
		{"OXIDE_DIVIDER_DRAG", "divider_drag"},
		{"OXIDE_SUPER_TAP_LAUNCHER", "super_tap_launcher"},
		{"OXIDE_WHEEL_WORKSPACE", "wheel_workspace"},
		{"OXIDE_KB_LAYOUT", "kb_layout"},
		{"OXIDE_KB_VARIANT", "kb_variant"},
		{"OXIDE_KB_OPTIONS", "kb_options"},
		{"OXIDE_KB_MODEL", "kb_model"},
		{"OXIDE_KB_RULES", "kb_rules"},
		{"OXIDE_KB_REPEAT_RATE", "kb_repeat_rate"},
		{"OXIDE_KB_REPEAT_DELAY", "kb_repeat_delay"},
		{"OXIDE_NUMLOCK_BY_DEFAULT", "numlock_by_default"},
		{"OXIDE_NATURAL_SCROLL", "natural_scroll"},
		{"OXIDE_LEFT_HANDED", "left_handed"},
		{"OXIDE_TAP_TO_CLICK", "tap_to_click"},
		{"OXIDE_TAP_DRAG", "tap_drag"},
		{"OXIDE_TAP_DRAG_LOCK", "tap_drag_lock"},
		{"OXIDE_DWT", "dwt"},
		{"OXIDE_MIDDLE_EMULATION", "middle_emulation"},
		{"OXIDE_CLICK_METHOD", "click_method"},
		{"OXIDE_SCROLL_METHOD", "scroll_method"},
		{"OXIDE_SCROLL_BUTTON", "scroll_button"},
		{"OXIDE_TAP_BUTTON_MAP", "tap_button_map"},
		{"OXIDE_CLICKFINGER_BUTTON_MAP", "clickfinger_button_map"},
	};
	for (size_t i = 0; i < ARRAY_LEN(env_keys); i++) {
		const char *value = getenv(env_keys[i].name);
		if (value != NULL && value[0] != '\0') {
			settings_apply_key(settings, "", env_keys[i].key, value);
		}
	}
}

void
settings_load(struct ox_settings *settings)
{
	/* OXIDE_CONFIG points at an alternative file, which keeps tests and
	 * nested sessions away from the user's real configuration. */
	const char *config = getenv("OXIDE_CONFIG");
	if (config != NULL && config[0] != '\0') {
		copy_string(settings->config_path, sizeof(settings->config_path), config);
	}
	settings_load_file(settings);
	settings_load_env(settings);
}

static void
free_string_list(char **list, int len)
{
	if (list == NULL) {
		return;
	}
	for (int i = 0; i < len; i++) {
		free(list[i]);
	}
	free(list);
}

void
settings_free(struct ox_settings *settings)
{
	free_string_list(settings->key_bindings, settings->key_bindings_len);
	free_string_list(settings->monitor_rules, settings->monitor_rules_len);
	free_string_list(settings->exec_once, settings->exec_once_len);
	free_string_list(settings->window_rules, settings->window_rules_len);
	for (int i = 0; i < settings->env_vars_len; i++) {
		free(settings->env_vars[i].name);
		free(settings->env_vars[i].value);
	}
	free(settings->env_vars);
	settings->key_bindings = NULL;
	settings->key_bindings_len = 0;
	settings->key_bindings_cap = 0;
	settings->monitor_rules = NULL;
	settings->monitor_rules_len = 0;
	settings->monitor_rules_cap = 0;
	settings->exec_once = NULL;
	settings->exec_once_len = 0;
	settings->exec_once_cap = 0;
	settings->window_rules = NULL;
	settings->window_rules_len = 0;
	settings->window_rules_cap = 0;
	settings->env_vars = NULL;
	settings->env_vars_len = 0;
	settings->env_vars_cap = 0;
}
