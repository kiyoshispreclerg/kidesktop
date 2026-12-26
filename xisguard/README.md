# XisGuard

**XisGuard** is a lightweight external permission guardian for XiS.

It communicates with the **Xnotify** extension (present in [XiS](https://github.com/kiyoshispreclerg/xserver)) to control privileged actions that X11 clients attempt to perform in real time, such as:

- Clipboard access (SELECTION)
- Screen recording or capture (RECORD, COMPOSITE, SCREEN)
- Input capture or injection (INPUT, INPUT_GRAB, INPUT_INJECT)
- Other sensitive actions (ATTACH, HOTKEY, etc.)

When a program tries to perform a protected action, Xnotify notifies XisGuard, which can allow it automatically (via rules), ask the user (via a dialog), deny it, or kill the process.

### Status and Purpose
- This is a **personal hobby project**, not officially integrated into XLibre development (yet?).
- It serves as a **practical demonstration** of how Xnotify can be used for real-time permission communication between the X server and an external manager, such as this daemon, or a compositor, or a system tool.
- It started as an attempt to control the Xnamespace extension externally, but that first idea went to the end of my priorities after some coding with AI, hehe~
- And yes, I use AI in many parts of the code, but always reading and testing them before compiling 😊

### What is Xnotify?
Xnotify is a small X extension present in [XiS, a XLibre fork](https://github.com/kiyoshispreclerg/xserver).
It intercepts privileged client requests and notifies an external guardian via Unix domain socket, allowing real-time permission decisions.
It works with static rules or dynamically with the external guardian (XisGuard).
[More about Xnotify here](https://github.com/kiyoshispreclerg/xserver/blob/master/doc/Xnotify.md).

### Dependencies
- Linux (recommended) — uses Unix domain sockets
- `xisserve` or `zenity` (for graphical permission dialogs). At startup XisGuard picks whichever it finds first in `$PATH`, preferring `xisserve`; if neither is present it just logs and denies unauthorized processes for the session.
- GCC or Clang with pthread support
- libX11 (for Xnotify extension detection at startup)
- [XiS with Xnotify enabled](https://github.com/kiyoshispreclerg/xserver)

### How to Compile and Install

`make`

`sudo make install`

Or manually:

`gcc -O2 -Wall -Wextra -pthread -D_FORTIFY_SOURCE=2 -fstack-protector-strong -o xisguard xisguard.c -lX11`

### How to Use

`xisguard`

Useful options:

`xisguard --no-pause`                    # notify only, do not pause processes

`xisguard --quiet`                       # no dialog prompts (xisserve/zenity), logs only

`xisguard --always-kill`                 # automatically kill unauthorized processes

`xisguard --secure-mode`                 # disable perms.conf; permanent rules go into the X server's own config via polkit

`xisguard --conf=$HOME/.config/xisguard` # custom configuration directory

#### Global action overrides

The `--allow ACTION` and `--deny ACTION` flags make XisGuard respond immediately to any program requesting that action,
without consulting `perms.conf` or asking the user. They can be repeated to cover multiple actions.
These overrides take **priority over `perms.conf`** rules; if the same action appears in both, `--deny` wins over `--allow`.

```
xisguard --allow SCREEN --deny RECORD
```
Any program requesting SCREEN is always allowed; any program requesting RECORD is always denied.

```
xisguard --deny ALL
```
Deny every action globally — useful as a strict default when combined with targeted `--allow` flags.

```
xisguard --allow INPUT --allow SELECTION --deny RECORD --deny SCREEN
```
Multiple flags are accumulated. Order does not matter.

Valid ACTION names: `ATTACH` `SELECTION` `COMPOSITE` `SCREEN` `RECORD` `CURSOR` `INPUT_GRAB` `INPUT_INJECT`
`HOTKEY` `INPUT` `MANAGE` `GRAB_OVERRIDE` `WARP` `FOCUS` `RANDR` `OVERLAY` `ALL`

These flags are **not** persisted in `xnotify.conf` and must be passed explicitly on each launch.

### Permission Configuration

XLibre with Xnotify already loads fixed permissions from xnotify.conf*, but the user can allow (or deny) more programs
by creating the file ~/.config/xisguard/perms.conf with more rules, or just by allowing them when xisguard asks for permission.

Examples:

`ALLOW INPUT /usr/bin/firefox`

`ALLOW SELECTION /usr/share/codium/codium`

`ALLOW SCREEN /usr/lib/chromium/chromium`

`ALLOW COMPOSITE /usr/share/librewolf/librewolf`

`ALLOW ALL /home/kiyoshi/Downloads/syncthing`

`DENY RECORD *`

### Persistent Runtime Configuration

XisGuard saves the runtime flags (`--no-pause`, `--quiet`, `--always-kill`, `--log-level`) to
`~/.config/xisguard/xnotify.conf` on every startup. If the program is launched with no flags the
values from the last run are restored automatically. CLI flags always take precedence over the saved
values and overwrite them for the next run.

The file monitor thread watches `xnotify.conf` for external changes and reloads it live.

### Control Socket

XisGuard also listens on `xisguard-ctl.<display>.sock` (under
`$XDG_RUNTIME_DIR`), a separate request/response channel used by
`kiconf`'s Permissões tab (and `xisconf`'s). Restricted to the owning
user (mode 0600), since some commands can grant permissions that would
otherwise require a dialog confirmation. One JSON line in, one JSON line
back per connection:

`PING`, `GET_STATUS`, `SET_STATUS` (toggles the same runtime flags as the
CLI options above), `LIST_RULES` (also reports `duplicates`: exact duplicate
rule lines still in `perms.conf`, skipped on load), `ADD_RULE`, `REMOVE_RULE`,
`REMOVE_DUPLICATES` (rewrites `perms.conf` without those duplicate lines,
keeping the first occurrence of each rule and every other line verbatim;
answers how many lines it removed), `RELOAD`,
`GET_SYSTEM_RULES_PATH` (the server's `xnotify.conf.d` directory and its
`xnotify.conf` file), `LIST_IGNORED`, `ADD_IGNORED`, `REMOVE_IGNORED`
(the programs of `ignore.conf`, by `pattern`), `LIST_ACTIVE` (programs that
reported using something lately, newest first, with `ignored` and `denied`
flags, only for the actions in `notify_actions`; memory only) and `REVOKE_ACCESS` (`pattern` = program path,
`action`: drops its rules for that action and puts a DENY first).

`SET_PERMISSIVE` (`{"cmd":"SET_PERMISSIVE","enabled":1}`) turns on the
runtime-only permissive mode: the guard sends `ALLOW_ACTION` for every action
(the server checks that global mask before any rule), so nothing is asked or
denied but REPORTs keep flowing. Turning it off sends a server `RELOAD`, which
restores the static rules; clients that already cached a grant keep it until
they reconnect. It is re-applied after every rule sync and dropped when the
guard exits. At start it is on only when `xnotify.conf` has
`permissive_on_start=1`, which is the default of a new install (no
`xnotify.conf` yet; existing files without the key stay off). `SET_PERMISSIVE`
with `"persist":1` also saves that key. `GET_STATUS` reports `permissive`,
`permissive_on_start`
and subscribers get `{"ev":"PERMISSIVE","enabled":bool}` on every change.

`SUBSCRIBE` is the exception: `{"cmd":"SUBSCRIBE","actions":"SCREEN,RECORD"}`
(`actions` optional, all by default) keeps the connection open, and every
REPORT/REQUEST from the X server is then written to it as one line:
`{"ev":"REPORT","action":"RECORD","pid":N,"exe":"...","ts":N}`, with
`"ignored":true` added when the program is ignored and `"muted":true` when
its action is not in `notify_actions` (subscribers decide what to do with
those). Only
some programs may subscribe: KiDesktop's own (`kistoryd`, `kimemoryd`,
`xispanel`) always, plus any executable name listed in `subscribers=` in
`xnotify.conf` (empty by default, for third-party trays).

The subscribe reply carries the current protection state
(`{"ok":true,"subscribed":true,"enabled":true}`), and every change of it
(Xnotify disabled at runtime / re-enabled) is pushed to all subscribers,
regardless of the `actions` filter, as `{"ev":"STATE","enabled":false,"ts":N}`.
`GET_STATUS` also reports it as `xnotify_enabled`. `DISABLE` / `ENABLE` turn
the enforcement off/on; a disable only lasts while the guard is alive.

### Ignore Reports

The user can add a list of programs to the file ignore.conf (in the same path of perms.conf), and
reports coming from these programs will not be shown. It can be a good idea to add programs always required for the session, such as
window, clipboard, keyboard layout and session managers.


### Ignored programs and notified actions

Besides `ignore.conf`, KiDesktop's own programs (`kiwm`, `kicomp`, `kiconf`,
`kiconfd`, `xispanel`, `xisserve`, `xisback`, `xiskeys`, `xismenu`,
`xis-sound`, `kilock`, `kisession`, `kistoryd`, `kimemoryd`) are always
ignored; `LIST_IGNORED` returns them as `builtin`. `xisguard` itself is not
among them.

`notify_actions=` in `xnotify.conf` (`GET_STATUS` / `SET_STATUS`
`notify_actions`, comma separated, `NONE` for none) selects the actions
worth telling the user about: the panel's toasts and the xisserve page
only cover those. Default: `SCREEN,COMPOSITE` (screen and window capture).
