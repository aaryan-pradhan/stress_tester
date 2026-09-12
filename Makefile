CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=gnu11 -pthread -Iinclude
LDLIBS  := -lcurl -lcjson -lrt -lm -pthread

SERVER_SRC := src/server.c src/http.c src/jobtable.c src/engine.c src/ai.c src/verdict.c src/compare.c src/common.c
TESTS      := bin/test_compare bin/test_verdict bin/test_jobtable

all: bin/ccserver lib/libccfs.so

bin/ccserver: $(SERVER_SRC) $(wildcard include/*.h) | bin
	$(CC) $(CFLAGS) -o $@ $(SERVER_SRC) $(LDLIBS)

# Preloaded into every generator, oracle and candidate binary to turn it into a fork server.
lib/libccfs.so: src/forkserver.c include/fsproto.h | lib
	$(CC) $(CFLAGS) -shared -fPIC -o $@ src/forkserver.c

bin/test_compare: tests/unit/test_compare.c src/compare.c | bin
	$(CC) $(CFLAGS) -o $@ $^ -lm

bin/test_verdict: tests/unit/test_verdict.c src/verdict.c src/compare.c src/common.c | bin
	$(CC) $(CFLAGS) -o $@ $^ -lrt -lm

bin/test_jobtable: tests/unit/test_jobtable.c src/jobtable.c src/common.c | bin
	$(CC) $(CFLAGS) -o $@ $^ -lrt -pthread

test: $(TESTS)
	@for t in $(TESTS); do ./$$t || exit 1; done

bin lib:
	mkdir -p $@

clean:
	rm -rf bin lib

.PHONY: all test clean
