/*
 * pulse.c - volume control backend for the `volume` widget, shelled out
 * to the `pactl` command-line tool instead of linking libpulse (or
 * libpipewire) directly. Same "shell out, don't reimplement" philosophy
 * xisback/xisconf already use for their own actions, and it sidesteps a
 * much heavier dependency than dlopen'ing libdbus-1 the way mpris.c/
 * sni.c do -- PulseAudio's/PipeWire-pulse's own client library isn't
 * designed around simple one-shot synchronous calls the way D-Bus is
 * (it's a persistent async connection + callback mainloop), so wrapping
 * it properly would mean pulling a chunk of that mainloop into xispanel's
 * own select() loop for comparatively little benefit over just running
 * `pactl` (bundled with pulseaudio-utils, and provided by pipewire-pulse
 * too, so it's present on both actual PulseAudio and PipeWire-with-
 * pulse-compat systems).
 *
 * Nothing here waits on pactl. Every query reads asyncmd.c's snapshot
 * of the last completed run and schedules the next one in the
 * background; setters are fire-and-forget detached commands. This
 * matters most at login, when the sound server may not be up yet:
 * a synchronous pactl then blocks connecting (or autospawning the
 * server) for seconds, and the volume widget's first tick plus
 * audio_events.c's baseline seeding used to stack several of those
 * inside the panel's single select() loop, delaying the whole panel.
 * Now the panel paints immediately with "no sink yet" and the real
 * state lands whenever the background runs finish.
 *
 * `pactl` presence is itself one of those background queries
 * (`pactl --version`, which doesn't connect to the server): until it
 * first completes, pulse_available() reports 0 and callers simply
 * retry on their next tick/loop pass. No build-time dependency at
 * all (no headers, nothing to link) -- this file compiles
 * unconditionally.
 *
 * Every `pactl` invocation forces `LC_ALL=C` so its output is
 * locale-independent to parse (a pt_BR locale prints "Mute: não"
 * instead of "Mute: no", for example) -- verified against a real pt_BR
 * session.
 */
#include "xispanel.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VERSION_CMD "pactl --version 2>/dev/null"
/* State snapshots refresh on audio_events.c invalidation (pactl
 * subscribe) plus this slow safety cadence -- at 1000ms the volume
 * widget forked four pactl processes a second forever (sink/source
 * volume+mute) to learn nothing changed. The widget's own tick is
 * the same 5s fallback; real changes arrive by event and re-poll
 * the widgets immediately (see xispanel.c's audiofd handling). */
#define STATE_REFRESH_MS 5000
#define NAME_REFRESH_MS (3600u * 1000u)

int pulse_available(void)
{
    const char *text;
    uint64_t gen = asyncmd_get(VERSION_CMD, 60000, &text);
    return gen != 0 && text[0] != 0;
}

/* 1 only once the version query has completed empty -- pactl really
 * isn't installed, so don't keep spawning doomed queries every tick.
 * While it's still in flight, queries go ahead (they're background
 * anyway) so the first real snapshot isn't delayed behind it. */
static int pulse_known_missing(void)
{
    const char *text;
    uint64_t gen = asyncmd_get(VERSION_CMD, 60000, &text);
    return gen != 0 && text[0] == 0;
}

/* Parses the first "NN%" out of a `pactl get-{sink,source}-volume`
 * reply's first line (e.g. "Volume: front-left: 19661 /  30% / ..."),
 * ignoring everything else -- multi-channel volumes can differ slightly
 * per channel, but a single representative percentage is all a panel
 * icon needs. -1 when the snapshot has no volume line (server not up
 * yet, no such device, first run still in flight). */
static int parse_volume_pct(const char *text)
{
    const char *pct = strchr(text, '%');
    if (!pct) {
        return -1;
    }
    const char *p = pct;
    while (p > text && (isdigit((unsigned char)p[-1]) || p[-1] == ' ')) {
        p--;
    }
    return atoi(p);
}

static void state_cmd(char *cmd, size_t cmdsz, const char *kind, const char *dev)
{
    snprintf(cmd, cmdsz, "LC_ALL=C pactl get-%s-volume %s; LC_ALL=C pactl get-%s-mute %s", kind, dev, kind, dev);
}

static int get_state(const char *kind, const char *dev, int *out_pct, int *out_muted, uint64_t *out_gen)
{
    if (pulse_known_missing()) {
        if (out_gen) {
            *out_gen = 0;
        }
        return 0;
    }
    char cmd[256];
    state_cmd(cmd, sizeof(cmd), kind, dev);
    const char *text;
    uint64_t gen = asyncmd_get(cmd, STATE_REFRESH_MS, &text);
    if (out_gen) {
        *out_gen = gen;
    }
    int pct = gen ? parse_volume_pct(text) : -1;
    if (pct < 0) {
        return 0;
    }
    *out_pct = pct;
    *out_muted = strstr(text, "Mute: yes") != NULL;
    return 1;
}

int pulse_get_sink_state(const char *sink, int *out_pct, int *out_muted)
{
    return get_state("sink", sink, out_pct, out_muted, NULL);
}

int pulse_get_source_state(const char *source, int *out_pct, int *out_muted)
{
    return get_state("source", source, out_pct, out_muted, NULL);
}

