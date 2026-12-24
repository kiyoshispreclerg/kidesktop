# extras - no programs, only data files for other people's tools.
#
# Each subdirectory is one extra, packaged on its own; today there is
# kim/ (kifiles service menus that call ffmpeg, ImageMagick and exiftool,
# in the spirit of the old KDE kim). Nothing is compiled and nothing here
# is a dependency of the desktop: the .deb is kidesktop-kim
# (Architecture: all), the tools are its Recommends, and each action's
# TryExec hides it when its tool is not installed. kidesktop-extras is a
# metapackage over this and, later, the other optional programs
# (kiremote and friends); it has no files. `make install` from the source
# root installs the extras too; the core/base package installs do not
# (see ../Makefile, install-kim).

PREFIX ?= /usr/local
DATADIR := $(PREFIX)/share

ACTIONS := $(wildcard kim/*.desktop)

all:
	@:

install:
	@for f in $(ACTIONS); do \
		install -Dm644 $$f $(DESTDIR)$(DATADIR)/kifiles/actions/$$(basename $$f) || exit 1; \
	done

uninstall:
	@for f in $(ACTIONS); do \
		rm -f $(DESTDIR)$(DATADIR)/kifiles/actions/$$(basename $$f); \
	done

clean:
	@:

.PHONY: all install uninstall clean
