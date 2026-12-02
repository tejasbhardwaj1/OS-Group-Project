/*
 * test_storage.c - unit tests for storage.c (message store + user list).
 * Covers: save, history in both directions, delete, unread/delivered flags,
 * persistence across close/reopen, crash recovery of a torn last line,
 * '|' inside text, concurrent saves from several threads.
 * Run through `make test`; exit code 0 = all passed.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "storage.h"
#include "test_util.h"

static char g_db[64];

/* fresh_db - remove any old file and open an empty store. */
static void fresh_db(void)
{
    unlink(g_db);
    CHECK_EQ_INT(store_open(g_db), 0);
}

static void test_save_and_history(void)
{
    TEST("save + history in both directions, in order");
    fresh_db();
    msg_record_t r1, r2, r3, r4;
    CHECK_EQ_INT(store_save_msg("alice", "bob", "hello bob", &r1), 0);
    CHECK_EQ_INT(store_save_msg("bob", "alice", "hi alice", &r2), 0);
    CHECK_EQ_INT(store_save_msg("alice", "carol", "unrelated", &r3), 0);
    CHECK_EQ_INT(store_save_msg("alice", "bob", "with | pipe | chars", &r4), 0);
    CHECK(r1.id < r2.id && r2.id < r3.id && r3.id < r4.id);
    CHECK_EQ_INT(r1.delivered, 0);

    msg_record_t *h = NULL;
    size_t n = 0;
    CHECK_EQ_INT(store_get_history("alice", "bob", &h, &n), 0);
    CHECK_EQ_INT(n, 3);
    if (n == 3) {
        CHECK_EQ_STR(h[0].text, "hello bob");
        CHECK_EQ_STR(h[1].text, "hi alice");
        CHECK_EQ_STR(h[1].sender, "bob");
        CHECK_EQ_STR(h[2].text, "with | pipe | chars");
    }
    store_free_records(h);

    /* the same conversation seen from the other side */
    CHECK_EQ_INT(store_get_history("bob", "alice", &h, &n), 0);
    CHECK_EQ_INT(n, 3);
    store_free_records(h);

    CHECK_EQ_INT(store_get_history("dave", "eve", &h, &n), 0);
    CHECK_EQ_INT(n, 0);
    store_free_records(h);
    store_close();
}

static void test_unread_and_delivered(void)
{
    TEST("unread / mark_delivered");
    fresh_db();
    msg_record_t a, b, c;
    store_save_msg("alice", "bob", "one", &a);
    store_save_msg("carol", "bob", "two", &b);
    store_save_msg("bob", "alice", "three", &c);

    CHECK_EQ_INT(store_count_unread("bob"), 2);
    CHECK_EQ_INT(store_count_unread("alice"), 1);
    CHECK_EQ_INT(store_count_unread("nobody"), 0);

    msg_record_t *u = NULL;
    size_t n = 0;
    CHECK_EQ_INT(store_get_unread("bob", &u, &n), 0);
    CHECK_EQ_INT(n, 2);
    if (n == 2) {
        CHECK_EQ_STR(u[0].text, "one");
        CHECK_EQ_STR(u[1].text, "two");
    }
    store_free_records(u);

    CHECK_EQ_INT(store_mark_delivered(a.id), 0);
    CHECK_EQ_INT(store_mark_delivered(a.id), 0);          /* idempotent */
    CHECK_EQ_INT(store_count_unread("bob"), 1);
    CHECK_EQ_INT(store_mark_delivered(99999), -1);        /* unknown id */
    CHECK_EQ_INT(store_mark_delivered(b.id), 0);
    CHECK_EQ_INT(store_count_unread("bob"), 0);
    store_close();
}

