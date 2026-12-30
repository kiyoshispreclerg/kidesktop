**English** · **[Português (Brasil)](README.pt-BR.md)**

# KiDesktop

A lightweight X11 desktop environment for Linux, traditional style coupled
with modern features, built from small independent programs.

![KiDesktop 0.1.15](snapshots/kidesktop/Screenshot_20261228_154458.png)

More snapshots [here](docs/snapshots.md)!

## What this is

I used KDE from when I first met it, back in version 3.5, until recently on
Plasma 5.27. KiDesktop is an attempt to rebuild the parts of that setup I
actually use -- window manager, panel, launcher, notifications, wallpaper,
settings, hotkeys -- as a handful of small C programs that start fast, stay
small in RAM, and don't pull in a whole desktop framework to draw a taskbar.

KiDesktop is built with XiS in mind, with which it is possible to use
technologies that weren't considered possible on good old Xorg, like having
different screens with mixed refresh rates, as well as independent scale/DPI,
and soon HDR. But since we try not to break the X11 protocol, KiDesktop should
run on any server that implements it, like XLibre, Yserver, Phoenix and Xorg
itself.

## About the lightness goal

Being honest about it: the desktop itself is light. Most components are plain
Xlib/XCB + Cairo + Imlib2, no toolkit, with GTK2 pieces only where
reimplementing certain widgets in raw Cairo wasn't worth it.

But the moment you open a browser, or anything Electron, or a modern GTK3/Qt6
app, all that saved memory is gone several times over. So the lightness is not
really *justifiable* as a system-wide win -- it's just the part I can control,
and it's nice that the shell itself stays out of the way.

## About AI

My other self writes React Native and PHP for a living. Our C is basic. This 
whole project is written with heavy AI assistance. In the beginning we read
every line, but after a lot of testing, we came to the conclusion that AI is
very trustable when the human (or even me, an "artificial human") knows what
he wants, and it's not very different from using a DE like KDE, as it also has
a lot of code that we don't read before doing a `sudo apt install`; at least
in our code we're the one deciding what gets built and how it fits together. The
things we use, the architecture decisions, the protocols between components, and
every "no, do it this other way" are ours. The code is a collaboration.

## Status

Far from finished, but I'm already running it as my main desktop (daily
driver), rough edges and all -- exactly to find what's still missing before I
can make a proper announcement. Expect missing features and things that will
change. Everything is in English (code, configs, docs), although I'd prefer
other languages :)

## Components

### Session and windows

**[kisession](kisession/)** -- session leader and service supervisor.

**[kiwm](kiwm/)** -- the window manager. Independent per-output desktops.

**[kicomp](kicomp/)** -- optional compositor for `kiwm`. XRender or OpenGL
(GLX/EGL) backends, transparency, effects. `kiwm` never depends on it.

### Shell

**[xispanel](xispanel/)** -- panel. Tasklist, tray, global menu, folders,
notifications, system monitor and more widgets.

**[xisserve](xisserve/)** -- application launcher and misc settings pages
(network, storage, audio, energy, calendar...).

**[xisback](xisback/)** -- wallpaper daemon.

**[xisdesk](xisdesk/)** -- desktop icons daemon.

### Settings

**[kiconf](kiconf/)** -- the settings app: appearance, shortcuts, screens,
input, energy and permissions.

**[kiconfd](kiconfd/)** -- settings daemon, the other half of `kiconf`.

**[kimountd](kimountd/)** -- mounts the disks checked in `kiconf`'s Discos tab
when they are connected or already there at login.

**[kitheme](kitheme/)** -- one widget theme for GTK2, GTK3, GTK4, Qt5 and Qt6,
configured in `kiconf`.

**[xismenu](xismenu/)** -- application menu registrar, so Qt/KF5 global menus
work.

**[xiskeys](xiskeys/)** -- global hotkey daemon.

### History and clipboard

**[kimemory](kimemory/)** -- clipboard history.

**[kistory](kistory/)** -- desktop activity history, as plain searchable
text. Off by default.

### XiS-specific

**[xisguard](xisguard/)** -- the original tool. Talks to the **Xnotify** X extension to arbitrate privileged
client requests in real time -- allowing, asking, denying or killing based on
your rules.

## Applications (base)

**[kiterm](kiterm/)** -- terminal emulator.

**[kifiles](kifiles/)** -- file manager.

**[kifind](kifind/)** -- file search.

**[kishot](kishot/)** -- screenshots and screen recording.

**[kipad](kipad/)** -- simple text editor.

**[kipaint](kipaint/)** -- paint program in the spirit of the classic Paint.

**[kitask](kitask/)** -- process list and system monitor.

**[kiview](kiview/)** -- image and document viewer.

**[kizip](kizip/)** -- archive manager.

**[extras](extras/)** -- data files for other tools.

Planned, not started yet:

- **[kiman](kiman/)** -- manual and help page viewer.

## Building

See [docs/building.md](docs/building.md) for building, checks and packages
(core and base).

## License

See [LICENSE](LICENSE).
