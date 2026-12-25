CFLAGS ?= -Os -pipe
CFLAGS += -std=c11 -Wall -Wextra
PREFIX ?= /usr/local
PLAYERCTL ?= playerctl
CURL ?= curl
DBUS_SEND ?= dbus-send

macht: macht.c
	$(CC) $(CFLAGS) -DPLAYERCTL='"$(PLAYERCTL)"' -DCURL='"$(CURL)"' \
		-DDBUS_SEND='"$(DBUS_SEND)"' $(LDFLAGS) -o $@ macht.c

install: macht
	install -Dm755 macht $(DESTDIR)$(PREFIX)/bin/macht

clean:
	rm -f macht

.PHONY: install clean
