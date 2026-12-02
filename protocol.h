/*
 * protocol.h - Wire protocol shared by the client and the server.
 *
 * The protocol is a plain-text, newline-terminated, line-oriented protocol:
 * every message is ONE line, terminated by '\n' (a trailing '\r' is tolerated
 * so that `telnet`/`nc` work).  Full description: docs/PROTOCOL.md.
 *
 *   Client -> Server              Server -> Client
 *   ---------------------------   ------------------------------------------
 *   LOGIN <user>                  OK <info>          ERR <reason>
 *   SEND <to> <text>              MSG <from> <text>                (live push)
 *   GET <user>                    UNREAD <from> <epoch> <text>     (at login)
 *   DEL <user>                    UNREADEND <count>
 *   USERS                         HIST <epoch> <from> <to> <text>  ... HISTEND <n>
 *   QUIT                          USERLIST a,b,c
 *                                 SHUTDOWN <text>
 *
 * Timestamps on the wire are decimal Unix epoch seconds (one token, no
 * spaces); the client turns them into a human readable form.
 *
 * This header also declares the small, pure (lock free, thread safe) parsing
 * helpers implemented in protocol.c.  They are used by BOTH programs and are
 * unit tested in tests/test_protocol.c.
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stddef.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* Limits and defaults                                                */
/* ------------------------------------------------------------------ */
#define PROTO_DEFAULT_PORT 5000   /* used when the client gets no port      */
#define PROTO_MAX_USERNAME 32     /* characters, not counting the '\0'      */
#define PROTO_MAX_MSG      1024   /* characters of message text             */
#define PROTO_MAX_LINE     4096   /* longest legal protocol line (no '\n')  */

/* Buffers that hold one protocol line must be at least this big.         */
#define PROTO_LINE_BUF     (PROTO_MAX_LINE + 2)

/* ------------------------------------------------------------------ */
/* Command words (client -> server)                                   */
/* ------------------------------------------------------------------ */
#define CMD_LOGIN "LOGIN"
#define CMD_SEND  "SEND"
#define CMD_GET   "GET"
#define CMD_DEL   "DEL"
#define CMD_USERS "USERS"
#define CMD_QUIT  "QUIT"

/* ------------------------------------------------------------------ */
/* Response words (server -> client)                                  */
/* ------------------------------------------------------------------ */
#define RSP_OK        "OK"
#define RSP_ERR       "ERR"
#define RSP_MSG       "MSG"
#define RSP_UNREAD    "UNREAD"
#define RSP_UNREADEND "UNREADEND"
#define RSP_HIST      "HIST"
#define RSP_HISTEND   "HISTEND"
#define RSP_USERLIST  "USERLIST"
#define RSP_SHUTDOWN  "SHUTDOWN"

/* Human readable text carried by the SHUTDOWN broadcast. */
#define SHUTDOWN_TEXT "Server shutting down..."

/* ------------------------------------------------------------------ */
/* Request parsing                                                    */
/* ------------------------------------------------------------------ */

/* Which command a request line contained. */
typedef enum {
    PCMD_UNKNOWN = 0,
    PCMD_LOGIN,
    PCMD_SEND,
    PCMD_GET,
    PCMD_DEL,
    PCMD_USERS,
    PCMD_QUIT
} proto_cmd_t;

/* Result of parsing / validating a request (PROTO_OK == 0 means success). */
typedef enum {
    PROTO_OK = 0,
    PROTO_E_EMPTY,        /* blank line                                   */
    PROTO_E_UNKNOWN_CMD,  /* first word is not a known command            */
    PROTO_E_MISSING_ARG,  /* e.g. "SEND bob" or "LOGIN"                   */
    PROTO_E_EXTRA_ARG,    /* e.g. "USERS now" or "GET a b"                */
    PROTO_E_BAD_USERNAME, /* empty, > 32 chars or illegal characters      */
    PROTO_E_MSG_EMPTY,    /* message text is empty                        */
    PROTO_E_MSG_TOO_LONG, /* message text is longer than PROTO_MAX_MSG    */
    PROTO_E_MSG_BAD_CHAR  /* control character (e.g. '\r', '\n') in text  */
} proto_err_t;

/*
 * A parsed request.  `user` and `text` are pointers INTO the line buffer that
 * was handed to proto_parse_request() (which is modified in place), so they
 * are only valid as long as that buffer is.  Unused fields are NULL.
 */
typedef struct {
    proto_cmd_t cmd;
    char       *user;   /* LOGIN / SEND (receiver) / GET / DEL */
    char       *text;   /* SEND only                            */
} proto_request_t;

/*
 * proto_parse_request - parse and fully validate one client->server line.
 * `line` must be NUL terminated WITHOUT its '\n'; it is modified in place.
 * Returns PROTO_OK and fills *req, or an error code (use proto_strerror).
 * No locks; thread safe.
 */
proto_err_t proto_parse_request(char *line, proto_request_t *req);

/* Short, human readable text for an error code (static string). */
const char *proto_strerror(proto_err_t e);

/*
 * proto_valid_username - 1 if `s` is 1..PROTO_MAX_USERNAME characters, all of
 * them letters, digits, '_' or '-'; otherwise 0.  (This also guarantees that a
 * name never contains the storage separator '|' or a space.)
 */
int proto_valid_username(const char *s);

/*
 * proto_check_text - validate message text: PROTO_OK, PROTO_E_MSG_EMPTY,
 * PROTO_E_MSG_TOO_LONG or PROTO_E_MSG_BAD_CHAR (control chars except TAB).
 */
proto_err_t proto_check_text(const char *s);

/*
 * proto_split_token - split the first space-delimited word off `s`.
 * Writes '\0' over the separating space, stores the text after that single
 * space in *rest (an empty string if there is none) and returns `s`.
 * Returns NULL if `s` is NULL.
 */
char *proto_split_token(char *s, char **rest);

/* Safe string copy: always NUL terminates, never overruns `dst`. */
void proto_strlcpy(char *dst, size_t dstsz, const char *src);

/*
 * proto_format_time - format epoch seconds as "YYYY-MM-DD HH:MM:SS" (local
 * time, thread safe via localtime_r).  `buf` should hold >= 20 bytes.
 */
void proto_format_time(time_t t, char *buf, size_t bufsz);

#endif /* PROTOCOL_H */
