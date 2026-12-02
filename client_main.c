/*
 * client_main.c - command line interface of the messaging client.
 *
 *   ./client
 *   > connect <server IP> <user Name> [port]
 *   > sendmessage <user> <message>
 *   > getmessages <user>
 *   > deletemessages <user>
 *   > getuserlist
 *   > shutdown
 *
 * Threads: the MAIN thread (this file) reads commands from stdin and writes
 * requests to the socket; the RECEIVER thread (client_recv.c) reads and prints
 * everything the server sends.  The client stores nothing on disk.
 *
 * Stdin is read through the same buffered line reader as the socket (with a
 * 200 ms poll timeout) instead of fgets(), so that main() can notice that the
 * server went away while it is "waiting" for the user to type something.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "client_recv.h"
#include "net_utils.h"
#include "protocol.h"

#define STDIN_POLL_MS    200
#define LOGIN_TIMEOUT_MS 5000
#define QUIT_WAIT_MS     3000

/* skip_ws - advance past spaces/tabs.  Returns the new position. */
static char *skip_ws(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

/*
 * next_word - cut the next whitespace-delimited word off *s.
 * Params: s in/out cursor (modified; points after the word on return).
 * Returns the word, or NULL if the rest of the line is empty.
 */
static char *next_word(char **s)
{
    char *w = skip_ws(*s);
    if (*w == '\0') {
        *s = w;
        return NULL;
    }
    char *e = w;
    while (*e != '\0' && *e != ' ' && *e != '\t')
        e++;
    if (*e != '\0')
        *e++ = '\0';
    *s = e;
    return w;
}

/* trim_right - remove trailing whitespace in place. */
static void trim_right(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

/*
 * do_connect - open the TCP connection and log in (synchronously).
 *
 * Sends "LOGIN <user>" and reads the first reply itself (before the receiver
 * thread exists).  On "ERR ..." prints the server's error and fails.
 * Params: ctx (filled in), host, port, user.  Returns 0 on success, -1 on
 * any failure (message already printed).
 * Locks: none (single threaded at this point).
 */
static int do_connect(client_ctx_t *ctx, const char *host, const char *port,
                      const char *user)
{
    char line[PROTO_LINE_BUF];

    int fd = net_connect(host, port);
    if (fd < 0) {
        ui_print("Error: cannot connect to %s:%s", host, port);
        return -1;
    }
    ctx->fd = fd;
    proto_strlcpy(ctx->user, sizeof ctx->user, user);
    lr_init(&ctx->reader, fd, LOGIN_TIMEOUT_MS);

    snprintf(line, sizeof line, "%s %s", CMD_LOGIN, user);
    if (send_line(fd, line) != 0) {
        ui_print("Error: could not send login request");
        return -1;
    }
    int rc = recv_line(&ctx->reader, line, sizeof line);
    if (rc != NET_LINE) {
        ui_print("Error: no reply from server (%s)",
                 rc == NET_TIMEOUT ? "timeout" : "connection closed");
        return -1;
    }
    if (strncmp(line, RSP_OK, strlen(RSP_OK)) != 0) {
        const char *reason = line;
        if (strncmp(line, RSP_ERR " ", strlen(RSP_ERR) + 1) == 0)
            reason = line + strlen(RSP_ERR) + 1;
        ui_print("Error: %s", reason);
        return -1;
    }
    ui_print("Connected to %s:%s as '%s' - valid user confirmed. (%s)", host, port,
             user, line + (line[2] == ' ' ? 3 : 2));
    ctx->reader.timeout_ms = STDIN_POLL_MS;       /* receiver polls for `stop` */
    return 0;
}

/*
 * send_request - format "<CMD> <arg> [text]" and send it.
 * Returns 0, or -1 after printing an error.
 */
static int send_request(client_ctx_t *ctx, const char *cmd, const char *arg,
                        const char *text)
{
    char line[PROTO_LINE_BUF];
    if (arg == NULL)
        snprintf(line, sizeof line, "%s", cmd);
    else if (text == NULL)
        snprintf(line, sizeof line, "%s %s", cmd, arg);
    else
        snprintf(line, sizeof line, "%s %s %s", cmd, arg, text);
    if (send_line(ctx->fd, line) != 0) {
        ui_print("Error: could not send to server (connection lost?)");
        return -1;
    }
    return 0;
}

/* print_help - list the commands. */
static void print_help(int connected)
{
    if (!connected) {
        ui_print("Commands before login:\n"
                 "  connect <server IP> <user Name> [port]   (default port %d)\n"
                 "  shutdown                                 quit the program",
                 PROTO_DEFAULT_PORT);
    } else {
        ui_print("Commands:\n"
                 "  sendmessage <user> <message>\n"
                 "  getmessages <user>\n"
                 "  deletemessages <user>\n"
                 "  getuserlist\n"
                 "  shutdown                  disconnect and quit");
    }
}

/*
 * connected_command - run one command typed after a successful connect.
 * Params: ctx, line (modified).  Returns 1 if the program should exit
 * (user typed shutdown), else 0.
 */
static int connected_command(client_ctx_t *ctx, char *line)
{
    char *cur = line;
    char *cmd = next_word(&cur);
    if (cmd == NULL)
        return 0;

    if (strcmp(cmd, "shutdown") == 0 || strcmp(cmd, "quit") == 0 ||
        strcmp(cmd, "exit") == 0) {
        return 1;
    } else if (strcmp(cmd, "help") == 0) {
        print_help(1);
    } else if (strcmp(cmd, "getuserlist") == 0) {
        send_request(ctx, CMD_USERS, NULL, NULL);
    } else if (strcmp(cmd, "sendmessage") == 0) {
        char *user = next_word(&cur);
        char *text = skip_ws(cur);
        trim_right(text);
        if (user == NULL || *text == '\0') {
            ui_print("Usage: sendmessage <user> <message>");
        } else if (!proto_valid_username(user)) {
            ui_print("Error: invalid user name '%s'", user);
        } else {
            proto_err_t te = proto_check_text(text);
            if (te != PROTO_OK)
                ui_print("Error: %s", proto_strerror(te));
            else
                send_request(ctx, CMD_SEND, user, text);
        }
    } else if (strcmp(cmd, "getmessages") == 0 ||
               strcmp(cmd, "deletemessages") == 0) {
        char *user  = next_word(&cur);
        char *extra = next_word(&cur);
        if (user == NULL || extra != NULL)
            ui_print("Usage: %s <user>", cmd);
        else if (!proto_valid_username(user))
            ui_print("Error: invalid user name '%s'", user);
        else
            send_request(ctx, cmd[0] == 'g' ? CMD_GET : CMD_DEL, user, NULL);
    } else if (strcmp(cmd, "connect") == 0) {
        ui_print("Error: already connected as '%s'", ctx->user);
    } else {
        ui_print("Unknown command '%s' (type 'help')", cmd);
    }
    return 0;
}

/*
 * main - prompt loop.  Phase 1: wait for "connect".  Phase 2: command loop
 * until the user types shutdown, stdin ends, or the receiver reports that the
 * server is gone.  Exit sequence: QUIT -> wait for the receiver -> join ->
 * close socket.   Returns 0 normally, 1 if the login failed.
 */
int main(void)
{
    signal(SIGPIPE, SIG_IGN);                      /* write errors -> EPIPE */
    setvbuf(stdout, NULL, _IOLBF, 0);
    ui_init(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO));

    client_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.fd = -1;
    ctx_init(&ctx);

    line_reader_t in;
    lr_init(&in, STDIN_FILENO, STDIN_POLL_MS);

    char line[PROTO_LINE_BUF];
    int  connected = 0;
    int  exit_code = 0;
    int  want_quit = 0;

    ui_print("Messaging client. Type: connect <server IP> <user Name> [port]");

    while (!want_quit) {
        if (connected && recv_is_done(&ctx))
            break;                                 /* server shut down / dropped */

        int rc = recv_line(&in, line, sizeof line);
        if (rc == NET_TIMEOUT)
            continue;
        if (rc == NET_TOOLONG) {
            ui_print("Error: input line too long");
            continue;
        }
        if (rc != NET_LINE) {                      /* EOF on stdin: act like shutdown */
            want_quit = 1;
            break;
        }

        if (connected) {
            want_quit = connected_command(&ctx, line);
            ui_prompt();
            continue;
        }

        /* ---- not connected yet ---- */
        char *cur = line;
        char *cmd = next_word(&cur);
        if (cmd == NULL) {
            ui_prompt();
            continue;
        }
        if (strcmp(cmd, "connect") == 0) {
            char *host = next_word(&cur);
            char *user = next_word(&cur);
            char *port = next_word(&cur);
            char *junk = next_word(&cur);
            if (host == NULL || user == NULL || junk != NULL) {
                ui_print("Usage: connect <server IP> <user Name> [port]");
            } else if (!proto_valid_username(user)) {
                ui_print("Error: invalid user name '%s'", user);
                exit_code = 1;
                break;
            } else {
                char defport[16];
                snprintf(defport, sizeof defport, "%d", PROTO_DEFAULT_PORT);
                if (do_connect(&ctx, host, port ? port : defport, user) != 0) {
                    exit_code = 1;                 /* server's error already printed */
                    break;
                }
                if (recv_start(&ctx) != 0) {
                    ui_print("Error: cannot start receiver thread");
                    exit_code = 1;
                    break;
                }
                connected = 1;
            }
        } else if (strcmp(cmd, "shutdown") == 0 || strcmp(cmd, "quit") == 0 ||
                   strcmp(cmd, "exit") == 0) {
            want_quit = 1;
            break;
        } else if (strcmp(cmd, "help") == 0) {
            print_help(0);
        } else {
            ui_print("Not connected. First use: connect <server IP> <user Name>");
        }
        ui_prompt();
    }

    /* ---- orderly teardown ---- */
    if (connected) {
        if (want_quit && !recv_is_done(&ctx)) {
            atomic_store(&ctx.quitting, 1);
            if (send_request(&ctx, CMD_QUIT, NULL, NULL) == 0)
                recv_wait_done(&ctx, QUIT_WAIT_MS);   /* "OK bye" + EOF end the thread */
        }
        recv_join(&ctx);                              /* forces a stop if still running */
    } else {
        recv_join(&ctx);                              /* just destroys the sync objects */
    }
    if (ctx.fd >= 0)
        close(ctx.fd);
    return exit_code;
}
