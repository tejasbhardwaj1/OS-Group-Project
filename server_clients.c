/*
 * server_clients.c - CONNECTION MANAGEMENT: one thread per connected client,
 * the table of online users, and every lock that protects it.
 * (What a request MEANS - LOGIN, SEND, GET... - is in server_commands.c.)
 *
 * ======================  LOCKING RULES  (read this first)  ======================
 *
 *  g_online_mutex   protects the client table g_table[] and, for every client_t
 *                   in it, the fields username, ready, closing, refs, fd,
 *                   finished.  Together this IS the "online list"
 *                   (username -> socket fd).
 *  client_t.send_mutex   serialises all writes to ONE client's socket, so lines
 *                   written by different threads never interleave.
 *  storage mutexes  live inside storage.c (g_store_mutex, g_users_mutex).
 *
 *  LOCK ORDER (always acquire in this order, never the reverse):
 *
 *        g_online_mutex  ->  client_t.send_mutex
 *        g_online_mutex  ->  g_store_mutex (inside storage.c)
 *
 *  - send_mutex and the storage mutex are never held at the same time.
 *  - storage mutexes and send_mutex are LEAF locks: while holding them we never
 *    try to take g_online_mutex.  Hence the wait-for graph has no cycle and no
 *    deadlock is possible.
 *  - We never hold g_online_mutex or a storage mutex while doing a blocking
 *    network write, except the (bounded) SHUTDOWN broadcast; sockets have a send
 *    timeout so even that cannot block forever.
 *  - server_commands.c never takes g_online_mutex itself; it only calls the
 *    helpers in this file, so the whole lock order can be checked HERE.
 *
 *  LIFETIME OF A client_t (why a slow thread cannot use freed memory):
 *  A thread that wants to push a message to another client calls
 *  client_acquire() which, under g_online_mutex, finds the client and does
 *  refs++.  The owner thread, when disconnecting, sets closing=1 (no new
 *  acquires succeed) and WAITS (condition variable) until refs==0 before it
 *  closes the socket.  The struct itself is freed only by the accept thread
 *  after pthread_join().
 *
 *  LOGIN / DELIVERY RACE: a user becomes "ready" (eligible for live pushes)
 *  only at the moment, checked under g_online_mutex (client_try_ready), when
 *  they have NO unread messages left.  A sender saves the message first and
 *  looks the receiver up afterwards (client_acquire, also under
 *  g_online_mutex), so every message is either seen by the receiver's login
 *  flush or pushed live - never lost.  Because a slow sender can look the
 *  receiver up AFTER the login flush already delivered its message, both paths
 *  also CLAIM the message (store_claim_delivered, an atomic test-and-set under
 *  the storage mutex) before writing it, so it is never delivered twice.
 *  Details: docs/DESIGN.md.
 * ===================================================================================
 */
#include "server_clients.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net_utils.h"
#include "protocol.h"
#include "server_internal.h"
#include "storage.h"

#define RECV_POLL_MS 200        /* how often an idle client thread checks g_stopping */

static pthread_mutex_t g_online_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_refs_cv      = PTHREAD_COND_INITIALIZER; /* refs dropped */
static client_t       *g_table[MAX_CLIENTS];                      /* online list  */
static atomic_int      g_stopping;                                /* shutdown flag */

/* ------------------------------------------------------------------ */
/* Logging                                                            */
/* ------------------------------------------------------------------ */

/*
 * server_log - print "[SERVER] ..." followed by a newline.  The text is
 * formatted into one buffer and written with a single fputs so lines from
 * different threads do not mix.  Locks: none (stdio has its own lock).
 */
void server_log(const char *fmt, ...)
{
    char    buf[PROTO_MAX_LINE];
    char    line[PROTO_MAX_LINE + 16];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "[SERVER] %s\n", buf);
    fputs(line, stdout);
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* Module init / destroy                                              */
/* ------------------------------------------------------------------ */

/* clients_init - nothing to allocate (statics); resets state. Returns 0. */
int clients_init(void)
{
    atomic_store(&g_stopping, 0);
    memset(g_table, 0, sizeof g_table);
    return 0;
}

/* clients_destroy - release module resources (nothing dynamic remains). */
void clients_destroy(void)
{
    /* g_online_mutex / g_refs_cv are statically initialised and need no
     * destroy call; kept as a hook so the shutdown sequence reads naturally. */
}

/* ------------------------------------------------------------------ */
/* Sending helpers                                                    */
/* ------------------------------------------------------------------ */

/*
 * client_send - write one protocol line to `c`, serialised by its send mutex.
 * Params: c client, line text without '\n'.  Returns 0 / -1.
 * Locks: takes c->send_mutex (a leaf lock).  The caller must not hold
 * the storage mutex; it MAY hold g_online_mutex (allowed order).
 */
int client_send(client_t *c, const char *line)
{
    int rc;
    pthread_mutex_lock(&c->send_mutex);
    rc = send_line(c->fd, line);
    pthread_mutex_unlock(&c->send_mutex);
    return rc;
}

