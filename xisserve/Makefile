CFLAGS ?= -Wall -Wextra -O2
# xtst: --keyboard's on-screen keyboard synthesizes keystrokes via XTest
# (keyboard.c) -- libxtst-dev ships on every X11 desktop that would ever
# run this, same tier of dependency as x11 itself. xrandr: same file,
# finding which output the active window is actually on so the keyboard
# docks there instead of always defaulting to output (0,0).
PKGS := gtk+-2.0 x11 xtst xrandr cairo
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS := $(shell pkg-config --libs $(PKGS)) -ldl -lm

PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
LOCALEDIR := $(PREFIX)/share/locale
PKG_CFLAGS += -DLOCALEDIR='"$(LOCALEDIR)"'
# --keyboard layouts are *.layout data files (see layouts/), not code.
DATADIR := $(PREFIX)/share/xisserve
KBDIR := $(DATADIR)/keyboard
HOLIDAYSDIR := $(DATADIR)/holidays
PKG_CFLAGS += -DXIS_HOLIDAYS_DIR='"$(HOLIDAYSDIR)"'
PKG_CFLAGS += -DXISSERVE_KBDIR_DEFAULT='"$(KBDIR)"' -DXISSERVE_EMOJI_DEFAULT='"$(DATADIR)/emoji-test.txt"'
# Installable page modules (<flag>.so, see xisserve_page.h): looked up
# here after ~/.local/lib/xisserve/pages. pages-api.sym exports to them
# only the functions xisserve_page.h declares.
LIBDIR ?= $(PREFIX)/lib
PAGEDIR := $(LIBDIR)/xisserve/pages
INCLUDEDIR := $(PREFIX)/include
PKG_CFLAGS += -DXISSERVE_PAGEDIR='"$(PAGEDIR)"'
# GTK2's own headers use GLib types GLib has since deprecated (GTimeVal,
# GTypeDebugFlags); those warnings say nothing about this code.
PKG_CFLAGS += -DGLIB_DISABLE_DEPRECATION_WARNINGS
# gettext is part of glibc, so -lintl there would just fail to link (no
# separate library to find) -- only add it where it's actually a separate
# lib (musl, *BSD): try linking a trivial program against it and see.
LIBINTL := $(shell echo 'int main(void){return 0;}' | $(CC) -x c - -o /dev/null -lintl 2>/dev/null && echo -lintl)
PKG_LIBS += $(LIBINTL)

# po/LINGUAS: one language code per line ("pt_BR", "es", ...), '#' comments.
LINGUAS := $(shell test -f po/LINGUAS && grep -v '^\#' po/LINGUAS)
MOFILES := $(foreach lang,$(LINGUAS),po/$(lang).mo)

