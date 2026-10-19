#ifndef OX_IDLE_INHIBIT_H
#define OX_IDLE_INHIBIT_H

#include <wayland-server-core.h>

void handle_idle_inhibitor_v1_new(struct wl_listener *listener, void *data);

#endif
