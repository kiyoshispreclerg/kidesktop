/* xis_double_click.h - the desktop-wide double-click time.
 *
 * Set in kiconf's Entrada tab, stored as double_click_ms in
 * kiconfd-input.conf. GTK programs get it from kiconfd's XSETTINGS
 * (Gtk/DoubleClickTime); the programs that detect double-clicks by
 * hand (kiwm, xisback, xisdesk, xispanel's winctl) ask here instead
 * of each keeping its own constant. */
#ifndef XIS_DOUBLE_CLICK_H
#define XIS_DOUBLE_CLICK_H

#define XIS_DOUBLE_CLICK_DEFAULT_MS 400
#define XIS_DOUBLE_CLICK_MIN_MS 100
#define XIS_DOUBLE_CLICK_MAX_MS 2000

/* Milliseconds within which two clicks count as a double-click.
 * Re-reads the config when it changes (checked at most once a
 * second), so applying in kiconf takes effect without restarting
 * anything. Unset/invalid keeps the default. */
int xis_double_click_ms(void);

#endif
