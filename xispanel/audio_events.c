/*
 * audio_events.c - toast feedback for volume/mute and default-device
 * changes, event-driven via `pactl subscribe` instead of polling.
 *
 * The subscribe child itself (spawn/respawn-with-backoff, line buffering,
 * "Event 'TYPE' on FACILITY #N" parsing) lives in
 * shared/xis_pactl_subscribe.c now, alongside xisserve's own use of it --
 * this file just supplies the callback and folds the fd into xispanel.c's
 * own select() loop (see audio_events_fd(), called every iteration like
 * sni_fd()) so reacting to an event costs nothing between events: no
 * timer, no re-querying pactl on a schedule.
 *
 * Deliberately narrow: `change` events on `sink` (volume/mute) and
 * `server` (the default sink/source itself switching) are toasted, and
 * sink-input events only refresh audio_streams.c, with no toast.
 * `new`/`remove` (hotplug) and source volume changes aren't -- this
 * covers the two things actually asked for (volume, and which device is
 * in use), not a general audio-event log.
 */
#include "xispanel.h"
#include "../shared/xis_pactl_subscribe.h"

#include <stdio.h>
#include <string.h>

static XisPactlSubscribe *g_sub = NULL;
static int g_was_running = 0; /* whether xis_pactl_subscribe_fd() reported a live child last call */

/* Last values *this file* has seen -- deliberately separate from the
 * `volume` widget's own VolumePriv state (widgets/volume.c): that struct
 * is private to whichever widget instances exist (zero, one, or several
 * across panels), while this needs exactly one shared "what did we last
 * tell the user" baseline regardless of how the panel is configured. */
static int g_last_pct = -1;
static int g_last_muted = -1;
static char g_last_sink_name[256] = "";
static char g_last_source_name[256] = "";

/* pactl answers now arrive in the background (pulse.c/asyncmd.c), so
 * an event only *asks* for a fresh snapshot; the compare-and-toast
 * runs from check_pending() once the snapshot's generation moves.
 * Until the first snapshots land, g_seeded stays 0 and they seed the
 * baseline silently instead of toasting a jump from the -1/empty
 * initial values -- at login that first answer can take a while
 * (sound server still starting), and nothing here may wait for it. */
static int g_seeded = 0;
static int g_volume_pending = 0;
static uint64_t g_volume_gen = 0;
static int g_device_pending = 0;
static uint64_t g_device_gen = 0;

static void request_volume_check(void)
{
    int pct, muted, ok;
    g_volume_gen = pulse_sink_state_gen(&pct, &muted, &ok);
    g_volume_pending = 1;
    pulse_refresh_sink_state();
}

static void request_device_check(void)
{
    char sink[256], source[256];
    int ok;
    g_device_gen = pulse_default_names_gen(sink, sizeof(sink), source, sizeof(source), &ok);
    g_device_pending = 1;
    pulse_refresh_default_names();
}

static void toast_volume(int pct, int muted);
static void toast_device(const char *sink_name, const char *source_name);

static void check_pending(void)
{
    int pct, muted, ok;
    uint64_t gen = pulse_sink_state_gen(&pct, &muted, &ok);
    char sink_name[256], source_name[256];
    int names_ok;
    uint64_t names_gen = pulse_default_names_gen(sink_name, sizeof(sink_name), source_name,
                                                  sizeof(source_name), &names_ok);
    if (!g_seeded) {
        if (ok && names_ok) {
            g_last_pct = pct;
            g_last_muted = muted;
            snprintf(g_last_sink_name, sizeof(g_last_sink_name), "%s", sink_name);
            snprintf(g_last_source_name, sizeof(g_last_source_name), "%s", source_name);
            g_seeded = 1;
            g_volume_pending = 0;
            g_device_pending = 0;
        }
        return;
    }
    if (g_volume_pending && ok && gen != g_volume_gen) {
        g_volume_pending = 0;
        toast_volume(pct, muted);
    }
    if (g_device_pending && names_ok && names_gen != g_device_gen) {
        g_device_pending = 0;
        toast_device(sink_name, source_name);
    }
}

