/*
 * server_commands.c - COMMAND HANDLING of the server.
 *
 * Given one request line from a client, this module parses it, checks the
 * login state and runs the matching handler (LOGIN, SEND, GET, DEL, USERS,
 * QUIT).  It knows the protocol and the storage API but nothing about threads
 * or sockets setup - that lives in server_clients.c.
 *
 * LOCKING: this file never takes g_online_mutex itself.  It uses
 *   client_reserve_name / client_try_ready / client_acquire / client_release
 * (server_clients.c), which contain the online-list locking, and the storage
 * functions (which take the storage mutex internally).  The only lock taken
 * directly here is a client's send_mutex, in handle_get, to keep a multi-line
 * reply together.  The global lock order is documented at the top of
 * server_clients.c:   online mutex -> send_mutex,   online mutex -> storage
 * mutex;  send_mutex and the storage mutex are never held together.
 *
 * Message delivery rules (see "LOGIN / DELIVERY RACE" in server_clients.c):
 *   SEND  = save to storage FIRST, look the receiver up SECOND  -> never lost.
 *   LOGIN = flush unread messages until none are left; the user becomes
 *           "ready" for live pushes in the same critical section that saw 0.
 *   BOTH paths CLAIM a message (atomic test-and-set of its delivered flag in
 *   storage) before writing it to the socket                    -> never twice.
 */
#include <stdio.h>
#include <string.h>

#include "net_utils.h"
#include "protocol.h"
#include "server_clients.h"
#include "server_internal.h"
#include "storage.h"

/*
 * handle_login - LOGIN <user>.
 *
 * Steps: (1) the name must be in users.txt; (2) reserve the name (rejects a
 * second session) - the client is NOT ready yet, so nobody pushes to it;
 * (3) answer OK; (4) flush unread messages in a loop; the loop ends, and the
 * client becomes ready, in the same critical section that observed zero
 * unread messages (client_try_ready).
 *
 * Params: c client, name username from the request.
 * Returns 0 on success, -1 if the login failed (caller closes the connection).
 * Locks: online mutex only inside client_reserve_name / client_try_ready;
 *        send_mutex only inside client_send; storage mutex inside store_*.
 *        They are never nested here.
 */
static int handle_login(client_t *c, const char *name)
{
    char msg[PROTO_LINE_BUF];

    if (!users_is_valid(name)) {
        snprintf(msg, sizeof msg, "unknown user '%s'", name);
        reply_err(c, msg);
        server_log("login rejected for '%s': unknown user (%s)", name, c->ip);
        return -1;
    }

    if (client_reserve_name(c, name) != 0) {
        snprintf(msg, sizeof msg, "user '%s' is already connected", name);
        reply_err(c, msg);
        server_log("login rejected for '%s': already connected (%s)", name, c->ip);
        return -1;
    }

    snprintf(msg, sizeof msg, "Logged in as %s", name);
    if (reply_ok(c, msg) != 0)
        return -1;

    /* Flush loop: deliver unread messages until none are left, then go ready. */
    size_t total = 0;
    for (;;) {
        if (client_try_ready(c) == 0)       /* 0 unread -> c is now ready   */
            break;

        msg_record_t *recs = NULL;
        size_t        n = 0;
        if (store_get_unread(name, &recs, &n) != 0)
            return -1;
        for (size_t i = 0; i < n; i++) {
            char line[PROTO_LINE_BUF];
            /* Claim first: only the thread that flips delivered 0->1 may send
             * this message (exactly-once, see handle_send).  0 / -1 = someone
             * else delivered it, or it was deleted meanwhile: skip it. */
            if (store_claim_delivered(recs[i].id) != 1)
                continue;
            snprintf(line, sizeof line, "%s %s %lld %s", RSP_UNREAD,
                     recs[i].sender, (long long)recs[i].timestamp, recs[i].text);
            if (client_send(c, line) != 0) {
                store_release_claim(recs[i].id);      /* stays undelivered */
                store_free_records(recs);
                return -1;
            }
            total++;
        }
        store_free_records(recs);
    }

    char endline[64];
    snprintf(endline, sizeof endline, "%s %zu", RSP_UNREADEND, total);
    if (client_send(c, endline) != 0)
        return -1;

    c->logged_in = 1;
    server_log("user %s connected (%s)", name, c->ip);
    if (total > 0)
        server_log("delivered %zu stored message(s) to %s", total, name);
    return 0;
}

/*
 * handle_send - SEND <to> <text>.
 *
 * ORDER MATTERS: save first (so the message survives any failure), then try
 * the live push, then mark delivered only if the push succeeded.
 *
 * Params: c sender, to receiver name, text validated message text.
 * Returns 0 / -1 (-1 only when the sender's own socket is dead).
 * Locks: storage mutex (inside store_*), online mutex (inside client_acquire)
 *        and the receiver's send_mutex (inside client_send) - taken one after
 *        the other, never nested.
 */
