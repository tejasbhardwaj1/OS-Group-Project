/*
 * client_recv.c - receiver thread + terminal output for the client.
 *
 * Mutexes in this file:
 *   g_out_mutex     (client side) serialises everything written to stdout, so
 *                   a message printed by the receiver thread can never be torn
 *                   by text printed by the main thread.  Leaf lock.
 *   ctx->done_mutex protects ctx->done and pairs with ctx->done_cv so main()
 *                   can wait (with a timeout) for the receiver to finish.
 *                   Leaf lock.  The two are never held together.
 */
#include "client_recv.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t g_out_mutex = PTHREAD_MUTEX_INITIALIZER;
static int             g_interactive;

/* ------------------------------------------------------------------ */
/* Output                                                             */
/* ------------------------------------------------------------------ */

/* ui_init - remember whether we talk to a terminal.  Locks: g_out_mutex. */
void ui_init(int interactive)
{
    pthread_mutex_lock(&g_out_mutex);
    g_interactive = interactive;
    pthread_mutex_unlock(&g_out_mutex);
}

/*
 * ui_print - print a line from ANY thread.
 * On a terminal the user may be in the middle of typing at the prompt, so we
 * first return to column 0 and erase the line ("\r\033[K"), print the text and
 * then redraw the prompt.  (Characters already typed stay in the terminal's
 * input buffer but are no longer displayed - a known limitation without a
 * line-editing library.)  Off a terminal (scripts, tests) it is a plain line.
 * Params: printf-style format.  Locks: g_out_mutex.
 */
void ui_print(const char *fmt, ...)
{
    char    buf[PROTO_LINE_BUF + 128];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_out_mutex);
    if (g_interactive)
        fputs("\r\033[K", stdout);
    fputs(buf, stdout);
    fputc('\n', stdout);
    if (g_interactive)
        fputs("> ", stdout);
    fflush(stdout);
    pthread_mutex_unlock(&g_out_mutex);
}

/* ui_prompt - show "> " (terminal only).  Locks: g_out_mutex. */
void ui_prompt(void)
{
    pthread_mutex_lock(&g_out_mutex);
    if (g_interactive) {
        fputs("> ", stdout);
        fflush(stdout);
    }
    pthread_mutex_unlock(&g_out_mutex);
}

/* ------------------------------------------------------------------ */
/* Receiver thread                                                    */
/* ------------------------------------------------------------------ */

/*
 * print_history_line - show "HIST <epoch> <from> <to> <text>" as
 *   [YYYY-MM-DD HH:MM:SS] alice -> bob: text      ("You" marks our own name)
 * Params: ctx (our username), args the text after the HIST word (modified).
 * Locks: g_out_mutex via ui_print.
 */
static void print_history_line(const client_ctx_t *ctx, char *args)
{
    char *rest, *tok_ts, *from, *to, *text;
    tok_ts = proto_split_token(args, &rest);
    from   = proto_split_token(rest, &rest);
    to     = proto_split_token(rest, &rest);
    text   = rest;
    if (*tok_ts == '\0' || *from == '\0' || *to == '\0') {
        ui_print("(malformed history line from server)");
        return;
    }
    char when[32];
    proto_format_time((time_t)strtoll(tok_ts, NULL, 10), when, sizeof when);
    ui_print("[%s] %s -> %s: %s", when,
             strcmp(from, ctx->user) == 0 ? "You" : from,
             strcmp(to, ctx->user) == 0 ? "You" : to, text);
}

/*
 * handle_server_line - interpret and print ONE line from the server.
 * Params: ctx, line (modified in place).
 * Returns 1 if the receiver must stop (SHUTDOWN received), else 0.
 * Locks: g_out_mutex via ui_print; none else.
 */
