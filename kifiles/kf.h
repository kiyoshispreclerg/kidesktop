/* kf.h - shared declarations between the kifiles source files. */
#ifndef KF_H
#define KF_H

#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <gio/gio.h>
#include "../shared/xis_sound.h"
#include "../shared/xis_jobview.h"

#define KIFILES_VERSION "0.1.48"

typedef enum { KF_VIEW_ICONS, KF_VIEW_LIST } KfViewMode;
typedef enum { KF_SORT_NAME, KF_SORT_SIZE, KF_SORT_MTIME, KF_SORT_TYPE, KF_SORT_EXT,
               KF_SORT_CREATED, KF_SORT_ACCESSED, KF_SORT_OWNER, KF_SORT_PERMISSIONS,
               KF_SORT_LINKTARGET, KF_SORT_N } KfSortKey;

/* One registry of file details, shown as list-view columns and/or as
 * fainter lines under the name in icon view. The config stores a bitmask
 * of these for each of the two places. */
typedef enum {
    KF_DETAIL_SIZE, KF_DETAIL_MTIME, KF_DETAIL_TYPE, KF_DETAIL_EXT,
    KF_DETAIL_CREATED, KF_DETAIL_ACCESSED, KF_DETAIL_OWNER,
    KF_DETAIL_PERMISSIONS, KF_DETAIL_LINKTARGET, KF_DETAIL_N
} KfDetail;

/* The view settings a folder can have its own copy of (.kf.conf inside
 * it), when "save view settings per folder" is on. The global config
 * holds the defaults every folder starts from. */
typedef struct {
    int view;                   /* KfViewMode */
    int zoom;
    int sort;                   /* KfSortKey */
    gboolean sort_desc;
    gboolean folders_first;
    gboolean show_hidden;
    gboolean thumbnails;
    guint list_cols;
    guint icon_details;
} KfViewSettings;

typedef struct {
    int view;                   /* KfViewMode */
    int zoom;                   /* icon size in px, 16..256 */
    int sort;                   /* KfSortKey */
    gboolean sort_desc;
    gboolean folders_first;
    gboolean show_hidden;
    gboolean thumbnails;
    gboolean split;
    gboolean show_places;
    gboolean hover;             /* highlight the item under the pointer */
    gboolean drop_menu;         /* ask Move/Copy/Link/Cancel after a drop instead of acting at once */
    gboolean launch_fx;         /* zoom+fade over the icon of a file being opened (needs a compositor) */
    guint list_cols;            /* KfDetail bitmask: columns shown in list view */
    guint icon_details;         /* KfDetail bitmask: lines under the name in icon view */
    gboolean per_folder;        /* save/load view settings per folder (.kf.conf) */
    int win_w, win_h, places_w;
    char **tabs;                /* saved session, NULL-terminated: per tab "URI" or "URI URI" (split view) */
    int cur_tab;                /* index into tabs of the tab that was shown */
} KfConfig;

#define KF_ZOOM_MIN 16
#define KF_ZOOM_MAX 256

/* Columns of a pane's GtkListStore. */
enum {
    KF_COL_FILE,        /* GFile* */
    KF_COL_NAME,        /* display name */
    KF_COL_ICON,        /* GdkPixbuf shown (themed icon or thumbnail at the shown size) */
    KF_COL_SIZE,        /* guint64 */
    KF_COL_MTIME,       /* gint64 */
    KF_COL_TYPEDESC,    /* "JPEG image" */
    KF_COL_ISDIR,
    KF_COL_HIDDEN,
    KF_COL_COLLATE,     /* g_utf8_collate_key_for_filename(name) */
    KF_COL_CTYPE,       /* content type */
    KF_COL_ICONSTR,     /* g_icon_to_string() */
    KF_COL_EXT,         /* lowercase extension, "" if none */
    KF_COL_THSTATE,     /* KfThumbState */
    KF_COL_SYMLINK,     /* shown with an italic name, as in Dolphin */
    KF_COL_LINKTARGET,  /* where the symlink points, as written in it */
    KF_COL_CREATED,     /* gint64, 0 when unknown */
    KF_COL_ACCESSED,    /* gint64, 0 when unknown */
    KF_COL_OWNER,       /* owner user name, "" when unknown */
    KF_COL_MODE,        /* unix mode bits, 0 when unknown */
    KF_N_COLS
};