/* reply_ok - send "OK <info>".  Returns 0 / -1.  Locks: send_mutex. */
int reply_ok(client_t *c, const char *info)
{
    char line[PROTO_LINE_BUF];
    snprintf(line, sizeof line, "%s %s", RSP_OK, info);
    return client_send(c, line);
}

/* reply_err - send "ERR <reason>".  Returns 0 / -1.  Locks: send_mutex. */
int reply_err(client_t *c, const char *reason)
{
    char line[PROTO_LINE_BUF];
    snprintf(line, sizeof line, "%s %s", RSP_ERR, reason);
    return client_send(c, line);
}

/* ------------------------------------------------------------------ */
/* Online list helpers                                                */
/* ------------------------------------------------------------------ */

/*
 * client_acquire - look up an online user and pin it (refs++).
 * Only clients that are ready AND not closing are returned.
 * Params: name username.  Returns the client or NULL (offline).
 * Locks: takes g_online_mutex.  The caller MUST call client_release().
 */
client_t *client_acquire(const char *name)
{
    client_t *found = NULL;
    pthread_mutex_lock(&g_online_mutex);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_t *c = g_table[i];
        if (c != NULL && c->ready && !c->closing &&
            strcmp(c->username, name) == 0) {
            c->refs++;
            found = c;
            break;
        }
    }
    pthread_mutex_unlock(&g_online_mutex);
    return found;
}

/*
 * client_release - undo client_acquire; wakes the owner if it waits for refs==0.
 * Locks: takes g_online_mutex.
 */
void client_release(client_t *c)
{
    pthread_mutex_lock(&g_online_mutex);
    c->refs--;
    if (c->refs == 0)
        pthread_cond_broadcast(&g_refs_cv);
    pthread_mutex_unlock(&g_online_mutex);
}

/*
 * client_reserve_name - claim `name` for `c` so no second session can log in
 * as the same user.  The client is NOT ready yet (no live pushes).
 * Params: c the new client, name an already validated username.
 * Returns 0 on success, -1 if another table entry already holds the name.
 * Locks: takes g_online_mutex.
 */
int client_reserve_name(client_t *c, const char *name)
{
    int taken = 0;
    pthread_mutex_lock(&g_online_mutex);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_t *o = g_table[i];
        if (o != NULL && o != c && strcmp(o->username, name) == 0) {
            taken = 1;
            break;
        }
    }
    if (!taken)
        proto_strlcpy(c->username, sizeof c->username, name);
    pthread_mutex_unlock(&g_online_mutex);
    return taken ? -1 : 0;
}

/*
 * client_try_ready - the atomic "no unread left -> become ready" step of the
 * login flush loop (see LOGIN / DELIVERY RACE above).
 * Params: c the client whose username was reserved.
 * Returns the number of unread messages found; 0 means c->ready is now 1.
 * Locks: g_online_mutex, then g_store_mutex inside store_count_unread
 *        (the allowed order: online -> storage).
 */
size_t client_try_ready(client_t *c)
{
    pthread_mutex_lock(&g_online_mutex);
    size_t pending = store_count_unread(c->username);
    if (pending == 0)
        c->ready = 1;
    pthread_mutex_unlock(&g_online_mutex);
    return pending;
}

/* Sort helper for names. */
static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/*
 * clients_online_names - "alice,bob,carol" (alphabetical) for all ready users.
 * Params: out/outsz destination.  Locks: takes g_online_mutex.
 */
void clients_online_names(char *out, size_t outsz)
{
    char names[MAX_CLIENTS][PROTO_MAX_USERNAME + 1];
    int  n = 0;

    pthread_mutex_lock(&g_online_mutex);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_t *c = g_table[i];
        if (c != NULL && c->ready && !c->closing)
            proto_strlcpy(names[n++], sizeof names[0], c->username);
    }
    pthread_mutex_unlock(&g_online_mutex);

    qsort(names, (size_t)n, sizeof names[0], cmp_names);
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        size_t len = strlen(names[i]);
        if (used + len + 2 > outsz)
            break;
        if (i > 0)
            out[used++] = ',';
        memcpy(out + used, names[i], len);
        used += len;
        out[used] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* The per-client thread                                              */
/* ------------------------------------------------------------------ */

/*
 * client_thread - body of the pthread that serves ONE connection.
 *
 * Loop: read a line (recv_line buffers partial / merged TCP data) and hand it
 * to command_handle_line() (server_commands.c).  Wakes up every RECV_POLL_MS
 * to notice g_stopping.  On exit: unregister (closing + wait for refs==0),
 * close the socket, mark the slot finished so the accept thread can join and
 * free it.
 *
 * Params: arg the client_t*.   Returns NULL.
 * Locks: the cleanup block takes g_online_mutex; everything else is done by
 *        the helpers it calls.
 */
