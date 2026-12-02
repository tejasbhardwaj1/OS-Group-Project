/*
 * net_utils.c - send_all, buffered recv_line and socket setup helpers.
 * See net_utils.h.  No mutexes live here (see the notes in the header).
 */
#include "net_utils.h"

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

/* Linux can suppress SIGPIPE per call; other systems rely on SIG_IGN, which
 * both programs install in main(). */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/*
 * lr_init - prepare a line reader.
 * Params: lr reader, fd descriptor to read from, timeout_ms see net_utils.h.
 * Locks: none.
 */
void lr_init(line_reader_t *lr, int fd, int timeout_ms)
{
    lr->fd         = fd;
    lr->timeout_ms = timeout_ms;
    lr->start      = 0;
    lr->end        = 0;
    lr->discarding = 0;
}

/*
 * recv_line - return the next complete line from the stream.
 *
 * Algorithm: (1) if the buffer already contains a '\n', hand out that line
 * (this is how several lines that arrived in ONE read() are split up);
 * (2) otherwise wait for more bytes (poll with the reader's timeout), read()
 * them behind the leftovers and go to (1).  A line that does not fit in
 * PROTO_MAX_LINE bytes is dropped up to its '\n' and reported as NET_TOOLONG.
 *
 * Params: lr reader, out/outsz destination (outsz >= PROTO_LINE_BUF).
 * Returns: NET_LINE, NET_EOF, NET_ERR, NET_TIMEOUT or NET_TOOLONG.
 * Locks: none.
 */
int recv_line(line_reader_t *lr, char *out, size_t outsz)
{
    for (;;) {
        /* (1) Is a complete line already buffered? */
        char *base = lr->buf + lr->start;
        char *nl   = memchr(base, '\n', lr->end - lr->start);
        if (nl != NULL) {
            size_t len = (size_t)(nl - base);
            lr->start += len + 1;                 /* consume line and '\n' */
            if (lr->discarding) {                 /* tail of a too-long line */
                lr->discarding = 0;
                return NET_TOOLONG;
            }
            if (len > 0 && base[len - 1] == '\r') /* tolerate CRLF (telnet) */
                len--;
            if (len > PROTO_MAX_LINE || len >= outsz)
                return NET_TOOLONG;
            memcpy(out, base, len);
            out[len] = '\0';
            return NET_LINE;
        }

        /* (2) No newline buffered.  Too much data without one? Drop it. */
        size_t have = lr->end - lr->start;
        if (lr->discarding || have > PROTO_MAX_LINE) {
            lr->discarding = 1;
            lr->start = lr->end = 0;
            have = 0;
        }
        if (lr->start > 0) {                      /* compact leftovers */
            memmove(lr->buf, lr->buf + lr->start, have);
            lr->start = 0;
            lr->end   = have;
        }

        if (lr->timeout_ms >= 0) {
            struct pollfd p = { .fd = lr->fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&p, 1, lr->timeout_ms);
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                return NET_ERR;
            }
            if (pr == 0)
                return NET_TIMEOUT;
        }

        ssize_t n = read(lr->fd, lr->buf + lr->end, NET_BUFSZ - lr->end);
        if (n > 0) {
            lr->end += (size_t)n;
        } else if (n == 0) {
            return NET_EOF;                       /* partial last line is dropped */
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return NET_TIMEOUT;
        } else {
            return NET_ERR;
        }
    }
}

/*
 * send_all - write all `len` bytes of `buf` to socket `fd`.
 * send() may accept fewer bytes than requested (partial write) or be
 * interrupted by a signal, so loop until everything is written.
 * Params: fd socket, buf/len data.  Returns 0 on success, -1 on error
 * (including a send timeout, EPIPE, ECONNRESET).  Locks: none - the CALLER
 * serialises writers to one fd (server: client_t.send_mutex).
 */
int send_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/*
 * send_line - send `line` + '\n' with a single send_all() call.
 * Params: fd socket, line NUL-terminated text (no '\n').
 * Returns 0 / -1 (-1 also if the line exceeds PROTO_MAX_LINE).
 * Locks: none (caller serialises).
 */
int send_line(int fd, const char *line)
{
    char   tmp[PROTO_LINE_BUF];
    size_t len = strlen(line);
    if (len > PROTO_MAX_LINE)
        return -1;
    memcpy(tmp, line, len);
    tmp[len] = '\n';
    return send_all(fd, tmp, len + 1);
}

/*
 * net_listen - create, bind and listen on a TCP socket (all interfaces).
 * Params: port TCP port.  Returns the listening fd or -1 (error printed).
 * Locks: none.
 */
int net_listen(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    if (listen(fd, 128) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }
    return fd;
}

/*
 * net_connect - connect to host:port (host may be a dotted IP or a name).
 * Params: host, port (decimal string).  Returns a connected fd or -1.
 * Locks: none.
 */
int net_connect(const char *host, const char *port)
{
    struct addrinfo hints, *res = NULL, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, port, &hints, &res) != 0)
        return -1;

    int fd = -1;
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}
