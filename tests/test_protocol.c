/*
 * test_protocol.c - unit tests for protocol.c (command parsing, limits) and
 * for net_utils.c (line framing over a real socket pair: split lines, merged
 * lines, CRLF, over-long lines, EOF, and send_all with a large buffer).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net_utils.h"
#include "protocol.h"
#include "test_util.h"

/* parse - copy `s` into a writable buffer and parse it. */
static proto_err_t parse(const char *s, proto_request_t *req)
{
    static char buf[PROTO_LINE_BUF * 2];
    snprintf(buf, sizeof buf, "%s", s);
    return proto_parse_request(buf, req);
}

static void test_usernames(void)
{
    TEST("username validation");
    CHECK(proto_valid_username("alice"));
    CHECK(proto_valid_username("A_b-9"));
    CHECK(!proto_valid_username(""));
    CHECK(!proto_valid_username("has space"));
    CHECK(!proto_valid_username("pipe|name"));
    CHECK(!proto_valid_username("new\nline"));
    char n32[40], n33[40];
    memset(n32, 'a', 32); n32[32] = '\0';
    memset(n33, 'a', 33); n33[33] = '\0';
    CHECK(proto_valid_username(n32));                 /* exactly the limit */
    CHECK(!proto_valid_username(n33));                /* one over          */
}

static void test_parse_valid(void)
{
    TEST("valid commands");
    proto_request_t r;
    CHECK_EQ_INT(parse("LOGIN alice", &r), PROTO_OK);
    CHECK_EQ_INT(r.cmd, PCMD_LOGIN);
    CHECK_EQ_STR(r.user, "alice");

    CHECK_EQ_INT(parse("SEND bob hello there  world", &r), PROTO_OK);
    CHECK_EQ_INT(r.cmd, PCMD_SEND);
    CHECK_EQ_STR(r.user, "bob");
    CHECK_EQ_STR(r.text, "hello there  world");       /* kept verbatim */

    CHECK_EQ_INT(parse("SEND bob a|b|c", &r), PROTO_OK);
    CHECK_EQ_STR(r.text, "a|b|c");
    CHECK_EQ_INT(parse("SEND bob tab\there", &r), PROTO_OK);

    CHECK_EQ_INT(parse("GET carol", &r), PROTO_OK);
    CHECK_EQ_INT(r.cmd, PCMD_GET);
    CHECK_EQ_INT(parse("DEL carol", &r), PROTO_OK);
    CHECK_EQ_INT(r.cmd, PCMD_DEL);
    CHECK_EQ_INT(parse("USERS", &r), PROTO_OK);
    CHECK_EQ_INT(r.cmd, PCMD_USERS);
    CHECK_EQ_INT(parse("QUIT", &r), PROTO_OK);
    CHECK_EQ_INT(r.cmd, PCMD_QUIT);
}

static void test_parse_invalid(void)
{
    TEST("invalid commands are rejected with the right error");
    proto_request_t r;
    CHECK_EQ_INT(parse("", &r), PROTO_E_EMPTY);
    CHECK_EQ_INT(parse("HELLO", &r), PROTO_E_UNKNOWN_CMD);
    CHECK_EQ_INT(parse("login alice", &r), PROTO_E_UNKNOWN_CMD);   /* case */
    CHECK_EQ_INT(parse("LOGIN", &r), PROTO_E_MISSING_ARG);
    CHECK_EQ_INT(parse("LOGIN a b", &r), PROTO_E_EXTRA_ARG);
    CHECK_EQ_INT(parse("LOGIN bad|name", &r), PROTO_E_BAD_USERNAME);
    CHECK_EQ_INT(parse("GET", &r), PROTO_E_MISSING_ARG);
    CHECK_EQ_INT(parse("DEL x y", &r), PROTO_E_EXTRA_ARG);
    CHECK_EQ_INT(parse("USERS now", &r), PROTO_E_EXTRA_ARG);
    CHECK_EQ_INT(parse("QUIT now", &r), PROTO_E_EXTRA_ARG);
    CHECK_EQ_INT(parse("SEND", &r), PROTO_E_MISSING_ARG);
    CHECK_EQ_INT(parse("SEND bob", &r), PROTO_E_MISSING_ARG);
    CHECK_EQ_INT(parse("SEND bob ", &r), PROTO_E_MISSING_ARG);
    CHECK_EQ_INT(parse("SEND b@d text", &r), PROTO_E_BAD_USERNAME);
    CHECK_EQ_INT(parse("SEND bob bad\rtext", &r), PROTO_E_MSG_BAD_CHAR);
    CHECK_EQ_INT(parse("SEND bob bell\a", &r), PROTO_E_MSG_BAD_CHAR);
    CHECK(strlen(proto_strerror(PROTO_E_MSG_TOO_LONG)) > 0);
}

