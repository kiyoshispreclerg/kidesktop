/* xis_jobview.h - a running operation's progress shown through the
 * desktop's job server (org.kde.JobViewServerV2: xispanel's jobviewd.c,
 * plasmashell) instead of the program's own dialog, the way Dolphin and
 * Ark do. The caller falls back to its dialog when there's no server,
 * or when it goes away mid-job (xis_jobview_lost()).
 */
#ifndef XIS_JOBVIEW_H
#define XIS_JOBVIEW_H

#include <gio/gio.h>

typedef struct XisJobView XisJobView;
typedef enum { XIS_JOBVIEW_CANCEL, XIS_JOBVIEW_SUSPEND, XIS_JOBVIEW_RESUME } XisJobViewRequest;
typedef void (*XisJobViewSignal)(XisJobViewRequest what, gpointer data);

/* NULL when no job server answers. app_name is the program's name as the
 * server knows it ("kifiles"), app_icon its icon name. */
XisJobView *xis_jobview_new(const char *app_name, const char *app_icon, const char *title,
                            XisJobViewSignal on_signal, gpointer data);
void xis_jobview_update(XisJobView *v, const char *info, int percent, guint64 done, guint64 total,
                        gboolean bytes, gboolean suspended, const char *source, const char *dest);
gboolean xis_jobview_lost(XisJobView *v);       /* the server went away */
void xis_jobview_finish(XisJobView *v, guint error, const char *message);   /* also frees */
void xis_jobview_free(XisJobView *v);

#endif