/* Per-row thumbnail state. Only the scaled copy in KF_COL_ICON is kept, so
 * a zoom change or an evicted row goes back to KF_TH_NONE and asks again
 * (a disk-cache hit). */
enum { KF_TH_NONE, KF_TH_PENDING, KF_TH_NOTHUMB, KF_TH_SHOWN };

typedef struct KfApp KfApp;
typedef struct KfPane KfPane;
typedef struct KfTab KfTab;

struct KfPane {
    KfApp *app;
    KfTab *tab;
    GtkWidget *box;             /* the pane's top-level widget */
    GtkWidget *crumbs;
    GtkWidget *active_bar;      /* thin strip marking the active pane in split view */
    GtkWidget *filter_bar, *filter_entry;
    GtkWidget *msg_bar, *msg_label;
    GtkWidget *sw_icons, *sw_list;
    GtkWidget *iconview, *treeview;
    GtkCellRenderer *icon_text_r, *icon_pix_r, *list_pix_r;

    GFile *dir;
    GList *back, *fwd;          /* KfHistoryEntry* (kf_pane.c): folder, selection, scroll */
    GtkListStore *store;
    GtkTreeModel *filter;       /* GtkTreeModelFilter */
    GtkTreeModel *sort;         /* GtkTreeModelSort */
    GHashTable *rows;           /* basename -> GtkTreeRowReference* (in store) */
    GHashTable *typedescs;      /* content type -> description */
    GCancellable *cancel;
    GFileMonitor *monitor;
    gboolean loading;
    char *filter_text;
    GList *pending_select;      /* basenames to select once they show up */
    guint thumbs_idle;
    guint stats_idle;
    guint sel_idle;
    double pending_scroll;      /* vertical offset to restore once the folder has loaded (0 = none) */
    gboolean pending_focus;     /* focus the view when the load finishes (history restore) */
    guint scroll_idle;
    int view;                   /* KfViewMode currently shown */
    KfViewSettings vs;          /* effective view settings for this pane's folder */
    GdkRectangle hover_rect;    /* item under the pointer, in view bin-window coordinates */
    gboolean hover_has;
    /* icon view's layout as GTK computes it (kf_hover.c), redone when !hl_valid */
    gboolean hl_valid;
    int hl_cols, hl_x0, hl_pitch, hl_item_w;
    GArray *hl_rows;            /* GdkRectangle per row: y and height */
    GString *ta_buf;            /* name being typed (kf_typeahead.c) */
    guint32 ta_time;            /* time of its last key */
};

/* A tab owns one or two panes (split view); the toolbar and places panel are
 * shared and follow the current tab (kf_tabs.c). */
struct KfTab {
    KfApp *app;
    GtkWidget *page;            /* notebook page; holds app->body while current */
    GtkWidget *panes_paned;     /* in app->panes_box, shown only while current */
    GtkWidget *label, *sublabel;
    KfPane *panes[2];
    KfPane *active;             /* the active pane, kept while in the background */
    gboolean center_split;      /* keep the split at half of panes_paned until the user drags it */
};

