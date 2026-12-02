/*
 * client_recv.h - the client's receiver thread and its console output helpers.
 *
 * The client has exactly two threads:
 *   main thread     : reads commands from stdin, WRITES to the socket;
 *   receiver thread : READS the socket and prints everything the server sends.
 * Because each direction of the socket is used by exactly one thread, no mutex
 * is needed on the socket itself.  The only shared resources are the terminal
 * (guarded by the output mutex in client_recv.c) and a few flags.
 */
#ifndef CLIENT_RECV_H
#define CLIENT_RECV_H

#include <pthread.h>
#include <stdatomic.h>

#include "net_utils.h"
#include "protocol.h"

/* State shared by main() and the receiver thread. */
typedef struct {
    int             fd;                          /* connected socket          */
    char            user[PROTO_MAX_USERNAME + 1];/* our own login name        */
    line_reader_t   reader;                      /* receiver-thread only after start */
    pthread_t       thread;
    int             thread_started;

    atomic_int      stop;       /* main -> receiver: please stop              */
    atomic_int      quitting;   /* main sent QUIT: an EOF is expected         */

    pthread_mutex_t done_mutex; /* protects `done`                            */
    pthread_cond_t  done_cv;    /* signalled when the receiver has finished   */
    int             done;       /* receiver thread has terminated             */
} client_ctx_t;

/* Initialise the output layer; `interactive` = stdin and stdout are TTYs. */
void ui_init(int interactive);

/* Print one line asynchronously: clear the current prompt line (TTY only),
 * print the text + '\n', then reprint the prompt.  Thread safe. */
void ui_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Print the "> " prompt (only on a TTY).  Thread safe. */
void ui_prompt(void);

/* Initialise the mutex/cond/flags of ctx (fd and reader are set by caller). */
void ctx_init(client_ctx_t *ctx);

/* Start the receiver thread.  Returns 0 / -1. */
int  recv_start(client_ctx_t *ctx);

/* 1 if the receiver thread has already finished. */
int  recv_is_done(client_ctx_t *ctx);

/* Wait up to timeout_ms for the receiver to finish; 1 = finished, 0 = not. */
int  recv_wait_done(client_ctx_t *ctx, int timeout_ms);

/* Ask the receiver to stop, join it and destroy ctx's sync objects. */
void recv_join(client_ctx_t *ctx);

#endif /* CLIENT_RECV_H */
