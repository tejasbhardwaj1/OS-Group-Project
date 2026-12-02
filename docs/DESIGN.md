# Design Document: Multi-User Client-Server Messaging

This document explains how our messaging system is built and why we made the choices we did.
It is written in C with POSIX threads and TCP sockets, and it uses no outside libraries.
The wire format is described separately in `PROTOCOL.md`.

## 1. What the system does

One server program keeps track of who is online and stores every message. Any number of client
programs connect to it over TCP. Clients never talk to each other directly. A message from alice
to bob always goes alice, server, bob.

If bob is online he sees the message immediately. If he is offline, the server keeps it and gives
it to him the next time he logs in. Only the server stores messages. The clients keep nothing on
disk.

## 2. Architecture

```
   CLIENT (one per user)                          SERVER (one process)
 +---------------------------+              +--------------------------------------+
 | main thread               |              | main thread (accept loop)            |
 |   reads what you type     |   requests   |   waits in poll() for:               |
 |   sends it to the server -+------------->|    - a new connection                |
 |                           |              |    - Ctrl+C (through a pipe)         |
 | receiver thread           |   replies    |    - 'shutdown' typed on the console |
 |   reads from the socket   |<-------------+                                      |
 |   prints incoming lines   |  and pushed  |  one thread per connected client:    |
 +---------------------------+  messages    |   [alice] [bob] [carol] ...          |
                                             |      |      |      |                 |
         x N clients                         |      v      v      v                 |
                                             |  online table (protected by a mutex) |
                                             |      |                               |
                                             |      v                               |
                                             |  storage module (own mutex)          |
                                             |      |                               |
                                             |      v                               |
                                             |  messages.db (file on disk)          |
                                             +--------------------------------------+
```

### What happens when alice sends "hello" to bob

1. alice types `sendmessage bob hello`. Her client sends the line `SEND bob hello` to the server.
2. The server thread that handles alice checks the line, then saves the message to storage
   (marked as not delivered yet). It always saves first, so the message can never be lost.
3. It looks bob up in the online table. If he is online, it writes `MSG alice hello` to his
   socket, and bob's receiver thread prints `Message from alice: hello`.
4. alice gets `OK delivered to bob`, or `OK queued for bob (offline)` if he was not online.
5. If bob was offline, the message waits in storage. When bob logs in later, the server sends
   him everything that is still undelivered.

## 3. Source files

| File | What it is for |
|---|---|
| `protocol.h`, `protocol.c` | constants, command words, and small helpers that parse and validate lines |
| `net_utils.h`, `net_utils.c` | `send_all`, `recv_line` (line buffering), and socket setup |
| `storage.h`, `storage.c` | the message file and the list of valid users |
| `server_main.c` | `main`, signal handling, the accept loop, the shutdown sequence |
| `server_clients.h`, `server_clients.c` | one thread per client, the online table and its locks |
| `server_commands.c` | what each command does (LOGIN, SEND, GET, DEL, USERS, QUIT) |
| `server_internal.h` | the `client_t` struct, shared only by the two files above |
| `client_main.c` | the command line of the client, `connect`, command parsing |
| `client_recv.c`, `client_recv.h` | the receiver thread and printing to the screen |

We split the server into `server_clients.c` (threads and locking) and `server_commands.c`
(what the commands mean) so each file has one job. The locking rules all live in
`server_clients.c`; `server_commands.c` never touches the online-table mutex directly.

## 4. Server design

### 4.1 The accept thread

The main thread of the server sits in a single `poll()` call watching three things:

- the listening socket, which becomes readable when someone connects;
- the read end of a pipe, which is how a Ctrl+C reaches us (see section 7);
- standard input, so the operator can type `shutdown` or `users` on the server console.

It also wakes up once a second to clean up threads of clients that have already left.
When a connection arrives, `accept()` returns a new socket and we start a new thread for it.

### 4.2 One thread per client

Each connected client gets its own pthread (`client_thread` in `server_clients.c`). The thread
loops: read one line, hand it to `command_handle_line` (in `server_commands.c`), repeat. When the
client disconnects or sends QUIT, the thread cleans up and ends. The accept thread later calls
`pthread_join` on it and frees its memory.

