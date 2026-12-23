/*
 * Oxide: A Wayland kiosk.
 *
 * Copyright (C) 2018-2021 Jente Hidskes
 * Copyright (C) 2019 The Sway authors
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200112L

#include "config.h"

#include <assert.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/wayland.h>
#include <wlr/config.h>
#if WLR_HAS_X11_BACKEND
#include <wlr/backend/x11.h>
#endif
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_swapchain_manager.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>

#include "layer.h"
#include "output.h"
#include "server.h"
#include "view.h"
#if OXIDE_HAS_XWAYLAND
#include "xwayland.h"
#endif

#define OUTPUT_CONFIG_UPDATED                                                                                          \
	(WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM |      \
	 WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)

static void
update_output_manager_config(struct ox_server *server)
{
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();

	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		struct wlr_output *wlr_output = output->wlr_output;
		struct wlr_output_configuration_head_v1 *config_head =
			wlr_output_configuration_head_v1_create(config, wlr_output);
		struct wlr_box output_box;

		wlr_output_layout_get_box(server->output_layout, wlr_output, &output_box);
		if (!wlr_box_empty(&output_box)) {
			config_head->state.x = output_box.x;
			config_head->state.y = output_box.y;
		}
	}

	wlr_output_manager_v1_set_configuration(server->output_manager_v1, config);
}

static inline void
output_layout_add_auto(struct ox_output *output)
{
	assert(output->scene_output != NULL);
	struct wlr_output_layout_output *layout_output =
		wlr_output_layout_add_auto(output->server->output_layout, output->wlr_output);
	wlr_scene_output_layout_add_output(output->server->scene_output_layout, layout_output, output->scene_output);
}

static inline void
output_layout_add(struct ox_output *output, int32_t x, int32_t y)
{
	assert(output->scene_output != NULL);
	bool exists = wlr_output_layout_get(output->server->output_layout, output->wlr_output);
	struct wlr_output_layout_output *layout_output =
		wlr_output_layout_add(output->server->output_layout, output->wlr_output, x, y);
	if (exists) {
		return;
	}
	wlr_scene_output_layout_add_output(output->server->scene_output_layout, layout_output, output->scene_output);
}

static inline void
output_layout_remove(struct ox_output *output)
{
	wlr_output_layout_remove(output->server->output_layout, output->wlr_output);
}

/* ── Monitor rules (Hyprland-style `monitor = NAME, RES, POS, SCALE, ...`) */

struct ox_monitor_rule {
	bool matched;
	bool disabled;
	char mode_spec[64];
	bool has_mode;
	char pos_spec[64];
	bool has_pos;
	double scale;
	bool scale_set;
	int transform; /* wl_output_transform */
	bool transform_set;
	bool vrr;
	bool vrr_set;
};

static char *
monitor_trim_token(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t')) {
		*--end = '\0';
	}
	return s;
}

static bool
monitor_token_bool(const char *value, bool fallback)
{
	if (value == NULL) {
		return fallback;
	}
	return !(strcmp(value, "0") == 0 || strcasecmp(value, "false") == 0 || strcasecmp(value, "off") == 0 ||
		 strcasecmp(value, "no") == 0);
}

static bool
parse_transform_token(const char *value, int *out)
{
	char *end = NULL;
	long n = strtol(value, &end, 10);
	if (end != value && *end == '\0' && n >= 0 && n <= 7) {
		*out = (int) n;
		return true;
	}
	if (strcasecmp(value, "normal") == 0) *out = WL_OUTPUT_TRANSFORM_NORMAL;
	else if (strcasecmp(value, "90") == 0) *out = WL_OUTPUT_TRANSFORM_90;
	else if (strcasecmp(value, "180") == 0) *out = WL_OUTPUT_TRANSFORM_180;
	else if (strcasecmp(value, "270") == 0) *out = WL_OUTPUT_TRANSFORM_270;
	else if (strcasecmp(value, "flipped") == 0) *out = WL_OUTPUT_TRANSFORM_FLIPPED;
	else if (strcasecmp(value, "flipped-90") == 0 || strcasecmp(value, "flipped90") == 0) *out = WL_OUTPUT_TRANSFORM_FLIPPED_90;
	else if (strcasecmp(value, "flipped-180") == 0 || strcasecmp(value, "flipped180") == 0) *out = WL_OUTPUT_TRANSFORM_FLIPPED_180;
	else if (strcasecmp(value, "flipped-270") == 0 || strcasecmp(value, "flipped270") == 0) *out = WL_OUTPUT_TRANSFORM_FLIPPED_270;
	else return false;
	return true;
}

