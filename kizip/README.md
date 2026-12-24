# kizip

Archive manager for KiDesktop (GTK2), in the spirit of KDE's Ark.
Part of kidesktop-base, next to kifiles.

**0.0.1 is a skeleton**: the window, the command line and the build
plumbing, with no archive code yet.

## Command line

The names are already the ones the kifiles service menus will call,
so they do not change when the implementation lands:

    kizip [ARCHIVE]                      open an archive
    kizip --compress FILE...             compress files (asks name and options)
    kizip --extract-here ARCHIVE...      extract next to each archive
    kizip --extract-subfolder ARCHIVE... extract to a subfolder
    kizip --extract-to ARCHIVE...        extract to a chosen folder

## Roadmap

- **0.1.0** -- usable: open a zip and list its contents, extract,
  compress with a name/options dialog, progress in its own dialog,
  name conflicts and password-protected archives. The backend calls
  the external `zip`/`unzip` tools, so no new library dependency.
- **0.2.0** -- integration: kizip installs its kifiles service menus
  (compress/extract in the right-click menu) and reports progress
  through the desktop's job server (`shared/xis_jobview`), so it
  shows in the xispanel like a kifiles copy does.
