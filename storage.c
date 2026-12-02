/*
 * storage.c - persistent message store (flat file) and the valid-user list.
 *
 * Design in one paragraph: the file messages.db is the durable copy, an array
 * g_recs[] in memory is the working copy.  store_save_msg appends one line to
 * the file; store_mark_delivered overwrites the single '0' byte of that line
 * with '1' (every record remembers the file offset of that byte); and
 * store_delete_history rewrites the whole file to a temporary file and
 * rename()s it over the old one, which is atomic on POSIX.
 *
 * LOCKING: g_store_mutex protects g_recs, g_count, g_cap, g_next_id, g_fp and
 * g_path.  g_users_mutex protects g_users / g_user_count.  Both are leaf
 * locks (no other lock is taken while holding them, and they are never held
 * together), so they can never take part in a deadlock.  Every public function
 * takes the lock itself; helpers named *_locked require the caller to hold it.
 */
#include "storage.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Message store                                                      */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_store_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE          *g_fp;                 /* message file, opened "r+"   */
static char           g_path[512];
static msg_record_t  *g_recs;               /* sorted by id (insert order) */
static size_t         g_count;
static size_t         g_cap;
static long           g_next_id = 1;

/*
 * format_record - render a record as one file line (with trailing '\n').
 * Params: r record, buf/bufsz output, flag_pos receives the byte offset of the
 *         delivered flag inside the produced line.
 * Returns the line length, or 0 if it does not fit.
 * Locks: none (pure function).
 */
static size_t format_record(const msg_record_t *r, char *buf, size_t bufsz,
                            size_t *flag_pos)
{
    int prefix = snprintf(buf, bufsz, "%ld|%s|%s|%lld|", r->id, r->sender,
                          r->receiver, (long long)r->timestamp);
    if (prefix < 0 || (size_t)prefix >= bufsz)
        return 0;
    int total = snprintf(buf + prefix, bufsz - (size_t)prefix, "%d|%s\n",
                         r->delivered ? 1 : 0, r->text);
    if (total < 0 || (size_t)(prefix + total) >= bufsz)
        return 0;
    *flag_pos = (size_t)prefix;
    return (size_t)(prefix + total);
}

/*
 * parse_record - parse one file line (without '\n') into `r`.
 * Returns 0 on success, -1 if the line is malformed.  Locks: none.
 */
static int parse_record(char *line, msg_record_t *r)
{
    char *p = line, *f[5] = { NULL, NULL, NULL, NULL, NULL };
    for (int i = 0; i < 5; i++) {              /* split off the 5 fields   */
        char *bar = strchr(p, '|');
        if (bar == NULL)
            return -1;
        *bar = '\0';
        f[i] = p;
        p = bar + 1;
    }
    /* p now points at the text (which may itself contain '|'). */
    char *end;
    errno = 0;
    long id = strtol(f[0], &end, 10);
    if (errno != 0 || *end != '\0' || id <= 0)
        return -1;
    long long ts = strtoll(f[3], &end, 10);
    if (*end != '\0')
        return -1;
    if (!proto_valid_username(f[1]) || !proto_valid_username(f[2]))
        return -1;
    if ((f[4][0] != '0' && f[4][0] != '1') || f[4][1] != '\0')
        return -1;
    if (strlen(p) > PROTO_MAX_MSG)
        return -1;

    r->id = id;
    proto_strlcpy(r->sender, sizeof r->sender, f[1]);
    proto_strlcpy(r->receiver, sizeof r->receiver, f[2]);
    r->timestamp = (time_t)ts;
    r->delivered = (f[4][0] == '1');
    proto_strlcpy(r->text, sizeof r->text, p);
    r->flag_off = 0;
    return 0;
}

/*
 * grow_locked - make room for one more record.  Returns 0 / -1.
 * Locks: caller holds g_store_mutex.
 */
