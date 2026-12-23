/*
 * Oxide: table-driven key bindings.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <ctype.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/log.h>

#include "keybind.h"
#include "seat.h"
#include "server.h"
#include "session.h"
#include "settings.h"
#include "tile.h"
#include "util.h"

enum ox_action {
	OX_ACT_NONE = 0,
	OX_ACT_SPAWN,
	OX_ACT_SIGNAL,
	OX_ACT_TERMINAL,
	OX_ACT_TERMINAL_ALT,
	OX_ACT_LOCK,
	OX_ACT_CLOSE,
	OX_ACT_QUIT,
	OX_ACT_WORKSPACE,
	OX_ACT_MOVE_WORKSPACE,
	OX_ACT_WORKSPACE_PREV,
	OX_ACT_WORKSPACE_NEXT,
	OX_ACT_MOVE_WORKSPACE_PREV,
	OX_ACT_MOVE_WORKSPACE_NEXT,
	OX_ACT_FLOAT,
	OX_ACT_FULLSCREEN,
	OX_ACT_MAXIMIZE,
	OX_ACT_ZOOM,
	OX_ACT_TILE,
	OX_ACT_CYCLE_PREV,
	OX_ACT_CYCLE_NEXT,
	OX_ACT_SWAP_PREV,
	OX_ACT_SWAP_NEXT,
	OX_ACT_RELOAD,
	OX_ACT_RELOAD_CONFIG,
	OX_ACT_RESIZE_MASTER,
	OX_ACT_WALLPAPER,
	OX_ACT_LAUNCHER,
	OX_ACT_CLIPBOARD,
	OX_ACT_EMOJI,
	OX_ACT_AI,
	OX_ACT_DASH,
	OX_ACT_SCREENSHOT,
	OX_ACT_RECORD,
	OX_ACT_DRAW_CLEAR,
	OX_ACT_DRAW_COLOR,
	OX_ACT_DRAW_TOGGLE,
	OX_ACT_DRAW_ERASE,
	OX_ACT_ACCEL,
	OX_ACT_ACCEL_UP,
	OX_ACT_ACCEL_DOWN,
	OX_ACT_ACCEL_RESET,
};

struct ox_binding {
	uint32_t mods;
	uint32_t keycode;
	enum ox_action action;
	int arg;
	double speed; /* exact value for ACCEL */
	char *text; /* command for SPAWN, signal name for SIGNAL */
};

/* The executable has one compositor per process, so the parsed table is
 * process-wide; keybind_init()/keybind_destroy() own it. */
static struct ox_binding *bindings;
static int bindings_len;
static int bindings_cap;

#define MOD_MASK (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)

static const struct {
	const char *name;
	uint32_t keycode;
} KEY_NAMES[] = {
	{"return", KEY_ENTER},
	{"enter", KEY_ENTER},
	{"kpenter", KEY_KPENTER},
	{"kp_enter", KEY_KPENTER},
	{"space", KEY_SPACE},
	{"tab", KEY_TAB},
	{"esc", KEY_ESC},
	{"escape", KEY_ESC},
	{"backspace", KEY_BACKSPACE},
	{"delete", KEY_DELETE},
	{"del", KEY_DELETE},
	{"insert", KEY_INSERT},
	{"home", KEY_HOME},
	{"end", KEY_END},
	{"pageup", KEY_PAGEUP},
	{"pagedown", KEY_PAGEDOWN},
	{"left", KEY_LEFT},
	{"right", KEY_RIGHT},
	{"up", KEY_UP},
	{"down", KEY_DOWN},
	{"minus", KEY_MINUS},
	{"equal", KEY_EQUAL},
	{"comma", KEY_COMMA},
	{"period", KEY_DOT},
	{"dot", KEY_DOT},
	{"slash", KEY_SLASH},
	{"backslash", KEY_BACKSLASH},
	{"semicolon", KEY_SEMICOLON},
	{"apostrophe", KEY_APOSTROPHE},
	{"grave", KEY_GRAVE},
	{"bracketleft", KEY_LEFTBRACE},
	{"bracketright", KEY_RIGHTBRACE},
	{"print", KEY_SYSRQ},
	{"pause", KEY_PAUSE},
	{"menu", KEY_MENU},
	{"capslock", KEY_CAPSLOCK},
	{"numlock", KEY_NUMLOCK},
	{"f1", KEY_F1},
	{"f2", KEY_F2},
	{"f3", KEY_F3},
	{"f4", KEY_F4},
	{"f5", KEY_F5},
	{"f6", KEY_F6},
	{"f7", KEY_F7},
	{"f8", KEY_F8},
	{"f9", KEY_F9},
	{"f10", KEY_F10},
	{"f11", KEY_F11},
	{"f12", KEY_F12},
};

