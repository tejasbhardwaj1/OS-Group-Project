/*
 * test_stress.c - concurrency stress test for the real ./server binary.
 *
 *   ./build/test_stress ./server [port]
 *
 * What it does
 *   1. starts the server as a child process (temp users file + temp database);
 *   2. starts 6 "users", each = a sender thread (this thread) + a reader thread
 *      on its own TCP connection.  Every user sends 100 messages at the same
 *      time, spread over the 5 other users - 600 messages in total.  The last
 *      user (frank) logs in LATE, while the flood is already running, so part
 *      of his messages are stored first and delivered by the login flush and
 *      the rest are pushed live - this exercises the login/delivery race;
 *   3. every message carries its (sender, receiver, sequence number) and a
 *      checksum; each reader verifies that it received EXACTLY the messages
 *      addressed to it: none missing, none duplicated, none corrupted, and
 *      per-sender order preserved;
 *   4. sends SIGINT to the server and checks it exits with status 0;
 *   5. re-reads messages.db and checks the 600 records are complete and all
 *      marked delivered.
 *
 * Prints PASS/FAIL per check; exit code 0 only if everything passed.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net_utils.h"
#include "protocol.h"

#define NUSERS     6
#define NMSG       100
#define LATE_USER  5            /* frank logs in mid-flood */
#define LATE_US    8000
#define DEADLINE_S 30

static const char *USERS[NUSERS] = { "alice", "bob", "carol", "dave", "eve", "frank" };
static char   g_port[16];
static int    g_failures;

/* report - print one PASS/FAIL line. */
static void report(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        g_failures++;
}

/* Per-user state (sender = the user's own thread, reader = a second thread). */
typedef struct {
    int           idx;
    int           fd;
    line_reader_t lr;
    pthread_t     reader;
    int           expected;                  /* messages addressed to me      */
    unsigned char seen[NUSERS][NMSG];        /* seen[from][seq] counters      */
    unsigned char how[NUSERS][NMSG];         /* 1 = arrived live, 2 = as UNREAD */
    int           last_seq[NUSERS];
    int           got, live, unread;
    int           oks, errs, dups, corrupt, reordered, lost_conn, timed_out;
    char          login_err[128];
} user_t;

static user_t g_users[NUSERS];

/* target_of - receiver of message `seq` sent by user `from` (never itself). */
static int target_of(int from, int seq)
{
    return (from + 1 + seq % (NUSERS - 1)) % NUSERS;
}

/* make_text - "m|from|to|seq|<pad>|<checksum>", pad length/char depend on seq. */
static void make_text(char *out, size_t sz, int from, int to, int seq)
{
    char pad[64];
    int  n = seq % 40 + 1;
    memset(pad, 'a' + (from + seq) % 26, (size_t)n);
    pad[n] = '\0';
    snprintf(out, sz, "m|%d|%d|%d|%s|%d", from, to, seq, pad,
             (from * 31 + to * 17 + seq * 7) % 1000);
}

/* check_text - verify a received text; fills seq/from.  1 = intact. */
static int check_text(const char *text, int me, int from_idx, int *seq_out)
{
    int  f, t, seq, sum;
    char pad[64];
    if (sscanf(text, "m|%d|%d|%d|%63[^|]|%d", &f, &t, &seq, pad, &sum) != 5)
        return 0;
    if (f != from_idx || t != me || seq < 0 || seq >= NMSG ||
        target_of(f, seq) != t)
        return 0;
    if (sum != (f * 31 + t * 17 + seq * 7) % 1000)
        return 0;
    if ((int)strlen(pad) != seq % 40 + 1)
        return 0;
    for (size_t i = 0; pad[i]; i++)
        if (pad[i] != 'a' + (f + seq) % 26)
            return 0;
    *seq_out = seq;
    return 1;
}

/* user_index - index of a username or -1. */
static int user_index(const char *name)
{
    for (int i = 0; i < NUSERS; i++)
        if (strcmp(USERS[i], name) == 0)
            return i;
    return -1;
}

/* record - account for one received message (live MSG or UNREAD). */
static void record(user_t *u, const char *from, const char *text, int is_unread)
{
    int fi = user_index(from), seq = 0;
    if (fi < 0 || !check_text(text, u->idx, fi, &seq)) {
        u->corrupt++;
        return;
    }
    if (u->seen[fi][seq]++ > 0) {
        u->dups++;
        printf("  DUPLICATE for %s: message #%d from %s arrived twice (first %s, again %s)\n",
               USERS[u->idx], seq, USERS[fi], u->how[fi][seq] == 1 ? "live" : "as UNREAD",
               is_unread ? "as UNREAD" : "live");
        return;
    }
    u->how[fi][seq] = is_unread ? 2 : 1;
    if (seq < u->last_seq[fi])
        u->reordered++;
    u->last_seq[fi] = seq;
    u->got++;
    if (is_unread)
        u->unread++;
    else
        u->live++;
}