static void test_claim(void)
{
    TEST("claim_delivered is an atomic test-and-set (exactly-once delivery)");
    fresh_db();
    msg_record_t a;
    store_save_msg("alice", "bob", "claim me", &a);

    CHECK_EQ_INT(store_claim_delivered(a.id), 1);        /* first caller wins   */
    CHECK_EQ_INT(store_claim_delivered(a.id), 0);        /* second caller loses */
    CHECK_EQ_INT(store_count_unread("bob"), 0);
    CHECK_EQ_INT(store_release_claim(a.id), 0);          /* send failed: undo   */
    CHECK_EQ_INT(store_count_unread("bob"), 1);
    CHECK_EQ_INT(store_claim_delivered(a.id), 1);        /* can be claimed again */
    CHECK_EQ_INT(store_claim_delivered(424242), -1);     /* unknown id          */
    store_close();

    CHECK_EQ_INT(store_open(g_db), 0);                   /* flag persisted      */
    CHECK_EQ_INT(store_count_unread("bob"), 0);
    store_close();
}

static void *claimer(void *arg)
{
    long id = (long)arg;
    return (void *)(long)store_claim_delivered(id);
}

#define CLAIMERS 16
static void test_claim_race(void)
{
    TEST("16 threads claim the same message: exactly one wins");
    fresh_db();
    msg_record_t a;
    store_save_msg("alice", "bob", "contended", &a);
    pthread_t th[CLAIMERS];
    for (int i = 0; i < CLAIMERS; i++)
        pthread_create(&th[i], NULL, claimer, (void *)a.id);
    int winners = 0;
    for (int i = 0; i < CLAIMERS; i++) {
        void *r;
        pthread_join(th[i], &r);
        if ((long)r == 1)
            winners++;
    }
    CHECK_EQ_INT(winners, 1);
    store_close();
}

static void test_delete(void)
{
    TEST("delete removes both directions, keeps others");
    fresh_db();
    store_save_msg("alice", "bob", "a1", NULL);
    store_save_msg("bob", "alice", "b1", NULL);
    store_save_msg("alice", "carol", "keep me", NULL);
    msg_record_t last;
    store_save_msg("carol", "alice", "keep me too", &last);

    CHECK_EQ_INT(store_delete_history("bob", "alice"), 2);
    CHECK_EQ_INT(store_delete_history("bob", "alice"), 0);

    msg_record_t *h = NULL;
    size_t n = 0;
    store_get_history("alice", "bob", &h, &n);
    CHECK_EQ_INT(n, 0);
    store_free_records(h);
    store_get_history("alice", "carol", &h, &n);
    CHECK_EQ_INT(n, 2);
    store_free_records(h);

    /* in-place flag updates must still work after the file was rewritten */
    CHECK_EQ_INT(store_mark_delivered(last.id), 0);
    CHECK_EQ_INT(store_count_unread("alice"), 0);
    CHECK_EQ_INT(store_count_unread("carol"), 1);

    /* ids are never reused */
    msg_record_t nw;
    store_save_msg("alice", "bob", "after delete", &nw);
    CHECK(nw.id > last.id);
    store_close();
}

static void test_persistence(void)
{
    TEST("data (incl. delivered flags and deletes) survives close/reopen");
    fresh_db();
    msg_record_t a, b;
    store_save_msg("alice", "bob", "persist one", &a);
    store_save_msg("alice", "bob", "persist two", &b);
    store_save_msg("eve", "frank", "to be deleted", NULL);
    store_mark_delivered(a.id);
    store_delete_history("eve", "frank");
    store_close();

    CHECK_EQ_INT(store_open(g_db), 0);
    msg_record_t *h = NULL;
    size_t n = 0;
    store_get_history("alice", "bob", &h, &n);
    CHECK_EQ_INT(n, 2);
    if (n == 2) {
        CHECK_EQ_STR(h[0].text, "persist one");
        CHECK_EQ_INT(h[0].delivered, 1);
        CHECK_EQ_INT(h[1].delivered, 0);
        CHECK_EQ_INT(h[0].id, a.id);
    }
    store_free_records(h);
    store_get_history("eve", "frank", &h, &n);
    CHECK_EQ_INT(n, 0);
    store_free_records(h);

    /* new ids continue after the highest stored id */
    msg_record_t c;
    store_save_msg("bob", "alice", "new after reopen", &c);
    CHECK(c.id > b.id);
    store_mark_delivered(b.id);                   /* flag offset after reload */
    store_close();

    CHECK_EQ_INT(store_open(g_db), 0);
    CHECK_EQ_INT(store_count_unread("bob"), 0);
    CHECK_EQ_INT(store_count_unread("alice"), 1); /* only "new after reopen" */
    store_close();
}

