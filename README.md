# Multi-User Messaging (Client-Server) in C

This is our OS group project: a chat server and a command-line client written in C with
pthreads and TCP sockets. The server stores all the messages in a file, delivers them live to
users who are online, and holds them for users who are offline until they log in.

The design is explained in `docs/DESIGN.md` and the message format in `docs/PROTOCOL.md`.

## Building

You need a C compiler (gcc), `make`, and pthreads, which any Linux machine has.

```bash
make
```

This produces two programs, `server` and `client`. Run `make clean` to delete them again.

## Running it

Start the server in one terminal. It listens on the port you give it (we use 5000):

```bash
./server 5000
```

It reads the valid usernames from `users.txt` (alice, bob, carol, dave, eve, frank) and keeps the
messages in `messages.db`. You can stop it with Ctrl+C or by typing `shutdown` in its terminal.
Typing `users` there lists who is online.

Then start a client in as many other terminals as you like:

```bash
./client
> connect 127.0.0.1 alice
> sendmessage bob hello, how are you?
> getmessages bob
> getuserlist
> deletemessages bob
> shutdown
```

If you leave out the port, the client uses 5000. To use another port, add it at the end:
`connect 127.0.0.1 alice 6000`.

| Command | What it does |
|---|---|
| `connect <server IP> <user name> [port]` | log in. Shows any messages you missed while offline. If the name is not valid, or that user is already connected, the server's error is shown and the client exits |
| `sendmessage <user> <message>` | send a message (spaces are fine, up to 1024 characters) |
| `getmessages <user>` | show the whole conversation with that user, with times |
| `deletemessages <user>` | delete the conversation with that user from the server |
| `getuserlist` | show who is connected right now |
| `shutdown` | disconnect and quit (Ctrl+D does the same) |

When a message arrives it is printed straight away as `Message from <sender>: <text>`. If the
server shuts down, every client prints `Server shutting down...` and exits.

To add users, put more names in `users.txt` (letters, digits, `_` or `-`, up to 32 characters)
and restart the server.

## Tests

```bash
make test    # all the tests below, one after another
make demo    # just the scripted demo with several real clients
make soak    # run the stress test 50 times in a row (make soak N=100 for more)
make asan    # everything again with AddressSanitizer (memory errors)
make tsan    # everything again with ThreadSanitizer (data races)
```

- `tests/test_storage.c` and `tests/test_protocol.c` are unit tests for the message store, the
  command parser and the line reading.
- `tests/test_stress.c` starts the real server and has 6 clients send 100 messages each at the
  same time, then checks that every message arrived exactly once and in order.
- `tests/run_demo.sh` starts a server and several real clients, types commands into them, and
  prints PASS or FAIL for each scenario (login, duplicate login, offline delivery, history,
  delete, restart, shutdown and so on).

`make test` and `make demo` need `bash`. They write temporary files under `/tmp` and use a
random port, so they do not touch your own `messages.db`.

## Trying it on two machines

1. On the server machine, find its IP address and start the server:
   ```bash
   hostname -I
   ./server 5000
   ```
2. Allow the port through that machine's firewall. Use whichever matches the system:
   ```bash
   sudo ufw allow 5000/tcp
   sudo firewall-cmd --add-port=5000/tcp --permanent && sudo firewall-cmd --reload
   sudo iptables -I INPUT -p tcp --dport 5000 -j ACCEPT
   ```
3. On the other machine, check that the port can be reached, then connect:
   ```bash
   nc -vz <server IP> 5000
   ./client
   > connect <server IP> bob
   ```

If it does not connect, check that the IP is right, that the server is actually running, that the
firewall rule is active, and that nothing else is using the port (`ss -ltnp | grep 5000`). You
can also talk to the server by hand with `nc <server IP> 5000` and type lines like `LOGIN alice`
or `USERS`.

## What is in the folder

```
protocol.h / protocol.c         constants and parsing helpers for the message format
net_utils.h / net_utils.c       reading and writing sockets (send_all, recv_line)
storage.h / storage.c           the message file and the user list
server_main.c                   starts the server, handles signals, accepts connections
server_clients.h / .c           one thread per client, the online-user table, locks
server_commands.c               what LOGIN, SEND, GET, DEL, USERS and QUIT do
server_internal.h               struct shared by the two files above
client_main.c                   the client's command line
client_recv.h / client_recv.c   the client's receiver thread
users.txt                       the valid users
Makefile                        build and test targets
tests/                          unit tests, stress test, demo script
docs/                           DESIGN.md and PROTOCOL.md
```
