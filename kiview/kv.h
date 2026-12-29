/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef KV_H
#define KV_H

#include <gio/gio.h>
#include <glib.h>

#include "plugins/libkvp/kvp_msg.h"

#define KIVIEW_VERSION "0.1.7"

/* ---- kv_plugin.c: manifests and running plugins ---- */

typedef struct {
    char *name;
    char *exec;
    char **mimes;
    char **exts;
    int priority;
} KvManifest;

void kv_plugins_load(void);
/* The plugin for a file, by MIME type and then by extension; NULL if none. */
const KvManifest *kv_plugins_for(const char *mime, const char *name);

typedef struct KvProc KvProc;
/* Called for every message; msg is NULL once the plugin is gone (then the
 * KvProc must be stopped). */
typedef void (*KvProcCb)(KvProc *p, const KvpMsg *msg, gpointer ud);

KvProc *kv_proc_start(const KvManifest *man, KvProcCb cb, gpointer ud);
const KvManifest *kv_proc_manifest(const KvProc *p);
/* Takes the message; fd (or -1) is sent along and stays the caller's. */
void kv_proc_send(KvProc *p, GString *msg, int fd);
void kv_proc_stop(KvProc *p);

/* ---- kv_folder.c: the list next/previous steps through ----
 * Either a folder's viewable files, kept current by a monitor, or an
 * explicit list of paths (what was dropped on the window). */

typedef struct KvFolder KvFolder;
typedef void (*KvFolderChanged)(gpointer ud);

KvFolder *kv_folder_new(GFile *dir, const char *current, KvFolderChanged cb, gpointer ud);
/* An explicit list, in the order given, starting at the first.
 * Takes over paths (char*, full paths). */
KvFolder *kv_folder_new_list(GPtrArray *paths);
void kv_folder_free(KvFolder *f);
int kv_folder_count(const KvFolder *f);
int kv_folder_pos(const KvFolder *f); /* 0-based, -1: none */
const char *kv_folder_current(const KvFolder *f);      /* its name */
const char *kv_folder_current_path(const KvFolder *f); /* its full path */
/* The full path at an index, wrapping around. */
const char *kv_folder_path(const KvFolder *f, int index);
/* A folder's viewable files as full paths, in stepping order;
 * the array (char*) is the caller's. */
GPtrArray *kv_folder_scan_dir(GFile *dir);
/* Whether a plugin shows this path (a folder scan's criterion,
 * minus the hidden check: what was dropped was picked on purpose). */
gboolean kv_path_viewable(const char *path);
/* Both wrap around; return the new current name (NULL: empty folder). */
const char *kv_folder_step(KvFolder *f, int delta);
const char *kv_folder_goto(KvFolder *f, int index);
/* Drops the current name from the list (it was trashed) and makes the
 * next one current, wrapping at the end; NULL when none is left. */
const char *kv_folder_remove_current(KvFolder *f);

/* ---- kv_config.c: ~/.config/kiview.conf ---- */

/* What the wheel does without Ctrl: auto steps when the image fits
 * and pans when it does not (the original behaviour). */
typedef enum { KV_WHEEL_AUTO, KV_WHEEL_NAVIGATE, KV_WHEEL_SCROLL } KvWheel;

typedef struct {
    double slideshow_interval; /* seconds per image */
    char background[8];        /* "#rrggbb", around the image */
    gboolean checkerboard;     /* under transparency */
    gboolean show_zoom;        /* footer labels */
    gboolean show_position;
    KvWheel wheel;
} KvConfig;

void kv_config_defaults(KvConfig *c);
/* Defaults, then whatever the file sets. */
void kv_config_load(KvConfig *c);
/* The file over the values already in *c: a key the file does not set,
 * or sets badly (warned on stderr), keeps its current value. The
 * preferences dialog re-reads this way when it opens, so hand edits
 * since startup show up in it. */
void kv_config_reload(KvConfig *c);
/* Merges *c into the file: known keys are rewritten in place, missing
 * ones appended, comments and unknown keys survive. Atomic (tmp +
 * rename, with the safefile .backup). On failure returns FALSE and
 * *error is a "path: reason" string for the user (caller's). */
gboolean kv_config_save(const KvConfig *c, char **error);

/* ---- kv_window.c ---- */

void kv_window_run(GFile *file); /* file may be NULL */

#endif
