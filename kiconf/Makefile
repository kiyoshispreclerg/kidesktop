PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
LOCALEDIR := $(PREFIX)/share/locale
DATADIR := $(PREFIX)/share
TABSDIR := $(DATADIR)/kiconf/tabs
TEMPLATESDIR := $(DATADIR)/kiconf/templates
# Independent of PREFIX like kisession's XSESSIONSDIR: these are the
# standard freedesktop locations app launchers scan, regardless of where
# the binary itself gets installed.
DESKTOPDIR ?= /usr/share/applications
ICONDIR ?= /usr/share/icons/hicolor/scalable/apps

CFLAGS ?= -Wall -Wextra -O2
CFLAGS += -DLOCALEDIR='"$(LOCALEDIR)"' -DDATADIR='"$(DATADIR)"'
# Where xispanel's installable widget modules live: the Paineis tab reads
# the <type>.widget files there (see widgetmods.h).
LIBDIR ?= $(PREFIX)/lib
CFLAGS += -DXISPANEL_WIDGETDIR='"$(LIBDIR)/xispanel/widgets"'
# The KiTheme tab compiles libkitheme in (its preview draws with it), and
# finds the presets where kitheme installs them.
# Where xisserve installs the per-country holiday lists ("Ver feriados").
CFLAGS += -DXIS_HOLIDAYS_DIR='"$(DATADIR)/xisserve/holidays"'
CFLAGS += -DKITHEME_DATADIR='"$(DATADIR)/kitheme"'
# KiDesktop's single version source of truth: ../VERSION (also read by
# scripts/build-deb.sh). Edit that file, not this Makefile.
KIDESKTOP_VERSION := $(shell cat ../VERSION 2>/dev/null | tr -d ' \t\r\n')
CFLAGS += -DKIDESKTOP_VERSION='"$(KIDESKTOP_VERSION)"'
# GTK2's own headers use GLib types GLib has since deprecated (GTimeVal,
# GTypeDebugFlags); those warnings say nothing about this code.
CFLAGS += -DGLIB_DISABLE_DEPRECATION_WARNINGS
# gettext is part of glibc, so -lintl there would just fail to link (no
# separate library to find) -- only add it where it's actually a separate
# lib (musl, *BSD): try linking a trivial program against it and see.
LIBINTL := $(shell echo 'int main(void){return 0;}' | $(CC) -x c - -o /dev/null -lintl 2>/dev/null && echo -lintl)
# x11/xrandr: shared/xis_outputs.c's XRR*/X* calls (make_output_combo()
# in common.c, the Wallpaper/Telas tabs' output picker) -- gtk+-2.0's own
# --libs pulls in gdk-x11-2.0 but not x11/xrandr themselves, and without
# an explicit -lX11 here (only reachable transitively through
# gdk-x11-2.0.so, not from any symbol on this command line directly) the
# linker refuses -lXrandr with "DSO missing from command line".
LIBS := $(shell pkg-config --cflags --libs gtk+-2.0 x11 xrandr gmodule-2.0 gio-2.0) -lm -lcrypt $(LIBINTL)

# shared/xis_outputs.c: stable EDID-based output identity, also used by
# xisback/xispanel/kiconfd -- compiled directly in, same as every other
# source file here, so kiconf stays independently buildable and
# installable on its own (no shared library to depend on at runtime).
SRCS := kiconf.c plugins.c widgetmods.c common.c sysinfo.c track.c tabs/appearance.c tabs/kitheme.c tabs/shortcuts.c tabs/input.c \
        tabs/permissions.c tabs/permissions_rules.c tabs/panels.c tabs/wallpaper.c \
        tabs/screens.c tabs/windows.c tabs/effects.c tabs/corners.c tabs/launchfx.c tabs/xisdesk.c tabs/system.c \
        tabs/programs.c tabs/associations.c tabs/menu.c tabs/fileactions.c tabs/thumbnails.c tabs/launcher.c tabs/autostart.c tabs/energy.c tabs/events.c \
        tabs/history.c tabs/accessibility.c tabs/sounds.c tabs/users.c tabs/services.c tabs/login.c tabs/lock.c tabs/disks.c \
        ../shared/xis_outputs.c ../shared/xis_direction.c ../shared/xis_sound.c ../shared/xis_holidays.c ../shared/xis_winstate.c ../shared/xis_safefile.c ../shared/xis_launchfx_conf.c ../shared/xis_rootexec.c \
        ../shared/xis_keyspec.c ../shared/xis_keycapture.c ../shared/xis_namespace.c ../shared/xis_namespace_conf.c ../shared/xis_tray_conf.c ../shared/xis_thumbs_conf.c ../shared/xis_thumb_types.c \
        ../kitheme/core/kt_color.c ../kitheme/core/kt_config.c ../kitheme/core/kt_draw.c ../kitheme/core/kt_sample.c