static void test_torn_last_line(void)
{
    TEST("a half-written last record (crash) is discarded on open");
    fresh_db();
    store_save_msg("alice", "bob", "complete", NULL);
    store_close();

    FILE *f = fopen(g_db, "a");
    fputs("7|alice|bob|1700000000|0|torn mess", f);   /* no newline */
    fclose(f);

    CHECK_EQ_INT(store_open(g_db), 0);
    msg_record_t *h = NULL;
    size_t n = 0;
    store_get_history("alice", "bob", &h, &n);
    CHECK_EQ_INT(n, 1);
    store_free_records(h);
    store_save_msg("alice", "bob", "after repair", NULL);
    store_close();

    CHECK_EQ_INT(store_open(g_db), 0);
    store_get_history("alice", "bob", &h, &n);
    CHECK_EQ_INT(n, 2);
    store_free_records(h);
    store_close();
}

#define NTHREADS 8
#define PER_THREAD 200

static void *saver(void *arg)
{
    long t = (long)arg;
    char text[64];
    for (int i = 0; i < PER_THREAD; i++) {
        snprintf(text, sizeof text, "t%ld-m%d", t, i);
        store_save_msg("alice", "bob", text, NULL);
    }
    return NULL;
}

static void test_concurrent_saves(void)
{
    TEST("concurrent saves from 8 threads: no loss, unique ids");
    fresh_db();
    pthread_t th[NTHREADS];
    for (long i = 0; i < NTHREADS; i++)
        pthread_create(&th[i], NULL, saver, (void *)i);
    for (int i = 0; i < NTHREADS; i++)
        pthread_join(th[i], NULL);

    msg_record_t *h = NULL;
    size_t n = 0;
    store_get_history("alice", "bob", &h, &n);
    CHECK_EQ_INT(n, NTHREADS * PER_THREAD);
    int ids_ok = 1;
    for (size_t i = 1; i < n; i++)
        if (h[i].id != h[i - 1].id + 1)
            ids_ok = 0;
    CHECK(ids_ok);
    store_free_records(h);
    store_close();

    CHECK_EQ_INT(store_open(g_db), 0);               /* file is consistent */
    store_get_history("alice", "bob", &h, &n);
    CHECK_EQ_INT(n, NTHREADS * PER_THREAD);
    store_free_records(h);
    store_close();
}

static void test_users(void)
{
    TEST("users list loading and lookup");
    char upath[80];
    snprintf(upath, sizeof upath, "%s.users", g_db);
    FILE *f = fopen(upath, "w");
    fputs("# comment\nalice\n  bob  \n\ncarol\r\nbad name\nthis_name_is_way_too_long_for_the_protocol_limit\n", f);
    fclose(f);

    CHECK_EQ_INT(users_load(upath), 3);
    CHECK_EQ_INT(users_count(), 3);
    CHECK(users_is_valid("alice"));
    CHECK(users_is_valid("bob"));
    CHECK(users_is_valid("carol"));
    CHECK(!users_is_valid("mallory"));
    CHECK(!users_is_valid("Alice"));                  /* case sensitive */
    CHECK(!users_is_valid(""));
    CHECK_EQ_INT(users_load("/nonexistent/users.txt"), -1);
    users_free();
    CHECK(!users_is_valid("alice"));
    unlink(upath);
}

int main(void)
{
    snprintf(g_db, sizeof g_db, "test_storage_%d.db", (int)getpid());
    test_save_and_history();
    test_unread_and_delivered();
    test_claim();
    test_claim_race();
    test_delete();
    test_persistence();
    test_torn_last_line();
    test_concurrent_saves();
    test_users();
    unlink(g_db);
    return TEST_SUMMARY();
}
