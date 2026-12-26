CFLAGS ?= -Os -pipe
CFLAGS += -std=c11 -Wall -Wextra
PREFIX ?= /usr/local
PLAYERCTL ?= playerctl
CURL ?= curl
DBUS_SEND ?= dbus-send
WINDRES ?= windres

macht: macht.c unix.c macht.h
	$(CC) $(CFLAGS) -DPLAYERCTL='"$(PLAYERCTL)"' -DCURL='"$(CURL)"' \
		-DDBUS_SEND='"$(DBUS_SEND)"' $(LDFLAGS) -o $@ macht.c unix.c

# With a MinGW-w64 compiler: make macht.exe CC=x86_64-w64-mingw32-gcc WINDRES=x86_64-w64-mingw32-windres
macht.exe: macht.c windows.c macht.h macht.rc macht.manifest
	$(WINDRES) -O coff -o macht.res.o macht.rc
	$(CC) $(CFLAGS) -D_FILE_OFFSET_BITS=64 -D__USE_MINGW_ANSI_STDIO=1 -mwindows -static $(LDFLAGS) \
		-o $@ macht.c windows.c macht.res.o -lruntimeobject
	rm -f macht.res.o

install: macht
	install -Dm755 macht $(DESTDIR)$(PREFIX)/bin/macht

clean:
	rm -f macht macht.exe macht.res.o

.PHONY: install clean