static int grow_locked(void)
{
    if (g_count < g_cap)
        return 0;
    size_t ncap = g_cap ? g_cap * 2 : 256;
    msg_record_t *n = realloc(g_recs, ncap * sizeof *n);
    if (n == NULL)
        return -1;
    g_recs = n;
    g_cap  = ncap;
    return 0;
}

/*
 * store_open - open (creating if needed) the message file and load it.
 *
 * A record cut off by a crash (last line without '\n') is removed from the
 * file; corrupt lines elsewhere are skipped with a warning (they disappear the
 * next time the file is rewritten by store_delete_history).
 *
 * Params: path message file.  Returns 0 / -1.
 * Locks: takes g_store_mutex.
 */
int store_open(const char *path)
{
    int rc = -1;
    pthread_mutex_lock(&g_store_mutex);

    if (g_fp != NULL) {                         /* already open */
        pthread_mutex_unlock(&g_store_mutex);
        return -1;
    }
    proto_strlcpy(g_path, sizeof g_path, path);
    g_count = 0;
    g_next_id = 1;

    FILE *touch = fopen(path, "a");             /* create if missing */
    if (touch == NULL) {
        perror("store_open: create");
        goto out;
    }
    fclose(touch);

    g_fp = fopen(path, "r+");
    if (g_fp == NULL) {
        perror("store_open: open");
        goto out;
    }

    char  *line = NULL;
    size_t cap = 0;
    long   line_start = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, g_fp)) > 0) {
        long next_start = line_start + (long)n;
        if (line[n - 1] != '\n') {              /* torn last record: drop it */
            fprintf(stderr, "[STORE] dropping incomplete last record\n");
            if (ftruncate(fileno(g_fp), line_start) != 0)
                perror("ftruncate");
            break;
        }
        line[n - 1] = '\0';
        msg_record_t rec;
        if (parse_record(line, &rec) != 0) {
            fprintf(stderr, "[STORE] skipping corrupt line at offset %ld\n",
                    line_start);
        } else if (grow_locked() == 0) {
            /* flag offset = start of line + length of "id|s|r|ts|" prefix */
            size_t fpos;
            char tmp[PROTO_MAX_MSG + 256];
            rec.delivered = rec.delivered ? 1 : 0;
            format_record(&rec, tmp, sizeof tmp, &fpos);
            rec.flag_off = line_start + (long)fpos;
            g_recs[g_count++] = rec;
            if (rec.id >= g_next_id)
                g_next_id = rec.id + 1;
        }
        line_start = next_start;
    }
    free(line);
    rc = 0;

out:
    if (rc != 0 && g_fp != NULL) {
        fclose(g_fp);
        g_fp = NULL;
    }
    pthread_mutex_unlock(&g_store_mutex);
    return rc;
}

/*
 * store_close - close the file and free the in-memory records.
 * Locks: takes g_store_mutex.
 */
void store_close(void)
{
    pthread_mutex_lock(&g_store_mutex);
    if (g_fp != NULL) {
        fflush(g_fp);
        fclose(g_fp);
        g_fp = NULL;
    }
    free(g_recs);
    g_recs = NULL;
    g_count = g_cap = 0;
    pthread_mutex_unlock(&g_store_mutex);
}

/*
 * store_save_msg - append one undelivered message (memory + file).
 *
 * Params: from/to valid usernames, text validated message text,
 *         out optional copy of the stored record.
 * Returns 0 / -1.  The record is flushed to the OS before returning, so it
 * survives a crash of the server process (not a power failure: no fsync).
 * Locks: takes g_store_mutex.
 */
