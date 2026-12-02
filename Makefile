# Makefile - multi-user messaging project (C, pthreads, POSIX sockets)
#
#   make            build ./server and ./client
#   make test       build and run all tests (unit + stress + scripted demo)
#   make demo       only the scripted multi-client demo (tests/run_demo.sh)
#   make soak       run the concurrency stress test 50 times (N=100 for more)
#   make asan       clean build with AddressSanitizer+UBSan, run the tests, clean
#   make tsan       clean build with ThreadSanitizer, run the tests, clean
#   make clean      remove build products
#
# Extra flags can be passed in, e.g.:  make SAN=address,undefined

ifeq ($(origin CC),default)
CC      := gcc
endif
SAN     ?=
CFLAGS  += -std=gnu11 -Wall -Wextra -pthread -O2 -g
LDFLAGS += -pthread
ifneq ($(SAN),)
CFLAGS  += -fsanitize=$(SAN) -fno-omit-frame-pointer
LDFLAGS += -fsanitize=$(SAN)
endif

BUILD := build

COMMON_OBJS := $(BUILD)/protocol.o $(BUILD)/net_utils.o
SERVER_OBJS := $(BUILD)/server_main.o $(BUILD)/server_clients.o $(BUILD)/server_commands.o $(BUILD)/storage.o $(COMMON_OBJS)
CLIENT_OBJS := $(BUILD)/client_main.o $(BUILD)/client_recv.o $(COMMON_OBJS)

TESTS := $(BUILD)/test_storage $(BUILD)/test_protocol $(BUILD)/test_stress

.PHONY: all server client test demo soak asan tsan clean

all: server client

server: $(SERVER_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

client: $(CLIENT_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

# --- object files (all depend on every header: tiny project, always correct) ---
HEADERS := $(wildcard *.h) $(wildcard tests/*.h)

$(BUILD)/%.o: %.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -I. -c -o $@ $<

$(BUILD):
	mkdir -p $(BUILD)

# --- tests ---
$(BUILD)/test_storage: tests/test_storage.c $(BUILD)/storage.o $(BUILD)/protocol.o $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -I. -o $@ tests/test_storage.c $(BUILD)/storage.o $(BUILD)/protocol.o

$(BUILD)/test_protocol: tests/test_protocol.c $(COMMON_OBJS) $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -I. -o $@ tests/test_protocol.c $(COMMON_OBJS)

$(BUILD)/test_stress: tests/test_stress.c $(COMMON_OBJS) $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -I. -o $@ tests/test_stress.c $(COMMON_OBJS)

test: all $(TESTS)
	@echo "=== unit: storage ===";  $(BUILD)/test_storage
	@echo "=== unit: protocol ==="; $(BUILD)/test_protocol
	@echo "=== stress: concurrent clients ==="; $(BUILD)/test_stress ./server
	@echo "=== scripted demo ===";  bash tests/run_demo.sh
	@echo "ALL TESTS PASSED"

demo: all
	bash tests/run_demo.sh

# Repeats the stress test and stops at the first failure.  N=<runs> to change.
N ?= 50
soak: all $(BUILD)/test_stress
	@bash tests/soak.sh $(BUILD)/test_stress ./server $(N)

asan:
	$(MAKE) clean
	$(MAKE) SAN=address,undefined test
	$(MAKE) clean

tsan:
	$(MAKE) clean
	$(MAKE) SAN=thread test
	$(MAKE) clean

clean:
	rm -rf $(BUILD) server client
