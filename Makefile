CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local
MANDIR  ?= $(PREFIX)/share/man
BASHDIR ?= $(PREFIX)/share/bash-completion/completions

BUILD = $(CC) $(CPPFLAGS) -std=gnu11 -Wall -Wextra -Wshadow

dczen: dczen.c dckit.h
	$(BUILD) $(CFLAGS) $(LDFLAGS) -o $@ dczen.c -lm

# One file that runs on any Linux of the same architecture.
static: dczen.c dckit.h
	$(BUILD) -Os -s -static -o dczen-static dczen.c -lm

# With memory and undefined-behaviour checks, for testing.
debug: dczen-debug

dczen-debug: dczen.c dckit.h
	$(BUILD) -Og -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $@ dczen.c -lm

# Needs python3 and tmux.
test: dczen-debug
	python3 tests/test.py ./dczen-debug

install: dczen
	install -Dm755 dczen $(DESTDIR)$(PREFIX)/bin/dczen
	install -Dm644 dczen.1 $(DESTDIR)$(MANDIR)/man1/dczen.1
	install -Dm644 completions/dczen.bash $(DESTDIR)$(BASHDIR)/dczen

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dczen $(DESTDIR)$(MANDIR)/man1/dczen.1 $(DESTDIR)$(BASHDIR)/dczen

clean:
	rm -f dczen dczen-debug dczen-static

.PHONY: static debug test install uninstall clean
