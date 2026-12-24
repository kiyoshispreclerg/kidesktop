# extras

Things that are not KiDesktop programs: no code of ours runs, only data
files that point at other people's tools. Each extra is its own package,
so the desktop itself stays light: installing an extra recommends its
tools, not installing it changes nothing, and each action hides itself
(`TryExec`) when its tool is missing anyway.

**kidesktop-extras** is the metapackage over all of this — today it pulls
in kidesktop-kim, and as optional programs grow (kiremote and friends) it
will pull those too, so one install gets the whole optional set. It has
no files of its own.

## kim/

[kifiles service menus](../kifiles/SERVICEMENUS.md), installed into
`share/kifiles/actions/` by the **kidesktop-kim** package
(`Architecture: all`), in the spirit of the old KDE kim:

| File | Menu | Tool (Recommends) |
|---|---|---|
| `ki-convert-image.desktop` | Convert to → PNG/JPEG/WebP/GIF | ImageMagick (`convert`) |
| `ki-convert-audio.desktop` | Convert to → MP3/Ogg Vorbis/FLAC/WAV | `ffmpeg` |
| `ki-remove-metadata.desktop` | Remove metadata... | `exiftool` |

The rules these follow, and new ones should too:

- **No helper program.** The `Exec` line is a small `sh` loop over `%F`.
  If an action outgrows that, it wants to be a real program in the base
  (like kizip), not a script hiding in a .desktop file.
- **Never overwrite.** A conversion lands next to the original, numbered
  (`photo (1).png`) when the name is taken.
- **Say something on failure.** A service menu has no terminal, so errors
  (and the metadata confirmation, which is irreversible) go through
  `xisserve --question`.
- **Converted images carry no metadata**: orientation is baked in, then
  everything is stripped, GPS included. Audio keeps its tags.
- **Removing metadata keeps orientation and the ICC profile** — losing
  them rotates or recolors the photo, which is damage, not privacy.
- **No video conversion**: it takes minutes and a service menu has no
  progress to show. That waits for something that can report progress.

To turn one off without uninstalling, see `ki-fileactions.conf` in
[kifiles/SERVICEMENUS.md](../kifiles/SERVICEMENUS.md).