static const struct {
	const char *name;
	enum ox_action action;
} ACTION_NAMES[] = {
	{"terminal", OX_ACT_TERMINAL},
	{"terminal-alt", OX_ACT_TERMINAL_ALT},
	{"lock", OX_ACT_LOCK},
	{"close", OX_ACT_CLOSE},
	{"quit", OX_ACT_QUIT},
	{"workspace-prev", OX_ACT_WORKSPACE_PREV},
	{"workspace-next", OX_ACT_WORKSPACE_NEXT},
	{"move-workspace-prev", OX_ACT_MOVE_WORKSPACE_PREV},
	{"move-workspace-next", OX_ACT_MOVE_WORKSPACE_NEXT},
	{"float", OX_ACT_FLOAT},
	{"fullscreen", OX_ACT_FULLSCREEN},
	{"maximize", OX_ACT_MAXIMIZE},
	{"zoom", OX_ACT_ZOOM},
	{"tile", OX_ACT_TILE},
	{"cycle-prev", OX_ACT_CYCLE_PREV},
	{"cycle-next", OX_ACT_CYCLE_NEXT},
	{"swap-prev", OX_ACT_SWAP_PREV},
	{"swap-next", OX_ACT_SWAP_NEXT},
	{"reload", OX_ACT_RELOAD},
	{"reload-config", OX_ACT_RELOAD_CONFIG},
	{"wallpaper", OX_ACT_WALLPAPER},
	{"launcher", OX_ACT_LAUNCHER},
	{"clipboard", OX_ACT_CLIPBOARD},
	{"emoji", OX_ACT_EMOJI},
	{"ai", OX_ACT_AI},
	{"dash", OX_ACT_DASH},
	{"screenshot", OX_ACT_SCREENSHOT},
	{"record", OX_ACT_RECORD},
	{"draw-clear", OX_ACT_DRAW_CLEAR},
	{"draw-color", OX_ACT_DRAW_COLOR},
	{"draw-toggle", OX_ACT_DRAW_TOGGLE},
	{"draw-erase", OX_ACT_DRAW_ERASE},
	{"accel-up", OX_ACT_ACCEL_UP},
	{"accel-down", OX_ACT_ACCEL_DOWN},
	{"accel-reset", OX_ACT_ACCEL_RESET},
};

