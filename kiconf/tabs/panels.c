/* kiconf - Paineis tab: xispanel.conf editor + xispanel-ctl RELOAD.
 * See kiconf.c's top doc comment for the overall design. */
#include "../common.h"
#include "../tabs.h"
#include "../widgetmods.h"
#include "../../shared/xis_outputs.h"
#include "../../shared/xis_tray_conf.h"

#include <gio/gio.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../shared/xis_safefile.h"

/* Paineis tab (xispanel.conf) widgets + state.
 *
 * g_widgets_store holds *only the selected panel's* widgets, in on-screen
 * (== file/layout) order -- not every panel's widgets in one shared store
 * any more. This is what lets the list be plainly gtk_tree_view_set_
 * reorderable(): that convenience only drives a real GtkListStore's own
 * GtkTreeDragSource/Dest, which a GtkTreeModelFilter (the previous
 * approach, filtering one shared store down to the selected panel's rows)
 * does not implement, and reordering only ever makes sense *within* one
 * panel's list anyway (xispanel lays a panel's widgets out in the order
 * their WIDGET lines are encountered for *that panel specifically* --
 * see panel_add_widget() in xispanel.c -- so another panel's widgets
 * interleaved in the file never affected this panel's own order to begin
 * with). Every other panel's widgets, meanwhile, live in g_shelf[] --
 * see shelf_from_store()/shelf_to_store(), swapped in and out of
 * g_widgets_store by on_panel_selection_changed() exactly like
 * g_themes[] already does for the theme entry below it. */
static GtkListStore *g_panels_store;
static GtkListStore *g_widgets_store;
static GtkWidget *g_widgets_view;
static GtkWidget *g_theme_label;
/* bg/fg/spacing dedicated controls -- see THEME_BG_FIELD et al. below.
 * g_theme_bg_box/g_theme_fg_box are fixed table cells; the WT_COLOR_OPT
 * widget actually inside them is rebuilt (not just re-valued) on every
 * panel switch, same as open_panel_dialog()'s own fields, since
 * build_widget_field()/widget_field_value() are this file's only API for
 * that widget type. */
static GtkWidget *g_theme_bg_box, *g_theme_fg_box;
static GtkWidget *g_theme_bg_field, *g_theme_fg_field;
static GtkWidget *g_theme_spacing_spin;
static char g_selected_panel[NAME_LEN] = "";
/* Tray editor (defined with build_tray_frame() below); declared here
 * because panels_state()/save_panels_cb() already read it. */
enum { COL_TRAY_VISIBLE = 0, COL_TRAY_ICON, COL_TRAY_LABEL, COL_TRAY_KEY, COL_TRAY_PRESENT, N_TRAY_COLS };
static GtkListStore *g_tray_store;

/* Defined with the rest of the widget-options schema/dialog machinery
 * below (see "Adicionar/editar widget dialog"), forward-declared here
 * since add_widget_cb()/widget_row_activated() (down among the other UI
 * callbacks) call it before that point in the file. */
static void open_widget_dialog(GtkTreeIter *iter);
/* Same story, for "Adicionar/editar painel dialog" and add_panel_cb(). */
static void open_panel_dialog(GtkTreeIter *iter);
/* Same story, for the bg/fg/spacing THEME controls, defined near
 * build_widget_field() below but needed by save_panels_cb() above that. */
static void theme_opts_from_fields(char *out, size_t outsz);
static int save_tray_conf(void);

enum { COL_PANEL_NAME = 0, COL_PANEL_OUTPUT, COL_PANEL_OPTIONS, N_PANEL_COLS };
enum { COL_WIDGET_TYPE = 0, COL_WIDGET_OPTIONS, N_WIDGET_COLS };

/* ---- Paineis tab: xispanel.conf editor + xispanel-ctl RELOAD ---------- */

#define MAX_PANELS 32
#define MAX_WIDGETS 256
typedef struct {
    char name[NAME_LEN], output[NAME_LEN], options[512];
} PanelRec;
typedef struct {
    char panel[NAME_LEN], type[64], options[512];
} WidgetRec;
typedef struct {
    char panel[NAME_LEN], options[512];
} ThemeRec;

/* Every panel's THEME line, kept in memory (not just the selected one) so
 * switching which panel is selected doesn't lose whatever was typed for
 * the previously selected one before Salvar is clicked -- see
 * theme_find_or_add()/on_panel_selection_changed(). */
static ThemeRec g_themes[MAX_PANELS];
static int g_n_themes;

static ThemeRec *theme_find(const char *panel)
{
    for (int i = 0; i < g_n_themes; i++) {
        if (!strcmp(g_themes[i].panel, panel)) {
            return &g_themes[i];
        }
    }
    return NULL;
}

static ThemeRec *theme_find_or_add(const char *panel)
{
    ThemeRec *r = theme_find(panel);
    if (r || g_n_themes >= MAX_PANELS) {
        return r;
    }
    r = &g_themes[g_n_themes++];
    snprintf(r->panel, sizeof(r->panel), "%s", panel);
    r->options[0] = '\0';
    return r;
}

/* Every *non-selected* panel's widgets, in their own on-screen order --
 * see the file doc comment above g_widgets_store. */
typedef struct {
    char type[64], options[512];
} WidgetEntry;
typedef struct {
    char panel[NAME_LEN];
    WidgetEntry entries[MAX_WIDGETS];
    int n_entries;
} PanelShelf;

static PanelShelf g_shelf[MAX_PANELS];
static int g_n_shelf;

static PanelShelf *shelf_find(const char *panel)
{
    for (int i = 0; i < g_n_shelf; i++) {
        if (!strcmp(g_shelf[i].panel, panel)) {
            return &g_shelf[i];
        }
    }
    return NULL;
}

static PanelShelf *shelf_find_or_add(const char *panel)
{
    PanelShelf *r = shelf_find(panel);
    if (r || g_n_shelf >= MAX_PANELS) {
        return r;
    }
    r = &g_shelf[g_n_shelf++];
    snprintf(r->panel, sizeof(r->panel), "%s", panel);
    r->n_entries = 0;
    return r;
}

/* Replaces `panel`'s shelved widget list with whatever's currently in
 * g_widgets_store, in its current (on-screen) order -- called right
 * before g_widgets_store stops representing that panel, i.e. just before
 * switching the Paineis selection away from it, and once more before
 * Salvar in case the selection was never actually changed since the last
 * edit. */
static void shelf_from_store(const char *panel)
{
    if (!panel[0]) {
        return;
    }
    PanelShelf *sh = shelf_find_or_add(panel);
    if (!sh) {
        return;
    }
    sh->n_entries = 0;
    GtkTreeIter it;
    gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_widgets_store), &it);
    while (valid && sh->n_entries < MAX_WIDGETS) {
        gchar *type, *opts;
        gtk_tree_model_get(GTK_TREE_MODEL(g_widgets_store), &it, COL_WIDGET_TYPE, &type, COL_WIDGET_OPTIONS, &opts,
                            -1);
        WidgetEntry *e = &sh->entries[sh->n_entries++];
        snprintf(e->type, sizeof(e->type), "%s", type ? type : "");
        snprintf(e->options, sizeof(e->options), "%s", opts ? opts : "");
        g_free(type);
        g_free(opts);
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_widgets_store), &it);
    }
}

/* Inverse of shelf_from_store(): clears g_widgets_store and repopulates it
 * from `panel`'s shelved list (empty if it has none yet, e.g. a freshly
 * added panel) -- called right after switching the Paineis selection to
 * it. */
static void shelf_to_store(const char *panel)
{
    gtk_list_store_clear(g_widgets_store);
    PanelShelf *sh = panel[0] ? shelf_find(panel) : NULL;
    if (!sh) {
        return;
    }
    for (int i = 0; i < sh->n_entries; i++) {
        GtkTreeIter it;
        gtk_list_store_append(g_widgets_store, &it);
        gtk_list_store_set(g_widgets_store, &it, COL_WIDGET_TYPE, sh->entries[i].type, COL_WIDGET_OPTIONS,
                            sh->entries[i].options, -1);
    }
}

static void load_xispanel_conf(PanelRec *panels, int *n_panels, WidgetRec *widgets, int *n_widgets,
                                 ThemeRec *themes, int *n_themes)
{
    *n_panels = *n_widgets = *n_themes = 0;
    char path[PATH_MAX];
    resolve_path("xispanel.conf", path, sizeof(path));
    FILE *f = xis_fopen_read(path, xis_check_usable);
    if (!f) {
        return;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *l = line;
        size_t len = strlen(l);
        while (len > 0 && (l[len - 1] == '\n' || l[len - 1] == '\r')) {
            l[--len] = '\0';
        }
        char *t = skip_ws(l);
        if (!*t || *t == '#') {
            continue;
        }
        char *cursor = t;
        char *tag = next_field(&cursor);
        if (!tag) {
            continue;
        }
        if (!strcmp(tag, "PANEL") && *n_panels < MAX_PANELS) {
            char *name = next_field(&cursor);
            char *output = next_field(&cursor);
            if (!name || !output) {
                continue;
            }
            PanelRec *r = &panels[(*n_panels)++];
            snprintf(r->name, sizeof(r->name), "%s", name);
            snprintf(r->output, sizeof(r->output), "%s", output);
            snprintf(r->options, sizeof(r->options), "%s", skip_ws(cursor));
        } else if (!strcmp(tag, "WIDGET") && *n_widgets < MAX_WIDGETS) {
            char *panel = next_field(&cursor);
            char *order = next_field(&cursor); /* positional only, see PROTOCOL.md */
            char *type = next_field(&cursor);
            if (!panel || !order || !type) {
                continue;
            }
            WidgetRec *r = &widgets[(*n_widgets)++];
            snprintf(r->panel, sizeof(r->panel), "%s", panel);
            snprintf(r->type, sizeof(r->type), "%s", type);
            snprintf(r->options, sizeof(r->options), "%s", skip_ws(cursor));
        } else if (!strcmp(tag, "THEME") && *n_themes < MAX_PANELS) {
            char *panel = next_field(&cursor);
            if (!panel) {
                continue;
            }
            ThemeRec *r = &themes[(*n_themes)++];
            snprintf(r->panel, sizeof(r->panel), "%s", panel);
            snprintf(r->options, sizeof(r->options), "%s", skip_ws(cursor));
        }
    }
    fclose(f);
}

/* Everything Salvar writes. Also what kiconf's pending-changes check
 * compares (panels_state()): the widget list and theme fields only ever
 * show the selected panel, the rest lives in g_shelf[]/g_themes[]. */
static void write_xispanel_conf(FILE *f)
{
    GtkTreeIter it;
    gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_panels_store), &it);
    while (valid) {
        gchar *name, *output, *opts;
        gtk_tree_model_get(GTK_TREE_MODEL(g_panels_store), &it,
                            COL_PANEL_NAME, &name, COL_PANEL_OUTPUT, &output, COL_PANEL_OPTIONS, &opts, -1);
        if (name && *name) {
            fprintf(f, "PANEL\t%s\t%s\t%s\n", name, output && *output ? output : "*", opts ? opts : "");
        }
        g_free(name);
        g_free(output);
        g_free(opts);
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_panels_store), &it);
    }

    /* g_widgets_store only ever holds the *selected* panel's widgets (see
     * the file doc comment above it) -- flush it to the shelf first so
     * this loop, which writes every panel's widgets from the shelf, sees
     * this panel's latest on-screen order too. */
    shelf_from_store(g_selected_panel);

    /* order is positional-only (see PROTOCOL.md -- layout order actually
     * comes from each WIDGET line's own position in the file, per panel),
     * so it's just each panel's 0-based count in shelf (== on-screen)
     * order, not edited directly anywhere in the UI. */
    valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_panels_store), &it);
    while (valid) {
        gchar *name;
        gtk_tree_model_get(GTK_TREE_MODEL(g_panels_store), &it, COL_PANEL_NAME, &name, -1);
        PanelShelf *sh = (name && *name) ? shelf_find(name) : NULL;
        if (sh) {
            for (int i = 0; i < sh->n_entries; i++) {
                if (sh->entries[i].type[0]) {
                    fprintf(f, "WIDGET\t%s\t%d\t%s\t%s\n", name, i, sh->entries[i].type, sh->entries[i].options);
                }
            }
        }
        g_free(name);
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_panels_store), &it);
    }

    /* Sync whatever's currently in the entry back into g_themes[] for the
     * selected panel first -- covers clicking Salvar without having
     * switched panel selection since the last edit, which is otherwise
     * the only case that wouldn't already be there (see
     * on_panel_selection_changed()). */
    if (g_selected_panel[0]) {
        ThemeRec *cur = theme_find_or_add(g_selected_panel);
        if (cur) {
            theme_opts_from_fields(cur->options, sizeof(cur->options));
        }
    }
    for (int i = 0; i < g_n_themes; i++) {
        if (g_themes[i].panel[0] && g_themes[i].options[0]) {
            fprintf(f, "THEME\t%s\t%s\n", g_themes[i].panel, g_themes[i].options);
        }
    }
}

static int save_xispanel_conf(void)
{
    char path[PATH_MAX];
    resolve_path("xispanel.conf", path, sizeof(path));
    char tmp[PATH_MAX + 8]; /* path + ".tmp" */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = xis_write_open(tmp, path);
    if (!f) {
        g_warning("kiconf: could not write '%s': %s", tmp, strerror(errno));
        return -1;
    }
    write_xispanel_conf(f);
    return xis_write_commit(f, tmp, path, xis_check_lines);
}