static int handle_send(client_t *c, const char *to, const char *text)
{
    char          line[PROTO_LINE_BUF];
    msg_record_t  rec;

    if (!users_is_valid(to)) {
        snprintf(line, sizeof line, "unknown user '%s'", to);
        return reply_err(c, line);
    }
    if (store_save_msg(c->username, to, text, &rec) != 0)
        return reply_err(c, "could not store message");

    int delivered = 0;
    client_t *target = client_acquire(to);           /* pins the receiver */
    if (target != NULL) {
        /*
         * EXACTLY-ONCE: claim the delivery BEFORE writing to the socket.
         * Why it is needed: this thread may be descheduled between the save
         * above and the lookup; meanwhile the receiver can log in, have this
         * very message delivered by its login flush, and become ready.  Both
         * paths would then send it.  store_claim_delivered is an atomic
         * test-and-set under the storage mutex: only one path gets 1.
         */
        int claim = store_claim_delivered(rec.id);
        if (claim == 1) {
            snprintf(line, sizeof line, "%s %s %s", RSP_MSG, c->username, text);
            if (client_send(target, line) == 0)
                delivered = 1;
            else
                store_release_claim(rec.id);          /* stays undelivered */
        } else if (claim == 0) {
            delivered = 1;                            /* login flush sent it already */
        }
        client_release(target);
    }

    server_log("%s -> %s: message sent (%s)", c->username, to,
               delivered ? "delivered" : "queued, receiver offline");
    snprintf(line, sizeof line, delivered ? "delivered to %s"
                                          : "queued for %s (offline)", to);
    return reply_ok(c, line);
}

/*
 * handle_get - GET <user>: send the conversation, then HISTEND.
 * The history is copied out of storage first, so the network writes happen
 * without any storage lock; the whole reply is written under the client's
 * send_mutex so a concurrent MSG push cannot land in the middle of it.
 * Locks: storage mutex (inside store_get_history), then send_mutex (separately).
 */
static int handle_get(client_t *c, const char *other)
{
    char line[PROTO_LINE_BUF];
    msg_record_t *recs = NULL;
    size_t n = 0;
    int rc = 0;

    if (!users_is_valid(other)) {
        snprintf(line, sizeof line, "unknown user '%s'", other);
        return reply_err(c, line);
    }
    if (store_get_history(c->username, other, &recs, &n) != 0)
        return reply_err(c, "could not read history");

    pthread_mutex_lock(&c->send_mutex);
    for (size_t i = 0; i < n && rc == 0; i++) {
        snprintf(line, sizeof line, "%s %lld %s %s %s", RSP_HIST,
                 (long long)recs[i].timestamp, recs[i].sender,
                 recs[i].receiver, recs[i].text);
        rc = send_line(c->fd, line);
    }
    if (rc == 0) {
        snprintf(line, sizeof line, "%s %zu", RSP_HISTEND, n);
        rc = send_line(c->fd, line);
    }
    pthread_mutex_unlock(&c->send_mutex);
    store_free_records(recs);

    server_log("%s requested history with %s (%zu message(s))", c->username, other, n);
    return rc;
}

/*
 * handle_del - DEL <user>: delete the conversation from the server.
 * Locks: storage mutex (inside store_delete_history); send_mutex for the reply.
 */
static int handle_del(client_t *c, const char *other)
{
    char line[PROTO_LINE_BUF];

    if (!users_is_valid(other)) {
        snprintf(line, sizeof line, "unknown user '%s'", other);
        return reply_err(c, line);
    }
    long n = store_delete_history(c->username, other);
    if (n < 0)
        return reply_err(c, "could not delete messages");
    server_log("%s deleted %ld message(s) with %s", c->username, n, other);
    snprintf(line, sizeof line, "deleted %ld message(s)", n);
    return reply_ok(c, line);
}

/*
 * handle_users - USERS: reply "USERLIST a,b,c".
 * Locks: online mutex (inside clients_online_names), then send_mutex.
 */
static int handle_users(client_t *c)
{
    char names[MAX_CLIENTS * (PROTO_MAX_USERNAME + 1) + 1];
    char line[sizeof names + 16];

    clients_online_names(names, sizeof names);
    snprintf(line, sizeof line, "%s %s", RSP_USERLIST, names);
    return client_send(c, line);
}

/*
 * command_handle_line - parse one request line and run it.
 *
 * Order of checks: syntax (proto_parse_request) -> login state -> handler.
 * Params: c the client, line the request without '\n' (modified in place).
 * Returns 0 to keep serving this client, -1 to drop the connection.
 * Locks: none directly (see the file header).
 */
int command_handle_line(client_t *c, char *line)
{
    proto_request_t req;
    proto_err_t     pe = proto_parse_request(line, &req);

    if (pe != PROTO_OK)
        return reply_err(c, proto_strerror(pe));

    if (!c->logged_in && req.cmd != PCMD_LOGIN)
        return reply_err(c, "not logged in: send LOGIN <user> first");

    switch (req.cmd) {
    case PCMD_LOGIN:
        if (c->logged_in)
            return reply_err(c, "already logged in");
        return handle_login(c, req.user);        /* -1: failed login, hang up */
    case PCMD_SEND:
        return handle_send(c, req.user, req.text);
    case PCMD_GET:
        return handle_get(c, req.user);
    case PCMD_DEL:
        return handle_del(c, req.user);
    case PCMD_USERS:
        return handle_users(c);
    case PCMD_QUIT:
        reply_ok(c, "bye");
        return -1;
    default:
        return reply_err(c, "unknown command");
    }
}
