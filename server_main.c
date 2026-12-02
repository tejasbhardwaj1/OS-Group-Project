/*
 * server_main.c - entry point of the messaging server.
 *
 *   ./server <port> [users_file [messages_file]]
 *
 * Responsibilities: parse arguments, load users + open the message store,
 * install signal handlers, run the ACCEPT LOOP, and perform the graceful
 * shutdown sequence.  Everything per-client lives in server_clients.c.
 *
 * I/O multiplexing: the accept loop sleeps in ONE poll() call that watches
 *   (1) the listening socket   -> a new client is waiting to be accepted
 *   (2) the self-pipe          -> a signal (SIGINT/SIGTERM) arrived
 *   (3) stdin                  -> the operator typed a console command
 * plus a 1 s timeout so finished client threads are reaped regularly.
 *
 * Self-pipe trick: a signal handler may only call async-signal-safe functions.
 * Ours does a single write() of one byte into a pipe; the poll() loop sees the
 * read end become readable and starts the shutdown OUTSIDE signal context,
 * where we are free to use mutexes, printf, free(), etc.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "net_utils.h"
#include "protocol.h"
#include "server_clients.h"
#include "storage.h"

#define DEFAULT_USERS_FILE "users.txt"
#define DEFAULT_DB_FILE    "messages.db"
#define SEND_TIMEOUT_SEC   5      /* a stuck receiver can block a writer this long */

static int g_wake_pipe[2] = { -1, -1 };   /* [0] read end, [1] write end */

/*
 * on_signal - SIGINT / SIGTERM handler.  ONLY async-signal-safe work:
 * write one byte to the self-pipe (and keep errno intact).
 * Params: signo unused.  Locks: none.
 */
static void on_signal(int signo)
{
    (void)signo;
    int   saved = errno;
    char  b = 'x';
    ssize_t r = write(g_wake_pipe[1], &b, 1);
    (void)r;
    errno = saved;
}

/*
 * install_signals - ignore SIGPIPE (a write to a dead client must return
 * EPIPE, not kill the server) and route SIGINT/SIGTERM to on_signal.
 * No SA_RESTART: we WANT poll() to return EINTR.  Returns 0 / -1.
 */
static int install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPIPE, &sa, NULL) != 0)
        return -1;

    sa.sa_handler = on_signal;
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0)
        return -1;
    return 0;
}

/*
 * set_nonblock - set or clear O_NONBLOCK on `fd`.  Returns 0 / -1.
 * (BSD/macOS accepted sockets inherit the listener's flags, Linux ones do not;
 * we therefore set the flag explicitly on every socket.)
 */
static int set_nonblock(int fd, int on)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, fl);
}

/*
 * accept_one - accept a pending connection and hand it to server_clients.
 * Params: listen_fd the (non-blocking) listening socket.
 * Locks: none here (clients_spawn takes its own).
 */
static void accept_one(int listen_fd)
{
    struct sockaddr_in addr;
    socklen_t          alen = sizeof addr;
    int fd = accept(listen_fd, (struct sockaddr *)&addr, &alen);
    if (fd < 0)
        return;                           /* EAGAIN / EINTR / ECONNABORTED */

    set_nonblock(fd, 0);                  /* clients use blocking sockets  */
    struct timeval tv = { .tv_sec = SEND_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif

    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof ip);

    if (clients_spawn(fd, ip) != 0) {
        server_log("rejected connection from %s (server full)", ip);
        close(fd);
    }
}

/*
 * console_command - run one command typed on the server's stdin.
 * Params: cmd the line (no '\n').  Returns 1 if the server must shut down.
 */
static int console_command(const char *cmd)
{
    if (strcmp(cmd, "shutdown") == 0)
        return 1;
    if (strcmp(cmd, "users") == 0) {
        char names[MAX_CLIENTS * (PROTO_MAX_USERNAME + 1) + 1];
        clients_online_names(names, sizeof names);
        server_log("online users: %s", names[0] ? names : "(none)");
    } else if (cmd[0] != '\0') {
        server_log("console commands: shutdown | users");
    }
    return 0;
}

/* main - see the file header.  Returns 0 after a clean shutdown. */
int main(int argc, char **argv)
{
    if (argc < 2 || argc > 4) {
        fprintf(stderr, "usage: %s <port> [users_file [messages_file]]\n", argv[0]);
        return 2;
    }
    char *endp;
    long  port = strtol(argv[1], &endp, 10);
    if (*endp != '\0' || port < 1 || port > 65535) {
        fprintf(stderr, "invalid port '%s'\n", argv[1]);
        return 2;
    }
    const char *users_file = argc > 2 ? argv[2] : DEFAULT_USERS_FILE;
    const char *db_file    = argc > 3 ? argv[3] : DEFAULT_DB_FILE;

    setvbuf(stdout, NULL, _IOLBF, 0);

    /* ---- resources ---- */
    int nusers = users_load(users_file);
    if (nusers < 0) {
        fprintf(stderr, "cannot read users file '%s'\n", users_file);
        return 1;
    }
    if (nusers == 0) {
        fprintf(stderr, "users file '%s' contains no valid users\n", users_file);
        users_free();
        return 1;
    }
    if (store_open(db_file) != 0) {
        users_free();
        return 1;
    }
    if (clients_init() != 0 || pipe(g_wake_pipe) != 0 || install_signals() != 0) {
        perror("init");
        store_close();
        users_free();
        return 1;
    }
    set_nonblock(g_wake_pipe[1], 1);          /* handler must never block */

    int listen_fd = net_listen((uint16_t)port);
    if (listen_fd < 0) {
        store_close();
        users_free();
        return 1;
    }
    set_nonblock(listen_fd, 1);

    server_log("listening on port %ld (%d valid users, messages in %s)",
               port, nusers, db_file);
    server_log("type 'shutdown' (or press Ctrl+C) to stop the server");

    /* ---- accept loop ---- */
    line_reader_t console;
    lr_init(&console, STDIN_FILENO, 0);       /* 0 = never block */
    struct pollfd fds[3] = {
        { .fd = listen_fd,        .events = POLLIN },
        { .fd = g_wake_pipe[0],   .events = POLLIN },
        { .fd = STDIN_FILENO,     .events = POLLIN },
    };
    int running = 1;
    while (running) {
        int pr = poll(fds, 3, 1000);
        if (pr < 0 && errno != EINTR) {
            perror("poll");
            break;
        }
        clients_reap_finished();
        if (pr <= 0)
            continue;

        if (fds[1].revents & POLLIN) {        /* signal arrived */
            server_log("signal received, shutting down");
            break;
        }
        if (fds[0].revents & POLLIN)
            accept_one(listen_fd);
        if (fds[2].revents & (POLLIN | POLLHUP | POLLERR)) {
            char cmd[PROTO_LINE_BUF];
            int  rc = NET_TIMEOUT;   /* always assigned below; init keeps gcc quiet */
            while (running && (rc = recv_line(&console, cmd, sizeof cmd)) == NET_LINE)
                if (console_command(cmd)) {
                    server_log("'shutdown' command received");
                    running = 0;
                }
            if (rc == NET_EOF || rc == NET_ERR)
                fds[2].fd = -1;               /* stdin closed: stop watching it */
        }
    }

    /* ---- graceful shutdown ---- */
    server_log("Server shutting down...");
    close(listen_fd);                         /* refuse new connections       */
    clients_shutdown_all();                   /* broadcast, join all threads  */
    clients_destroy();
    store_close();
    users_free();
    close(g_wake_pipe[0]);
    close(g_wake_pipe[1]);
    server_log("shutdown complete");
    return 0;
}