static char *panels_state(gpointer data)
{
    (void)data;
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) {
        return NULL;
    }
    write_xispanel_conf(f);
    if (g_tray_store) {
        GtkTreeIter it;
        gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_tray_store), &it);
        while (valid) {
            gboolean visible;
            gchar *key;
            gtk_tree_model_get(GTK_TREE_MODEL(g_tray_store), &it,
                               COL_TRAY_VISIBLE, &visible, COL_TRAY_KEY, &key, -1);
            fprintf(f, "TRAY\t%d\t%s\n", visible, key ? key : "");
            g_free(key);
            valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_tray_store), &it);
        }
    }
    fclose(f);
    return buf;
}

static void save_panels_cb(GtkWidget *widget, gpointer data)
{
    (void)data;
    if (save_xispanel_conf() == 0 && save_tray_conf() == 0) {
        kiconf_track_applied(widget);
    }
    xispanel_reload();
}

static void add_panel_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    open_panel_dialog(NULL);
}

static void remove_panel_cb(GtkWidget *widget, gpointer data)
{
    GtkTreeView *view = GTK_TREE_VIEW(data);
    (void)widget;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(view);
    GtkTreeIter it;
    if (gtk_tree_selection_get_selected(sel, NULL, &it)) {
        gtk_list_store_remove(g_panels_store, &it);
    }
}

/* Renaming a panel (editing its Nome cell) has to cascade to every widget
 * row and theme entry that still refers to the old name, or they'd
 * silently go orphaned -- invisible before this tab filtered the widgets
 * list by selected panel (an orphaned row still showed up in the old
 * flat, unfiltered list), but now such a row would simply vanish from
 * view instead. */
/* ---- per-widget-type option schemas --------------------------------------
 *
 * Every xispanel WIDGET line's options used to be one freeform "Opcoes"
 * text cell (space-separated key=value tokens, still how they're written
 * to xispanel.conf) because a schema form for 13 widget types looked like
 * too much for what this tab used to be -- same story kicomp's effects
 * had in tabs/effects.c, which already got this treatment; this is the
 * panels.c side of the same idea, independently implemented (not shared
 * code) because the two option grammars actually differ in ways worth
 * keeping separate rather than papering over: xispanel spells its
 * booleans "yes"/"no" (kicomp uses "1"/"0"), and a xispanel value may be
 * double-quoted to embed spaces (`cmd="xterm -e htop"`, see kv_get() in
 * xispanel.c) which kicomp's options never need.
 *
 * Every key below, and its default, is transcribed from
 * xispanel/PROTOCOL.md's own "WIDGET" reference (keep this table in sync
 * with it, not the other way around). A field's default is always spelled
 * out explicitly (never left as an implicit "just don't emit this key")
 * because every widget's own config parser was checked to treat an
 * explicitly-present default the same as the key being absent entirely
 * (kv_get_int()'s own `defval` parameter, or an early explicit struct
 * field init before the optional kv_get() override -- see e.g. spacer.c's
 * `fixed_size` or monitor.c's `mp->index`/`width_cfg`/`interval_ms`), so
 * writing every key on every OK does not change behavior. The one place
 * that isn't true is a handful of monitor's fields that gate a whole
 * feature on the key's mere *presence* (color/track_color/high_color/
 * high -- see monitor.c: `mp->has_color` etc. only ever becomes true
 * because the key was found at all) -- WT_COLOR_OPT and a plain optional
 * WT_STRING handle those: see the "skip empty (or ENUM's "none") values"
 * rule in open_widget_dialog() below, which is what makes leaving one of
 * those blank actually omit the key instead of writing a hollow default. */
typedef enum { WT_BOOL, WT_BOOL01, WT_INT, WT_STRING, WT_ENUM, WT_COLOR_OPT } WidgetFieldType;

typedef struct {
    const char *key;
    const char *label;
    WidgetFieldType type;
    const char *def;          /* default, as text */
    double min, max;          /* WT_INT only */
    const char *const *opts;  /* WT_ENUM only, NULL-terminated; "none" is the
                                 * magic "omit this key" value where used */
} WidgetField;

typedef struct {
    const char *name;
    const WidgetField *fields;
    int n_fields;
} WidgetSchema;

#define WF_BOOL(k, l, d) {k, l, WT_BOOL, d, 0, 0, NULL}
/* Same as WF_BOOL but spelled "0"/"1" on disk instead of "no"/"yes" --
 * PANEL's own tooltip_reuse is the one field in this whole schema table
 * that isn't a widget option (see PANEL_FIELDS below, kv_get_int()!=0 in
 * apply_panel_kv()), so it gets its own field type rather than forcing
 * every WT_BOOL consumer to know which spelling a given key uses. */
#define WF_BOOL01(k, l, d) {k, l, WT_BOOL01, d, 0, 0, NULL}
#define WF_INT(k, l, d, mn, mx) {k, l, WT_INT, d, mn, mx, NULL}
#define WF_STR(k, l, d) {k, l, WT_STRING, d, 0, 0, NULL}
#define WF_ENUM(k, l, d, o) {k, l, WT_ENUM, d, 0, 0, o}
#define WF_COLOR_OPT(k, l) {k, l, WT_COLOR_OPT, "", 0, 0, NULL}

static const char *const TASKLIST_MODE_OPTS[] = {"wide", "compact", NULL};
static const char *const RUNNING_INDICATOR_OPTS[] = {"none", "dot", "line", NULL};
static const char *const RUNNING_INDICATOR_SIDE_OPTS[] = {"near", "far", NULL};
static const char *const MONITOR_METRIC_OPTS[] = {"cpu", "ram", "swap", "gpu", "vram", "cpu_temp", "gpu_temp", NULL};
static const char *const MONITOR_STYLE_OPTS[] = {"text", "bar", "both", NULL};
static const char *const ORIENTATION_OPTS[] = {"vertical", "horizontal", NULL};
static const char *const WINCTL_SHOW_OPTS[] = {"maximized", "always", NULL};
static const char *const WINCTL_SIDE_OPTS[] = {"start", "end", NULL};
static const char *const WINCTL_FALLBACK_OPTS[] = {"none", "clock", "username", "os", "os_version", "text", NULL};
static const char *const NOTIF_CORNER_OPTS[] = {
    "bottom-right", "bottom-left", "bottom-center", "top-right", "top-left", "top-center", "center-left",
    "center-right", NULL,
};
static const char *const GLOBALMENU_MODE_OPTS[] = {"open", "closed", NULL};
static const char *const XISSERVE_POWER_BUTTONS_OPTS[] = {"icons", "text", NULL};

/* Panel-level THEME line's bg/fg/spacing, broken out into dedicated color
 * pickers + a spin button (xisconf.py parity). */
static const WidgetField THEME_BG_FIELD = WF_COLOR_OPT("bg", "Definir:");
static const WidgetField THEME_FG_FIELD = WF_COLOR_OPT("fg", "Definir:");
static const WidgetField THEME_SPACING_FIELD = WF_INT("spacing", "Espacamento entre widgets (px)", "4", 0, 64);
/* Every other THEME key PROTOCOL.md documents (see apply_theme_kv()/
 * config_scan_globals() in xispanel.c). A key whose value equals its
 * default is omitted on save -- all of these mean "unset" at their
 * default, and force_shape_corners=0 written on a later panel would even
 * override a 1 on an earlier one (first THEME line that has it wins).
 * h_color is a WF_STR, not WF_COLOR_OPT: GtkColorButton has no alpha, and
 * h_color is normally #RRGGBBAA. Keys not listed here survive untouched
 * in g_theme_unknown. */
static const WidgetField THEME_OTHER_FIELDS[] = {
    WF_STR("font", "Fonte (global)", ""),
    WF_STR("font_size", "Tamanho da fonte (px)", ""),
    WF_STR("icon_theme", "Tema de icones (global)", ""),
    WF_STR("h_color", "Cor de destaque", ""),
    WF_STR("theme", "Pasta de tema bitmap", ""),
    WF_BOOL01("force_shape_corners", "Cantos via XShape (global)", "0"),
};
#define N_THEME_OTHER ((int)(sizeof(THEME_OTHER_FIELDS) / sizeof(THEME_OTHER_FIELDS[0])))
static const char *const THEME_OTHER_TIPS[N_THEME_OTHER] = {
    N_("Familia da fonte, ex: Noto Sans. Vazio = sans-serif do Fontconfig. Vale pro xispanel inteiro: o primeiro painel que definir ganha."),
    N_("Tamanho do texto em pixels. Vazio = cada widget usa o seu."),
    N_("Nome do tema de icones, ex: breeze. Vale pro xispanel inteiro: o primeiro painel que definir ganha."),
    N_("Cor do destaque ao passar o mouse. Vazio = cor do texto translucida."),
    N_("Pasta com bg.png/btns.png (mesmo formato dos temas do kiwm). Vazio = so cores."),
    N_("Arredondar cantos com XShape mesmo com compositor. Vale pro xispanel inteiro: o primeiro painel que definir ganha."),
};
static GtkWidget *g_theme_other_widgets[N_THEME_OTHER];
/* THEME keys of the selected panel that no control above knows about. */
static char g_theme_unknown[512];

