/* kf_config.c - $XDG_CONFIG_HOME/kifiles.conf (fallback ~/.config/kifiles.conf),
 * flat key=value like the rest of KiDesktop. Unknown keys are ignored. */
#include "kf.h"
#include "../shared/xis_safefile.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

void kf_config_defaults(KfConfig *c)
{
    memset(c, 0, sizeof(*c));
    c->view = KF_VIEW_ICONS;
    c->zoom = 64;
    c->sort = KF_SORT_NAME;
    c->folders_first = TRUE;
    c->thumbnails = TRUE;
    c->show_places = TRUE;
    c->hover = TRUE;
    c->drop_menu = TRUE;
    c->launch_fx = TRUE;
    c->list_cols = (1u << KF_DETAIL_SIZE) | (1u << KF_DETAIL_MTIME) | (1u << KF_DETAIL_TYPE);
    c->icon_details = 1u << KF_DETAIL_SIZE;
    c->win_w = 1000;
    c->win_h = 640;
    c->places_w = 210;
}

static char *config_path(void)
{
    const char *xdg = g_getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        return g_build_filename(xdg, "kifiles.conf", NULL);
    return g_build_filename(g_get_home_dir(), ".config", "kifiles.conf", NULL);
}

static const char *const kSortNames[] = { "name", "size", "modified", "type", "extension",
                                          "created", "accessed", "owner", "permissions", "link-target" };
/* In KfDetail order. */
static const char *const kDetailNames[] = { "size", "modified", "type", "extension", "created",
                                            "accessed", "owner", "permissions", "link-target" };

/* "size,modified,type" -> bitmask; an empty value means none. */
static guint parse_details(const char *v)
{
    guint mask = 0;
    char **parts = g_strsplit(v, ",", -1);
    for (int i = 0; parts[i]; i++) {
        char *name = g_strstrip(parts[i]);
        for (int d = 0; d < KF_DETAIL_N; d++)
            if (!g_ascii_strcasecmp(kDetailNames[d], name))
                mask |= 1u << d;
    }
    g_strfreev(parts);
    return mask;
}

static char *format_details(guint mask)
{
    GString *s = g_string_new(NULL);
    for (int d = 0; d < KF_DETAIL_N; d++)
        if (mask & (1u << d))
            g_string_append_printf(s, "%s%s", s->len ? "," : "", kDetailNames[d]);
    return g_string_free(s, FALSE);
}

static gboolean truth(const char *v)
{
    return !g_ascii_strcasecmp(v, "1") || !g_ascii_strcasecmp(v, "true") ||
           !g_ascii_strcasecmp(v, "yes") || !g_ascii_strcasecmp(v, "on");
}

void kf_config_load(KfConfig *c)
{
    kf_config_defaults(c);
    char *path = config_path();
    FILE *f = xis_fopen_read(path, xis_check_usable);
    g_free(path);
    if (!f)
        return;
    GPtrArray *tabs = g_ptr_array_new();
    char line[8192];
    while (fgets(line, sizeof(line), f)) {
        char *s = g_strstrip(line);
        char *eq = strchr(s, '=');
        if (!*s || *s == '#' || !eq)
            continue;
        *eq = 0;
        char *k = g_strstrip(s), *v = g_strstrip(eq + 1);
        if (!strcmp(k, "view")) c->view = !g_ascii_strcasecmp(v, "list") ? KF_VIEW_LIST : KF_VIEW_ICONS;
        else if (!strcmp(k, "zoom")) c->zoom = CLAMP(atoi(v), KF_ZOOM_MIN, KF_ZOOM_MAX);
        else if (!strcmp(k, "sort")) {
            for (int i = 0; i < KF_SORT_N; i++)
                if (!g_ascii_strcasecmp(kSortNames[i], v))
                    c->sort = i;
        }
        else if (!strcmp(k, "sort_desc")) c->sort_desc = truth(v);
        else if (!strcmp(k, "folders_first")) c->folders_first = truth(v);
        else if (!strcmp(k, "show_hidden")) c->show_hidden = truth(v);
        else if (!strcmp(k, "thumbnails")) c->thumbnails = truth(v);
        else if (!strcmp(k, "split")) c->split = truth(v);
        else if (!strcmp(k, "show_places")) c->show_places = truth(v);
        else if (!strcmp(k, "hover_highlight")) c->hover = truth(v);
        else if (!strcmp(k, "drop_menu")) c->drop_menu = truth(v);
        else if (!strcmp(k, "launch_feedback")) c->launch_fx = truth(v);
        else if (!strcmp(k, "list_columns")) c->list_cols = parse_details(v);
        else if (!strcmp(k, "icon_details")) c->icon_details = parse_details(v);
        else if (!strcmp(k, "per_folder")) c->per_folder = truth(v);
        else if (!strcmp(k, "window_width")) c->win_w = CLAMP(atoi(v), 300, 10000);
        else if (!strcmp(k, "window_height")) c->win_h = CLAMP(atoi(v), 200, 10000);
        else if (!strcmp(k, "places_width")) c->places_w = CLAMP(atoi(v), 80, 600);
        else if (!strcmp(k, "tab") && *v) g_ptr_array_add(tabs, g_strdup(v));
        else if (!strcmp(k, "current_tab")) c->cur_tab = MAX(atoi(v), 0);
    }
    fclose(f);
    g_ptr_array_add(tabs, NULL);
    c->tabs = (char **)g_ptr_array_free(tabs, FALSE);
}