int store_save_msg(const char *from, const char *to, const char *text,
                   msg_record_t *out)
{
    int rc = -1;
    pthread_mutex_lock(&g_store_mutex);
    if (g_fp == NULL || grow_locked() != 0)
        goto out;

    msg_record_t rec;
    memset(&rec, 0, sizeof rec);
    rec.id = g_next_id;
    proto_strlcpy(rec.sender, sizeof rec.sender, from);
    proto_strlcpy(rec.receiver, sizeof rec.receiver, to);
    proto_strlcpy(rec.text, sizeof rec.text, text);
    rec.timestamp = time(NULL);
    rec.delivered = 0;

    char   line[PROTO_MAX_MSG + 256];
    size_t fpos;
    size_t len = format_record(&rec, line, sizeof line, &fpos);
    if (len == 0)
        goto out;

    if (fseek(g_fp, 0, SEEK_END) != 0)
        goto out;
    long off = ftell(g_fp);
    if (off < 0 || fwrite(line, 1, len, g_fp) != len || fflush(g_fp) != 0) {
        /* Try to cut a partially written record off again. */
        if (off >= 0 && ftruncate(fileno(g_fp), off) != 0)
            perror("ftruncate");
        goto out;
    }
    rec.flag_off = off + (long)fpos;
    g_recs[g_count++] = rec;
    g_next_id++;
    if (out != NULL)
        *out = rec;
    rc = 0;
out:
    pthread_mutex_unlock(&g_store_mutex);
    return rc;
}

/*
 * copy_matching_locked - helper for the two query functions.
 * Copies every record for which `pred` says yes into a fresh array.
 * Locks: caller holds g_store_mutex.
 */
typedef int (*pred_fn)(const msg_record_t *r, const char *a, const char *b);

static int copy_matching_locked(pred_fn pred, const char *a, const char *b,
                                msg_record_t **out, size_t *count)
{
    size_t n = 0;
    for (size_t i = 0; i < g_count; i++)
        if (pred(&g_recs[i], a, b))
            n++;
    *out = NULL;
    *count = n;
    if (n == 0)
        return 0;
    msg_record_t *arr = malloc(n * sizeof *arr);
    if (arr == NULL)
        return -1;
    size_t k = 0;
    for (size_t i = 0; i < g_count; i++)
        if (pred(&g_recs[i], a, b))
            arr[k++] = g_recs[i];
    *out = arr;
    return 0;
}

/* Predicate: record is between users a and b (either direction). */
static int pred_between(const msg_record_t *r, const char *a, const char *b)
{
    return (strcmp(r->sender, a) == 0 && strcmp(r->receiver, b) == 0) ||
           (strcmp(r->sender, b) == 0 && strcmp(r->receiver, a) == 0);
}

/* Predicate: record is an undelivered message for user a. */
static int pred_unread(const msg_record_t *r, const char *a, const char *b)
{
    (void)b;
    return !r->delivered && strcmp(r->receiver, a) == 0;
}

/*
 * store_get_history - conversation between a and b, oldest first.
 * Params: a,b usernames; out/count result (see storage.h).
 * Locks: takes g_store_mutex (held only while copying; the caller sends the
 * copy over the network afterwards, never while holding this mutex).
 */
int store_get_history(const char *a, const char *b,
                      msg_record_t **out, size_t *count)
{
    pthread_mutex_lock(&g_store_mutex);
    int rc = copy_matching_locked(pred_between, a, b, out, count);
    pthread_mutex_unlock(&g_store_mutex);
    return rc;
}

/*
 * store_get_unread - undelivered messages for `user`, oldest first.
 * Params/Locks: as store_get_history.
 */
int store_get_unread(const char *user, msg_record_t **out, size_t *count)
{
    pthread_mutex_lock(&g_store_mutex);
    int rc = copy_matching_locked(pred_unread, user, NULL, out, count);
    pthread_mutex_unlock(&g_store_mutex);
    return rc;
}

/*
 * store_count_unread - number of undelivered messages for `user`.
 * Locks: takes g_store_mutex.
 */
size_t store_count_unread(const char *user)
{
    size_t n = 0;
    pthread_mutex_lock(&g_store_mutex);
    for (size_t i = 0; i < g_count; i++)
        if (pred_unread(&g_recs[i], user, NULL))
            n++;
    pthread_mutex_unlock(&g_store_mutex);
    return n;
}