static const WidgetField SPACER_FIELDS[] = {
    WF_INT("size", "Tamanho fixo (px, 0 = elastico)", "0", 0, 2000),
};
static const WidgetField CLOCK_FIELDS[] = {
    WF_STR("format", "Formato (strftime)", "%H:%M"),
    WF_BOOL("capitalize", "Iniciar linhas com maiuscula", "yes"),
    WF_INT("font_size", "Tamanho da fonte (px, 0 = automatico)", "0", 0, 200),
    WF_STR("tz", "Fuso horario (vazio = do sistema)", ""),
    WF_STR("tooltip_tz", "Fusos extras na dica (separados por virgula)", ""),
    WF_STR("cmd", "Comando ao clicar", "xisserve"),
};
static const WidgetField TASKLIST_FIELDS[] = {
    WF_ENUM("mode", "Modo", "wide", TASKLIST_MODE_OPTS),
    WF_BOOL("show_desktop_badge", "Emblema de area de trabalho", "no"),
    WF_ENUM("running_indicator", "Indicador de janela aberta", "none", RUNNING_INDICATOR_OPTS),
    WF_INT("running_indicator_size", "Espessura/diametro do indicador (px)", "3", 1, 32),
    WF_ENUM("running_indicator_side", "Lado do indicador", "near", RUNNING_INDICATOR_SIDE_OPTS),
    WF_BOOL("same_desktop", "So a area de trabalho atual", "no"),
    WF_BOOL("same_output", "So esta tela", "no"),
    WF_BOOL("minimized_only", "So janelas minimizadas", "no"),
    WF_INT("icon_padding", "Espacamento do icone (px)", "0", 0, 64),
    WF_BOOL("show_thumbs", "Miniaturas na dica", "no"),
    /* WF_STR (not WF_INT): blank = "key omitted" = tooltip.c's own
     * 200x130 default for that axis -- same "skip empty" convention the
     * container widget's own padding= field uses. */
    WF_STR("thumb_w", "Largura maxima da miniatura (px; vazio = 200)", ""),
    WF_STR("thumb_h", "Altura maxima da miniatura (px; vazio = 130)", ""),
    /* Only decides what a thumbnail of a window that is *not on screen*
     * is made of: "yes" holds the window up for a live picture (kiwm's
     * _KIWM_HOLD_WINDOW), "no" draws the last one kicomp kept of it
     * (_KICOMP_STOWED_PIXMAP) -- which is the only thing that works for
     * an application that stops drawing while minimized. */
    WF_BOOL("live_thumbs", "Miniatura ao vivo de janela fora da tela", "no"),
    WF_BOOL("group", "Agrupar por aplicativo", "no"),
    WF_STR("pinned", "Apps fixados no inicio (wm_class1,wm_class2,...)", ""),
    WF_BOOL("fixed_first", "Bloco de fixados antes das janelas normais", "yes"),
    WF_BOOL("launch_feedback", "Animar icone fixado ao lancar", "no"),
    WF_INT("recent_max", "Itens recentes na lista do app (0 = ocultar)", "5", 0, 50),
    /* Sidecar file xispanel itself writes/maintains on every pin/unpin
     * (see tasklist_persist_pinned() in widgets/tasklist.c) -- shown here
     * mainly so it's visible and doesn't get silently discarded, not
     * because it's meant to be hand-typed; blank until the first "Fixar"
     * click sets it. */
    WF_STR("fixed_list", "Arquivo de apps fixados (gerado ao fixar o primeiro)", ""),
};
static const WidgetField PAGER_FIELDS[] = {
    WF_BOOL("same_output_only", "So as areas de trabalho desta tela", "yes"),
    WF_BOOL("show_windows", "Desenhar contorno das janelas", "no"),
};
static const WidgetField MONITOR_FIELDS[] = {
    WF_ENUM("metric", "Metrica", "cpu", MONITOR_METRIC_OPTS),
    WF_STR("index", "Indice (nucleo/placa/sensor; vazio = padrao)", ""),
    WF_ENUM("style", "Estilo", "text", MONITOR_STYLE_OPTS),
    WF_ENUM("orientation", "Orientacao da barra", "vertical", ORIENTATION_OPTS),
    WF_INT("width", "Largura (px, 0 = automatico)", "0", 0, 2000),
    WF_INT("interval", "Intervalo de atualizacao (ms)", "1000", 100, 60000),
    WF_COLOR_OPT("color", "Cor da barra"),
    WF_COLOR_OPT("track_color", "Cor do fundo da barra"),
    WF_COLOR_OPT("high_color", "Cor de alerta"),
    WF_STR("high", "Limiar de alerta (vazio = nunca muda de cor)", ""),
    WF_STR("label", "Rotulo", ""),
    WF_INT("font_size", "Tamanho da fonte (px, 0 = automatico)", "0", 0, 200),
    WF_STR("hwmon", "Chip hwmon (vazio = automatico)", ""),
};
static const WidgetField WINCTL_FIELDS[] = {
    WF_STR("buttons", "Botoes (lista separada por virgula)", "min,max,close"),
    WF_ENUM("show", "Mostrar botoes", "maximized", WINCTL_SHOW_OPTS),
    WF_ENUM("side", "Lado dos botoes", "end", WINCTL_SIDE_OPTS),
    WF_BOOL("same_desktop", "So a area de trabalho atual", "no"),
    WF_BOOL("same_output", "So esta tela", "no"),
    WF_STR("width", "Largura fixa (px ou NN%; vazio = automatica)", ""),
    WF_ENUM("fallback", "Conteudo quando nao aplicavel", "none", WINCTL_FALLBACK_OPTS),
    WF_STR("fallback_format", "Formato do relogio (se fallback=clock)", "%H:%M"),
    WF_STR("fallback_text", "Texto (se fallback=text)", ""),
    WF_BOOL("collapse_buttons", "Recolher botoes ate passar o mouse", "no"),
};
static const WidgetField TRAY_FIELDS[] = {
    WF_INT("icon_padding", "Espacamento dos icones (px)", "0", 0, 64),
    WF_INT("rows", "Linhas da grade de icones", "1", 1, 16),
};
static const WidgetField LAUNCHER_FIELDS[] = {
    WF_STR("icon", "Icone (caminho)", ""),
    WF_STR("name", "Nome (dica)", ""),
    WF_STR("cmd", "Comando (clique esquerdo)", ""),
    WF_STR("cmd_middle", "Comando (clique do meio)", ""),
    WF_STR("cmd_right", "Comando (clique direito)", ""),
    WF_STR("cmd_scroll_up", "Comando (rolar para cima)", ""),
    WF_STR("cmd_scroll_down", "Comando (rolar para baixo)", ""),
    WF_STR("cmd_icon", "Comando que informa o icone (nome ou caminho)", ""),
    WF_STR("cmd_text", "Comando que informa o texto ao lado do icone", ""),
    WF_STR("cmd_tooltip", "Comando que informa a dica", ""),
    WF_INT("interval", "Intervalo dos comandos acima (ms)", "5000", 500, 3600000),
};
static const WidgetField VOLUME_FIELDS[] = {
    WF_INT("step", "Passo do volume (%)", "5", 1, 50),
    WF_STR("cmd", "Comando ao clicar (xisserve)", ""),
    WF_STR("cmd_edit", "Comando (clique direito)", "pavucontrol"),
};
static const WidgetField ENERGY_FIELDS[] = {
    WF_STR("cmd", "Comando ao clicar (xisserve)", ""),
    WF_INT("interval", "Intervalo de leitura da bateria (ms)", "10000", 1000, 300000),
};
static const WidgetField XISGUARD_FIELDS[] = {
    WF_STR("cmd", "Comando ao clicar (xisserve)", ""),
};
static const WidgetField NETWORK_FIELDS[] = {
    WF_STR("cmd", "Comando ao clicar (xisserve)", ""),
};
static const WidgetField STORAGE_FIELDS[] = {
    WF_STR("cmd", "Comando ao clicar (xisserve)", ""),
};
static const WidgetField CLIPBOARD_FIELDS[] = {
    WF_STR("cmd", "Comando ao clicar (xisserve)", ""),
    WF_BOOL("for_active", "Abrir filtrado pelo app da janela ativa", "no"),
};
static const WidgetField LOCKKEYS_FIELDS[] = {
    WF_STR("keys", "Teclas mostradas (caps,num)", "caps,num"),
    WF_STR("urgent", "Teclas que sobem pra barra via inline=urgent (caps,num ou none)", "caps"),
    WF_INT("interval", "Intervalo de leitura (ms)", "250", 50, 5000),
};
static const WidgetField NOTIF_FIELDS[] = {
    WF_ENUM("corner", "Canto dos alertas (toast)", "bottom-right", NOTIF_CORNER_OPTS),
    WF_INT("timeout", "Duracao do alerta (ms)", "5000", 500, 60000),
    WF_STR("cmd", "Comando ao clicar", ""),
};
static const WidgetField GLOBALMENU_FIELDS[] = {
    WF_ENUM("mode", "Modo", "closed", GLOBALMENU_MODE_OPTS),
    WF_BOOL("keep", "Manter o icone/espaco sem menu", "no"),
    WF_BOOL("same_desktop", "So a area de trabalho atual", "no"),
    WF_BOOL("same_output", "So esta tela", "no"),
    WF_BOOL("focused_only", "So com foco real do teclado", "no"),
    WF_STR("hotkey", "Atalho global (opcional)", ""),
};
static const WidgetField FOLDER_FIELDS[] = {
    WF_STR("path", "Pasta", ""),
    WF_STR("icon", "Icone (caminho; vazio = tema)", ""),
    WF_STR("name", "Nome (dica)", ""),
    WF_STR("hotkey", "Atalho global (opcional)", ""),
};
static const WidgetField XISSERVE_FIELDS[] = {
    WF_STR("cmd", "Comando (binario)", "xisserve"),
    WF_STR("icon", "Icone (caminho)", ""),
    WF_STR("name", "Nome (dica)", "Applications"),
    WF_STR("hotkey", "Atalho global (opcional)", ""),
    WF_ENUM("power_buttons", "Botoes de energia/sessao no lancador", "icons", XISSERVE_POWER_BUTTONS_OPTS),
};
/* name= is the mode=container PANEL this chevron opens -- the popup's
 * own widgets are edited by selecting *that* panel in the Paineis list,
 * same as any other panel's. */
static const WidgetField CONTAINER_FIELDS[] = {
    WF_STR("name", "Painel container que abre (nome)", ""),
    WF_STR("icon", "Icone (caminho; vazio = setinha)", ""),
    WF_STR("hotkey", "Atalho global (opcional)", ""),
    /* WF_STR (not WF_INT): blank means "key omitted", which is what tells
     * xispanel to fall back to the popup panel's own THEME spacing=
     * instead of forcing 0px -- see the WT_STRING "skip empty" rule the
     * OK handler below already applies, same convention width= (winctl)
     * and every other optional numeric-as-text key here uses. */
    WF_STR("padding", "Espacamento entre widgets dentro (px; vazio = espacamento do painel)", ""),
};

/* Extra row every widget gets while it sits *inside* a container panel
 * (see is_container_panel()): inline=no|urgent|yes, whether it also/only
 * shows on the owner bar -- see xispanel/PROTOCOL.md's "Container
 * popups". Not a per-type schema field since it's the panel it's on,
 * not the type, that decides whether the key means anything. */
static const char *const INLINE_OPTS[] = {"no", "urgent", "yes", NULL};
static const WidgetField CONTAINER_INLINE_FIELD =
    WF_ENUM("inline", "Mostrar no painel dono (inline)", "no", INLINE_OPTS);

#define WSCHEMA(n, f) {n, f, (int)(sizeof(f) / sizeof(f[0]))}
static const WidgetSchema WIDGET_SCHEMAS[] = {
    WSCHEMA("spacer", SPACER_FIELDS),
    WSCHEMA("clock", CLOCK_FIELDS),
    WSCHEMA("tasklist", TASKLIST_FIELDS),
    WSCHEMA("pager", PAGER_FIELDS),
    WSCHEMA("monitor", MONITOR_FIELDS),
    WSCHEMA("winctl", WINCTL_FIELDS),
    WSCHEMA("tray", TRAY_FIELDS),
    WSCHEMA("launcher", LAUNCHER_FIELDS),
    WSCHEMA("volume", VOLUME_FIELDS),
    WSCHEMA("energy", ENERGY_FIELDS),
    WSCHEMA("network", NETWORK_FIELDS),
    WSCHEMA("storage", STORAGE_FIELDS),
    WSCHEMA("clipboard", CLIPBOARD_FIELDS),
    WSCHEMA("lockkeys", LOCKKEYS_FIELDS),
    WSCHEMA("notif", NOTIF_FIELDS),
    WSCHEMA("globalmenu", GLOBALMENU_FIELDS),
    WSCHEMA("folder", FOLDER_FIELDS),
    WSCHEMA("xisserve", XISSERVE_FIELDS),
    WSCHEMA("container", CONTAINER_FIELDS),
    WSCHEMA("xisguard", XISGUARD_FIELDS),
};
#undef WSCHEMA
#define N_WIDGET_SCHEMAS ((int)(sizeof(WIDGET_SCHEMAS) / sizeof(WIDGET_SCHEMAS[0])))
#define WIDGET_MAX_FIELDS 21 /* tasklist has the most, at 20, plus the inline row */

static const char *const WIDGET_TYPE_NAMES[] = {
    "spacer", "clock", "tasklist", "pager", "monitor", "winctl", "tray", "launcher",
    "volume", "energy", "network", "storage", "clipboard", "lockkeys", "notif", "globalmenu", "folder", "xisserve",
    "xisguard", "container",
    NULL,
};
/* The only types xispanel accepts on a mode=container panel (its
 * `embeddable` PanelWidgetOps flag -- keep in sync with the widget files
 * under xispanel/widgets/). Deliberately no `container`: they don't nest. */
static const char *const EMBEDDABLE_TYPE_NAMES[] = {
    "monitor", "tray", "launcher", "volume", "energy", "network", "storage", "clipboard", "lockkeys", "notif", "folder", "xisguard", NULL,
};


/* The built-in tables above plus whatever xispanel widget modules are
 * installed (<type>.so with a <type>.widget beside it, see ../widgetmods.h),
 * assembled once on first use: what the "Adicionar widget" dialog lists,
 * which fields each type shows, and which types a container accepts. */
static WidgetSchema *g_schemas;
static int g_n_schemas;
static const char **g_type_names;
static const char **g_embeddable_names;

static void widget_registry_init(void)
{
    if (g_schemas) {
        return;
    }
    int n_types = 0, n_embeddable = 0, n_mods = 0;
    while (WIDGET_TYPE_NAMES[n_types]) {
        n_types++;
    }
    while (EMBEDDABLE_TYPE_NAMES[n_embeddable]) {
        n_embeddable++;
    }
    KiconfWidgetMod **mods = widgetmods_scan(WIDGET_TYPE_NAMES, &n_mods);

    g_schemas = g_new0(WidgetSchema, N_WIDGET_SCHEMAS + n_mods);
    memcpy(g_schemas, WIDGET_SCHEMAS, sizeof(WIDGET_SCHEMAS));
    g_n_schemas = N_WIDGET_SCHEMAS;
    g_type_names = g_new0(const char *, n_types + n_mods + 1);
    memcpy(g_type_names, WIDGET_TYPE_NAMES, n_types * sizeof(char *));
    g_embeddable_names = g_new0(const char *, n_embeddable + n_mods + 1);
    memcpy(g_embeddable_names, EMBEDDABLE_TYPE_NAMES, n_embeddable * sizeof(char *));

    for (int i = 0; i < n_mods; i++) {
        const KiconfWidgetMod *m = mods[i];
        WidgetField *fields = g_new0(WidgetField, m->n_fields > 0 ? m->n_fields : 1);
        for (int j = 0; j < m->n_fields; j++) {
            const KiconfWidgetModField *mf = &m->fields[j];
            fields[j].key = mf->key;
            fields[j].label = mf->label;
            fields[j].type = mf->type == KWM_INT ? WT_INT : mf->type == KWM_BOOL ? WT_BOOL
                             : mf->type == KWM_ENUM ? WT_ENUM : WT_STRING;
            fields[j].def = mf->def;
            fields[j].min = mf->min;
            fields[j].max = mf->max;
            fields[j].opts = (const char *const *)mf->opts;
        }
        g_schemas[g_n_schemas].name = m->type;
        g_schemas[g_n_schemas].fields = fields;
        g_schemas[g_n_schemas].n_fields = m->n_fields;
        g_n_schemas++;
        g_type_names[n_types++] = m->type;
        if (m->embeddable) {
            g_embeddable_names[n_embeddable++] = m->type;
        }
    }
}

static const WidgetSchema *find_widget_schema(const char *name)
{
    widget_registry_init();
    for (int i = 0; i < g_n_schemas; i++) {
        if (!strcmp(g_schemas[i].name, name)) {
            return &g_schemas[i];
        }
    }
    return NULL;
}

/* xispanel's own key=value grammar (see kv_get() in xispanel.c): space-
 * separated tokens, a value may be wrapped in double quotes to embed
 * spaces (no escaping inside them). This mirrors that exactly, unlike a
 * plain strtok_r(" ") which would shred `cmd="xterm -e htop"` into three
 * bogus tokens. */
#define MAX_WOPT_TOKENS 32
typedef struct {
    char key[32];
    char val[256];
} WOptToken;

static int parse_wopts_tokens(const char *opts, WOptToken *toks, int max)
{
    if (!opts) {
        return 0;
    }
    int n = 0;
    const char *p = opts;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *tok_start = p;
        int in_quotes = 0;
        while (*p && (in_quotes || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_quotes = !in_quotes;
            }
            p++;
        }
        size_t tok_len = (size_t)(p - tok_start);
        const char *eq = memchr(tok_start, '=', tok_len);
        if (!eq) {
            continue;
        }
        size_t keylen = (size_t)(eq - tok_start);
        if (keylen >= sizeof(toks[n].key)) {
            keylen = sizeof(toks[n].key) - 1;
        }
        memcpy(toks[n].key, tok_start, keylen);
        toks[n].key[keylen] = '\0';

        const char *val_start = eq + 1;
        size_t vlen = tok_len - keylen - 1;
        if (vlen >= 2 && val_start[0] == '"' && val_start[vlen - 1] == '"') {
            val_start++;
            vlen -= 2;
        }
        if (vlen >= sizeof(toks[n].val)) {
            vlen = sizeof(toks[n].val) - 1;
        }
        memcpy(toks[n].val, val_start, vlen);
        toks[n].val[vlen] = '\0';
        n++;
    }
    return n;
}

