CFLAGS ?= -Wall -Wextra -O2
# Never launches into containers: keep xis_spawn.c's namespace half out,
# same as xisback.
CFLAGS += -DXIS_SPAWN_NO_NAMESPACE
LIBS := $(shell pkg-config --cflags --libs x11 xrandr xfixes cairo cairo-xlib pangocairo imlib2) -ldl -lm

PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
DATADIR := $(PREFIX)/share
LOCALEDIR := $(DATADIR)/locale
CFLAGS += -DLOCALEDIR='"$(LOCALEDIR)"'
# gettext is in glibc; only musl/BSD need a separate -lintl.
LIBINTL := $(shell echo 'int main(void){return 0;}' | $(CC) -x c - -o /dev/null -lintl 2>/dev/null && echo -lintl)
LIBS += $(LIBINTL)

LINGUAS := $(shell test -f po/LINGUAS && grep -v '^\#' po/LINGUAS)
MOFILES := $(foreach lang,$(LINGUAS),po/$(lang).mo)
# libkitheme finds its presets/colors under here (same define kiconf
# passes); /usr/share/kitheme is always searched too.
CFLAGS += -DKITHEME_DATADIR='"$(DATADIR)/kitheme"'

# Shared sources are compiled directly in, same as every other program
# here, so xisdesk stays independently buildable and installable (no
# shared library to depend on at runtime). xis_icon.c is the themed
# resolution xispanel also uses; xis_outputs.c the stable per-output
# identity xisback uses; xis_launchfx.c the launch feedback. The
# xis_thumbs_conf.c is the shared thumbnail-type config kifiles and
# kiconf use (plain C, so reading it costs no toolkit). The
# kitheme core (config/colors/drawing, no sample) is compiled in the
# same way kiconf does it, for the selection colors.
SHARED_SRC := ../shared/xis_icon.c ../shared/xis_icon_cache.c \
              ../shared/xis_outputs.c ../shared/xis_spawn.c \
              ../shared/xis_thumbs_conf.c \
              ../shared/xis_safefile.c ../shared/xis_double_click.c ../shared/xis_launchfx.c \
              ../shared/xis_launchfx_conf.c \
              ../kitheme/core/kt_color.c ../kitheme/core/kt_config.c \
              ../kitheme/core/kt_draw.c

all: xisdesk

xisdesk: xisdesk.c $(SHARED_SRC) ../kitheme/core/kitheme.h ../shared/xis_i18n.h
	$(CC) $(CFLAGS) -o $@ xisdesk.c $(SHARED_SRC) $(LIBS)

pot: po/xisdesk.pot

po/xisdesk.pot: xisdesk.c
	xgettext --from-code=UTF-8 --language=C --keyword=_ --keyword=N_ \
		--add-comments=TRANSLATORS: --sort-by-file --package-name=xisdesk \
		-o $@ xisdesk.c

update-po: pot
	for lang in $(LINGUAS); do \
		msgmerge --update --backup=off po/$$lang.po po/xisdesk.pot; \
	done

mo: $(MOFILES)

po/%.mo: po/%.po
	msgfmt --check -o $@ $<

install: xisdesk mo
	install -Dm755 xisdesk $(DESTDIR)$(BINDIR)/xisdesk
	for lang in $(LINGUAS); do \
		install -Dm644 po/$$lang.mo $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/xisdesk.mo; \
	done

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/xisdesk
	for lang in $(LINGUAS); do \
		rm -f $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/xisdesk.mo; \
	done

clean:
	rm -f xisdesk po/*.mo

.PHONY: all clean install uninstall pot update-po mo