We support 64 connections at once (`MAX_CLIENTS`). The assignment asks for at least 5, and we
tested with 6. A 65th connection gets `ERR server full` and is closed.

### 4.3 The online table

The server keeps an array of 64 pointers, one slot per connection. Each slot points to a
`client_t` struct holding the socket, the username, and a few flags. This array is the "online
list": username to socket. To find bob we simply scan the 64 slots, which is quick enough that a
hash table would be overkill.

The important fields of `client_t`:

- `username`: empty until the client logs in;
- `ready`: true once the client is logged in and may receive live pushes;
- `closing`: true while the client's thread is leaving;
- `refs`: how many other threads are currently using this client (explained in 6.4);
- `send_mutex`: a lock that makes sure only one thread writes to this socket at a time.

### 4.4 Login

When `LOGIN alice` arrives, the server:

1. checks alice is in `users.txt` (otherwise `ERR unknown user`);
2. reserves the name "alice" in the table. If another connection already holds it, the login is
   refused with `ERR user 'alice' is already connected`;
3. sends `OK Logged in as alice`;
4. sends all her undelivered messages as `UNREAD` lines;
5. marks her `ready`, after which other users' messages are pushed to her live.

Step 5 has to be done carefully so no message is lost or sent twice. Section 6.5 explains how.

## 5. Storage design

### 5.1 File format

Messages are stored in a plain text file, `messages.db`, one message per line:

```
id|sender|receiver|timestamp|delivered|text
17|alice|bob|1764423662|1|lunch at noon?
```

The id counts up and is never reused. The timestamp is Unix time in seconds. `delivered` is `0`
or `1`. The text comes last so it is allowed to contain `|` characters; usernames cannot contain
`|` because we only allow letters, digits, `_` and `-`. Message text cannot contain a newline, so
no escaping is needed.

We chose a flat file over SQLite because it needs no extra library and we can explain every byte
of it.

### 5.2 In memory and on disk

When the server starts it reads the whole file into an array in memory. Reads (history, unread
messages) then come straight from memory. Every change is also written to the file before the
function returns:

- **saving a message** appends one line to the file;
- **marking a message delivered** overwrites the single `0` character with `1` at a known
  position in the file, so we do not rewrite the file;
- **deleting a conversation** writes all the messages we are keeping into a temporary file and
  then uses `rename()` to replace the old file. `rename` is atomic, so a crash cannot leave a
  half-written file.

If the server crashes in the middle of appending a line, the next start notices that the last
line has no newline and cuts it off.

### 5.3 The user list

`users.txt` has one username per line. It is read once at start-up into a small array, and
`users_is_valid` checks a name against it. Blank lines and lines starting with `#` are ignored.

## 6. Concurrency design

This is the part that took the most thought. Many threads share the online table and the message
store at the same time, so we protect them with mutexes.

### 6.1 Threads

| Where | Thread | Blocks in |
|---|---|---|
| server | main (accept) thread | `poll()` |
| server | one thread per client | `poll()` + `read()` inside `recv_line`, waking every 200 ms |
| client | main thread | `poll()` on standard input |
| client | receiver thread | `poll()` + `read()` on the socket |

### 6.2 The locks

| Lock | What it protects |
|---|---|
| `g_online_mutex` (server_clients.c) | the online table and the fields of every `client_t` |
| `send_mutex` (one per client) | writing to that client's socket |
| `g_store_mutex` (storage.c) | the message array and the message file |
| `g_users_mutex` (storage.c) | the user list |
| `g_out_mutex` (client_recv.c) | printing to the client's screen |
| `done_mutex` + `done_cv` (client) | lets the client's main thread wait for the receiver to finish |

### 6.3 Lock order

If a thread ever needs two locks at once, it must take them in this order:

```
online mutex  ->  a client's send_mutex
online mutex  ->  storage mutex
```

The other locks are always taken alone. A thread holding the storage mutex or a send mutex never
tries to take the online mutex. Because everyone follows the same order, two threads can never
wait for each other in a circle, so there is no deadlock. The rule is written at the top of
`server_clients.c`.

