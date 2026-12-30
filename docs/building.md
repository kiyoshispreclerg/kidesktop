**English** · **[Português (Brasil)](building.pt-BR.md)**

# Building KiDesktop

[← Back to the README](../README.md)

## Packages: core and base

KiDesktop ships as two groups, built and packaged separately:

- **core** -- the desktop itself (session and windows, shell, settings,
  history and clipboard, and the XiS-specific pieces). Package
  `kidesktop-core`.
- **base** -- the everyday applications. Package
  `kidesktop-base`, which depends on the core. Heavy libraries are only
  recommended: each app runs without them, with the matching features off.

`kidesktop-core` also stands in for the old single `kidesktop` package.
`apt install ./kidesktop-core_*.deb ./kidesktop-base_*.deb` installs both.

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