static const char *wopts_tokens_find(const WOptToken *toks, int n, const char *key)
{
    for (int i = 0; i < n; i++) {
        if (!strcmp(toks[i].key, key)) {
            return toks[i].val;
        }
    }
    return NULL;
}

/* Appends "key=value" (quoting value if it contains whitespace, the same
 * convention kv_get() unwraps) to a space-separated options string. */
static void wopts_append(char *opts, size_t optssz, const char *key, const char *val)
{
    size_t len = strlen(opts);
    int needs_quotes = strpbrk(val, " \t") != NULL;
    int would_add = (int)strlen(key) + 1 + (int)strlen(val) + (needs_quotes ? 2 : 0) + (len ? 1 : 0);
    if (len + (size_t)would_add >= optssz) {
        return;
    }
    if (len) {
        opts[len++] = ' ';
    }
    len += (size_t)snprintf(opts + len, optssz - len, "%s=", key);
    if (needs_quotes) {
        snprintf(opts + len, optssz - len, "\"%s\"", val);
    } else {
        snprintf(opts + len, optssz - len, "%s", val);
    }
}

/* 1 if the PANEL row named `panel` in g_panels_store has mode=container
 * -- decides which type list and which extra fields the widget dialog
 * shows for the selected panel's widgets. */
static int is_container_panel(const char *panel)
{
    if (!panel || !panel[0]) {
        return 0;
    }
    int result = 0;
    GtkTreeIter it;
    gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_panels_store), &it);
    while (valid && !result) {
        gchar *name, *opts;
        gtk_tree_model_get(GTK_TREE_MODEL(g_panels_store), &it, COL_PANEL_NAME, &name, COL_PANEL_OPTIONS, &opts, -1);
        if (name && !strcmp(name, panel)) {
            WOptToken toks[MAX_WOPT_TOKENS];
            int n = parse_wopts_tokens(opts, toks, MAX_WOPT_TOKENS);
            const char *mode = wopts_tokens_find(toks, n, "mode");
            result = mode && !strcmp(mode, "container");
        }
        g_free(name);
        g_free(opts);
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_panels_store), &it);
    }
    return result;
}

static GtkWidget *build_widget_field(const WidgetField *f, const char *val)
{
    if (!val) {
        val = f->def;
    }
    switch (f->type) {
    case WT_BOOL: {
        GtkWidget *w = gtk_check_button_new();
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w), !strcmp(val, "yes"));
        return w;
    }
    case WT_BOOL01: {
        GtkWidget *w = gtk_check_button_new();
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w), !strcmp(val, "1"));
        return w;
    }
    case WT_INT: {
        GtkWidget *w = gtk_spin_button_new_with_range(f->min, f->max, 1);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(w), atoi(val));
        return w;
    }
    case WT_STRING: {
        GtkWidget *w = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(w), val);
        return w;
    }
    case WT_ENUM:
        return make_options_combo(f->opts, val);
    case WT_COLOR_OPT: {
        /* An hbox(checkbox, color button): unchecked means this key is
         * omitted entirely on OK (see the has_color/has_track/
         * has_high_color gate these three monitor fields have -- any
         * *present* value turns the feature on, so "leave it off" can
         * only be represented by not writing the key at all, not by any
         * particular color). Checked and pre-filled when the existing
         * value actually parses as a color; unchecked (defaulting to
         * black, irrelevant while unchecked) otherwise. */
        GtkWidget *box = gtk_hbox_new(FALSE, 4);
        GtkWidget *chk = gtk_check_button_new_with_label(_("Definir:"));
        char hex6[8] = "#000000";
        gboolean has_val = val[0] != '\0';
        if (has_val) {
            size_t n = strlen(val);
            if (n > 7) {
                n = 7;
            }
            memcpy(hex6, val, n);
            hex6[n] = '\0';
        }
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk), has_val);
        GtkWidget *btn = make_color_button(hex6);
        a11y_name(btn, _(f->label));
        gtk_widget_set_sensitive(btn, has_val);
        g_signal_connect_swapped(chk, "toggled", G_CALLBACK(gtk_widget_set_sensitive), btn);
        g_object_set_data(G_OBJECT(box), "chk", chk);
        g_object_set_data(G_OBJECT(box), "btn", btn);
        gtk_box_pack_start(GTK_BOX(box), chk, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), btn, FALSE, FALSE, 0);
        return box;
    }
    }
    return gtk_label_new(_("?"));
}

/* Inverse of build_widget_field(): reads the widget's current state back
 * into text. An empty `out` (WT_STRING left blank, or WT_COLOR_OPT
 * unchecked) or ENUM's magic "none" tells the caller to omit the key
 * entirely -- see open_widget_dialog()'s OK handling. */
static void widget_field_value(const WidgetField *f, GtkWidget *w, char *out, size_t outsz)
{
    switch (f->type) {
    case WT_BOOL:
        snprintf(out, outsz, "%s", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(w)) ? "yes" : "no");
        break;
    case WT_BOOL01:
        snprintf(out, outsz, "%s", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(w)) ? "1" : "0");
        break;
    case WT_INT:
        /* a number still being typed: clicking another panel must not drop it */
        gtk_spin_button_update(GTK_SPIN_BUTTON(w));
        snprintf(out, outsz, "%d", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(w)));
        break;
    case WT_STRING:
        snprintf(out, outsz, "%s", gtk_entry_get_text(GTK_ENTRY(w)));
        break;
    case WT_ENUM:
        snprintf(out, outsz, "%s", combo_text(w, f->opts));
        break;
    case WT_COLOR_OPT: {
        GtkWidget *chk = GTK_WIDGET(g_object_get_data(G_OBJECT(w), "chk"));
        GtkWidget *btn = GTK_WIDGET(g_object_get_data(G_OBJECT(w), "btn"));
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(chk))) {
            color_button_hex(btn, out, outsz);
        } else {
            out[0] = '\0';
        }
        break;
    }
    }
}

/* Rebuilds `*cur` (a WT_COLOR_OPT hbox previously returned by
 * build_widget_field(), or NULL the first time) inside `box`, the same
 * "destroy and recreate" approach rebuild_widget_fields() uses for the
 * widget-options dialog -- this file has no API to just re-value one of
 * these widgets in place. */
static void theme_rebuild_color_field(GtkWidget *box, GtkWidget **cur, const WidgetField *f, const char *val)
{
    if (*cur) {
        gtk_widget_destroy(*cur);
    }
    *cur = build_widget_field(f, val);
    gtk_box_pack_start(GTK_BOX(box), *cur, TRUE, TRUE, 0);
    gtk_widget_show_all(*cur);
}

static int theme_key_has_control(const char *key)
{
    if (!strcmp(key, "bg") || !strcmp(key, "fg") || !strcmp(key, "spacing")) {
        return 1;
    }
    for (int i = 0; i < N_THEME_OTHER; i++) {
        if (!strcmp(key, THEME_OTHER_FIELDS[i].key)) {
            return 1;
        }
    }
    return 0;
}

/* Loads every THEME control from `opts` (a panel's ThemeRec.options, or
 * "" for none), keeping keys none of them shows in g_theme_unknown --
 * called on every panel switch and when first building the tab. */
static void sync_theme_fields_from_opts(const char *opts)
{
    WOptToken toks[MAX_WOPT_TOKENS];
    int n = parse_wopts_tokens(opts, toks, MAX_WOPT_TOKENS);
    theme_rebuild_color_field(g_theme_bg_box, &g_theme_bg_field, &THEME_BG_FIELD, wopts_tokens_find(toks, n, "bg"));
    theme_rebuild_color_field(g_theme_fg_box, &g_theme_fg_field, &THEME_FG_FIELD, wopts_tokens_find(toks, n, "fg"));
    const char *spacing = wopts_tokens_find(toks, n, "spacing");
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_theme_spacing_spin), spacing ? atoi(spacing) : 4);

    for (int i = 0; i < N_THEME_OTHER && g_theme_other_widgets[0]; i++) {
        const WidgetField *f = &THEME_OTHER_FIELDS[i];
        const char *val = wopts_tokens_find(toks, n, f->key);
        if (!val) {
            val = f->def;
        }
        if (f->type == WT_BOOL01) {
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_theme_other_widgets[i]), atoi(val) != 0);
        } else {
            gtk_entry_set_text(GTK_ENTRY(g_theme_other_widgets[i]), val);
        }
    }

    g_theme_unknown[0] = '\0';
    for (int i = 0; i < n; i++) {
        if (!theme_key_has_control(toks[i].key)) {
            wopts_append(g_theme_unknown, sizeof(g_theme_unknown), toks[i].key, toks[i].val);
        }
    }
}

/* Inverse of sync_theme_fields_from_opts(): rebuilds a full THEME options
 * string from every control plus g_theme_unknown. */
static void theme_opts_from_fields(char *out, size_t outsz)
{
    out[0] = '\0';
    char valbuf[256];
    widget_field_value(&THEME_BG_FIELD, g_theme_bg_field, valbuf, sizeof(valbuf));
    if (valbuf[0]) {
        wopts_append(out, outsz, "bg", valbuf);
    }
    widget_field_value(&THEME_FG_FIELD, g_theme_fg_field, valbuf, sizeof(valbuf));
    if (valbuf[0]) {
        wopts_append(out, outsz, "fg", valbuf);
    }
    gtk_spin_button_update(GTK_SPIN_BUTTON(g_theme_spacing_spin));
    snprintf(valbuf, sizeof(valbuf), "%d", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(g_theme_spacing_spin)));
    wopts_append(out, outsz, "spacing", valbuf);

    for (int i = 0; i < N_THEME_OTHER && g_theme_other_widgets[0]; i++) {
        const WidgetField *f = &THEME_OTHER_FIELDS[i];
        widget_field_value(f, g_theme_other_widgets[i], valbuf, sizeof(valbuf));
        g_strstrip(valbuf);
        if (valbuf[0] && strcmp(valbuf, f->def) != 0) {
            wopts_append(out, outsz, f->key, valbuf);
        }
    }

    size_t len = strlen(out);
    if (g_theme_unknown[0] && len + strlen(g_theme_unknown) + 2 < outsz) {
        snprintf(out + len, outsz - len, "%s%s", len ? " " : "", g_theme_unknown);
    }
}

/* "Adicionar/editar widget" dialog state -- see open_widget_dialog(). */
typedef struct {
    GtkWidget *type_combo;
    GtkWidget *fields_box;
    GtkWidget *field_widgets[WIDGET_MAX_FIELDS];
    const WidgetSchema *schema;
    int in_container;         /* editing a widget of a mode=container panel */
    GtkWidget *inline_widget; /* the CONTAINER_INLINE_FIELD row, when in_container */
} WidgetDialogState;

static void rebuild_widget_fields(WidgetDialogState *st, const WOptToken *toks, int n_toks)
{
    GList *kids = gtk_container_get_children(GTK_CONTAINER(st->fields_box));
    for (GList *l = kids; l; l = l->next) {
        gtk_widget_destroy(GTK_WIDGET(l->data));
    }
    g_list_free(kids);

    gchar *name = gtk_combo_box_get_active_text(GTK_COMBO_BOX(st->type_combo));
    st->schema = name ? find_widget_schema(name) : NULL;
    if (!st->schema) {
        st->schema = &g_schemas[0];
    }
    g_free(name);

    int n_rows = st->schema->n_fields + (st->in_container ? 1 : 0);
    GtkWidget *table = gtk_table_new(n_rows > 0 ? n_rows : 1, 2, FALSE);
    for (int i = 0; i < st->schema->n_fields; i++) {
        const WidgetField *f = &st->schema->fields[i];
        const char *val = n_toks > 0 ? wopts_tokens_find(toks, n_toks, f->key) : NULL;
        st->field_widgets[i] = build_widget_field(f, val);
        labeled_row(table, i, _(f->label), st->field_widgets[i]);
    }
    st->inline_widget = NULL;
    if (st->in_container) {
        const WidgetField *f = &CONTAINER_INLINE_FIELD;
        const char *val = n_toks > 0 ? wopts_tokens_find(toks, n_toks, f->key) : NULL;
        st->inline_widget = build_widget_field(f, val);
        labeled_row(table, st->schema->n_fields, _(f->label), st->inline_widget);
    }
    gtk_box_pack_start(GTK_BOX(st->fields_box), table, FALSE, FALSE, 0);
    gtk_widget_show_all(st->fields_box);
}

/* Switching the type combo mid-dialog always rebuilds at defaults, same
 * reasoning as effects.c's on_effect_combo_changed(): the old row's
 * values belonged to a different widget type, and reusing them for a
 * same-named-by-coincidence key (e.g. "cmd" means something different on
 * every widget that has one) would be more surprising than starting
 * clean. */
static void on_widget_type_changed(GtkWidget *combo, gpointer data)
{
    (void)combo;
    rebuild_widget_fields((WidgetDialogState *)data, NULL, 0);
}

/* Shared by "Adicionar widget" (iter == NULL, appends a new row on OK) and
 * double-clicking/activating an existing row (iter != NULL, updates that
 * row in place) -- see add_widget_cb()/widget_row_activated(). `iter`, if
 * given, is always a g_widgets_store iter (already converted from the
 * filtered view's own coordinates by the caller). */
