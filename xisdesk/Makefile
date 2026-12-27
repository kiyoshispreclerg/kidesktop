CFLAGS ?= -Wall -Wextra -O2
# Never launches into containers: keep xis_spawn.c's namespace half out,
# same as xisback.
CFLAGS += -DXIS_SPAWN_NO_NAMESPACE
LIBS := $(shell pkg-config --cflags --libs x11 xrandr xfixes cairo cairo-xlib pangocairo imlib2) -ldl -lm

PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
DATADIR := $(PREFIX)/share
# libkitheme finds its presets/colors under here (same define kiconf
# passes); /usr/share/kitheme is always searched too.
CFLAGS += -DKITHEME_DATADIR='"$(DATADIR)/kitheme"'

# Shared sources are compiled directly in, same as every other program
# here, so xisdesk stays independently buildable and installable (no
# shared library to depend on at runtime). xis_icon.c is the themed
# resolution xispanel also uses; xis_outputs.c the stable per-output
# identity xisback uses; xis_launchfx.c the launch feedback. The
# kitheme core (config/colors/drawing, no sample) is compiled in the
# same way kiconf does it, for the selection colors.
SHARED_SRC := ../shared/xis_icon.c ../shared/xis_icon_cache.c \
              ../shared/xis_outputs.c ../shared/xis_spawn.c \
              ../shared/xis_safefile.c ../shared/xis_double_click.c ../shared/xis_launchfx.c \
              ../shared/xis_launchfx_conf.c \
              ../kitheme/core/kt_color.c ../kitheme/core/kt_config.c \
              ../kitheme/core/kt_draw.c

all: xisdesk

xisdesk: xisdesk.c $(SHARED_SRC) ../kitheme/core/kitheme.h
	$(CC) $(CFLAGS) -o $@ xisdesk.c $(SHARED_SRC) $(LIBS)

install: xisdesk
	install -Dm755 xisdesk $(DESTDIR)$(BINDIR)/xisdesk

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/xisdesk

clean:
	rm -f xisdesk

.PHONY: all clean install uninstall