static struct ox_monitor_rule
monitor_rule_for(struct ox_server *server, const char *name)
{
	struct ox_monitor_rule rule = {0};
	for (int i = 0; i < server->settings.monitor_rules_len; i++) {
		char buf[1024];
		snprintf(buf, sizeof(buf), "%s", server->settings.monitor_rules[i]);
		char *tokens[16];
		int count = 0;
		char *save = NULL;
		for (char *tok = strtok_r(buf, ",", &save); tok != NULL && count < 16;
		     tok = strtok_r(NULL, ",", &save)) {
			tokens[count++] = monitor_trim_token(tok);
		}
		if (count == 0) {
			continue;
		}
		if (strcmp(tokens[0], name) != 0 && strcmp(tokens[0], "*") != 0) {
			continue;
		}

		memset(&rule, 0, sizeof(rule));
		rule.matched = true;
		if (count >= 2) {
			const char *res = tokens[1];
			if (strcasecmp(res, "disable") == 0 || strcasecmp(res, "disabled") == 0 ||
			    strcasecmp(res, "off") == 0) {
				rule.disabled = true;
			} else {
				snprintf(rule.mode_spec, sizeof(rule.mode_spec), "%s", res);
				rule.has_mode = true;
			}
		}
		if (count >= 3 && strcasecmp(tokens[2], "auto") != 0) {
			snprintf(rule.pos_spec, sizeof(rule.pos_spec), "%s", tokens[2]);
			rule.has_pos = true;
		}
		if (count >= 4 && strcasecmp(tokens[3], "auto") != 0) {
			char *end = NULL;
			double scale = strtod(tokens[3], &end);
			if (end != tokens[3] && *end == '\0' && scale > 0.0) {
				rule.scale = scale;
				rule.scale_set = true;
			}
		}
		for (int t = 4; t < count; t++) {
			const char *tok = tokens[t];
			if (strcasecmp(tok, "vrr") == 0) {
				rule.vrr_set = true;
				rule.vrr = true;
				if (t + 1 < count) {
					rule.vrr = monitor_token_bool(tokens[++t], true);
				}
			} else if (strncasecmp(tok, "vrr=", 4) == 0) {
				rule.vrr_set = true;
				rule.vrr = monitor_token_bool(tok + 4, true);
			} else if (strcasecmp(tok, "transform") == 0) {
				if (t + 1 < count && parse_transform_token(tokens[++t], &rule.transform)) {
					rule.transform_set = true;
				}
			} else if (strncasecmp(tok, "transform=", 10) == 0) {
				if (parse_transform_token(tok + 10, &rule.transform)) {
					rule.transform_set = true;
				}
			} else if (strcasecmp(tok, "mirror") == 0) {
				wlr_log(WLR_INFO, "oxide: monitor mirroring is not supported by the output backend; ignoring");
				if (t + 1 < count) t++;
			} else if (strcasecmp(tok, "bitdepth") == 0) {
				if (t + 1 < count) t++;
			}
		}
		break;
	}
	return rule;
}

static struct wlr_output_mode *
monitor_find_mode(struct wlr_output *output, const struct ox_monitor_rule *rule)
{
	if (!rule->has_mode || strcasecmp(rule->mode_spec, "preferred") == 0 ||
	    strcasecmp(rule->mode_spec, "highres") == 0) {
		return wlr_output_preferred_mode(output);
	}
	int width = 0, height = 0;
	double refresh = 0.0;
	int parsed = sscanf(rule->mode_spec, "%dx%d@%lf", &width, &height, &refresh);
	if (parsed < 2) {
		return wlr_output_preferred_mode(output);
	}
	struct wlr_output_mode *fallback = NULL;
	struct wlr_output_mode *mode;
	wl_list_for_each (mode, &output->modes, link) {
		if (mode->width == width && mode->height == height) {
			if (parsed < 3) {
				return mode;
			}
			if (fallback == NULL) {
				fallback = mode;
			}
			double mode_hz = (double) mode->refresh / 1000.0;
			double diff = mode_hz > refresh ? mode_hz - refresh : refresh - mode_hz;
			if (diff < 1.5) {
				return mode;
			}
		}
	}
	return fallback != NULL ? fallback : wlr_output_preferred_mode(output);
}

