/*
 * storage.h - persistent message store + list of valid users.
 *
 * Storage is the ONLY module that touches the message file.  All messages
 * live on the server; clients keep nothing.
 *
 * File format (messages.db) - one record per line:
 *
 *     id|sender|receiver|timestamp|delivered|text
 *
 *   id         increasing integer, unique, never reused
 *   sender     username (no '|', see proto_valid_username)
 *   receiver   username
 *   timestamp  Unix epoch seconds
 *   delivered  single character '0' (waiting) or '1' (delivered)
 *   text       the message; it is the LAST field so it may contain '|'
 *
 * The whole file is also kept in memory (an array of msg_record_t) so reads
 * are fast; every change is written through to the file before the call
 * returns.  See docs/DESIGN.md for the details and the limitations.
 *
 * Concurrency: every function takes the module's mutex (g_store_mutex) or the
 * users mutex (g_users_mutex) internally, so callers need no locking of their
 * own.  Both are LEAF locks: nothing else is acquired while they are held.
 * Server lock order: online-list mutex  ->  storage mutex   (never reversed).
 */
#ifndef STORAGE_H
#define STORAGE_H

#include <stddef.h>
#include <time.h>

#include "protocol.h"

/* One stored message. */
typedef struct {
    long   id;
    char   sender[PROTO_MAX_USERNAME + 1];
    char   receiver[PROTO_MAX_USERNAME + 1];
    time_t timestamp;
    int    delivered;                 /* 0 / 1                              */
    char   text[PROTO_MAX_MSG + 1];
    long   flag_off;                  /* INTERNAL: file offset of the '0'/'1' */
} msg_record_t;

/* ---- message store ---------------------------------------------------- */

/* Open (create if missing) the message file and load it.  0 / -1. */
int  store_open(const char *path);

/* Flush and close the message file; frees the in-memory copy. */
void store_close(void);

/*
 * Append a new UNDELIVERED message and write it to disk.
 * `out` (optional) receives the stored record.  Returns 0 / -1.
 */
int  store_save_msg(const char *from, const char *to, const char *text,
                    msg_record_t *out);

/*
 * All messages exchanged between `a` and `b` in BOTH directions, oldest
 * first.  *out is a malloc'ed array (free with store_free_records) and
 * *count its length (0 -> *out may be NULL).  Returns 0 / -1.
 */
int  store_get_history(const char *a, const char *b,
                       msg_record_t **out, size_t *count);

/*
 * Delete every message between `a` and `b` (both directions).  The file is
 * rewritten atomically (temp file + rename).  Returns the number of deleted
 * messages, or -1 on I/O error (nothing is changed in that case).
 */
long store_delete_history(const char *a, const char *b);

/* Undelivered messages addressed to `user`, oldest first.  Same ownership
 * rules as store_get_history.  Returns 0 / -1. */
int  store_get_unread(const char *user, msg_record_t **out, size_t *count);

/* How many undelivered messages are waiting for `user`. */
size_t store_count_unread(const char *user);

/* Mark message `id` delivered (one byte rewritten in place).
 * Returns 0 on success (or if already delivered), -1 if `id` no longer
 * exists (e.g. it was deleted meanwhile) or on I/O error. */
int  store_mark_delivered(long id);

/*
 * EXACTLY-ONCE DELIVERY: atomically "claim" the right to deliver message `id`.
 * This is a test-and-set of the delivered flag done while holding the storage
 * mutex, so of several threads that try to deliver the same message (a sender
 * pushing it live, the receiver's login flush) exactly ONE gets 1.
 *   returns 1  this caller flipped delivered 0 -> 1 and must now send it
 *           0  somebody else already delivered it: do NOT send
 *          -1  no such message (deleted meanwhile) or I/O error: do not send
 * If the caller then fails to write the message to the socket it must undo the
 * claim with store_release_claim() so the message is delivered at next login.
 */
int  store_claim_delivered(long id);

/* Undo a successful store_claim_delivered (flag 1 -> 0).  0 / -1. */
int  store_release_claim(long id);

/* Free an array returned by store_get_history / store_get_unread. */
void store_free_records(msg_record_t *recs);

/* ---- valid users ------------------------------------------------------ */

/* Load usernames (one per line, '#' comments / blanks ignored). Returns the
 * number of users loaded or -1 if the file cannot be read. */
int    users_load(const char *path);

/* 1 if `name` is one of the loaded users, else 0. */
int    users_is_valid(const char *name);

/* Number of loaded users. */
size_t users_count(void);

/* Release the user list. */
void   users_free(void);

#endif /* STORAGE_H */
