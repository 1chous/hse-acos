CC = cc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Werror -O2
COMMON = src/net.c src/config.c

.PHONY: all check
all: build/elevator-server build/elevator-client

build:
	mkdir -p build

build/elevator-server: src/server.c src/model.c $(COMMON) src/common.h | build
	$(CC) $(CFLAGS) src/server.c src/model.c $(COMMON) -o $@

build/elevator-client: src/client.c $(COMMON) src/common.h | build
	$(CC) $(CFLAGS) src/client.c $(COMMON) -o $@

check: all
	python3 tests/test.py
