# Isolated Stage0 experiment — NOT production. Does NOT touch baseline or frozen files.
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-unused-parameter -std=gnu11 -fPIC -pthread
SAN_CFLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
TSAN_CFLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=thread

DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
BIN := distributed_faa

all: $(BIN)

$(BIN): distributed_faa.c
	$(CC) $(CFLAGS) -o $@ distributed_faa.c -pthread

# strict diagnostics alias
strict: $(BIN)

asan-ubsan: distributed_faa.c
	$(CC) $(SAN_CFLAGS) -o $(BIN)-asan distributed_faa.c -pthread -fsanitize=address,undefined
tsan: distributed_faa.c
	$(CC) $(TSAN_CFLAGS) -o $(BIN)-tsan distributed_faa.c -pthread -fsanitize=thread

# LSan is part of asan build; explicit target for evidence
asan-ubsan-lsan: distributed_faa.c
	$(CC) $(SAN_CFLAGS) -o $(BIN)-asan-lsan distributed_faa.c -pthread -fsanitize=address,undefined,leak

clean:
	rm -f $(BIN) $(BIN)-asan $(BIN)-tsan $(BIN)-asan-lsan

.PHONY: all strict clean asan-ubsan tsan asan-ubsan-lsan