# po/LINGUAS: one language code per line ("pt_BR", "es", ...), '#' comments.
# Empty/missing until the first translation actually exists (see po/README.md).
LINGUAS := $(shell test -f po/LINGUAS && grep -v '^\#' po/LINGUAS)
MOFILES := $(foreach lang,$(LINGUAS),po/$(lang).mo)

all: kiconf xiskeycapture

kiconf: $(SRCS) ../VERSION
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LIBS)

# The "Pressione as teclas..." helper (see its top comment): a program of
# its own so a hang can't keep the keyboard grabbed, built here because it
# shares kiconf's translations. Any program setting a hotkey can run it.
CAPTURE_SRCS := xiskeycapture.c ../shared/xis_keyspec.c

xiskeycapture: $(CAPTURE_SRCS) ../shared/xis_keyspec.h
	$(CC) $(CFLAGS) -o $@ $(CAPTURE_SRCS) $(shell pkg-config --cflags --libs gtk+-2.0 x11) $(LIBINTL)

# ---- translations (see po/README.md for the day-to-day workflow) ----------

# Regenerates the message template from every translatable string in SRCS.
# Not part of `all`/`install`: it's a maintainer step, run by hand (or by
# `make update-po`) whenever strings change, then committed like any other
# source file -- translators work from po/kiconf.pot, not from SRCS.
pot: po/kiconf.pot

po/kiconf.pot: $(SRCS) $(CAPTURE_SRCS)
	xgettext --from-code=UTF-8 --language=C --keyword=_ --keyword=N_ \
		--keyword=WF_BOOL:2 --keyword=WF_BOOL01:2 --keyword=WF_INT:2 --keyword=WF_STR:2 \
		--keyword=WF_ENUM:2 --keyword=WF_COLOR_OPT:2 --keyword=FLD_BOOL:2 --keyword=FLD_INT:2 \
		--keyword=FLD_DBL:2 --keyword=FLD_STR:2 --keyword=FLD_ENUM:2 --keyword=FLD_COLOR:2 \
		--add-comments=TRANSLATORS: --sort-by-file \
		--package-name=kiconf \
		-o $@ $(SRCS) xiskeycapture.c

# Re-syncs every po/*.po against a freshly regenerated .pot: new strings
# appear untranslated, removed ones are marked obsolete, everything else
# keeps its translation. Run this after `pot` picks up source changes.
update-po: pot
	for lang in $(LINGUAS); do \
		msgmerge --update --backup=off po/$$lang.po po/kiconf.pot; \
	done

mo: $(MOFILES)

po/%.mo: po/%.po
	msgfmt --check -o $@ $<

# Refresh the desktop/icon caches on a live install only: under DESTDIR
# (packaging) they'd ship caches that clash with every other package's,
# and dpkg's own triggers rebuild them on the target instead.
UPDATE_CACHES = if [ -z "$(DESTDIR)" ]; then \
		update-desktop-database $(DESKTOPDIR) 2>/dev/null; \
		gtk-update-icon-cache -f -t $(PREFIX)/share/icons/hicolor 2>/dev/null; \
	fi; true

install: kiconf xiskeycapture mo
	install -Dm755 kiconf $(DESTDIR)$(BINDIR)/kiconf
	install -Dm755 xiskeycapture $(DESTDIR)$(BINDIR)/xiskeycapture
	for lang in $(LINGUAS); do \
		install -Dm644 po/$$lang.mo $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/kiconf.mo; \
	done
	sed 's|@BINDIR@|$(BINDIR)|' kiconf.desktop.in > kiconf.desktop
	install -Dm644 kiconf.desktop $(DESTDIR)$(DESKTOPDIR)/kiconf.desktop
	rm -f kiconf.desktop
	install -Dm644 kiconf.svg $(DESTDIR)$(ICONDIR)/kiconf.svg
	install -d $(DESTDIR)$(TABSDIR)
	install -Dm644 templates/*.conf -t $(DESTDIR)$(TEMPLATESDIR)
	$(UPDATE_CACHES)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/kiconf $(DESTDIR)$(BINDIR)/xiskeycapture
	for lang in $(LINGUAS); do \
		rm -f $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/kiconf.mo; \
	done
	rm -f $(DESTDIR)$(DESKTOPDIR)/kiconf.desktop
	rm -f $(DESTDIR)$(ICONDIR)/kiconf.svg
	rm -f $(DESTDIR)$(TEMPLATESDIR)/Kiyoshi.conf $(DESTDIR)$(TEMPLATESDIR)/Discreto.conf
	$(UPDATE_CACHES)

clean:
	rm -f kiconf xiskeycapture po/*.mo kiconf.desktop

.PHONY: all clean install uninstall pot update-po mo