static int handle_server_line(client_ctx_t *ctx, char *line)
{
    char *rest;
    char *word = proto_split_token(line, &rest);

    if (strcmp(word, RSP_MSG) == 0) {                   /* live message */
        char *text, *from = proto_split_token(rest, &text);
        ui_print("Message from %s: %s", from, text);
    } else if (strcmp(word, RSP_UNREAD) == 0) {         /* offline message */
        char *r2, *from = proto_split_token(rest, &r2);
        char *text, *ts = proto_split_token(r2, &text);
        char  when[32];
        proto_format_time((time_t)strtoll(ts, NULL, 10), when, sizeof when);
        ui_print("Message from %s: %s   (unread, sent %s)", from, text, when);
    } else if (strcmp(word, RSP_UNREADEND) == 0) {
        int n = atoi(rest);
        if (n == 0)
            ui_print("No unread messages.");
        else
            ui_print("-- %d unread message(s) received --", n);
    } else if (strcmp(word, RSP_HIST) == 0) {
        print_history_line(ctx, rest);
    } else if (strcmp(word, RSP_HISTEND) == 0) {
        int n = atoi(rest);
        if (n == 0)
            ui_print("(no messages)");
        else
            ui_print("-- end of history (%d message(s)) --", n);
    } else if (strcmp(word, RSP_USERLIST) == 0) {
        ui_print("Connected users: %s", rest);
    } else if (strcmp(word, RSP_OK) == 0) {
        if (atomic_load(&ctx->quitting) && strcmp(rest, "bye") == 0)
            ui_print("Disconnected.");
        else
            ui_print("Server: %s", rest);
    } else if (strcmp(word, RSP_ERR) == 0) {
        ui_print("Error: %s", rest);
    } else if (strcmp(word, RSP_SHUTDOWN) == 0) {
        ui_print("%s", *rest ? rest : SHUTDOWN_TEXT);
        return 1;
    } else {
        ui_print("(unrecognised line from server: %s)", word);
    }
    return 0;
}

/*
 * receiver_main - thread body: read lines from the socket until the server
 * says SHUTDOWN, the connection ends, or main() asks us to stop.  recv_line
 * wakes up every few hundred ms (reader timeout) to look at ctx->stop.
 * Finally sets ctx->done and signals done_cv.
 * Params: arg client_ctx_t*.  Locks: g_out_mutex (via ui_print), done_mutex.
 */
static void *receiver_main(void *arg)
{
    client_ctx_t *ctx = arg;
    char          line[PROTO_LINE_BUF];

    while (!atomic_load(&ctx->stop)) {
        int rc = recv_line(&ctx->reader, line, sizeof line);
        if (rc == NET_TIMEOUT)
            continue;
        if (rc == NET_TOOLONG) {
            ui_print("(ignored an oversized line from the server)");
            continue;
        }
        if (rc != NET_LINE) {                            /* EOF or error */
            if (!atomic_load(&ctx->quitting))
                ui_print("Connection to server lost.");
            break;
        }
        if (handle_server_line(ctx, line))
            break;
    }

    pthread_mutex_lock(&ctx->done_mutex);
    ctx->done = 1;
    pthread_cond_broadcast(&ctx->done_cv);
    pthread_mutex_unlock(&ctx->done_mutex);
    return NULL;
}

/* ctx_init - initialise sync objects and flags.  Locks: none. */
void ctx_init(client_ctx_t *ctx)
{
    atomic_init(&ctx->stop, 0);
    atomic_init(&ctx->quitting, 0);
    pthread_mutex_init(&ctx->done_mutex, NULL);
    pthread_cond_init(&ctx->done_cv, NULL);
    ctx->done = 0;
    ctx->thread_started = 0;
}

/* recv_start - create the receiver thread.  Returns 0 / -1. */
int recv_start(client_ctx_t *ctx)
{
    if (pthread_create(&ctx->thread, NULL, receiver_main, ctx) != 0)
        return -1;
    ctx->thread_started = 1;
    return 0;
}

/* recv_is_done - has the receiver finished?  Locks: done_mutex. */
int recv_is_done(client_ctx_t *ctx)
{
    pthread_mutex_lock(&ctx->done_mutex);
    int d = ctx->done;
    pthread_mutex_unlock(&ctx->done_mutex);
    return d;
}

/*
 * recv_wait_done - wait (condition variable with timeout) until the receiver
 * has terminated.  Params: timeout_ms.  Returns 1 if finished, 0 on timeout.
 * Locks: done_mutex (released while waiting inside pthread_cond_timedwait).
 */
int recv_wait_done(client_ctx_t *ctx, int timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec  += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&ctx->done_mutex);
    while (!ctx->done) {
        int rc = pthread_cond_timedwait(&ctx->done_cv, &ctx->done_mutex, &until);
        if (rc == ETIMEDOUT)
            break;
    }
    int d = ctx->done;
    pthread_mutex_unlock(&ctx->done_mutex);
    return d;
}

/*
 * recv_join - stop and join the receiver, then destroy the sync objects.
 * Safe to call when the thread was never started.  Locks: none held on return.
 */
void recv_join(client_ctx_t *ctx)
{
    if (ctx->thread_started) {
        atomic_store(&ctx->stop, 1);
        pthread_join(ctx->thread, NULL);
        ctx->thread_started = 0;
    }
    pthread_mutex_destroy(&ctx->done_mutex);
    pthread_cond_destroy(&ctx->done_cv);
}
