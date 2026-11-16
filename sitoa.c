/*
 * Oxide: Sitoa window model — the cassette.
 *
 * Windows are frames on a horizontal strip, each one the size of the
 * usable area, so neighbours never overlap.  Switching focus slides the
 * strip sideways; a new window opens as its own new frame and the strip
 * slides to it, like advancing a film.  Frames can be combined explicitly
 * (Super+Alt+Left/Right): windows sharing a frame are tiled side by side
 * inside it, and Super+Alt+Down splits one back out.
 *
 * Copyright (C) 2026
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <inttypes.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <strings.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "ipc.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "util.h"
#include "sitoa.h"

static struct wlr_box tiled_layout_box(struct ox_server *server,
				       struct ox_view *view,
				       const struct wlr_box *usable);
#include "view.h"
#include "xdg_shell.h"

#define STRIP_TICK_MS 16
#define STRIP_SPEED 0.22     /* easing per STRIP_TICK_MS */
/* Слайд полосы и обзорные переходы качаются из frame-колбэка выхода
 * (output.c → sitoa_anim_frame), по одному шагу на vblank; STRIP_TICK_MS
 * остаётся как временная база затухания. */
#define OVERVIEW_OPEN_MS 280 /* initial grid zoom-out */
#define OVERVIEW_HOVER_MS 150
#define OVERVIEW_CLOSE_MS 220
#define OVERVIEW_TICK_MS 16 /* общий тик анимаций сетки/перелётов */
#define OVERVIEW_STAGGER_MS 12
#define OVERVIEW_MARGIN 24   /* space around the thumbnail grid */
#define OVERVIEW_GAP 16      /* space between thumbnails */
#define OVERVIEW_OTHER_SCALE 0.90
#define ASSIGN_TIMEOUT_MS 2500

#define MOD_MASK (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT)

static struct ox_view *slot_owner(struct ox_server *server, uint32_t mods, uint32_t keycode);
static void overview_layout(struct ox_server *server);
static void overview_anim_cancel(struct ox_server *server);
static double now_ms(void);
static void anim_kick(struct ox_server *server);

/* The physical letter keys, for human-readable slot labels. */
static const uint32_t letter_keys[SITOA_SLOTS] = {
	KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J,
	KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T,
	KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
};

static const char *
key_name(uint32_t keycode)
{
	static char buf[16];

	switch (keycode) {
	case KEY_1: return "1";
	case KEY_2: return "2";
	case KEY_3: return "3";
	case KEY_4: return "4";
	case KEY_5: return "5";
	case KEY_6: return "6";
	case KEY_7: return "7";
	case KEY_8: return "8";
	case KEY_9: return "9";
	case KEY_0: return "0";
	case KEY_SPACE: return "Space";
	case KEY_ESC: return "Esc";
	case KEY_TAB: return "Tab";
	case KEY_ENTER: case KEY_KPENTER: return "Enter";
	case KEY_UP: return "Up";
	case KEY_DOWN: return "Down";
	case KEY_LEFT: return "Left";
	case KEY_RIGHT: return "Right";
	case KEY_HOME: return "Home";
	case KEY_END: return "End";
	case KEY_PAGEUP: return "PgUp";
	case KEY_PAGEDOWN: return "PgDn";
	}
	for (int i = 0; i < SITOA_SLOTS; i++) {
		if (letter_keys[i] == keycode) {
			buf[0] = (char) ('a' + i);
			buf[1] = '\0';
			return buf;
		}
	}
	snprintf(buf, sizeof(buf), "key%u", keycode);
	return buf;
}

void
sitoa_slot_label(struct ox_view *view, char *out, size_t len)
{
	if (out == NULL || len == 0) {
		return;
	}
	out[0] = '\0';
	if (view == NULL || view->slot == 0) {
		return;
	}

	char *p = out;
	const char *end = out + len;
	uint32_t mods = view->slot_mods;
	if ((mods & WLR_MODIFIER_LOGO) != 0)  p = stpcpy(p, "Super+");
	if ((mods & WLR_MODIFIER_CTRL) != 0)  p = stpcpy(p, "Ctrl+");
	if ((mods & WLR_MODIFIER_ALT) != 0)   p = stpcpy(p, "Alt+");
	if ((mods & WLR_MODIFIER_SHIFT) != 0) p = stpcpy(p, "Shift+");

	snprintf(p, (size_t) (end - p), "%s", key_name(view->slot));
}

/* The layer code keeps the usable area up to date; fall back to the full
 * output layout before any surface or output exists. */
void
sitoa_geometry(struct ox_server *server, struct wlr_box *usable, struct wlr_box *full)
{
	*usable = server->usable_box;
	if (usable->width <= 0 || usable->height <= 0) {
		wlr_output_layout_get_box(server->output_layout, NULL, usable);
	}
	if (usable->width <= 0 || usable->height <= 0) {
		*usable = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 720};
	}

	*full = *usable;
	wlr_output_layout_get_box(server->output_layout, NULL, full);
	if (full->width <= 0 || full->height <= 0) {
		*full = *usable;
	}
}

/* Scale every surface buffer inside a view (including subsurfaces and
 * popups) to |scale|; a scale of 1 restores the natural size. */
static void
apply_node_scale(struct wlr_scene_node *node, double scale, double opacity)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
		struct wlr_scene_surface *surface = wlr_scene_surface_try_from_buffer(buffer);
		if (surface != NULL) {
			int w = surface->surface->current.width;
			int h = surface->surface->current.height;
			if (scale < 0.999 && w > 0 && h > 0) {
				wlr_scene_buffer_set_dest_size(buffer, (int) lround(w * scale),
							       (int) lround(h * scale));
			} else {
				wlr_scene_buffer_set_dest_size(buffer, 0, 0);
			}
		}
		wlr_scene_buffer_set_opacity(buffer, (float) opacity);
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each (child, &tree->children, link) {
			apply_node_scale(child, scale, opacity);
		}
	}
}

bool
view_visible(struct ox_view *view)
{
	return view->on_stage && view->scene_tree != NULL && view_is_managed(view);
}

static int
count_views(struct ox_server *server)
{
	int count = 0;
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view)) {
			count++;
		}
	}
	return count;
}

static struct ox_view *
first_visible(struct ox_server *server)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view)) {
			return view;
		}
	}
	return NULL;
}

static struct ox_view *
current_view(struct ox_server *server)
{
	if (server->overview && server->overview_sel != NULL) {
		return server->overview_sel;
	}
	return server->focused;
}

/* ── Frames: windows sharing one frame are tiled inside it ─────────────── */

/* Views with the same frame_id form one frame.  Members are kept
 * contiguous on the strip, so frames can be walked by frame_id changes. */

int
frame_index(struct ox_server *server, struct ox_view *view)
{
	int idx = -1;
	uint32_t prev = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != prev) {
			idx++;
			prev = v->frame_id;
		}
		if (v == view) {
			return idx;
		}
	}
	return -1;
}

static int
frame_total(struct ox_server *server)
{
	int n = 0;
	uint32_t prev = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != prev) {
			n++;
			prev = v->frame_id;
		}
	}
	return n;
}

/* First member of the frame with index |target| in strip order. */
static struct ox_view *
frame_at(struct ox_server *server, int target)
{
	int idx = -1;
	uint32_t prev = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != prev) {
			idx++;
			prev = v->frame_id;
			if (idx == target) {
				return v;
			}
		}
	}
	return NULL;
}

static struct ox_view *
frame_last(struct ox_server *server, uint32_t id, struct ox_view *skip)
{
	struct ox_view *v, *last = NULL;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v != skip && v->frame_id == id) {
			last = v;
		}
	}
	return last;
}

static bool
view_tiled(struct ox_view *view)
{
	return view_visible(view) && !view->floating && !view->fullscreen;
}

static int
frame_tiled_count(struct ox_server *server, uint32_t id)
{
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == id && view_tiled(v)) {
			n++;
		}
	}
	return n;
}

static int
frame_visible_count(struct ox_server *server, uint32_t id)
{
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == id && view_visible(v)) {
			n++;
		}
	}
	return n;
}

static int
frame_visible_pos(struct ox_server *server, struct ox_view *view)
{
	int pos = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v == view) {
			return pos;
		}
		if (v->frame_id == view->frame_id && view_visible(v)) {
			pos++;
		}
	}
	return 0;
}

/* Cell of a tiled window inside its frame: members split the usable area
 * into equal columns.  A window alone in its frame gets the whole area. */
struct wlr_box
frame_cell(struct ox_server *server, struct ox_view *view, const struct wlr_box *usable)
{
	struct wlr_box cell = *usable;
	int n = frame_tiled_count(server, view->frame_id);
	if (n <= 1) {
		return cell;
	}
	/* Weighted columns: equal weights (1.0) give the old equal split,
	 * but a resize drag can skew the weights of two neighbours. */
	double total = 0.0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == view->frame_id && view_tiled(v)) {
			if (v->tile_weight <= 0.0) {
				v->tile_weight = 1.0;
			}
			total += v->tile_weight;
		}
	}
	if (total <= 0.0) {
		total = (double) n;
	}

	double before = 0.0;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id != view->frame_id || !view_tiled(v)) {
			continue;
		}
		if (v == view) {
			break;
		}
		before += v->tile_weight;
	}

	double after = before + view->tile_weight;
	cell.x = usable->x + (int) lround(usable->width * before / total);
	int x2 = usable->x + (int) lround(usable->width * after / total);
	cell.width = x2 - cell.x;
	if (cell.width < 1) {
		cell.width = 1;
	}
	return cell;
}

