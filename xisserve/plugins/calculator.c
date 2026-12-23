/*
 * calculator.c - search plugin: if the entire query parses as a basic
 * arithmetic expression -- the four basic operators plus power (^) and
 * sqrt(...), parentheses for grouping, at the usual sqrt/power > times/
 * divide > plus/minus precedence -- offers one result showing the
 * value. Clicking (or Enter) copies it to the clipboard rather than
 * launching anything.
 *
 * Numbers follow the user's locale: its decimal separator is the
 * decimal point and its thousands separator is ignored inside a number
 * (pt_BR: "1.234,56" is 1234.56; en_US: "1,234.56" is). The separators
 * come from the system locale data via newlocale()/nl_langinfo_l() --
 * a private locale object, never the process LC_NUMERIC, which the
 * rest of KiDesktop deliberately pins to "C" for config files (and
 * gtk_init() resets from the environment, which is how both '.' and
 * ',' used to fail here). The result is shown (and copied) with the
 * locale's decimal separator and no thousands grouping.
 */
#include "../xisserve.h"

#include <ctype.h>
#include <langinfo.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    const char *p;
    gboolean ok;
} CalcCursor;

static void calc_skip_ws(CalcCursor *c)
{
    while (*c->p == ' ' || *c->p == '\t') c->p++;
}

static double calc_expr(CalcCursor *c);

/* The user's numeric locale, opened once -- see the file header for why
 * this is a private locale object instead of the process LC_NUMERIC.
 * Falls back to the C conventions ('.' decimal, no thousands separator)
 * when the locale is not generated on this machine. */
static char calc_dec_sep[8] = ".";
static char calc_thou_sep[8] = "";

static void calc_locale_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    locale_t loc = newlocale(LC_NUMERIC_MASK, "", (locale_t)0);
    if (!loc) return;
    const char *dec = nl_langinfo_l(RADIXCHAR, loc);
    const char *thou = nl_langinfo_l(THOUSEP, loc);
    if (dec && dec[0]) snprintf(calc_dec_sep, sizeof(calc_dec_sep), "%s", dec);
    if (thou && thou[0] && strcmp(thou, calc_dec_sep) != 0) {
        snprintf(calc_thou_sep, sizeof(calc_thou_sep), "%s", thou);
    }
    freelocale(loc);
}

/* 1 if `p` starts with separator `sep` (never empty here), with its
 * byte length in *len. Separators are strings, not chars: some locales
 * group thousands with a (narrow) no-break space. */
static int calc_sep_at(const char *p, const char *sep, size_t *len)
{
    *len = strlen(sep);
    return *len > 0 && strncmp(p, sep, *len) == 0;
}

/* One number at the cursor: digits with optional thousands separators
 * between them, then optionally the decimal separator and fraction
 * digits. Either side of the decimal separator may be empty, not both.
 * Grouping is not validated ("1.2.3" in pt_BR reads as 123) -- this is
 * a search-box calculator, not a bank form. */
static double calc_number(CalcCursor *c)
{
    double v = 0;
    int int_digits = 0;
    for (;;) {
        if (isdigit((unsigned char)*c->p)) {
            v = v * 10 + (*c->p - '0');
            int_digits++;
            c->p++;
            continue;
        }
        size_t len;
        if (int_digits > 0 && calc_sep_at(c->p, calc_thou_sep, &len) &&
            isdigit((unsigned char)c->p[len])) {
            c->p += len; /* thousands separator between digits: skip */
            continue;
        }
        break;
    }
    int frac_digits = 0;
    size_t len;
    if (calc_sep_at(c->p, calc_dec_sep, &len)) {
        const char *frac = c->p + len;
        if (int_digits > 0 || isdigit((unsigned char)*frac)) {
            c->p = frac;
            double scale = 0.1;
            while (isdigit((unsigned char)*c->p)) {
                v += (*c->p - '0') * scale;
                scale /= 10;
                frac_digits++;
                c->p++;
            }
        }
    }
    if (int_digits == 0 && frac_digits == 0) {
        c->ok = FALSE;
        return 0;
    }
    return v;
}