/*
 * store_free_records - free an array from store_get_history/store_get_unread.
 * Locks: none.
 */
void store_free_records(msg_record_t *recs)
{
    free(recs);
}

/*
 * set_delivered - the one place that changes a record's delivered flag.
 *
 * Ids are sorted, so a binary search finds the record; the flag is a single
 * byte at a known file offset, so it is updated in place and flushed.
 * Params: id message id, value 1 (delivered) or 0 (not delivered).
 * Returns 1 if the flag was changed, 0 if it already had that value,
 * -1 if the id does not exist or on I/O error.
 * Locks: takes g_store_mutex (this is what makes claim = atomic test-and-set).
 */
static int set_delivered(long id, int value)
{
    int rc = -1;
    pthread_mutex_lock(&g_store_mutex);
    size_t lo = 0, hi = g_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_recs[mid].id < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < g_count && g_recs[lo].id == id && g_fp != NULL) {
        if (g_recs[lo].delivered == value) {
            rc = 0;                                   /* nothing to do */
        } else if (fseek(g_fp, g_recs[lo].flag_off, SEEK_SET) == 0 &&
                   fputc(value ? '1' : '0', g_fp) != EOF && fflush(g_fp) == 0) {
            g_recs[lo].delivered = value;
            rc = 1;                                   /* we changed it */
        }
    }
    pthread_mutex_unlock(&g_store_mutex);
    return rc;
}

/* store_mark_delivered - set delivered=1 (idempotent).  0 / -1. */
int store_mark_delivered(long id)
{
    return set_delivered(id, 1) >= 0 ? 0 : -1;
}

/* store_claim_delivered - atomic test-and-set, see storage.h.  1 / 0 / -1. */
int store_claim_delivered(long id)
{
    return set_delivered(id, 1);
}

/* store_release_claim - undo a claim (delivered 1 -> 0).  0 / -1. */
int store_release_claim(long id)
{
    return set_delivered(id, 0) >= 0 ? 0 : -1;
}

/*
 * rewrite_file_locked - write `recs[0..n)` to "<path>.tmp", fsync it,
 * rename() it over the real file and reopen the stream.  On success the
 * records' flag_off fields are updated; on failure the old file is untouched.
 * Locks: caller holds g_store_mutex.
 */
static int rewrite_file_locked(msg_record_t *recs, size_t n)
{
    char tmp_path[sizeof g_path + 8];
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", g_path);

    FILE *tf = fopen(tmp_path, "w");
    if (tf == NULL)
        return -1;

    long *offs = malloc((n ? n : 1) * sizeof *offs);
    if (offs == NULL) {
        fclose(tf);
        unlink(tmp_path);
        return -1;
    }

    long off = 0;
    int  ok = 1;
    for (size_t i = 0; i < n && ok; i++) {
        char   line[PROTO_MAX_MSG + 256];
        size_t fpos;
        size_t len = format_record(&recs[i], line, sizeof line, &fpos);
        if (len == 0 || fwrite(line, 1, len, tf) != len) {
            ok = 0;
            break;
        }
        offs[i] = off + (long)fpos;
        off += (long)len;
    }
    if (ok && (fflush(tf) != 0 || fsync(fileno(tf)) != 0))
        ok = 0;
    if (fclose(tf) != 0)
        ok = 0;
    if (ok && rename(tmp_path, g_path) != 0)
        ok = 0;
    if (!ok) {
        free(offs);
        unlink(tmp_path);
        return -1;
    }

    /* The old stream still points at the unlinked inode: reopen. */
    FILE *nf = fopen(g_path, "r+");
    if (nf == NULL) {
        free(offs);
        return -1;
    }
    fclose(g_fp);
    g_fp = nf;
    for (size_t i = 0; i < n; i++)
        recs[i].flag_off = offs[i];
    free(offs);
    return 0;
}

