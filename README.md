**English** · **[Português (Brasil)](README.pt-BR.md)**

# KiDesktop

A lightweight X11 desktop environment for Linux, traditional style coupled
with modern features, built from small independent programs.

![KiDesktop 0.1.15](snapshots/kidesktop/Screenshot_20261228_154458.png)

More snapshots [here](snapshots/)!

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

Far from finished, but somewhat usable -- I'm running parts of this repo on my
desktop while writing this. Expect rough edges, missing features, and things that
will change. Everything is in English (code, configs, docs), although I'd prefer
other languages :)

## Components

KiDesktop ships as two groups, built and packaged separately:

- **core** -- the desktop itself (everything under *Session and windows*,
  *Shell*, *Settings*, *History and clipboard* and *XiS-specific* below).
  Package `kidesktop-core`.
- **base** -- the everyday applications (*Applications* below). Package
  `kidesktop-base`, which depends on the core. Heavy libraries are only
  recommended: each app runs without them, with the matching features off.

`kidesktop-core` also stands in for the old single `kidesktop` package.
`apt install ./kidesktop-core_*.deb ./kidesktop-base_*.deb` installs both.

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

For the full suite (core + base), from the repo root:

```sh
./configure   # checks shared dependencies (cairo, pango, imlib2, dbus-1, gtk2)
make install
```

`./configure` also picks what a plain `make` builds, and remembers it in
`config.mk`:

```sh
./configure --core-only   # the desktop only: no kiterm, kifiles, ...
./configure --with-base   # core + base (the default)
```

Either group can also be built or installed on its own, whatever `./configure`
chose: `make core`, `make base`, `make install-core`, `make install-base`,
`make install-kim` (the extras' file actions; a plain `make install`
includes them with the base).
Base applications that don't have code yet are skipped.

Each component also builds on its own, skipping `./configure`:

```sh
cd kiwm && make
```

Every build dependency is listed once, in `debian/control`'s
`Build-Depends`; on Debian/Ubuntu `sudo ./scripts/install-build-deps.sh`
installs them.

### Checks and packages

```sh
make lint   # every component with -Werror, cppcheck, .po/.desktop/script checks
make deb    # dist/ kidesktop-core and kidesktop-base .debs for this distro
```

GitHub Actions runs `make lint` on Ubuntu 22.04, 24.04, 26.04, Debian 12 and Debian 13
for every push and pull request (`.github/workflows/ci.yml`).
*Release packages* (`.github/workflows/release.yml`) builds the source
`.zip` and the `.deb` for those four distros: automatically for a stable
tag or release (`v1.0.0` and up, no `-suffix`), attached to that release;
for a pre-release (`v0.x.y`, `v1.2.0-rc1`) only on demand -- "Run
workflow" with the tag, attached to a release marked pre-release; "Run
workflow" without a tag keeps the files as workflow artifacts. The Debian 12 package also installs on
Devuan 5, and the Debian 13 one on Devuan 6 (excalibur).

## License

See [LICENSE](LICENSE).