/*
 * reader_main - thread: read server lines until all expected messages and all
 * send acknowledgements arrived, or the deadline passes.
 */
static void *reader_main(void *arg)
{
    user_t *u = arg;
    char    line[PROTO_LINE_BUF];
    time_t  deadline = time(NULL) + DEADLINE_S;

    while (u->got < u->expected || u->oks < NMSG) {
        if (time(NULL) > deadline) {
            u->timed_out = 1;
            break;
        }
        int rc = recv_line(&u->lr, line, sizeof line);
        if (rc == NET_TIMEOUT)
            continue;
        if (rc != NET_LINE) {
            u->lost_conn = 1;
            break;
        }
        char *rest, *word = proto_split_token(line, &rest);
        if (strcmp(word, RSP_MSG) == 0) {
            char *text, *from = proto_split_token(rest, &text);
            record(u, from, text, 0);
        } else if (strcmp(word, RSP_UNREAD) == 0) {
            char *r2, *from = proto_split_token(rest, &r2);
            char *text;
            proto_split_token(r2, &text);          /* skip the timestamp */
            record(u, from, text, 1);
        } else if (strcmp(word, RSP_OK) == 0) {
            u->oks++;
        } else if (strcmp(word, RSP_ERR) == 0) {
            u->errs++;
        } else if (strcmp(word, RSP_SHUTDOWN) == 0) {
            u->lost_conn = 1;
            break;
        }                                          /* UNREADEND etc.: ignore */
    }
    return NULL;
}

/*
 * user_main - thread: (optionally wait) connect, log in, start the reader,
 * then send NMSG messages as fast as possible, wait for the reader, QUIT.
 */
static void *user_main(void *arg)
{
    user_t *u = arg;
    char    line[PROTO_LINE_BUF];

    if (u->idx == LATE_USER)
        usleep(LATE_US);
    u->fd = net_connect("127.0.0.1", g_port);
    if (u->fd < 0) {
        snprintf(u->login_err, sizeof u->login_err, "connect failed");
        return NULL;
    }
    lr_init(&u->lr, u->fd, 5000);
    snprintf(line, sizeof line, "LOGIN %s", USERS[u->idx]);
    send_line(u->fd, line);
    if (recv_line(&u->lr, line, sizeof line) != NET_LINE || strncmp(line, "OK", 2) != 0) {
        snprintf(u->login_err, sizeof u->login_err, "login failed: %.100s", line);
        return NULL;
    }
    u->lr.timeout_ms = 200;
    pthread_create(&u->reader, NULL, reader_main, u);

    for (int seq = 0; seq < NMSG; seq++) {
        int  to = target_of(u->idx, seq);
        char text[160];
        make_text(text, sizeof text, u->idx, to, seq);
        snprintf(line, sizeof line, "SEND %s %s", USERS[to], text);
        if (send_line(u->fd, line) != 0)
            break;
        usleep(150);                               /* spread the flood a bit */
    }
    pthread_join(u->reader, NULL);
    send_line(u->fd, "QUIT");
    close(u->fd);
    return NULL;
}

/* wait_for_server - poll until the server accepts a TCP connection. */
static int wait_for_server(void)
{
    for (int i = 0; i < 100; i++) {
        int fd = net_connect("127.0.0.1", g_port);
        if (fd >= 0) {
            close(fd);
            return 0;
        }
        usleep(50000);
    }
    return -1;
}

/* verify_db - re-read the message file and check all 600 records. */
static void verify_db(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        report(0, "message file readable");
        return;
    }
    static unsigned char seen_id[NUSERS * NMSG + 8];
    static unsigned char seen_msg[NUSERS][NMSG];
    char   line[PROTO_LINE_BUF];
    int    lines = 0, bad = 0, undelivered = 0, dup = 0;

    while (fgets(line, sizeof line, f) != NULL) {
        lines++;
        line[strcspn(line, "\n")] = '\0';
        char *p = line, *fld[5] = { NULL, NULL, NULL, NULL, NULL };
        int   ok = 1;
        for (int i = 0; i < 5 && ok; i++) {
            char *bar = strchr(p, '|');
            if (bar == NULL) { ok = 0; break; }
            *bar = '\0';
            fld[i] = p;
            p = bar + 1;
        }
        if (!ok) { bad++; continue; }
        long id = atol(fld[0]);
        int  fi = user_index(fld[1]), ti = user_index(fld[2]), seq = 0;
        if (id < 1 || id > NUSERS * NMSG || seen_id[id]++ || fi < 0 || ti < 0 ||
            !check_text(p, ti, fi, &seq)) {
            bad++;
            continue;
        }
        if (seen_msg[fi][seq]++)
            dup++;
        if (fld[4][0] != '1')
            undelivered++;
    }
    fclose(f);
    report(lines == NUSERS * NMSG, "message file holds exactly 600 records");
    report(bad == 0 && dup == 0, "message file records are well-formed, unique ids, intact text");
    report(undelivered == 0, "every message is marked delivered in the file");
}

