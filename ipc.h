#ifndef OX_IPC_H
#define OX_IPC_H

#include <stdbool.h>

struct ox_server;

bool ipc_init(struct ox_server *server, const char *display);
void ipc_destroy(struct ox_server *server);
void ipc_broadcast(struct ox_server *server);
int ipc_client(int argc, char *argv[]);

#endif