/* Scene position of frame |i| taking the strip scroll offset into account. */
int
frame_scene_x(struct ox_server *server, int i, const struct wlr_box *usable)
{
	return usable->x + (int) nearbyint((double) i * usable->width - server->strip_offset);
}

static void
reparent(struct ox_view *view, struct wlr_scene_tree *parent)
{
	if (view->scene_tree->node.parent != parent) {
		wlr_scene_node_reparent(&view->scene_tree->node, parent);
	}
}

/* Translate a view to its current place: fullscreen covers the output,
 * floating keeps its own box (the deliberate exception), everything else
 * rides the strip at full usable size.  With |configure| the client is
 * reconfigured too; animation ticks call it with false. */
static void
apply_view(struct ox_server *server, struct ox_view *view, bool configure)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	struct wlr_box box = usable;
	bool maximized = true;
	if (view->fullscreen) {
		box = full;
		maximized = false;
	} else if (view->floating) {
		box = view->float_box;
		maximized = false;
	} else {
		box = tiled_layout_box(server, view, &usable);
	}

	/* Флоат накрыл тайл целиком: прячем окно, пока не освободится
	 * место — никаких окон друг на друге. */
	if (!view->floating && !view->fullscreen &&
	    (box.width < 1 || box.height < 1)) {
		if (view->scene_tree != NULL) {
			wlr_scene_node_set_enabled(&view->scene_tree->node, false);
		}
		return;
	}

	if (configure && box.width > 0 && box.height > 0) {
		view_set_core(view, box.x, box.y, box.width, box.height, maximized);
	}

	struct wlr_scene_tree *parent =
		(view->fullscreen && view == server->focused) ? server->fullscreen_tree
		: (view->floating ? server->float_tree : server->window_tree);
	reparent(view, parent);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);

	if (view->fullscreen) {
		/* Фуллскрин тоже живёт в своём кадре: при слайде уезжает
		 * вместе с ним, а не висит поверх чужого экрана. */
		int fi = frame_index(server, view);
		if (fi >= 0) {
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, fi, &usable),
						    full.y);
		} else {
			wlr_scene_node_set_position(&view->scene_tree->node, full.x, full.y);
		}
	} else if (view->floating) {
		int fi = frame_index(server, view);
		if (fi >= 0) {
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, fi, &usable)
						    + view->float_box.x - usable.x,
						    view->float_box.y);
		} else {
			wlr_scene_node_set_position(&view->scene_tree->node,
						    view->float_box.x, view->float_box.y);
		}
	} else {
		int i = frame_index(server, view);
		int x = (i >= 0) ? frame_scene_x(server, i, &usable) : usable.x;
		x += box.x - usable.x;
		wlr_scene_node_set_position(&view->scene_tree->node, x, usable.y);
	}
	apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
	view->anim_cur_scale = 1.0;
}

void
sitoa_init(struct ox_server *server)
{
	wl_list_init(&server->strip);
	server->strip_offset = 0.0;
	server->strip_animating = false;
	server->strip_last_ms = 0.0;
	server->overview_animating = false;
	server->overview_anim_initial = false;
	server->overview_anim_initial = false;
	server->assign_armed = false;
	server->assign_view = NULL;
	server->assign_timer = NULL;
	server->focused = NULL;
	server->overview = false;
	server->overview_sel = NULL;
	server->overview_hover_target = NULL;
	server->axis_accum = 0.0;

	/* Layer-shell trees in stacking order around the strip tree. */
	server->layer_background_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_bottom_tree = wlr_scene_tree_create(&server->scene->tree);
	server->window_tree = wlr_scene_tree_create(&server->scene->tree);
	server->float_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_top_tree = wlr_scene_tree_create(&server->scene->tree);
	server->fullscreen_tree = wlr_scene_tree_create(&server->scene->tree);
	server->layer_overlay_tree = wlr_scene_tree_create(&server->scene->tree);
	if (server->layer_background_tree == NULL || server->layer_bottom_tree == NULL ||
	    server->window_tree == NULL || server->float_tree == NULL || server->layer_top_tree == NULL ||
	    server->fullscreen_tree == NULL || server->layer_overlay_tree == NULL) {
		wlr_log(WLR_ERROR, "Failed to create the scene trees");
	}
}

void
sitoa_destroy(struct ox_server *server)
{
	server->strip_animating = false;
	server->overview_animating = false;
	if (server->assign_timer != NULL) {
		wl_event_source_remove(server->assign_timer);
		server->assign_timer = NULL;
	}
	if (server->overview_timer != NULL) {
		wl_event_source_remove(server->overview_timer);
		server->overview_timer = NULL;
	}
	if (server->strip_timer != NULL) {
		wl_event_source_remove(server->strip_timer);
		server->strip_timer = NULL;
	}
}

/* The "parent" view this window was made transient for: children (OAuth
 * popups, dialogs) do not take a strip frame of their own. */
static struct ox_view *
sitoa_transient_parent(struct ox_server *server, struct ox_view *view)
{
	struct ox_view *p;
	wl_list_for_each(p, &server->views, link) {
		if (p == view || !p->on_stage) {
			continue;
		}
		if (view_is_transient_for(view, p)) {
			return p;
		}
	}
	return NULL;
}

/* ── No-overlap: окна не лежат друг на друге ─────────────────────────
 * Тайлы вырезают в себе место под флоаты (carve), флоаты расталкивают
 * друг друга и не покидают рабочую область своего кадра.  Фуллскрин —
 * осознанное исключение (он и должен всё накрывать), диалоги — тоже:
 * они живут НАД своим родителем по замыслу. */

static bool
rects_overlap(const struct wlr_box *a, const struct wlr_box *b)
{
	return a->x < b->x + b->width && b->x < a->x + a->width &&
	       a->y < b->y + b->height && b->y < a->y + a->height;
}

/* «Главный» флоат: не фуллскрин и не диалог (transient-ребёнок). */
static bool
is_main_float(struct ox_view *view)
{
	return view_visible(view) && view->floating && !view->fullscreen &&
	       sitoa_transient_parent(view->server, view) == NULL;
}

/* Боксы главных флоатов кадра |frame_id| — препятствия для тайлов. */
static int
frame_float_obstacles(struct ox_server *server, uint32_t frame_id,
		      struct wlr_box *out, int max)
{
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (!is_main_float(v) || v->frame_id != frame_id) {
			continue;
		}
		if (n >= max) {
			break;
		}
		out[n++] = v->float_box;
	}
	return n;
}

/* Самый большой прямоугольник внутри |cell|, не задевающий ни одного
 * препятствия: для каждого пересекающего obstacle пробуем четыре полосы
 * (слева/справа/сверху/снизу) и оставляем наибольшую свободную. */
static void
carve_free_rect(struct wlr_box *cell, const struct wlr_box *obs, int n)
{
	for (int i = 0; i < n && cell->width >= 1 && cell->height >= 1; i++) {
		if (!rects_overlap(cell, &obs[i])) {
			continue;
		}
		struct wlr_box cand[4];
		int rx = obs[i].x + obs[i].width;
		int by = obs[i].y + obs[i].height;
		cand[0] = *cell;
		cand[0].width = obs[i].x - cell->x;
		cand[1] = *cell;
		cand[1].x = rx;
		cand[1].width = cell->x + cell->width - rx;
		cand[2] = *cell;
		cand[2].height = obs[i].y - cell->y;
		cand[3] = *cell;
		cand[3].y = by;
		cand[3].height = cell->y + cell->height - by;

		struct wlr_box best = {0, 0, 0, 0};
		long best_area = 0;
		for (int k = 0; k < 4; k++) {
			if (cand[k].width < 1 || cand[k].height < 1) {
				continue;
			}
			bool free = true;
			for (int j = 0; j < n; j++) {
				if (rects_overlap(&cand[k], &obs[j])) {
					free = false;
					break;
				}
			}
			if (!free) {
				continue;
			}
			long area = (long) cand[k].width * cand[k].height;
			if (area > best_area) {
				best_area = area;
				best = cand[k];
			}
		}
		*cell = best;
	}
}

/* Реальный бокс тайла после выреза: равные колонки frame_cell минус
 * флоаты этого же кадра. */
static struct wlr_box
tiled_layout_box(struct ox_server *server, struct ox_view *view,
		 const struct wlr_box *usable)
{
	struct wlr_box box = frame_cell(server, view, usable);
	struct wlr_box obs[16];
	int n = frame_float_obstacles(server, view->frame_id, obs, 16);
	if (n > 0) {
		carve_free_rect(&box, obs, n);
	}
	return box;
}

static void
clamp_box(struct wlr_box *b, const struct wlr_box *usable)
{
	if (b->width > usable->width) {
		b->width = usable->width;
	}
	if (b->height > usable->height) {
		b->height = usable->height;
	}
	if (b->x < usable->x) {
		b->x = usable->x;
	}
	if (b->y < usable->y) {
		b->y = usable->y;
	}
	if (b->x + b->width > usable->x + usable->width) {
		b->x = usable->x + usable->width - b->width;
	}
	if (b->y + b->height > usable->y + usable->height) {
		b->y = usable->y + usable->height - b->height;
	}
}

static void
float_clamp(struct ox_view *view, const struct wlr_box *usable)
{
	clamp_box(&view->float_box, usable);
}

/* Уехать ровно за край |st| — по оси с меньшим сдвигом. */
static void
push_out_of(struct ox_view *mv, struct ox_view *st)
{
	int left = st->float_box.x - mv->float_box.width - mv->float_box.x;
	int right = st->float_box.x + st->float_box.width - mv->float_box.x;
	int up = st->float_box.y - mv->float_box.height - mv->float_box.y;
	int down = st->float_box.y + st->float_box.height - mv->float_box.y;
	int ax = (abs(left) <= abs(right)) ? left : right;
	int ay = (abs(up) <= abs(down)) ? up : down;
	if (abs(ax) <= abs(ay)) {
		mv->float_box.x += ax;
	} else {
		mv->float_box.y += ay;
	}
}

