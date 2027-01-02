/*
 * storage.c - removable block device snapshot for widgets/storage.c's
 * tooltip and storage_events.c's toast diffing, shelling out to
 * `lsblk -P` -- same "no udev/udisks2 client library" pattern xisserve's
 * own --storage page (xisserve/pages/storage.c) uses, duplicated here
 * rather than shared since xispanel is a separate binary/codebase (same
 * "duplicated on purpose" call notifications.c's own doc comment makes
 * for xisserve/xispanel's two independent small JSON/kv parsers).
 *
 * The lsblk run goes through asyncmd.c, not popen(): `lsblk` is normally
 * instant, but it stat()s every block device, so a spun-down or dying USB
 * disk can stall it for seconds -- and anything that stalls here stalls
 * the whole panel (see asyncmd.c's doc comment). Going through asyncmd
 * also means widgets/storage.c and storage_events.c share one child
 * process and one snapshot instead of each forking its own.
 * storage_events.c drives the refreshes off /dev + mount-table events
 * (storage_refresh() below); the widget only reads the cached
 * snapshot, so an idle panel no longer forks `lsblk` on a timer.
 */
#include "xispanel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One exact string, because asyncmd.c keys its snapshot slots by the
 * command text: widgets/storage.c and storage_events.c must ask with a
 * byte-identical command to share the same child and snapshot rather than
 * each getting a slot (and a process) of its own. */
#define STORAGE_LSBLK_CMD "LC_ALL=C lsblk -P -o NAME,PKNAME,TYPE,SIZE,FSTYPE,LABEL,MOUNTPOINT,RM,HOTPLUG"

/* One `KEY="value"` pair starting at or after *pp, value unescaped
 * (lsblk backslash-escapes '"'/'\\' inside -P output). Advances *pp past
 * it. Returns 0 once the line is exhausted. */
static int next_kv(const char **pp, char *key, size_t keysz, char *val, size_t valsz)
{
    const char *p = *pp;
    while (*p == ' ') {
        p++;
    }
    if (!*p) {
        *pp = p;
        return 0;
    }
    size_t ko = 0;
    while (*p && *p != '=' && ko + 1 < keysz) {
        key[ko++] = *p++;
    }
    key[ko] = 0;
    if (*p != '=' || p[1] != '"') {
        *pp = p;
        return 0;
    }
    p += 2;
    size_t vo = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
        }
        if (vo + 1 < valsz) {
            val[vo++] = *p;
        }
        p++;
    }
    val[vo] = 0;
    if (*p == '"') {
        p++;
    }
    *pp = p;
    return 1;
}

static void apply_kv(StorageDevice *d, char removable[8], char hotplug[8], const char *key, const char *val)
{
    if (!strcmp(key, "NAME")) {
        xis_strlcpy(d->name, val, sizeof(d->name));
    } else if (!strcmp(key, "PKNAME")) {
        xis_strlcpy(d->pkname, val, sizeof(d->pkname));
    } else if (!strcmp(key, "TYPE")) {
        xis_strlcpy(d->type, val, sizeof(d->type));
    } else if (!strcmp(key, "SIZE")) {
        xis_strlcpy(d->size, val, sizeof(d->size));
    } else if (!strcmp(key, "FSTYPE")) {
        xis_strlcpy(d->fstype, val, sizeof(d->fstype));
    } else if (!strcmp(key, "LABEL")) {
        xis_strlcpy(d->label, val, sizeof(d->label));
    } else if (!strcmp(key, "MOUNTPOINT")) {
        xis_strlcpy(d->mountpoint, val, sizeof(d->mountpoint));
    } else if (!strcmp(key, "RM")) {
        xis_strlcpy(removable, val, 8);
    } else if (!strcmp(key, "HOTPLUG")) {
        xis_strlcpy(hotplug, val, 8);
    }
}

uint64_t storage_generation(void)
{
    return asyncmd_generation(STORAGE_LSBLK_CMD);
}

/* Forces a fresh `lsblk` run now, whatever the snapshot's age -- the
 * event-driven counterpart to storage_list()'s refresh_ms, called by
 * storage_events.c when /dev or the mount table changes. Returns 1
 * when a run was already in flight (see asyncmd_invalidate()). */
int storage_refresh(void)
{
    int in_flight = asyncmd_invalidate(STORAGE_LSBLK_CMD);
    const char *text = "";
    asyncmd_get(STORAGE_LSBLK_CMD, STORAGE_SNAPSHOT_SAFETY_MS, &text); /* spawns now unless in flight */
    return in_flight;
}

uint64_t storage_list(unsigned refresh_ms, StorageDevice *out, int max, int *out_count)
{
    *out_count = 0;

    const char *text = "";
    uint64_t gen = asyncmd_get(STORAGE_LSBLK_CMD, refresh_ms, &text);
    if (gen == 0) {
        return 0; /* first run hasn't finished yet -- no snapshot to parse */
    }

    char line[1024];
    while (*out_count < max && asyncmd_next_line(&text, line, sizeof(line))) {
        if (!line[0]) {
            continue;
        }
        StorageDevice d;
        memset(&d, 0, sizeof(d));
        char removable[8] = "0", hotplug[8] = "0";
        const char *p = line;
        char key[32], val[PATH_MAX];
        while (next_kv(&p, key, sizeof(key), val, sizeof(val))) {
            apply_kv(&d, removable, hotplug, key, val);
        }
        int is_removable = !strcmp(removable, "1") || !strcmp(hotplug, "1");
        if (!is_removable) {
            continue;
        }
        if (!strcmp(d.type, "disk") && !d.fstype[0]) {
            continue; /* partitioned disk: its own partitions speak for it */
        }
        if (strcmp(d.type, "part") != 0 && strcmp(d.type, "disk") != 0) {
            continue;
        }
        out[(*out_count)++] = d;
    }
    return gen;
}
