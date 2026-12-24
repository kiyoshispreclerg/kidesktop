# kizip

Archive manager for KiDesktop (GTK2), in the spirit of KDE's Ark.
Part of kidesktop-base, next to kifiles.

Usable for zip archives, over the external `zip`/`unzip` tools: open
and list, extract (asking the destination, what to do about existing
files, and the password when there is one), compress with a name
dialog. Progress goes through the desktop's job server, so it shows
in the xispanel like a kifiles copy, with a dialog as fallback.
kizip installs its kifiles service menus (Compress / Extract in the
right-click menu) into `share/kifiles/actions/`.

## Command line

The names are already the ones the kifiles service menus will call,
so they do not change when the implementation lands:

    kizip [ARCHIVE]                      open an archive
    kizip --compress FILE...             compress files (asks name and options)
    kizip --extract-here ARCHIVE...      extract next to each archive
    kizip --extract-subfolder ARCHIVE... extract to a subfolder
    kizip --extract-to ARCHIVE...        extract to a chosen folder

## Roadmap

- More formats (tar, 7z) and compress options (format, level,
  password, volumes).