/* Chords are just data: changing a default does not touch seat.c. */
static const char *const DEFAULT_BINDINGS[] = {
	"super+Return = terminal",
	"super+KP_Enter = terminal",
	"super+t = terminal",
	"super+shift+t = terminal-alt",
	"super+q = close",
	"super+shift+q = quit",
	"super+alt+space = float",
	"super+alt+r = reload",
	"super+ctrl+alt+r = reload-config",
	"super+alt+Left = move-workspace-prev",
	"super+alt+Right = move-workspace-next",
	"super+w = zoom",
	"super+shift+w = wallpaper",
	"super+d = launcher",
	"super+shift+d = launcher",
	"super+v = clipboard",
	"super+period = emoji",
	"super+shift+v = spawn $HOME/.local/bin/vox-capture --wtype",
	"super+a = ai",
	"super+f = fullscreen",
	"super+shift+f = fullscreen",
	"super+alt+f = maximize",
	"super+m = zoom",
	"super+shift+m = zoom",
	"super+x = zoom",
	"super+shift+x = zoom",
	"super+c = tile",
	"super+shift+c = spawn $HOME/.local/bin/rocksy-picker -a -f hex -q",
	"super+s = dash",
	"super+shift+s = screenshot",
	"super+shift+r = record",
	"super+shift+g = draw-clear",
	"super+ctrl+g = draw-color",
	"super+g = draw-toggle",
	"super+alt+g = draw-erase",
	"super+ctrl+h = resize-master -5",
	"super+ctrl+l = resize-master 5",
	"super+l = lock",
	"super+shift+l = lock",
	"super+Left = cycle-prev",
	"super+k = cycle-prev",
	"super+Right = cycle-next",
	"super+j = cycle-next",
	"super+Up = cycle-prev",
	"super+Down = cycle-next",
	"super+shift+Left = swap-prev",
	"super+shift+k = swap-prev",
	"super+shift+Right = swap-next",
	"super+shift+j = swap-next",
	"super+shift+Up = swap-prev",
	"super+shift+Down = swap-next",
	"super+alt+minus = accel-down",
	"super+alt+equal = accel-up",
};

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

static bool
keycode_from_name(const char *name, uint32_t *out)
{
	if (name[0] == '\0') {
		return false;
	}

	if (name[1] == '\0') {
		static const uint32_t LETTER_KEYS[26] = {
			KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
			KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
		};
		static const uint32_t DIGIT_KEYS[10] = {
			KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9,
		};
		char c = (char) tolower((unsigned char) name[0]);
		if (c >= 'a' && c <= 'z') {
			*out = LETTER_KEYS[c - 'a'];
			return true;
		}
		if (c >= '0' && c <= '9') {
			*out = DIGIT_KEYS[c - '0'];
			return true;
		}
	}

	if (strncasecmp(name, "key:", 4) == 0 || strncasecmp(name, "0x", 2) == 0) {
		const char *number = name + (name[0] == '0' ? 2 : 4);
		char *end = NULL;
		unsigned long value = strtoul(number, &end, name[0] == '0' ? 16 : 10);
		if (end != number && *end == '\0' && value < KEY_MAX) {
			*out = (uint32_t) value;
			return true;
		}
		return false;
	}

	for (size_t i = 0; i < sizeof(KEY_NAMES) / sizeof(KEY_NAMES[0]); i++) {
		if (strcasecmp(name, KEY_NAMES[i].name) == 0) {
			*out = KEY_NAMES[i].keycode;
			return true;
		}
	}
	return false;
}

static bool
parse_chord(const char *chord, uint32_t *mods, uint32_t *keycode)
{
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", chord);

	uint32_t parsed_mods = 0;
	char *save = NULL;
	char *token = strtok_r(buf, "+", &save);
	if (token == NULL) {
		return false;
	}

	while (token != NULL) {
		char *next = strtok_r(NULL, "+", &save);
		char *name = trim(token);
		if (next == NULL) {
			/* Last token: the key itself. */
			if (!keycode_from_name(name, keycode)) {
				return false;
			}
			break;
		}
		if (strcasecmp(name, "super") == 0 || strcasecmp(name, "logo") == 0 || strcasecmp(name, "win") == 0 ||
		    strcasecmp(name, "meta") == 0 || strcasecmp(name, "mod4") == 0) {
			parsed_mods |= WLR_MODIFIER_LOGO;
		} else if (strcasecmp(name, "alt") == 0 || strcasecmp(name, "mod1") == 0) {
			parsed_mods |= WLR_MODIFIER_ALT;
		} else if (strcasecmp(name, "ctrl") == 0 || strcasecmp(name, "control") == 0) {
			parsed_mods |= WLR_MODIFIER_CTRL;
		} else if (strcasecmp(name, "shift") == 0) {
			parsed_mods |= WLR_MODIFIER_SHIFT;
		} else if (strcasecmp(name, "none") == 0) {
			/* Explicitly no modifier. */
		} else {
			return false;
		}
		token = next;
	}

	*mods = parsed_mods;
	return true;
}