/* Generation of the default sink's state snapshot, for callers that
 * asked for a refresh (pulse_refresh_sink_state()) and need to know
 * when the answer actually landed. Also schedules the background run
 * if the snapshot is stale, like every query here. */
uint64_t pulse_sink_state_gen(int *out_pct, int *out_muted, int *out_ok)
{
    uint64_t gen;
    *out_ok = get_state("sink", "@DEFAULT_SINK@", out_pct, out_muted, &gen);
    return gen;
}

void pulse_refresh_sink_state(void)
{
    char cmd[256];
    state_cmd(cmd, sizeof(cmd), "sink", "@DEFAULT_SINK@");
    asyncmd_invalidate(cmd);
    const char *text;
    asyncmd_get(cmd, STATE_REFRESH_MS, &text); /* spawn now unless in flight */
}

void pulse_set_sink_volume_relative(const char *sink, int delta_pct)
{
    /* The panel never pushes a sink above 100% (boosting is opt-in in
     * xisserve --audio), so a relative "+N%" is turned into an absolute,
     * clamped value -- from the cached snapshot, never a fresh query.
     * With no snapshot yet (server still coming up) the relative form
     * is sent as-is rather than dropping the user's scroll. */
    char cmd[256];
    int pct, muted;
    if (pulse_get_sink_state(sink, &pct, &muted)) {
        int target = pct + delta_pct;
        if (delta_pct > 0 && pct >= 100) {
            return;
        }
        if (target > 100) {
            target = 100;
        }
        if (target < 0) {
            target = 0;
        }
        snprintf(cmd, sizeof(cmd), "pactl set-sink-volume %s %d%%", sink, target);
    } else {
        snprintf(cmd, sizeof(cmd), "pactl set-sink-volume %s %+d%%", sink, delta_pct);
    }
    run_detached(cmd);
    pulse_refresh_sink_state();
}

void pulse_toggle_sink_mute(const char *sink)
{
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "pactl set-sink-mute %s toggle", sink);
    run_detached(cmd);
    pulse_refresh_sink_state();
}

static void rstrip(char *s)
{
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ')) {
        s[--l] = 0;
    }
}

/* Default device name + its Description, one background command:
 * `get-default-<kind>`'s one line, then just the Name:/Description:
 * lines of `list <kind>s` (grep keeps the snapshot small). */
static void name_cmd(char *cmd, size_t cmdsz, const char *kind)
{
    snprintf(cmd, cmdsz,
             "LC_ALL=C pactl get-default-%s; LC_ALL=C pactl list %ss | grep -E '^[[:space:]]*(Name|Description):'",
             kind, kind);
}

static int get_default_name(const char *kind, char *out, size_t outsz, uint64_t *out_gen)
{
    out[0] = 0;
    if (pulse_known_missing()) {
        if (out_gen) {
            *out_gen = 0;
        }
        return 0;
    }
    char cmd[256];
    name_cmd(cmd, sizeof(cmd), kind);
    const char *text;
    uint64_t gen = asyncmd_get(cmd, NAME_REFRESH_MS, &text);
    if (out_gen) {
        *out_gen = gen;
    }
    if (!gen) {
        return 0;
    }
    /* First line is the technical name; the Description of its block
     * in the listing replaces it when present. */
    char dev[256] = "";
    const char *p = text;
    char line[512];
    if (!asyncmd_next_line(&p, dev, sizeof(dev)) || !dev[0]) {
        return 0;
    }
    rstrip(dev);
    snprintf(out, outsz, "%s", dev);
    int in_block = 0;
    while (asyncmd_next_line(&p, line, sizeof(line))) {
        rstrip(line);
        const char *name = strstr(line, "Name: ");
        const char *desc = strstr(line, "Description: ");
        if (name) {
            in_block = strcmp(name + 6, dev) == 0;
        } else if (in_block && desc && desc[13]) {
            snprintf(out, outsz, "%s", desc + 13);
            break;
        }
    }
    return out[0] != 0;
}

int pulse_get_default_sink_name(char *out, size_t outsz)
{
    return get_default_name("sink", out, outsz, NULL);
}

int pulse_get_default_source_name(char *out, size_t outsz)
{
    return get_default_name("source", out, outsz, NULL);
}

/* Like pulse_sink_state_gen(), for the two default-device names:
 * audio_events.c invalidates on a `server` event and waits for the
 * generation to move before comparing/toasting. */
uint64_t pulse_default_names_gen(char *sink_out, size_t sink_sz, char *source_out, size_t source_sz, int *out_ok)
{
    uint64_t sink_gen, source_gen;
    int sink_ok = get_default_name("sink", sink_out, sink_sz, &sink_gen);
    int source_ok = get_default_name("source", source_out, source_sz, &source_gen);
    *out_ok = sink_ok && source_ok;
    return sink_gen + source_gen;
}

void pulse_refresh_default_names(void)
{
    char cmd[256];
    const char *text;
    name_cmd(cmd, sizeof(cmd), "sink");
    asyncmd_invalidate(cmd);
    asyncmd_get(cmd, NAME_REFRESH_MS, &text);
    name_cmd(cmd, sizeof(cmd), "source");
    asyncmd_invalidate(cmd);
    asyncmd_get(cmd, NAME_REFRESH_MS, &text);
}