/* Расталкивание пересекающихся главных флоатов: уступает тот, что не
 * в фокусе (перетаскиваемый окно всегда на месте). */
static void
push_floats(struct ox_server *server)
{
	for (int pass = 0; pass < 8; pass++) {
		bool moved = false;
		struct ox_view *v;
		wl_list_for_each (v, &server->strip, strip_link) {
			if (!is_main_float(v)) {
				continue;
			}
			struct ox_view *o;
			wl_list_for_each (o, &server->strip, strip_link) {
				if (o == v || !is_main_float(o) ||
				    o->frame_id != v->frame_id) {
					continue;
				}
				if (!rects_overlap(&v->float_box, &o->float_box)) {
					continue;
				}
				struct ox_view *mv = (v == server->focused) ? o : v;
				struct ox_view *st = (mv == v) ? o : v;
				push_out_of(mv, st);
				moved = true;
				break;
			}
		}
		if (!moved) {
			break;
		}
	}
}

/* Центр бокса w×h над pcell, целиком внутри usable (диалог не должен
 * торчать краями за экран, даже если родительская ячейка узкая). */
static void
float_box_center(struct ox_view *view, const struct wlr_box *usable,
		 const struct wlr_box *pcell, int w, int h)
{
	int x = pcell->x + (pcell->width - w) / 2;
	int y = pcell->y + (pcell->height - h) / 2;
	if (x < usable->x) {
		x = usable->x;
	}
	if (y < usable->y) {
		y = usable->y;
	}
	if (x + w > usable->x + usable->width) {
		x = usable->x + usable->width - w;
	}
	if (y + h > usable->y + usable->height) {
		y = usable->y + usable->height - h;
	}
	view->float_box = (struct wlr_box){.x = x, .y = y, .width = w, .height = h};
}

/* Усыновление натурального размера плавающего окна: на карте геометрия
 * была пустой, теперь клиент закоммитил контент — принимаем его размер,
 * перецентрируемся над родителем и вписываемся в рабочую область. */
void
sitoa_float_adopt_natural(struct ox_view *view)
{
	struct ox_server *server = view->server;
	struct wlr_box usable, full, pcell;
	int w = 0, h = 0;

	if (!view->floating || !view->float_adopt) {
		return;
	}
	if (view->impl->get_geometry != NULL) {
		view->impl->get_geometry(view, &w, &h);
	}
	if (w <= 0 || h <= 0) {
		return; /* содержимого ещё нет */
	}
	sitoa_geometry(server, &usable, &full);

	if (w > usable.width * 9 / 10) {
		w = usable.width * 9 / 10;
	}
	if (h > usable.height * 9 / 10) {
		h = usable.height * 9 / 10;
	}

	struct ox_view *parent = sitoa_transient_parent(server, view);
	if (parent != NULL && parent != view) {
		pcell = parent->floating ? parent->float_box
					 : tiled_layout_box(server, parent, &usable);
	} else {
		pcell = usable;
	}

	view->float_adopt = false;
	float_box_center(view, &usable, &pcell, w, h);
	sitoa_place_view(view);
	if (view->scene_tree != NULL) {
		wlr_scene_node_raise_to_top(&view->scene_tree->node);
	}
}

/* «Всегда-плавающие» приложения (файловые менеджеры, пикеры и пр.):
 * по app-id они не претендуют на кадр ленты, хотя родителя не зовут. */
static const char *const FLOAT_APPS[] = {
	"thunar", "pcmanfm", "dolphin", "nautilus", "nemo", "caja",
	"zenity", "yad", "kdialog", "qpdfview", "evince", "xdg-desktop-portal-gtk",
};

static bool
should_float_app(const char *app_id)
{
	if (app_id == NULL) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(FLOAT_APPS) / sizeof(FLOAT_APPS[0]); i++) {
		if (strcasecmp(app_id, FLOAT_APPS[i]) == 0) {
			return true;
		}
	}
	return false;
}


void
sitoa_view_mapped(struct ox_view *view)
{
	struct ox_server *server = view->server;

	view->on_stage = true;
	if (view->scene_tree != NULL) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	}

	/* Live reload: окно из восстановленной сессии получает записанные
	 * float-бокс/слот/фокус. Плавающие уедут целиком, тайленые родятся
	 * в обычном потоке (только со слотом). */
	if (sitoa_restore_consume(view) && view->floating) {
		return;
	}

	/* Child windows (transient: OAuth popups, dialogs) don't claim a
	 * frame of their own — they are born floating, centered over the
	 * parent's frame, and stay out of the strip/combos. */
	struct ox_view *parent = sitoa_transient_parent(server, view);
	if (parent == NULL) {
		/* Нет родителя, но «всегда-плавающий» класс (Thunar и пр.):
		 * всплывает над текущей фокусной рамкой. */
		const char *app_id = ox_view_app_id(view);
		if (should_float_app(app_id) && server->focused != NULL) {
			parent = server->focused;
		}
	}
	if (parent != NULL) {
		struct wlr_box usable, full, pcell;
		int w = 0, h = 0;

		sitoa_geometry(server, &usable, &full);
		if (parent->floating) {
			pcell = parent->float_box;
		} else {
			pcell = tiled_layout_box(server, parent, &usable);
		}
		if (view->impl->get_geometry != NULL) {
			view->impl->get_geometry(view, &w, &h);
		}
		/* Геометрия ещё пустая (клиент коммитит контент после
		 * configure): ждём натуральный размер на первом коммите. */
		bool adopt = (w <= 0 || h <= 0);
		/* Natural size capped so the dialog never overflows. */
		if (w <= 0 || w > usable.width * 9 / 10) {
			w = usable.width / 2;
		}
		if (h <= 0 || h > usable.height * 9 / 10) {
			h = usable.height / 2;
		}
		view->floating = true;
		float_box_center(view, &usable, &pcell, w, h);
		wl_list_init(&view->strip_link);
		if (adopt) {
			/* Размер НЕ конфигурируем, только позиционируем —
			 * иначе fallback превращает диалог в пол-экрана. */
			view->float_adopt = true;
			apply_view(server, view, false);
		} else {
			sitoa_place_view(view);
		}
		return;
	}

	/* The new window opens as its own new frame at the end of the strip. */
	view->frame_id = ++server->next_frame_id;
	wl_list_init(&view->strip_link);
	wl_list_insert(server->strip.prev, &view->strip_link);

	/* Auto-assign a Super+<digit> combo: the frame number if it is
	 * still free, otherwise the first free digit. */
	int idx = frame_index(server, view);
	uint32_t chosen = 0;
	uint32_t preferred = (idx >= 0 && idx < 9) ? KEY_1 + (uint32_t) idx : 0;
	if (preferred != 0 && slot_owner(server, WLR_MODIFIER_LOGO, preferred) == NULL) {
		chosen = preferred;
	} else {
		for (int d = 0; d < 9; d++) {
			uint32_t key = KEY_1 + (uint32_t) d;
			if (slot_owner(server, WLR_MODIFIER_LOGO, key) == NULL) {
				chosen = key;
				break;
			}
		}
	}
	if (chosen != 0 && view->slot == 0 && view->slot_mods == 0) {
		view->slot = (int) chosen;
		view->slot_mods = WLR_MODIFIER_LOGO;
		view->slot_auto = true;
	}

	sitoa_place_view(view);
}

void
sitoa_place_view(struct ox_view *view)
{
	struct ox_server *server = view->server;
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	struct wlr_box box = usable;
	bool maximized = true;
	if (view->fullscreen) {
		box = full;
		maximized = false;
	} else if (view->floating) {
		box = view->float_box;
		maximized = false;
	} else {
		box = tiled_layout_box(server, view, &usable);
	}
	if (box.width <= 0 || box.height <= 0) {
		/* Полностью накрыт флоатом — прячем (см. apply_view). */
		if (view->scene_tree != NULL && !view->floating && !view->fullscreen) {
			wlr_scene_node_set_enabled(&view->scene_tree->node, false);
		}
		return;
	}

	view_set_core(view, box.x, box.y, box.width, box.height, maximized);
	if (view->scene_tree != NULL) {
		if (view->fullscreen) {
			/* В свой кадр и на слайде (см. apply_view). */
			int fi = frame_index(server, view);
			if (fi >= 0) {
				wlr_scene_node_set_position(&view->scene_tree->node,
							    frame_scene_x(server, fi, &usable),
							    box.y);
			} else {
				wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
			}
		} else if (view->floating) {
			/* Флоат живёт в координатах СВОЕГО фрейма: уезжает и
			 * появляется вместе со стрипом, а не торчит поверх
			 * чужого экрана (hotbar Minecraft над kitty и пр.). */
			int fi = frame_index(server, view);
			if (fi >= 0) {
				wlr_scene_node_set_position(&view->scene_tree->node,
							    frame_scene_x(server, fi, &usable)
							    + box.x - usable.x,
							    box.y);
			} else {
				wlr_scene_node_set_position(&view->scene_tree->node,
							    box.x, box.y);
			}
		} else {
			/* On the initial commit the view is not on the strip
			 * yet; it will become the last frame. */
			int i = frame_index(server, view);
			if (i < 0) {
				i = frame_total(server);
			}
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, i, &usable) + box.x - usable.x,
						    usable.y);
		}
		apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
		view->anim_cur_scale = 1.0;
	}
}

/* ── The strip slide ───────────────────────────────────────────────────── */