struct KfApp {
    KfConfig cfg;
    GtkWidget *win;
    GtkUIManager *ui;
    GtkActionGroup *actions;
    GtkWidget *notebook;        /* the tabs */
    GtkWidget *body;            /* toolbar + places + panes, moved into the current page */
    GtkWidget *main_paned, *places, *panes_box;
    GtkWidget *status_left, *status_free, *free_bar, *zoom_scale;
    GtkWidget *view_toggle_icons, *view_toggle_list;
    GtkWidget *columns_button;  /* toolbar Columns menu button */
    KfTab *tab;                 /* current tab */
    KfPane *active;             /* active pane of the current tab */
    GQueue *undo;               /* KfUndo* (kf_ops.c) */
    GtkWidget *op_box;          /* running-operations area of the status bar */
    GList *jobs;                /* running operations (kf_ops.c) */
    gboolean quitting;          /* window closed, waiting for the jobs to finish */
    gboolean updating_ui;       /* suppress action callbacks while syncing */
    GHashTable *cut_uris;       /* URIs on our clipboard waiting to be moved (kf_clip.c), NULL if none */
    /* --context-menu/--trash/--desktop-menu: an ephemeral process with no pane, no
     * session and a hidden window; the menu acts on ctx_sel inside
     * ctx_dir instead of the active pane's selection. clip_owned
     * keeps it alive while it serves the clipboard (kf_clip.c). */
    gboolean context_only;
    GList *ctx_sel;             /* GFile*, owned */
    GFile *ctx_dir;
    gboolean clip_owned;
    GtkWidget *col_checks[KF_DETAIL_N];   /* View > List Columns check items */
    GtkWidget *icon_checks[KF_DETAIL_N];  /* View > Icon Details check items */
    GtkWidget *toolbar_checks[KF_DETAIL_N]; /* Columns button check items (current mode) */
};

/* kf_config.c */
void kf_config_defaults(KfConfig *c);
void kf_config_load(KfConfig *c);
void kf_config_save(const KfConfig *c);
KfViewSettings kf_view_from_config(const KfConfig *c);
void kf_view_to_config(const KfViewSettings *vs, KfConfig *c);
/* Per-folder .kf.conf: load returns FALSE when there is none (or the
 * folder is not local), leaving *vs as the global defaults. */
gboolean kf_folder_settings_load(GFile *dir, KfViewSettings *vs);
void kf_folder_settings_save(GFile *dir, const KfViewSettings *vs);

/* kf_icons.c */
GdkPixbuf *kf_icon_lookup(const char *icon_str, int size);
GdkPixbuf *kf_icon_lookup_gicon(GIcon *icon, int size);
GdkPixbuf *kf_icon_fit(GdkPixbuf *src, int size);       /* new ref */

/* kf_crumbs.c */
GtkWidget *kf_crumbs_new(KfPane *p);
void kf_crumbs_set_location(GtkWidget *crumbs, GFile *dir);
void kf_crumbs_edit(GtkWidget *crumbs);

/* kf_pane.c */
KfPane *kf_pane_new(KfApp *app);
void kf_pane_destroy(KfPane *p);
void kf_pane_navigate(KfPane *p, GFile *dir, gboolean push_history, GFile *select_after);
double kf_pane_get_scroll(KfPane *p);
void kf_pane_restore_scroll(KfPane *p, double value);   /* applied when the load finishes */
void kf_pane_go_back(KfPane *p);
void kf_pane_go_forward(KfPane *p);
void kf_pane_go_up(KfPane *p);
gboolean kf_pane_can_back(KfPane *p);
gboolean kf_pane_can_forward(KfPane *p);
gboolean kf_pane_can_up(KfPane *p);
void kf_pane_reload(KfPane *p);
void kf_pane_set_view(KfPane *p, KfViewMode m);
void kf_pane_apply_sort(KfPane *p);
const char *kf_detail_label(int detail);   /* translated column/detail name */
void kf_pane_apply_columns(KfPane *p);     /* list column visibility from the config */
void kf_pane_apply_icon_details(KfPane *p);
char *kf_pane_icon_markup(KfPane *p, GtkTreeModel *m, GtkTreeIter *it);  /* name + detail lines */
void kf_pane_apply_filter(KfPane *p);
void kf_pane_apply_zoom(KfPane *p);
void kf_pane_apply_settings(KfPane *p);   /* view, sort, columns, details, filter, zoom, thumbs */
GList *kf_pane_selected(KfPane *p);             /* GList<GFile*>, free with kf_files_free() */
guint kf_pane_selection_count(KfPane *p);
void kf_pane_select_all(KfPane *p);
void kf_pane_select_none(KfPane *p);
void kf_pane_select_invert(KfPane *p);
void kf_pane_select_names(KfPane *p, GList *basenames);   /* those present now */
void kf_pane_select_when_added(KfPane *p, const char *name);   /* now, or when it shows up */
void kf_pane_show_filter(KfPane *p, gboolean show);
void kf_pane_focus_view(KfPane *p);
void kf_pane_set_active(KfPane *p, gboolean active, gboolean show_marker);
void kf_pane_stats(KfPane *p, gboolean selection_only, guint *folders, guint *folder_links,
                   guint *files, guint *file_links, guint64 *bytes);