static void open_widget_dialog(GtkTreeIter *iter)
{
    gchar *cur_type = NULL, *cur_opts = NULL;
    if (iter) {
        gtk_tree_model_get(GTK_TREE_MODEL(g_widgets_store), iter, COL_WIDGET_TYPE, &cur_type, COL_WIDGET_OPTIONS,
                            &cur_opts, -1);
    }
    /* A container panel only takes embeddable types (xispanel logs and
     * drops anything else), so don't even offer the rest there. */
    int in_container = is_container_panel(g_selected_panel);
    widget_registry_init();
    const char *const *type_names = (const char *const *)(in_container ? g_embeddable_names : g_type_names);
    const char *initial_type = (cur_type && find_widget_schema(cur_type)) ? cur_type : type_names[0];

    WOptToken toks[MAX_WOPT_TOKENS];
    int n_toks = parse_wopts_tokens(cur_opts, toks, MAX_WOPT_TOKENS);

    WidgetDialogState st;
    memset(&st, 0, sizeof(st));
    st.in_container = in_container;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(iter ? _("Editar widget") : _("Adicionar widget"), NULL,
                                                     GTK_DIALOG_MODAL, _("_Cancelar"), GTK_RESPONSE_CANCEL,
                                                     _("_OK"), GTK_RESPONSE_OK, NULL);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 440, 380);
    GtkWidget *content_area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *outer = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 8);
    gtk_box_pack_start(GTK_BOX(content_area), outer, TRUE, TRUE, 0);

    GtkWidget *top_table = gtk_table_new(1, 2, FALSE);
    st.type_combo = make_options_combo(type_names, initial_type);
    labeled_row(top_table, 0, _("Tipo de widget:"), st.type_combo);
    gtk_box_pack_start(GTK_BOX(outer), top_table, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(outer), gtk_hseparator_new(), FALSE, FALSE, 0);

    GtkWidget *fields_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fields_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    st.fields_box = gtk_vbox_new(FALSE, 4);
    gtk_scrolled_window_add_with_viewport(GTK_SCROLLED_WINDOW(fields_scroll), st.fields_box);
    gtk_box_pack_start(GTK_BOX(outer), fields_scroll, TRUE, TRUE, 0);

    rebuild_widget_fields(&st, toks, n_toks);
    g_signal_connect(st.type_combo, "changed", G_CALLBACK(on_widget_type_changed), &st);

    gtk_widget_show_all(dialog);
    gint resp = gtk_dialog_run(GTK_DIALOG(dialog));
    if (resp == GTK_RESPONSE_OK) {
        char opts[512] = "";
        for (int i = 0; i < st.schema->n_fields; i++) {
            char valbuf[256];
            widget_field_value(&st.schema->fields[i], st.field_widgets[i], valbuf, sizeof(valbuf));
            /* Skip an empty value (WT_STRING left blank, WT_COLOR_OPT
             * unchecked) or ENUM's magic "none" -- both mean "omit this
             * key", see the file doc comment above WT_COLOR_OPT. */
            if (valbuf[0] && strcmp(valbuf, "none") != 0) {
                wopts_append(opts, sizeof(opts), st.schema->fields[i].key, valbuf);
            }
        }
        if (st.inline_widget) {
            char valbuf[256];
            widget_field_value(&CONTAINER_INLINE_FIELD, st.inline_widget, valbuf, sizeof(valbuf));
            if (valbuf[0] && strcmp(valbuf, "no") != 0) { /* "no" is xispanel's default: omit */
                wopts_append(opts, sizeof(opts), CONTAINER_INLINE_FIELD.key, valbuf);
            }
        }
        gchar *type = gtk_combo_box_get_active_text(GTK_COMBO_BOX(st.type_combo));

        /* Carry over any key from the widget's original options that
         * isn't one of the form fields just written above -- e.g.
         * tasklist's own `pinned=`/`fixed_first=`/`recent_max=`/
         * `launch_feedback*=`, or a key this schema table simply hasn't
         * caught up with yet. Without this, opts above is built from
         * *only* the schema fields, so anything else the widget's config
         * line carried (including state the widget itself writes back,
         * like tasklist's fixed_list= sidecar -- see its own field above)
         * would silently vanish the moment this dialog's OK is clicked,
         * even though nothing about it was ever shown or touched here.
         * Skipped when the type was changed: a key from the *previous*
         * type's options is meaningless (and potentially misleading) on
         * the new one. */
        if (cur_type && type && !strcmp(cur_type, type)) {
            for (int i = 0; i < n_toks; i++) {
                int known = st.inline_widget && !strcmp(CONTAINER_INLINE_FIELD.key, toks[i].key);
                for (int j = 0; !known && j < st.schema->n_fields; j++) {
                    known = !strcmp(st.schema->fields[j].key, toks[i].key);
                }
                if (!known) {
                    wopts_append(opts, sizeof(opts), toks[i].key, toks[i].val);
                }
            }
        }

        GtkTreeIter target;
        if (iter) {
            target = *iter;
        } else {
            gtk_list_store_append(g_widgets_store, &target);
        }
        gtk_list_store_set(g_widgets_store, &target, COL_WIDGET_TYPE, type, COL_WIDGET_OPTIONS, opts, -1);
        g_free(type);
    }

    gtk_widget_destroy(dialog);
    g_free(cur_type);
    g_free(cur_opts);
}

/* Renaming a panel (editing its Nome cell) only has to update the shelf
 * and theme entries that still refer to the old name now -- g_widgets_store
 * itself carries no panel reference any more (it's always just "whatever
 * the selected panel's widgets are"), so a plain rename doesn't touch it
 * at all, unlike before this tab kept every panel's widgets in one shared
 * store. */
static void rename_panel_everywhere(const char *old_name, const char *new_name)
{
    if (!old_name[0] || !strcmp(old_name, new_name)) {
        return;
    }
    PanelShelf *sh = shelf_find(old_name);
    if (sh) {
        snprintf(sh->panel, sizeof(sh->panel), "%s", new_name);
    }
    ThemeRec *th = theme_find(old_name);
    if (th) {
        snprintf(th->panel, sizeof(th->panel), "%s", new_name);
    }
    if (!strcmp(g_selected_panel, old_name)) {
        snprintf(g_selected_panel, sizeof(g_selected_panel), "%s", new_name);
    }
}

/* ---- "Adicionar/editar painel" dialog -- same idea as the widget
 * dialog above, just simpler: PANEL has one fixed schema (no per-type
 * selector to switch/rebuild), plus a name field and an output picker
 * ahead of it. Every key here is always written on OK (never omitted
 * the way a blank WT_STRING/WT_COLOR_OPT is for widgets) -- none of
 * these fields have "presence alone" semantics, and every default below
 * is transcribed from alloc_panel()'s own field inits (see PROTOCOL.md's
 * "PANEL" reference, kept in sync with that, not the other way around),
 * so writing them all is exactly the same as leaving them unset. */
static const char *const PANEL_EDGE_OPTS[] = {"top", "bottom", "left", "right", NULL};
static const char *const PANEL_ALIGN_OPTS[] = {"center", "start", "end", NULL};
static const char *const PANEL_MODE_OPTS[] = {"dock", "overlay", "autohide", "container", NULL};
static const char *const PANEL_LAYOUT_OPTS[] = {"row", "grid", NULL};
static const char *const PANEL_ROTATE_OPTS[] = {"0", "90", "180", "270", NULL};

static const WidgetField PANEL_FIELDS[] = {
    WF_ENUM("edge", "Borda", "top", PANEL_EDGE_OPTS),
    WF_INT("pct", "Percentual da borda ocupado (1-100)", "100", 1, 100),
    WF_INT("min_pct", "Percentual minimo (0 = tamanho fixo; abaixo de pct = autoredimensionavel)", "0", 0, 100),
    WF_BOOL01("max_when_maximized", "Manter no tamanho maximo com janela maximizada (so com min_pct)", "0"),
    WF_ENUM("align", "Alinhamento na borda (start = esquerda/topo)", "center", PANEL_ALIGN_OPTS),
    WF_INT("thickness", "Espessura (px)", "32", 4, 500),
    WF_BOOL01("follow_wm_gap", "Flutuar com o espacamento do kiwm", "0"),
    WF_ENUM("mode", "Modo (container = popup de um widget container)", "dock", PANEL_MODE_OPTS),
    WF_ENUM("layout", "Disposicao (so mode=container)", "row", PANEL_LAYOUT_OPTS),
    WF_ENUM("rotate", "Rotacao do conteudo (graus)", "0", PANEL_ROTATE_OPTS),
    WF_INT("tooltip_delay", "Atraso pra abrir dica (ms)", "500", 0, 10000),
    WF_INT("tooltip_close_delay", "Atraso pra fechar dica (ms)", "300", 0, 10000),
    WF_BOOL01("tooltip_reuse", "Reaproveitar janela da dica entre widgets", "1"),
    WF_INT("padding_extra", "Espacamento extra da dica (px)", "0", 0, 100),
};
#define N_PANEL_FIELDS ((int)(sizeof(PANEL_FIELDS) / sizeof(PANEL_FIELDS[0])))

/* Keys this dialog has no field for (square_when_maximized=, focus_key=,
 * anything hand-added) are copied over from the row's old options as-is,
 * instead of being dropped by an edit that never showed them. */
static void keep_unlisted_panel_keys(char *opts, size_t optssz, const char *old)
{
    const char *p = old ? old : "";
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *start = p;
        int quoted = 0;
        while (*p && (quoted || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                quoted = !quoted;
            }
            p++;
        }
        size_t toklen = (size_t)(p - start);
        const char *eq = memchr(start, '=', toklen);
        if (!eq) {
            continue;
        }
        size_t keylen = (size_t)(eq - start);
        int listed = 0;
        for (int i = 0; i < N_PANEL_FIELDS && !listed; i++) {
            listed = strlen(PANEL_FIELDS[i].key) == keylen && !strncmp(PANEL_FIELDS[i].key, start, keylen);
        }
        size_t len = strlen(opts);
        if (!listed && len + toklen + 2 < optssz) {
            snprintf(opts + len, optssz - len, "%s%.*s", len ? " " : "", (int)toklen, start);
        }
    }
}

/* Auto-rotate on edge change, same rule as xispanel's edit mode:
 * top/bottom always 0; a side edge gets 90 (right) / 270 (left) only
 * when the reference rotate (the saved value, or the last one the
 * user picked by hand here) was 0/180; a reference of 90/270 is kept
 * on either side. Deciding from the reference, never from the
 * combo's intermediate value, keeps repeated edge changes from
 * latching (loaded 90 -> top 0 -> side back to 90). */
typedef struct {
    GtkWidget *edge_combo;
    GtkWidget *rotate_combo;
    int ref_rotate;
    int applying; /* our own set_active, not a manual pick */
} PanelRotateAuto;

static void panel_edge_changed_cb(GtkComboBox *combo, gpointer data)
{
    PanelRotateAuto *ra = data;
    const char *edge = combo_text(GTK_WIDGET(combo), PANEL_EDGE_OPTS);
    int rotate;
    if (!strcmp(edge, "top") || !strcmp(edge, "bottom")) {
        rotate = 0;
    } else if (ra->ref_rotate == 90 || ra->ref_rotate == 270) {
        rotate = ra->ref_rotate;
    } else {
        rotate = !strcmp(edge, "right") ? 90 : 270;
    }
    ra->applying = 1;
    /* PANEL_ROTATE_OPTS is 0/90/180/270 in order. */
    gtk_combo_box_set_active(GTK_COMBO_BOX(ra->rotate_combo), rotate / 90);
    ra->applying = 0;
}

static void panel_rotate_changed_cb(GtkComboBox *combo, gpointer data)
{
    PanelRotateAuto *ra = data;
    if (!ra->applying) {
        /* A manual pick is the user's own adjustment: it becomes the
         * reference the edge rule respects from here on. */
        ra->ref_rotate = atoi(combo_text(GTK_WIDGET(combo), PANEL_ROTATE_OPTS));
    }
}

/* Shared by "Adicionar painel" (iter == NULL, appends a new row on OK)
 * and double-clicking/activating an existing row (iter != NULL, updates
 * that row in place) -- see add_panel_cb()/panel_row_activated(). */