/* Wake idle outputs so the frame-callback-driven animations start
 * immediately instead of waiting for another event. */
static void
anim_kick(struct ox_server *server)
{
	struct ox_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		if (output->wlr_output->enabled) {
			wlr_output_schedule_frame(output->wlr_output);
		}
	}
}

/* Один шаг слайда.  Возвращает true, пока анимация не доехала.  Вызывается
 * с частотой кадров монитора (через sitoa_anim_frame), затухание
 * нормализовано по dt, чтобы скорость не зависела от Гц. */
static bool
strip_step(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	int idx = frame_index(server, server->focused);
	double target = (idx > 0) ? (double) idx * usable.width : 0.0;

	double dt;
	if (server->strip_last_ms <= 0.0) {
		server->strip_last_ms = now_ms();
		dt = STRIP_TICK_MS;
	} else {
		double now = now_ms();
		if (now <= server->strip_last_ms) {
			now = server->strip_last_ms + 0.1;
		}
		dt = now - server->strip_last_ms;
		server->strip_last_ms = now;
	}
	double f = 1.0 - pow(1.0 - STRIP_SPEED, dt / STRIP_TICK_MS);

	if (fabs(target - server->strip_offset) < 1.0) {
		server->strip_offset = target;
	} else {
		server->strip_offset += (target - server->strip_offset) * f;
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}
		int i = frame_index(server, view);
		if (i < 0) {
			continue;
		}
		if (view->fullscreen) {
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, i, &usable),
						    full.y);
		} else if (view->floating) {
			/* Флоат тоже ездит со своим фреймом (см. place_view). */
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, i, &usable)
						    + view->float_box.x - usable.x,
						    view->float_box.y);
		} else {
			struct wlr_box cell = tiled_layout_box(server, view, &usable);
			wlr_scene_node_set_position(&view->scene_tree->node,
						    frame_scene_x(server, i, &usable) + cell.x - usable.x,
						    usable.y);
		}
	}

	if (idx >= 0 && fabs(target - server->strip_offset) < 1.0) {
		server->strip_offset = target;
		wlr_log(WLR_DEBUG, "sitoa: slide settled at %.0f (frame %d)", server->strip_offset, idx);
		return false; /* settled */
	}
	return true;
}

/* Тик слайда на event-loop таймере: 60 Гц, пока анимация не доедет. */
static int
strip_tick(void *data)
{
	struct ox_server *server = data;
	if (!server->strip_animating) {
		return 0;
	}
	if (strip_step(server)) {
		wl_event_source_timer_update(server->strip_timer, STRIP_TICK_MS);
	} else {
		server->strip_animating = false;
		wl_event_source_timer_update(server->strip_timer, 0);
	}
	return 0;
}

static void
strip_timer_start(struct ox_server *server)
{
	if (server->strip_timer == NULL) {
		struct wl_event_loop *loop =
			wl_display_get_event_loop(server->wl_display);
		server->strip_timer =
			wl_event_loop_add_timer(loop, strip_tick, server);
	}
	if (server->strip_timer != NULL) {
		wl_event_source_timer_update(server->strip_timer, STRIP_TICK_MS);
	} else {
		/* Без таймера анимация невозможна — прыгаем на цель сразу. */
		strip_step(server);
		server->strip_animating = false;
	}
}

static void
strip_slide_start(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);
	int idx = frame_index(server, server->focused);
	double target = (idx > 0) ? (double) idx * usable.width : 0.0;

	if (idx < 0 || fabs(target - server->strip_offset) < 0.5) {
		return;
	}

	if (!server->strip_animating) {
		server->strip_last_ms = 0.0; /* заново запускаем часы затухания */
	}
	server->strip_animating = true;
	anim_kick(server);
	strip_timer_start(server);
}

/* ── Assignments (Super+Alt+Z → combo) ─────────────────────────────────── */

static bool
slot_own(struct ox_view *view, uint32_t mods, uint32_t keycode)
{
	return view->slot != 0 && view->slot == (int) keycode && view->slot_mods == mods;
}

static struct ox_view *
slot_owner(struct ox_server *server, uint32_t mods, uint32_t keycode)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (slot_own(view, mods, keycode)) {
			return view;
		}
	}
	return NULL;
}

/* The window that represents a frame in the auto Super+1..9 numbering:
 * the first member that does not keep a manually assigned combo. */
static struct ox_view *
frame_rep(struct ox_server *server, uint32_t id)
{
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view->frame_id != id) {
			continue;
		}
		if (view->slot != 0 && !view->slot_auto) {
			continue;
		}
		return view;
	}
	return NULL;
}

void
sitoa_strip_renumber(struct ox_server *server)
{
	/* Auto combos are always derived from the current frame order: drop
	 * them all, then give each frame the digit of its position.  Windows
	 * with manual combos keep those, and frames whose members all have
	 * manual combos simply get no auto digit. */
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view->slot_auto) {
			view->slot = 0;
			view->slot_mods = 0;
			view->slot_auto = false;
		}
	}

	int idx = -1;
	uint32_t prev = 0;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view->frame_id == prev) {
			continue;
		}
		prev = view->frame_id;
		idx++;
		if (idx >= 9) {
			continue;
		}
		uint32_t key = KEY_1 + (uint32_t) idx;
		if (slot_owner(server, WLR_MODIFIER_LOGO, key) != NULL) {
			continue;
		}
		struct ox_view *rep = frame_rep(server, view->frame_id);
		if (rep != NULL) {
			rep->slot = (int) key;
			rep->slot_mods = WLR_MODIFIER_LOGO;
			rep->slot_auto = true;
		}
	}
}

/* Called by view_unmap: the frame leaves the strip at once. */
void
sitoa_view_unmapped(struct ox_view *view)
{
	wl_list_remove(&view->strip_link);
	wl_list_init(&view->strip_link);
	sitoa_strip_renumber(view->server);
}

void
sitoa_disarm_assignment(struct ox_server *server, const char *signal_word)
{
	if (!server->assign_armed) {
		return;
	}
	server->assign_armed = false;
	server->assign_view = NULL;
	if (signal_word != NULL) {
		ox_signal(signal_word);
		if (strcmp(signal_word, "assigned") == 0) {
			sitoa_arrange(server); /* broadcasts the new slot state */
		} else {
			ipc_broadcast(server);
		}
	}
}

static int
assign_timeout(void *data)
{
	sitoa_disarm_assignment((struct ox_server *) data, "assign-off");
	return 0;
}

void
sitoa_arm_assignment(struct ox_server *server)
{
	if (server->assign_armed) {
		/* The chord pressed again cancels the mode. */
		sitoa_disarm_assignment(server, "assign-off");
		return;
	}
	if (current_view(server) == NULL) {
		return;
	}

	server->assign_armed = true;
	server->assign_view = current_view(server);

	if (server->assign_timer == NULL) {
		struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
		server->assign_timer = wl_event_loop_add_timer(loop, assign_timeout, server);
	} else {
		wl_event_source_timer_update(server->assign_timer, ASSIGN_TIMEOUT_MS);
	}

	ox_signal("assign");
	ipc_broadcast(server);
	wlr_log(WLR_INFO, "assign: armed — press a combo (Escape or the chord cancels)");
}

bool
sitoa_assign_key(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	if (!server->assign_armed) {
		return false;
	}

	/* Modifier-only presses must neither cancel nor get assigned.  Caps
	 * Lock switches the layout in this setup, so ignore it too. */
	switch (keycode) {
	case KEY_LEFTCTRL: case KEY_RIGHTCTRL:
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT:
	case KEY_LEFTALT: case KEY_RIGHTALT:
	case KEY_LEFTMETA: case KEY_RIGHTMETA:
	case KEY_CAPSLOCK:
		return true;
	}

	uint32_t mods = modifiers & MOD_MASK;

	if (keycode == KEY_ESC) {
		sitoa_disarm_assignment(server, "assign-off");
		return true;
	}
	if (keycode == KEY_Z && mods == (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT)) {
		/* The arm chord toggles the mode off. */
		sitoa_disarm_assignment(server, "assign-off");
		return true;
	}
	if ((mods & WLR_MODIFIER_LOGO) == 0) {
		/* Bare key press: leave the mode silently and forward the key. */
		sitoa_disarm_assignment(server, "assign-off");
		return false;
	}

	struct ox_view *view = server->assign_view;
	if (view == NULL || !view_visible(view)) {
		sitoa_disarm_assignment(server, "assign-off");
		return true;
	}

	struct ox_view *owner = slot_owner(server, mods, keycode);
	if (owner != NULL && owner != view) {
		owner->slot = 0;
		owner->slot_auto = false;
	}
	view->slot = (int) keycode;
	view->slot_mods = mods;
	view->slot_auto = false;

	char label[64];
	sitoa_slot_label(view, label, sizeof(label));
	wlr_log(WLR_INFO, "assign: window %u bound to %s", view->id, label);

	sitoa_disarm_assignment(server, "assigned");
	return true;
}

bool
sitoa_slot_press(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	uint32_t mods = modifiers & MOD_MASK;
	if (mods == 0) {
		return false;
	}
	if (keycode == KEY_Z && mods == (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT)) {
		return false; /* the arm chord always wins */
	}

	struct ox_view *owner = slot_owner(server, mods, keycode);
	if (owner == NULL) {
		return false;
	}

	if (owner == server->focused) {
		/* The window's own combo unbinds it. */
		owner->slot = 0;
		owner->slot_auto = false;
		wlr_log(WLR_INFO, "assign: cleared %s", key_name(keycode));
		sitoa_arrange(server);
		return true;
	}

	if (server->overview) {
		server->overview = false;
		server->overview_sel = NULL;
		server->overview_hover_target = NULL;
	}
	seat_set_focus(server->seat, owner);
	sitoa_arrange(server);
	return true;
}