/* Parse the action side.  Returns false on an unknown or malformed action;
 * |action| == OX_ACT_NONE means "unbind this chord". */
static bool
parse_action(struct ox_server *server, const char *text, struct ox_binding *out)
{
	out->action = OX_ACT_NONE;
	out->arg = 0;
	out->speed = 0.0;
	out->text = NULL;

	const char *command = NULL;
	if (strncasecmp(text, "spawn ", 6) == 0) {
		command = text + 6;
	} else if (strncasecmp(text, "exec ", 5) == 0) {
		command = text + 5;
	} else if (strncasecmp(text, "run ", 4) == 0) {
		command = text + 4;
	}
	if (command != NULL) {
		command = trim((char *) command);
		if (*command == '\0') {
			return false;
		}
		out->action = OX_ACT_SPAWN;
		out->text = strdup(command);
		return out->text != NULL;
	}

	if (strncasecmp(text, "signal ", 7) == 0) {
		const char *name = trim((char *) text + 7);
		if (*name == '\0') {
			return false;
		}
		out->action = OX_ACT_SIGNAL;
		out->text = strdup(name);
		return out->text != NULL;
	}

	if (strcasecmp(text, "none") == 0 || strcasecmp(text, "unbind") == 0) {
		return true;
	}

	/* Exact speed, e.g. "accel -0.25".  Parsed before the integer verbs
	 * so the fractional part is not swallowed by %d. */
	if (strncasecmp(text, "accel ", 6) == 0) {
		char *end = NULL;
		double speed = strtod(text + 6, &end);
		if (end == text + 6 || *trim(end) != '\0' || speed < -1.0 || speed > 1.0) {
			return false;
		}
		out->action = OX_ACT_ACCEL;
		out->speed = speed;
		return true;
	}

	char verb[64] = "";
	int value = 0;
	int consumed = 0;
	if (sscanf(text, "%63s %d%n", verb, &value, &consumed) >= 1) {
		const char *rest = text + consumed;
		if (strcasecmp(verb, "workspace") == 0 || strcasecmp(verb, "move-workspace") == 0) {
			if (value < 1 || value > server->settings.workspaces) {
				return false;
			}
			out->action = (strcasecmp(verb, "workspace") == 0) ? OX_ACT_WORKSPACE : OX_ACT_MOVE_WORKSPACE;
			out->arg = value - 1;
			return true;
		}
		if (strcasecmp(verb, "resize-master") == 0) {
			if (value < -50 || value > 50) {
				return false;
			}
			out->action = OX_ACT_RESIZE_MASTER;
			out->arg = value;
			return true;
		}
		(void) rest;
	}

	for (size_t i = 0; i < sizeof(ACTION_NAMES) / sizeof(ACTION_NAMES[0]); i++) {
		if (strcasecmp(text, ACTION_NAMES[i].name) == 0) {
			out->action = ACTION_NAMES[i].action;
			return true;
		}
	}
	return false;
}

static bool
parse_binding(struct ox_server *server, const char *line, struct ox_binding *out)
{
	char buf[OX_COMMAND_MAX];
	snprintf(buf, sizeof(buf), "%s", line);

	char *equals = strchr(buf, '=');
	if (equals == NULL) {
		return false;
	}
	*equals = '\0';

	char *chord = trim(buf);
	char *action = trim(equals + 1);
	if (*chord == '\0' || *action == '\0') {
		return false;
	}

	if (!parse_chord(chord, &out->mods, &out->keycode)) {
		return false;
	}
	if (!parse_action(server, action, out)) {
		return false;
	}
	return true;
}

static void
binding_clear(struct ox_binding *binding)
{
	free(binding->text);
	binding->text = NULL;
}

