#ifndef OX_LAYER_H
#define OX_LAYER_H

#include <stdbool.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_scene.h>

struct ox_server;

struct ox_layer_surface {
	struct wl_list link; // ox_server::layers
	struct ox_server *server;
	struct wlr_layer_surface_v1 *layer_surface;
	struct wlr_scene_layer_surface_v1 *scene;
	enum zwlr_layer_shell_v1_layer layer;
	enum zwlr_layer_shell_v1_layer last_layer;
	int32_t last_exclusive;
	uint32_t last_anchor;
	uint32_t last_desired_width;
	uint32_t last_desired_height;
	int32_t last_margin_top;
	int32_t last_margin_right;
	int32_t last_margin_bottom;
	int32_t last_margin_left;
	bool mapped;

	struct wl_listener destroy;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
};

bool layer_init(struct ox_server *server);
void layer_destroy(struct ox_server *server);
void layer_arrange(struct ox_server *server);
struct ox_layer_surface *layer_surface_at(struct ox_server *server, double lx, double ly,
					 struct wlr_surface **surface, double *sx, double *sy,
					 struct wlr_scene_node **scene_node);

#endif