static void open_panel_dialog(GtkTreeIter *iter)
{
    gchar *cur_name = NULL, *cur_output = NULL, *cur_opts = NULL;
    if (iter) {
        gtk_tree_model_get(GTK_TREE_MODEL(g_panels_store), iter, COL_PANEL_NAME, &cur_name, COL_PANEL_OUTPUT,
                            &cur_output, COL_PANEL_OPTIONS, &cur_opts, -1);
    }

    WOptToken toks[MAX_WOPT_TOKENS];
    int n_toks = parse_wopts_tokens(cur_opts, toks, MAX_WOPT_TOKENS);

    GtkWidget *dialog = gtk_dialog_new_with_buttons(iter ? _("Editar painel") : _("Adicionar painel"), NULL,
                                                     GTK_DIALOG_MODAL, _("_Cancelar"), GTK_RESPONSE_CANCEL,
                                                     _("_OK"), GTK_RESPONSE_OK, NULL);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 440, 420);
    GtkWidget *content_area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *outer = gtk_vbox_new(FALSE, 8);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 8);
    gtk_box_pack_start(GTK_BOX(content_area), outer, TRUE, TRUE, 0);

    GtkWidget *top_table = gtk_table_new(2, 2, FALSE);
    GtkWidget *name_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(name_entry), cur_name && cur_name[0] ? cur_name : "novo-painel");
    labeled_row(top_table, 0, _("Nome:"), name_entry);
    GtkWidget *output_combo = make_output_combo(1, cur_output && cur_output[0] ? cur_output : "*");
    labeled_row(top_table, 1, _("Output:"), output_combo);
    gtk_box_pack_start(GTK_BOX(outer), top_table, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(outer), gtk_hseparator_new(), FALSE, FALSE, 0);

    GtkWidget *fields_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fields_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *fields_box = gtk_vbox_new(FALSE, 4);
    gtk_scrolled_window_add_with_viewport(GTK_SCROLLED_WINDOW(fields_scroll), fields_box);
    gtk_box_pack_start(GTK_BOX(outer), fields_scroll, TRUE, TRUE, 0);

    GtkWidget *field_widgets[N_PANEL_FIELDS];
    GtkWidget *fields_table = gtk_table_new(N_PANEL_FIELDS, 2, FALSE);
    for (int i = 0; i < N_PANEL_FIELDS; i++) {
        const char *val = n_toks > 0 ? wopts_tokens_find(toks, n_toks, PANEL_FIELDS[i].key) : NULL;
        field_widgets[i] = build_widget_field(&PANEL_FIELDS[i], val);
        labeled_row(fields_table, i, _(PANEL_FIELDS[i].label), field_widgets[i]);
    }
    gtk_box_pack_start(GTK_BOX(fields_box), fields_table, FALSE, FALSE, 0);

    /* Edge -> rotate auto-adjust (see PanelRotateAuto above). The
     * reference starts at the rotate loaded from the config (the
     * field default for a new panel). Stack struct: the dialog runs
     * modal right below, callbacks only fire while it is up. */
    PanelRotateAuto rotate_auto = {NULL, NULL, 0, 0};
    for (int i = 0; i < N_PANEL_FIELDS; i++) {
        if (!strcmp(PANEL_FIELDS[i].key, "edge")) {
            rotate_auto.edge_combo = field_widgets[i];
        } else if (!strcmp(PANEL_FIELDS[i].key, "rotate")) {
            rotate_auto.rotate_combo = field_widgets[i];
            rotate_auto.ref_rotate = atoi(combo_text(field_widgets[i], PANEL_ROTATE_OPTS));
        }
    }
    if (rotate_auto.edge_combo && rotate_auto.rotate_combo) {
        g_signal_connect(rotate_auto.edge_combo, "changed", G_CALLBACK(panel_edge_changed_cb), &rotate_auto);
        g_signal_connect(rotate_auto.rotate_combo, "changed", G_CALLBACK(panel_rotate_changed_cb), &rotate_auto);
    }

    gtk_widget_show_all(dialog);
    gint resp = gtk_dialog_run(GTK_DIALOG(dialog));
    if (resp == GTK_RESPONSE_OK) {
        const char *new_name_text = gtk_entry_get_text(GTK_ENTRY(name_entry));
        if (new_name_text[0]) {
            char output[XIS_OUTPUT_STR_LEN];
            output_combo_value(output_combo, output, sizeof(output));

            char opts[512] = "";
            for (int i = 0; i < N_PANEL_FIELDS; i++) {
                char valbuf[256];
                widget_field_value(&PANEL_FIELDS[i], field_widgets[i], valbuf, sizeof(valbuf));
                wopts_append(opts, sizeof(opts), PANEL_FIELDS[i].key, valbuf);
            }
            keep_unlisted_panel_keys(opts, sizeof(opts), cur_opts);

            if (iter) {
                rename_panel_everywhere(cur_name ? cur_name : "", new_name_text);
                if (g_theme_label) {
                    char label_text[NAME_LEN + 16];
                    snprintf(label_text, sizeof(label_text), _("Tema de '%s':"), g_selected_panel);
                    gtk_label_set_text(GTK_LABEL(g_theme_label), label_text);
                }
                gtk_list_store_set(g_panels_store, iter, COL_PANEL_NAME, new_name_text, COL_PANEL_OUTPUT, output,
                                    COL_PANEL_OPTIONS, opts, -1);
            } else {
                GtkTreeIter target;
                gtk_list_store_append(g_panels_store, &target);
                gtk_list_store_set(g_panels_store, &target, COL_PANEL_NAME, new_name_text, COL_PANEL_OUTPUT, output,
                                    COL_PANEL_OPTIONS, opts, -1);
            }
        }
    }

    gtk_widget_destroy(dialog);
    g_free(cur_name);
    g_free(cur_output);
    g_free(cur_opts);
}

static void add_widget_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    open_widget_dialog(NULL);
}

/* The widgets list is multi-select (Ctrl/Shift+click): selected rows as
 * GtkTreeRowReferences, so removing one doesn't invalidate the others. */
static GList *selected_widget_refs(void)
{
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(g_widgets_view));
    GList *paths = gtk_tree_selection_get_selected_rows(sel, NULL);
    GList *refs = NULL;
    for (GList *l = paths; l; l = l->next) {
        refs = g_list_append(refs, gtk_tree_row_reference_new(GTK_TREE_MODEL(g_widgets_store), l->data));
        gtk_tree_path_free(l->data);
    }
    g_list_free(paths);
    return refs;
}

static void remove_widget_refs(GList *refs)
{
    for (GList *l = refs; l; l = l->next) {
        GtkTreePath *path = gtk_tree_row_reference_get_path(l->data);
        GtkTreeIter it;
        if (path && gtk_tree_model_get_iter(GTK_TREE_MODEL(g_widgets_store), &it, path)) {
            gtk_list_store_remove(g_widgets_store, &it);
        }
        gtk_tree_path_free(path);
    }
}

static void free_widget_refs(GList *refs)
{
    g_list_free_full(refs, (GDestroyNotify)gtk_tree_row_reference_free);
}

static void remove_widget_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    GList *refs = selected_widget_refs();
    remove_widget_refs(refs);
    free_widget_refs(refs);
}

static int is_embeddable_type(const char *type)
{
    widget_registry_init();
    for (int i = 0; g_embeddable_names[i]; i++) {
        if (!strcmp(g_embeddable_names[i], type)) {
            return 1;
        }
    }
    return 0;
}

/* "Copiar para"/"Enviar para" <panel>: appends the selected widgets to
 * that panel's shelf (every non-selected panel lives there, see the file
 * doc comment), and for Enviar also drops them from this one. inline= only
 * means something inside a container panel, so it's left behind when
 * leaving one. A container target only takes embeddable types -- the
 * submenu greys it out otherwise (see on_widgets_button_press()). */
static void transfer_widgets(const char *target, int move)
{
    PanelShelf *sh = shelf_find_or_add(target);
    if (!sh) {
        return;
    }
    int to_container = is_container_panel(target);
    GList *refs = selected_widget_refs();
    for (GList *l = refs; l && sh->n_entries < MAX_WIDGETS; l = l->next) {
        GtkTreePath *path = gtk_tree_row_reference_get_path(l->data);
        GtkTreeIter it;
        if (path && gtk_tree_model_get_iter(GTK_TREE_MODEL(g_widgets_store), &it, path)) {
            gchar *type, *opts;
            gtk_tree_model_get(GTK_TREE_MODEL(g_widgets_store), &it, COL_WIDGET_TYPE, &type, COL_WIDGET_OPTIONS,
                                &opts, -1);
            WidgetEntry *e = &sh->entries[sh->n_entries++];
            snprintf(e->type, sizeof(e->type), "%s", type ? type : "");
            e->options[0] = '\0';
            WOptToken toks[MAX_WOPT_TOKENS];
            int n = parse_wopts_tokens(opts, toks, MAX_WOPT_TOKENS);
            for (int i = 0; i < n; i++) {
                if (to_container || strcmp(toks[i].key, CONTAINER_INLINE_FIELD.key) != 0) {
                    wopts_append(e->options, sizeof(e->options), toks[i].key, toks[i].val);
                }
            }
            g_free(type);
            g_free(opts);
        }
        gtk_tree_path_free(path);
    }
    if (move) {
        remove_widget_refs(refs);
    }
    free_widget_refs(refs);
}

static void on_transfer_item_activate(GtkMenuItem *item, gpointer data)
{
    const char *target = g_object_get_data(G_OBJECT(item), "panel");
    if (target) {
        transfer_widgets(target, GPOINTER_TO_INT(data));
    }
}

/* Submenu of every panel except the selected one; a container panel is
 * insensitive when the selection holds a type it can't take. */
static GtkWidget *build_transfer_submenu(int move, int all_embeddable)
{
    GtkWidget *menu = gtk_menu_new();
    int any = 0;
    GtkTreeIter it;
    gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_panels_store), &it);
    while (valid) {
        gchar *name;
        gtk_tree_model_get(GTK_TREE_MODEL(g_panels_store), &it, COL_PANEL_NAME, &name, -1);
        if (name && name[0] && strcmp(name, g_selected_panel) != 0) {
            int container = is_container_panel(name);
            char label[NAME_LEN + 32];
            if (container) {
                snprintf(label, sizeof(label), _("%s (container)"), name);
            } else {
                snprintf(label, sizeof(label), "%s", name);
            }
            GtkWidget *mi = gtk_menu_item_new_with_label(label);
            g_object_set_data_full(G_OBJECT(mi), "panel", g_strdup(name), g_free);
            g_signal_connect(mi, "activate", G_CALLBACK(on_transfer_item_activate), GINT_TO_POINTER(move));
            if (container && !all_embeddable) {
                gtk_widget_set_sensitive(mi, FALSE);
                gtk_widget_set_tooltip_text(mi, _("Um container so aceita monitor, tray, launcher, volume, energy, "
                                                  "network, storage, clipboard, lockkeys, notif, folder e xisguard"));
            }
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
            any = 1;
        }
        g_free(name);
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_panels_store), &it);
    }
    if (!any) {
        GtkWidget *mi = gtk_menu_item_new_with_label(_("(nenhum outro painel)"));
        gtk_widget_set_sensitive(mi, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    }
    return menu;
}

static void popup_widgets_menu(guint button, guint32 time)
{
    GList *refs = selected_widget_refs();
    if (!refs) {
        return;
    }
    int all_embeddable = 1;
    for (GList *l = refs; l; l = l->next) {
        GtkTreePath *path = gtk_tree_row_reference_get_path(l->data);
        GtkTreeIter it;
        if (path && gtk_tree_model_get_iter(GTK_TREE_MODEL(g_widgets_store), &it, path)) {
            gchar *type;
            gtk_tree_model_get(GTK_TREE_MODEL(g_widgets_store), &it, COL_WIDGET_TYPE, &type, -1);
            all_embeddable = all_embeddable && type && is_embeddable_type(type);
            g_free(type);
        }
        gtk_tree_path_free(path);
    }
    free_widget_refs(refs);

    GtkWidget *menu = gtk_menu_new();
    GtkWidget *copy = gtk_menu_item_new_with_label(_("Copiar para..."));
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(copy), build_transfer_submenu(0, all_embeddable));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), copy);
    GtkWidget *send = gtk_menu_item_new_with_label(_("Enviar para..."));
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(send), build_transfer_submenu(1, all_embeddable));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), send);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    GtkWidget *rem = gtk_menu_item_new_with_label(_("Remover"));
    g_signal_connect(rem, "activate", G_CALLBACK(remove_widget_cb), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), rem);
    gtk_widget_show_all(menu);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup(GTK_MENU(menu), NULL, NULL, NULL, NULL, button, time);
}

/* Right-click on a row that's part of the selection keeps the whole
 * selection (GtkTreeView's default would collapse it to that one row);
 * on any other row it selects just that row first. */
static gboolean on_widgets_button_press(GtkWidget *view, GdkEventButton *ev, gpointer data)
{
    (void)data;
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 3) {
        return FALSE;
    }
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view), (gint)ev->x, (gint)ev->y, &path, NULL, NULL, NULL)) {
        return FALSE;
    }
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
    if (!gtk_tree_selection_path_is_selected(sel, path)) {
        gtk_tree_selection_unselect_all(sel);
        gtk_tree_selection_select_path(sel, path);
    }
    gtk_tree_path_free(path);
    popup_widgets_menu(ev->button, ev->time);
    return TRUE;
}

static gboolean on_widgets_popup_menu(GtkWidget *view, gpointer data)
{
    (void)view;
    (void)data;
    popup_widgets_menu(0, gtk_get_current_event_time());
    return TRUE;
}

/* Double-clicking (or Enter-activating) a widget row opens the same
 * dialog "Adicionar widget" does, pre-filled from that row. */
static void widget_row_activated(GtkTreeView *view, GtkTreePath *path, GtkTreeViewColumn *col, gpointer data)
{
    (void)view;
    (void)col;
    (void)data;
    GtkTreeIter it;
    if (gtk_tree_model_get_iter(GTK_TREE_MODEL(g_widgets_store), &it, path)) {
        open_widget_dialog(&it);
    }
}

/* Double-clicking (or Enter-activating) a panel row opens the same
 * dialog "Adicionar painel" does, pre-filled from that row -- same
 * change as widget_row_activated() below, and for the same reason: a
 * real form (output picker + schema fields) beats editing three flat
 * text cells in place, one of which (Opcoes) was the exact same raw
 * key=value string the widget dialog already replaced for WIDGET rows. */
static void panel_row_activated(GtkTreeView *view, GtkTreePath *path, GtkTreeViewColumn *col, gpointer data)
{
    (void)view;
    (void)col;
    (void)data;
    GtkTreeIter it;
    if (gtk_tree_model_get_iter(GTK_TREE_MODEL(g_panels_store), &it, path)) {
        open_panel_dialog(&it);
    }
}

/* Plain text, not gtk_tree_view_set_tooltip_column(): that one parses
 * Pango markup, which a cmd="a && b" option would break. */
static gboolean on_panels_query_tooltip(GtkWidget *view, gint x, gint y, gboolean kbd, GtkTooltip *tip,
                                         gpointer data)
{
    (void)data;
    GtkTreeModel *model;
    GtkTreePath *path;
    GtkTreeIter it;
    if (!gtk_tree_view_get_tooltip_context(GTK_TREE_VIEW(view), &x, &y, kbd, &model, &path, &it)) {
        return FALSE;
    }
    gchar *opts;
    gtk_tree_model_get(model, &it, COL_PANEL_OPTIONS, &opts, -1);
    gboolean show = opts && opts[0];
    if (show) {
        gtk_tooltip_set_text(tip, opts);
        gtk_tree_view_set_tooltip_row(GTK_TREE_VIEW(view), tip, path);
    }
    g_free(opts);
    gtk_tree_path_free(path);
    return show;
}

