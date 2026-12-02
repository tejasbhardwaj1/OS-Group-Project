/*
 * server_internal.h - declarations shared ONLY by the two server modules
 *
 *   server_clients.c   connection management: threads, online table, locks
 *   server_commands.c  command handling: parse a line, run LOGIN/SEND/GET/...
 *
 * Nothing outside those two files should include this header.  The split is:
 * server_clients.c owns every lock that protects the online table (and the
 * lock-ordering rules, see the top of that file); server_commands.c never
 * touches g_online_mutex directly - it calls the helper functions below.
 */
#ifndef SERVER_INTERNAL_H
#define SERVER_INTERNAL_H

#include <arpa/inet.h>
#include <pthread.h>
#include <stddef.h>

#include "net_utils.h"
#include "protocol.h"

/* One connected client (login state included). */
typedef struct client {
    int             fd;                          /* socket; -1 once closed          */
    char            ip[INET_ADDRSTRLEN];         /* for logging                     */
    char            username[PROTO_MAX_USERNAME + 1]; /* "" until LOGIN reserves it  */
    int             logged_in;                   /* owner thread only: LOGIN done   */
    int             ready;                       /* may receive live pushes         */
    int             closing;                     /* owner thread is shutting down   */
    int             refs;                        /* threads currently using us      */
    int             finished;                    /* thread has exited, join me      */
    pthread_t       thread;
    pthread_mutex_t send_mutex;                  /* serialises writes to fd         */
    line_reader_t   reader;                      /* used by the owner thread only   */
} client_t;

/* ---- provided by server_clients.c (used by server_commands.c) ---------- */

/* Write one protocol line to `c` under its send_mutex.  0 / -1. */
int  client_send(client_t *c, const char *line);

/* "OK <info>" / "ERR <reason>" convenience wrappers around client_send. */
int  reply_ok(client_t *c, const char *info);
int  reply_err(client_t *c, const char *reason);

/* Find an online, ready user and pin it (refs++); NULL if offline.
 * Every non-NULL result MUST be given back with client_release(). */
client_t *client_acquire(const char *name);
void      client_release(client_t *c);

/* Claim `name` for client `c` (one session per user).
 * Returns 0 on success, -1 if another session already holds the name. */
int  client_reserve_name(client_t *c, const char *name);

/*
 * Login/delivery race guard.  Under the online mutex: count the unread
 * messages of c's user; if there are none, mark `c` ready for live pushes in
 * that same critical section.  Returns the number of unread messages found
 * (0 means "now ready").
 */
size_t client_try_ready(client_t *c);

/* ---- provided by server_commands.c (used by server_clients.c) ---------- */

/*
 * Parse and execute ONE request line from client `c`.
 * `line` is modified in place.  Returns 0 to keep the connection, -1 to drop
 * it (QUIT, failed LOGIN, or a dead socket).
 */
int  command_handle_line(client_t *c, char *line);

#endif /* SERVER_INTERNAL_H */