static bool
bindings_reserve(int wanted)
{
	if (wanted <= bindings_cap) {
		return true;
	}
	int cap = bindings_cap > 0 ? bindings_cap : 64;
	while (cap < wanted) {
		cap *= 2;
	}
	struct ox_binding *grown = realloc(bindings, (size_t) cap * sizeof(*bindings));
	if (grown == NULL) {
		return false;
	}
	bindings = grown;
	bindings_cap = cap;
	return true;
}

/* Add or replace a chord.  Replacing keeps the table order, so later
 * lookups still find the first (and only) match. */
static bool
binding_set(struct ox_server *server, const char *line)
{
	struct ox_binding parsed = {0};
	if (!parse_binding(server, line, &parsed)) {
		return false;
	}

	for (int i = 0; i < bindings_len; i++) {
		if (bindings[i].mods == parsed.mods && bindings[i].keycode == parsed.keycode) {
			binding_clear(&bindings[i]);
			if (parsed.action == OX_ACT_NONE) {
				memmove(&bindings[i], &bindings[i + 1],
					(size_t) (bindings_len - i - 1) * sizeof(*bindings));
				bindings_len--;
			} else {
				bindings[i] = parsed;
			}
			return true;
		}
	}

	if (parsed.action == OX_ACT_NONE) {
		return true;
	}
	if (!bindings_reserve(bindings_len + 1)) {
		binding_clear(&parsed);
		return false;
	}
	bindings[bindings_len++] = parsed;
	return true;
}

void
keybind_init(struct ox_server *server)
{
	for (size_t i = 0; i < sizeof(DEFAULT_BINDINGS) / sizeof(DEFAULT_BINDINGS[0]); i++) {
		if (!binding_set(server, DEFAULT_BINDINGS[i])) {
			wlr_log(WLR_ERROR, "Invalid built-in binding: %s", DEFAULT_BINDINGS[i]);
		}
	}

	/* Workspace digits are generated, so the count follows settings. */
	int digits = server->settings.workspaces < 9 ? server->settings.workspaces : 9;
	for (int i = 1; i <= digits; i++) {
		char line[64];
		snprintf(line, sizeof(line), "super+%d = workspace %d", i, i);
		binding_set(server, line);
		snprintf(line, sizeof(line), "super+alt+%d = move-workspace %d", i, i);
		binding_set(server, line);
	}

	for (int i = 0; i < server->settings.key_bindings_len; i++) {
		const char *line = server->settings.key_bindings[i];
		if (!binding_set(server, line)) {
			wlr_log(WLR_ERROR, "Invalid key binding: %s", line);
		}
	}

	wlr_log(WLR_INFO, "Loaded %d key binding(s)", bindings_len);
}

void
keybind_destroy(struct ox_server *server)
{
	(void) server;
	for (int i = 0; i < bindings_len; i++) {
		binding_clear(&bindings[i]);
	}
	free(bindings);
	bindings = NULL;
	bindings_len = 0;
	bindings_cap = 0;
}

void
keybind_reload(struct ox_server *server)
{
	keybind_destroy(server);
	keybind_init(server);
}