/* The target of the single selected symlink, for the status bar; NULL otherwise. */
char *kf_pane_selected_link_target(KfPane *p);
gboolean kf_pane_file_info(KfPane *p, GFile *f, gboolean *is_dir, char **ctype);
void kf_pane_request_thumbs(KfPane *p);
void kf_pane_drop_thumbs(KfPane *p);       /* thumbnails turned off */
void kf_pane_refresh_thumbs(KfPane *p);    /* ki-thumbnails.conf changed */

void kf_files_free(GList *files);

/* kf_hover.c -- pointer-over highlight (GTK2 views have none of their own) */
void kf_hover_setup(KfPane *p);
void kf_hover_apply(KfPane *p);         /* after the setting changed */
void kf_hover_clear(KfPane *p);
gboolean kf_hover_item_rect(KfPane *p, GtkTreePath *path, GdkRectangle *r);   /* icon view item, bin-window coords */
void kf_hover_refresh(KfPane *p);       /* the content moved under a still pointer */

/* kf_typeahead.c -- typing selects the first item whose name starts with it */
void kf_typeahead_setup(KfPane *p);
void kf_typeahead_free(KfPane *p);

/* kf_dnd.c */
void kf_dnd_setup_pane(KfPane *p);
/* Handles dropped text/uri-list data: copies or moves into `dest` according to
 * the action the drag settled on. Returns whether anything was dropped. */
gboolean kf_dnd_drop_uris(KfApp *app, GtkSelectionData *sel, GdkDragContext *ctx, GFile *dest);
/* Default action for dragging our own files onto `dest`: move on the same
 * file system, copy across file systems. */
GdkDragAction kf_dnd_default_action(KfApp *app, GFile *dest, GdkDragContext *ctx);

/* kf_clip.c */
void kf_clip_set(KfApp *app, GList *files, gboolean cut);
void kf_clip_set_text(KfApp *app, const char *text);
void kf_clip_paste(KfApp *app, GFile *dest_dir);
gboolean kf_clip_is_cut(KfApp *app, GFile *f);   /* waiting to be moved: shown faded */

/* kf_ops.c -- every operation reports problems itself (dialogs). */
void kf_ops_transfer(KfApp *app, GList *srcs, GFile *dest_dir, gboolean move);   /* copy or move */
void kf_ops_trash(KfApp *app, GList *files);
void kf_ops_delete(KfApp *app, GList *files);           /* asks first */
void kf_ops_empty_trash(KfApp *app);
void kf_ops_restore(KfApp *app, GList *files);          /* from trash:/// */
void kf_ops_rename(KfApp *app, GFile *f);
void kf_ops_new_folder(KfApp *app, GFile *dir);
void kf_ops_new_file(KfApp *app, GFile *dir);
void kf_ops_paste_text(KfApp *app, GFile *dir, const char *text);   /* asks a name, creates a text file */
void kf_ops_paste_image(KfApp *app, GFile *dir, GdkPixbuf *pb);    /* asks a name, creates a PNG file */
void kf_ops_undo(KfApp *app);
gboolean kf_ops_can_undo(KfApp *app);
void kf_ops_init(KfApp *app);
void kf_ops_detach(KfApp *app);         /* the window is going away: unparent the job dialogs */

/* kf_thumbs.c */
typedef void (*KfThumbDone)(GFile *file, GdkPixbuf *pb, gpointer data);
/* on_conf_change (may be NULL) runs on the main loop when the shared
 * ki-thumbnails.conf changes under us, after the new switches are in. */
