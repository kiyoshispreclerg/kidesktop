/*
 * storage_events.c - toast feedback for removable-device hotplug/mount
 * state, diffing `lsblk` snapshots (via storage.c's storage_list())
 * instead of parsing event-driven `udisksctl monitor`: unlike
 * `pactl subscribe`'s one-line-per-event stream (audio_events.c),
 * `udisksctl monitor`'s output is multi-line D-Bus PropertiesChanged
 * dumps with no single line carrying "device X unmounted" -- reliably
 * parsing it needs tracking which object path a block of indented
 * property lines belongs to. The snapshot diff stays; what changed is
 * when a snapshot is taken.
 *
 * This used to poll: a fresh `lsblk` every 2 seconds, forever, whether
 * or not anything was plugged in -- 1800 fork/exec an hour from an
 * idle panel, each one stat()ing every block device, to learn that
 * nothing had changed. Now the refresh is event-driven, from two
 * kernel sources that need no daemon and no library:
 *
 *   - an inotify watch on /dev: plugging or unplugging a device
 *     creates/removes its node there (partition nodes included);
 *   - /proc/self/mountinfo in select()'s exceptional set, which the
 *     kernel raises when the mount table changes (mount/unmount --
 *     the "safe to remove" toast must not wait for a timer).
 *
 * Either one schedules a refresh after a short debounce (a plug
 * arrives as a burst of nodes -- disk, then partitions, then udev's
 * symlinks -- and one `lsblk` after the burst beats one per node).
 * A slow safety refresh (STORAGE_SNAPSHOT_SAFETY_MS) still runs for
 * the changes neither source reports, e.g. media swapped in a reader
 * whose device node never disappears; if neither source could be
 * opened at all, the old 2-second poll is kept so toasts keep
 * working on such a system.
 *
 * xispanel.c's main loop calls storage_events_poll() every iteration,
 * same call shape as notifd_poll(), telling it which event source
 * fired -- not tied to any one widget instance, so the toast fires
 * once regardless of how many `storage` widgets exist across panels
 * (see audio_events.c's own doc comment for why that separation
 * matters).
 */
#include "xispanel.h"

#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <unistd.h>

#define STORAGE_EVENTS_MAX_DEVICES 32

/* Fallback cadence when no event source could be opened: the poll
 * this file used to run unconditionally. */
#define STORAGE_EVENTS_FALLBACK_POLL_MS 2000

/* Quiet period after the last event before refreshing, and the cap on
 * how long a continuing burst may postpone the refresh. */
#define STORAGE_EVENTS_DEBOUNCE_MS 400
#define STORAGE_EVENTS_MAX_WAIT_MS 1500

static int g_dev_fd = -1;   /* inotify on /dev, or -1 */
static int g_mount_fd = -1; /* /proc/self/mountinfo, or -1 */
static int g_sources_tried = 0;

static uint64_t g_refresh_due_ms = 0; /* debounced event refresh, 0 = none */
static uint64_t g_first_event_ms = 0; /* burst start, for the max-wait cap */
static uint64_t g_next_safety_ms = 0; /* safety/fallback refresh; 0 = due now */

static StorageDevice g_last[STORAGE_EVENTS_MAX_DEVICES];
static int g_last_count = 0;
static int g_seeded = 0;
static uint64_t g_last_gen = 0;

static void ensure_sources(void)
{
    if (g_sources_tried) {
        return;
    }
    g_sources_tried = 1;

    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd >= 0) {
        if (inotify_add_watch(fd, "/dev", IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM) >= 0) {
            g_dev_fd = fd;
        } else {
            close(fd);
        }
    }
    g_mount_fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
}

/* Folds the event sources into the main loop's select() sets: /dev
 * inotify is an ordinary readable fd, while mountinfo reports mount
 * table changes as an exceptional condition (its read set is always
 * ready -- it is a regular file -- so it must never go in rfds). */
int storage_events_fds(fd_set *rfds, fd_set *efds, int maxfd)
{
    ensure_sources();
    if (g_dev_fd >= 0) {
        FD_SET(g_dev_fd, rfds);
        if (g_dev_fd > maxfd) {
            maxfd = g_dev_fd;
        }
    }
    if (g_mount_fd >= 0) {
        FD_SET(g_mount_fd, efds);
        if (g_mount_fd > maxfd) {
            maxfd = g_mount_fd;
        }
    }
    return maxfd;
}

/* Next moment storage_events_poll() needs the loop awake even if
 * nothing else happens, 0 when it doesn't. */
uint64_t storage_events_next_wake_ms(void)
{
    if (g_next_safety_ms == 0) {
        return 1; /* first refresh still owed: don't let select() sleep first */
    }
    uint64_t wake = g_next_safety_ms;
    if (g_refresh_due_ms != 0 && (wake == 0 || g_refresh_due_ms < wake)) {
        wake = g_refresh_due_ms;
    }
    return wake;
}

static void schedule_refresh(uint64_t now)
{
    if (g_refresh_due_ms == 0) {
        g_first_event_ms = now;
    }
    uint64_t due = now + STORAGE_EVENTS_DEBOUNCE_MS;
    uint64_t cap = g_first_event_ms + STORAGE_EVENTS_MAX_WAIT_MS;
    g_refresh_due_ms = due < cap ? due : cap;
}

static const StorageDevice *find_by_name(const StorageDevice *list, int count, const char *name)
{
    for (int i = 0; i < count; i++) {
        if (!strcmp(list[i].name, name)) {
            return &list[i];
        }
    }
    return NULL;
}