static void
execute(struct ox_server *server, const struct ox_binding *binding)
{
	switch (binding->action) {
	case OX_ACT_NONE:
		break;
	case OX_ACT_SPAWN:
		ox_spawn(binding->text);
		break;
	case OX_ACT_SIGNAL:
		ox_signal(binding->text);
		break;
	case OX_ACT_TERMINAL:
		ox_spawn(server->settings.terminal);
		break;
	case OX_ACT_TERMINAL_ALT:
		ox_spawn(server->settings.terminal_alt);
		break;
	case OX_ACT_LOCK:
		/* Integrated shell draws the lock surface (ext_session_lock_v1
		 * + PAM).  If it is down, fall back to the configured locker. */
		if (server->shell_pid > 0 && kill(server->shell_pid, 0) == 0) {
			ox_signal("lock");
		} else {
			ox_spawn(server->settings.lock_command);
		}
		break;
	case OX_ACT_CLOSE:
		tile_close_current(server);
		break;
	case OX_ACT_QUIT:
		server_terminate(server);
		break;
	case OX_ACT_WORKSPACE:
		tile_set_workspace(server, binding->arg);
		break;
	case OX_ACT_MOVE_WORKSPACE:
		tile_move_to_workspace(server, binding->arg);
		break;
	case OX_ACT_WORKSPACE_PREV:
		tile_set_workspace(server, server->workspace - 1);
		break;
	case OX_ACT_WORKSPACE_NEXT:
		tile_set_workspace(server, server->workspace + 1);
		break;
	case OX_ACT_MOVE_WORKSPACE_PREV:
		tile_move_to_workspace(server, server->workspace - 1);
		break;
	case OX_ACT_MOVE_WORKSPACE_NEXT:
		tile_move_to_workspace(server, server->workspace + 1);
		break;
	case OX_ACT_FLOAT:
		tile_toggle_floating(server);
		break;
	case OX_ACT_FULLSCREEN:
		tile_toggle_fullscreen(server);
		break;
	case OX_ACT_MAXIMIZE:
		tile_toggle_maximized(server);
		break;
	case OX_ACT_ZOOM:
		tile_zoom_master(server);
		break;
	case OX_ACT_TILE:
		tile_tile_current(server);
		break;
	case OX_ACT_CYCLE_PREV:
		tile_cycle(server, -1);
		break;
	case OX_ACT_CYCLE_NEXT:
		tile_cycle(server, 1);
		break;
	case OX_ACT_SWAP_PREV:
		tile_swap(server, -1);
		break;
	case OX_ACT_SWAP_NEXT:
		tile_swap(server, 1);
		break;
	case OX_ACT_RELOAD:
		session_reload(server);
		break;
	case OX_ACT_RELOAD_CONFIG:
		server_reload_config(server);
		break;
	case OX_ACT_RESIZE_MASTER:
		tile_resize_master(server, binding->arg / 100.0);
		break;
	case OX_ACT_WALLPAPER:
		ox_signal("wallpaper");
		break;
	case OX_ACT_LAUNCHER:
		ox_signal("launcher");
		break;
	case OX_ACT_CLIPBOARD:
		ox_signal("clipboard");
		break;
	case OX_ACT_EMOJI:
		ox_signal("emoji");
		break;
	case OX_ACT_AI:
		ox_signal("ai");
		break;
	case OX_ACT_DASH:
		ox_signal("dash");
		break;
	case OX_ACT_SCREENSHOT:
		ox_spawn_home(".local/bin/driftshell-shot", NULL);
		break;
	case OX_ACT_RECORD:
		ox_spawn_home(".local/bin/driftshell-record", NULL);
		break;
	case OX_ACT_DRAW_CLEAR:
		ox_signal("drawclear");
		break;
	case OX_ACT_DRAW_COLOR:
		ox_signal("drawcolor");
		break;
	case OX_ACT_DRAW_TOGGLE:
		ox_signal("drawtoggle");
		break;
	case OX_ACT_DRAW_ERASE:
		ox_signal("drawerase");
		break;
	case OX_ACT_ACCEL:
		seat_set_accel_speed(server->seat, binding->speed);
		break;
	case OX_ACT_ACCEL_UP:
		seat_adjust_accel(server->seat, 0.1);
		break;
	case OX_ACT_ACCEL_DOWN:
		seat_adjust_accel(server->seat, -0.1);
		break;
	case OX_ACT_ACCEL_RESET:
		seat_set_accel_speed(server->seat, 0.0);
		break;
	}
}

bool
keybind_handle(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	uint32_t mods = modifiers & MOD_MASK;
	wlr_log(WLR_DEBUG, "keybinding lookup: keycode %u mods 0x%x", keycode, mods);
	for (int i = 0; i < bindings_len; i++) {
		if (bindings[i].keycode == keycode && bindings[i].mods == mods) {
			execute(server, &bindings[i]);
			return true;
		}
	}
	return false;
}