int main(int argc, char **argv)
{
    const char *server = argc > 1 ? argv[1] : "./server";
    snprintf(g_port, sizeof g_port, "%d", argc > 2 ? atoi(argv[2])
                                                    : 20000 + (int)(getpid() % 20000));
    signal(SIGPIPE, SIG_IGN);

    char dir[] = "/tmp/osmsg_stress_XXXXXX";
    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    char users_path[128], db_path[128], log_path[128];
    snprintf(users_path, sizeof users_path, "%s/users.txt", dir);
    snprintf(db_path, sizeof db_path, "%s/messages.db", dir);
    snprintf(log_path, sizeof log_path, "%s/server.log", dir);
    FILE *uf = fopen(users_path, "w");
    for (int i = 0; i < NUSERS; i++)
        fprintf(uf, "%s\n", USERS[i]);
    fclose(uf);

    pid_t pid = fork();
    if (pid == 0) {                                /* child: the server */
        int lf = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int nf = open("/dev/null", O_RDONLY);
        dup2(lf, STDOUT_FILENO);
        dup2(lf, STDERR_FILENO);
        dup2(nf, STDIN_FILENO);
        execl(server, server, g_port, users_path, db_path, (char *)NULL);
        perror("execl");
        _exit(127);
    }
    report(pid > 0 && wait_for_server() == 0, "server started and accepts connections");

    pthread_t th[NUSERS];
    for (int i = 0; i < NUSERS; i++) {
        g_users[i].idx = i;
        g_users[i].fd = -1;
        memset(g_users[i].last_seq, 0, sizeof g_users[i].last_seq);
    }
    for (int i = 0; i < NUSERS; i++)
        for (int s = 0; s < NMSG; s++)
            g_users[target_of(i, s)].expected++;

    for (int i = 0; i < NUSERS; i++)
        pthread_create(&th[i], NULL, user_main, &g_users[i]);
    for (int i = 0; i < NUSERS; i++)
        pthread_join(th[i], NULL);

    int logins = 1, complete = 1, nodup = 1, intact = 1, ordered = 1, noerr = 1, nolost = 1;
    for (int i = 0; i < NUSERS; i++) {
        user_t *u = &g_users[i];
        if (u->login_err[0]) { logins = 0; printf("  %s: %s\n", USERS[i], u->login_err); }
        if (u->got != u->expected || u->oks != NMSG || u->timed_out) {
            complete = 0;
            printf("  %s: got %d/%d messages, %d/%d acks%s\n", USERS[i], u->got,
                   u->expected, u->oks, NMSG, u->timed_out ? " (timeout)" : "");
        }
        if (u->dups) { nodup = 0; printf("  %s: %d duplicates\n", USERS[i], u->dups); }
        if (u->corrupt) { intact = 0; printf("  %s: %d corrupt\n", USERS[i], u->corrupt); }
        if (u->reordered) { ordered = 0; printf("  %s: %d out of order\n", USERS[i], u->reordered); }
        if (u->errs) { noerr = 0; printf("  %s: %d ERR replies\n", USERS[i], u->errs); }
        if (u->lost_conn) nolost = 0;
    }
    printf("  (late user %s: %d messages came from the unread flush, %d were pushed live)\n",
           USERS[LATE_USER], g_users[LATE_USER].unread, g_users[LATE_USER].live);

    report(logins, "all 6 clients logged in concurrently");
    report(complete, "every message was delivered (600 sent, 600 received, 600 acks)");
    report(nodup, "no message was delivered twice");
    report(intact, "no message was corrupted");
    report(ordered, "per-sender message order preserved");
    report(noerr, "server returned no ERR during the flood");
    report(nolost, "no connection was lost");

    /* ---- graceful shutdown on SIGINT ---- */
    int status = -1, exited = 0;
    kill(pid, SIGINT);
    for (int i = 0; i < 100 && !exited; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid)
            exited = 1;
        else
            usleep(100000);
    }
    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    report(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "server exits with status 0 after SIGINT");

    verify_db(db_path);

    /* If built with -fsanitize, the server's stderr (same file) holds any
     * AddressSanitizer / ThreadSanitizer / UBSan report. */
    int clean_log = 1;
    FILE *lf = fopen(log_path, "r");
    if (lf != NULL) {
        char l[512];
        while (fgets(l, sizeof l, lf) != NULL)
            if (strstr(l, "Sanitizer") != NULL || strstr(l, "runtime error") != NULL)
                clean_log = 0;
        fclose(lf);
    }
    report(clean_log, "server log contains no sanitizer / runtime error reports");

    char cmd[512];
    if (g_failures) {
        printf("(server log kept in %s/server.log)\n", dir);
    } else {
        snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
        if (system(cmd) != 0)
            perror("cleanup");
    }
    printf("%s: stress test\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