/* ── Layout and focus ──────────────────────────────────────────────────── */

void
sitoa_arrange(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);
	server->usable_box = usable;

	/* Any normal relayout supersedes a running overview transition. */
	if (!server->overview) {
		overview_anim_cancel(server);
	}

	if (server->overview) {
		overview_layout(server);
		ipc_broadcast(server);
		return;
	}

	/* An armed window that is gone or no longer in focus cancels the
	 * mode; nobody wants to assign a combo to a surprise target. */
	if (server->assign_armed) {
		struct ox_view *v = server->assign_view;
		bool on_target = v != NULL && view_visible(v) &&
			(server->overview ? v == server->overview_sel : v == server->focused);
		if (!on_target) {
			sitoa_disarm_assignment(server, "assign-off");
		}
	}

	/* ── No-overlap: флоаты не лежат на других окнах ──────────────
	 * Сначала расталкиваем пересекающиеся флоаты (уступает тот, что
	 * не в фокусе), затем прячем каждый в рабочую область кадра. */
	if (!server->overview) {
		push_floats(server);
		struct ox_view *fv;
		wl_list_for_each (fv, &server->strip, strip_link) {
			if (is_main_float(fv)) {
				float_clamp(fv, &usable);
			}
		}
	}

	/* Диалоги следуют за родителем: плавающее окно с transient-родителем
	 * перецентрируется над его текущей ячейкой (размер не трогаем). */
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		struct ox_view *parent;
		if (!view_visible(view) || !view->floating || view->float_adopt) {
			continue;
		}
		parent = sitoa_transient_parent(server, view);
		if (parent == NULL || parent == view) {
			continue;
		}
		struct wlr_box pcell = parent->floating
			? parent->float_box
			: tiled_layout_box(server, parent, &usable);
		float_box_center(view, &usable, &pcell,
				 view->float_box.width, view->float_box.height);
	}

	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}
		apply_view(server, view, true);
	}

	/* In-strip frames never overlap; floating windows go above them. */
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view) && !view->floating && !view->fullscreen) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}
	wl_list_for_each (view, &server->strip, strip_link) {
		if (view_visible(view) && view->floating) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}

	strip_slide_start(server);

	wlr_log(WLR_DEBUG, "sitoa: offset %.0f, usable %dx%d at %d,%d",
		server->strip_offset, usable.width, usable.height, usable.x, usable.y);
	ipc_broadcast(server);
}

void
sitoa_focus(struct ox_server *server, struct ox_view *view)
{
	if (view == NULL) {
		return;
	}

	/* Страховка: если окно ещё не знает про список — подготовим
	 * линк, чтобы wl_list_remove не уронил композитор. */
	if (view->link.prev == NULL || view->link.next == NULL) {
		wl_list_init(&view->link);
	}

	if (server->views.next != &view->link) {
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
	}
	server->focused = view;
	sitoa_arrange(server);
}

void
sitoa_cycle(struct ox_server *server, int dir)
{
	if (server->overview) {
		sitoa_overview_move(server, dir > 0 ? 1 : -1, 0);
		return;
	}

	if (count_views(server) == 0) {
		return;
	}

	struct wl_list *cur = (server->focused != NULL) ? &server->focused->strip_link : &server->strip;
	for (int guard = 0; guard < count_views(server) + 1; guard++) {
		struct wl_list *link = (dir >= 0) ? cur->next : cur->prev;
		if (link == &server->strip) {
			link = (dir >= 0) ? server->strip.next : server->strip.prev;
		}
		if (link == &server->strip) {
			return;
		}
		struct ox_view *candidate = wl_container_of(link, candidate, strip_link);
		cur = link;
		if (candidate == server->focused) {
			continue;
		}
		if (view_visible(candidate)) {
			seat_set_focus(server->seat, candidate);
			return;
		}
	}
}

/* ── Window states ─────────────────────────────────────────────────────── */

void
sitoa_toggle_floating(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_is_managed(view)) {
		return;
	}

	if (view->floating) {
		view->floating = false;
	} else {
		if (view->fullscreen) {
			view_set_fullscreen(view, false);
		}
		int w = view->conf_w > 0 ? view->conf_w : server->usable_box.width;
		int h = view->conf_h > 0 ? view->conf_h : server->usable_box.height;
		struct wlr_box usable, full;
		sitoa_geometry(server, &usable, &full);
		int x = usable.x + (usable.width - w) / 2;
		int y = usable.y + (usable.height - h) / 2;
		view->floating = true;
		view->float_box = (struct wlr_box){.x = x, .y = y, .width = w, .height = h};
	}
	sitoa_arrange(server);
}

void
sitoa_toggle_fullscreen(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	view_set_fullscreen(view, !view->fullscreen);
}

/* Super+C на флоате: центрируем его — или пару с ближайшим соседом-флоатом
 * целиком (взаимное расположение сохраняется), если вместе они влезают в
 * рабочую область.  Не влезает — центрируем только сфокусированный. */
static void
sitoa_center_float_or_pair(struct ox_server *server, struct ox_view *view)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	struct ox_view *mate = NULL;
	long best = 0;
	struct ox_view *o;
	wl_list_for_each (o, &server->strip, strip_link) {
		if (o == view || !is_main_float(o) || o->frame_id != view->frame_id) {
			continue;
		}
		long dx = (o->float_box.x + o->float_box.width / 2) -
			  (view->float_box.x + view->float_box.width / 2);
		long dy = (o->float_box.y + o->float_box.height / 2) -
			  (view->float_box.y + view->float_box.height / 2);
		long d = dx * dx + dy * dy;
		if (mate == NULL || d < best) {
			mate = o;
			best = d;
		}
	}

	if (mate != NULL) {
		struct wlr_box grp = view->float_box;
		if (mate->float_box.x < grp.x) {
			grp.width += grp.x - mate->float_box.x;
			grp.x = mate->float_box.x;
		}
		if (mate->float_box.x + mate->float_box.width > grp.x + grp.width) {
			grp.width = mate->float_box.x + mate->float_box.width - grp.x;
		}
		if (mate->float_box.y < grp.y) {
			grp.height += grp.y - mate->float_box.y;
			grp.y = mate->float_box.y;
		}
		if (mate->float_box.y + mate->float_box.height > grp.y + grp.height) {
			grp.height = mate->float_box.y + mate->float_box.height - grp.y;
		}
		if (grp.width <= usable.width && grp.height <= usable.height) {
			int tx = usable.x + (usable.width - grp.width) / 2 - grp.x;
			int ty = usable.y + (usable.height - grp.height) / 2 - grp.y;
			view->float_box.x += tx;
			view->float_box.y += ty;
			mate->float_box.x += tx;
			mate->float_box.y += ty;
			sitoa_arrange(server);
			return;
		}
	}

	/* Одиночный фолбэк: центрируем только сфокусированный флоат. */
	float_box_center(view, &usable, &usable,
			 view->float_box.width, view->float_box.height);
	sitoa_arrange(server);
}

void
sitoa_maximize(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_is_managed(view)) {
		return;
	}
	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	if (view->floating) {
		/* Флоат: центр (соло или пара), а не «обратно в кадр» —
		 * снятие флоата живёт на Super+Alt+Space. */
		sitoa_center_float_or_pair(server, view);
		return;
	}
	view->floating = false; /* back into its strip frame */
	sitoa_arrange(server);
}

/* ── Combining frames ──────────────────────────────────────────────────── */

/* Dock |view| into the frame |frame_id|: its windows end up tiled next to
 * the view.  Floating/fullscreen views are dropped back to tiled first. */
static bool
merge_into_frame(struct ox_server *server, struct ox_view *view, uint32_t frame_id)
{
	if (view == NULL || !view_visible(view) || frame_id == 0) {
		return false;
	}
	if (view->frame_id == frame_id) {
		return false; /* already in that frame */
	}

	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	view->floating = false;
	view->frame_id = frame_id;

	/* Keep the members of a frame contiguous on the strip: park the
	 * moved view after the last window of its new frame. */
	struct ox_view *last = frame_last(server, frame_id, view);
	if (last != NULL) {
		wl_list_remove(&view->strip_link);
		wl_list_insert(&last->strip_link, &view->strip_link);
	}

	sitoa_strip_renumber(server);
	seat_set_focus(server->seat, view);
	sitoa_arrange(server);
	return true;
}

bool
sitoa_merge(struct ox_server *server, int dir)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_visible(view)) {
		return false;
	}

	int idx = frame_index(server, view);
	if (idx < 0) {
		return false;
	}
	struct ox_view *neighbour = frame_at(server, idx + dir);
	if (neighbour == NULL || neighbour->frame_id == view->frame_id) {
		return false; /* no frame in that direction */
	}

	if (!merge_into_frame(server, view, neighbour->frame_id)) {
		return false;
	}
	wlr_log(WLR_INFO, "sitoa: window %u merged into the frame on the %s",
		view->id, dir < 0 ? "left" : "right");
	return true;
}

bool
sitoa_move_to_slot(struct ox_server *server, uint32_t keycode, uint32_t modifiers)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_visible(view)) {
		return false;
	}

	/* Super+Alt+<combo> targets the window bound to Super+<combo>. */
	uint32_t mods = (modifiers & MOD_MASK) & ~(uint32_t) WLR_MODIFIER_ALT;
	if ((mods & WLR_MODIFIER_LOGO) == 0) {
		return false;
	}

	struct ox_view *target = slot_owner(server, mods, keycode);
	if (target == NULL) {
		return false;
	}
	if (target == view || target->floating || target->fullscreen) {
		return true; /* nothing sensible to merge into */
	}
	if (target->frame_id == view->frame_id) {
		return true; /* already sharing that frame */
	}
	if (!merge_into_frame(server, view, target->frame_id)) {
		return true;
	}

	char label[64];
	sitoa_slot_label(target, label, sizeof(label));
	wlr_log(WLR_INFO, "sitoa: window %u moved into the %s frame", view->id, label);
	return true;
}

