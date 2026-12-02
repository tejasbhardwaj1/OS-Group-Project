/*
 * server_clients.h - per-client threads, command dispatch and the online-user
 * table of the server.  server_main.c only needs the functions below.
 */
#ifndef SERVER_CLIENTS_H
#define SERVER_CLIENTS_H

#include <stddef.h>

#define MAX_CLIENTS 64          /* simultaneous connections (design: 50)    */

/* Initialise the module's mutex / condition variable. Call once, first. */
int  clients_init(void);

/*
 * Register a freshly accepted socket and start its thread.
 * Returns 0 on success.  On failure (server full / out of resources) the
 * caller still owns `fd` and must close it; a "server full" error line is
 * sent to the peer by this function in that case.
 */
int  clients_spawn(int fd, const char *ip);

/* Join and free the threads of clients that have already disconnected. */
void clients_reap_finished(void);

/* Tell every client "Server shutting down...", wait for all threads, free. */
void clients_shutdown_all(void);

/* Write the sorted, comma separated names of online users into out. */
void clients_online_names(char *out, size_t outsz);

/* Destroy the module's mutex / condition variable (after shutdown_all). */
void clients_destroy(void);

/* printf-style logger: prints "[SERVER] <text>" as one atomic write. */
void server_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif /* SERVER_CLIENTS_H */