static void
monitor_build_state(struct wlr_output *output, const struct ox_monitor_rule *rule,
		    struct wlr_output_state *state)
{
	memset(state, 0, sizeof(*state));
	wlr_output_state_set_enabled(state, !rule->disabled);
	if (rule->disabled) {
		return;
	}
	if (rule->matched && rule->has_mode) {
		struct wlr_output_mode *mode = monitor_find_mode(output, rule);
		if (mode != NULL) {
			wlr_output_state_set_mode(state, mode);
		}
	}
	if (rule->scale_set) {
		wlr_output_state_set_scale(state, (float) rule->scale);
	}
	if (rule->transform_set) {
		wlr_output_state_set_transform(state, (enum wl_output_transform) rule->transform);
	}
	if (rule->vrr_set) {
		wlr_output_state_set_adaptive_sync_enabled(state, rule->vrr);
	}
}

static bool
monitor_parse_pos(const char *spec, int32_t *x, int32_t *y)
{
	int xi = 0, yi = 0;
	if (sscanf(spec, "%dx%d", &xi, &yi) == 2 || sscanf(spec, "%d,%d", &xi, &yi) == 2) {
		*x = xi;
		*y = yi;
		return true;
	}
	return false;
}

static void
output_apply_rule_layout(struct ox_output *output, const struct ox_monitor_rule *rule)
{
	if (rule->disabled) {
		output_layout_remove(output);
		return;
	}
	int32_t x = 0, y = 0;
	if (rule->has_pos && monitor_parse_pos(rule->pos_spec, &x, &y)) {
		output_layout_add(output, x, y);
	} else if (!wlr_output_layout_get(output->server->output_layout, output->wlr_output)) {
		output_layout_add_auto(output);
	}
}

static void
output_enable(struct ox_output *output)
{
	struct wlr_output *wlr_output = output->wlr_output;

	/* Outputs get enabled by the backend before firing the new_output event,
	 * so we can't do a check for already enabled outputs here unless we
	 * duplicate the enabled property in ox_output. */
	wlr_log(WLR_DEBUG, "Enabling output %s", wlr_output->name);

	struct wlr_output_state state = {0};
	wlr_output_state_set_enabled(&state, true);

	if (wlr_output_commit_state(wlr_output, &state)) {
		output_layout_add_auto(output);
	}

	update_output_manager_config(output->server);
}

static void
output_disable(struct ox_output *output)
{
	struct wlr_output *wlr_output = output->wlr_output;
	if (!wlr_output->enabled) {
		wlr_log(WLR_DEBUG, "Not disabling already disabled output %s", wlr_output->name);
		return;
	}

	wlr_log(WLR_DEBUG, "Disabling output %s", wlr_output->name);
	struct wlr_output_state state = {0};
	wlr_output_state_set_enabled(&state, false);
	wlr_output_commit_state(wlr_output, &state);
	output_layout_remove(output);
}

static void
handle_output_frame(struct wl_listener *listener, void *data)
{
	struct ox_output *output = wl_container_of(listener, output, frame);

	if (!output->wlr_output->enabled || !output->scene_output) {
		return;
	}

	wlr_scene_output_commit(output->scene_output, NULL);

	struct timespec now = {0};
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(output->scene_output, &now);
}

static void
handle_output_commit(struct wl_listener *listener, void *data)
{
	struct ox_output *output = wl_container_of(listener, output, commit);
	struct wlr_output_event_commit *event = data;

	/* Notes:
	 * - output layout change will also be called if needed to position the views
	 * - always update output manager configuration even if the output is now disabled */

	if (event->state->committed & OUTPUT_CONFIG_UPDATED) {
		update_output_manager_config(output->server);
	}
}

static void
handle_output_request_state(struct wl_listener *listener, void *data)
{
	struct ox_output *output = wl_container_of(listener, output, request_state);
	struct wlr_output_event_request_state *event = data;

	if (wlr_output_commit_state(output->wlr_output, event->state)) {
		update_output_manager_config(output->server);
	}
}