bool
sitoa_unmerge(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view == NULL || !view_visible(view) || view->floating || view->fullscreen) {
		return false;
	}

	uint32_t old_id = view->frame_id;
	int members = 0;
	struct ox_view *v;
	wl_list_for_each (v, &server->strip, strip_link) {
		if (v->frame_id == old_id) {
			members++;
		}
	}
	if (members <= 1) {
		return false; /* already alone in its frame */
	}

	view->frame_id = ++server->next_frame_id;

	/* The new frame takes the place right after the old one. */
	struct ox_view *last = frame_last(server, old_id, view);
	wl_list_remove(&view->strip_link);
	if (last != NULL) {
		wl_list_insert(&last->strip_link, &view->strip_link);
	} else {
		wl_list_insert(server->strip.prev, &view->strip_link);
	}

	sitoa_strip_renumber(server);
	seat_set_focus(server->seat, view);
	sitoa_arrange(server);
	wlr_log(WLR_INFO, "sitoa: window %u split out of its frame", view->id);
	return true;
}

int
sitoa_frame_number(struct ox_view *view)
{
	if (view == NULL || view->server == NULL) {
		return -1;
	}
	return frame_index(view->server, view);
}

int
sitoa_frame_size(struct ox_view *view)
{
	if (view == NULL || view->server == NULL) {
		return 0;
	}
	int n = 0;
	struct ox_view *v;
	wl_list_for_each (v, &view->server->strip, strip_link) {
		if (v->frame_id == view->frame_id) {
			n++;
		}
	}
	return n;
}

void
sitoa_close_current(struct ox_server *server)
{
	struct ox_view *view = current_view(server);
	if (view != NULL && view_is_managed(view)) {
		view->impl->close(view);
	}
}

/* ── Overview grid ─────────────────────────────────────────────────────── */

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec * 1000.0 + (double) ts.tv_nsec / 1000000.0;
}

static double
ease_out_cubic(double t)
{
	if (t <= 0.0) {
		return 0.0;
	}
	if (t >= 1.0) {
		return 1.0;
	}
	double f = 1.0 - t;
	return 1.0 - f * f * f;
}

static int
overview_anim_tick(void *data)
{
	struct ox_server *server = data;
	double now = now_ms();
	bool any = false;

	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view->animating || view->scene_tree == NULL) {
			continue;
		}

		double t = (now - view->anim_start_ms) / view->anim_duration_ms;
		if (t < 0.0) {
			t = 0.0;
		} else if (t > 1.0) {
			t = 1.0;
		}
		double eased = ease_out_cubic(t);
		int x = (int) lround(view->anim_from_x + (view->anim_to_x - view->anim_from_x) * eased);
		int y = (int) lround(view->anim_from_y + (view->anim_to_y - view->anim_from_y) * eased);
		double scale = view->anim_from_scale +
			       (view->anim_to_scale - view->anim_from_scale) * eased;

		wlr_scene_node_set_position(&view->scene_tree->node, x, y);
		view->anim_cur_scale = scale;
		apply_node_scale(&view->scene_tree->node, scale, 1.0);

		if (t >= 1.0) {
			view->animating = false;
		} else {
			any = true;
		}
	}

	server->overview_animating = any;
	if (any && server->overview_timer != NULL) {
		wl_event_source_timer_update(server->overview_timer, OVERVIEW_TICK_MS);
	}
	return 0;
}

static bool
overview_anim_ensure_timer(struct ox_server *server)
{
	if (server->overview_timer != NULL) {
		return true;
	}
	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
	server->overview_timer = wl_event_loop_add_timer(loop, overview_anim_tick, server);
	return server->overview_timer != NULL;
}

/* Animate a view from its current scene position/scale to a target.  The
 * caller supplies the stagger; all views share one 60 Hz timer. */
static void
view_anim_start(struct ox_view *view, int to_x, int to_y, double to_scale,
		double duration_ms, double delay_ms)
{
	if (view == NULL || view->scene_tree == NULL) {
		return;
	}
	struct ox_server *server = view->server;

	view->anim_from_x = view->scene_tree->node.x;
	view->anim_from_y = view->scene_tree->node.y;
	view->anim_from_scale = view->anim_cur_scale;
	view->anim_to_x = to_x;
	view->anim_to_y = to_y;
	view->anim_to_scale = to_scale;
	view->anim_start_ms = now_ms() + delay_ms;
	view->anim_duration_ms = duration_ms > 1.0 ? duration_ms : 1.0;
	view->animating = true;

	if (!overview_anim_ensure_timer(server)) {
		/* Without a timer, a half-applied transition would be worse
		 * than no transition at all. */
		view->animating = false;
		wlr_scene_node_set_position(&view->scene_tree->node, to_x, to_y);
		view->anim_cur_scale = to_scale;
		apply_node_scale(&view->scene_tree->node, to_scale, 1.0);
		return;
	}

	server->overview_animating = true;
	wl_event_source_timer_update(server->overview_timer, OVERVIEW_TICK_MS);
}

static void
overview_anim_cancel(struct ox_server *server)
{
	if (server == NULL) {
		return;
	}
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		view->animating = false;
	}
	server->overview_animating = false;
	if (server->overview_timer != NULL) {
		wl_event_source_timer_update(server->overview_timer, 0);
	}
}

bool
sitoa_overview_active(struct ox_server *server)
{
	return server->overview;
}

void
sitoa_overview_toggle(struct ox_server *server)
{
	if (server->overview) {
		sitoa_overview_close(server, false);
		return;
	}
	if (count_views(server) == 0) {
		return;
	}

	/* A rapid Super+W while the close transition is still running
	 * should reverse from the current visual state, not snap first. */
	overview_anim_cancel(server);

	server->overview = true;
	server->overview_anim_initial = true;
	server->overview_sel = server->focused;
	if (server->overview_sel == NULL || !view_visible(server->overview_sel)) {
		server->overview_sel = first_visible(server);
	}

	/* Hover-activation: the origin thumbnail is captured on the first
	 * pointer motion after the grid opens (see process_cursor_motion), so
	 * the grid never closes the instant it appears. */
	server->overview_hover_target = NULL;

	/* Thumbnails do not get clicks forwarded to them. */
	wlr_seat_pointer_clear_focus(server->seat->seat);

	/* Слайд стрипа на время сетки — стоп: тик переставлял ноды
	 * поверх grid-раскладки (дёрганье, «пропавшие» окна). */
	if (server->strip_timer != NULL) {
		wl_event_source_timer_update(server->strip_timer, 0);
	}
	server->strip_animating = false;

	wlr_log(WLR_INFO, "overview: on");
	sitoa_arrange(server);
}

void
sitoa_overview_hover(struct ox_server *server, struct ox_view *view)
{
	if (!server->overview) {
		return;
	}
	if (view == NULL) {
		/* Back on the background: the previously hovered thumbnail
		 * shrinks back to its small size. */
		if (server->overview_hover_target != NULL) {
			server->overview_hover_target = NULL;
			overview_layout(server);
		}
		return;
	}
	if (view == server->overview_hover_target) {
		return;
	}
	server->overview_hover_target = view;
	server->overview_sel = view;
	overview_layout(server);
}

void
sitoa_overview_close(struct ox_server *server, bool focus_selected)
{
	if (!server->overview) {
		return;
	}

	struct ox_view *sel = server->overview_sel;

	/* Capture the thumbnails exactly as they look right now.  Focus
	 * changes below call sitoa_arrange(), which immediately overwrites
	 * these positions with the normal strip layout. */
	struct overview_anim_saved {
		struct ox_view *view;
		int x, y;
		double scale;
	};
	int n = count_views(server);
	struct overview_anim_saved *saved = calloc((size_t) (n > 0 ? n : 1), sizeof(*saved));
	int saved_n = 0;
	struct ox_view *view;
	if (saved != NULL) {
		wl_list_for_each (view, &server->strip, strip_link) {
			if (!view_visible(view) || view->scene_tree == NULL) {
				continue;
			}
			saved[saved_n++] = (struct overview_anim_saved){
				.view = view,
				.x = view->scene_tree->node.x,
				.y = view->scene_tree->node.y,
				.scale = view->anim_cur_scale,
			};
		}
	}

	struct ox_view *dest = server->focused;
	if (focus_selected && sel != NULL && view_visible(sel)) {
		dest = sel;
	}

	/* Put the strip on the destination frame before arranging, so the
	 * close animation flies to the final geometry instead of racing a
	 * strip slide underneath it. */
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);
	int idx = frame_index(server, dest);
	server->strip_offset = (idx > 0) ? (double) idx * usable.width : 0.0;

	server->overview = false;
	server->overview_anim_initial = false;
	server->overview_sel = NULL;
	server->overview_hover_target = NULL;

	if (focus_selected && dest != NULL && dest != server->focused) {
		seat_set_focus(server->seat, dest);
	}
	sitoa_arrange(server);

	if (saved != NULL) {
		for (int i = 0; i < saved_n; i++) {
			view = saved[i].view;
			if (!view_visible(view) || view->scene_tree == NULL) {
				continue;
			}
			int tx = view->scene_tree->node.x;
			int ty = view->scene_tree->node.y;
			wlr_scene_node_set_position(&view->scene_tree->node, saved[i].x, saved[i].y);
			view->anim_cur_scale = saved[i].scale;
			apply_node_scale(&view->scene_tree->node, saved[i].scale, 1.0);
			view_anim_start(view, tx, ty, 1.0, OVERVIEW_CLOSE_MS, 0.0);
		}
		free(saved);
	}

	wlr_log(WLR_INFO, "overview: off");
}