In practice nesting happens in only two places: `client_try_ready` (online, then storage) and the
shutdown broadcast (online, then each client's send mutex).

### 6.4 Writing to a socket, and keeping a client alive while others use it

Two threads can want to write to bob's socket at the same time: bob's own thread (replying to a
command) and alice's thread (pushing a message). If both wrote at once, their bytes could mix.
So every write goes through `client_send`, which locks bob's `send_mutex` around one `send` call.
A multi-line reply such as a message history holds the lock for the whole reply, so a live
message cannot land in the middle of it. Each socket also has a 5 second send timeout, so a client
that stops reading cannot block a sender forever.

There is a second problem: what if bob disconnects at the exact moment alice is writing to him?
We do not want alice to touch a closed socket. So pushing a message follows three steps:

1. `client_acquire("bob")`: under the online mutex, find bob and add 1 to his `refs` counter;
2. write to his socket using his `send_mutex`;
3. `client_release`: subtract 1 from `refs`.

When bob's own thread wants to leave, it sets `closing = 1` (so nobody new can acquire him) and
then waits on a condition variable until `refs` drops to 0. Only then does it close the socket.
This way the socket cannot disappear while another thread is still using it.

### 6.5 The login race: no lost message, no duplicate

The tricky case is alice sending to bob at the same moment bob is logging in. There are two
dangers, and we handle each one separately.

**Danger 1: the message is lost.** alice might see bob as offline, while bob's check for unread
messages has already finished, so nobody delivers it. We prevent this with two rules:

- alice's thread always saves the message first and looks bob up second;
- bob only becomes `ready` inside one critical section (`client_try_ready`) that checks "are
  there zero unread messages?" and sets `ready` at the same time.

If the message was saved before that check, the check sees it and bob's login delivers it. If it
was saved after, then alice's lookup comes later still, so she finds bob ready and pushes it.

**Danger 2: the message is delivered twice.** We found this one by testing. alice's thread can be
paused for a moment between saving and looking bob up. During that pause bob can log in, receive
the message through his login, and become ready. Then alice's thread continues, finds bob ready
and pushes the same message again.

Our stress test caught this about once in every ten runs, which is why we run it many times.
The fix is that both paths (the login and the live push) must first *claim* the message by calling
`store_claim_delivered`. It flips the message's `delivered` flag from 0 to 1 while holding the
storage mutex, and only the caller that actually flipped it is allowed to send the message. The
other caller gets "already delivered" and skips it. If the send then fails, the sender calls
`store_release_claim` to put the flag back to 0, so the message is delivered at the next login.

## 7. Signals and shutdown

**SIGPIPE** is ignored. Without that, writing to a client that just disconnected would kill the
whole server. With it ignored, the write simply returns an error.

**Ctrl+C** (SIGINT) and SIGTERM are handled with the self-pipe trick. A signal handler is only
allowed to do very simple things, so ours does exactly one: it writes one byte into a pipe. The
main thread is watching the other end of that pipe in `poll()`, so it wakes up and starts the real
shutdown in normal code, where using mutexes and `free()` is safe.

The operator can also type `shutdown` on the server console; that is just another input in the
same `poll()`.

The shutdown sequence:

1. leave the accept loop and print `Server shutting down...`;
2. close the listening socket so no new clients can connect;
3. send `SHUTDOWN Server shutting down...` to every connected client;
4. each client thread notices the stop flag within 200 ms, closes its socket and ends;
5. the main thread joins every thread and frees every `client_t`;
6. close the message file, free the user list, close the pipe, and exit with status 0.

On the client side, when the receiver thread reads `SHUTDOWN` (or the connection drops) it prints
the message and stops. The main thread notices, joins the receiver, closes the socket and exits.

## 8. Client design

The client has two threads because it must wait for the user to type and wait for the server at
the same time.

- The **main thread** reads commands from standard input and writes requests to the socket.
- The **receiver thread** reads everything the server sends and prints it. Incoming messages
  appear as `Message from <sender>: <text>`.

Each thread uses its own half of the socket, so the socket itself needs no lock. The only shared
resource is the screen, which has a mutex so lines never get mixed up. On a real terminal, an
incoming message clears the current prompt line, prints, and redraws the `> ` prompt.

The main thread reads standard input with `poll()` and a 200 ms timeout rather than a plain
`fgets`. That lets it notice when the server has gone away even while it is waiting for the user
to type.

The first command must be `connect <ip> <username> [port]`. The client sends `LOGIN`, reads the
first reply itself, and only then starts the receiver thread. If the server answers with an error
(unknown user, already connected) the client prints it and exits.

## 9. Handling partial reads and writes

TCP is a stream of bytes, not a stream of messages. One `read()` might return half a line, or
three lines glued together. `recv_line` (in `net_utils.c`) keeps leftover bytes in a buffer and
only returns complete lines ending in a newline. Lines longer than 4096 bytes are discarded and
reported as an error. `send_all` does the opposite for writing: `send()` may accept only part of
the data, so it loops until everything has gone out.

## 10. Where each operating-system concept appears

| Concept | Where in the code |
|---|---|
| Processes | the server and each client are separate processes; the stress test uses `fork`, `execl`, `kill`, `waitpid` |
| Threads | `clients_spawn` and `client_thread` (server), `recv_start` and `receiver_main` (client) |
| Mutexes | `g_online_mutex`, `send_mutex`, `g_store_mutex`, `g_users_mutex`, `g_out_mutex` |
| Condition variables | `g_refs_cv` (waiting for `refs` to reach 0), `done_cv` (client waits for receiver) |
| Atomic variable | `g_stopping`, the server's stop flag |
| Sockets / IPC | `net_listen`, `net_connect`, `accept_one`; the self-pipe in `server_main.c` |
| I/O multiplexing | `poll()` in the accept loop, in `recv_line`, and in the client's input loop |
| File persistence | `storage.c`: append, in-place flag update, temp file + `rename` |
| Signals | `install_signals`, `on_signal` (SIGINT, SIGTERM, SIGPIPE) |
| Cleanup | `clients_shutdown_all`, `store_close`, `users_free` |

## 11. Testing

| Test | How to run | What it checks |
|---|---|---|
| `tests/test_storage.c` | `make test` | saving, history in both directions, delete, unread and delivered flags, the claim function (16 threads race, one wins), data surviving a restart, recovery of a half-written last line, 8 threads saving at once |
| `tests/test_protocol.c` | `make test` | command parsing and error codes, the length limits (32 and 1024, exactly at the edge and one over), `recv_line` with split lines, merged lines, CRLF, very long lines and end of file, and `send_all` with 3 MB |
| `tests/test_stress.c` | `make test` | starts the real server; 6 clients send 100 messages each at the same time, with one client logging in during the flood. Checks nothing is lost, duplicated, corrupted or reordered, that Ctrl+C exits cleanly, and that the message file is correct |
| `tests/run_demo.sh` | `make demo` | 16 scenarios with the real server and client programs: login, duplicate login, unknown user, real-time delivery, offline delivery, getmessages, deletemessages, restart, console `shutdown`, Ctrl+C |
| `tests/soak.sh` | `make soak` | runs the stress test 50 times in a row, because the login race only showed up in some runs |
| Sanitizers | `make asan`, `make tsan` | the whole suite under AddressSanitizer and ThreadSanitizer, which look for memory errors and data races |

We developed on macOS and also ran the whole suite on Linux (Ubuntu 24.04, gcc 13.3). It builds
with no warnings there and every test passes. The code uses only standard POSIX calls, and the
tests print PASS or FAIL for each check.

## 12. Known limitations

- The whole message database is kept in memory, and searches are linear. This is fine for
  thousands of messages but would not scale to millions.
- A saved message is flushed to the operating system but not forced to disk with `fsync` each
  time, so a power cut could lose the last few messages. A server crash does not.
- There are no passwords, and traffic is not encrypted. A username is the only identity.
  `users.txt` is read once at start-up.
- A message counts as delivered once it has been written to the receiver's socket. If the
  receiver's machine dies before reading it, the server does not know. A real system would add
  acknowledgements.
- The listener is IPv4 only, and at most 64 connections are allowed at once.
- `deletemessages` removes the conversation for both users, because there is only one copy on
  the server, and it also removes messages that were still undelivered.
- On a terminal, an incoming message hides whatever you were halfway through typing (it is still
  in the terminal's input buffer, just not shown), because we do not use a line-editing library.
- Timestamps are shown in the client's local time zone.
