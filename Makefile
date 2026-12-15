# Makefile for whatsapp-web-wrapper
# Build:                 make
# Install system-wide:   sudo make install
# Install locally:       make install PREFIX=$HOME/.local

CC       ?= gcc
PREFIX   ?= /usr/local
DESTDIR  ?=
PKGS      = gtk+-3.0 webkit2gtk-4.1
CFLAGS   += -O2 -Wall -Wextra $(shell pkg-config --cflags $(PKGS))
LDFLAGS  += $(shell pkg-config --libs $(PKGS))

BIN      = whatsapp-web-wrapper
DESKTOP  = whatsapp-web-wrapper.desktop
ICON     = whatsapp-web-wrapper.svg

all: $(BIN)

$(BIN): whatsapp-web-wrapper.c
	$(CC) whatsapp-web-wrapper.c -o $@ $(CFLAGS) $(LDFLAGS)

install: $(BIN)
	mkdir -p $(DESTDIR)$(PREFIX)/bin
	mkdir -p $(DESTDIR)$(PREFIX)/share/applications
	mkdir -p $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps
	install -m 755 $(BIN)     $(DESTDIR)$(PREFIX)/bin/
	install -m 644 $(DESKTOP) $(DESTDIR)$(PREFIX)/share/applications/
	install -m 644 $(ICON)    $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/
	@command -v update-desktop-database >/dev/null && update-desktop-database $(DESTDIR)$(PREFIX)/share/applications || true
	@command -v gtk-update-icon-cache   >/dev/null && gtk-update-icon-cache -f -t $(DESTDIR)$(PREFIX)/share/icons/hicolor || true

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN)
	rm -f $(DESTDIR)$(PREFIX)/share/applications/$(DESKTOP)
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(ICON)

clean:
	rm -f $(BIN)

.PHONY: all install uninstall clean
