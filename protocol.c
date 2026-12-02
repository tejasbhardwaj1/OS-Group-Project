/*
 * protocol.c - pure parsing / validation helpers for the wire protocol.
 *
 * Nothing in this file touches global state, so every function is thread safe
 * and needs no mutex.
 */
#include "protocol.h"

#include <string.h>
#include <time.h>

/*
 * proto_strlcpy - copy `src` into `dst` (capacity `dstsz`), truncating if
 * needed, and always NUL terminate.
 * Params: dst/dstsz destination buffer, src source string.
 * Locks: none.
 */
void proto_strlcpy(char *dst, size_t dstsz, const char *src)
{
    if (dstsz == 0)
        return;
    size_t n = strlen(src);
    if (n >= dstsz)
        n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/*
 * proto_split_token - cut the first space-delimited word off `s`.
 * Params: s    string to split (modified: the first space becomes '\0')
 *         rest receives a pointer to what follows that ONE space, or to the
 *              terminating '\0' of `s` if there is no space.
 * Returns `s` (now the first word) or NULL if s is NULL.
 * Locks: none.
 */
char *proto_split_token(char *s, char **rest)
{
    if (s == NULL)
        return NULL;
    char *sp = strchr(s, ' ');
    if (sp == NULL) {
        *rest = s + strlen(s);
    } else {
        *sp = '\0';
        *rest = sp + 1;
    }
    return s;
}

/*
 * proto_valid_username - see protocol.h.  Allowed: [A-Za-z0-9_-]{1,32}.
 * Locks: none.
 */
int proto_valid_username(const char *s)
{
    size_t n = 0;
    if (s == NULL)
        return 0;
    for (; s[n] != '\0'; n++) {
        unsigned char c = (unsigned char)s[n];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok || n >= PROTO_MAX_USERNAME)
            return 0;
    }
    return n >= 1;
}

/*
 * proto_check_text - validate message text (length and characters).
 * Params: s the text (NUL terminated).
 * Returns PROTO_OK or a PROTO_E_MSG_* code.  Locks: none.
 */
proto_err_t proto_check_text(const char *s)
{
    size_t n = strlen(s);
    if (n == 0)
        return PROTO_E_MSG_EMPTY;
    if (n > PROTO_MAX_MSG)
        return PROTO_E_MSG_TOO_LONG;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        /* Reject control characters (this includes '\r' and '\n'), but allow
         * TAB.  Bytes >= 0x80 (UTF-8) are fine. */
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return PROTO_E_MSG_BAD_CHAR;
    }
    return PROTO_OK;
}

/*
 * proto_strerror - map an error code to the text used in "ERR <reason>".
 * Locks: none.
 */
const char *proto_strerror(proto_err_t e)
{
    switch (e) {
    case PROTO_OK:             return "ok";
    case PROTO_E_EMPTY:        return "empty command";
    case PROTO_E_UNKNOWN_CMD:  return "unknown command";
    case PROTO_E_MISSING_ARG:  return "missing argument";
    case PROTO_E_EXTRA_ARG:    return "too many arguments";
    case PROTO_E_BAD_USERNAME: return "invalid username (1-32 letters, digits, _ or -)";
    case PROTO_E_MSG_EMPTY:    return "message is empty";
    case PROTO_E_MSG_TOO_LONG: return "message too long (max 1024 characters)";
    case PROTO_E_MSG_BAD_CHAR: return "message contains illegal characters";
    }
    return "protocol error";
}

/*
 * proto_parse_request - parse one request line (see protocol.h).
 *
 * Grammar (one space between words):
 *   LOGIN <user> | GET <user> | DEL <user> | SEND <user> <text> | USERS | QUIT
 *
 * Params: line the request without '\n' (modified in place),
 *         req  output; req->user / req->text point into `line`.
 * Returns PROTO_OK or the first error found.  Locks: none.
 */
proto_err_t proto_parse_request(char *line, proto_request_t *req)
{
    char *rest = NULL;

    req->cmd  = PCMD_UNKNOWN;
    req->user = NULL;
    req->text = NULL;

    if (line == NULL || line[0] == '\0')
        return PROTO_E_EMPTY;

    char *word = proto_split_token(line, &rest);

    if (strcmp(word, CMD_USERS) == 0 || strcmp(word, CMD_QUIT) == 0) {
        req->cmd = (word[0] == 'U') ? PCMD_USERS : PCMD_QUIT;
        return (*rest == '\0') ? PROTO_OK : PROTO_E_EXTRA_ARG;
    }

    if (strcmp(word, CMD_LOGIN) == 0 || strcmp(word, CMD_GET) == 0 ||
        strcmp(word, CMD_DEL) == 0) {
        req->cmd = (word[0] == 'L') ? PCMD_LOGIN
                 : (word[0] == 'G') ? PCMD_GET : PCMD_DEL;
        if (*rest == '\0')
            return PROTO_E_MISSING_ARG;
        char *extra = NULL;
        char *user = proto_split_token(rest, &extra);
        if (*extra != '\0')
            return PROTO_E_EXTRA_ARG;
        if (!proto_valid_username(user))
            return PROTO_E_BAD_USERNAME;
        req->user = user;
        return PROTO_OK;
    }

    if (strcmp(word, CMD_SEND) == 0) {
        req->cmd = PCMD_SEND;
        if (*rest == '\0')
            return PROTO_E_MISSING_ARG;
        char *text = NULL;
        char *user = proto_split_token(rest, &text);
        if (!proto_valid_username(user))
            return PROTO_E_BAD_USERNAME;
        if (*text == '\0')
            return PROTO_E_MISSING_ARG;
        proto_err_t te = proto_check_text(text);
        if (te != PROTO_OK)
            return te;
        req->user = user;
        req->text = text;
        return PROTO_OK;
    }

    return PROTO_E_UNKNOWN_CMD;
}

/*
 * proto_format_time - "YYYY-MM-DD HH:MM:SS" in local time.
 * Params: t epoch seconds, buf/bufsz output.  Locks: none (localtime_r).
 */
void proto_format_time(time_t t, char *buf, size_t bufsz)
{
    struct tm tmv;
    if (localtime_r(&t, &tmv) == NULL ||
        strftime(buf, bufsz, "%Y-%m-%d %H:%M:%S", &tmv) == 0) {
        proto_strlcpy(buf, bufsz, "?");
    }
}
