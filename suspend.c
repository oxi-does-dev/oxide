/*
 * Oxide: suspended windows.
 *
 * When the compositor exits (or reloads), every window of the session is
 * saved.  On the next start those saved windows come back as compositor-
 * drawn stand-ins on their workspace — a card with the app title — instead
 * of auto-launching everything.  Clicking a card or pressing Enter on the
 * focused one relaunches the app; the new window takes over the saved slot.
 *
 * The drawing is done with Cairo/Pango into a wlr_buffer owned by the
 * scene-graph (see ox_pixel_buffer below).
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <cairo/cairo.h>
#include <drm_fourcc.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "server.h"
#include "session.h"
#include "suspend.h"
#include "tile.h"

static const float suspend_color_focus[4] = {0.533f, 0.753f, 0.816f, 1.0f};  /* #88C0D0 */
static const float suspend_color_normal[4] = {0.298f, 0.337f, 0.416f, 1.0f}; /* #4C566A */

/* ── A wlr_buffer backed by cairo image data ───────────────────────────── */

struct ox_pixel_buffer {
	struct wlr_buffer base;
	cairo_surface_t *surface;
	unsigned char *data;
	size_t stride;
};

static void
pixel_buffer_destroy(struct wlr_buffer *buffer)
{
	struct ox_pixel_buffer *pixel = wl_container_of(buffer, pixel, base);
	if (pixel->surface != NULL) {
		cairo_surface_destroy(pixel->surface);
	}
	free(pixel);
}

static bool
pixel_buffer_begin_access(struct wlr_buffer *buffer, uint32_t flags, void **data, uint32_t *format,
			  size_t *stride)
{
	struct ox_pixel_buffer *pixel = wl_container_of(buffer, pixel, base);
	*data = pixel->data;
	*format = DRM_FORMAT_ARGB8888;
	*stride = pixel->stride;
	return true;
}

static void
pixel_buffer_end_access(struct wlr_buffer *buffer)
{
}

static const struct wlr_buffer_impl pixel_buffer_impl = {
	.destroy = pixel_buffer_destroy,
	.begin_data_ptr_access = pixel_buffer_begin_access,
	.end_data_ptr_access = pixel_buffer_end_access,
};

/* ── Card drawing ──────────────────────────────────────────────────────── */

static void
draw_centered(cairo_t *cr, const char *text, const char *font, const double color[3], int w, int center_y,
	      PangoEllipsizeMode ellipsize)
{
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *desc = pango_font_description_from_string(font);
	pango_layout_set_font_description(layout, desc);
	pango_font_description_free(desc);
	pango_layout_set_width(layout, (w - 32) * PANGO_SCALE);
	pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
	pango_layout_set_ellipsize(layout, ellipsize);
	pango_layout_set_text(layout, text, -1);

	int tw = 0, th = 0;
	pango_layout_get_pixel_size(layout, &tw, &th);
	cairo_set_source_rgb(cr, color[0], color[1], color[2]);
	cairo_move_to(cr, 16, center_y - th / 2);
	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);
}

static void
draw_card(struct ox_restore_entry *entry, cairo_surface_t *surface, int w, int h)
{
	cairo_t *cr = cairo_create(surface);

	/* Body. */
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgb(cr, 0.094, 0.110, 0.145);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	/* A subtle title strip, like the bar of a suspended window. */
	cairo_set_source_rgb(cr, 0.157, 0.180, 0.227);
	cairo_rectangle(cr, 0, 0, w, 36);
	cairo_fill(cr);

	/* Accent dot + app id in the strip. */
	cairo_set_source_rgb(cr, 0.533, 0.753, 0.816);
	cairo_arc(cr, 18, 18, 4, 0, 2.0 * 3.14159265358979323846);
	cairo_fill(cr);

	const char *app_id = entry->app_id[0] != '\0' ? entry->app_id : "application";
	const double strip_color[3] = {0.506, 0.631, 0.757};
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *desc = pango_font_description_from_string("Sans 9");
	pango_layout_set_font_description(layout, desc);
	pango_font_description_free(desc);
	pango_layout_set_width(layout, (w - 46) * PANGO_SCALE);
	pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	pango_layout_set_text(layout, app_id, -1);
	int tw = 0, th = 0;
	pango_layout_get_pixel_size(layout, &tw, &th);
	cairo_set_source_rgb(cr, strip_color[0], strip_color[1], strip_color[2]);
	cairo_move_to(cr, 30, (36 - th) / 2);
	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);

	const char *title = entry->title[0] != '\0' ? entry->title : app_id;
	const double title_color[3] = {0.925, 0.937, 0.957};
	const char *title_font = (w > 320 && h > 160) ? "Sans Bold 14" : "Sans Bold 11";
	draw_centered(cr, title, title_font, title_color, w, h / 2 - (h > 120 ? 8 : 0), PANGO_ELLIPSIZE_MIDDLE);

	if (h >= 120) {
		const double hint_color[3] = {0.533, 0.753, 0.816};
		draw_centered(cr, "Enter / клик — открыть", "Sans 9", hint_color, w, h - 22, PANGO_ELLIPSIZE_END);
	}

	cairo_destroy(cr);
}