void
handle_output_layout_change(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, output_layout_change);

	/* Recompute exclusive zones for the new output geometry, which also
	 * re-arranges the windows. */
	layer_arrange(server);
	update_output_manager_config(server);
}

static bool
is_nested_output(struct ox_output *output)
{
	if (wlr_output_is_wl(output->wlr_output)) {
		return true;
	}
#if WLR_HAS_X11_BACKEND
	if (wlr_output_is_x11(output->wlr_output)) {
		return true;
	}
#endif
	return false;
}

static void
output_destroy(struct ox_output *output)
{
	struct ox_server *server = output->server;
	bool was_nested_output = is_nested_output(output);

	output->wlr_output->data = NULL;

	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->commit.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->link);

	output_layout_remove(output);

	free(output);

	if (wl_list_empty(&server->outputs) && was_nested_output) {
		server_terminate(server);
	} else if (server->output_mode == OXIDE_MULTI_OUTPUT_MODE_LAST && !wl_list_empty(&server->outputs)) {
		struct ox_output *prev = wl_container_of(server->outputs.next, prev, link);
		output_enable(prev);
		view_position_all(server);
	}
}

static void
handle_output_destroy(struct wl_listener *listener, void *data)
{
	struct ox_output *output = wl_container_of(listener, output, destroy);
	output_destroy(output);
}

void
handle_new_output(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	if (wlr_output->non_desktop) {
		wlr_log(WLR_DEBUG, "Not configuring non-desktop output: %s", wlr_output->name);
#if WLR_HAS_DRM_BACKEND
		if (server->drm_lease_v1) {
			wlr_drm_lease_v1_manager_offer_output(server->drm_lease_v1, wlr_output);
		}
#endif
		return;
	}

	if (!wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
		wlr_log(WLR_ERROR, "Failed to initialize output rendering");
		return;
	}

	struct ox_output *output = calloc(1, sizeof(struct ox_output));
	if (!output) {
		wlr_log(WLR_ERROR, "Failed to allocate output");
		return;
	}

	output->wlr_output = wlr_output;
	wlr_output->data = output;
	output->server = server;

	wl_list_insert(&server->outputs, &output->link);

	output->commit.notify = handle_output_commit;
	wl_signal_add(&wlr_output->events.commit, &output->commit);
	output->request_state.notify = handle_output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);
	output->destroy.notify = handle_output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);
	output->frame.notify = handle_output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);

	output->scene_output = wlr_scene_output_create(server->scene, wlr_output);
	if (!output->scene_output) {
		wlr_log(WLR_ERROR, "Failed to allocate scene output");
		return;
	}

	struct ox_monitor_rule rule = monitor_rule_for(server, wlr_output->name);
	struct wlr_output_state state = {0};
	monitor_build_state(wlr_output, &rule, &state);
	if (!rule.disabled && !rule.matched && !wl_list_empty(&wlr_output->modes)) {
		/* No config rule: keep the old preferred-mode behaviour. */
		struct wlr_output_mode *preferred_mode = wlr_output_preferred_mode(wlr_output);
		if (preferred_mode) {
			wlr_output_state_set_mode(&state, preferred_mode);
		}
		if (!wlr_output_test_state(wlr_output, &state)) {
			struct wlr_output_mode *mode;
			wl_list_for_each (mode, &wlr_output->modes, link) {
				if (mode == preferred_mode) {
					continue;
				}
				wlr_output_state_set_mode(&state, mode);
				if (wlr_output_test_state(wlr_output, &state)) {
					break;
				}
			}
		}
	}

	if (rule.disabled) {
		wlr_log(WLR_INFO, "Disabling output %s by monitor rule", wlr_output->name);
		wlr_output_commit_state(wlr_output, &state);
		view_position_all(output->server);
		update_output_manager_config(output->server);
		return;
	}

	if (server->output_mode == OXIDE_MULTI_OUTPUT_MODE_LAST && wl_list_length(&server->outputs) > 1) {
		struct ox_output *next = wl_container_of(output->link.next, next, link);
		output_disable(next);
	}

	wlr_log(WLR_DEBUG, "Enabling new output %s", wlr_output->name);
	if (wlr_output_commit_state(wlr_output, &state)) {
		output_apply_rule_layout(output, &rule);
	}

	view_position_all(output->server);
	update_output_manager_config(output->server);
}