void
sitoa_overview_move(struct ox_server *server, int dx, int dy)
{
	if (!server->overview) {
		return;
	}

	int n = frame_total(server);
	if (n == 0) {
		return;
	}
	int cols = (int) ceil(sqrt((double) n));
	if (cols < 1) {
		cols = 1;
	}
	if (cols > n) {
		cols = n;
	}

	int idx = frame_index(server, server->overview_sel);
	int target = 0;
	if (idx >= 0) {
		int col = idx % cols;
		int row = idx / cols;
		int ncol = col + dx;
		int nrow = row + dy;
		int maxrow = (n - 1) / cols;
		if (ncol < 0) {
			ncol = 0;
		}
		if (ncol >= cols) {
			ncol = cols - 1;
		}
		if (nrow < 0) {
			nrow = 0;
		}
		if (nrow > maxrow) {
			nrow = maxrow;
		}
		target = nrow * cols + ncol;
		if (target >= n) {
			target = n - 1;
		}
	}

	if (target == idx) {
		return;
	}

	struct ox_view *next = frame_at(server, target);
	if (next != NULL) {
		server->overview_sel = next;
		sitoa_arrange(server);
	}
}

bool
sitoa_overview_click(struct ox_server *server, double lx, double ly)
{
	if (!server->overview) {
		return false;
	}

	struct ox_view *hit = NULL;
	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}
		struct wlr_box box = view->overview_box;
		if (box.width <= 0 || box.height <= 0) {
			continue;
		}
		if (lx >= box.x && lx < box.x + box.width && ly >= box.y && ly < box.y + box.height) {
			hit = view;
			break;
		}
	}

	if (hit == NULL) {
		return false;
	}

	server->overview_sel = hit;
	sitoa_overview_close(server, true);
	return true;
}

/* Lay every window out as a live thumbnail in the overview grid. */
static void
overview_layout(struct ox_server *server)
{
	struct wlr_box usable, full;
	sitoa_geometry(server, &usable, &full);

	bool initial = server->overview_anim_initial;
	server->overview_anim_initial = false;

	int n = frame_total(server);
	if (n == 0) {
		server->overview = false;
		server->overview_sel = NULL;
		server->overview_hover_target = NULL;
		return;
	}

	struct ox_view *sel = server->overview_sel;
	if (sel == NULL || !view_visible(sel)) {
		sel = server->focused;
	}
	if (sel == NULL || !view_visible(sel)) {
		sel = first_visible(server);
	}
	server->overview_sel = sel;

	int cols = (int) ceil(sqrt((double) n));
	if (cols < 1) {
		cols = 1;
	}
	if (cols > n) {
		cols = n;
	}
	int rows = (n + cols - 1) / cols;

	int margin = OVERVIEW_MARGIN;
	int gap = OVERVIEW_GAP;
	int cell_w = (usable.width - 2 * margin - gap * (cols - 1)) / cols;
	int cell_h = (usable.height - 2 * margin - gap * (rows - 1)) / rows;
	if (cell_w < 32 || cell_h < 32) {
		margin = 0;
		gap = 0;
		cell_w = usable.width / cols;
		cell_h = usable.height / rows;
	}
	if (cell_w < 1) {
		cell_w = 1;
	}
	if (cell_h < 1) {
		cell_h = 1;
	}

	int grid_w = cols * cell_w + gap * (cols - 1);
	int grid_h = rows * cell_h + gap * (rows - 1);
	int grid_x = usable.x + (usable.width - grid_w) / 2;
	int grid_y = usable.y + (usable.height - grid_h) / 2;

	struct ox_view *view;
	wl_list_for_each (view, &server->strip, strip_link) {
		if (!view_visible(view)) {
			continue;
		}

		int fi = frame_index(server, view);
		if (fi < 0) {
			continue;
		}
		int col = fi % cols;
		int row = fi / cols;
		int cell_x = grid_x + col * (cell_w + gap);
		int cell_y = grid_y + row * (cell_h + gap);

		/* Windows sharing a frame share its thumbnail cell, split into
		 * equal columns like on the strip itself. */
		int members = frame_visible_count(server, view->frame_id);
		int member = frame_visible_pos(server, view);
		if (members < 1) {
			members = 1;
		}
		int sub_x = cell_x + cell_w * member / members;
		int sub_w = cell_x + cell_w * (member + 1) / members - sub_x;

		int vw = view->conf_w > 0 ? view->conf_w : sub_w;
		int vh = view->conf_h > 0 ? view->conf_h : cell_h;
		double scale = fmin((double) sub_w / vw, (double) cell_h / vh);
		if (scale > 1.0) {
			scale = 1.0;
		}
		/* Embiggen: the hovered thumbnail grows to the selected size,
		 * the rest stay small (the Simpsons reference is load-bearing).
		 * Cursor movement triggers overview_layout only on hover
		 * change, so this stays cheap. */
		bool embiggened = (view == sel || view == server->overview_hover_target);
		if (!embiggened) {
			scale *= OVERVIEW_OTHER_SCALE;
		}
		if (scale < 0.01) {
			scale = 0.01;
		}

		int dw = (int) lround(vw * scale);
		int dh = (int) lround(vh * scale);
		int x = sub_x + (sub_w - dw) / 2;
		int y = cell_y + (cell_h - dh) / 2;

		reparent(view, server->window_tree);
		wlr_scene_node_set_enabled(&view->scene_tree->node, true);

		/* The first layout after Super+W cascades out of the strip;
		 * hover re-targets are shorter so the grid still feels
		 * responsive. */
		int stagger = fi < 10 ? fi : 10;
		double delay = initial ? (double) stagger * OVERVIEW_STAGGER_MS : 0.0;
		view_anim_start(view, x, y, scale,
				initial ? OVERVIEW_OPEN_MS : OVERVIEW_HOVER_MS, delay);

		view->overview_box = (struct wlr_box){.x = x, .y = y, .width = dw, .height = dh};
		view->overview_scale = scale;
	}

	/* Raise oldest first; the selected window ends up on top. */
	wl_list_for_each_reverse (view, &server->strip, strip_link) {
		if (view_visible(view)) {
			wlr_scene_node_raise_to_top(&view->scene_tree->node);
		}
	}
	if (sel != NULL && sel->scene_tree != NULL) {
		wlr_scene_node_raise_to_top(&sel->scene_tree->node);
	}

	wlr_log(WLR_DEBUG, "overview: %d frames, %d cols, cell %dx%d", n, cols, cell_w, cell_h);
}

/* ── Interactive float and surface commits ─────────────────────────────── */

void
sitoa_float_begin(struct ox_view *view, struct wlr_box box)
{
	if (view == NULL || view->scene_tree == NULL || box.width <= 0 || box.height <= 0) {
		return;
	}

	/* Флоат не покидает рабочую область своего кадра: у края он
	 * останавливается, а не уезжает на соседний кадр стрипа. */
	struct wlr_box usable, full;
	sitoa_geometry(view->server, &usable, &full);
	clamp_box(&box, &usable);

	view->floating = true;
	view->float_box = box;
	view_set_core(view, box.x, box.y, box.width, box.height, false);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
	apply_node_scale(&view->scene_tree->node, 1.0, 1.0);
	view->anim_cur_scale = 1.0;
}

void
sitoa_float_update(struct ox_view *view, struct wlr_box box)
{
	sitoa_float_begin(view, box);
}

void
sitoa_float_end(struct ox_view *view)
{
	if (view == NULL) {
		return;
	}
	sitoa_arrange(view->server);
}

/* ── Live reload: session save / restore (Super+Alt+R) ──────────────────
 *
 * Wayland не умеет переживать смерть композитора, поэтому reload — это:
 * сохранить модель окон → exec самого себя (тот же PID и tty) → новый
 * инстанс стартует с OXIDE_RESTORE=1: перечитывает session.tsv, заново
 * расспавнивает окна и по мере их мапа возвращает геометрию, float-боксы,
 * слоты и фокус. */

static bool
contains_ci(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	size_t n = strlen(needle);
	if (n == 0) {
		return true;
	}
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == n) {
			return true;
		}
	}
	return false;
}

/* Интегрированный шелл, порталы и звуковые демоны — не владельцы окон
 * рабочей области, их сессионый файл не должен тащить за собой. */
static bool
restore_app_skip(const char *app_id)
{
	static const char *const SKIP[] = {
		"rocksy", "roksi", "quickshell", "launcher", "wofi", "fuzzel",
		"waybar", "swaylock", "portal", "xcursor", "blueman", "nm-",
	};
	for (unsigned i = 0; i < sizeof(SKIP) / sizeof(SKIP[0]); i++) {
		if (contains_ci(app_id, SKIP[i])) {
			return true;
		}
	}
	return false;
}

/* POSIX-hides-usleep: короткая пауза через nanosleep. */
static void
mdelay(long ms)
{
	struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

extern char **environ;

static void
restore_paths(char *session, size_t session_len, char *apps, size_t apps_len)
{
	const char *home = getenv("HOME");
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime != NULL) {
		char dir[512];
		snprintf(dir, sizeof(dir), "%s/oxide", runtime);
		mkdir(dir, 0755);
	}
	if (session != NULL) {
		if (runtime != NULL) {
			snprintf(session, session_len, "%s/oxide/session.tsv", runtime);
		} else {
			snprintf(session, session_len, "%s/.cache/oxide-session.tsv",
				 home != NULL ? home : "/tmp");
		}
	}
	if (apps != NULL) {
		snprintf(apps, apps_len, "%s/.config/oxide/restore-apps",
			 home != NULL ? home : "/tmp");
	}
}

