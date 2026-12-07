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
	settings->border = 2;
	settings->master_ratio = 0.6;
	settings->anim_ms = 170;
	copy_string(settings->color_focus, sizeof(settings->color_focus), "#88C0D0");
	copy_string(settings->color_normal, sizeof(settings->color_normal), "#4C566A");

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
settings_add_binding(struct ox_settings *settings, const char *line)
{
	if (settings->key_bindings_len >= settings->key_bindings_cap) {
		int cap = settings->key_bindings_cap > 0 ? settings->key_bindings_cap * 2 : 32;
		char **grown = realloc(settings->key_bindings, (size_t) cap * sizeof(*settings->key_bindings));
		if (grown == NULL) {
			return false;
		}
		settings->key_bindings = grown;
		settings->key_bindings_cap = cap;
	}
	char *copy = strdup(line);
	if (copy == NULL) {
		return false;
	}
	settings->key_bindings[settings->key_bindings_len++] = copy;
	return true;
}

static void
settings_set_string(struct ox_settings *settings, const char *key, const char *value)
{
	if (strcmp(key, "terminal") == 0) {
		copy_string(settings->terminal, sizeof(settings->terminal), value);
	} else if (strcmp(key, "terminal_alt") == 0) {
		copy_string(settings->terminal_alt, sizeof(settings->terminal_alt), value);
	} else if (strcmp(key, "lock") == 0 || strcmp(key, "lock_command") == 0) {
		copy_string(settings->lock_command, sizeof(settings->lock_command), value);
	} else if (strcmp(key, "volume_up") == 0) {
		copy_string(settings->volume_up, sizeof(settings->volume_up), value);
	} else if (strcmp(key, "volume_down") == 0) {
		copy_string(settings->volume_down, sizeof(settings->volume_down), value);
	} else if (strcmp(key, "volume_mute") == 0) {
		copy_string(settings->volume_mute, sizeof(settings->volume_mute), value);
	} else if (strcmp(key, "shell") == 0) {
		copy_string(settings->shell_command, sizeof(settings->shell_command), value);
	} else if (strcmp(key, "color_focus") == 0) {
		copy_string(settings->color_focus, sizeof(settings->color_focus), value);
	} else if (strcmp(key, "color_normal") == 0) {
		copy_string(settings->color_normal, sizeof(settings->color_normal), value);
	}
}

/* Apply one config-file or environment value.  Returns false when the key
 * is unknown or the value is out of range. */
static bool
settings_apply(struct ox_settings *settings, const char *key, const char *value)
{
	if (strcmp(key, "workspaces") == 0) {
		return parse_int(value, 1, OX_WORKSPACES_MAX, &settings->workspaces);
	}
	if (strcmp(key, "gap") == 0) {
		return parse_int(value, 0, 200, &settings->gap);
	}
	if (strcmp(key, "border") == 0) {
		return parse_int(value, 0, 64, &settings->border);
	}
	if (strcmp(key, "master_ratio") == 0) {
		return parse_double(value, 0.15, 0.85, &settings->master_ratio);
	}
	if (strcmp(key, "anim_ms") == 0) {
		return parse_int(value, 0, 2000, &settings->anim_ms);
	}
	if (strcmp(key, "xwayland") == 0) {
		return parse_bool(value, &settings->xwayland);
	}
	if (strcmp(key, "terminal") == 0 || strcmp(key, "terminal_alt") == 0 || strcmp(key, "lock") == 0 ||
	    strcmp(key, "lock_command") == 0 || strcmp(key, "volume_up") == 0 || strcmp(key, "volume_down") == 0 ||
	    strcmp(key, "volume_mute") == 0 || strcmp(key, "shell") == 0 || strcmp(key, "color_focus") == 0 ||
	    strcmp(key, "color_normal") == 0) {
		settings_set_string(settings, key, value);
		return true;
	}
	return false;
}

static void
settings_load_file(struct ox_settings *settings)
{
	FILE *file = fopen(settings->config_path, "r");
	if (file == NULL) {
		return;
	}

	char line[2048];
	int lineno = 0;
	bool in_keys = false;
	while (fgets(line, sizeof(line), file) != NULL) {
		lineno++;
		char *text = trim(line);
		if (*text == '\0' || *text == '#') {
			continue;
		}
		if (*text == '[') {
			char *close = strchr(text, ']');
			if (close != NULL) {
				*close = '\0';
				in_keys = strcasecmp(trim(text + 1), "keys") == 0;
			}
			continue;
		}
		if (in_keys) {
			if (strchr(text, '=') != NULL) {
				settings_add_binding(settings, text);
			} else {
				fprintf(stderr, "oxide: %s:%d: expected 'chord = action'\n", settings->config_path,
					lineno);
			}
			continue;
		}

		char *equals = strchr(text, '=');
		if (equals == NULL) {
			fprintf(stderr, "oxide: %s:%d: expected 'key = value'\n", settings->config_path, lineno);
			continue;
		}
		*equals = '\0';
		char *key = trim(text);
		char *value = trim(equals + 1);
		if (!settings_apply(settings, key, value)) {
			fprintf(stderr, "oxide: %s:%d: unknown setting '%s'\n", settings->config_path, lineno, key);
		}
	}
	fclose(file);
}

static void
settings_load_env(struct ox_settings *settings)
{
	struct {
		const char *name;
		const char *key;
	} strings[] = {
		{"OXIDE_TERMINAL", "terminal"},
		{"OXIDE_TERMINAL_ALT", "terminal_alt"},
		{"OXIDE_LOCK", "lock"},
		{"OXIDE_VOLUME_UP", "volume_up"},
		{"OXIDE_VOLUME_DOWN", "volume_down"},
		{"OXIDE_VOLUME_MUTE", "volume_mute"},
		{"OXIDE_SHELL", "shell"},
		{"OXIDE_COLOR_FOCUS", "color_focus"},
		{"OXIDE_COLOR_NORMAL", "color_normal"},
	};
	for (size_t i = 0; i < ARRAY_LEN(strings); i++) {
		const char *value = getenv(strings[i].name);
		if (value != NULL && value[0] != '\0') {
			settings_apply(settings, strings[i].key, value);
		}
	}

	struct {
		const char *name;
		const char *key;
	} numbers[] = {
		{"OXIDE_WORKSPACES", "workspaces"},	{"OXIDE_GAP", "gap"},	      {"OXIDE_BORDER", "border"},
		{"OXIDE_MASTER_RATIO", "master_ratio"}, {"OXIDE_ANIM_MS", "anim_ms"},
	};
	for (size_t i = 0; i < ARRAY_LEN(numbers); i++) {
		const char *value = getenv(numbers[i].name);
		if (value != NULL && value[0] != '\0') {
			settings_apply(settings, numbers[i].key, value);
		}
	}

	const char *xwayland = getenv("OXIDE_XWAYLAND");
	if (xwayland != NULL && xwayland[0] != '\0') {
		settings_apply(settings, "xwayland", xwayland);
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

void
settings_free(struct ox_settings *settings)
{
	for (int i = 0; i < settings->key_bindings_len; i++) {
		free(settings->key_bindings[i]);
	}
	free(settings->key_bindings);
	settings->key_bindings = NULL;
	settings->key_bindings_len = 0;
	settings->key_bindings_cap = 0;
}