void kf_config_save(const KfConfig *c)
{
    char *path = config_path();
    char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    char tmp[4096];
    xis_write_tmpname(path, tmp, sizeof(tmp));
    FILE *f = xis_write_open(tmp, path);
    if (!f) {
        g_free(path);
        return;
    }
    fprintf(f, "# kifiles settings (written on exit)\n");
    fprintf(f, "view=%s\nzoom=%d\nsort=%s\nsort_desc=%d\nfolders_first=%d\nshow_hidden=%d\n",
            c->view == KF_VIEW_LIST ? "list" : "icons", c->zoom, kSortNames[CLAMP(c->sort, 0, KF_SORT_N - 1)],
            c->sort_desc, c->folders_first, c->show_hidden);
    fprintf(f, "hover_highlight=%d\ndrop_menu=%d\nlaunch_feedback=%d\n", c->hover, c->drop_menu, c->launch_fx);
    char *lc = format_details(c->list_cols), *id = format_details(c->icon_details);
    fprintf(f, "list_columns=%s\nicon_details=%s\n", lc, id);
    g_free(lc);
    g_free(id);
    fprintf(f, "per_folder=%d\n", c->per_folder);
    fprintf(f, "thumbnails=%d\nsplit=%d\nshow_places=%d\nwindow_width=%d\nwindow_height=%d\nplaces_width=%d\n",
            c->thumbnails, c->split, c->show_places, c->win_w, c->win_h, c->places_w);
    if (c->tabs && c->tabs[0]) {
        for (int i = 0; c->tabs[i]; i++)
            fprintf(f, "tab=%s\n", c->tabs[i]);
        fprintf(f, "current_tab=%d\n", c->cur_tab);
    }
    xis_write_commit(f, tmp, path, xis_check_conf_clean);
    g_free(path);
}

KfViewSettings kf_view_from_config(const KfConfig *c)
{
    KfViewSettings vs = { c->view, c->zoom, c->sort, c->sort_desc, c->folders_first,
                          c->show_hidden, c->thumbnails, c->list_cols, c->icon_details };
    return vs;
}

void kf_view_to_config(const KfViewSettings *vs, KfConfig *c)
{
    c->view = vs->view;
    c->zoom = vs->zoom;
    c->sort = vs->sort;
    c->sort_desc = vs->sort_desc;
    c->folders_first = vs->folders_first;
    c->show_hidden = vs->show_hidden;
    c->thumbnails = vs->thumbnails;
    c->list_cols = vs->list_cols;
    c->icon_details = vs->icon_details;
}

/* The folder's own view settings, in a hidden .kf.conf inside it -- the
 * same flat key=value format as the global config, only the view keys.
 * Written only when the user changes something in that folder with
 * per-folder settings on; merely visiting never creates the file. */
static char *folder_conf_path(GFile *dir)
{
    char *path = g_file_get_path(dir);   /* NULL for trash://, network, ... */
    if (!path)
        return NULL;
    char *conf = g_build_filename(path, ".kf.conf", NULL);
    g_free(path);
    return conf;
}

gboolean kf_folder_settings_load(GFile *dir, KfViewSettings *vs)
{
    char *path = folder_conf_path(dir);
    if (!path)
        return FALSE;
    FILE *f = xis_fopen_read(path, xis_check_usable);
    g_free(path);
    if (!f)
        return FALSE;
    char line[8192];
    while (fgets(line, sizeof(line), f)) {
        char *s = g_strstrip(line);
        char *eq = strchr(s, '=');
        if (!*s || *s == '#' || !eq)
            continue;
        *eq = 0;
        char *k = g_strstrip(s), *v = g_strstrip(eq + 1);
        if (!strcmp(k, "view")) vs->view = !g_ascii_strcasecmp(v, "list") ? KF_VIEW_LIST : KF_VIEW_ICONS;
        else if (!strcmp(k, "zoom")) vs->zoom = CLAMP(atoi(v), KF_ZOOM_MIN, KF_ZOOM_MAX);
        else if (!strcmp(k, "sort")) {
            for (int i = 0; i < KF_SORT_N; i++)
                if (!g_ascii_strcasecmp(kSortNames[i], v))
                    vs->sort = i;
        }
        else if (!strcmp(k, "sort_desc")) vs->sort_desc = truth(v);
        else if (!strcmp(k, "folders_first")) vs->folders_first = truth(v);
        else if (!strcmp(k, "show_hidden")) vs->show_hidden = truth(v);
        else if (!strcmp(k, "thumbnails")) vs->thumbnails = truth(v);
        else if (!strcmp(k, "list_columns")) vs->list_cols = parse_details(v);
        else if (!strcmp(k, "icon_details")) vs->icon_details = parse_details(v);
    }
    fclose(f);
    return TRUE;
}

void kf_folder_settings_save(GFile *dir, const KfViewSettings *vs)
{
    char *path = folder_conf_path(dir);
    if (!path)
        return;
    char tmp[4096];
    xis_write_tmpname(path, tmp, sizeof(tmp));
    FILE *f = xis_write_open(tmp, path);
    if (!f) {   /* read-only folder: the change just does not stick */
        g_free(path);
        return;
    }
    fprintf(f, "# kifiles view settings for this folder\n");
    fprintf(f, "view=%s\nzoom=%d\nsort=%s\nsort_desc=%d\nfolders_first=%d\nshow_hidden=%d\nthumbnails=%d\n",
            vs->view == KF_VIEW_LIST ? "list" : "icons", vs->zoom,
            kSortNames[CLAMP(vs->sort, 0, KF_SORT_N - 1)], vs->sort_desc,
            vs->folders_first, vs->show_hidden, vs->thumbnails);
    char *lc = format_details(vs->list_cols), *id = format_details(vs->icon_details);
    fprintf(f, "list_columns=%s\nicon_details=%s\n", lc, id);
    g_free(lc);
    g_free(id);
    xis_write_commit(f, tmp, path, xis_check_conf_clean);
    g_free(path);
}