/* ── Stand-in lifecycle ────────────────────────────────────────────────── */

static void
destroy_standin(struct ox_restore_entry *entry)
{
	if (entry->suspend_tree != NULL) {
		/* Destroys the border rect and the buffer (which releases the
		 * pixel buffer and its cairo surface). */
		wlr_scene_node_destroy(&entry->suspend_tree->node);
	}
	entry->suspend_tree = NULL;
	entry->suspend_buffer = NULL;
	entry->suspend_border = NULL;
}

static void
clamp_entry_box(struct ox_server *server, struct wlr_box *box)
{
	struct wlr_box usable = server->usable_box;
	if (usable.width <= 0 || usable.height <= 0) {
		usable = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 720};
	}

	if (box->width <= 0 || box->height <= 0) {
		box->width = usable.width * 2 / 3;
		box->height = usable.height * 2 / 3;
		box->x = usable.x + (usable.width - box->width) / 2;
		box->y = usable.y + (usable.height - box->height) / 2;
	}
	if (box->width > usable.width) {
		box->width = usable.width;
	}
	if (box->height > usable.height) {
		box->height = usable.height;
	}
	if (box->x < usable.x) {
		box->x = usable.x;
	}
	if (box->y < usable.y) {
		box->y = usable.y;
	}
	if (box->x + box->width > usable.x + usable.width) {
		box->x = usable.x + usable.width - box->width;
	}
	if (box->y + box->height > usable.y + usable.height) {
		box->y = usable.y + usable.height - box->height;
	}
}

static void
create_standin(struct ox_server *server, int index)
{
	struct ox_restore_entry *entry = &server->restore[index];
	if (entry->suspend_tree != NULL || server->suspend_tree == NULL) {
		return;
	}
	clamp_entry_box(server, &entry->box);
	int w = entry->box.width;
	int h = entry->box.height;
	if (w < 120) {
		w = 120;
	}
	if (h < 80) {
		h = 80;
	}

	entry->suspend_tree = wlr_scene_tree_create(server->suspend_tree);
	if (entry->suspend_tree == NULL) {
		return;
	}

	const int border = 2;
	entry->suspend_border =
		wlr_scene_rect_create(entry->suspend_tree, w + 2 * border, h + 2 * border, suspend_color_normal);
	if (entry->suspend_border != NULL) {
		wlr_scene_node_set_position(&entry->suspend_border->node, -border, -border);
	}

	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		wlr_scene_node_destroy(&entry->suspend_tree->node);
		entry->suspend_tree = NULL;
		entry->suspend_border = NULL;
		return;
	}
	draw_card(entry, surface, w, h);
	cairo_surface_flush(surface);

	struct ox_pixel_buffer *pixel = calloc(1, sizeof(*pixel));
	if (pixel == NULL) {
		cairo_surface_destroy(surface);
		wlr_scene_node_destroy(&entry->suspend_tree->node);
		entry->suspend_tree = NULL;
		entry->suspend_border = NULL;
		return;
	}
	pixel->surface = surface;
	pixel->data = cairo_image_surface_get_data(surface);
	pixel->stride = (size_t) cairo_image_surface_get_stride(surface);
	wlr_buffer_init(&pixel->base, &pixel_buffer_impl, w, h);

	entry->suspend_buffer = wlr_scene_buffer_create(entry->suspend_tree, &pixel->base);
	wlr_buffer_drop(&pixel->base);
	if (entry->suspend_buffer == NULL) {
		wlr_scene_node_destroy(&entry->suspend_tree->node);
		entry->suspend_tree = NULL;
		entry->suspend_border = NULL;
		return;
	}

	wlr_scene_node_set_enabled(&entry->suspend_tree->node, false);
}

void
suspend_destroy_all(struct ox_server *server)
{
	if (server->restore == NULL) {
		return;
	}
	for (int i = 0; i < server->restore_n; i++) {
		destroy_standin(&server->restore[i]);
	}
	server->suspend_focus = -1;
}