static double calc_primary(CalcCursor *c)
{
    calc_skip_ws(c);
    if (*c->p == '-') { c->p++; return -calc_primary(c); }
    if (*c->p == '+') { c->p++; return calc_primary(c); }
    if (*c->p == '(') {
        c->p++;
        double v = calc_expr(c);
        calc_skip_ws(c);
        if (*c->p != ')') { c->ok = FALSE; return 0; }
        c->p++;
        return v;
    }
    if (strncasecmp(c->p, "sqrt", 4) == 0) {
        c->p += 4;
        calc_skip_ws(c);
        if (*c->p != '(') { c->ok = FALSE; return 0; }
        c->p++;
        double v = calc_expr(c);
        calc_skip_ws(c);
        if (*c->p != ')') { c->ok = FALSE; return 0; }
        c->p++;
        if (v < 0) { c->ok = FALSE; return 0; }
        return sqrt(v);
    }
    return calc_number(c);
}

/* Right-associative, above * / in precedence -- 2^3^2 == 2^(3^2). */
static double calc_power(CalcCursor *c)
{
    double base = calc_primary(c);
    calc_skip_ws(c);
    if (*c->p == '^') {
        c->p++;
        return pow(base, calc_power(c));
    }
    return base;
}

static double calc_term(CalcCursor *c)
{
    double v = calc_power(c);
    for (;;) {
        calc_skip_ws(c);
        if (*c->p == '*') {
            c->p++;
            v *= calc_power(c);
        } else if (*c->p == '/') {
            c->p++;
            double d = calc_power(c);
            if (d == 0) { c->ok = FALSE; return 0; }
            v /= d;
        } else {
            break;
        }
    }
    return v;
}

static double calc_expr(CalcCursor *c)
{
    double v = calc_term(c);
    for (;;) {
        calc_skip_ws(c);
        if (*c->p == '+') { c->p++; v += calc_term(c); }
        else if (*c->p == '-') { c->p++; v -= calc_term(c); }
        else break;
    }
    return v;
}

/* TRUE if `query` could plausibly be a math expression at all -- every
 * character is a digit, whitespace, an operator/paren, or one of the
 * letters in "sqrt" -- cheap enough to run on every keystroke before
 * the real (and only slightly less cheap) recursive-descent parse.
 * Requires at least one digit so a bare "sqrt" or "()" is left alone. */
static gboolean looks_like_math(const char *query)
{
    gboolean has_digit = FALSE;
    for (const char *p = query; *p; p++) {
        if (isdigit((unsigned char)*p)) { has_digit = TRUE; continue; }
        if (strchr(".,+-*/^() \t", *p)) continue;
        if (strchr("sqrtSQRT", *p)) continue;
        return FALSE;
    }
    return has_digit;
}

static GdkPixbuf *calculator_icon(void)
{
    return xisserve_resolve_icon("accessories-calculator", XISSERVE_ICON_PX);
}

/* self->exec holds the formatted result (never launched as a shell
 * command -- this activate_fn replaces the default exec-based launch),
 * copied to the clipboard instead of running anything. */
static void calc_copy_activate(ResultEntry *self)
{
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(cb, self->exec, -1);
}

void plugin_calculator_search(const char *query, GPtrArray *results)
{
    if (!looks_like_math(query)) return;
    calc_locale_init();

    CalcCursor c = { query, TRUE };
    double result = calc_expr(&c);
    calc_skip_ws(&c);
    if (!c.ok || *c.p != 0) return; /* leftover/invalid input -- not a clean expression */

    char formatted[64];
    if (result == (long long)result && fabs(result) < 1e15) {
        snprintf(formatted, sizeof(formatted), "%lld", (long long)result);
    } else {
        /* %.10g prints whichever decimal separator the process
         * LC_NUMERIC currently has -- normalize it to the user's. */
        char raw[64];
        snprintf(raw, sizeof(raw), "%.10g", result);
        char *sep = strpbrk(raw, ".,");
        if (sep && strcmp(calc_dec_sep, ".") != 0 && *sep == '.') {
            snprintf(formatted, sizeof(formatted), "%.*s%s%s", (int)(sep - raw), raw, calc_dec_sep, sep + 1);
        } else if (sep && strcmp(calc_dec_sep, ".") == 0 && *sep == ',') {
            snprintf(formatted, sizeof(formatted), "%.*s.%s", (int)(sep - raw), raw, sep + 1);
        } else {
            snprintf(formatted, sizeof(formatted), "%s", raw);
        }
    }

    ResultEntry *e = g_new0(ResultEntry, 1);
    snprintf(e->name, sizeof(e->name), "= %s", formatted);
    snprintf(e->subtitle, sizeof(e->subtitle), "Calculadora -- clique para copiar");
    snprintf(e->exec, sizeof(e->exec), "%s", formatted);
    e->from_desktop = FALSE;
    e->icon = calculator_icon();
    e->activate_fn = calc_copy_activate;
    g_ptr_array_add(results, e);
}
