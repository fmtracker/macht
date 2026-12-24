CFLAGS ?= -Os -pipe
CFLAGS += -std=c11 -Wall -Wextra
PREFIX ?= /usr/local
PLAYERCTL ?= playerctl
CURL ?= curl

macht: macht.c
	$(CC) $(CFLAGS) -DPLAYERCTL='"$(PLAYERCTL)"' -DCURL='"$(CURL)"' $(LDFLAGS) -o $@ macht.c

install: macht
	install -Dm755 macht $(DESTDIR)$(PREFIX)/bin/macht

clean:
	rm -f macht

.PHONY: install clean