# dbus-1 (plugins/globalmenu.c's active-window application-menu search,
# via plugins/dbusmenu.c's com.canonical.dbusmenu client) is the one
# *build-time* optional dependency: if `pkg-config dbus-1` isn't found
# (no libdbus-1-dev installed), plugins/dbusmenu_stub.c is linked
# instead -- a harmless "no menu, ever" no-op with the exact same
# function signatures, so globalmenu.c never needs to know or care which
# one got built. This is on top of (not instead of) dbusmenu.c's own
# runtime dlopen() of libdbus-1.so.3: even on a system that does have the
# dev headers, it never links libdbus-1 directly, so a system with
# headers but no libdbus-1.so.3 installed still runs fine too. Same
# trick, same reasoning as xispanel/Makefile's own HAVE_DBUS block --
# see plugins/dbusmenu.c/dbusmenu_stub.c and xispanel/dbusmenu.c.
HAVE_DBUS := $(shell pkg-config --exists dbus-1 && echo yes)
ifeq ($(HAVE_DBUS),yes)
DBUS_SRC := plugins/dbusmenu.c
DBUS_CPPFLAGS := $(shell pkg-config --cflags dbus-1)
else
DBUS_SRC := plugins/dbusmenu_stub.c
DBUS_CPPFLAGS :=
$(info xisserve: dbus-1 not found via pkg-config -- building without the globalmenu search plugin's application-menu support)
endif

# pages/pulse.c (the --audio page's backend) has no build-time dependency
# of its own: it shells out to `pactl` rather than linking libpulse or
# libpipewire, so there is nothing to detect here and nothing to ifdef.
# `pactl` ships with pulseaudio-utils and is also provided by
# pipewire-pulse, so one code path covers both; if it's missing at
# runtime -- or present with no sound server answering -- the page shows
# an explanatory placeholder instead of failing. Same "shell out, don't
# reimplement" call xispanel/pulse.c already made, for the same reason.
SRCS := xisserve.c icons.c appmenu.c question.c applications.c keyboard.c session.c ring.c plugins/terminal.c plugins/globalmenu.c plugins/recent.c plugins/kistory.c plugins/process.c plugins/calculator.c plugins/openwith.c $(DBUS_SRC) \
        pages/calendar.c pages/audio.c pages/pulse.c pages/mpris.c pages/qrcode.c pages/energy.c pages/power.c pages/notifications.c \
        pages/network.c pages/storage.c pages/xisguard.c pages/clipboard.c pages/clock.c ../shared/xis_clock.c ../shared/xis_safefile.c ../shared/xis_spawn.c ../shared/xis_namespace.c ../shared/xis_namespace_conf.c ../shared/xis_desktop_actions.c ../shared/xis_pactl_subscribe.c ../shared/xis_icon_cache.c ../shared/xis_direction.c ../shared/xis_holidays.c ../shared/xis_launchfx.c ../shared/xis_launchfx_conf.c ../shared/xis_launchfx_gtk.c
OBJS := $(SRCS:.c=.o)
HDRS := xisserve.h xisserve_page.h plugins/dbusmenu.h pages/pulse.h pages/mpris.h pages/qrcode.h pages/power.h pages/clock.h ../shared/xis_clock.h ../shared/xis_holidays.h

all: xisserve

xisserve: $(OBJS) pages-api.sym
	$(CC) $(CFLAGS) -Wl,--dynamic-list=pages-api.sym -o $@ $(OBJS) $(PKG_LIBS)

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) $(PKG_CFLAGS) $(DBUS_CPPFLAGS) -c -o $@ $<

# ---- translations (see po/README.md for the day-to-day workflow) ----------

pot: po/xisserve.pot

po/xisserve.pot: $(SRCS)
	xgettext --from-code=UTF-8 --language=C --keyword=_ --keyword=N_ \
		--add-comments=TRANSLATORS: --sort-by-file \
		--package-name=xisserve \
		-o $@ $(SRCS)

update-po: pot
	for lang in $(LINGUAS); do \
		msgmerge --update --backup=off po/$$lang.po po/xisserve.pot; \
	done

mo: $(MOFILES)

po/%.mo: po/%.po
	msgfmt --check -o $@ $<

install: xisserve mo
	install -Dm755 xisserve $(DESTDIR)$(BINDIR)/xisserve
	install -Dm644 xisserve_page.h $(DESTDIR)$(INCLUDEDIR)/xisserve/xisserve_page.h
	install -d $(DESTDIR)$(PAGEDIR)
	install -Dm644 -t $(DESTDIR)$(KBDIR) layouts/*.layout
	install -Dm644 -t $(DESTDIR)$(HOLIDAYSDIR) data/holidays/*.conf
	install -Dm644 data/emoji-test.txt $(DESTDIR)$(DATADIR)/emoji-test.txt
	for lang in $(LINGUAS); do \
		install -Dm644 po/$$lang.mo $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/xisserve.mo; \
	done

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/xisserve $(DESTDIR)$(INCLUDEDIR)/xisserve/xisserve_page.h
	rm -rf $(DESTDIR)$(KBDIR) $(DESTDIR)$(HOLIDAYSDIR) $(DESTDIR)$(DATADIR)/emoji-test.txt
	for lang in $(LINGUAS); do \
		rm -f $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/xisserve.mo; \
	done

clean:
	rm -f xisserve $(OBJS) po/*.mo

.PHONY: all clean install uninstall pot update-po mo