static GtkWidget *build_panels_view(void)
{
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_panels_store));
    g_signal_connect(view, "row-activated", G_CALLBACK(panel_row_activated), NULL);
    /* No Opcoes column: the list sits in a narrow column beside the
     * widgets now, and the raw string is just the row's tooltip (the
     * dialog is where it's edited). */
    gtk_widget_set_has_tooltip(view, TRUE);
    g_signal_connect(view, "query-tooltip", G_CALLBACK(on_panels_query_tooltip), NULL);
    const char *titles[] = {_("Nome"), _("Output")};
    for (int col = 0; col < (int)(sizeof(titles) / sizeof(titles[0])); col++) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *tvcol = gtk_tree_view_column_new_with_attributes(titles[col], renderer, "text", col, NULL);
        gtk_tree_view_column_set_expand(tvcol, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(view), tvcol);
    }
    return view;
}

/* Tipo/Opcoes only (no Painel column -- g_widgets_store only ever holds
 * the one panel selected above, see the file doc comment near its
 * declaration) and neither is inline-editable any more:
 * open_widget_dialog() (Adicionar widget, or double-click/Enter on a row
 * -- widget_row_activated()) is the only way to edit a row's settings
 * now, same change effects.c's effects list already made for the same
 * reason (a real schema-driven form beats a freeform "Opcoes" text cell).
 *
 * gtk_tree_view_set_reorderable() is what answers "make the list
 * draggable" -- it wires up GtkListStore's own GtkTreeDragSource/Dest
 * implementation (a plain store supports this natively; a
 * GtkTreeModelFilter, which an earlier version of this tab used to show
 * one panel's rows out of a store shared by every panel, does not, which
 * is the main reason g_widgets_store was narrowed to one panel at a time
 * instead -- see shelf_from_store()/shelf_to_store()). Dragging a row
 * only ever needs to move it within g_widgets_store itself; nothing else
 * has to be told a drag happened; leaving the underlying model consistent
 * for whenever it's *saved* is shelf_from_store()'s job. */
static GtkWidget *build_widgets_view(void)
{
    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_widgets_store));
    gtk_tree_view_set_reorderable(GTK_TREE_VIEW(view), TRUE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)), GTK_SELECTION_MULTIPLE);
    g_signal_connect(view, "row-activated", G_CALLBACK(widget_row_activated), NULL);
    g_signal_connect(view, "button-press-event", G_CALLBACK(on_widgets_button_press), NULL);
    g_signal_connect(view, "popup-menu", G_CALLBACK(on_widgets_popup_menu), NULL);
    g_widgets_view = view;

    GtkCellRenderer *type_r = gtk_cell_renderer_text_new();
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
        gtk_tree_view_column_new_with_attributes(_("Tipo"), type_r, "text", COL_WIDGET_TYPE, NULL));

    GtkCellRenderer *opts_r = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *opts_col =
        gtk_tree_view_column_new_with_attributes(_("Opcoes"), opts_r, "text", COL_WIDGET_OPTIONS, NULL);
    gtk_tree_view_column_set_expand(opts_col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), opts_col);

    return view;
}

/* Selecting a different Paineis row: everything below (the widgets list,
 * the theme editor) follows that panel instead of showing a flat mix of
 * every panel's own -- see the file doc comment for the ask this answers. */
static void on_panel_selection_changed(GtkTreeSelection *sel, gpointer data)
{
    (void)data;

    /* Save whatever's currently in the theme controls back to the panel
     * that was selected *before* this change -- otherwise switching away
     * loses an unsaved edit the moment another row is clicked. */
    if (g_selected_panel[0] && g_theme_bg_field) {
        ThemeRec *r = theme_find_or_add(g_selected_panel);
        if (r) {
            theme_opts_from_fields(r->options, sizeof(r->options));
        }
    }

    /* Likewise, shelve the outgoing panel's widgets (its on-screen order
     * included) before g_widgets_store gets cleared and repopulated for
     * the incoming one below. */
    shelf_from_store(g_selected_panel);

    GtkTreeIter it;
    GtkTreeModel *model;
    if (gtk_tree_selection_get_selected(sel, &model, &it)) {
        gchar *name;
        gtk_tree_model_get(model, &it, COL_PANEL_NAME, &name, -1);
        snprintf(g_selected_panel, sizeof(g_selected_panel), "%s", name ? name : "");
        g_free(name);
    } else {
        g_selected_panel[0] = '\0';
    }

    shelf_to_store(g_selected_panel);

    if (g_theme_bg_field) {
        ThemeRec *r = g_selected_panel[0] ? theme_find(g_selected_panel) : NULL;
        sync_theme_fields_from_opts(r ? r->options : "");
    }
    if (g_theme_label) {
        char label_text[NAME_LEN + 16];
        snprintf(label_text, sizeof(label_text), _("Tema de '%s':"), g_selected_panel[0] ? g_selected_panel : "?");
        gtk_label_set_text(GTK_LABEL(g_theme_label), label_text);
    }
}

/* ---- Tray (xispanel-tray.conf) --------------------------------------
 * One tray for the whole desktop, however many tray widgets show it,
 * so this editor is global to the tab, not per panel. Rows are the
 * configured entries in display order (drag to reorder, checkbox to
 * show/hide), merged with whatever is registered on the bus right
 * now: a configured icon whose app isn't running stays as a greyed
 * row so its place survives, and a running icon with no entry yet
 * appears at the end, visible. Saved with the tab's Salvar button
 * into xispanel-tray.conf (shared/xis_tray_conf.h); the running
 * xispanel re-reads that file on mtime, no reload needed for this
 * part. */
typedef struct {
    char key[XIS_TRAY_KEY_MAX];
    char label[128];
    char icon_name[128];
} TrayPresent;

/* One string property of one item, "" when absent/unreachable. Short
 * timeout: this runs on the UI thread at tab build / refresh click,
 * and a wedged app must not hang the settings window. */
static void tray_item_prop(GDBusConnection *bus, const char *dest, const char *path,
                           const char *prop, char *out, size_t outsz)
{
    out[0] = '\0';
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_sync(
        bus, dest, path, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.kde.StatusNotifierItem", prop),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 250, NULL, &err);
    if (!reply) {
        g_clear_error(&err);
        return;
    }
    GVariant *value = NULL;
    g_variant_get(reply, "(v)", &value);
    if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
        snprintf(out, outsz, "%s", g_variant_get_string(value, NULL));
    }
    if (value) {
        g_variant_unref(value);
    }
    g_variant_unref(reply);
}

/* Icons registered with the watcher right now. Either watcher name
 * may be the live one (xispanel itself hosts both when nothing else
 * does); the first that answers wins. */
static int tray_query_present(TrayPresent *out, int max)
{
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) {
        g_clear_error(&err);
        return 0;
    }
    static const char *const watchers[] = {
        "org.kde.StatusNotifierWatcher",
        "org.freedesktop.StatusNotifierWatcher",
    };
    int n = 0;
    for (size_t wi = 0; wi < sizeof(watchers) / sizeof(watchers[0]) && n == 0; wi++) {
        GVariant *reply = g_dbus_connection_call_sync(
            bus, watchers[wi], "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", watchers[wi], "RegisteredStatusNotifierItems"),
            G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 500, NULL, &err);
        if (!reply) {
            g_clear_error(&err);
            continue;
        }
        GVariant *value = NULL;
        g_variant_get(reply, "(v)", &value);
        if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING_ARRAY)) {
            GVariantIter iter;
            g_variant_iter_init(&iter, value);
            const char *registered;
            while (n < max && g_variant_iter_next(&iter, "&s", &registered)) {
                /* "busname/path", or a bare busname for the default path. */
                char dest[128], path[128];
                const char *slash = strchr(registered, '/');
                if (slash && slash != registered) {
                    size_t blen = (size_t)(slash - registered);
                    if (blen >= sizeof(dest)) {
                        blen = sizeof(dest) - 1;
                    }
                    memcpy(dest, registered, blen);
                    dest[blen] = '\0';
                    snprintf(path, sizeof(path), "%s", slash);
                } else {
                    snprintf(dest, sizeof(dest), "%s", registered);
                    snprintf(path, sizeof(path), "/StatusNotifierItem");
                }
                TrayPresent *tp = &out[n];
                char id[XIS_TRAY_KEY_MAX], title[128];
                tray_item_prop(bus, dest, path, "Id", id, sizeof(id));
                tray_item_prop(bus, dest, path, "Title", title, sizeof(title));
                tray_item_prop(bus, dest, path, "IconName", tp->icon_name, sizeof(tp->icon_name));
                /* Same key rule as xispanel's sni.c: Id, else Title. */
                snprintf(tp->key, sizeof(tp->key), "%s", id[0] ? id : title);
                snprintf(tp->label, sizeof(tp->label), "%s", title[0] ? title : tp->key);
                if (tp->key[0]) {
                    n++;
                }
            }
        }
        if (value) {
            g_variant_unref(value);
        }
        g_variant_unref(reply);
    }
    g_object_unref(bus);
    return n;
}

/* Rebuilds the rows: `base` entries (the file's, or the current rows
 * on refresh so unsaved edits survive) in order, greyed when their
 * app isn't running, then running icons base doesn't know, visible. */
static void tray_store_fill(const XisTrayEntry *base, int n_base)
{
    TrayPresent present[24];
    int n_present = tray_query_present(present, 24);
    GtkIconTheme *theme = gtk_icon_theme_get_default();

    gtk_list_store_clear(g_tray_store);
    for (int i = 0; i < n_base; i++) {
        int at = -1;
        for (int j = 0; j < n_present; j++) {
            if (!strcmp(present[j].key, base[i].key)) {
                at = j;
                break;
            }
        }
        GdkPixbuf *icon = NULL;
        if (at >= 0 && present[at].icon_name[0]) {
            icon = gtk_icon_theme_load_icon(theme, present[at].icon_name, 16, 0, NULL);
        }
        GtkTreeIter it;
        gtk_list_store_append(g_tray_store, &it);
        gtk_list_store_set(g_tray_store, &it,
                           COL_TRAY_VISIBLE, base[i].visible,
                           COL_TRAY_ICON, icon,
                           COL_TRAY_LABEL, at >= 0 ? present[at].label : base[i].key,
                           COL_TRAY_KEY, base[i].key,
                           COL_TRAY_PRESENT, at >= 0, -1);
        if (icon) {
            g_object_unref(icon);
        }
    }
    for (int j = 0; j < n_present; j++) {
        if (xis_tray_conf_find(base, n_base, present[j].key) >= 0) {
            continue;
        }
        GdkPixbuf *icon = NULL;
        if (present[j].icon_name[0]) {
            icon = gtk_icon_theme_load_icon(theme, present[j].icon_name, 16, 0, NULL);
        }
        GtkTreeIter it;
        gtk_list_store_append(g_tray_store, &it);
        gtk_list_store_set(g_tray_store, &it,
                           COL_TRAY_VISIBLE, TRUE,
                           COL_TRAY_ICON, icon,
                           COL_TRAY_LABEL, present[j].label,
                           COL_TRAY_KEY, present[j].key,
                           COL_TRAY_PRESENT, TRUE, -1);
        if (icon) {
            g_object_unref(icon);
        }
    }
}

static int tray_store_entries(XisTrayEntry *out, int max)
{
    int n = 0;
    GtkTreeIter it;
    gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_tray_store), &it);
    while (valid && n < max) {
        gboolean visible;
        gchar *key;
        gtk_tree_model_get(GTK_TREE_MODEL(g_tray_store), &it,
                           COL_TRAY_VISIBLE, &visible, COL_TRAY_KEY, &key, -1);
        snprintf(out[n].key, sizeof(out[n].key), "%s", key ? key : "");
        out[n].visible = visible;
        if (out[n].key[0]) {
            n++;
        }
        g_free(key);
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_tray_store), &it);
    }
    return n;
}

static int save_tray_conf(void)
{
    if (!g_tray_store) {
        return 0;
    }
    XisTrayEntry entries[XIS_TRAY_ENTRIES_MAX];
    int n = tray_store_entries(entries, XIS_TRAY_ENTRIES_MAX);
    return xis_tray_conf_save(entries, n);
}

static void tray_visible_toggled(GtkCellRendererToggle *renderer, gchar *path_str, gpointer data)
{
    (void)renderer;
    (void)data;
    GtkTreeIter it;
    if (gtk_tree_model_get_iter_from_string(GTK_TREE_MODEL(g_tray_store), &it, path_str)) {
        gboolean visible;
        gtk_tree_model_get(GTK_TREE_MODEL(g_tray_store), &it, COL_TRAY_VISIBLE, &visible, -1);
        gtk_list_store_set(g_tray_store, &it, COL_TRAY_VISIBLE, !visible, -1);
    }
}

/* Absent apps' rows greyed: their place is kept, but nothing is
 * running to show. */
static void tray_label_cell_data(GtkTreeViewColumn *col, GtkCellRenderer *renderer,
                                 GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    (void)col;
    (void)data;
    gchar *label;
    gboolean present;
    gtk_tree_model_get(model, it, COL_TRAY_LABEL, &label, COL_TRAY_PRESENT, &present, -1);
    g_object_set(renderer, "text", label ? label : "",
                 "foreground", present ? NULL : "gray",
                 "foreground-set", !present, NULL);
    g_free(label);
}

static void tray_refresh_cb(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    XisTrayEntry current[XIS_TRAY_ENTRIES_MAX];
    int n = tray_store_entries(current, XIS_TRAY_ENTRIES_MAX);
    tray_store_fill(current, n);
}

