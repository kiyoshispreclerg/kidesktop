# kiview

Image and document viewer for **kidesktop-base**: a GTK2 frontend with a footer of
buttons, and viewers as separate plugin processes that draw into a window kiview gives
them. See [PLAN.md](PLAN.md) for the design and [PROTOCOL.md](PROTOCOL.md) for the plugin
protocol.

Opens images: JPEG (decoded at 1/2, 1/4 or 1/8 when shown smaller, EXIF orientation), PNG,
GIF and WebP (animated too) with their own decoders; BMP, TIFF, ICO, TGA, ... through
gdk-pixbuf. Steps through the folder (the neighbours are decoded ahead), zooms (Ctrl+wheel,
+/-, F, 1), pans by dragging, rotates the view (Ctrl+, / Ctrl+.), goes full screen (F11)
and runs a slideshow (F5; Space pauses, Esc stops). Delete moves the shown file to the
trash (after asking) and shows the next one; Ctrl+E opens it in kipaint, and the
arrow beside the edit button opens it with another program for its type. Dropping
one file on the window opens it in its folder, dropping a folder opens it at its
first image, and dropping several files steps through just those images.

```
make            # kiview, kiview-image, kiview-test
make check      # unit tests of the view math and the wire format
make run FILE=photo.jpg
make run FILE=grid.kvtest    # the test plugin's grid (any file named *.kvtest)
```

`KIVIEW_TRACE=1` prints every message between kiview and its plugin.

Density (X-DENSITY): when the desktop asks for a denser picture of the window (a magnifier,
HiDPI), the plugin renders at that many pixels and the compositor samples them sharply
(`shared/xis_density_source.c`, taken from Kiplay's video window). `KIVIEW_DENSITY=2` forces a
density to try it without a compositor.

## Configuration

`~/.config/kiview.conf` (or `$XDG_CONFIG_HOME/kiview.conf`), flat `key=value`
like the rest of KiDesktop, read at startup. No file means the defaults
below; a partial file changes only the keys it sets. Unknown keys are ignored
and a bad value warns on stderr and keeps the default. Full screen and the
slideshow keep their black background regardless of `background`.

The wrench button in the footer opens kiview's own preferences dialog over
the same file: it re-reads the file when it opens (hand edits since startup
show up), and saving writes it back — known keys rewritten in place, missing
ones appended, comments and unknown keys kept — and applies right away,
slideshow interval included. Cancelling changes nothing.

```
# seconds per image in the slideshow (F5); fractions work
slideshow_interval=5
# colour around the image, #rrggbb or a colour name
background=#1e1e1e
# checkerboard under transparency
checkerboard=1
# footer labels
show_zoom=1
show_position=1
# wheel without Ctrl: auto (step when the image fits, pan when it
# does not), navigate (always previous/next) or scroll (always pan)
wheel=auto
```

Booleans accept `1/true/yes/on` and `0/false/no/off`.

## Translation

The interface follows the session locale through gettext, like the rest of
KiDesktop. `po/` holds the catalogs (pt_BR so far); `make pot` refreshes
`po/kiview.pot` from the source, `make update-po` merges it into the
catalogs, and `make install` puts the compiled `.mo` under
`$(PREFIX)/share/locale`.

## Accessibility

The footer buttons are icon-only, so each carries an accessible name
saying its action ("Previous image", "Move to trash", the open-with
arrow too), with the tooltip and its shortcut as the description.
The image area itself is focusable and named after the file shown,
described by its format and size, position and zoom; the footer
labels describe what their numbers are, and the preferences controls
are labelled. The slideshow button is a toggle, pressed while it
runs. By keyboard: Tab moves between the image and the footer, the
arrows move between footer buttons, and Space/Enter activates the
focused one; with focus on the image the same keys are the viewer's
shortcuts (arrows step and pan, Space steps or pauses).