void
suspend_build_all(struct ox_server *server)
{
	suspend_destroy_all(server);
	if (server->restore == NULL || server->restore_n <= 0) {
		return;
	}

	int focus = -1;
	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->used) {
			continue;
		}
		create_standin(server, i);
		if (focus < 0 && entry->focused && !entry->launching) {
			focus = i;
		}
	}
	if (focus < 0) {
		for (int i = 0; i < server->restore_n; i++) {
			if (!server->restore[i].used && !server->restore[i].launching &&
			    server->restore[i].suspend_tree != NULL) {
				focus = i;
				break;
			}
		}
	}

	server->suspend_focus = focus;
	if (focus >= 0) {
		/* Start on the workspace the saved focus was on, even if it
		 * was not workspace 1. */
		server->workspace = server->restore[focus].workspace;
	}
	suspend_update(server);
}

void
suspend_update(struct ox_server *server)
{
	if (server->restore == NULL) {
		return;
	}

	bool have_focus = false;
	if (server->focused == NULL && server->suspend_focus >= 0 &&
	    server->suspend_focus < server->restore_n) {
		struct ox_restore_entry *e = &server->restore[server->suspend_focus];
		have_focus = !e->used && !e->launching && e->suspend_tree != NULL &&
			     e->workspace == server->workspace;
	}
	if (!have_focus && server->focused == NULL && !server->suspend_animating) {
		server->suspend_focus = -1;
		for (int i = 0; i < server->restore_n; i++) {
			struct ox_restore_entry *e = &server->restore[i];
			if (!e->used && !e->launching && e->suspend_tree != NULL &&
			    e->workspace == server->workspace) {
				server->suspend_focus = i;
				break;
			}
		}
	}

	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->suspend_tree == NULL) {
			continue;
		}
		/* Cards slide with their workspace during a switch.  Outside
		 * an animation only the current workspace is visible. */
		bool show = false;
		int dx = 0;
		if (!entry->used && !entry->launching) {
			if (server->anim_active) {
				if (entry->workspace == server->workspace ||
				    entry->workspace == server->anim_old_ws) {
					show = true;
					dx = tile_anim_dx(server, entry->workspace);
				}
			} else if (entry->workspace == server->workspace) {
				show = true;
			}
		}
		wlr_scene_node_set_enabled(&entry->suspend_tree->node, show);
		if (!show) {
			continue;
		}
		clamp_entry_box(server, &entry->box);
		wlr_scene_node_set_position(&entry->suspend_tree->node, entry->box.x + dx, entry->box.y);
		bool focused = server->focused == NULL && i == server->suspend_focus;
		if (entry->suspend_border != NULL) {
			wlr_scene_rect_set_color(entry->suspend_border,
						 focused ? suspend_color_focus : suspend_color_normal);
		}
	}
}

void
suspend_set_animating(struct ox_server *server, bool animating)
{
	server->suspend_animating = animating;
	suspend_update(server);
}

void
suspend_remove(struct ox_server *server, int index)
{
	if (server->restore == NULL || index < 0 || index >= server->restore_n) {
		return;
	}
	destroy_standin(&server->restore[index]);
	if (server->suspend_focus == index) {
		server->suspend_focus = -1;
	}
}

bool
suspend_has_focus(struct ox_server *server)
{
	if (server->anim_active || server->restore == NULL || server->suspend_focus < 0 ||
	    server->suspend_focus >= server->restore_n) {
		return false;
	}
	struct ox_restore_entry *entry = &server->restore[server->suspend_focus];
	return !entry->used && entry->suspend_tree != NULL && entry->workspace == server->workspace;
}

static void
launch_entry(struct ox_server *server, int index)
{
	struct ox_restore_entry *entry = &server->restore[index];
	if (entry->used || entry->launching) {
		return;
	}
	entry->launching = true;
	suspend_remove(server, index);
	session_spawn(server, entry->app_id);
}

bool
suspend_click(struct ox_server *server, double lx, double ly)
{
	if (server->restore == NULL || server->suspend_animating) {
		return false;
	}
	for (int i = server->restore_n - 1; i >= 0; i--) {
		struct ox_restore_entry *entry = &server->restore[i];
		if (entry->used || entry->launching || entry->suspend_tree == NULL ||
		    entry->workspace != server->workspace) {
			continue;
		}
		if (wlr_box_contains_point(&entry->box, lx, ly)) {
			launch_entry(server, i);
			return true;
		}
	}
	return false;
}

bool
suspend_activate(struct ox_server *server)
{
	if (server->focused != NULL || !suspend_has_focus(server)) {
		return false;
	}
	launch_entry(server, server->suspend_focus);
	return true;
}
