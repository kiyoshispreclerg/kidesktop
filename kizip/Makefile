# kizip - archive manager (GTK2).
CFLAGS ?= -Wall -Wextra -O2
PKGS := gtk+-2.0 gio-2.0
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS := $(shell pkg-config --libs $(PKGS))

PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
DATADIR := $(PREFIX)/share
# Independent of PREFIX like kiconf's: these are the standard freedesktop
# locations app launchers scan, whatever the binary's own prefix.
DESKTOPDIR ?= /usr/share/applications
ICONDIR ?= /usr/share/icons/hicolor/scalable/apps
LOCALEDIR := $(DATADIR)/locale
PKG_CFLAGS += -DLOCALEDIR='"$(LOCALEDIR)"' -DGLIB_DISABLE_DEPRECATION_WARNINGS
# gettext is in glibc; only musl/BSD need a separate -lintl.
LIBINTL := $(shell echo 'int main(void){return 0;}' | $(CC) -x c - -o /dev/null -lintl 2>/dev/null && echo -lintl)
PKG_LIBS += $(LIBINTL)

LINGUAS := $(shell test -f po/LINGUAS && grep -v '^\#' po/LINGUAS)
MOFILES := $(foreach lang,$(LINGUAS),po/$(lang).mo)

SRCS := kizip.c ../shared/xis_jobview.c
OBJS := $(SRCS:.c=.o)
HDRS := ../shared/xis_i18n.h ../shared/xis_jobview.h

all: kizip

kizip: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(PKG_LIBS)

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) $(PKG_CFLAGS) -c -o $@ $<

pot: po/kizip.pot

po/kizip.pot: $(SRCS)
	xgettext --from-code=UTF-8 --language=C --keyword=_ --keyword=N_ \
		--add-comments=TRANSLATORS: --sort-by-file --package-name=kizip \
		-o $@ $(SRCS)

update-po: pot
	for lang in $(LINGUAS); do \
		msgmerge --update --backup=off po/$$lang.po po/kizip.pot; \
	done

mo: $(MOFILES)

po/%.mo: po/%.po
	msgfmt --check -o $@ $<

install: kizip mo
	install -Dm755 kizip $(DESTDIR)$(BINDIR)/kizip
	sed 's|@BINDIR@|$(BINDIR)|' kizip.desktop.in > kizip.desktop
	install -Dm644 kizip.desktop $(DESTDIR)$(DESKTOPDIR)/kizip.desktop
	rm -f kizip.desktop
	install -Dm644 kizip.svg $(DESTDIR)$(ICONDIR)/kizip.svg
	install -Dm644 actions/kizip-extract.desktop $(DESTDIR)$(DATADIR)/kifiles/actions/kizip-extract.desktop
	install -Dm644 actions/kizip-compress.desktop $(DESTDIR)$(DATADIR)/kifiles/actions/kizip-compress.desktop
	if [ -z "$(DESTDIR)" ]; then update-desktop-database $(DESKTOPDIR) 2>/dev/null; gtk-update-icon-cache -f -t $(dir $(patsubst %/,%,$(dir $(patsubst %/,%,$(ICONDIR))))) 2>/dev/null; fi; true
	for lang in $(LINGUAS); do \
		install -Dm644 po/$$lang.mo $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/kizip.mo; \
	done

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/kizip $(DESTDIR)$(DESKTOPDIR)/kizip.desktop $(DESTDIR)$(ICONDIR)/kizip.svg
	rm -f $(DESTDIR)$(DATADIR)/kifiles/actions/kizip-extract.desktop $(DESTDIR)$(DATADIR)/kifiles/actions/kizip-compress.desktop
	for lang in $(LINGUAS); do \
		rm -f $(DESTDIR)$(LOCALEDIR)/$$lang/LC_MESSAGES/kizip.mo; \
	done

clean:
	rm -f kizip kizip.desktop $(OBJS) po/*.mo

.PHONY: all clean install uninstall pot update-po mo
