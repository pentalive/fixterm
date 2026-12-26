CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
PKGS     = sdl2 freetype2 fontconfig vterm
CFLAGS  += $(shell pkg-config --cflags $(PKGS))
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lutil -lm

fixterm: fixterm.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)


PREFIX  ?= /usr/local

install: fixterm
	install -Dm755 fixterm $(DESTDIR)$(PREFIX)/bin/fixterm
	install -Dm644 fixterm.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/fixterm.svg
	mkdir -p $(DESTDIR)$(PREFIX)/share/applications
	sed 's|@BIN@|$(PREFIX)/bin/fixterm|' fixterm.desktop.in > $(DESTDIR)$(PREFIX)/share/applications/fixterm.desktop


clean:
	rm -f fixterm

.PHONY: install install-user clean

# Per-user install: binary, icon and menu entry (no root needed)
install-user: fixterm
	install -Dm755 fixterm $(HOME)/.local/bin/fixterm
	install -Dm644 fixterm.svg $(HOME)/.local/share/icons/hicolor/scalable/apps/fixterm.svg
	sed 's|@BIN@|$(HOME)/.local/bin/fixterm|' fixterm.desktop.in > $(HOME)/.local/share/applications/fixterm.desktop.tmp
	mv $(HOME)/.local/share/applications/fixterm.desktop.tmp $(HOME)/.local/share/applications/fixterm.desktop
	-update-desktop-database $(HOME)/.local/share/applications
	-gtk-update-icon-cache -q $(HOME)/.local/share/icons/hicolor
