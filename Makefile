CC      ?= cc
CFLAGS  ?= -O2
CFLAGS  += -std=c99 -Wall -Wextra -D_GNU_SOURCE -D_DARWIN_C_SOURCE
LDLIBS  =

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
LDLIBS += -lutil
endif

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin

SRCS := src/util.c src/config.c src/range.c src/ping.c src/net.c \
        src/pty.c src/tmux.c src/slave.c src/master.c src/launcher.c
OBJS := $(SRCS:.c=.o)

all: csshx-c

csshx-c: $(OBJS) src/main.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

src/%.o: src/%.c src/csshx.h
	$(CC) $(CFLAGS) -c -o $@ $<

tests/test_core: tests/test_core.c $(OBJS)
	$(CC) $(CFLAGS) -Isrc -o $@ $^ $(LDLIBS)

test: tests/test_core
	./tests/test_core
	sh tests/integration.sh

install: csshx-c
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 csshx-c $(DESTDIR)$(BINDIR)/csshx-c

clean:
	rm -f csshx-c src/*.o tests/test_core

.PHONY: all test install clean
