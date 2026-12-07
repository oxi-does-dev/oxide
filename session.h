#ifndef OX_SESSION_H
#define OX_SESSION_H

#include <stdbool.h>

struct ox_server;
struct ox_view;

/* Durable session: save on shutdown/reload and restore after a reload
 * (or as clickable stand-ins on a normal start).
 *
 * The file is $XDG_STATE_HOME/oxide/session.tsv; the app-id → command
 * mapping used to relaunch an app comes from ~/.config/oxide/restore-apps.
 * All paths live in settings.h. */

void session_save(struct ox_server *server);
void session_load(struct ox_server *server);
void session_spawn(struct ox_server *server, const char *app_id);
void session_spawn_all(struct ox_server *server);

/* Take over a saved slot when a relaunched window maps.  Called by the
 * tiler; returns true when the window was restored (workspace, floating
 * state, fullscreen and focus are applied). */
bool session_consume(struct ox_view *view);

/* Save the session, detach from the old display and terminate so main()
 * can exec a fresh binary (Super+Alt+R). */
void session_reload(struct ox_server *server);

#endif