void
output_apply_settings(struct ox_server *server)
{
	if (server->output_layout == NULL) {
		return;
	}

	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		struct ox_monitor_rule rule = monitor_rule_for(server, output->wlr_output->name);
		struct wlr_output_state state = {0};
		monitor_build_state(output->wlr_output, &rule, &state);
		if (!wlr_output_commit_state(output->wlr_output, &state)) {
			wlr_log(WLR_ERROR, "oxide: failed to apply monitor rule to %s", output->wlr_output->name);
			continue;
		}
		output_apply_rule_layout(output, &rule);
	}

	if (server->output_mode == OXIDE_MULTI_OUTPUT_MODE_LAST && wl_list_length(&server->outputs) > 1) {
		struct ox_output *keep = wl_container_of(server->outputs.next, keep, link);
		struct ox_output *other, *tmp;
		wl_list_for_each_safe (other, tmp, &server->outputs, link) {
			if (other != keep) {
				output_disable(other);
			}
		}
	}

	view_position_all(server);
	update_output_manager_config(server);
}

void
output_set_window_title(struct ox_output *output, const char *title)
{
	struct wlr_output *wlr_output = output->wlr_output;

	if (!wlr_output->enabled) {
		wlr_log(WLR_DEBUG, "Not setting window title for disabled output %s", wlr_output->name);
		return;
	}

	if (wlr_output_is_wl(wlr_output)) {
		wlr_wl_output_set_title(wlr_output, title);
#if WLR_HAS_X11_BACKEND
	} else if (wlr_output_is_x11(wlr_output)) {
		wlr_x11_output_set_title(wlr_output, title);
#endif
	}
}

static bool
output_config_apply(struct ox_server *server, struct wlr_output_configuration_v1 *config, bool test_only)
{
	bool ok = false;

	size_t states_len;
	struct wlr_backend_output_state *states = wlr_output_configuration_v1_build_state(config, &states_len);
	if (states == NULL) {
		return false;
	}

	struct wlr_output_swapchain_manager swapchain_manager;
	wlr_output_swapchain_manager_init(&swapchain_manager, server->backend);

	ok = wlr_output_swapchain_manager_prepare(&swapchain_manager, states, states_len);
	if (!ok || test_only) {
		goto out;
	}

	for (size_t i = 0; i < states_len; i++) {
		struct wlr_backend_output_state *backend_state = &states[i];
		struct ox_output *output = backend_state->output->data;

		struct wlr_swapchain *swapchain =
			wlr_output_swapchain_manager_get_swapchain(&swapchain_manager, backend_state->output);
		struct wlr_scene_output_state_options options = {
			.swapchain = swapchain,
		};
		struct wlr_output_state *state = &backend_state->base;
		if (!wlr_scene_output_build_state(output->scene_output, state, &options)) {
			ok = false;
			goto out;
		}
	}

	ok = wlr_backend_commit(server->backend, states, states_len);
	if (!ok) {
		goto out;
	}

	wlr_output_swapchain_manager_apply(&swapchain_manager);

	struct wlr_output_configuration_head_v1 *head;
	wl_list_for_each (head, &config->heads, link) {
		struct ox_output *output = head->state.output->data;

		if (head->state.enabled) {
			output_layout_add(output, head->state.x, head->state.y);
		} else {
			output_layout_remove(output);
		}
	}

out:
	wlr_output_swapchain_manager_finish(&swapchain_manager);
	for (size_t i = 0; i < states_len; i++) {
		wlr_output_state_finish(&states[i].base);
	}
	free(states);
	return ok;
}

void
handle_output_manager_apply(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, output_manager_apply);
	struct wlr_output_configuration_v1 *config = data;

	if (output_config_apply(server, config, false)) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}

	wlr_output_configuration_v1_destroy(config);
}

void
handle_output_manager_test(struct wl_listener *listener, void *data)
{
	struct ox_server *server = wl_container_of(listener, server, output_manager_test);
	struct wlr_output_configuration_v1 *config = data;

	if (output_config_apply(server, config, true)) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}

	wlr_output_configuration_v1_destroy(config);
}
