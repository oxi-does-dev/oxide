#ifndef OX_SUSPEND_H
#define OX_SUSPEND_H

#include <stdbool.h>

struct ox_server;

/* Suspended windows: compositor-drawn stand-ins for the windows of the
 * saved session.  They live on their workspace until the user clicks one
 * or focuses it and presses Enter, which relaunches the app.  See
 * suspend.c. */
void suspend_build_all(struct ox_server *server);
void suspend_destroy_all(struct ox_server *server);
void suspend_update(struct ox_server *server);
void suspend_set_animating(struct ox_server *server, bool animating);
void suspend_remove(struct ox_server *server, int index);
bool suspend_click(struct ox_server *server, double lx, double ly);
bool suspend_activate(struct ox_server *server);
bool suspend_has_focus(struct ox_server *server);

#endif
