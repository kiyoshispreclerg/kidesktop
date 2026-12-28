# KiDesktop central themes (kiwm/xispanel/xisdesk, picked in kiconf's
# Aparencia tab): themes/<name>/colors plus optional bitmaps. Installed
# where scan_kidesktop_themes()/resolve_theme_dir() look for them.
PREFIX ?= /usr/local
THEMEDIR := $(PREFIX)/share/kidesktop/themes

all:
	@true

install: all
	@for d in */; do \
		for f in $$d*; do \
			[ -f "$$f" ] || continue; \
			install -Dm644 "$$f" "$(DESTDIR)$(THEMEDIR)/$$f"; \
		done; \
	done

uninstall:
	rm -rf $(DESTDIR)$(THEMEDIR)

clean:
	@true
