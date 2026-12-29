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
