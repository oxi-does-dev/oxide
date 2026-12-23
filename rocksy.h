#ifndef OX_ROCKSY_H
#define OX_ROCKSY_H

#include "server.h"

/* Integrating the Rocksy Shell into the compositor: it spawns the shell as a
 * tracked child (under oxide's WAYLAND_DISPLAY), respawns it after a crash
 * with doubling backoff, and kills it on shutdown.  `OXIDE_SHELL` in the
 * environment replaces the default command (`off`/`none`/`0` disables it
 * entirely).  If autostart already manages the shell, it stays out
 * of the way. */
void rocksy_startup(struct ox_server *server);
void rocksy_shutdown(struct ox_server *server);
/* Restart the shell (used when shell_command changes on config reload). */
void rocksy_reload(struct ox_server *server);

#endif