static GtkWidget *build_tray_frame(void)
{
    g_tray_store = gtk_list_store_new(N_TRAY_COLS, G_TYPE_BOOLEAN, GDK_TYPE_PIXBUF,
                                      G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);
    XisTrayEntry entries[XIS_TRAY_ENTRIES_MAX];
    int n = xis_tray_conf_load(entries, XIS_TRAY_ENTRIES_MAX);
    tray_store_fill(entries, n);

    GtkWidget *view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_tray_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(view), FALSE);
    gtk_tree_view_set_reorderable(GTK_TREE_VIEW(view), TRUE);

    GtkCellRenderer *toggle = gtk_cell_renderer_toggle_new();
    g_signal_connect(toggle, "toggled", G_CALLBACK(tray_visible_toggled), NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
                                gtk_tree_view_column_new_with_attributes(_("Visivel"), toggle,
                                                                         "active", COL_TRAY_VISIBLE, NULL));
    GtkCellRenderer *pix = gtk_cell_renderer_pixbuf_new();
    gtk_tree_view_append_column(GTK_TREE_VIEW(view),
                                gtk_tree_view_column_new_with_attributes("", pix,
                                                                         "pixbuf", COL_TRAY_ICON, NULL));
    GtkCellRenderer *text = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *label_col = gtk_tree_view_column_new_with_attributes(_("Icone"), text, NULL);
    gtk_tree_view_column_set_cell_data_func(label_col, text, tray_label_cell_data, NULL, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), label_col);
    gtk_widget_set_tooltip_text(view, _("Arraste pra reordenar; desmarque pra ocultar. "
                                        "Icones cinzentos sao de programas fechados: "
                                        "o lugar deles fica guardado."));

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), view);

    GtkWidget *refresh = gtk_button_new_with_label(_("Atualizar icones"));
    g_signal_connect(refresh, "clicked", G_CALLBACK(tray_refresh_cb), NULL);
    GtkWidget *btnbox = gtk_hbox_new(FALSE, 0);
    gtk_box_pack_end(GTK_BOX(btnbox), refresh, FALSE, FALSE, 0);

    GtkWidget *box = gtk_vbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), btnbox, FALSE, FALSE, 0);
    return frame_with(_("Bandeja do sistema (ordem e visibilidade)"), box);
}

GtkWidget *build_panels_tab(void)
{
    /* g_shelf/g_themes/g_selected_panel are plain C statics, not GTK
     * objects -- kiconf.c tears down and fully rebuilds a tab's *widgets*
     * on every switch (see its own file doc comment), but that discards
     * nothing here on its own, since these three survive as ordinary
     * process memory across calls. Without resetting them, a second
     * visit's shelf_find_or_add() calls below just keep appending onto
     * whatever the *previous* visit already put there instead of
     * starting clean, and worse: on_panel_selection_changed()'s very
     * first line flushes g_widgets_store into shelf_from_store(g_selected_panel)
     * using the *stale* leftover panel name from before this function
     * even reads the file -- against the brand-new, still-empty
     * g_widgets_store created further down, which wipes that panel's
     * just-loaded widgets back out to nothing. That's the bug: revisiting
     * Paineis (drag-reorder or not) left whichever panel was selected
     * when you last left showing an empty widget list the moment it (or
     * whatever panel happens to be first) gets selected again. */
    g_n_shelf = 0;
    g_n_themes = 0;
    g_selected_panel[0] = '\0';
    g_theme_bg_field = NULL;
    g_theme_fg_field = NULL;
    memset(g_theme_other_widgets, 0, sizeof(g_theme_other_widgets));
    g_theme_unknown[0] = '\0';

    PanelRec panels[MAX_PANELS];
    WidgetRec widgets[MAX_WIDGETS];
    ThemeRec themes[MAX_PANELS];
    int n_panels, n_widgets, n_themes;
    load_xispanel_conf(panels, &n_panels, widgets, &n_widgets, themes, &n_themes);

    GtkWidget *outer = gtk_vbox_new(FALSE, 6);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 8);

    g_panels_store = gtk_list_store_new(N_PANEL_COLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    for (int i = 0; i < n_panels; i++) {
        GtkTreeIter it;
        gtk_list_store_append(g_panels_store, &it);
        gtk_list_store_set(g_panels_store, &it,
                            COL_PANEL_NAME, panels[i].name, COL_PANEL_OUTPUT, panels[i].output,
                            COL_PANEL_OPTIONS, panels[i].options, -1);
    }
    GtkWidget *panels_view = build_panels_view();
    GtkTreeSelection *panels_sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(panels_view));
    GtkWidget *panels_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(panels_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(panels_scroll, 220, 120);
    gtk_container_add(GTK_CONTAINER(panels_scroll), panels_view);
    GtkWidget *panels_box = gtk_vbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(panels_box), panels_scroll, TRUE, TRUE, 0);
    GtkWidget *panels_btnbox = gtk_hbox_new(FALSE, 6);
    GtkWidget *padd = gtk_button_new_with_label(_("Adicionar painel"));
    GtkWidget *prem = gtk_button_new_with_label(_("Remover painel"));
    g_signal_connect(padd, "clicked", G_CALLBACK(add_panel_cb), NULL);
    g_signal_connect(prem, "clicked", G_CALLBACK(remove_panel_cb), panels_view);
    gtk_box_pack_start(GTK_BOX(panels_btnbox), padd, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(panels_btnbox), prem, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(panels_box), panels_btnbox, FALSE, FALSE, 0);
    GtkWidget *panels_frame = frame_with(_("Paineis"), panels_box);

    /* g_widgets_store only ever holds one panel's widgets at a time (see
     * its own doc comment) -- every panel's widgets loaded from the file
     * go onto the shelf first; shelf_to_store() below then populates the
     * actual store for whichever panel ends up selected. Grouping by
     * panel here preserves each panel's own relative file order, since
     * `widgets[]` is already in file-encounter order and shelf_find_or_add()
     * only ever appends. */
    for (int i = 0; i < n_widgets; i++) {
        PanelShelf *sh = shelf_find_or_add(widgets[i].panel);
        if (sh && sh->n_entries < MAX_WIDGETS) {
            WidgetEntry *e = &sh->entries[sh->n_entries++];
            snprintf(e->type, sizeof(e->type), "%s", widgets[i].type);
            snprintf(e->options, sizeof(e->options), "%s", widgets[i].options);
        }
    }
    for (int i = 0; i < n_themes; i++) {
        ThemeRec *r = theme_find_or_add(themes[i].panel);
        if (r) {
            snprintf(r->options, sizeof(r->options), "%s", themes[i].options);
        }
    }

    g_widgets_store = gtk_list_store_new(N_WIDGET_COLS, G_TYPE_STRING, G_TYPE_STRING);
    g_signal_connect(panels_sel, "changed", G_CALLBACK(on_panel_selection_changed), NULL);

    /* Select the first panel (if any), which fires on_panel_selection_changed()
     * above and populates g_widgets_store for it via shelf_to_store() --
     * otherwise the widgets list would show nothing at all until the user
     * clicks a Paineis row themselves. */
    if (n_panels > 0) {
        GtkTreeIter first;
        if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_panels_store), &first)) {
            gtk_tree_selection_select_iter(panels_sel, &first);
        }
    }

    GtkWidget *widgets_view = build_widgets_view();
    GtkWidget *widgets_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(widgets_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(widgets_scroll, -1, 120);
    gtk_container_add(GTK_CONTAINER(widgets_scroll), widgets_view);
    GtkWidget *widgets_box = gtk_vbox_new(FALSE, 4);
    gtk_box_pack_start(GTK_BOX(widgets_box), widgets_scroll, TRUE, TRUE, 0);
    GtkWidget *widgets_btnbox = gtk_hbox_new(FALSE, 6);
    GtkWidget *wadd = gtk_button_new_with_label(_("Adicionar widget"));
    GtkWidget *wrem = gtk_button_new_with_label(_("Remover widget"));
    g_signal_connect(wadd, "clicked", G_CALLBACK(add_widget_cb), NULL);
    g_signal_connect(wrem, "clicked", G_CALLBACK(remove_widget_cb), widgets_view);
    gtk_box_pack_start(GTK_BOX(widgets_btnbox), wadd, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(widgets_btnbox), wrem, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(widgets_box), widgets_btnbox, FALSE, FALSE, 0);
    gtk_widget_set_tooltip_text(widgets_view, _("Ctrl+clique seleciona varios; clique direito copia ou envia "
                                                "os selecionados pra outro painel"));
    GtkWidget *widgets_frame = frame_with(_("Widgets do painel selecionado"), widgets_box);

    /* Theme now follows whichever panel is selected above (see
     * on_panel_selection_changed()) instead of always being "the first
     * panel with a THEME line" -- these controls are updated live on
     * every selection change; xispanel still defaults to the live system
     * theme when a panel has no THEME line at all (see PROTOCOL.md), so
     * most panels simply leave this blank. */
    GtkWidget *theme_table = gtk_table_new(3 + 3, 2, FALSE);
    GtkWidget *bg_label = gtk_label_new(_("Cor de fundo:"));
    gtk_misc_set_alignment(GTK_MISC(bg_label), 0.0, 0.5);
    gtk_table_attach(GTK_TABLE(theme_table), bg_label, 0, 1, 0, 1, GTK_FILL, GTK_FILL, 4, 3);
    g_theme_bg_box = gtk_hbox_new(FALSE, 0);
    gtk_table_attach(GTK_TABLE(theme_table), g_theme_bg_box, 1, 2, 0, 1, GTK_EXPAND | GTK_FILL, GTK_FILL, 4, 3);

    GtkWidget *fg_label = gtk_label_new(_("Cor do texto:"));
    gtk_misc_set_alignment(GTK_MISC(fg_label), 0.0, 0.5);
    gtk_table_attach(GTK_TABLE(theme_table), fg_label, 0, 1, 1, 2, GTK_FILL, GTK_FILL, 4, 3);
    g_theme_fg_box = gtk_hbox_new(FALSE, 0);
    gtk_table_attach(GTK_TABLE(theme_table), g_theme_fg_box, 1, 2, 1, 2, GTK_EXPAND | GTK_FILL, GTK_FILL, 4, 3);

    g_theme_spacing_spin = gtk_spin_button_new_with_range(THEME_SPACING_FIELD.min, THEME_SPACING_FIELD.max, 1);
    labeled_row(theme_table, 2, _("Espacamento (px):"), g_theme_spacing_spin);

    /* The rest of the THEME keys, as real fields instead of a raw
     * key=value entry -- see THEME_OTHER_FIELDS. */
    ThemeRec *initial_theme = g_selected_panel[0] ? theme_find(g_selected_panel) : NULL;
    char theme_label_text[NAME_LEN + 16];
    snprintf(theme_label_text, sizeof(theme_label_text), _("Tema de '%s':"), g_selected_panel[0] ? g_selected_panel : "?");
    g_theme_label = gtk_label_new(theme_label_text);
    gtk_misc_set_alignment(GTK_MISC(g_theme_label), 0.0, 0.5);
    /* 3 rows already used by bg/fg/spacing + the first 3 THEME keys on the
     * left, the other 3 on the right: two narrow tables instead of one wide
     * row, which overlapped at the minimum window width. */
    GtkWidget *other_right = gtk_table_new(N_THEME_OTHER, 2, FALSE);
    const int split = 3;
    for (int i = 0; i < N_THEME_OTHER; i++) {
        g_theme_other_widgets[i] = build_widget_field(&THEME_OTHER_FIELDS[i], NULL);
        gtk_widget_set_tooltip_text(g_theme_other_widgets[i], _(THEME_OTHER_TIPS[i]));
        if (i < split) {
            labeled_row(theme_table, 3 + i, _(THEME_OTHER_FIELDS[i].label), g_theme_other_widgets[i]);
        } else {
            labeled_row(other_right, i - split, _(THEME_OTHER_FIELDS[i].label), g_theme_other_widgets[i]);
        }
    }

    /* One column: the theme frame now shares the bottom row with the
     * tray editor, and two field columns in half the width overlap. */
    GtkWidget *theme_cols = gtk_vbox_new(FALSE, 0);
    gtk_box_pack_start(GTK_BOX(theme_cols), theme_table, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(theme_cols), other_right, TRUE, TRUE, 0);
    GtkWidget *theme_box = gtk_vbox_new(FALSE, 2);
    gtk_box_pack_start(GTK_BOX(theme_box), g_theme_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(theme_box), theme_cols, FALSE, FALSE, 0);
    GtkWidget *theme_frame = frame_with(_("Tema (cores/fonte do painel selecionado)"), theme_box);
    sync_theme_fields_from_opts(initial_theme ? initial_theme->options : "");

    /* Paineis and Widgets side by side on top, getting all the height the
     * window has to spare; Tema below them in 2 columns of its own, so
     * the tab's minimum height stays under the 700x500 window minimum. */
    GtkWidget *columns_row = gtk_hbox_new(FALSE, 8);
    gtk_box_pack_start(GTK_BOX(columns_row), panels_frame, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(columns_row), widgets_frame, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(outer), columns_row, TRUE, TRUE, 0);
    /* Tema on the left half, the tray editor on the right: the tray
     * is global (one per desktop), so it sits beside the per-panel
     * theme rather than inside either panel list above. */
    GtkWidget *bottom_row = gtk_hbox_new(TRUE, 8);
    gtk_box_pack_start(GTK_BOX(bottom_row), theme_frame, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bottom_row), build_tray_frame(), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(outer), bottom_row, FALSE, FALSE, 0);

    GtkWidget *save_btn = gtk_button_new_with_label(_("Salvar e recarregar xispanel"));
    g_signal_connect(save_btn, "clicked", G_CALLBACK(save_panels_cb), NULL);
    GtkWidget *save_btnbox = gtk_hbox_new(FALSE, 0);
    gtk_box_pack_end(GTK_BOX(save_btnbox), save_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(outer), save_btnbox, FALSE, FALSE, 0);

    kiconf_track_ignore(outer);
    kiconf_track_state(outer, panels_state, NULL);
    return outer;
}
