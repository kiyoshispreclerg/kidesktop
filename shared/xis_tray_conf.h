/* xis_tray_conf - tray icon order and visibility, global to the
 * desktop: there is one tray, however many tray widgets show it.
 *
 * The entries live in $XDG_CONFIG_HOME/xispanel-tray.conf (fallback
 * ~/.config/xispanel-tray.conf), one icon per line, in the order the
 * icons should appear:
 *
 *   # comment
 *   1 discord
 *   0 steam
 *
 * The number is visibility (1 shown, 0 hidden); the rest of the line
 * is the icon's key: its StatusNotifierItem Id, or its Title when it
 * publishes no Id. Keys may contain spaces (Titles do). Entries for
 * applications that aren't running stay in the file, so their place
 * and visibility survive the application closing; an icon with no
 * entry is new and shows after every configured one, visible.
 *
 * This file is the format's only definition: xispanel's sni.c reads
 * it to order/hide icons, and kiconf's tray editor writes the same
 * lines back. A missing file means no configuration: bus order, all
 * visible.
 */
#ifndef XIS_TRAY_CONF_H
#define XIS_TRAY_CONF_H

#include <stddef.h>

#define XIS_TRAY_KEY_MAX 128
#define XIS_TRAY_ENTRIES_MAX 64

typedef struct {
    char key[XIS_TRAY_KEY_MAX]; /* SNI Id, or Title when there is no Id */
    int visible;
} XisTrayEntry;

/* Where the entries are read from (and where kiconf writes them). */
void xis_tray_conf_path(char *out, size_t outsz);

/* Fills up to `max` entries in file order and returns how many.
 * A repeated key keeps its first entry. Missing file: 0. */
int xis_tray_conf_load(XisTrayEntry *out, int max);

/* Writes `n` entries back through the safefile atomic write
 * (previous contents kept as .backup). Comments and hand formatting
 * are not preserved. Returns 0 on success, -1 on failure (errno
 * set). The parent directory must exist. */
int xis_tray_conf_save(const XisTrayEntry *entries, int n);

/* Index of `key` in `entries`, or -1. */
int xis_tray_conf_find(const XisTrayEntry *entries, int n, const char *key);

#endif