void
sitoa_session_save(struct ox_server *server)
{
	char path[512], apps[512];
	restore_paths(path, sizeof(path), apps, sizeof(apps));

	FILE *f = fopen(path, "w");
	if (f == NULL) {
		wlr_log_errno(WLR_ERROR, "oxide: cannot save session to %s", path);
		return;
	}

	struct ox_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (!view_visible(view)) {
			continue;
		}
		char *app_id = view_get_app_id(view);
		if (app_id == NULL || restore_app_skip(app_id)) {
			free(app_id);
			continue;
		}
		static const struct wlr_box ZERO_BOX;
		const struct wlr_box *box = &ZERO_BOX;
		if (view->floating) {
			box = &view->float_box;
		}
		int rank = view->floating ? -1 : (int) view->frame_id;
		fprintf(f, "%s\t%d\t%d\t%d\t%d\t%d\t%" PRIu32 "\t%d\t%d\t%d\t%d\n",
			app_id,
			rank,
			view->floating ? 1 : 0,
			view->fullscreen ? 1 : 0,
			view == server->focused ? 1 : 0,
			view->slot, (unsigned) view->slot_mods,
			box->x, box->y, box->width, box->height);
		free(app_id);
	}
	fclose(f);
	wlr_log(WLR_INFO, "oxide: session saved to %s", path);
}

void
sitoa_restore_load(struct ox_server *server)
{
	char path[512], apps[512];
	restore_paths(path, sizeof(path), apps, sizeof(apps));

	FILE *f = fopen(path, "r");
	if (f == NULL) {
		return; /* сессии не было — обычный холодный старт */
	}

	free(server->restore);
	server->restore_cap = 64;
	server->restore_n = 0;
	server->restore = calloc(server->restore_cap, sizeof(struct ox_restore_entry));
	if (server->restore == NULL) {
		server->restore_cap = 0;
		fclose(f);
		return;
	}

	char line[1024];
	while (fgets(line, sizeof(line), f) != NULL) {
		char id[96];
		int rank = 0, fl = 0, fs = 0, fo = 0, slot = 0, x = 0, y = 0, w = 0, h = 0;
		unsigned mods = 0;
		int n = sscanf(line, "%94[^\t]\t%d\t%d\t%d\t%d\t%d\t%u\t%d\t%d\t%d\t%d",
			       id, &rank, &fl, &fs, &fo, &slot, &mods, &x, &y, &w, &h);
		if (n < 1 || id[0] == '\0' || restore_app_skip(id)) {
			continue;
		}
		if (server->restore_n >= server->restore_cap) {
			struct ox_restore_entry *grown =
				realloc(server->restore, (unsigned) server->restore_cap * 2 * sizeof(*grown));
			if (grown == NULL) {
				break;
			}
			server->restore = grown;
			server->restore_cap *= 2;
		}
		struct ox_restore_entry e = {0};
		snprintf(e.app_id, sizeof(e.app_id), "%s", id);
		e.rank = rank;
		e.floating = fl != 0;
		e.fullscreen = fs != 0;
		e.focused = fo != 0;
		e.slot = slot;
		e.slot_mods = mods;
		e.box.x = x;
		e.box.y = y;
		e.box.width = w;
		e.box.height = h;
		server->restore[server->restore_n++] = e;
	}
	fclose(f);
	unlink(path); /* файл отработал: следующее сохранение запишет новый */
	server->restore_at = time(NULL);
	wlr_log(WLR_INFO, "oxide: restoring %d saved window(s)", server->restore_n);
}

/* Команда для resurrect по app_id: ~/.config/oxide/restore-apps хранит
 * строки "app_id {команда}", для остального — само имя и есть команда. */
static void
restore_spawn_one(const char *app_id)
{
	char apps[512], cmd[768];
	bool mapped = false;
	restore_paths(NULL, 0, apps, sizeof(apps));

	FILE *f = fopen(apps, "r");
	if (f != NULL) {
		char line[1024];
		while (fgets(line, sizeof(line), f) != NULL) {
			if (line[0] == '#') {
				continue;
			}
			char id[96];
			int off = 0;
			if (sscanf(line, "%94[^ \t]%n", id, &off) == 1 && strcasecmp(id, app_id) == 0) {
				while (line[off] == ' ' || line[off] == '\t') {
					off++;
				}
				size_t len = strlen(line);
				while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == ' ')) {
					line[--len] = '\0';
				}
				snprintf(cmd, sizeof(cmd), "%s", line + off);
				mapped = cmd[0] != '\0';
				break;
			}
		}
		fclose(f);
	}
	if (!mapped) {
		snprintf(cmd, sizeof(cmd), "%s", app_id);
	}

	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "oxide: restore fork failed for %s", app_id);
		return;
	}
	if (pid == 0) {
		setsid();
		execl("/bin/sh", "sh", "-c", cmd, (char *) NULL);
		_exit(127);
	}
	wlr_log(WLR_DEBUG, "oxide: restore spawn '%s' for %s", cmd, app_id);
}

void
sitoa_restore_spawn_all(struct ox_server *server)
{
	for (int i = 0; i < server->restore_n; i++) {
		struct ox_restore_entry *e = &server->restore[i];
		/* Скромная пауза: окна должны мапить соблюдая порядок. */
		restore_spawn_one(e->app_id);
		mdelay(60);
	}
}

bool
sitoa_restore_consume(struct ox_view *view)
{
	struct ox_server *server = view->server;
	if (server->restore == NULL || server->restore_n <= 0) {
		return false;
	}
	/* Спустя какое-то время очередь невостребованных записей гаснет:
	 * слом-спавн или ручное открытие приложения не должно получать
	 * геометрию трёхчасовой давности. */
	if (server->restore_at != 0 && time(NULL) - server->restore_at > 15) {
		return false;
	}

	char *app_id = view_get_app_id(view);
	if (app_id == NULL) {
		return false;
	}

	struct ox_restore_entry *match = NULL;
	for (int i = 0; i < server->restore_n; i++) {
		if (!server->restore[i].used && strcasecmp(server->restore[i].app_id, app_id) == 0) {
			match = &server->restore[i];
			match->used = true;
			break;
		}
	}
	free(app_id);
	if (match == NULL) {
		return false;
	}

	if (match->floating && match->box.width > 0 && match->box.height > 0) {
		view->floating = true;
		view->float_adopt = false;
		view->float_box = match->box;
		sitoa_place_view(view);
	} else {
		/* Тайленые окна подхватывают слот в обычном потоке рождения. */
		view->slot = match->slot;
		view->slot_mods = match->slot_mods;
		view->slot_auto = false;
	}
	if (match->fullscreen) {
		view_set_fullscreen(view, true);
	}
	if (match->focused) {
		/* Фокус отложен: view_map применит после wl_list_insert. */
		server->restore_focus = view;
	}
	wlr_log(WLR_DEBUG, "oxide: restored %s", match->app_id);
	return true;
}

void
sitoa_reload(struct ox_server *server)
{
	if (server == NULL) {
		return;
	}
	wlr_log(WLR_INFO, "oxide: reload requested, saving session");

	sitoa_session_save(server);

	/* Живая миграция: интегрированный шелл убивается явно (после exec
	 * он пережил бы себя сиротой и двойным инстансом), дети-потомки
	 * забираются, всё остальное (voxbuddy, tgp) — переживает exec. */
	if (server->shell_pid > 0) {
		kill(-server->shell_pid, SIGTERM);
	}
	while (waitpid(-1, NULL, WNOHANG) > 0);
	if (server->shell_pid > 0) {
		mdelay(250);
		while (waitpid(-1, NULL, WNOHANG) > 0);
		if (kill(server->shell_pid, 0) == 0) {
			kill(-server->shell_pid, SIGKILL);
			mdelay(50);
		}
	}

	setenv("OXIDE_RESTORE", "1", true);

	/* Тот же PID, тот же tty, та же сессия ядра: exec заменяет образ
	 * процесса; клиенты Wayland получают EOF (сокеты CLOEXEC) и умирают,
	 * окна поднимает очередь session.tsv в новом инстансе. */
	const char *accel = getenv("OXIDE_ACCEL");
	if (accel == NULL) {
		accel = getenv("KSY_ACCEL");
	}
	if (accel == NULL) {
		accel = "-0.5";
	}
	char accelbuf[32];
	snprintf(accelbuf, sizeof(accelbuf), "%s", accel);
	char *args[] = { (char *) "oxide", (char *) "-s", (char *) "-a", accelbuf, NULL };
	execve("/proc/self/exe", args, environ);

	wlr_log_errno(WLR_ERROR, "oxide: reload exec failed, terminating");
	wl_display_terminate(server->wl_display);
}

void
sitoa_view_commit(struct ox_view *view)
{
	if (view == NULL || view->scene_tree == NULL || !view->on_stage) {
		return;
	}

	struct ox_server *server = view->server;
	if (view->animating) {
		/* A new buffer commit must not snap the thumbnail back to its
		 * target while the transition is still running. */
		apply_node_scale(&view->scene_tree->node, view->anim_cur_scale, 1.0);
		return;
	}
	if (server->overview && view->overview_box.width > 0 && view->overview_box.height > 0) {
		wlr_scene_node_set_position(&view->scene_tree->node, view->overview_box.x,
					    view->overview_box.y);
		apply_node_scale(&view->scene_tree->node, view->overview_scale, 1.0);
		view->anim_cur_scale = view->overview_scale;
	}
}