static void *client_thread(void *arg)
{
    client_t *c = arg;
    char      line[PROTO_LINE_BUF];

    for (;;) {
        if (atomic_load(&g_stopping))
            break;
        int rc = recv_line(&c->reader, line, sizeof line);
        if (rc == NET_TIMEOUT)
            continue;
        if (rc == NET_TOOLONG) {
            if (reply_err(c, "line too long") != 0)
                break;
            continue;
        }
        if (rc != NET_LINE)
            break;                                   /* EOF or read error */
        if (command_handle_line(c, line) != 0)
            break;                                   /* QUIT, bad login, dead socket */
    }

    if (c->logged_in)
        server_log("user %s disconnected", c->username);

    /* ---- unregister: stop new pushes, wait for in-flight ones ---- */
    pthread_mutex_lock(&g_online_mutex);
    c->closing = 1;
    while (c->refs > 0)
        pthread_cond_wait(&g_refs_cv, &g_online_mutex);
    c->ready = 0;
    c->username[0] = '\0';                           /* frees the name */
    int fd = c->fd;
    c->fd = -1;
    pthread_mutex_unlock(&g_online_mutex);

    shutdown(fd, SHUT_WR);                           /* flush, then FIN */
    close(fd);

    pthread_mutex_lock(&g_online_mutex);
    c->finished = 1;
    pthread_mutex_unlock(&g_online_mutex);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Accept-thread API                                                  */
/* ------------------------------------------------------------------ */

/*
 * clients_spawn - allocate a client_t, put it in the table, start its thread.
 * Params: fd accepted socket, ip printable peer address.
 * Returns 0 / -1 (full or out of resources; caller closes fd).
 * Locks: g_online_mutex while touching the table.
 */
int clients_spawn(int fd, const char *ip)
{
    client_t *c = calloc(1, sizeof *c);
    if (c == NULL)
        return -1;
    c->fd = fd;
    proto_strlcpy(c->ip, sizeof c->ip, ip);
    pthread_mutex_init(&c->send_mutex, NULL);
    lr_init(&c->reader, fd, RECV_POLL_MS);

    pthread_mutex_lock(&g_online_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_table[i] == NULL) {
            slot = i;
            break;
        }
    if (slot >= 0)
        g_table[slot] = c;
    pthread_mutex_unlock(&g_online_mutex);

    if (slot < 0) {
        send_line(fd, "ERR server full, try again later");
        pthread_mutex_destroy(&c->send_mutex);
        free(c);
        return -1;
    }
    if (pthread_create(&c->thread, NULL, client_thread, c) != 0) {
        pthread_mutex_lock(&g_online_mutex);
        g_table[slot] = NULL;
        pthread_mutex_unlock(&g_online_mutex);
        pthread_mutex_destroy(&c->send_mutex);
        free(c);
        return -1;
    }
    return 0;
}

/*
 * reap_one - join and free a client whose thread has finished.
 * The slot was already cleared by the caller (under the mutex).
 * Locks: none (the thread is gone; nobody else can reach `c`).
 */
static void reap_one(client_t *c)
{
    pthread_join(c->thread, NULL);
    pthread_mutex_destroy(&c->send_mutex);
    free(c);
}

/*
 * clients_reap_finished - collect every client whose thread has exited.
 * Called regularly by the accept loop.  Locks: g_online_mutex briefly.
 */
void clients_reap_finished(void)
{
    client_t *done[MAX_CLIENTS];
    int       n = 0;

    pthread_mutex_lock(&g_online_mutex);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_t *c = g_table[i];
        if (c != NULL && c->finished) {
            done[n++] = c;
            g_table[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_online_mutex);

    for (int i = 0; i < n; i++)
        reap_one(done[i]);
}

/*
 * clients_shutdown_all - graceful server stop, part 2.
 *
 *   1. set g_stopping so every client thread leaves its loop within
 *      RECV_POLL_MS;
 *   2. broadcast "SHUTDOWN Server shutting down..." to every connected client;
 *   3. join every thread and free its client_t.
 *
 * Locks: g_online_mutex, then each client's send_mutex (allowed order).
 * Sends are bounded by SO_SNDTIMEO set on every accepted socket.
 */
void clients_shutdown_all(void)
{
    char line[PROTO_LINE_BUF];
    snprintf(line, sizeof line, "%s %s", RSP_SHUTDOWN, SHUTDOWN_TEXT);

    atomic_store(&g_stopping, 1);

    pthread_mutex_lock(&g_online_mutex);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_t *c = g_table[i];
        if (c != NULL && !c->closing && c->fd >= 0)
            client_send(c, line);                    /* online -> send_mutex */
    }
    pthread_mutex_unlock(&g_online_mutex);

    for (;;) {                                       /* join all threads */
        client_t *c = NULL;
        pthread_mutex_lock(&g_online_mutex);
        for (int i = 0; i < MAX_CLIENTS && c == NULL; i++)
            if (g_table[i] != NULL) {
                c = g_table[i];
                g_table[i] = NULL;
            }
        pthread_mutex_unlock(&g_online_mutex);
        if (c == NULL)
            break;
        reap_one(c);
    }
}