static void test_message_limit(void)
{
    TEST("message length limit (1024)");
    char line[PROTO_MAX_MSG + 64];
    char text[PROTO_MAX_MSG + 8];
    proto_request_t r;

    memset(text, 'x', PROTO_MAX_MSG);
    text[PROTO_MAX_MSG] = '\0';
    snprintf(line, sizeof line, "SEND bob %s", text);
    CHECK_EQ_INT(parse(line, &r), PROTO_OK);          /* exactly 1024 */

    memset(text, 'x', PROTO_MAX_MSG + 1);
    text[PROTO_MAX_MSG + 1] = '\0';
    snprintf(line, sizeof line, "SEND bob %s", text);
    CHECK_EQ_INT(parse(line, &r), PROTO_E_MSG_TOO_LONG);  /* 1025 */

    CHECK_EQ_INT(proto_check_text(""), PROTO_E_MSG_EMPTY);
    CHECK_EQ_INT(proto_check_text("fine"), PROTO_OK);
    CHECK_EQ_INT(proto_check_text("two\nlines"), PROTO_E_MSG_BAD_CHAR);
}

static void test_helpers(void)
{
    TEST("split_token / strlcpy / format_time");
    char s[] = "one two three";
    char *rest;
    char *w = proto_split_token(s, &rest);
    CHECK_EQ_STR(w, "one");
    CHECK_EQ_STR(rest, "two three");
    char t[] = "single";
    w = proto_split_token(t, &rest);
    CHECK_EQ_STR(w, "single");
    CHECK_EQ_STR(rest, "");

    char small[5];
    proto_strlcpy(small, sizeof small, "abcdefgh");
    CHECK_EQ_STR(small, "abcd");
    proto_strlcpy(small, sizeof small, "xy");
    CHECK_EQ_STR(small, "xy");

    char ts[32];
    proto_format_time(0, ts, sizeof ts);
    CHECK_EQ_INT(strlen(ts), 19);
}

/* ------------------------- net_utils tests ------------------------ */

/* write_all_fd - plain write loop used to feed the reader under test. */
static void feed(int fd, const char *s)
{
    size_t n = strlen(s);
    CHECK_EQ_INT(write(fd, s, n), (long long)n);
}

static void test_recv_line(void)
{
    TEST("recv_line: split, merged, CRLF, empty lines, EOF");
    int sv[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    line_reader_t lr;
    lr_init(&lr, sv[0], 100);
    char out[PROTO_LINE_BUF];

    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_TIMEOUT);   /* nothing yet */

    feed(sv[1], "LOGIN al");                       /* line split in two reads */
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_TIMEOUT);
    feed(sv[1], "ice\n");
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "LOGIN alice");

    feed(sv[1], "one\ntwo\r\n\nthree\npart");       /* merged lines */
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "one");
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "two");                      /* CR stripped */
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "");                         /* empty line */
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "three");
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_TIMEOUT);   /* "part" waits */
    feed(sv[1], "ial\n");
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "partial");

    feed(sv[1], "last\n");
    close(sv[1]);
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "last");
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_EOF);
    close(sv[0]);
}

/* feeder thread: writes a very long line in small pieces, then a good line */
static void *long_feeder(void *arg)
{
    int fd = *(int *)arg;
    char chunk[1000];
    memset(chunk, 'z', sizeof chunk);
    for (int i = 0; i < 20; i++)                   /* 20000 bytes, no newline */
        if (write(fd, chunk, sizeof chunk) < 0)
            break;
    if (write(fd, "\nok\n", 4) < 0)
        return NULL;
    return NULL;
}

static void test_long_line(void)
{
    TEST("recv_line: over-long line is discarded, stream stays in sync");
    int sv[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    line_reader_t lr;
    lr_init(&lr, sv[0], 2000);
    pthread_t th;
    pthread_create(&th, NULL, long_feeder, &sv[1]);

    char out[PROTO_LINE_BUF];
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_TOOLONG);
    CHECK_EQ_INT(recv_line(&lr, out, sizeof out), NET_LINE);
    CHECK_EQ_STR(out, "ok");                       /* next line is intact */
    pthread_join(th, NULL);
    close(sv[0]);
    close(sv[1]);
}

/* drain thread: reads and counts everything until EOF */
static void *drainer(void *arg)
{
    int fd = *(int *)arg;
    char buf[4096];
    long total = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        total += n;
    return (void *)total;
}

static void test_send_all(void)
{
    TEST("send_all writes everything (3 MB through a socket pair)");
    int sv[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    pthread_t th;
    pthread_create(&th, NULL, drainer, &sv[1]);

    size_t len = 3 * 1024 * 1024;
    char *big = malloc(len);
    memset(big, 'q', len);
    CHECK_EQ_INT(send_all(sv[0], big, len), 0);    /* needs many partial sends */
    free(big);
    close(sv[0]);

    void *got;
    pthread_join(th, &got);
    CHECK_EQ_INT((long)got, (long)len);
    close(sv[1]);

    /* send_line appends '\n' and rejects over-long lines */
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    CHECK_EQ_INT(send_line(sv[0], "hello"), 0);
    char buf[16] = { 0 };
    CHECK_EQ_INT(read(sv[1], buf, sizeof buf), 6);
    CHECK_EQ_STR(buf, "hello\n");
    char *huge = malloc(PROTO_MAX_LINE + 10);
    memset(huge, 'a', PROTO_MAX_LINE + 9);
    huge[PROTO_MAX_LINE + 9] = '\0';
    CHECK_EQ_INT(send_line(sv[0], huge), -1);
    free(huge);
    close(sv[0]);
    close(sv[1]);
}

int main(void)
{
    test_usernames();
    test_parse_valid();
    test_parse_invalid();
    test_message_limit();
    test_helpers();
    test_recv_line();
    test_long_line();
    test_send_all();
    return TEST_SUMMARY();
}