void kf_thumbs_init(void (*on_conf_change)(gpointer), gpointer data);
void kf_thumbs_trim_soon(void);          /* return freed memory once no request is pending */
gboolean kf_thumbs_supported(const char *ctype);
/* cb runs on the main loop unless `cancel` was cancelled first; pb is NULL when
 * no thumbnail could be made. */
void kf_thumbs_request(GFile *file, const char *ctype, gint64 mtime, int px, GCancellable *cancel,
                       KfThumbDone cb, gpointer data);

/* kf_places.c */
GtkWidget *kf_places_new(KfApp *app);
void kf_places_set_current(GtkWidget *places, GFile *dir);   /* highlight the matching entry */
void kf_places_add_bookmark(GtkWidget *places, GFile *dir);
/* kf_usagecell.c -- text cell with a usage bar under it ("usage": 0..100, -1 none) */
GtkCellRenderer *kf_usage_cell_new(void);

/* kf_props.c -- Properties dialog: General text + Permissions tab (native files only) */
void kf_props_show(KfApp *app, const char *general_text, GList *files, gboolean permissions);

/* kf_tabs.c */
void kf_tabs_setup(KfApp *app);                     /* creates app->notebook */
KfTab *kf_tabs_open(KfApp *app, GFile *dir, gboolean switch_to);    /* after the current tab */
KfTab *kf_tabs_open_end(KfApp *app, GFile *dir);                    /* after the last tab, shown */
void kf_tabs_close(KfTab *t);                       /* the last one closes the window */
void kf_tabs_close_others(KfTab *keep);
void kf_tabs_detach(KfTab *t);                      /* into a new window */
void kf_tabs_step(KfApp *app, int dir);             /* +1 next, -1 previous, wrapping */
void kf_tabs_update_label(KfTab *t);
int kf_tabs_count(KfApp *app);
GList *kf_tabs_all(KfApp *app);                     /* KfTab*, in order; g_list_free() */

/* kifiles.c (called by panes and the other modules) */
typedef enum { KF_CHANGE_DIR, KF_CHANGE_SELECTION, KF_CHANGE_CONTENT, KF_CHANGE_FOCUS, KF_CHANGE_LOADED } KfChange;
void kf_app_pane_changed(KfApp *app, KfPane *p, KfChange what);
void kf_app_navigate(KfApp *app, GFile *dir);               /* in the active pane */
void kf_app_open(KfApp *app, KfPane *p, GFile *f);
void kf_app_popup_context(KfApp *app, KfPane *p, GdkEventButton *ev, gboolean on_item);

/* kf_actions.c -- installable context-menu actions (SERVICEMENUS.md). Appends,
 * after a separator, the ones that apply to `sel` (GList<GFile*>); returns how
 * many items it added. */
int kf_actions_add_to_menu(KfApp *app, GtkWidget *menu, GList *sel, GFile *dir);
void kf_app_message(KfApp *app, GtkMessageType type, const char *primary, const char *secondary);
GFile *kf_app_dir(KfApp *app);                              /* active pane's folder */
void kf_app_zoom_step(KfApp *app, int dir);                /* +1 bigger icons, -1 smaller */
void kf_app_sort_by(KfApp *app, KfSortKey key);
void kf_app_popup_columns_menu(KfApp *app, GdkEventButton *ev);
void kf_app_status_free(KfApp *app, guint64 free_b, guint64 total_b);
GList *kf_app_panes(KfApp *app);                            /* every tab's panes; g_list_free() */
void kf_app_setup_pane(KfApp *app, KfPane *p);              /* view/sort from the settings */
void kf_app_tab_switched(KfApp *app);                       /* app->tab changed */
void kf_app_open_window(GFile *dir);                        /* a new kifiles process */
char *kf_app_dir_name(GFile *dir);                          /* display name for titles */
void kf_app_quit(KfApp *app);                               /* waits for running jobs */
GtkWindow *kf_app_parent(KfApp *app);                       /* for dialogs; NULL once closed */

#endif