/* Only reacts to the two (type, facility) pairs this file cares about;
 * everything else (new/remove, sink-input/source-output/module/client/card
 * facilities) is silently ignored -- see the file's own doc comment on
 * scope. */
static void on_pactl_event(const char *type, const char *facility, int index, void *user_data)
{
    (void)index;
    (void)user_data;
    if (!strcmp(facility, "sink-input")) {
        audio_streams_invalidate(); /* new, change (corked/muted) and remove all alter who is playing */
        return;
    }
    if (strcmp(type, "change") != 0) {
        return;
    }
    if (!strcmp(facility, "sink")) {
        request_volume_check();
    } else if (!strcmp(facility, "server")) {
        request_device_check();
    }
}

int audio_events_fd(void)
{
    if (!pulse_available()) {
        return -1;
    }
    if (!g_sub) {
        g_sub = xis_pactl_subscribe_new(on_pactl_event, NULL);
    }
    int fd = xis_pactl_subscribe_fd(g_sub);
    /* Baseline as the stream comes up, not lazily on the first event
     * -- otherwise the first genuine volume change after startup would
     * toast a jump from the -1 initial value. The queries run in the
     * background; check_pending() seeds silently when they land. A
     * stream that died and respawned (sound server restart) re-seeds
     * the same way rather than toasting the restart as a change. */
    if (fd >= 0 && !g_was_running) {
        g_seeded = 0;
        request_volume_check();
        request_device_check();
    }
    g_was_running = fd >= 0;
    check_pending();
    return fd;
}

static void toast_volume(int pct, int muted)
{
    if (pct == g_last_pct && muted == g_last_muted) {
        return; /* this sink event was about something else (port, latency, ...) */
    }
    g_last_pct = pct;
    g_last_muted = muted;

    const char *icon_name = muted ? "volume-muted" : (pct < 34 ? "volume-low" : (pct < 67 ? "volume-medium" : "volume-high"));
    char summary[64];
    snprintf(summary, sizeof(summary), muted ? _("Volume: mudo") : _("Volume: %d%%"), pct);
    toast_show_osd(xispanel_first_panel_icon(icon_name, 40), summary, NULL, muted ? 0 : pct, TOAST_URGENCY_NORMAL, 0,
                    "volume");
}

static void toast_device(const char *sink_name, const char *source_name)
{
    if (strcmp(sink_name, g_last_sink_name) != 0) {
        snprintf(g_last_sink_name, sizeof(g_last_sink_name), "%s", sink_name);
        char summary[300];
        snprintf(summary, sizeof(summary), _("Saida de audio: %s"), sink_name);
        toast_show_osd(xispanel_first_panel_icon("audio-card", 40), summary, NULL, -1, TOAST_URGENCY_NORMAL, 0,
                        "audio-sink");
        /* The switch is also a real volume baseline change (a different
         * device very likely has a different level/mute) -- re-seeding
         * avoids the *next* sink "change" event being compared against
         * the old device's now-meaningless pct/muted. The fresh state
         * lands in the background and check_pending() adopts it
         * silently while g_seeded is 0. */
        g_seeded = 0;
        request_volume_check();
        request_device_check();
    }
    if (strcmp(source_name, g_last_source_name) != 0) {
        snprintf(g_last_source_name, sizeof(g_last_source_name), "%s", source_name);
        char summary[300];
        snprintf(summary, sizeof(summary), _("Entrada de audio: %s"), source_name);
        toast_show_osd(xispanel_first_panel_icon("audio-input-microphone", 40), summary, NULL, -1,
                        TOAST_URGENCY_NORMAL, 0, "audio-source");
    }
}

void audio_events_poll(void)
{
    xis_pactl_subscribe_poll(g_sub);
}