/* Whether any sibling of `dev` (same PKNAME, or `dev` itself if it has no
 * PKNAME -- i.e. is its own whole-disk filesystem) is still mounted in
 * `list` -- the "safe to physically remove" check for the toast below. */
static int any_sibling_mounted(const StorageDevice *list, int count, const StorageDevice *dev)
{
    const char *disk = dev->pkname[0] ? dev->pkname : dev->name;
    for (int i = 0; i < count; i++) {
        const char *other_disk = list[i].pkname[0] ? list[i].pkname : list[i].name;
        if (!strcmp(other_disk, disk) && list[i].mountpoint[0]) {
            return 1;
        }
    }
    return 0;
}

void storage_events_poll(uint64_t now, const fd_set *rfds, const fd_set *efds)
{
    ensure_sources();

    if (rfds && g_dev_fd >= 0 && FD_ISSET(g_dev_fd, rfds)) {
        /* Drain the burst; which nodes changed doesn't matter, the
         * snapshot diff below is what decides if a toast is owed.
         * Unrelated /dev churn (a pts or input node) costs one
         * debounced `lsblk` and no toast. */
        char buf[4096];
        while (read(g_dev_fd, buf, sizeof(buf)) > 0) {
        }
        schedule_refresh(now);
    }
    if (efds && g_mount_fd >= 0 && FD_ISSET(g_mount_fd, efds)) {
        /* Re-read so the exceptional condition clears for the next
         * change; the content itself is lsblk's job to report. */
        char buf[8192];
        if (lseek(g_mount_fd, 0, SEEK_SET) >= 0) {
            while (read(g_mount_fd, buf, sizeof(buf)) > 0) {
            }
        }
        schedule_refresh(now);
    }

    int have_sources = g_dev_fd >= 0 || g_mount_fd >= 0;
    int refresh_due = (g_refresh_due_ms != 0 && now >= g_refresh_due_ms) || now >= g_next_safety_ms;
    if (refresh_due) {
        g_refresh_due_ms = 0;
        g_next_safety_ms = now + (have_sources ? STORAGE_SNAPSHOT_SAFETY_MS : STORAGE_EVENTS_FALLBACK_POLL_MS);
        if (storage_refresh()) {
            /* A run started before the event is still in flight and
             * may publish a pre-event snapshot; ask once more after
             * it lands rather than waiting out the safety interval. */
            schedule_refresh(now);
        }
    }

    /* Only pay the parse when a new snapshot actually landed; this
     * runs every main-loop iteration. Generation 0 means the first
     * `lsblk` run is still in flight -- critically NOT "no devices
     * attached": seeding the baseline from an empty snapshot here
     * would make every already-plugged device look newly arrived the
     * moment the real one lands, toasting them all at startup. */
    uint64_t gen = storage_generation();
    if (gen == 0 || gen == g_last_gen) {
        return;
    }
    StorageDevice cur[STORAGE_EVENTS_MAX_DEVICES];
    int cur_count = 0;
    gen = storage_list(STORAGE_SNAPSHOT_SAFETY_MS, cur, STORAGE_EVENTS_MAX_DEVICES, &cur_count);
    if (gen == 0 || gen == g_last_gen) {
        return;
    }
    g_last_gen = gen;

    if (!g_seeded) {
        /* First poll after startup: seed the baseline silently -- every
         * device already plugged in at xispanel's launch is not "new",
         * and none of them just got unmounted just now either. Same
         * reasoning as audio_events.c's seed_baseline(). */
        memcpy(g_last, cur, sizeof(StorageDevice) * (size_t)cur_count);
        g_last_count = cur_count;
        g_seeded = 1;
        return;
    }

    /* New devices: in `cur` but not in the old snapshot at all. */
    for (int i = 0; i < cur_count; i++) {
        if (find_by_name(g_last, g_last_count, cur[i].name)) {
            continue;
        }
        const char *label = cur[i].label[0] ? cur[i].label : cur[i].name;
        char summary[300];
        snprintf(summary, sizeof(summary), _("Novo dispositivo: %s (%s)"), label, cur[i].size);
        toast_show_osd(xispanel_first_panel_icon("drive-removable-media", 40), summary, NULL, -1,
                        TOAST_URGENCY_NORMAL, 0, "storage-new");
    }

    /* Unmounted (and, once nothing else on the same disk is still
     * mounted, safe to physically remove): mountpoint was non-empty in
     * the old snapshot, empty now. */
    for (int i = 0; i < cur_count; i++) {
        if (cur[i].mountpoint[0]) {
            continue; /* still mounted */
        }
        const StorageDevice *prev = find_by_name(g_last, g_last_count, cur[i].name);
        if (!prev || !prev->mountpoint[0]) {
            continue; /* wasn't mounted before either -- nothing changed */
        }
        if (any_sibling_mounted(cur, cur_count, &cur[i])) {
            continue; /* another partition of the same disk is still up -- not safe yet */
        }
        const char *label = cur[i].label[0] ? cur[i].label : cur[i].name;
        char summary[300];
        snprintf(summary, sizeof(summary), _("%s desmontado \xe2\x80\x94 pode remover com seguran\xc3\xa7""a"), label);
        toast_show_osd(xispanel_first_panel_icon("drive-removable-media", 40), summary, NULL, -1,
                        TOAST_URGENCY_NORMAL, 0, "storage-safe-remove");
    }

    memcpy(g_last, cur, sizeof(StorageDevice) * (size_t)cur_count);
    g_last_count = cur_count;
}
