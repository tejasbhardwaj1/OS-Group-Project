/*
 * net_utils.h - robust socket helpers shared by the client and the server.
 *
 *  - send_all / send_line : write a whole buffer even if send() is partial.
 *  - line_reader_t / recv_line : turn a byte stream (socket OR stdin) into
 *    lines.  TCP is a stream: one recv() may return half a line, or three
 *    lines glued together.  The reader keeps leftover bytes in its own buffer
 *    and only hands out complete '\n'-terminated lines.
 *  - net_listen / net_connect : tiny wrappers around the socket boilerplate.
 *
 * None of these functions use global state, so they are thread safe as long
 * as ONE thread at a time uses a given line_reader_t (we guarantee that), and
 * ONE thread at a time writes to a given fd (the server enforces that with the
 * per-client send mutex).
 */
#ifndef NET_UTILS_H
#define NET_UTILS_H

#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

/* Return codes of recv_line(). */
#define NET_LINE     1   /* a complete line was returned                    */
#define NET_EOF      0   /* peer closed the connection                      */
#define NET_ERR     (-1) /* read()/poll() error                             */
#define NET_TIMEOUT (-2) /* no complete line within the reader's timeout    */
#define NET_TOOLONG (-3) /* line exceeded PROTO_MAX_LINE; it was discarded  */

#define NET_BUFSZ (2 * PROTO_MAX_LINE)

/* State of a buffered line reader (one per fd). */
typedef struct {
    int    fd;
    int    timeout_ms;        /* <0: block forever, 0: poll, >0: wait up to  */
    size_t start;             /* first unread byte in buf                    */
    size_t end;               /* one past the last valid byte in buf         */
    int    discarding;        /* inside an over-long line: drop until '\n'   */
    char   buf[NET_BUFSZ];
} line_reader_t;

/* Initialise a reader for `fd` with the given timeout (see above). */
void lr_init(line_reader_t *lr, int fd, int timeout_ms);

/*
 * recv_line - get the next complete line (without '\n' or a trailing '\r').
 * `out` must have room for PROTO_LINE_BUF bytes.  Returns one of the NET_*
 * codes.  Bytes of a partial line stay buffered across NET_TIMEOUT returns.
 */
int recv_line(line_reader_t *lr, char *out, size_t outsz);

/* send_all - write exactly `len` bytes.  Returns 0 on success, -1 on error. */
int send_all(int fd, const char *buf, size_t len);

/* send_line - send `line` followed by '\n' in one buffer.  0 / -1. */
int send_line(int fd, const char *line);

/* net_listen - TCP listening socket on all interfaces.  fd or -1. */
int net_listen(uint16_t port);

/* net_connect - TCP connect to host:port (numeric string).  fd or -1. */
int net_connect(const char *host, const char *port);

#endif /* NET_UTILS_H */
