# Wire Protocol

Transport: one TCP connection per client.
Framing: **one message = one line**, terminated by `\n`. A trailing `\r` (as sent by
`telnet`) is stripped by the receiver. Encoding: bytes (we only generate ASCII;
UTF-8 text is passed through untouched).

Limits (all in `protocol.h`):

| Item                        | Limit                                             |
|-----------------------------|---------------------------------------------------|
| Username                    | 1–32 chars from `A-Z a-z 0-9 _ -`                 |
| Message text                | 1–1024 bytes, no control characters except TAB    |
| Whole protocol line         | 4096 bytes (longer lines are discarded + `ERR`)  |
| Timestamps                  | decimal Unix epoch seconds (single token)         |

Because a line ends at `\n`, **message text can never contain a newline**. The
server additionally *rejects* any text containing `\r` or other control
characters (`ERR message contains illegal characters`), so a message can never be
used to smuggle a second protocol line.

Commands are case sensitive and upper case. A command word is separated from its
arguments by **exactly one space**; for `SEND` the text is everything after the
single space that follows the receiver name, kept verbatim.

## Client → Server

| Request              | Meaning                                   | Success reply(ies)                                      | Error replies (all `ERR <reason>`)                                |
|----------------------|-------------------------------------------|---------------------------------------------------------|-------------------------------------------------------------------|
| `LOGIN <user>`       | Authenticate. Must be the first command.  | `OK Logged in as <user>`, then `UNREAD …` lines, then `UNREADEND <n>` | `unknown user`, `user already connected`, `already logged in`, `server full` – server then closes the connection |
| `SEND <to> <text>`   | Send a message to `<to>`.                 | `OK delivered to <to>` (receiver online) or `OK queued for <to> (offline)` | `unknown user '<to>'`, `message too long`, `message is empty`, … |
| `GET <user>`         | Full history between me and `<user>`.     | zero or more `HIST …` lines, then `HISTEND <n>`         | `unknown user '<user>'`                                           |
| `DEL <user>`         | Delete all messages between me and `<user>` (both directions) from the server. | `OK deleted <n> message(s)` | `unknown user '<user>'`            |
| `USERS`              | List users currently connected.           | `USERLIST a,b,c`                                        | –                                                                 |
| `QUIT`               | Disconnect gracefully.                    | `OK bye`, then the server closes the socket             | –                                                                 |

Before `LOGIN` succeeds every command except `LOGIN` is answered with
`ERR not logged in`. A failed `LOGIN` closes the connection.

Any malformed request gets `ERR <reason>` (`unknown command`, `missing argument`,
`too many arguments`, `invalid username`, …) and the connection stays open.

## Server → Client

| Line                                   | When                                                                 |
|----------------------------------------|----------------------------------------------------------------------|
| `OK <info>`                            | A command succeeded; `<info>` is free text for humans.               |
| `ERR <reason>`                         | A command failed; `<reason>` is free text.                           |
| `MSG <from> <text>`                    | **Real-time push** of a message from `<from>` (receiver is online).  |
| `UNREAD <from> <epoch> <text>`         | A message that arrived while the user was offline (sent after `LOGIN`). |
| `UNREADEND <count>`                    | End of the unread flush; `<count>` unread messages were sent.        |
| `HIST <epoch> <from> <to> <text>`      | One line of a `GET` history, oldest first.                           |
| `HISTEND <count>`                      | End of a `GET` history.                                              |
| `USERLIST a,b,c`                       | Reply to `USERS`: comma-separated, alphabetical, no spaces.          |
| `SHUTDOWN Server shutting down...`     | Server is stopping; the client must terminate.                       |

`MSG`, `UNREAD` and `SHUTDOWN` lines are **asynchronous**: they may appear at any
point between replies. Every line is written atomically with respect to other
lines for the same client (per-client send mutex), so multi-line replies such as
`HIST…HISTEND` are never interleaved with a `MSG` push.

## Example session

```
C: LOGIN bob
S: OK Logged in as bob
S: UNREAD alice 1764423662 are you there?
S: UNREADEND 1
C: USERS
S: USERLIST alice,bob
S: MSG alice lunch at noon?          <- pushed asynchronously
C: SEND alice sure!
S: OK delivered to alice
C: GET alice
S: HIST 1764423662 alice bob are you there?
S: HIST 1764423701 alice bob lunch at noon?
S: HIST 1764423713 bob alice sure!
S: HISTEND 3
C: SEND zed hello
S: ERR unknown user 'zed'
C: QUIT
S: OK bye
```

## Message delivery rules

1. The server **always saves** a message (undelivered) before trying to push it.
2. Delivery is **exactly-once**: before writing a message to a socket (live push *or* login
   flush) the server atomically *claims* it by flipping its stored `delivered` flag 0 → 1; only the
   thread that wins the claim writes it. If the write fails the claim is released and the message
   stays undelivered. If the receiver is offline it stays undelivered too.
3. At `LOGIN` the server sends all undelivered messages for that user (`UNREAD`) and only then
   makes the user eligible for live pushes (see `docs/DESIGN.md`, "Login / delivery race").