/*
 * store_delete_history - delete all messages between a and b.
 *
 * Builds the list of records to KEEP, writes it with rewrite_file_locked and
 * only then swaps it in, so a failure leaves memory and file unchanged.
 * Params: a,b usernames.  Returns number deleted, or -1.
 * Locks: takes g_store_mutex (held during the file rewrite).
 */
long store_delete_history(const char *a, const char *b)
{
    long rc = -1;
    pthread_mutex_lock(&g_store_mutex);
    if (g_fp == NULL)
        goto out;

    size_t kept = 0;
    msg_record_t *keep = malloc((g_count ? g_count : 1) * sizeof *keep);
    if (keep == NULL)
        goto out;
    for (size_t i = 0; i < g_count; i++)
        if (!pred_between(&g_recs[i], a, b))
            keep[kept++] = g_recs[i];

    long deleted = (long)(g_count - kept);
    if (deleted == 0) {
        free(keep);
        rc = 0;
        goto out;
    }
    if (rewrite_file_locked(keep, kept) != 0) {
        free(keep);
        goto out;
    }
    /* Swap: `keep` becomes the working array (g_cap must cover it). */
    free(g_recs);
    g_recs  = keep;
    g_count = kept;
    g_cap   = g_count ? g_count : 1;
    rc = deleted;
out:
    pthread_mutex_unlock(&g_store_mutex);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Valid users                                                        */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_users_mutex = PTHREAD_MUTEX_INITIALIZER;
static char          (*g_users)[PROTO_MAX_USERNAME + 1];
static size_t          g_user_count;

/*
 * users_load - read the valid usernames from `path`.
 * One name per line; surrounding whitespace is trimmed, blank lines and lines
 * starting with '#' are ignored, invalid names are skipped with a warning.
 * Params: path users.txt.  Returns the number loaded or -1.
 * Locks: takes g_users_mutex.
 */
int users_load(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -1;

    pthread_mutex_lock(&g_users_mutex);
    free(g_users);
    g_users = NULL;
    g_user_count = 0;
    size_t cap = 0;

    char buf[256];
    while (fgets(buf, sizeof buf, f) != NULL) {
        char *s = buf;
        while (*s == ' ' || *s == '\t')
            s++;
        size_t len = strlen(s);
        while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                           s[len - 1] == ' ' || s[len - 1] == '\t'))
            s[--len] = '\0';
        if (len == 0 || s[0] == '#')
            continue;
        if (!proto_valid_username(s)) {
            fprintf(stderr, "[STORE] ignoring invalid username in %s: '%s'\n",
                    path, s);
            continue;
        }
        if (g_user_count == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            void *n = realloc(g_users, ncap * sizeof *g_users);
            if (n == NULL)
                break;
            g_users = n;
            cap = ncap;
        }
        proto_strlcpy(g_users[g_user_count++], sizeof g_users[0], s);
    }
    int count = (int)g_user_count;
    pthread_mutex_unlock(&g_users_mutex);
    fclose(f);
    return count;
}

/*
 * users_is_valid - is `name` in users.txt?  (exact, case-sensitive match)
 * Locks: takes g_users_mutex.
 */
int users_is_valid(const char *name)
{
    int found = 0;
    pthread_mutex_lock(&g_users_mutex);
    for (size_t i = 0; i < g_user_count && !found; i++)
        found = (strcmp(g_users[i], name) == 0);
    pthread_mutex_unlock(&g_users_mutex);
    return found;
}

/* users_count - number of loaded users.  Locks: takes g_users_mutex. */
size_t users_count(void)
{
    pthread_mutex_lock(&g_users_mutex);
    size_t n = g_user_count;
    pthread_mutex_unlock(&g_users_mutex);
    return n;
}

/* users_free - drop the user list.  Locks: takes g_users_mutex. */
void users_free(void)
{
    pthread_mutex_lock(&g_users_mutex);
    free(g_users);
    g_users = NULL;
    g_user_count = 0;
    pthread_mutex_unlock(&g_users_mutex);
}
