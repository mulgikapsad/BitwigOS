/*
 * xfiles - a tiny file manager written with plain Xlib only.
 *
 * No toolkit, no icon theme, no Xft: icons are drawn by this program, text
 * uses the core X fonts (package xfonts-base), file operations are done by
 * cp/mv/rm in the background. Written from scratch (not based on Xfe code).
 *
 * Build:  cc -O2 -Wall -o xfiles xfiles.c -lX11 -lm
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <wctype.h>

#define TB_H 34
#define SB_W 0
#define HDR_H 22
#define ST_H 22
#define SCROLL_W 6
#define NBTN 4

#define HIST_CAP 32   /* max remembered folders, allocated on demand */
#define JQ_CAP 128    /* max queued cp/mv/rm jobs */
#define JOB_ARGS 64   /* max argv entries per job (archive batches need many) */

#define C_BG 0x1e1e1e
#define C_PANEL 0x252525
#define C_SEL 0x444444
#define C_TEXT 0xeeeeee
#define C_DIM 0x999999
#define C_LINE 0x3a3a3a
#define C_ACC 0x888888
#define C_HOVER 0x333333

/* ------------------------------------------------------------------ utils */

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int u8next(const unsigned char **pp) {
    const unsigned char *p = *pp;
    int c = *p++, n = 0;
    if (c < 0x80) { *pp = p; return c; }
    if ((c & 0xE0) == 0xC0) { c &= 0x1F; n = 1; }
    else if ((c & 0xF0) == 0xE0) { c &= 0x0F; n = 2; }
    else if ((c & 0xF8) == 0xF0) { c &= 0x07; n = 3; }
    else { *pp = p; return '?'; }
    while (n--) {
        if ((*p & 0xC0) != 0x80) { *pp = p; return '?'; }
        c = (c << 6) | (*p++ & 0x3F);
    }
    *pp = p;
    return c;
}
static int u8prev(const char *s, int i) {
    if (i > 0) i--;
    while (i > 0 && (((unsigned char)s[i]) & 0xC0) == 0x80) i--;
    return i;
}
static int u8nexti(const char *s, int i) {
    if (!s[i]) return i;
    i++;
    while (s[i] && (((unsigned char)s[i]) & 0xC0) == 0x80) i++;
    return i;
}

static const char *home_dir(void) {
    const char *h = getenv("HOME");
    return h && *h ? h : "/";
}

/* ---------------------------------------------------------------- X state */

static Display *dpy;
static int scr, scr_w, scr_h;
static Window root, mainwin;
static Visual *vis;
static int depth;
static GC gc;
static XFontStruct *font;
static int font_h, font_asc;
static XIM xim;
static XIC main_ic;
static Pixmap buf;
static int win_w = 820, win_h = 540;
static Atom A_PROTOCOLS, A_DELETE, A_NAME, A_UTF8, A_TYPE, A_TYPE_DIALOG;
static volatile sig_atomic_t quit_flag;

static unsigned long pix(unsigned rgb) {
    int vals[3] = {(rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255};
    unsigned long masks[3] = {vis->red_mask, vis->green_mask, vis->blue_mask};
    unsigned long res = 0;
    for (int i = 0; i < 3; i++) {
        unsigned long m = masks[i];
        int shift = 0;
        while (m && !(m & 1)) { m >>= 1; shift++; }
        res |= ((unsigned long)(vals[i] * (int)m / 255)) << shift;
    }
    return res;
}
static void fill(Drawable d, int x, int y, int w, int h, unsigned rgb) {
    if (w <= 0 || h <= 0) return;
    XSetForeground(dpy, gc, pix(rgb));
    XFillRectangle(dpy, d, gc, x, y, (unsigned)w, (unsigned)h);
}
static void frame(Drawable d, int x, int y, int w, int h, unsigned rgb) {
    XSetForeground(dpy, gc, pix(rgb));
    XDrawRectangle(dpy, d, gc, x, y, (unsigned)(w - 1), (unsigned)(h - 1));
}
#define TEXT_CHARS 4096
/* bytes < 0 means "whole string"; otherwise stop at a UTF-8 boundary
 * without ever cutting a multibyte character in half. */
static int to_chars16_n(const char *s, int bytes, XChar2b *out, int max) {
    const unsigned char *p = (const unsigned char *)s;
    const unsigned char *end = bytes >= 0 ? p + bytes : NULL;
    int n = 0;
    while (*p && n < max && (!end || p < end)) {
        int c = u8next(&p);
        if (c > 0xFFFF) c = '?';
        out[n].byte1 = (c >> 8) & 255;
        out[n].byte2 = c & 255;
        n++;
    }
    return n;
}
static int to_chars16(const char *s, XChar2b *out, int max) {
    return to_chars16_n(s, -1, out, max);
}
/* Fixed fonts (all the -misc-fixed-* patterns we load) have one width for
 * every glyph: count code points and multiply, no XTextWidth16 round trip
 * and no 8 KB XChar2b buffer on the stack. */
static int mono_w, w_size_ref, w_date_ref;
static int cp_count_n(const char *s, int bytes) {
    const unsigned char *p = (const unsigned char *)s;
    const unsigned char *end = bytes >= 0 ? p + bytes : NULL;
    int n = 0;
    while (*p && (!end || p < end)) { u8next(&p); n++; }
    return n;
}
static int text_w(const char *s) {
    if (mono_w) return cp_count_n(s, -1) * mono_w;
    XChar2b b[TEXT_CHARS];
    int n = to_chars16(s, b, TEXT_CHARS);
    return n ? XTextWidth16(font, b, n) : 0;
}
/* Width of the first "bytes" bytes, used for cursor placement. */
static int text_wn(const char *s, int bytes) {
    if (mono_w) return cp_count_n(s, bytes) * mono_w;
    XChar2b b[TEXT_CHARS];
    int n = to_chars16_n(s, bytes, b, TEXT_CHARS);
    return n ? XTextWidth16(font, b, n) : 0;
}
static void draw_text(Drawable d, int x, int cy, const char *s, unsigned rgb) {
    XChar2b b[TEXT_CHARS];
    int n = to_chars16(s, b, TEXT_CHARS);
    if (!n) return;
    XSetForeground(dpy, gc, pix(rgb));
    XDrawString16(dpy, d, gc, x, cy - font_h / 2 + font_asc, b, n);
}
/* Byte offset just after n code points (always a UTF-8 boundary). */
static int byte_at_cp(const char *s, int n) {
    int pos = 0, k = 0;
    for (int i = 0; s[i] && k < n; i = u8nexti(s, i)) { pos = u8nexti(s, i); k++; }
    return pos;
}
/* Was O(L^2) XTextWidth16 calls for a long name; now ~log(L) probes. */
static void fit_text(const char *s, int maxw, char *out, size_t osz) {
    snprintf(out, osz, "%s", s);
    if (text_w(out) <= maxw) return;
    int n = cp_count_n(out, -1);
    int lo = 0, hi = n;              /* keep lo code points, then "..." */
    char t[1200];
    while (lo < hi) {
        int mid = lo + (hi - lo + 1) / 2;
        int pos = byte_at_cp(out, mid);
        char save = out[pos];
        out[pos] = 0;
        snprintf(t, sizeof t, "%s...", out);
        if (text_w(t) <= maxw) lo = mid; else hi = mid - 1;
        out[pos] = save;
    }
    if (!lo) { out[0] = 0; return; }
    int pos = byte_at_cp(out, lo);
    out[pos] = 0;
    snprintf(t, sizeof t, "%s...", out);
    snprintf(out, osz, "%s", t);
}
static XFontStruct *load_font(void) {
    static const char *pats[] = {
        "-misc-fixed-medium-r-normal--14-*-*-*-c-*-iso10646-1",
        "-misc-fixed-medium-r-normal--13-*-*-*-c-*-iso10646-1",
        "-misc-fixed-medium-r-semicondensed--13-*-*-*-c-*-iso10646-1",
        "-*-*-medium-r-normal--14-*-*-*-*-*-iso10646-1",
        "-*-*-medium-r-normal--13-*-*-*-*-*-iso10646-1",
        "-*-*-medium-r-*-*-12-*-*-*-*-*-iso10646-1",
        "fixed", "6x13", NULL};
    for (int i = 0; pats[i]; i++) {
        XFontStruct *f = XLoadQueryFont(dpy, pats[i]);
        if (f) return f;
    }
    return NULL;
}

/* ------------------------------------------------------- icon rasterizer */

enum { S_SEG, S_ARC, S_CIRCLE, S_RECT, S_POLY };
typedef struct {
    int type;
    double x0, y0, x1, y1, r, w, a0, a1;
    double px[8], py[8];
    int n;
    unsigned color;
} Shape;
typedef struct { Shape s[24]; int n; } Icon;

static Shape *new_shape(Icon *ic, int type, unsigned c) {
    Shape *s = &ic->s[ic->n++];
    memset(s, 0, sizeof *s);
    s->type = type;
    s->color = c;
    return s;
}
static void sh_seg(Icon *ic, double x0, double y0, double x1, double y1, double w, unsigned c) {
    Shape *s = new_shape(ic, S_SEG, c);
    s->x0 = x0; s->y0 = y0; s->x1 = x1; s->y1 = y1; s->w = w;
}
static void sh_circle(Icon *ic, double cx, double cy, double r, unsigned c) {
    Shape *s = new_shape(ic, S_CIRCLE, c);
    s->x0 = cx; s->y0 = cy; s->r = r;
}
static void sh_rect(Icon *ic, double x0, double y0, double x1, double y1, unsigned c) {
    Shape *s = new_shape(ic, S_RECT, c);
    s->x0 = x0; s->y0 = y0; s->x1 = x1; s->y1 = y1;
}
static void sh_poly(Icon *ic, const double *pts, int n, unsigned c) {
    Shape *s = new_shape(ic, S_POLY, c);
    s->n = n;
    for (int i = 0; i < n; i++) { s->px[i] = pts[2 * i]; s->py[i] = pts[2 * i + 1]; }
}
static double seg_dist(double px, double py, double x0, double y0, double x1, double y1) {
    double dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
    double t = l2 > 0 ? ((px - x0) * dx + (py - y0) * dy) / l2 : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return hypot(px - (x0 + t * dx), py - (y0 + t * dy));
}
static int covers(const Shape *s, double x, double y) {
    switch (s->type) {
    case S_SEG: return seg_dist(x, y, s->x0, s->y0, s->x1, s->y1) <= s->w / 2;
    case S_CIRCLE: return hypot(x - s->x0, y - s->y0) <= s->r;
    case S_RECT: return x >= s->x0 && x <= s->x1 && y >= s->y0 && y <= s->y1;
    case S_POLY: {
        int in = 0;
        for (int i = 0, j = s->n - 1; i < s->n; j = i++)
            if (((s->py[i] > y) != (s->py[j] > y)) &&
                (x < (s->px[j] - s->px[i]) * (y - s->py[i]) / (s->py[j] - s->py[i]) + s->px[i]))
                in = !in;
        return in;
    }
    case S_ARC: {
        double d = hypot(x - s->x0, y - s->y0);
        return fabs(d - s->r) <= s->w / 2;
    }
    }
    return 0;
}

enum { IK_FOLDER, IK_FILE, IK_AUDIO, IK_HOME, IK_COMPUTER, IK_TRASH, IK_USB, IK_BACK, IK_FWD,
       IK_UP, IK_EJECT, IK_CHECK, IK_CROSS, IK_MENU, IK_COUNT };
#define IK_LINK 0x100
#define IC_FG 0xeeeeee

/* open (or closed) polyline of 1.2 px strokes */
static void pl(Icon *ic, const double *p, int n, int closed) {
    for (int i = 0; i + 1 < n; i++)
        sh_seg(ic, p[2 * i], p[2 * i + 1], p[2 * i + 2], p[2 * i + 3], 1.2, IC_FG);
    if (closed && n > 2) sh_seg(ic, p[2 * n - 2], p[2 * n - 1], p[0], p[1], 1.2, IC_FG);
}
#define PL(closed, ...)                                                    \
    do {                                                                   \
        static const double pts_[] = {__VA_ARGS__};                        \
        pl(ic, pts_, (int)(sizeof pts_ / sizeof pts_[0] / 2), (closed));   \
    } while (0)

/* All icons are single-colour line art, like the ones on the panel. */
static void build_icon(Icon *ic, int kind, unsigned bg) {
    ic->n = 0;
    int link = kind & IK_LINK;
    switch (kind & 0xff) {
    case IK_FOLDER:
        PL(1, 1.5, 3.5, 6, 3.5, 7.5, 5.2, 14.5, 5.2, 14.5, 13, 1.5, 13);
        break;
    case IK_FILE:
        PL(1, 3.5, 1.5, 9.5, 1.5, 12.5, 4.5, 12.5, 14.5, 3.5, 14.5);
        PL(0, 9.5, 1.5, 9.5, 4.5, 12.5, 4.5);
        PL(0, 5.8, 8.5, 10.2, 8.5);
        PL(0, 5.8, 11, 10.2, 11);
        break;
    case IK_AUDIO:
        sh_circle(ic, 5.4, 11.8, 2.2, IC_FG);
        sh_seg(ic, 7.4, 11.8, 7.4, 2.8, 1.3, IC_FG);
        sh_seg(ic, 7.4, 2.8, 12.5, 5.2, 1.3, IC_FG);
        break;
    case IK_HOME:
        PL(0, 1.5, 8, 8, 2.3, 14.5, 8);
        PL(0, 3.5, 7, 3.5, 13.5, 12.5, 13.5, 12.5, 7);
        PL(0, 7, 13.5, 7, 10, 9, 10, 9, 13.5);
        break;
    case IK_COMPUTER:
        PL(1, 1.5, 2.5, 14.5, 2.5, 14.5, 11, 1.5, 11);
        PL(0, 8, 11, 8, 13.5);
        PL(0, 4.5, 13.7, 11.5, 13.7);
        break;
    case IK_TRASH:
        PL(0, 2.5, 4, 13.5, 4);
        PL(0, 6, 4, 6, 2.5, 10, 2.5, 10, 4);
        PL(0, 3.8, 4, 4.4, 14, 11.6, 14, 12.2, 4);
        PL(0, 6.6, 6.5, 6.8, 11.6);
        PL(0, 9.4, 6.5, 9.2, 11.6);
        break;
    case IK_USB:
        PL(1, 5, 1.5, 11, 1.5, 11, 5, 5, 5);
        PL(0, 4, 5, 4, 14.5, 12, 14.5, 12, 5);
        sh_circle(ic, 8, 10, 1.3, IC_FG);
        break;
    case IK_MENU:
        sh_seg(ic, 2.5, 4.5, 13.5, 4.5, 1.5, IC_FG);
        sh_seg(ic, 2.5, 8, 13.5, 8, 1.5, IC_FG);
        sh_seg(ic, 2.5, 11.5, 13.5, 11.5, 1.5, IC_FG);
        break;
    case IK_BACK:
        sh_seg(ic, 3, 8, 13, 8, 1.8, IC_FG);
        sh_seg(ic, 3, 8, 7.5, 3.5, 1.8, IC_FG);
        sh_seg(ic, 3, 8, 7.5, 12.5, 1.8, IC_FG);
        break;
    case IK_FWD:
        sh_seg(ic, 3, 8, 13, 8, 1.8, IC_FG);
        sh_seg(ic, 13, 8, 8.5, 3.5, 1.8, IC_FG);
        sh_seg(ic, 13, 8, 8.5, 12.5, 1.8, IC_FG);
        break;
    case IK_UP:
        sh_seg(ic, 8, 3, 8, 13, 1.8, IC_FG);
        sh_seg(ic, 8, 3, 3.5, 7.5, 1.8, IC_FG);
        sh_seg(ic, 8, 3, 12.5, 7.5, 1.8, IC_FG);
        break;
    case IK_EJECT: {
        static const double tri[] = {8, 3, 13.5, 9, 2.5, 9};
        sh_poly(ic, tri, 3, IC_FG);
        sh_rect(ic, 2.5, 10.5, 13.5, 12.8, IC_FG);
        break;
    }
    case IK_CHECK:
        sh_seg(ic, 3, 8.5, 6.5, 12, 1.8, IC_FG);
        sh_seg(ic, 6.5, 12, 13, 4.5, 1.8, IC_FG);
        break;
    case IK_CROSS:
        sh_seg(ic, 4, 4, 12, 12, 1.8, IC_FG);
        sh_seg(ic, 12, 4, 4, 12, 1.8, IC_FG);
        break;
    }
    if (link) { /* small arrow in the lower right corner */
        sh_rect(ic, 7.5, 7.5, 16, 16, bg);
        sh_seg(ic, 9.5, 14, 14, 9.5, 1.2, IC_FG);
        sh_seg(ic, 10, 9.5, 14, 9.5, 1.2, IC_FG);
        sh_seg(ic, 14, 9.5, 14, 13.5, 1.2, IC_FG);
    }
}

static void render_icon(Drawable d, int kind, unsigned bg) {
    enum { N = 16, SS = 4 };
    Icon ic;
    build_icon(&ic, kind, bg);
    XImage *im = XCreateImage(dpy, vis, (unsigned)depth, ZPixmap, 0, NULL, N, N, 32, 0);
    if (!im) return;
    void *imgdata = malloc((size_t)im->bytes_per_line * N);
    if (!imgdata) { XFree(im); return; }
    im->data = imgdata;
    for (int py = 0; py < N; py++)
        for (int px = 0; px < N; px++) {
            int r = 0, g = 0, b = 0;
            for (int j = 0; j < SS; j++)
                for (int i = 0; i < SS; i++) {
                    double sx = px + (i + 0.5) / SS, sy = py + (j + 0.5) / SS;
                    unsigned c = bg;
                    for (int k = 0; k < ic.n; k++)
                        if (covers(&ic.s[k], sx, sy)) c = ic.s[k].color;
                    r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
                }
            unsigned rgb = ((r / (SS * SS)) << 16) | ((g / (SS * SS)) << 8) | (b / (SS * SS));
            XPutPixel(im, px, py, pix(rgb));
        }
    XPutImage(dpy, d, gc, im, 0, 0, 0, 0, N, N);
    im->data = NULL;
    XDestroyImage(im);
    free(imgdata);
}

/* Icons are rendered once per (kind, background) into small pixmaps. */
static struct { int kind; unsigned bg; Pixmap pm; } icache[96];
static int icache_n;
static void draw_icon(Drawable d, int x, int y, int kind, unsigned bg) {
    for (int i = 0; i < icache_n; i++)
        if (icache[i].kind == kind && icache[i].bg == bg) {
            XCopyArea(dpy, icache[i].pm, d, gc, 0, 0, 16, 16, x, y);
            return;
        }
    if (icache_n >= 96) {
        for (int i = 0; i < icache_n; i++) XFreePixmap(dpy, icache[i].pm);
        icache_n = 0;
    }
    Pixmap pm = XCreatePixmap(dpy, root, 16, 16, (unsigned)depth);
    render_icon(pm, kind, bg);
    icache[icache_n].kind = kind;
    icache[icache_n].bg = bg;
    icache[icache_n].pm = pm;
    icache_n++;
    XCopyArea(dpy, pm, d, gc, 0, 0, 16, 16, x, y);
}

/* ------------------------------------------------------------ line editor */

typedef struct {
    char s[600];
    int cur, sel_start, sel_end, sel_anchor, off;
    int readonly;
} Edit;
#define EDIT_MAX 500

static int edit_active;
static int edit_drag_anchor = -1;
static char *edit_clip;
static size_t edit_clip_len;
static int edit_clip_owner;      /* CLIPBOARD owned by the line editor */
static int text_clip_owner;      /* CLIPBOARD owned by the text editor */
static int text_primary_owner;   /* PRIMARY owned by the text editor */
static char edit_undo_buf[600];
static int edit_undo_valid;
static int edit_undo_cur;        /* cursor position inside edit_undo_buf */

static void edit_clip_own(void) {
    if (!edit_clip || !edit_clip_len) return;
    if (text_primary_owner) {
        /* Only drop PRIMARY if we really are its owner: blindly setting
         * owner=None could clear another application's selection. */
        if (XGetSelectionOwner(dpy, XA_PRIMARY) == mainwin)
            XSetSelectionOwner(dpy, XA_PRIMARY, None, CurrentTime);
        text_primary_owner = 0;
    }
    edit_clip_owner = 1;
    text_clip_owner = 0;
    XSetSelectionOwner(dpy, XInternAtom(dpy, "CLIPBOARD", False), mainwin, CurrentTime);
}

static void edit_set(Edit *e, const char *t) {
    size_t n = strlen(t);
    if (n > EDIT_MAX) {                 /* never cut inside a UTF-8 character */
        n = EDIT_MAX;
        while (n > 0 && (((unsigned char)t[n]) & 0xC0) == 0x80) n--;
    }
    memcpy(e->s, t, n);
    e->s[n] = 0;
    e->cur = (int)n;
    e->sel_start = -1;
    e->sel_end = -1;
    e->sel_anchor = -1;
    e->off = 0;
    e->readonly = 0;
    edit_undo_valid = 0;
}
/* One-step undo for the line editor: remember the whole string and the
 * cursor position before the action, so Ctrl+Z restores the cursor instead
 * of moving it to the end of the line. */
static void edit_undo_save(Edit *e) {
    snprintf(edit_undo_buf, sizeof edit_undo_buf, "%s", e->s);
    edit_undo_cur = e->cur;
    edit_undo_valid = 1;
}
/* Returns 1 if the key was used. lat = Latin keysym (layout independent). */
static int edit_key(Edit *e, KeySym ks, KeySym lat, const char *txt, int n, unsigned st) {
    int len = (int)strlen(e->s);
    int ctrl = (st & ControlMask) != 0;
    /* read-only mode: only selection and copy allowed */
    if (e->readonly) {
        int has_sel = (e->sel_start >= 0 && e->sel_end >= 0 && e->sel_start != e->sel_end);
        int shift = (st & ShiftMask) != 0;
        if (ctrl && lat == XK_a) { e->sel_start = 0; e->sel_end = len; e->cur = len; return 1; }
        if (ctrl && lat == XK_c) {
            if (has_sel) {
                int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
                int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
                free(edit_clip); edit_clip = malloc(b - a + 1);
                if (edit_clip) { memcpy(edit_clip, e->s + a, b - a); edit_clip[b-a] = 0; edit_clip_len = b - a; edit_clip_own(); }
                else edit_clip_len = 0;
            } else if (e->s[0]) {
                free(edit_clip); edit_clip = strdup(e->s); edit_clip_len = edit_clip ? strlen(e->s) : 0; edit_clip_own();
            }
            return 1;
        }
        if (ks == XK_Escape) return 0; /* let caller handle */
        if (ks == XK_Left) {
            if (shift) {
                if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
                if (e->cur > 0) e->cur = u8prev(e->s, e->cur);
                e->sel_end = e->cur;
                if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
            } else {
                if (has_sel) e->cur = e->sel_start;
                else if (e->cur > 0) e->cur = u8prev(e->s, e->cur);
                e->sel_start = e->sel_end = -1;
            }
            return 1;
        }
        if (ks == XK_Right) {
            if (shift) {
                if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
                if (e->cur < len) e->cur = u8nexti(e->s, e->cur);
                e->sel_end = e->cur;
                if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
            } else {
                if (has_sel) e->cur = e->sel_end;
                else if (e->cur < len) e->cur = u8nexti(e->s, e->cur);
                e->sel_start = e->sel_end = -1;
            }
            return 1;
        }
        if (ks == XK_Home) {
            if (shift) {
                if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
                e->cur = 0; e->sel_end = e->cur;
                if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
            } else { e->cur = 0; e->sel_start = e->sel_end = -1; }
            return 1;
        }
        if (ks == XK_End) {
            if (shift) {
                if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
                e->cur = len; e->sel_end = e->cur;
                if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
            } else { e->cur = len; e->sel_start = e->sel_end = -1; }
            return 1;
        }
        return 1; /* consume other keys */
    }
    int has_sel = (e->sel_start >= 0 && e->sel_end >= 0 && e->sel_start != e->sel_end);
    if (ctrl && lat == XK_a) { e->sel_start = 0; e->sel_end = len; e->cur = len; return 1; }
    if (ctrl && lat == XK_c) {
        if (has_sel) {
            int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
            int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
            free(edit_clip); edit_clip = malloc(b - a + 1);
            if (edit_clip) { memcpy(edit_clip, e->s + a, b - a); edit_clip[b-a] = 0; edit_clip_len = b - a; edit_clip_own(); }
            else edit_clip_len = 0;
        } else if (e->s[0]) {
            free(edit_clip); edit_clip = strdup(e->s); edit_clip_len = edit_clip ? strlen(e->s) : 0; edit_clip_own();
        }
        return 1;
    }
    if (ctrl && lat == XK_x) {
        if (has_sel) {
            edit_undo_save(e);
            int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
            int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
            free(edit_clip); edit_clip = malloc(b - a + 1);
            if (edit_clip) { memcpy(edit_clip, e->s + a, b - a); edit_clip[b-a] = 0; edit_clip_len = b - a; edit_clip_own(); }
            else edit_clip_len = 0;
            memmove(e->s + a, e->s + b, (size_t)(len - b + 1));
            e->cur = a;
            e->sel_start = e->sel_end = -1;
        }
        return 1;
    }
    if (ctrl && lat == XK_v) {
        if (edit_clip && edit_clip_len) {
            edit_undo_save(e);
            if (has_sel) {
                int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
            int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
                memmove(e->s + a, e->s + b, (size_t)(len - b + 1));
                e->cur = a;
                e->sel_start = e->sel_end = -1;
                len = (int)strlen(e->s);
            }
            if (len + (int)edit_clip_len < (int)sizeof(e->s) - 1) {
                memmove(e->s + e->cur + edit_clip_len, e->s + e->cur, (size_t)(len - e->cur + 1));
                memcpy(e->s + e->cur, edit_clip, edit_clip_len);
                e->cur += (int)edit_clip_len;
            }
        }
        return 1;
    }
    int shift = (st & ShiftMask) != 0;
    if (ctrl && lat == XK_z) {
        if (edit_undo_valid) {
            char tmp[600];
            int cur = edit_undo_cur;          /* cursor before the undone action */
            snprintf(tmp, sizeof tmp, "%s", e->s);
            snprintf(e->s, sizeof e->s, "%s", edit_undo_buf);
            snprintf(edit_undo_buf, sizeof edit_undo_buf, "%s", tmp);
            edit_undo_cur = e->cur;           /* remember cursor for redo */
            if (cur < 0) cur = 0;
            if (cur > (int)strlen(e->s)) cur = (int)strlen(e->s);
            e->cur = cur;
            e->sel_start = e->sel_end = -1;
        }
        return 1;
    }
    if (ks == XK_BackSpace) {
        /* save undo */
        edit_undo_save(e);
        if (has_sel) {
            int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
            int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
            memmove(e->s + a, e->s + b, (size_t)(len - b + 1));
            e->cur = a;
            e->sel_start = e->sel_end = -1;
        } else if (e->cur > 0) {
            int p = u8prev(e->s, e->cur);
            memmove(e->s + p, e->s + e->cur, (size_t)(len - e->cur + 1));
            e->cur = p;
        }
        return 1;
    }
    if (ks == XK_Delete || ks == XK_KP_Delete) {
        if (has_sel) {
            edit_undo_save(e);
            int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
            int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
            memmove(e->s + a, e->s + b, (size_t)(len - b + 1));
            e->cur = a;
            e->sel_start = e->sel_end = -1;
        } else if (e->cur < len) {
            edit_undo_save(e);
            int q = u8nexti(e->s, e->cur);
            memmove(e->s + e->cur, e->s + q, (size_t)(len - q + 1));
        }
        return 1;
    }
    if (ks == XK_Left) {
        if (shift) {
            if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
            if (e->cur > 0) e->cur = u8prev(e->s, e->cur);
            e->sel_end = e->cur;
            if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
        } else {
            if (has_sel) e->cur = e->sel_start;
            else if (e->cur > 0) e->cur = u8prev(e->s, e->cur);
            e->sel_start = e->sel_end = -1;
        }
        return 1;
    }
    if (ks == XK_Right) {
        if (shift) {
            if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
            if (e->cur < len) e->cur = u8nexti(e->s, e->cur);
            e->sel_end = e->cur;
            if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
        } else {
            if (has_sel) e->cur = e->sel_end;
            else if (e->cur < len) e->cur = u8nexti(e->s, e->cur);
            e->sel_start = e->sel_end = -1;
        }
        return 1;
    }
    if (ks == XK_Home) {
        if (shift) {
            if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
            e->cur = 0; e->sel_end = e->cur;
            if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
        } else { e->cur = 0; e->sel_start = e->sel_end = -1; }
        return 1;
    }
    if (ks == XK_End) {
        if (shift) {
            if (e->sel_start < 0) { e->sel_start = e->sel_end = e->cur; }
            e->cur = len; e->sel_end = e->cur;
            if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
        } else { e->cur = len; e->sel_start = e->sel_end = -1; }
        return 1;
    }
    if (ks == XK_Escape) return 0; /* let caller handle */
    /* typing */
    if (n > 0 && !(st & (ControlMask | Mod1Mask)) && (unsigned char)txt[0] >= 0x20 &&
        txt[0] != 0x7f) {
        edit_undo_save(e);
        if (e->sel_start >= 0 && e->sel_end > e->sel_start) {
            int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
            int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
            memmove(e->s + a, e->s + b, (size_t)(len - b + 1));
            e->cur = a;
            e->sel_start = e->sel_end = -1;
            len = (int)strlen(e->s);
        }
        if (len + n < (int)sizeof(e->s) - 1) {
            memmove(e->s + e->cur + n, e->s + e->cur, (size_t)(len - e->cur + 1));
            memcpy(e->s + e->cur, txt, (size_t)n);
            e->cur += n;
        }
        return 1;
    }
    return 0;
}
static void edit_click(Edit *e, int relx) {
    int x = relx + e->off - 6, best = 0, bd = 1 << 30;
    for (int i = 0;; i = u8nexti(e->s, i)) {
        int d = abs(text_wn(e->s, i) - x);
        if (d < bd) { bd = d; best = i; }
        if (!e->s[i]) break;
    }
    e->cur = best;
    e->sel_start = e->sel_end = -1;
    edit_drag_anchor = best;
}
static int cursor_blink_visible = 1;
static void edit_draw(Drawable d, int x, int y, int w, int h, Edit *e, int focused) {
    fill(d, x, y, w, h, 0x1a1a1a);
    frame(d, x, y, w, h, focused ? C_ACC : C_LINE);
    int tw = text_w(e->s), cx = text_wn(e->s, e->cur), avail = w - 14;
    if (cx - e->off > avail) e->off = cx - avail;
    if (cx - e->off < 0) e->off = cx;
    if (e->off > 0 && tw - e->off < avail) e->off = tw > avail ? tw - avail : 0;
    XRectangle r = {(short)(x + 3), (short)(y + 1), (unsigned short)(w - 6), (unsigned short)(h - 2)};
    XSetClipRectangles(dpy, gc, 0, 0, &r, 1, Unsorted);
    if (focused && e->sel_start >= 0 && e->sel_end >= 0 && e->sel_start != e->sel_end && e->s[0]) {
        int a = e->sel_start < e->sel_end ? e->sel_start : e->sel_end;
        int b = e->sel_start < e->sel_end ? e->sel_end : e->sel_start;
        int x0 = x + 6 - e->off + text_wn(e->s, a);
        int x1 = x + 6 - e->off + text_wn(e->s, b);
        if (x1 > x0) fill(d, x0, y + 4, x1 - x0, h - 8, C_SEL);
    }
    draw_text(d, x + 6 - e->off, y + h / 2, e->s, C_TEXT);
    if (focused && cursor_blink_visible) fill(d, x + 6 - e->off + cx, y + 4, 2, h - 8, 0xffffff);
    XSetClipMask(dpy, gc, None);
}

/* ---------------------------------------------------- application state */

typedef struct {
    char *name;
    off_t size;
    time_t mtime;
    int is_dir, is_link;
    int mark; /* selection state while re-sorting */
} Entry;

static Entry *ents;
static int nents, capents;
static unsigned char *sel;
static char cwd[PATH_MAX];
static char arc_base[PATH_MAX]; /* display name of current archive */
static char arc_parent_dir[PATH_MAX]; /* parent dir of top-level archive */
static char arc_top_name[PATH_MAX]; /* basename of top-level archive */

/* ---------- text viewer state ---------- */
static int text_mode;
static char text_path[PATH_MAX];
static char *text_buf;
static size_t text_len, text_cap;
static size_t text_cur;          /* cursor byte offset */
static size_t text_sel0, text_sel1; /* selection range [sel0,sel1), sel0==sel1 means none */
static int text_has_sel;
static int text_scroll_y;        /* first visible logical line */
static int text_scroll_x;       /* horizontal char offset */
static int text_modified;
static char *text_clip;         /* internal clipboard */
static size_t text_clip_len;
static long cursor_blink_last = 0;

/* visual (wrapped) rows */
static size_t *vrows;
static int vrow_n, vrow_cap;

/* search state */
static Edit search_ed;
static int search_active;
static int search_pending;      /* debounce: do not rescan on every keystroke */
static long search_due;
static int hover_sb = -1;
static long hover_sb_clear_at = 0;
static size_t search_origin_cur;
static int search_origin_has_sel;
static size_t search_origin_sel0, search_origin_sel1;
static int search_origin_saved;
static size_t *search_hits;
static int search_nhits, search_hitcap;
static int search_hit_idx;
/* saveas uses standard ask() dialog */

/* undo/redo state */
typedef struct { int type; size_t pos; size_t len; char *text; } UndoRec;
static UndoRec *undo_stack; static int undo_n, undo_cap;
static UndoRec *redo_stack; static int redo_n, redo_cap;
/* forward declarations */
static int is_text_name(const char *name);
static int looks_text_file(const char *path);
static void text_open(const char *path);
static void text_insert(const char *s, size_t n);
static int text_close(void);
static void text_key(XKeyEvent *ke);
static void draw_text_view(void);
static void text_byte_at_xy(int x, int y, size_t *out_pos);
static void draw_button(int x, int y, int w, int h, int icon, int hov);
static void get_key(XKeyEvent *ke, XIC ic, KeySym *ks, KeySym *lat, char *b, int *n);
static void handle_event(XEvent *ev);
static void undo_clear_stack(UndoRec **st, int *n, int *cap);
static void undo_push(int type, size_t pos, size_t len, char *text_owned);
static void text_undo(void);
static void text_redo(void);
static int text_close(void);
static void text_save(void);
static void text_save_as(const char *newname);
static void text_save_as_prompt(void);
static void rebuild_vrows(void);
static const char *base_of(const char *p);
static size_t logical_line_end(size_t start);
static void text_search_clear(void);
static void text_do_find(void);
static void text_search_next(void);
static void text_search_prev(void);
static void text_select_match(int i);
/* Archive browsing: cwd becomes a synthetic "/path/a.zip/sub/dir" while the
 * real archive and its inner subpath are kept separately. */
static int in_archive;
static char arc_path[PATH_MAX], arc_sub[PATH_MAX];
static char trash_files[PATH_MAX], trash_info[PATH_MAX];
static int cur = -1, anchor = -1, scroll_row;
static int sort_col, sort_desc; /* 0 name, 1 size, 2 date */
static int show_hidden;
static int dirty = 1;
/* Grown only as history is actually used: typical 5 entries cost 20 KB
 * instead of the 128 KB a static 32×PATH_MAX array reserved unconditionally. */
static char (*hist)[PATH_MAX];
static int hist_cap, hist_n, hist_pos = -1;
static int hover_btn = -1;
static int drag_sb;

static Edit pathed;

/* Drop focus from the address bar and clear its selection highlight. */
static void edit_blur(void) {
    if (!edit_active && pathed.sel_start < 0 && pathed.sel_end < 0) return;
    edit_active = 0;
    pathed.sel_start = pathed.sel_end = -1;
    pathed.sel_anchor = -1;
    edit_drag_anchor = -1;
    dirty = 1;
}


static char msg[300];
static long t_msg;
static char typebuf[64];
static long t_type;
static long t_reload;
static long t_click;
static int click_idx = -1;

static char **clip;
static int clip_n, clip_cut;

static void set_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    t_msg = now_ms() + 6000;
    dirty = 1;
}

static void full_path(char *out, size_t osz, const char *dir, const char *name) {
    snprintf(out, osz, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", name);
}
static int exists_lstat(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}
static int under(const char *path, const char *dir) {
    size_t n = strlen(dir);
    if (!strcmp(dir, "/")) return 1;
    return !strncmp(path, dir, n) && (path[n] == 0 || path[n] == '/');
}

/* --------------------------------------------------------------- listing */

static int shquote(const char *s, char *out, size_t osz);
static int load_archive(void);

static int natcmp(const char *a, const char *b) {
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
    while (*p && *q) {
        if (isdigit(*p) && isdigit(*q)) {
            while (*p == '0' && isdigit(p[1])) p++;
            while (*q == '0' && isdigit(q[1])) q++;
            const unsigned char *pe = p, *qe = q;
            while (isdigit(*pe)) pe++;
            while (isdigit(*qe)) qe++;
            long lp = pe - p, lq = qe - q;
            if (lp != lq) return lp < lq ? -1 : 1;
            int c = strncmp((const char *)p, (const char *)q, (size_t)lp);
            if (c) return c < 0 ? -1 : 1;
            p = pe; q = qe;
            continue;
        }
        int ca = u8next(&p), cb = u8next(&q);
        ca = (int)towlower((wint_t)ca);
        cb = (int)towlower((wint_t)cb);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (*p) return 1;
    if (*q) return -1;
    return strcmp(a, b);
}
static int ent_cmp(const void *x, const void *y) {
    const Entry *a = x, *b = y;
    if (a->is_dir != b->is_dir) return b->is_dir - a->is_dir;
    int c = 0;
    if (sort_col == 1) c = a->size < b->size ? -1 : a->size > b->size;
    else if (sort_col == 2) c = a->mtime < b->mtime ? -1 : a->mtime > b->mtime;
    if (c) return sort_desc ? -c : c;
    c = natcmp(a->name, b->name);
    return (sort_desc && sort_col == 0) ? -c : c;
}
/* Folder sizes: "du" runs in the background for the current folder; until a
 * size is known it is -1 (shown as "..."). Sizes already found are cached so
 * that a reload does not make them flicker. */
typedef struct { char *name; off_t size; } DuSize;
static DuSize *duc;
static int duc_n, duc_cap;
static pid_t du_pid;
static int du_fd = -1, du_stale, du_n;
static char du_cwd[PATH_MAX], du_buf[PATH_MAX + 256];
static void duc_clear(void) {
    for (int i = 0; i < duc_n; i++) free(duc[i].name);
    duc_n = 0;
}
static void duc_set(const char *name, off_t size) {
    for (int i = 0; i < duc_n; i++)
        if (!strcmp(duc[i].name, name)) { duc[i].size = size; return; }
    if (duc_n == duc_cap) {
        duc_cap = duc_cap ? duc_cap * 2 : 64;
        DuSize *nd = realloc(duc, sizeof(DuSize) * (size_t)duc_cap);
        if (!nd) exit(1);
        duc = nd;
    }
    char *nm = strdup(name);
    if (!nm) exit(1);
    duc[duc_n].name = nm;
    duc[duc_n++].size = size;
}
/* Name hash used while a listing is being built.  arc_add_listed() used to
 * call find_ent() (linear) for every archive member, which made opening a
 * large ISO/archive O(n^2).  The hash is reset in free_ents() and is only
 * consulted during loading (indices are stable until the final qsort). */
static int *arc_seen;
static unsigned arc_seen_cap, arc_seen_n;
static unsigned arc_hash(const char *s) {
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}
static void arc_seen_reset(void) {
    free(arc_seen);
    arc_seen = NULL;
    arc_seen_cap = arc_seen_n = 0;
}
static void arc_seen_insert(int idx) {
    unsigned mask = arc_seen_cap - 1;
    unsigned h = arc_hash(ents[idx].name) & mask;
    while (arc_seen[h]) h = (h + 1) & mask;
    arc_seen[h] = idx + 1;
    arc_seen_n++;
}
static void arc_seen_add(int idx) {
    if (!arc_seen_cap || arc_seen_n * 2 >= arc_seen_cap) {
        unsigned nc = arc_seen_cap ? arc_seen_cap * 2 : 256;
        int *old = arc_seen;
        unsigned oldcap = arc_seen_cap;
        int *nh = calloc(nc, sizeof(int));
        if (!nh) return;                 /* out of memory: fall back to no cache */
        arc_seen = nh; arc_seen_cap = nc; arc_seen_n = 0;
        for (unsigned i = 0; i < oldcap; i++)
            if (old[i]) arc_seen_insert(old[i] - 1);
        free(old);
    }
    arc_seen_insert(idx);
}
static int arc_seen_has(const char *name) {
    if (!arc_seen_cap) return 0;
    unsigned mask = arc_seen_cap - 1;
    unsigned h = arc_hash(name) & mask;
    while (arc_seen[h]) {
        if (!strcmp(ents[arc_seen[h] - 1].name, name)) return 1;
        h = (h + 1) & mask;
    }
    return 0;
}
static void free_ents(void) {
    for (int i = 0; i < nents; i++) free(ents[i].name);
    nents = 0;
    arc_seen_reset();
}
static Entry *add_ent(const char *name, off_t size, time_t mtime, int is_dir) {
    if (nents == capents) {
        capents = capents ? capents * 2 : 256;
        ents = realloc(ents, sizeof(Entry) * (size_t)capents);
        sel = realloc(sel, (size_t)capents);
        if (!ents || !sel) exit(1);
    }
    Entry *e = &ents[nents++];
    e->name = strdup(name);
    if (!e->name) { nents--; exit(1); }
    e->size = size;
    e->mtime = mtime;
    e->is_dir = is_dir;
    e->is_link = 0;
    arc_seen_add(nents - 1);
    return e;
}
static int load_dir(void) {
    if (in_archive) return load_archive();
    DIR *d = opendir(cwd);
    if (!d) return 0;
    free_ents();
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *n = de->d_name;
        if (!strcmp(n, ".") || !strcmp(n, "..")) continue;
        if (!show_hidden && n[0] == '.') continue;
        char p[PATH_MAX];
        full_path(p, sizeof p, cwd, n);
        struct stat st, ls;
        if (lstat(p, &ls) != 0) continue;
        st = ls;
        int link = S_ISLNK(ls.st_mode);
        if (link && stat(p, &st) != 0) st = ls;
        Entry *e = add_ent(n, S_ISDIR(st.st_mode) ? -1 : st.st_size,
                           ls.st_mtime, S_ISDIR(st.st_mode));
        e->is_link = link;
    }
    closedir(d);
    if (!strcmp(du_cwd, cwd))
        for (int i = 0; i < nents; i++)
            if (ents[i].is_dir)
                for (int k = 0; k < duc_n; k++)
                    if (!strcmp(duc[k].name, ents[i].name)) { ents[i].size = duc[k].size; break; }
    du_stale = 1;
    qsort(ents, (size_t)nents, sizeof(Entry), ent_cmp);
    if (sel) memset(sel, 0, (size_t)capents);
    cur = anchor = -1;
    return 1;
}
static int find_ent(const char *name) {
    for (int i = 0; i < nents; i++)
        if (!strcmp(ents[i].name, name)) return i;
    return -1;
}

/* geometry of the list */
static int row_h(void) { return font_h + 8 < 22 ? 22 : font_h + 8; }
static int list_x(void) { return SB_W; }
static int list_y(void) { return TB_H + HDR_H; }
static int list_w(void) { return win_w - SB_W; }
static int list_h(void) { return win_h - list_y() - ST_H; }
static int view_rows(void) { int n = list_h() / row_h(); return n < 1 ? 1 : n; }
static void clamp_scroll(void) {
    int mx = nents - view_rows();
    scroll_row = clampi(scroll_row, 0, mx < 0 ? 0 : mx);
}
static void ensure_visible(int i) {
    if (i < 0) return;
    if (i < scroll_row) scroll_row = i;
    else if (i >= scroll_row + view_rows()) scroll_row = i - view_rows() + 1;
    clamp_scroll();
}

static void set_title(void) {
    char t[PATH_MAX + 40];
    if (text_mode) {
        snprintf(t, sizeof t, "%s%s", base_of(text_path), text_modified ? " *" : "");
    } else if (in_archive) {
        if (arc_top_name[0]) snprintf(t, sizeof t, "[%s]", arc_top_name);
        else snprintf(t, sizeof t, "archive");
    } else {
        const char *b = strrchr(cwd, '/');
        b = (b && b[1]) ? b + 1 : cwd;
        snprintf(t, sizeof t, "%s", b);
    }
    XChangeProperty(dpy, mainwin, A_NAME, A_UTF8, 8, PropModeReplace, (unsigned char *)t, (int)strlen(t));
    XStoreName(dpy, mainwin, t);
}

/* inotify and mounts */
static int ifd = -1, iwatch = -1, mounts_fd = -1;

static void watch_cwd(void) {
    if (ifd < 0) return;
    if (iwatch >= 0) { inotify_rm_watch(ifd, iwatch); iwatch = -1; }
    if (in_archive) return;          /* synthetic path: nothing to watch */
    iwatch = inotify_add_watch(ifd, cwd,
                               IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_MODIFY |
                                   IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_CLOSE_WRITE);
}

/* History is shared by real folders and archive roots (which are real files). */
static void hist_push(const char *rp) {
    if (!(hist_pos >= 0 && !strcmp(hist[hist_pos], rp))) {
        int target = hist_pos + 1;
        if (target >= HIST_CAP) {
            memmove(hist[0], hist[1], sizeof hist[0] * (HIST_CAP - 1));
            target = HIST_CAP - 1;
            hist_n = HIST_CAP;
        }
        if (target >= hist_cap) {
            int nc = hist_cap ? hist_cap : 8;
            while (nc <= target && nc < HIST_CAP) nc *= 2;
            if (nc > HIST_CAP) nc = HIST_CAP;
            char (*nh)[PATH_MAX] = realloc(hist, sizeof *nh * (size_t)nc);
            if (nh) { hist = nh; hist_cap = nc; }
        }
        if (target < hist_cap) {
            snprintf(hist[target], PATH_MAX, "%s", rp);
            hist_pos = target;
            hist_n = target + 1;
        }
    }
}

/* --------------------------------------------------------------- archives */

static int go(const char *path, int push, const char *select_name);

static char *arc_tmpfile, *arc_tmpdir; /* temp backing for current nested level */
typedef struct { char path[PATH_MAX], sub[PATH_MAX], base[PATH_MAX]; char *tmpfile, *tmpdir; char sel[256]; } ArcFrame;
#define ARC_MAX_DEPTH 8
static ArcFrame arcstk[ARC_MAX_DEPTH];
static int arcsp;

static void arc_sync_cwd(void) {
    if (!in_archive) return;
    if (arc_parent_dir[0] && arc_base[0]) {
        if (arc_sub[0]) snprintf(cwd, sizeof cwd, "%s/%s/%s", arc_parent_dir, arc_base, arc_sub);
        else snprintf(cwd, sizeof cwd, "%s/%s", arc_parent_dir, arc_base);
    } else {
        if (arc_sub[0]) snprintf(cwd, sizeof cwd, "%s/%s", arc_base, arc_sub);
        else snprintf(cwd, sizeof cwd, "%s", arc_base);
    }
}
static void arc_cleanup_current(void) {
    if (arc_tmpfile) { unlink(arc_tmpfile); free(arc_tmpfile); arc_tmpfile = NULL; }
    if (arc_tmpdir) { rmdir(arc_tmpdir); free(arc_tmpdir); arc_tmpdir = NULL; }
}
static void arc_leave_all(void) {
    arc_cleanup_current();
    while (arcsp > 0) {
        arcsp--;
        if (arcstk[arcsp].tmpfile) { unlink(arcstk[arcsp].tmpfile); free(arcstk[arcsp].tmpfile); arcstk[arcsp].tmpfile = NULL; }
        if (arcstk[arcsp].tmpdir) { rmdir(arcstk[arcsp].tmpdir); free(arcstk[arcsp].tmpdir); arcstk[arcsp].tmpdir = NULL; }
    }
    in_archive = 0;
    arc_path[0] = arc_sub[0] = arc_base[0] = 0;
}
static int ends_with_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    if (b > a) return 0;
    for (size_t i = 0; i < b; i++)
        if (tolower((unsigned char)s[a - b + i]) != tolower((unsigned char)suf[i])) return 0;
    return 1;
}
/* Broad signature check plus extension fallback. 7z does the actual parsing;
 * this only decides whether Enter should try to browse a file as an archive. */
static int looks_like_archive(const char *p) {
    static const char *exts[] = {
        ".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst", ".tar.lzma", ".tar.lz",
        ".zip", ".7z", ".rar", ".tar", ".tgz", ".tbz2", ".txz", ".tzst",
        ".gz", ".bz2", ".xz", ".zst", ".lzma", ".lz", ".cab", ".iso", ".arj",
        ".lzh", ".lha", ".cpio", ".rpm", ".deb", ".jar", ".war", ".ear",
        ".apk", ".docx", ".xlsx", ".pptx", ".odt", ".ods", ".odp", ".epub",
        ".ipa", ".xpi", ".crx", ".whl", ".egg", ".nupkg", ".vsix", ".kmz",
        ".cbz", ".cbr", ".zipx", ".sfx", NULL
    };
    for (int i = 0; exts[i]; i++) if (ends_with_ci(p, exts[i])) return 1;
    int fd = open(p, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char h[512];
    ssize_t n = pread(fd, h, sizeof h, 0);
    close(fd);
    if (n < 8) return 0;
    if (!memcmp(h, "PK\003\004", 4) || !memcmp(h, "PK\005\006", 4) || !memcmp(h, "PK\007\008", 4)) return 1;
    if (!memcmp(h, "7z\274\257'\034", 6)) return 1;
    if (!memcmp(h, "Rar!\032\007", 5)) return 1;
    if (h[0] == 0x1f && h[1] == 0x8b) return 1;
    if (h[0] == 'B' && h[1] == 'Z' && h[2] == 'h') return 1;
    if (!memcmp(h, "\3757zXZ\000", 6)) return 1;
    if (!memcmp(h, "\050\265\057\375", 4)) return 1;
    if (n >= 262 && !memcmp(h + 257, "ustar", 5)) return 1;
    if (!memcmp(h, "!<arch>\n", 8)) return 1;
    if (!memcmp(h, "MSCF", 4)) return 1;
    if (!memcmp(h, "070701", 6) || !memcmp(h, "070702", 6)) return 1;
    if (n > 4 && h[0] == '-' && h[1] == 'l' && h[2] == 'h' && h[4] == '-') return 1;
    fd = open(p, O_RDONLY);
    if (fd >= 0) {
        char iso[5] = "";
        if (pread(fd, iso, 5, 32769) == 5 && !memcmp(iso, "CD001", 5)) { close(fd); return 1; }
        close(fd);
    }
    return 0;
}
static time_t arc_date(const char *s) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (!strptime(s, "%Y-%m-%d %H:%M:%S", &tm)) return 0;
    return mktime(&tm);
}
/* One block from `7z l -slt`. Only direct children of arc_sub become entries;
 * deeper paths contribute a synthetic folder so navigation works level by level. */
static void arc_add_listed(const char *raw, int folder, off_t size, const char *date) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s", raw);
    for (char *c = path; *c; c++) if (*c == '\\') *c = '/';
    while (!strncmp(path, "./", 2)) memmove(path, path + 2, strlen(path + 2) + 1);
    size_t plen = strlen(path);
    while (plen && path[plen - 1] == '/') path[--plen] = 0;
    if (!plen) return;
    /* 7z reports "Folder = +/-" for some formats, but others (e.g. ar/.deb)
     * omit it. Treat unknown as file unless the name explicitly ends with '/'. */
    int is_dir = (folder == 1) || raw[strlen(raw) - 1] == '/';
    size_t slen = strlen(arc_sub);
    if (slen) {
        if (strncmp(path, arc_sub, slen) || path[slen] != '/') return;
        memmove(path, path + slen + 1, strlen(path + slen + 1) + 1);
    }
    if (!*path || !strcmp(path, ".")) return;
    if (path[0] == '.' && !show_hidden) return;
    char *slash = strchr(path, '/');
    if (slash) {
        *slash = 0;
        if (*path && !arc_seen_has(path)) add_ent(path, -1, 0, 1);
        return;
    }
    if (arc_seen_has(path)) return;
    add_ent(path, is_dir ? -1 : size, arc_date(date), is_dir);
}
static int is_tar_name(const char *p) {
    if (ends_with_ci(p, ".tar")) return 1;
    const char *exts[] = {".tar.gz",".tgz",".tar.bz2",".tbz2",".tar.xz",".txz",
                          ".tar.zst",".tzst",".tar.lzma",".tlz",".tar.lz",".tlzip",NULL};
    for (int i = 0; exts[i]; i++) if (ends_with_ci(p, exts[i])) return 1;
    return 0;
}
static int is_ar_name(const char *p) {
    return ends_with_ci(p, ".deb") || ends_with_ci(p, ".ar") || ends_with_ci(p, ".a");
}
/* Run argv with its stdout on a pipe.  No shell is involved, so archive
 * names never need quoting and cannot be reinterpreted. */
static FILE *pipe_argv(pid_t *out_pid, char *const argv[], const char *workdir) {
    int p[2];
    if (pipe(p) < 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return NULL; }
    if (pid == 0) {
        close(p[0]);
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        int err = open("/dev/null", O_WRONLY);
        if (err >= 0) dup2(err, 2);
        dup2(p[1], 1);
        if (workdir && chdir(workdir) != 0) _exit(127);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    FILE *f = fdopen(p[0], "r");
    if (!f) {
        close(p[0]);
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return NULL;
    }
    *out_pid = pid;
    return f;
}
static int close_pipe(FILE *f, pid_t pid) {
    if (!f) return -1;
    fclose(f);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) return -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
/* Synchronous fork/exec used where the result is needed immediately (opening
 * a nested archive).  Replaces system()/popen() with a shell. */
static int run_wait_io(char *const argv[], const char *workdir, const char *outfile) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        if (outfile) {
            int ofd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (ofd < 0) _exit(127);
            dup2(ofd, 1);
            if (ofd != 1) close(ofd);
        }
        int err = open("/dev/null", O_WRONLY);
        if (err >= 0) dup2(err, 2);
        if (workdir && chdir(workdir) != 0) _exit(127);
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) return -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int load_tar(void) {
    /* GNU tar lists and reads compressed tarballs transparently. */
    char *av[] = {"tar", "-tvf", arc_path, NULL};
    pid_t lp = 0;
    FILE *f = pipe_argv(&lp, av, NULL);
    if (!f) { set_msg("Cannot run tar to list the archive"); return 0; }
    free_ents();
    du_stale = 1;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (l < 10) continue;
        /* Typical: drwxr-xr-x user/group   0 2026-11-19 21:03 path/ */
        char mode[16], date[32], tstr[16], path[PATH_MAX];
        unsigned long long sz = 0;
        int n = 0;
        /* Try "mode links ug sz yyyy-mm-dd hh:mm path" (GNU tar default) */
        if (sscanf(line, "%15s %*s %*s %llu %31s %15s %n", mode, &sz, date, tstr, &n) >= 4 && n > 0 && n < (int)l) {
            snprintf(path, sizeof path, "%s", line + n);
        } else {
            /* Fallback: last field is path */
            char *sp = strrchr(line, ' ');
            if (!sp || !sp[1]) continue;
            snprintf(path, sizeof path, "%s", sp + 1);
            mode[0] = (line[0] == 'd') ? 'd' : '-'; mode[1] = 0; date[0] = 0; sz = 0;
        }
        int folder = (mode[0] == 'd') || (l > 0 && line[l-1] == '/') || (path[strlen(path)-1] == '/');
        char dt[64] = "";
        if (date[0] && tstr[0]) snprintf(dt, sizeof dt, "%s %s:00", date, tstr);
        else if (date[0]) snprintf(dt, sizeof dt, "%s 00:00:00", date);
        arc_add_listed(path, folder ? 1 : 0, (off_t)sz, dt);
    }
    free(line);
    int rc = close_pipe(f, lp);
    qsort(ents, (size_t)nents, sizeof(Entry), ent_cmp);
    if (sel) memset(sel, 0, (size_t)capents);
    cur = anchor = -1;
    if (!nents && rc != 0) { set_msg("Cannot read tar archive"); return 0; }
    return 1;
}
static int load_ar(void) {
    /* ar t lists member names; reliable for .deb/.ar even when 7z output varies. */
    char *av[] = {"ar", "t", arc_path, NULL};
    pid_t lp = 0;
    FILE *f = pipe_argv(&lp, av, NULL);
    if (!f) return 0;
    free_ents();
    du_stale = 1;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (!l) continue;
        arc_add_listed(line, 0, 0, "");
    }
    free(line);
    int rc = close_pipe(f, lp);
    qsort(ents, (size_t)nents, sizeof(Entry), ent_cmp);
    if (sel) memset(sel, 0, (size_t)capents);
    cur = anchor = -1;
    if (!nents && rc != 0) return 0;
    return nents > 0 || rc == 0;
}
static int load_archive(void) {
    /* Compressed tarballs (.tar.xz/.tar.gz/...) are best listed as tar; 7z
     * only sees the outer compression stream (no file entries). */
    if (is_tar_name(arc_path)) return load_tar();
    /* .deb/.ar: prefer ar for reliable member listing across 7z versions. */
    if (is_ar_name(arc_path)) return load_ar();

    char *av[] = {"7z", "l", "-slt", "--", arc_path, NULL};
    pid_t lp = 0;
    FILE *f = pipe_argv(&lp, av, NULL);
    if (!f) { set_msg("Cannot run 7z to list the archive"); return 0; }
    free_ents();
    du_stale = 1;
    char *line = NULL;
    size_t cap = 0;
    int listing = 0;
    char path[PATH_MAX] = "", date[64] = "", atype[64] = "";
    int folder = -1;
    off_t size = 0;
    while (getline(&line, &cap, f) >= 0) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        /* 7z uses "----------" (entries), "----" (ar/deb sections) or "--"
         * (sub-sections) as separators. Treat any run of 2+ dashes as a boundary. */
        if (l >= 2 && line[0] == '-') {
            int all = 1;
            for (size_t i = 1; i < l; i++) if (line[i] != '-') { all = 0; break; }
            if (all) { listing = 1; continue; }
        }
        if (!listing) {
            /* Capture archive type from header in case we need a fallback. */
            if (!strncmp(line, "Type = ", 7)) snprintf(atype, sizeof atype, "%s", line + 7);
            continue;
        }
        if (!strncmp(line, "Path = ", 7)) {
            if (*path) arc_add_listed(path, folder, size, date);
            snprintf(path, sizeof path, "%s", line + 7);
            date[0] = 0; folder = -1; size = 0;
        } else if (!strncmp(line, "Folder = ", 9)) folder = line[9] == '+';
        else if (!strncmp(line, "Attributes = ", 13)) {
            if (strchr(line + 13, 'D')) folder = 1;
        } else if (!strncmp(line, "Mode = ", 7)) {
            if (line[7] == 'd') folder = 1;
            else if (folder < 0) folder = 0;
        } else if (!strncmp(line, "Size = ", 7)) size = (off_t)strtoll(line + 7, NULL, 10);
        else if (!strncmp(line, "Modified = ", 11)) snprintf(date, sizeof date, "%s", line + 11);
        else if (!*line && *path) {
            arc_add_listed(path, folder, size, date);
            path[0] = 0; date[0] = 0; folder = -1; size = 0;
        }
    }
    if (*path) arc_add_listed(path, folder, size, date);
    free(line);
    int rc = close_pipe(f, lp);
    /* Plain compressed streams (xz/gz/bz2/zst) look like archives to 7z but
     * have no member entries; if it's a tar stream, list it as tar. */
    if (nents == 0 && (is_tar_name(arc_path) ||
        !strcmp(atype, "xz") || !strcmp(atype, "gzip") || !strcmp(atype, "bzip2") || !strcmp(atype, "zstd"))) {
        return load_tar();
    }
    /* Fallback for ar/deb when 7z output is unusual. */
    if (nents == 0 && (!strcmp(atype, "Ar") || is_ar_name(arc_path))) {
        if (load_ar()) return 1;
    }
    qsort(ents, (size_t)nents, sizeof(Entry), ent_cmp);
    if (sel) memset(sel, 0, (size_t)capents);
    cur = anchor = -1;
    if (!nents && rc != 0) { set_msg("Cannot read archive: 7z failed"); return 0; }
    return 1;
}
/* Extract one member of the current archive into a fresh temp dir (flat).
 * outdir/outfile are filled on success; caller owns the temp dir/file. */
static int arc_extract_flat(const char *member, const char *name, char *outdir, size_t dsz, char *outfile, size_t fsz) {
    char tmpl[] = "/tmp/xfiles-arc-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) { set_msg("Cannot create temporary folder"); return 0; }
    snprintf(outfile, fsz, "%s/%s", dir, name);
    int rc;
    if (is_tar_name(arc_path)) {
        char *av[] = {"tar", "--no-wildcards", "-xOf", arc_path, "--", (char *)member, NULL};
        rc = run_wait_io(av, NULL, outfile);
    } else if (is_ar_name(arc_path)) {
        /* ar x extracts into CWD; extract the single member by name. */
        char *av[] = {"ar", "x", arc_path, "--", (char *)member, NULL};
        rc = run_wait_io(av, dir, NULL);
    } else {
        /* -e: extract without directory names (flat) into outdir. */
        char od[PATH_MAX + 4];
        snprintf(od, sizeof od, "-o%s", dir);
        char *av[] = {"7z", "e", "-y", "-bso0", "-bsp0", od, "--", arc_path, "--", (char *)member, NULL};
        rc = run_wait_io(av, NULL, NULL);
    }
    if (rc != 0) { unlink(outfile); rmdir(dir); set_msg("Cannot extract %s from archive", name); return 0; }
    if (access(outfile, F_OK) != 0) {
        /* Some tools name the output after basename(member). */
        const char *bn = strrchr(member, '/'); bn = bn ? bn + 1 : member;
        char alt[PATH_MAX];
        snprintf(alt, sizeof alt, "%s/%s", dir, bn);
        if (strcmp(alt, outfile) != 0 && access(alt, F_OK) == 0)
            rename(alt, outfile);
    }
    if (access(outfile, F_OK) != 0) { rmdir(dir); set_msg("Extracted file not found: %s", name); return 0; }
    snprintf(outdir, dsz, "%s", dir);
    return 1;
}
static int arc_enter_nested(const char *member, const char *name) {
    if (arcsp >= ARC_MAX_DEPTH) { set_msg("Archive nesting too deep"); return 0; }
    char dir[PATH_MAX], file[PATH_MAX];
    if (!arc_extract_flat(member, name, dir, sizeof dir, file, sizeof file)) return 0;

    ArcFrame *f = &arcstk[arcsp++];
    snprintf(f->path, sizeof f->path, "%s", arc_path);
    snprintf(f->sub, sizeof f->sub, "%s", arc_sub);
    snprintf(f->base, sizeof f->base, "%s", arc_base);
    snprintf(f->sel, sizeof f->sel, "%s", name);
    f->tmpfile = arc_tmpfile;
    f->tmpdir = arc_tmpdir;

    snprintf(arc_path, sizeof arc_path, "%s", file);
    arc_sub[0] = 0;
    snprintf(arc_base, sizeof arc_base, "%s/%s", f->base, name);
    arc_tmpfile = strdup(file);
    arc_tmpdir = strdup(dir);
    in_archive = 1;
    arc_sync_cwd();
    if (!load_dir()) {
        arc_cleanup_current();
        arcsp--;
        snprintf(arc_path, sizeof arc_path, "%s", f->path);
        snprintf(arc_sub, sizeof arc_sub, "%s", f->sub);
        arc_tmpfile = f->tmpfile; arc_tmpdir = f->tmpdir;
        f->tmpfile = f->tmpdir = NULL;
        arc_sync_cwd();
        set_msg("Cannot read nested archive: %s", name);
        return 0;
    }
    edit_blur(); scroll_row = 0; typebuf[0] = 0;
    watch_cwd(); set_title();
    dirty = 1;
    return 1;
}
static int arc_enter(const char *file, int push, const char *select_name) {
    char rp[PATH_MAX];
    if (!realpath(file, rp)) { set_msg("Cannot open archive: %s", strerror(errno)); return 0; }
    struct stat st;
    if (stat(rp, &st) != 0 || !S_ISREG(st.st_mode) || !looks_like_archive(rp)) {
        set_msg("Not an archive: %s", rp); return 0;
    }
    char old_cwd[PATH_MAX]; snprintf(old_cwd, sizeof old_cwd, "%s", cwd);
    if (in_archive) arc_leave_all();
    edit_blur();
    arcsp = 0;
    arc_tmpfile = arc_tmpdir = NULL;
    snprintf(arc_path, sizeof arc_path, "%s", rp);
    arc_sub[0] = 0;
    const char *a = strrchr(rp, '/');
    a = a && a[1] ? a + 1 : rp;
    snprintf(arc_top_name, sizeof arc_top_name, "%s", a);
    snprintf(arc_base, sizeof arc_base, "[%s]", a);
    char parent[PATH_MAX]; snprintf(parent, sizeof parent, "%s", rp);
    char *sl = strrchr(parent, '/');
    if (sl) *sl = 0; else snprintf(parent, sizeof parent, ".");
    snprintf(arc_parent_dir, sizeof arc_parent_dir, "%s", parent);
    in_archive = 1;
    arc_sync_cwd();
    if (!load_dir()) {
        in_archive = 0; arc_path[0] = arc_sub[0] = 0; arc_base[0] = 0; arc_parent_dir[0] = arc_top_name[0] = 0;
        snprintf(cwd, sizeof cwd, "%s", old_cwd);
        set_msg("Cannot read archive: %s", base_of(rp));
        return 0;
    }
    if (push) hist_push(rp);
    edit_blur();
    scroll_row = 0;
    typebuf[0] = 0;
    watch_cwd();
    set_title();
    if (select_name) {
        int i = find_ent(select_name);
        if (i >= 0) { sel[i] = 1; cur = anchor = i; ensure_visible(i); }
    }
    dirty = 1;
    return 1;
}
static void arc_open_dir(const char *name) {
    char old[PATH_MAX], next[PATH_MAX];
    snprintf(old, sizeof old, "%s", arc_sub);
    if (arc_sub[0]) snprintf(next, sizeof next, "%s/%s", arc_sub, name);
    else snprintf(next, sizeof next, "%s", name);
    snprintf(arc_sub, sizeof arc_sub, "%s", next);
    edit_blur();
    arc_sync_cwd();
    if (!load_dir()) {
        snprintf(arc_sub, sizeof arc_sub, "%s", old);
        arc_sync_cwd(); load_dir();
        set_msg("Cannot open folder inside archive");
        return;
    }
    scroll_row = 0;
    typebuf[0] = 0;
    set_title();
    dirty = 1;
}
static void arc_up(void) {
    if (!arc_sub[0]) {
        if (arcsp > 0) {
            char selname[256];
            snprintf(selname, sizeof selname, "%s", arcstk[arcsp - 1].sel);
            arc_cleanup_current();
            arcsp--;
            ArcFrame *f = &arcstk[arcsp];
            snprintf(arc_path, sizeof arc_path, "%s", f->path);
            snprintf(arc_sub, sizeof arc_sub, "%s", f->sub);
            snprintf(arc_base, sizeof arc_base, "%s", f->base);
            arc_tmpfile = f->tmpfile; arc_tmpdir = f->tmpdir;
            f->tmpfile = f->tmpdir = NULL;
            in_archive = 1;
            arc_sync_cwd();
            load_dir();
            int i = find_ent(selname);
            if (i >= 0) { memset(sel, 0, (size_t)capents); sel[i] = 1; cur = anchor = i; ensure_visible(i); }
            set_title();
            dirty = 1;
            return;
        }
        char parent[PATH_MAX], name[256];
        snprintf(parent, sizeof parent, "%s", arc_path);
        char *s = strrchr(parent, '/');
        snprintf(name, sizeof name, "%s", s ? s + 1 : parent);
        if (s == parent) parent[1] = 0; else if (s) *s = 0;
        in_archive = 0; arc_path[0] = arc_sub[0] = 0;
        arc_tmpfile = arc_tmpdir = NULL;
        go(parent, 1, name);
        return;
    }
    char *s = strrchr(arc_sub, '/');
    if (s) *s = 0; else arc_sub[0] = 0;
    arc_sync_cwd();
    load_dir();
    set_title();
    dirty = 1;
}
static int arc_readonly(void) {
    if (!in_archive) return 0;
    set_msg("Editing files inside an archive is not supported");
    return 1;
}

static int go(const char *path, int push, const char *select_name);

static void reload(void) {
    char curname[PATH_MAX] = "";
    char **names = NULL;
    int nn = 0;
    if (cur >= 0 && cur < nents) snprintf(curname, sizeof curname, "%s", ents[cur].name);
    int total = 0;
    for (int i = 0; i < nents; i++) total += sel[i];
    if (total > 0 && total <= 300) {
        names = malloc(sizeof(char *) * (size_t)total);
        if (names) {
            for (int i = 0; i < nents; i++)
                if (sel[i]) {
                    char *nm = strdup(ents[i].name);
                    if (nm) names[nn++] = nm;
                }
        } else {
            total = 0;
        }
    }
    int sc = scroll_row;
    if (!load_dir() && !in_archive) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s", cwd);
        while (strlen(p) > 1) {
            char *s = strrchr(p, '/');
            if (!s) break;
            if (s == p) p[1] = 0; else *s = 0;
            DIR *d = opendir(p);
            if (d) { closedir(d); break; }
        }
        if (!go(p, 1, NULL)) go(home_dir(), 1, NULL);
        for (int i = 0; i < nn; i++) free(names[i]);
        free(names);
        return;
    }
    for (int k = 0; k < nn; k++) {
        int i = find_ent(names[k]);
        if (i >= 0) sel[i] = 1;
        free(names[k]);
    }
    free(names);
    if (curname[0]) { cur = find_ent(curname); anchor = cur; }
    scroll_row = sc;
    clamp_scroll();
    dirty = 1;
}

static int go(const char *path, int push, const char *select_name) {
    char rp[PATH_MAX];
    if (!realpath(path, rp)) {
        set_msg("Cannot open %s: %s", path, strerror(errno));
        return 0;
    }
    struct stat st;
    if (stat(rp, &st) != 0) {
        set_msg("Cannot open %s: %s", rp, strerror(errno));
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (S_ISREG(st.st_mode) && looks_like_archive(rp))
            return arc_enter(rp, push, select_name);
        set_msg("Not a folder: %s", rp);
        return 0;
    }
    if (access(rp, R_OK | X_OK) != 0) {
        set_msg("Cannot open %s: %s", rp, strerror(errno));
        return 0;
    }
    if (in_archive) arc_leave_all();
    char old[PATH_MAX];
    snprintf(old, sizeof old, "%s", cwd);
    snprintf(cwd, sizeof cwd, "%s", rp);
    if (!load_dir()) {
        snprintf(cwd, sizeof cwd, "%s", old);
        set_msg("Cannot open %s: %s", rp, strerror(errno));
        return 0;
    }
    if (push) hist_push(rp);
    edit_blur();
    scroll_row = 0;
    typebuf[0] = 0;
    watch_cwd();
    set_title();
    if (select_name) {
        int i = find_ent(select_name);
        if (i >= 0) {
            sel[i] = 1;
            cur = anchor = i;
            ensure_visible(i);
            scroll_row = clampi(i - view_rows() / 2, 0, nents > view_rows() ? nents - view_rows() : 0);
        }
    }
    dirty = 1;
    return 1;
}

static void go_up(void) {
    if (in_archive) { arc_up(); return; }
    if (!strcmp(cwd, "/")) return;
    char p[PATH_MAX], name[256];
    snprintf(p, sizeof p, "%s", cwd);
    char *s = strrchr(p, '/');
    if (!s) return;
    snprintf(name, sizeof name, "%s", s + 1);
    if (s == p) p[1] = 0; else *s = 0;
    go(p, 1, name);
}
static void go_hist(int dir) {
    int np = hist_pos + dir;
    if (np < 0 || np >= hist_n) return;
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", hist[np]);
    if (go(p, 0, NULL)) { hist_pos = np; return; }
    /* The folder vanished: drop the dead entry instead of leaving the
     * history pointer aimed at it. */
    memmove(&hist[np], &hist[np + 1], sizeof hist[0] * (size_t)(hist_n - np - 1));
    hist_n--;
    if (hist_pos >= np && hist_pos > 0) hist_pos--;
    if (hist_pos >= hist_n) hist_pos = hist_n - 1;
}

/* ----------------------------------------------------------------- drives */

typedef struct {
    char mp[256], name[96], dev[64], fs[24];
} Drive;
static Drive drives[8];
static int ndrives;

static void unescape_mount(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (s[0] == '\\' && isdigit((unsigned char)s[1]) && isdigit((unsigned char)s[2]) &&
            isdigit((unsigned char)s[3])) {
            *o++ = (char)(((s[1] - '0') << 6) | ((s[2] - '0') << 3) | (s[3] - '0'));
            s += 3;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}
/* Sticks appear under /media, /run/media/$USER or /mnt depending on the
 * distro and desktop settings. Accept a mount point directly under any of
 * those and use its last component as the label. */
static void run_media_root(char *out, size_t osz) {
    const char *u = getenv("USER");
    if (!u || !*u) {
        struct passwd *pw = getpwuid(getuid());
        u = pw ? pw->pw_name : NULL;
    }
    if (u && *u) snprintf(out, osz, "/run/media/%s", u);
    else out[0] = 0;
}
static const char *drive_label(const char *mp, const char *runroot) {
    static const char *pref[] = {"/media/", "/mnt/", NULL};
    for (int i = 0; pref[i]; i++) {
        size_t n = strlen(pref[i]);
        if (!strncmp(mp, pref[i], n) && mp[n] && !strchr(mp + n, '/')) return mp + n;
    }
    if (runroot[0]) {
        size_t n = strlen(runroot);
        if (!strncmp(mp, runroot, n) && mp[n] == '/' && mp[n + 1] && !strchr(mp + n + 1, '/'))
            return mp + n + 1;
    }
    return NULL;
}
static int is_drive_path(const char *p) {
    char rr[160];
    run_media_root(rr, sizeof rr);
    return under(p, "/media") || under(p, "/mnt") || (rr[0] && under(p, rr));
}
static int scan_drives(Drive *out, int max) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[1024], rr[160];
    int n = 0;
    run_media_root(rr, sizeof rr);
    while (n < max && fgets(line, sizeof line, f)) {
        char dev[256], mp[256], fs[64];
        if (sscanf(line, "%255s %255s %63s", dev, mp, fs) != 3) continue;
        unescape_mount(mp);
        if (strncmp(dev, "/dev/", 5)) continue;
        const char *label = drive_label(mp, rr);
        if (!label) continue;
        Drive *d = &out[n++];
        snprintf(d->mp, sizeof d->mp, "%s", mp);
        snprintf(d->name, sizeof d->name, "%s", label);
        snprintf(d->dev, sizeof d->dev, "%s", dev);
        snprintf(d->fs, sizeof d->fs, "%s", fs);
    }
    fclose(f);
    return n;
}

static void update_drives(void) {
    Drive nl[8];
    int n = scan_drives(nl, 8);
    int ch = n != ndrives;
    for (int i = 0; !ch && i < n; i++)
        if (strcmp(nl[i].mp, drives[i].mp)) ch = 1;
    memcpy(drives, nl, sizeof(Drive) * (size_t)n);
    ndrives = n;
    if (ch) {
        dirty = 1;
        /* Inside an archive `cwd` is synthetic ("/media/usb/[a.zip]") and never
         * exists, so checking it here made the archive reload every 2 s. */
        if (!in_archive && is_drive_path(cwd) && strcmp(cwd, "/") && access(cwd, F_OK) != 0) reload();
    }
}

/* ------------------------------------------------------------ job queue */

typedef struct {
    char *argv[JOB_ARGS];
    char desc[200];
    int kind; /* 0 plain, 1 eject, 2 move (clears clipboard) */
    int pct;              /* -1 unknown, else 0..100 */
    char pitem[256];      /* current item being processed (for status) */
    long pdone, ptotal;   /* counted progress (e.g. extracted/total files) */
    int pmode;            /* 0 none, 1 parse % from output, 2 count lines */
    char *outfile;        /* redirect stdout here (tar -xOf) */
    char *workdir;        /* chdir here before exec (ar x) */
} Job;
static Job jq[JQ_CAP];
static int jq_head, jq_n;
static Job jcur;
static pid_t jpid;
static int jfd = -1, jcancel;
static long jstart;
static char jout[600];
static int jout_n;
static char job_err[800];
static int batch_total, batch_done;
static char jprog[256];
static int jprog_n;
static char jline[512];
static int jline_n;

static void free_job(Job *j) {
    for (int i = 0; i < JOB_ARGS && j->argv[i]; i++) { free(j->argv[i]); j->argv[i] = NULL; }
    free(j->outfile); j->outfile = NULL;
    free(j->workdir); j->workdir = NULL;
}
static void job_set_io(Job *j, const char *outfile, const char *workdir) {
    if (!j) return;
    free(j->outfile); j->outfile = outfile ? strdup(outfile) : NULL;
    free(j->workdir); j->workdir = workdir ? strdup(workdir) : NULL;
}
static Job *job_add_argv(int kind, const char *desc, char *const *argv) {
    if (jq_n >= JQ_CAP) { set_msg("Too many queued operations"); return NULL; }
    Job *j = &jq[(jq_head + jq_n) % JQ_CAP];
    memset(j, 0, sizeof *j);
    snprintf(j->desc, sizeof j->desc, "%s", desc);
    j->kind = kind;
    j->pct = -1;
    for (int i = 0; argv[i] && i < JOB_ARGS - 1; i++) {
        j->argv[i] = strdup(argv[i]);
        if (!j->argv[i]) { free_job(j); return NULL; }
    }
    jq_n++;
    batch_total++;
    dirty = 1;
    return j;
}
static void job_add(int kind, const char *desc, ...) {
    char *av[JOB_ARGS];
    int n = 0;
    va_list ap;
    va_start(ap, desc);
    const char *a;
    while (n < JOB_ARGS - 1 && (a = va_arg(ap, const char *))) av[n++] = (char *)a;
    va_end(ap);
    av[n] = NULL;
    job_add_argv(kind, desc, av);
}
static Job *job_last(void) {
    if (jq_n <= 0) return NULL;
    return &jq[(jq_head + jq_n - 1) % JQ_CAP];
}
/* No fixed-size copy of PATH: an arbitrarily long PATH is scanned segment
 * by segment, and an empty segment means the current directory. */
static const char *try_tool_dir(const char *dir, size_t len, const char *name) {
    static char path[512];
    size_t nl = strlen(name);
    if (!len) return NULL; /* пустой элемент PATH не трактуем как "." */
    if (len + nl + 2 > sizeof path) return NULL;
    memcpy(path, dir, len);
    path[len] = '/';
    memcpy(path + len + 1, name, nl + 1);
    return access(path, X_OK) == 0 ? path : NULL;
}
static const char *find_tool(const char *name) {
    const char *env = getenv("PATH");
    if (!env) env = "/usr/bin:/bin";
    const char *p = env;
    for (;;) {
        const char *c = strchr(p, ':');
        size_t len = c ? (size_t)(c - p) : strlen(p);
        const char *r = try_tool_dir(p, len, name);
        if (r) return r;
        if (!c) break;
        p = c + 1;
    }
    static const char *extra[] = {"/usr/local/sbin", "/usr/sbin", "/sbin", NULL};
    for (int i = 0; extra[i]; i++) {
        const char *r = try_tool_dir(extra[i], strlen(extra[i]), name);
        if (r) return r;
    }
    return NULL;
}
static void du_stop(void) {
    if (du_pid > 0) {
        kill(du_pid, SIGTERM);
        waitpid(du_pid, NULL, 0);
    }
    if (du_fd >= 0) close(du_fd);
    du_pid = 0;
    du_fd = -1;
    du_n = 0;
}
static void du_line(char *line) {
    char *tab = strchr(line, '\t');
    if (!tab) return;
    *tab = 0;
    const char *path = tab + 1;
    size_t cl = strlen(du_cwd);
    if (strncmp(path, du_cwd, cl)) return;
    const char *name = path + cl;
    if (cl > 1) { if (*name != '/') return; name++; }
    if (!*name || strchr(name, '/')) return;
    off_t sz = (off_t)strtoll(line, NULL, 10);
    duc_set(name, sz);
    if (!strcmp(du_cwd, cwd)) {
        int i = find_ent(name);
        if (i >= 0 && ents[i].is_dir) { ents[i].size = sz; dirty = 1; }
    }
}
static void du_tick(void) {
    if (in_archive) return;              /* folder sizes make no sense here */
    if (du_pid > 0 && strcmp(du_cwd, cwd)) du_stop();
    if (du_pid > 0) {
        ssize_t k;
        while ((k = read(du_fd, du_buf + du_n, sizeof du_buf - 1 - (size_t)du_n)) > 0) {
            du_n += (int)k;
            du_buf[du_n] = 0;
            char *nl, *p = du_buf;
            while ((nl = strchr(p, '\n'))) { *nl = 0; du_line(p); p = nl + 1; }
            du_n = (int)strlen(p);
            memmove(du_buf, p, (size_t)du_n + 1);
            if (du_n >= (int)sizeof du_buf - 2) du_n = 0;
        }
        if (k == 0) { /* finished */
            du_stop();
            for (int i = 0; i < nents; i++)
                if (ents[i].is_dir && ents[i].size < 0) ents[i].size = 0;
            if (sort_col == 1) {
                /* folders first, then files, each group by size; the
                 * selection and the cursor stay on the same entries */
                for (int i = 0; i < nents; i++)
                    ents[i].mark = sel[i] | (i == cur ? 2 : 0) | (i == anchor ? 4 : 0);
                qsort(ents, (size_t)nents, sizeof(Entry), ent_cmp);
                cur = anchor = -1;
                for (int i = 0; i < nents; i++) {
                    sel[i] = ents[i].mark & 1;
                    if (ents[i].mark & 2) cur = i;
                    if (ents[i].mark & 4) anchor = i;
                }
            }
            dirty = 1;
        }
        return;
    }
    if (!du_stale && !strcmp(du_cwd, cwd)) return;
    int dirs = 0;
    for (int i = 0; i < nents; i++) dirs += ents[i].is_dir;
    du_stale = 0;
    if (!dirs) return;
    if (strcmp(du_cwd, cwd)) { duc_clear(); snprintf(du_cwd, sizeof du_cwd, "%s", cwd); }
    const char *exe = find_tool("du");
    if (!exe) { for (int i = 0; i < nents; i++) if (ents[i].is_dir && ents[i].size < 0) ents[i].size = 0; return; }
    char path[512];
    snprintf(path, sizeof path, "%s", exe);
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return; }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
        dup2(p[1], 1);
        if (nice(19) < 0) {}
        syscall(SYS_ioprio_set, 1, 0, 3 << 13); /* idle I/O class */
        char *argv[] = {"du", "-x", "-b", "-d", "1", "--", du_cwd, NULL};
        execv(path, argv);
        _exit(127);
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    du_pid = pid;
    du_fd = p[0];
    du_n = 0;
}
static void start_next_job(void) {
    while (jpid <= 0 && jq_n > 0) {
        jcur = jq[jq_head];
        jq_head = (jq_head + 1) % JQ_CAP;
        jq_n--;
        const char *exe = find_tool(jcur.argv[0]);
        if (!exe) {
            snprintf(job_err, sizeof job_err, "%s: %s not found", jcur.desc, jcur.argv[0]);
            free_job(&jcur);
            batch_done++;
            continue;
        }
        char path[512];
        snprintf(path, sizeof path, "%s", exe);
        int p[2];
        if (pipe2(p, O_CLOEXEC) < 0) { free_job(&jcur); batch_done++; continue; }
        pid_t pid = fork();
        if (pid < 0) { close(p[0]); close(p[1]); free_job(&jcur); batch_done++; continue; }
        if (pid == 0) {
            int nul = open("/dev/null", O_RDONLY);
            if (nul >= 0) dup2(nul, 0);
            if (jcur.outfile) {
                int ofd = open(jcur.outfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (ofd < 0) _exit(127);
                dup2(ofd, 1);
                if (ofd != 1) close(ofd);
            } else {
                dup2(p[1], 1);
            }
            dup2(p[1], 2);
            if (jcur.workdir) { if (chdir(jcur.workdir) != 0) _exit(127); }
            else if (cwd[0] && chdir(cwd) != 0) _exit(127);
            execv(path, jcur.argv);
            _exit(127);
        }
        close(p[1]);
        fcntl(p[0], F_SETFL, O_NONBLOCK);
        jpid = pid;
        jfd = p[0];
        jstart = now_ms();
        jout_n = 0;
        jcancel = 0;
        jprog_n = 0; jprog[0] = 0;
        jline_n = 0; jline[0] = 0;
        if (jcur.pct < -1) jcur.pct = -1;
        dirty = 1;
    }
}
static void job_set_item(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    if (!strncmp(s, "adding: ", 8)) s += 8;
    else if (!strncmp(s, "updating: ", 10)) s += 10;
    else if (!strncmp(s, "x ", 2) && s[2]) s += 2; /* tar -xvf/-tvf style */
    /* keep a readable tail/name */
    snprintf(jcur.pitem, sizeof jcur.pitem, "%s", s);
    /* trim trailing whitespace and zip annotations like " (deflated 12%)" */
    char *paren = strstr(jcur.pitem, " (");
    if (paren) *paren = 0;
    size_t l = strlen(jcur.pitem);
    while (l && (jcur.pitem[l-1] == '\r' || jcur.pitem[l-1] == '\n' || jcur.pitem[l-1] == ' '))
        jcur.pitem[--l] = 0;
    /* prefer basename-like tail for long paths */
    char *sl = strrchr(jcur.pitem, '/');
    if (sl && sl[1] && (int)strlen(jcur.pitem) > 60) {
        char tmp[256]; snprintf(tmp, sizeof tmp, "%s", sl + 1);
        snprintf(jcur.pitem, sizeof jcur.pitem, "%s", tmp);
    }
}

static void unique_path(char *out, size_t osz, const char *dir, const char *name, int is_dir);
static int valid_name(const char *n);

static int sel_has_archive(void) {
    if (in_archive) return 0;
    int n = 0;
    for (int i = 0; i < nents; i++)
        if (sel[i]) {
            char p[PATH_MAX];
            full_path(p, sizeof p, cwd, ents[i].name);
            n++;
            if (!looks_like_archive(p)) return 0;
        }
    return n > 0;
}
/* Derive extraction folder name from archive filename (strip known extensions). */
static void extract_dirname(const char *name, char *out, size_t osz) {
    snprintf(out, osz, "%s", name);
    size_t l = strlen(out);
    /* strip compound extensions first */
    const char *comp[] = {".tar.gz",".tar.bz2",".tar.xz",".tar.zst",".tar.lzma",".tar.lz",NULL};
    for (int i = 0; comp[i]; i++) {
        size_t e = strlen(comp[i]);
        if (l > e && !strcasecmp(out + l - e, comp[i])) { out[l - e] = 0; return; }
    }
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
    if (!out[0]) snprintf(out, osz, "%s_extracted", name);
}
static void arc_extract_to(const char *dest);
static void arc_extract_to_prompt(void);
static void arc_delete_selected(void);
static int ask(const char *title, const char *text, Edit *ed, int cancel_btn);

static void extract_to(const char *dest) {
    if (in_archive) { arc_extract_to(dest); return; }
    mkdir(dest, 0755);
    int n = 0;
    for (int i = 0; i < nents; i++) {
        if (!sel[i]) continue;
        char src[PATH_MAX], outdir[PATH_MAX], desc[200];
        full_path(src, sizeof src, cwd, ents[i].name);
        if (!looks_like_archive(src)) continue;
        snprintf(outdir, sizeof outdir, "%s", dest);
        snprintf(desc, sizeof desc, "Extracting %s", ents[i].name);
        if (is_tar_name(src)) {
            char *av[] = {"tar", "-xf", src, "-C", outdir, NULL};
            if (job_add_argv(0, desc, av)) n++;
        } else {
            char od[PATH_MAX + 4];
            snprintf(od, sizeof od, "-o%s", outdir);
            char *av[] = {"7z", "x", "-y", od, src, NULL};
            if (job_add_argv(0, desc, av)) n++;
        }
    }
    if (n == 0) { set_msg("Select archive file(s) to extract"); return; }
    start_next_job();
    set_msg("Extracting %d archive(s) to %s", n, dest);
    dirty = 1;
}

static void extract_to_prompt(void) {
    if (in_archive) { arc_extract_to_prompt(); return; }
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, home_dir());
    e.sel_start = 0; e.sel_end = (int)strlen(e.s); e.cur = (int)strlen(e.s);
    if (!ask("Extract to", "Destination:", &e, 1)) return;
    if (e.s[0]) extract_to(e.s);
}

static void extract_selected(void) {
    if (in_archive) { set_msg("Extraction is not available inside an archive"); return; }
    if (!sel_has_archive()) { set_msg("Select archive file(s) to extract"); return; }
    for (int i = 0; i < nents; i++) {
        if (!sel[i]) continue;
        char src[PATH_MAX], dname[300], dest[PATH_MAX], desc[200];
        full_path(src, sizeof src, cwd, ents[i].name);
        if (!looks_like_archive(src)) continue;
        extract_dirname(ents[i].name, dname, sizeof dname);
        if (!valid_name(dname) || !dname[0]) snprintf(dname, sizeof dname, "%s_extracted", ents[i].name);
        unique_path(dest, sizeof dest, cwd, dname, 1);
        if (mkdir(dest, 0755) != 0 && errno != EEXIST) {
            set_msg("Cannot create folder: %s", strerror(errno));
            continue;
        }
        snprintf(desc, sizeof desc, "Extracting %s", ents[i].name);
        if (is_tar_name(src)) {
            char *av[] = {"tar", "-xvf", src, "-C", dest, NULL};
            Job *j = job_add_argv(0, desc, av);
            /* No synchronous "tar -tf | wc -l" pre-count: it froze the UI on
             * large archives.  Progress is counted from -xvf output instead. */
            if (j) { j->pmode = 2; j->ptotal = 0; j->pct = -1; }
        } else {
            /* 7z: -bb1 prints processed filenames, -bsp1 prints percent progress */
            char od[PATH_MAX + 4];
            snprintf(od, sizeof od, "-o%s", dest);
            char *av[] = {"7z", "x", "-y", "-bsp1", "-bb1", od, src, NULL};
            Job *j = job_add_argv(0, desc, av);
            if (j) { j->pmode = 1; j->pct = 0; }
        }
    }
    start_next_job();
}
static void job_note_line(const char *line) {
    if (!line || !*line) return;
    /* capture tail for error reporting */
    snprintf(jout, sizeof jout, "%s", line);
    jout_n = (int)strlen(jout);
    if (jcur.pmode == 2) {
        jcur.pdone++;
        if (jcur.ptotal > 0) {
            int p = (int)(jcur.pdone * 100 / jcur.ptotal);
            if (p > 100) p = 100;
            jcur.pct = p;
        }
        job_set_item(line);
    } else if (jcur.pmode == 1) {
        /* 7z -bb1 prints extracted items as "- path" */
        if (line[0] == '-' && line[1] == ' ') job_set_item(line + 2);
    }
    dirty = 1;
}
static void job_drain(void) {
    char tmp[512];
    ssize_t k;
    while (jfd >= 0 && (k = read(jfd, tmp, sizeof tmp)) > 0) {
        for (ssize_t i = 0; i < k; i++) {
            unsigned char c = (unsigned char)tmp[i];
            if (jcur.pmode == 1) {
                if (c == '\b' || c == '\r') { jprog_n = 0; continue; }
                if (c == '\n') {
                    jprog[jprog_n] = 0;
                    jprog_n = 0;
                    if (jprog[0]) job_note_line(jprog);
                    jprog[0] = 0;
                    continue;
                }
                if (jprog_n < (int)sizeof jprog - 1) jprog[jprog_n++] = (char)c;
                /* parse percentage like " 42%" anywhere in progress fragment */
                if (c == '%' && jprog_n >= 2) {
                    int e = jprog_n - 2, b = e;
                    while (b >= 0 && isdigit((unsigned char)jprog[b])) b--;
                    if (b < e) {
                        int val = 0;
                        for (int q = b + 1; q <= e; q++) val = val * 10 + (jprog[q] - '0');
                        if (val >= 0 && val <= 100) { jcur.pct = val; dirty = 1; }
                    }
                }
                continue;
            }
            /* line-oriented modes (and default): build lines */
            if (c == '\r') c = '\n';
            if (c == '\n') {
                jline[jline_n] = 0;
                jline_n = 0;
                if (jline[0]) job_note_line(jline);
                jline[0] = 0;
            } else if (jline_n < (int)sizeof jline - 1) {
                jline[jline_n++] = (char)c;
            }
        }
    }
}
static void poll_jobs(void) {
    if (jpid > 0) {
        job_drain();
        int st = 0;
        pid_t r = waitpid(jpid, &st, WNOHANG);
        if (r == jpid) {
            job_drain();
            /* flush partial line */
            if (jline_n > 0) { jline[jline_n] = 0; jline_n = 0; if (jline[0]) job_note_line(jline); }
            if (jprog_n > 0) { jprog[jprog_n] = 0; jprog_n = 0; if (jprog[0]) job_note_line(jprog); }
            close(jfd);
            jfd = -1;
            jpid = 0;
            int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            if (!ok && !jcancel) {
                char *nl = strchr(jout, '\n');
                if (nl) *nl = 0;
                snprintf(job_err, sizeof job_err, "%s failed%s%s", jcur.desc, jout[0] ? ": " : ".", jout);
            }
            if (ok && jcur.kind == 2 && jq_n == 0) {
                for (int i = 0; i < clip_n; i++) free(clip[i]);
                clip_n = 0;
            }
            batch_done++;
            free_job(&jcur);
            reload();
            update_drives();
            dirty = 1;
        }
    }
    if (jpid <= 0) start_next_job();
    if (jpid <= 0 && jq_n == 0) { batch_total = 0; batch_done = 0; }
}
static void cancel_jobs(void) {
    while (jq_n > 0) {
        free_job(&jq[jq_head]);
        jq_head = (jq_head + 1) % JQ_CAP;
        jq_n--;
        batch_done++;
    }
    if (jpid > 0) {
        jcancel = 1;
        kill(jpid, SIGTERM);
    }
    batch_total = 0; batch_done = 0;
    set_msg("Cancelled");
}

/* ---------------------------------------------------- opening files */

typedef struct {
    pid_t pid; long start; char name[64];
    char *tmpdir, *tmpfile;   /* extracted copy of a file from an archive */
} OpenChild;
static OpenChild opens[8];

/* Returns -1 if out is too small: a truncated quote would break `sh -c`. */
static int shquote(const char *s, char *out, size_t osz) {
    size_t n = 0;
    if (osz < 3) return -1;
    out[n++] = '\'';
    for (; *s; s++) {
        size_t need = (*s == '\'') ? 4 : 1;
        if (n + need + 2 > osz) return -1; /* room for closing quote + NUL */
        if (*s == '\'') { memcpy(out + n, "'\\''", 4); n += 4; }
        else out[n++] = *s;
    }
    out[n++] = '\'';
    out[n] = 0;
    return 0;
}
static const char *child_dir; /* working folder of the next child (default: cwd) */
static const char *child_tmpdir, *child_tmpfile;
static void start_child(const char *name, char *const argv[]) {
    int slot = -1;
    for (int i = 0; i < 8; i++)
        if (!opens[i].pid) { slot = i; break; }
    if (slot < 0) {
        free((void *)child_tmpdir); free((void *)child_tmpfile);
        child_tmpdir = child_tmpfile = NULL;
        set_msg("Too many programs starting"); return;
    }
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        if (chdir(child_dir ? child_dir : cwd)) {}
        execvp(argv[0], argv);
        _exit(127);
    }
    opens[slot].pid = pid;
    opens[slot].start = now_ms();
    snprintf(opens[slot].name, sizeof opens[slot].name, "%s", name);
    opens[slot].tmpdir = child_tmpdir ? strdup(child_tmpdir) : NULL;
    opens[slot].tmpfile = child_tmpfile ? strdup(child_tmpfile) : NULL;
    child_tmpdir = child_tmpfile = NULL;
}
static void drop_open_temps(OpenChild *o) {
    if (o->tmpfile) { unlink(o->tmpfile); free(o->tmpfile); o->tmpfile = NULL; }
    if (o->tmpdir) { rmdir(o->tmpdir); free(o->tmpdir); o->tmpdir = NULL; }
}
static void poll_opens(void) {
    for (int i = 0; i < 8; i++) {
        if (!opens[i].pid) continue;
        int st;
        if (waitpid(opens[i].pid, &st, WNOHANG) == opens[i].pid) {
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            if ((code == 126 || code == 127) && now_ms() - opens[i].start < 4000)
                set_msg("Cannot open %s (no program for this file type? see README)", opens[i].name);
            drop_open_temps(&opens[i]);
            opens[i].pid = 0;
        }
    }
}
static int any_open(void) {
    for (int i = 0; i < 8; i++) if (opens[i].pid) return 1;
    return 0;
}
/* ~/.config/xfiles/openers: lines "ext1,ext2 = command with %f" */
static int find_opener(const char *name, char *cmd, size_t csz) {
    char cfg[PATH_MAX];
    const char *xc = getenv("XDG_CONFIG_HOME");
    if (xc && *xc) snprintf(cfg, sizeof cfg, "%s/xfiles/openers", xc);
    else snprintf(cfg, sizeof cfg, "%s/.config/xfiles/openers", home_dir());
    FILE *f = fopen(cfg, "r");
    if (!f) return 0;
    const char *dot = strrchr(name, '.');
    char ext[32] = "";
    if (dot && dot != name) {
        snprintf(ext, sizeof ext, "%s", dot + 1);
        for (char *c = ext; *c; c++) *c = (char)tolower((unsigned char)*c);
    }
    char line[1024];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        char *rest = eq + 1;
        while (*rest == ' ' || *rest == '\t') rest++;
        rest[strcspn(rest, "\r\n")] = 0;
        char *save = NULL;
        for (char *t = strtok_r(line, ", \t", &save); t; t = strtok_r(NULL, ", \t", &save))
            if (ext[0] && !strcasecmp(t, ext)) { snprintf(cmd, csz, "%s", rest); found = 1; break; }
    }
    fclose(f);
    return found && cmd[0];
}
static void open_file_path(const char *path, const char *disp) {
    char cmd[1200], q[PATH_MAX * 4 + 4];
    if (shquote(path, q, sizeof q) != 0) {
        set_msg("Path is too long to open: %s", disp);
        return;
    }
    char opener[900];
    if (find_opener(disp, opener, sizeof opener)) {
        char *pc = strstr(opener, "%f");
        if (pc) snprintf(cmd, sizeof cmd, "%.*s%s%s", (int)(pc - opener), opener, q, pc + 2);
        else snprintf(cmd, sizeof cmd, "%s %s", opener, q);
        char *argv[] = {"sh", "-c", cmd, NULL};
        start_child(disp, argv);
    } else {
        char *argv[] = {"xdg-open", (char *)path, NULL};
        start_child(disp, argv);
    }
}
/* Open a member: directories navigate inside; nested archives are browsed;
 * other files are extracted to a temp copy and opened with the usual opener. */
static void arc_open_entry(const Entry *e) {
    if (e->is_dir) { arc_open_dir(e->name); return; }
    char member[PATH_MAX];
    if (arc_sub[0]) snprintf(member, sizeof member, "%s/%s", arc_sub, e->name);
    else snprintf(member, sizeof member, "%s", e->name);
    /* Nested archive (e.g. control.tar.gz/data.tar.xz inside a .deb): browse it. */
    if (looks_like_archive(e->name)) { arc_enter_nested(member, e->name); return; }

    char dir[PATH_MAX], file[PATH_MAX];
    if (!arc_extract_flat(member, e->name, dir, sizeof dir, file, sizeof file)) return;
    child_tmpdir = strdup(dir);
    child_tmpfile = strdup(file);
    open_file_path(file, e->name);
    if (child_tmpdir || child_tmpfile) {   /* start_child found no free slot */
        free((void *)child_tmpdir); free((void *)child_tmpfile);
        child_tmpdir = child_tmpfile = NULL;
        unlink(file); rmdir(dir);
    }
}
static void open_entry(const Entry *e) {
    if (in_archive) { arc_open_entry(e); return; }
    char p[PATH_MAX];
    full_path(p, sizeof p, cwd, e->name);
    if (e->is_dir) { go(p, 1, NULL); return; }
    if (looks_like_archive(p)) { arc_enter(p, 1, NULL); return; }
    /* пользовательские правила openers — приоритет над автоопределением текста */
    char opener[900];
    if (find_opener(e->name, opener, sizeof opener)) { open_file_path(p, e->name); return; }
    if (is_text_name(e->name) || looks_text_file(p)) { text_open(p); return; }
    open_file_path(p, e->name);
}

static int nsel(void);
static int ask(const char *title, const char *text, Edit *ed, int cancel_btn);
static void last_op_clear(void);

/* Directory the child should run in when the current view is an archive:
 * `cwd` is synthetic ("/media/x/[a.zip]") and does not exist. */
static const char *job_base_dir(void) {
    static char d[PATH_MAX];
    if (!in_archive) return NULL;
    snprintf(d, sizeof d, "%s", arc_path);
    char *sl = strrchr(d, '/');
    if (sl && sl != d) *sl = 0;
    else snprintf(d, sizeof d, "/");
    return d;
}

/* Extract selected archive members to a chosen directory. */
static void arc_extract_to(const char *dest) {
    if (!in_archive) return;
    /* ensure dest exists */
    mkdir(dest, 0755);
    int n = 0;
    int have_sel = nsel() > 0;
    const char *base = job_base_dir();
    for (int i = 0; i < nents; i++) {
        if (have_sel ? !sel[i] : cur != i) continue;
        if (ents[i].is_dir) continue;
        char member[PATH_MAX];
        if (arc_sub[0]) snprintf(member, sizeof member, "%s/%s", arc_sub, ents[i].name);
        else snprintf(member, sizeof member, "%s", ents[i].name);
        char outfile[PATH_MAX], desc[220];
        snprintf(outfile, sizeof outfile, "%s/%s", dest, ents[i].name);
        snprintf(desc, sizeof desc, "Extracting %s", ents[i].name);
        int ok = 1;
        if (is_tar_name(arc_path)) {
            char *av[] = {"tar", "--no-wildcards", "-xOf", arc_path, "--", member, NULL};
            Job *j = job_add_argv(0, desc, av);
            if (j) job_set_io(j, outfile, base); else ok = 0;
        } else if (is_ar_name(arc_path)) {
            char *av[] = {"ar", "x", arc_path, "--", member, NULL};
            Job *j = job_add_argv(0, desc, av);
            if (j) job_set_io(j, NULL, dest); else ok = 0;
        } else {
            char od[PATH_MAX + 4];
            snprintf(od, sizeof od, "-o%s", dest);
            char *av[] = {"7z", "e", "-y", "-bso0", "-bsp0", od, "--", arc_path, "--", member, NULL};
            Job *j = job_add_argv(0, desc, av);
            if (j) job_set_io(j, NULL, base); else ok = 0;
        }
        if (ok) n++;
    }
    if (n) start_next_job();
    if (n) set_msg("Extracting %d file(s) to %s", n, dest);
    dirty = 1;
}

static void arc_extract_to_prompt(void) {
    if (!in_archive) return;
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, home_dir());
    e.sel_start = 0; e.sel_end = (int)strlen(e.s); e.cur = (int)strlen(e.s);
    if (!ask("Extract to", "Destination:", &e, 1)) return;
    if (e.s[0]) arc_extract_to(e.s);
}

static void arc_delete_selected(void) {
    if (!in_archive) return;
    int have_sel = nsel() > 0;
    int n = 0;
    for (int i = 0; i < nents; i++)
        if ((have_sel ? sel[i] : cur == i) && !ents[i].is_dir) n++;
    if (n == 0) { set_msg("Select file(s) to delete"); return; }
    /* tar: not supported in place */
    if (is_tar_name(arc_path)) { set_msg("Delete is not supported for tar archives"); return; }
    char **mems = calloc((size_t)n, sizeof(char *));
    if (!mems) { set_msg("Out of memory"); return; }
    int k = 0;
    for (int i = 0; i < nents && k < n; i++) {
        if ((have_sel ? !sel[i] : cur != i) || ents[i].is_dir) continue;
        char member[PATH_MAX];
        if (arc_sub[0]) snprintf(member, sizeof member, "%s/%s", arc_sub, ents[i].name);
        else snprintf(member, sizeof member, "%s", ents[i].name);
        mems[k] = strdup(member);
        if (mems[k]) k++;
    }
    const char *base = job_base_dir();
    int queued = 0;
    /* use 7z d for 7z/zip, ar d for ar; all of it goes through the job queue
     * so the UI keeps running while the archive is rewritten. */
    if (is_ar_name(arc_path)) {
        for (int i = 0; i < k; i++) {
            char desc[220];
            snprintf(desc, sizeof desc, "Deleting %s", mems[i]);
            char *av[] = {"ar", "d", arc_path, "--", mems[i], NULL};
            Job *j = job_add_argv(0, desc, av);
            if (j) { job_set_io(j, NULL, base); queued++; }
        }
    } else {
        char *av[JOB_ARGS];
        int ac = 0, chunk_n = 0;
        for (int i = 0; i < k; i++) {
            if (ac == 0) { av[0] = "7z"; av[1] = "d"; av[2] = "-y"; av[3] = "--"; av[4] = arc_path; ac = 5; chunk_n = 0; }
            if (ac + 2 >= JOB_ARGS) {
                av[ac] = NULL;
                char desc[220];
                snprintf(desc, sizeof desc, "Deleting %d file(s) from archive", chunk_n);
                Job *j = job_add_argv(0, desc, av);
                if (j) { job_set_io(j, NULL, base); queued++; }
                av[0] = "7z"; av[1] = "d"; av[2] = "-y"; av[3] = "--"; av[4] = arc_path; ac = 5; chunk_n = 0;
            }
            av[ac++] = "--";
            av[ac++] = mems[i];
            chunk_n++;
        }
        if (ac > 5) {
            av[ac] = NULL;
            char desc[220];
            snprintf(desc, sizeof desc, "Deleting %d file(s) from archive", chunk_n);
            Job *j = job_add_argv(0, desc, av);
            if (j) { job_set_io(j, NULL, base); queued++; }
        }
    }
    for (int i = 0; i < k; i++) free(mems[i]);
    free(mems);
    if (queued) start_next_job();
    if (queued) set_msg("Deleting %d file(s) from archive", k);
    last_op_clear();
    dirty = 1;
}

/* ------------------------------------------------- file operations */

static int nsel(void) {
    int n = 0;
    for (int i = 0; i < nents; i++) n += sel[i];
    return n;
}
static void clip_clear(void) {
    for (int i = 0; i < clip_n; i++) free(clip[i]);
    free(clip);
    clip = NULL;
    clip_n = 0;
}
static void clip_set(int cut) {
    if (arc_readonly()) return;
    int n = nsel();
    if (!n) return;
    clip_clear();
    clip = malloc(sizeof(char *) * (size_t)n);
    if (!clip) { set_msg("Out of memory"); return; }
    for (int i = 0; i < nents; i++)
        if (sel[i]) {
            char p[PATH_MAX];
            full_path(p, sizeof p, cwd, ents[i].name);
            char *cp = strdup(p);
            if (cp) clip[clip_n++] = cp;
        }
    clip_cut = cut;
    set_msg("%d item%s %s", n, n == 1 ? "" : "s", cut ? "cut" : "copied");
}
static const char *base_of(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}
/* A name that does not exist yet in dir: "a (copy).txt", "a (copy 2).txt".
 * taken[] lets one batch (e.g. pasting several same-named files) reserve
 * destinations that are queued but not created yet. */
static int taken_has(char **taken, int ntaken, const char *p) {
    for (int i = 0; i < ntaken; i++)
        if (taken[i] && !strcmp(taken[i], p)) return 1;
    return 0;
}
static void unique_path_avoid(char *out, size_t osz, const char *dir, const char *name,
                              int is_dir, char **taken, int ntaken) {
    full_path(out, osz, dir, name);
    if (!exists_lstat(out) && !taken_has(taken, ntaken, out)) return;
    char base[300], ext[300] = "";
    snprintf(base, sizeof base, "%s", name);
    char *dot = strrchr(base, '.');
    if (!is_dir && dot && dot != base) {
        snprintf(ext, sizeof ext, "%s", dot);
        *dot = 0;
    }
    for (int i = 1; i < 10000; i++) {
        char n2[700];
        if (i == 1) snprintf(n2, sizeof n2, "%s (copy)%s", base, ext);
        else snprintf(n2, sizeof n2, "%s (copy %d)%s", base, i, ext);
        full_path(out, osz, dir, n2);
        if (!exists_lstat(out) && !taken_has(taken, ntaken, out)) return;
    }
}
static void unique_path(char *out, size_t osz, const char *dir, const char *name, int is_dir) {
    unique_path_avoid(out, osz, dir, name, is_dir, NULL, 0);
}

/* last operation tracking for Ctrl+Z undo */
typedef struct { int type; char **dst; int ndst; char **src; int nsrc; } LastOp;
static LastOp last_op;
static void last_op_clear(void) {
    for (int i = 0; i < last_op.ndst; i++) free(last_op.dst[i]);
    free(last_op.dst); last_op.dst = NULL; last_op.ndst = 0;
    for (int i = 0; i < last_op.nsrc; i++) free(last_op.src[i]);
    free(last_op.src); last_op.src = NULL; last_op.nsrc = 0;
    last_op.type = 0;
}
static void last_op_record(int type, char **dst, int ndst, char **src, int nsrc) {
    last_op_clear();
    last_op.type = type;
    last_op.ndst = ndst;
    last_op.dst = ndst > 0 ? malloc(sizeof(char*) * (size_t)ndst) : NULL;
    for (int i = 0; i < ndst; i++) if (last_op.dst) last_op.dst[i] = strdup(dst[i]);
    last_op.nsrc = nsrc;
    last_op.src = nsrc > 0 ? malloc(sizeof(char*) * (size_t)nsrc) : NULL;
    for (int i = 0; i < nsrc; i++) if (last_op.src) last_op.src[i] = strdup(src[i]);
}

static void paste(void) {
    if (arc_readonly()) return;
    if (!clip_n) return;
    int queued = 0;
    char **dsts = calloc((size_t)clip_n, sizeof(char *));
    char **srcs = calloc((size_t)clip_n, sizeof(char *));
    if (!dsts || !srcs) { free(dsts); free(srcs); set_msg("Out of memory"); return; }
    int nd = 0, ns = 0;
    for (int i = 0; i < clip_n; i++) {
        if (jq_n >= JQ_CAP) { set_msg("Too many queued operations"); break; }
        struct stat st;
        if (lstat(clip[i], &st) != 0) { set_msg("%s no longer exists", base_of(clip[i])); continue; }
        int isdir = S_ISDIR(st.st_mode);
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", clip[i]);
        char *sl = strrchr(dir, '/');
        if (sl == dir) dir[1] = 0; else if (sl) *sl = 0;
        if (clip_cut && !strcmp(dir, cwd)) continue;
        if (isdir && under(cwd, clip[i])) {
            set_msg("Cannot put a folder into itself: %s", base_of(clip[i]));
            continue;
        }
        char dest[PATH_MAX], d[260];
        /* Reserve a name among destinations queued in this same paste: the
         * files do not exist yet, so unique_path() alone would hand the same
         * target to several sources and lose data. */
        unique_path_avoid(dest, sizeof dest, cwd, base_of(clip[i]), isdir, dsts, nd);
        char *dstr = strdup(dest), *sstr = strdup(clip[i]);
        if (!dstr || !sstr) { free(dstr); free(sstr); set_msg("Out of memory"); break; }
        snprintf(d, sizeof d, "%s %s", clip_cut ? "Moving" : "Copying", base_of(clip[i]));
        int before = jq_n;
        if (clip_cut) job_add(2, d, "mv", "-v", "--", clip[i], dest, (char *)NULL);
        else job_add(0, d, "cp", "-av", "--", clip[i], dest, (char *)NULL);
        Job *j = jq_n > before ? job_last() : NULL;
        if (!j) { free(dstr); free(sstr); set_msg("Out of memory"); break; }
        j->pmode = 2; j->pct = -1;
        dsts[nd++] = dstr;
        srcs[ns++] = sstr;
        queued++;
    }
    if (queued) start_next_job();
    if (nd > 0) last_op_record(clip_cut ? 3 : 2, dsts, nd, srcs, ns);
    for (int i = 0; i < nd; i++) { free(dsts[i]); free(srcs[i]); }
    free(dsts); free(srcs);
}

static void trash_ensure(void) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s/.local", home_dir()); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/.local/share", home_dir()); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/.local/share/Trash", home_dir()); mkdir(p, 0700);
    mkdir(trash_files, 0700);
    mkdir(trash_info, 0700);
}
static void pct_encode(const char *s, char *out, size_t osz) {
    size_t n = 0;
    for (; *s && n + 4 < osz; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = (char)c;
        else n += (size_t)snprintf(out + n, 4, "%%%02X", c);
    }
    out[n] = 0;
}
static void pct_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static int ask(const char *title, const char *text, Edit *ed, int cancel_btn);
static void show_message(const char *text) { ask("xfiles", text, NULL, 0); }

/* Top-most directory still sharing the filesystem with path. Needed for the
 * .Trash-$uid fallback when rename() fails with EXDEV. */
static int fs_root_of(const char *path, char *out, size_t osz) {
    char p[PATH_MAX], parent[PATH_MAX];
    struct stat st, pst;
    snprintf(p, sizeof p, "%s", path);
    if (lstat(p, &st) != 0) return 0;
    for (;;) {
        snprintf(parent, sizeof parent, "%s", p);
        char *sl = strrchr(parent, '/');
        if (!sl || sl == parent) { snprintf(out, osz, "/"); return 1; }
        *sl = 0;
        if (stat(parent, &pst) != 0 || pst.st_dev != st.st_dev) {
            snprintf(out, osz, "%s", p);
            return 1;
        }
        snprintf(p, sizeof p, "%s", parent);
    }
}
/* Returns 0 ok, 1 failed, 2 failed with EXDEV. */
static int trash_into(const char *path, const char *files_dir, const char *info_dir) {
    char name[300], tp[PATH_MAX + 64], ip[PATH_MAX + 512];
    snprintf(name, sizeof name, "%s", base_of(path));
    for (int i = 0; i < 100000; i++) {
        if (i == 0) snprintf(tp, sizeof tp, "%s/%s", files_dir, name);
        else snprintf(tp, sizeof tp, "%s/%s.%d", files_dir, name, i);
        snprintf(ip, sizeof ip, "%s/%s.trashinfo", info_dir, base_of(tp));
        if (!exists_lstat(tp) && !exists_lstat(ip)) break;
    }
    char enc[PATH_MAX * 3];
    pct_encode(path, enc, sizeof enc);
    char date[40];
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &tmv);
    FILE *f = fopen(ip, "w");
    if (!f) return 1;
    fprintf(f, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", enc, date);
    if (fclose(f) != 0) { unlink(ip); return 1; }
    if (rename(path, tp) != 0) {
        int e = errno;
        unlink(ip);
        return e == EXDEV ? 2 : 1;
    }
    return 0;
}
/* ~/.local/share/Trash first; on a foreign filesystem use .Trash-$uid there
 * instead of falling back to an immediate permanent delete. */
static int trash_one(const char *path) {
    trash_ensure();
    if (trash_into(path, trash_files, trash_info) == 0) return 0;
    char root[PATH_MAX + 64], d[PATH_MAX + 128], tf[PATH_MAX + 192], ti[PATH_MAX + 192];
    if (!fs_root_of(path, root, sizeof root)) return 1;
    snprintf(d, sizeof d, "%s/.Trash-%u", root, (unsigned)getuid());
    if (mkdir(d, 0700) != 0 && errno != EEXIST) return 1;
    snprintf(tf, sizeof tf, "%s/files", d);
    snprintf(ti, sizeof ti, "%s/info", d);
    if (mkdir(tf, 0700) != 0 && errno != EEXIST) return 1;
    if (mkdir(ti, 0700) != 0 && errno != EEXIST) return 1;
    return trash_into(path, tf, ti) == 0 ? 0 : 1;
}
static int in_a_trash(void) {
    if (under(cwd, trash_files)) return 1;
    char marker[48];
    snprintf(marker, sizeof marker, "/.Trash-%u/files", (unsigned)getuid());
    size_t l = strlen(cwd), m = strlen(marker);
    if (l < m) return 0;
    if (!strcmp(cwd + l - m, marker)) return 1;
    char *q = strstr(cwd, marker);
    return q && q[m] == '/';
}
/* Where restore information lives for the trash folder being browsed. */
static void trash_info_for_cwd(char *out, size_t osz) {
    snprintf(out, osz, "%s", trash_info);
    if (under(cwd, trash_files)) return;
    char marker[48];
    snprintf(marker, sizeof marker, "/.Trash-%u/files", (unsigned)getuid());
    char *q = strstr(cwd, marker);
    if (!q) return;
    size_t n = (size_t)(q - cwd);
    snprintf(out, osz, "%.*s/.Trash-%u/info", (int)n, cwd, (unsigned)getuid());
}

static void perm_delete(char **paths, int n) {
    for (int i = 0; i < n; i++) {
        char d[300];
        snprintf(d, sizeof d, "Deleting %s", base_of(paths[i]));
        int before = jq_n;
        job_add(0, d, "rm", "-rfv", "--", paths[i], (char *)NULL);
        Job *j = jq_n > before ? job_last() : NULL;
        if (j) { j->pmode = 2; j->pct = -1; }
    }
    start_next_job();
}

static void delete_selected(int permanent) {
    if (arc_readonly()) return;
    int n = nsel();
    if (!n) return;
    char **paths = malloc(sizeof(char *) * (size_t)n);
    if (!paths) { set_msg("Out of memory"); return; }
    int k = 0;
    for (int i = 0; i < nents; i++)
        if (sel[i]) {
            char p[PATH_MAX];
            full_path(p, sizeof p, cwd, ents[i].name);
            char *cp = strdup(p);
            if (cp) paths[k++] = cp;
        }
    if (k == 0) { free(paths); return; }
    int in_trash = in_a_trash();
    if (permanent || in_trash) {
        char t[300];
        if (n == 1) snprintf(t, sizeof t, "Permanently delete \"%s\"? This cannot be undone.", base_of(paths[0]));
        else snprintf(t, sizeof t, "Permanently delete %d items? This cannot be undone.", n);
        if (ask("Delete", t, NULL, 1)) { perm_delete(paths, n); last_op_clear(); }
    } else {
        char **failed = malloc(sizeof(char *) * (size_t)n);
        if (!failed) { set_msg("Out of memory"); 
            for (int i = 0; i < n; i++) free(paths[i]);
            free(paths); reload(); return; }
        int nf = 0;
        for (int i = 0; i < n; i++)
            if (trash_one(paths[i]) != 0) failed[nf++] = paths[i];
        if (nf) {
            char t[400];
            snprintf(t, sizeof t,
                     "%d item%s cannot be moved to a trash folder (also tried one on the same filesystem). Delete permanently?",
                     nf, nf == 1 ? "" : "s");
            if (ask("Delete", t, NULL, 1)) perm_delete(failed, nf);
        }
        free(failed);
        last_op_record(1, paths, k, NULL, 0);
        reload();
    }
    for (int i = 0; i < n; i++) free(paths[i]);
    free(paths);
}

static void empty_trash(void) {
    if (!ask("Empty trash", "Permanently delete everything in the trash?", NULL, 1)) return;
    /* No synchronous "find | wc -l" pre-count: it could freeze on a huge
     * trash.  Progress is counted from find -print output instead. */
    int before = jq_n;
    job_add(0, "Emptying trash (files)", "find", trash_files, "-mindepth", "1", "-print", "-delete", (char *)NULL);
    { Job *j = jq_n > before ? job_last() : NULL; if (j) { j->pmode = 2; j->ptotal = 0; j->pct = -1; } }
    before = jq_n;
    job_add(0, "Emptying trash (info)", "find", trash_info, "-mindepth", "1", "-print", "-delete", (char *)NULL);
    { Job *j = jq_n > before ? job_last() : NULL; if (j) { j->pmode = 2; j->ptotal = 0; j->pct = -1; } }
    start_next_job();
}

static void mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *pp = tmp + 1; *pp; pp++) {
        if (*pp == '/') {
            *pp = 0;
            mkdir(tmp, 0755);
            *pp = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void restore_last_deleted(void) {
    char info_dir[PATH_MAX], files_dir[PATH_MAX];
    snprintf(info_dir, sizeof info_dir, "%s/.local/share/Trash/info", home_dir());
    snprintf(files_dir, sizeof files_dir, "%s/.local/share/Trash/files", home_dir());
    DIR *d = opendir(info_dir);
    if (!d) { set_msg("Nothing to undo"); return; }
    char latest_date[64] = "";
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!ends_with_ci(de->d_name, ".trashinfo")) continue;
        char ipath[PATH_MAX];
        snprintf(ipath, sizeof ipath, "%s/%s", info_dir, de->d_name);
        FILE *f = fopen(ipath, "r");
        if (!f) continue;
        char line[PATH_MAX * 3], date[64] = "";
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "DeletionDate=", 13)) {
                line[strcspn(line, "\r\n")] = 0;
                snprintf(date, sizeof date, "%s", line + 13);
            }
        }
        fclose(f);
        if (date[0] && strcmp(date, latest_date) > 0) snprintf(latest_date, sizeof latest_date, "%s", date);
    }
    closedir(d);
    if (!latest_date[0]) { set_msg("Nothing to undo"); return; }
    d = opendir(info_dir);
    int n = 0;
    while ((de = readdir(d))) {
        if (!ends_with_ci(de->d_name, ".trashinfo")) continue;
        char ipath[PATH_MAX];
        snprintf(ipath, sizeof ipath, "%s/%s", info_dir, de->d_name);
        FILE *f = fopen(ipath, "r");
        if (!f) continue;
        char line[PATH_MAX * 3], orig[PATH_MAX] = "", date[64] = "";
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "Path=", 5)) {
                line[strcspn(line, "\r\n")] = 0;
                snprintf(orig, sizeof orig, "%s", line + 5);
            }
            if (!strncmp(line, "DeletionDate=", 13)) {
                line[strcspn(line, "\r\n")] = 0;
                snprintf(date, sizeof date, "%s", line + 13);
            }
        }
        fclose(f);
        if (strcmp(date, latest_date) != 0) continue;
        pct_decode(orig);
        if (!orig[0]) continue;
        char tname[PATH_MAX];
        snprintf(tname, sizeof tname, "%s", de->d_name);
        char *dot = strstr(tname, ".trashinfo");
        if (dot) *dot = 0;
        char tpath[PATH_MAX];
        snprintf(tpath, sizeof tpath, "%s/%s", files_dir, tname);
        char parent[PATH_MAX];
        snprintf(parent, sizeof parent, "%s", orig);
        char *sl = strrchr(parent, '/');
        if (sl) { *sl = 0; mkdir_p(parent); }
        if (rename(tpath, orig) == 0) { unlink(ipath); n++; }
    }
    closedir(d);
    if (n > 0) set_msg("Restored %d item(s)", n);
    else set_msg("Nothing to restore");
    reload();
    dirty = 1;
}

static void restore_selected(void) {
    char info_dir[PATH_MAX];
    trash_info_for_cwd(info_dir, sizeof info_dir);
    for (int i = 0; i < nents; i++) {
        if (!sel[i]) continue;
        char ip[PATH_MAX + 512], tp[PATH_MAX];
        full_path(tp, sizeof tp, cwd, ents[i].name);
        snprintf(ip, sizeof ip, "%s/%s.trashinfo", info_dir, ents[i].name);
        FILE *f = fopen(ip, "r");
        char line[PATH_MAX * 3], orig[PATH_MAX] = "";
        while (f && fgets(line, sizeof line, f))
            if (!strncmp(line, "Path=", 5)) {
                line[strcspn(line, "\r\n")] = 0;
                pct_decode(line + 5);
                snprintf(orig, sizeof orig, "%s", line + 5);
            }
        if (f) fclose(f);
        if (!orig[0]) { set_msg("No restore information for %s", ents[i].name); continue; }
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", orig);
        char *sl = strrchr(dir, '/');
        if (sl == dir) dir[1] = 0; else if (sl) *sl = 0;
        if (access(dir, W_OK) != 0) { set_msg("Cannot restore: %s does not exist", dir); continue; }
        char dest[PATH_MAX];
        unique_path(dest, sizeof dest, dir, base_of(orig), ents[i].is_dir);
        if (rename(tp, dest) == 0) unlink(ip);
        else set_msg("Cannot restore %s: %s", ents[i].name, strerror(errno));
    }
    reload();
}

static int valid_name(const char *n) {
    return n[0] && !strchr(n, '/') && strcmp(n, ".") && strcmp(n, "..");
}
static void rename_selected(void) {
    if (arc_readonly()) return;
    if (nsel() != 1) return;
    int idx = -1;
    for (int i = 0; i < nents; i++) if (sel[i]) idx = i;
    if (idx < 0) return;
    /* The modal dialog keeps running main_iter(), where inotify reloads and
     * du's re-sort can replace or realloc ents[]. Never keep a raw index or
     * pointer across ask(): remember the identity instead. */
    char *oldname = strdup(ents[idx].name);
    if (!oldname) return;
    char oldcwd[PATH_MAX], a[PATH_MAX];
    snprintf(oldcwd, sizeof oldcwd, "%s", cwd);
    full_path(a, sizeof a, oldcwd, oldname);
    struct stat ost;
    int have_st = (lstat(a, &ost) == 0);
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, oldname);
    if (!ask("Rename", "New name:", &e, 1)) { free(oldname); return; }
    int i = !strcmp(cwd, oldcwd) ? find_ent(oldname) : -1;
    if (i < 0) {
        set_msg("Cannot rename: %s no longer exists", oldname);
        free(oldname);
        return;
    }
    full_path(a, sizeof a, oldcwd, oldname);
    struct stat nst;
    if (have_st && (lstat(a, &nst) != 0 || nst.st_dev != ost.st_dev || nst.st_ino != ost.st_ino)) {
        set_msg("Cannot rename: %s changed while the dialog was open", oldname);
        free(oldname);
        return;
    }
    if (!valid_name(e.s)) { show_message("Invalid name."); free(oldname); return; }
    if (!strcmp(e.s, oldname)) { free(oldname); return; }
    char b[PATH_MAX];
    full_path(b, sizeof b, oldcwd, e.s);
    if (exists_lstat(b)) { show_message("A file with this name already exists."); free(oldname); return; }
    if (rename(a, b) != 0) {
        char t[300];
        snprintf(t, sizeof t, "Cannot rename: %s", strerror(errno));
        show_message(t);
        free(oldname);
        return;
    }
    free(oldname);
    reload();
    memset(sel, 0, (size_t)capents);
    i = find_ent(e.s);
    if (i >= 0) { sel[i] = 1; cur = anchor = i; ensure_visible(i); }
}
/* Common tail for both create actions: refresh and select the new entry. */
static void select_created(const char *name) {
    reload();
    memset(sel, 0, (size_t)capents);
    int i = find_ent(name);
    if (i >= 0) { sel[i] = 1; cur = anchor = i; ensure_visible(i); }
}
static void new_folder(void) {
    if (arc_readonly()) return;
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, "New folder");
    if (!ask("New folder", "Folder name:", &e, 1)) return;
    if (!valid_name(e.s)) { show_message("Invalid name."); return; }
    char p[PATH_MAX];
    full_path(p, sizeof p, cwd, e.s);
    if (exists_lstat(p)) { show_message("A file with this name already exists."); return; }
    if (mkdir(p, 0777) != 0) {
        char t[300];
        snprintf(t, sizeof t, "Cannot create folder: %s", strerror(errno));
        show_message(t);
        return;
    }
    select_created(e.s);
}
/* Empty regular file, same dialog flow as New folder. O_EXCL closes the
 * race between the existence check and creation. */
static void new_file(void) {
    if (arc_readonly()) return;
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, "New file");
    if (!ask("New file", "File name:", &e, 1)) return;
    if (!valid_name(e.s)) { show_message("Invalid name."); return; }
    char p[PATH_MAX];
    full_path(p, sizeof p, cwd, e.s);
    if (exists_lstat(p)) { show_message("A file with this name already exists."); return; }
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        if (errno == EEXIST) show_message("A file with this name already exists.");
        else {
            char t[300];
            snprintf(t, sizeof t, "Cannot create file: %s", strerror(errno));
            show_message(t);
        }
        return;
    }
    close(fd);
    select_created(e.s);
}

static void eject_drive(int di) {
    if (di < 0 || di >= ndrives) return;
    if (under(cwd, drives[di].mp)) go(home_dir(), 1, NULL);
    char d[200];
    snprintf(d, sizeof d, "Ejecting %s", drives[di].name);
    job_add(1, d, "sudo", "-n", "/usr/local/sbin/usb-eject", drives[di].mp, (char *)NULL);
    start_next_job();
}

/* ================================================================ text view */

static int is_text_name(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    static const char *exts[] = {"txt","md","markdown","text","c","h","cpp","cc","cxx","hpp",
        "py","sh","bash","json","xml","html","htm","css","js","ts","ini","cfg","conf",
        "log","csv","yaml","yml","toml","rs","go","java","rb","php","sql","diff","patch",
        "makefile","cmake","gitignore","env", NULL};
    char e[32]; snprintf(e, sizeof e, "%s", dot + 1);
    for (char *c = e; *c; c++) *c = (char)tolower((unsigned char)*c);
    for (int i = 0; exts[i]; i++) if (!strcmp(e, exts[i])) return 1;
    return 0;
}

/* Heuristic: read first 512 bytes; text if no NUL and mostly printable. */
static int looks_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char buf[512];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (n == 0) return 1; /* empty file -> treat as text */
    int bad = 0, has_nul = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = buf[i];
        if (c == 0) { has_nul = 1; break; }
        if (c < 0x09 || (c > 0x0d && c < 0x20)) { bad++; }
    }
    if (has_nul) return 0;
    return !bad || (bad * 10 < (int)n);
}

static void text_free(void) {
    free(text_buf); text_buf = NULL; text_len = text_cap = 0;
    free(text_clip); text_clip = NULL; text_clip_len = 0;
    text_search_clear();
    memset(&search_ed, 0, sizeof search_ed);
    search_active = 0;
    free(vrows); vrows = NULL; vrow_n = vrow_cap = 0;
    undo_clear_stack(&undo_stack, &undo_n, &undo_cap);
    undo_clear_stack(&redo_stack, &redo_n, &redo_cap);
}

static int text_load(const char *path) {
    text_free();
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    text_cap = (size_t)sz + 1;
    if (text_cap < 256) text_cap = 256;
    text_buf = malloc(text_cap);
    if (!text_buf) { fclose(f); return 0; }
    size_t rd = fread(text_buf, 1, (size_t)sz, f);
    fclose(f);
    text_len = rd;
    text_buf[text_len] = 0;
    rebuild_vrows();
    snprintf(text_path, sizeof text_path, "%s", path);
    text_cur = 0;
    text_has_sel = 0;
    text_scroll_y = 0;
    text_scroll_x = 0;
    text_modified = 0;
    return 1;
}

static void text_open(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 2 * 1024 * 1024) {
        set_msg("File too large for built-in editor. Use external opener.");
        open_file_path(path, base_of(path));
        return;
    }
    if (!text_load(path)) { set_msg("Cannot open %s", base_of(path)); return; }
    text_mode = 1;
    edit_blur();
    search_active = 0;
    set_title();
    memset(&search_ed, 0, sizeof search_ed);
    text_search_clear();
    dirty = 1;
}

static int text_close(void) {
    if (text_modified) {
        if (!ask("Close", "Discard changes?", NULL, 1)) return 0;
    }
    text_free();
    text_mode = 0;
    text_path[0] = 0;
    dirty = 1;
    if (!go(cwd, 0, NULL)) go(home_dir(), 0, NULL);
    return 1;
}

static int viscols(void) {
    int c = (win_w - 12) / (mono_w ? mono_w : 8);
    return c < 1 ? 1 : c;
}
static size_t logical_line_end(size_t start) {
    size_t le = start;
    while (le < text_len && text_buf[le] != '\n') le++;
    return le;
}

static size_t wrap_row_end(size_t start, size_t le) {
    int vc = viscols();
    size_t q = start;
    int ncp = 0;
    /* Only look at one row's worth of characters; counting the whole logical
     * line first made opening a file with a single huge line O(n^2). */
    while (q < le && ncp < vc) {
        size_t nq = u8nexti(text_buf, (int)q);
        if (nq == q) { q++; if (q > le) q = le; }
        else q = nq;
        ncp++;
    }
    if (q >= le) return le;
    size_t last_break = 0; int found = 0;
    size_t r = start;
    while (r < q) {
        if (text_buf[r] == ' ' || text_buf[r] == '\t') { last_break = u8nexti(text_buf, (int)r); found = 1; }
        r = u8nexti(text_buf, (int)r);
    }
    if (found) return last_break;
    return q;
}

static void rebuild_vrows(void) {
    /* free */
    free(vrows); vrows = NULL; vrow_n = vrow_cap = 0;
    if (!text_buf) { /* at least one empty row */
        vrows = malloc(sizeof(size_t));
        if (vrows) { vrows[0] = 0; vrow_n = 1; vrow_cap = 1; }
        return;
    }
    size_t i = 0;
    while (i <= text_len) {
        size_t le = i;
        while (le < text_len && text_buf[le] != '\n') le++;
        size_t pos = i;
        if (pos >= le) {
            /* empty logical line -> one row */
            if (vrow_n == vrow_cap) {
                int nc = vrow_cap ? vrow_cap * 2 : 64;
                size_t *nv = realloc(vrows, sizeof(size_t) * (size_t)nc);
                if (!nv) break;
                vrows = nv; vrow_cap = nc;
            }
            vrows[vrow_n++] = i;
        } else {
            while (pos < le) {
                size_t nxt = wrap_row_end(pos, le);
                if (vrow_n == vrow_cap) {
                    int nc = vrow_cap ? vrow_cap * 2 : 64;
                    size_t *nv = realloc(vrows, sizeof(size_t) * (size_t)nc);
                    if (!nv) break;
                    vrows = nv; vrow_cap = nc;
                }
                vrows[vrow_n++] = pos;
                pos = nxt;
                if (pos >= le) break;
            }
        }
        if (le >= text_len) break;
        i = le + 1;
    }
    if (vrow_n == 0) {
        vrows = malloc(sizeof(size_t));
        if (vrows) { vrows[0] = 0; vrow_n = 1; vrow_cap = 1; }
    }
}

static int visual_row_count(void) { return vrow_n > 0 ? vrow_n : 1; }
static size_t visual_row_start(int row) {
    if (row < 0) row = 0;
    if (row >= vrow_n) row = vrow_n - 1;
    if (row < 0) row = 0;
    if (!vrows || vrow_n == 0) return 0;
    return vrows[row];
}
static int visual_row_of(size_t pos) {
    if (!vrows || vrow_n == 0) return 0;
    int lo = 0, hi = vrow_n - 1, ans = 0;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (vrows[mid] <= pos) { ans = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return ans;
}

static size_t text_line_start(size_t pos) { return visual_row_start(visual_row_of(pos)); }
static size_t text_line_end(size_t pos) {
    int row = visual_row_of(pos);
    size_t s = visual_row_start(row);
    size_t le = logical_line_end(s);
    return wrap_row_end(s, le);
}
static int text_line_index(size_t pos) { return visual_row_of(pos); }
static int text_line_count(void) { return visual_row_count(); }
static size_t text_line_start_by_index(int idx) { return visual_row_start(idx); }

static void text_ensure_cap(size_t need) {
    if (need + 1 <= text_cap) return;
    size_t nc = text_cap ? text_cap * 2 : 256;
    while (nc < need + 1) nc *= 2;
    char *nb = realloc(text_buf, nc);
    if (!nb) return;
    text_buf = nb;
    text_cap = nc;
}

static void text_insert(const char *s, size_t n) {
    if (text_has_sel) {
        size_t a = text_sel0 < text_sel1 ? text_sel0 : text_sel1;
        size_t b = text_sel0 < text_sel1 ? text_sel1 : text_sel0;
        char *saved = malloc(b - a + 1);
        if (saved) { memcpy(saved, text_buf + a, b - a); saved[b - a] = 0; }
        undo_push(1, a, b - a, saved);
        memmove(text_buf + a, text_buf + b, text_len - b + 1);
        text_len -= (b - a);
        text_cur = a;
        text_has_sel = 0;
    }
    char *saved_ins = malloc(n + 1);
    if (saved_ins) { memcpy(saved_ins, s, n); saved_ins[n] = 0; }
    undo_push(0, text_cur, n, saved_ins);
    text_ensure_cap(text_len + n);
    if (text_cap < text_len + n + 1) { return; }
    memmove(text_buf + text_cur + n, text_buf + text_cur, text_len - text_cur + 1);
    memcpy(text_buf + text_cur, s, n);
    text_len += n;
    text_cur += n;
    text_modified = 1;
    rebuild_vrows();
    dirty = 1;
}

static void text_delete_selection(void) {
    if (!text_has_sel) return;
    size_t a = text_sel0 < text_sel1 ? text_sel0 : text_sel1;
    size_t b = text_sel0 < text_sel1 ? text_sel1 : text_sel0;
    char *saved = malloc(b - a + 1);
    if (saved) { memcpy(saved, text_buf + a, b - a); saved[b - a] = 0; }
    undo_push(1, a, b - a, saved);
    memmove(text_buf + a, text_buf + b, text_len - b + 1);
    text_len -= (b - a);
    text_cur = a;
    text_has_sel = 0;
    text_modified = 1;
    rebuild_vrows();
    dirty = 1;
}

static void text_backspace(void) {
    if (text_has_sel) { text_delete_selection(); return; }
    if (text_cur == 0) return;
    size_t p = u8prev(text_buf, (int)text_cur);
    char *saved = malloc(text_cur - p + 1);
    if (saved) { memcpy(saved, text_buf + p, text_cur - p); saved[text_cur - p] = 0; }
    undo_push(1, p, text_cur - p, saved);
    memmove(text_buf + p, text_buf + text_cur, text_len - text_cur + 1);
    text_len -= (text_cur - p);
    text_cur = p;
    text_modified = 1;
    rebuild_vrows();
    dirty = 1;
}

static void text_delete_fwd(void) {
    if (text_has_sel) { text_delete_selection(); return; }
    if (text_cur >= text_len) return;
    size_t q = u8nexti(text_buf, (int)text_cur);
    char *saved = malloc(q - text_cur + 1);
    if (saved) { memcpy(saved, text_buf + text_cur, q - text_cur); saved[q - text_cur] = 0; }
    undo_push(1, text_cur, q - text_cur, saved);
    memmove(text_buf + text_cur, text_buf + q, text_len - q + 1);
    text_len -= (q - text_cur);
    text_modified = 1;
    rebuild_vrows();
    dirty = 1;
}


/* ---- undo/redo ---- */
static void undo_clear_stack(UndoRec **st, int *n, int *cap) {
    for (int i = 0; i < *n; i++) free((*st)[i].text);
    free(*st); *st = NULL; *n = 0; *cap = 0;
}
static void undo_push(int type, size_t pos, size_t len, char *text_owned) {
    /* new edit clears redo */
    undo_clear_stack(&redo_stack, &redo_n, &redo_cap);
    if (undo_n == undo_cap) {
        int nc = undo_cap ? undo_cap * 2 : 64;
        UndoRec *nu = realloc(undo_stack, sizeof(UndoRec) * (size_t)nc);
        if (!nu) { free(text_owned); return; }
        undo_stack = nu; undo_cap = nc;
    }
    undo_stack[undo_n].type = type;
    undo_stack[undo_n].pos = pos;
    undo_stack[undo_n].len = len;
    undo_stack[undo_n].text = text_owned;
    undo_n++;
}
static void text_undo(void) {
    if (undo_n == 0) { set_msg("Nothing to undo"); return; }
    UndoRec r = undo_stack[--undo_n];
    undo_stack[undo_n].text = NULL;
    /* apply inverse */
    if (r.type == 0) { /* was insert -> delete */
        if (r.pos + r.len <= text_len) {
            memmove(text_buf + r.pos, text_buf + r.pos + r.len, text_len - (r.pos + r.len) + 1);
            text_len -= r.len;
        }
        text_cur = r.pos;
    } else { /* was delete -> insert */
        text_ensure_cap(text_len + r.len);
        if (text_cap >= text_len + r.len + 1 && r.text) {
            memmove(text_buf + r.pos + r.len, text_buf + r.pos, text_len - r.pos + 1);
            memcpy(text_buf + r.pos, r.text, r.len);
            text_len += r.len;
        }
        text_cur = r.pos + r.len;
    }
    /* push to redo */
    if (redo_n == redo_cap) {
        int nc = redo_cap ? redo_cap * 2 : 64;
        UndoRec *nu = realloc(redo_stack, sizeof(UndoRec) * (size_t)nc);
        if (nu) { redo_stack = nu; redo_cap = nc; }
    }
    if (redo_n < redo_cap) {
        redo_stack[redo_n] = r;
        redo_n++;
    } else {
        free(r.text);
    }
    text_modified = 1;
    text_has_sel = 0;
    rebuild_vrows();
    dirty = 1;
}
static void text_redo(void) {
    if (redo_n == 0) { set_msg("Nothing to redo"); return; }
    UndoRec r = redo_stack[--redo_n];
    redo_stack[redo_n].text = NULL;
    if (r.type == 0) { /* redo insert */
        if (r.text) {
            text_ensure_cap(text_len + r.len);
            if (text_cap >= text_len + r.len + 1) {
                memmove(text_buf + r.pos + r.len, text_buf + r.pos, text_len - r.pos + 1);
                memcpy(text_buf + r.pos, r.text, r.len);
                text_len += r.len;
            }
        }
        text_cur = r.pos + r.len;
    } else { /* redo delete */
        if (r.pos + r.len <= text_len) {
            memmove(text_buf + r.pos, text_buf + r.pos + r.len, text_len - (r.pos + r.len) + 1);
            text_len -= r.len;
        }
        text_cur = r.pos;
    }
    /* push back to undo stack (manual, no redo clear) */
    if (undo_n == undo_cap) {
        int nc = undo_cap ? undo_cap * 2 : 64;
        UndoRec *nu = realloc(undo_stack, sizeof(UndoRec) * (size_t)nc);
        if (!nu) { free(r.text); set_msg("Out of memory"); return; }
        undo_stack = nu; undo_cap = nc;
    }
    undo_stack[undo_n] = r;
    undo_n++;
    /* r.text ownership transferred */
    text_modified = 1;
    text_has_sel = 0;
    rebuild_vrows();
    dirty = 1;
}


static void text_copy(void) {
    if (!text_has_sel) return;
    size_t a = text_sel0 < text_sel1 ? text_sel0 : text_sel1;
    size_t b = text_sel0 < text_sel1 ? text_sel1 : text_sel0;
    free(text_clip);
    text_clip = malloc(b - a + 1);
    if (text_clip) { memcpy(text_clip, text_buf + a, b - a); text_clip[b-a] = 0; text_clip_len = b - a; }
    else text_clip_len = 0;
    /* X clipboard ownership (best effort) */
    if (text_clip && text_clip_len) {
        text_clip_owner = 1;
        text_primary_owner = 1;
        edit_clip_owner = 0;
        Atom xa_clip = XInternAtom(dpy, "CLIPBOARD", False);
        XSetSelectionOwner(dpy, xa_clip, mainwin, CurrentTime);
        XSetSelectionOwner(dpy, XA_PRIMARY, mainwin, CurrentTime);
    }
}

static void text_cut(void) {
    text_copy();
    text_delete_selection();
}

static void text_paste(void) {
    if (text_clip && text_clip_len) { text_insert(text_clip, text_clip_len); return; }
    Atom clip = XInternAtom(dpy, "CLIPBOARD", False);
    Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    XConvertSelection(dpy, clip, utf8, XInternAtom(dpy, "XFILES_SEL", False), mainwin, CurrentTime);
    XFlush(dpy);
    long end = now_ms() + 200;
    while (now_ms() < end) {
        if (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type == SelectionNotify) {
                if (ev.xselection.property != None) {
                    Atom type; int fmt; unsigned long n, after; unsigned char *data = NULL;
                    if (XGetWindowProperty(dpy, mainwin, ev.xselection.property, 0, 65536, True,
                                           AnyPropertyType, &type, &fmt, &n, &after, &data) == Success && data) {
                        text_insert((const char *)data, n);
                        XFree(data);
                    }
                }
                return;
            }
            handle_event(&ev);
        } else {
            struct pollfd pf = {ConnectionNumber(dpy), POLLIN, 0};
            poll(&pf, 1, 10);
        }
    }
}

static void text_select_all(void) {
    text_sel0 = 0; text_sel1 = text_len; text_has_sel = (text_len > 0);
    text_cur = text_len;
    dirty = 1;
}

static void text_move_left(void) {
    if (text_has_sel) { text_cur = (text_sel0 < text_sel1 ? text_sel0 : text_sel1); text_has_sel = 0; dirty=1; return; }
    if (text_cur > 0) { text_cur = u8prev(text_buf, (int)text_cur); dirty = 1; }
}
static void text_move_right(void) {
    if (text_has_sel) { text_cur = (text_sel0 < text_sel1 ? text_sel1 : text_sel0); text_has_sel = 0; dirty=1; return; }
    if (text_cur < text_len) { text_cur = u8nexti(text_buf, (int)text_cur); dirty = 1; }
}
static void text_move_up(void) {
    if (text_has_sel) { text_cur = (text_sel0 < text_sel1 ? text_sel0 : text_sel1); text_has_sel = 0; }
    int row = text_line_index(text_cur);
    if (row <= 0) { text_cur = 0; dirty = 1; return; }
    size_t cur_start = text_line_start(text_cur);
    int ccol = 0;
    size_t p = cur_start;
    while (p < text_cur) { p = u8nexti(text_buf, (int)p); ccol++; }
    size_t prev_start = text_line_start_by_index(row - 1);
    size_t prev_end = text_line_end(prev_start);
    size_t np = prev_start;
    int cc = 0;
    while (cc < ccol && np < prev_end) { np = u8nexti(text_buf, (int)np); cc++; }
    text_cur = np;
    dirty = 1;
}
static void text_move_down(void) {
    if (text_has_sel) { text_cur = (text_sel0 < text_sel1 ? text_sel1 : text_sel0); text_has_sel = 0; }
    int row = text_line_index(text_cur);
    int total = text_line_count();
    if (row >= total - 1) { text_cur = text_len; dirty = 1; return; }
    size_t cur_start = text_line_start(text_cur);
    int ccol = 0;
    size_t p = cur_start;
    while (p < text_cur) { p = u8nexti(text_buf, (int)p); ccol++; }
    size_t next_start = text_line_start_by_index(row + 1);
    size_t next_end = text_line_end(next_start);
    size_t np = next_start;
    int cc = 0;
    while (cc < ccol && np < next_end) { np = u8nexti(text_buf, (int)np); cc++; }
    text_cur = np;
    dirty = 1;
}
static void text_home(void) { text_cur = text_line_start(text_cur); text_has_sel = 0; dirty = 1; }
static void text_end(void) { text_cur = text_line_end(text_cur); text_has_sel = 0; dirty = 1; }
static void text_page_up(int nlines) {
    int li = text_line_index(text_cur);
    int nl = li - nlines; if (nl < 0) nl = 0;
    size_t ns = text_line_start_by_index(nl);
    size_t ls = text_line_start(text_cur);
    int ccol = 0;
    size_t p = ls;
    while (p < text_cur) { p = u8nexti(text_buf, (int)p); ccol++; }
    size_t ne = text_line_end(ns);
    size_t np = ns;
    int cc = 0;
    while (cc < ccol && np < ne) { np = u8nexti(text_buf, (int)np); cc++; }
    text_cur = np;
    dirty = 1;
}
static void text_page_down(int nlines) {
    int li = text_line_index(text_cur);
    int total = text_line_count();
    int nl = li + nlines; if (nl >= total) nl = total - 1;
    size_t ns = text_line_start_by_index(nl);
    size_t ls = text_line_start(text_cur);
    int ccol = 0;
    size_t p = ls;
    while (p < text_cur) { p = u8nexti(text_buf, (int)p); ccol++; }
    size_t ne = text_line_end(ns);
    size_t np = ns;
    int cc = 0;
    while (cc < ccol && np < ne) { np = u8nexti(text_buf, (int)np); cc++; }
    text_cur = np;
    dirty = 1;
}

static void text_save(void) {
    if (!text_path[0]) return;
    char tmp[PATH_MAX + 16];
    snprintf(tmp, sizeof tmp, "%s.tmp", text_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { set_msg("Cannot save %s", base_of(text_path)); return; }
    size_t w = fwrite(text_buf, 1, text_len, f);
    int ok = (w == text_len) && (fflush(f) == 0) && (fclose(f) == 0);
    if (!ok) { unlink(tmp); set_msg("Cannot save %s", base_of(text_path)); return; }
    if (rename(tmp, text_path) != 0) { unlink(tmp); set_msg("Cannot save %s", base_of(text_path)); return; }
    text_modified = 0;
    set_msg("Saved %s", base_of(text_path));
    set_title();
    dirty = 1;
}

static void text_save_as(const char *newname) {
    if (!valid_name(newname)) { show_message("Invalid name."); return; }
    char dir[PATH_MAX], out[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", text_path);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
    snprintf(out, sizeof out, "%s/%s", dir, newname);
    if (exists_lstat(out)) {
        char t[300];
        snprintf(t, sizeof t, "%s already exists. Overwrite?", newname);
        if (!ask("Save as", t, NULL, 1)) return;
    }
    char tmp[PATH_MAX + 16];
    snprintf(tmp, sizeof tmp, "%s.tmp", out);
    FILE *f = fopen(tmp, "wb");
    if (!f) { set_msg("Cannot save %s", newname); return; }
    size_t w = fwrite(text_buf, 1, text_len, f);
    int ok = (w == text_len) && (fflush(f) == 0) && (fclose(f) == 0);
    if (!ok) { unlink(tmp); set_msg("Cannot save %s", newname); return; }
    if (rename(tmp, out) != 0) { unlink(tmp); set_msg("Cannot save %s", newname); return; }
    snprintf(text_path, sizeof text_path, "%s", out);
    text_modified = 0;
    set_msg("Saved %s", newname);
    set_title();
    dirty = 1;
}

static void text_save_as_prompt(void) {
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, base_of(text_path));
    e.sel_start = 0; e.sel_end = (int)strlen(e.s); e.cur = (int)strlen(e.s);
    if (!ask("Save as", "Name:", &e, 1)) return;
    if (e.s[0]) text_save_as(e.s);
}

static void text_search_clear(void) {
    free(search_hits); search_hits = NULL;
    search_nhits = 0; search_hitcap = 0; search_hit_idx = -1;
    search_origin_saved = 0;
    search_pending = 0;
}

static void text_select_match(int i) {
    if (i < 0 || i >= search_nhits) return;
    search_hit_idx = i;
    size_t pos = search_hits[i];
    size_t len = strlen(search_ed.s);
    text_sel0 = pos;
    text_sel1 = pos + len;
    text_has_sel = 1;
    text_cur = pos + len;
    text_scroll_x = 0;
    /* scroll to show (по началу совпадения) */
    int li = text_line_index(pos);
    int line_h = font_h + 4;
    int max_lines = (win_h - TB_H - ST_H) / line_h;
    if (max_lines < 1) max_lines = 1;
    if (li < text_scroll_y) text_scroll_y = li;
    if (li >= text_scroll_y + max_lines) text_scroll_y = li - max_lines + 1;
    if (text_scroll_y < 0) text_scroll_y = 0;
    dirty = 1;
}

static void text_do_find(void) {
    text_search_clear();
    const char *q = search_ed.s;
    if (!q[0]) { dirty = 1; return; }
    size_t qlen = strlen(q);
    int qcp = 0;
    const unsigned char *qq = (const unsigned char *)q;
    while (qq < (const unsigned char *)(q + qlen)) { u8next(&qq); qcp++; }
    if (qcp == 0) qcp = 1;
    for (size_t i = 0; i < text_len; ) {
        int ok = 1;
        size_t ip = i, qp = 0;
        while (qp < qlen && ip < text_len) {
            const unsigned char *a = (const unsigned char *)(text_buf + ip);
            const unsigned char *b = (const unsigned char *)(q + qp);
            int ca = u8next(&a);
            int cb = u8next(&b);
            if (ca >= 'A' && ca <= 'Z') ca += 32;
            if (cb >= 'A' && cb <= 'Z') cb += 32;
            if (ca != cb) { ok = 0; break; }
            ip = (size_t)(a - (const unsigned char *)text_buf);
            qp = (size_t)(b - (const unsigned char *)q);
        }
        if (ok && qp == qlen) {
            if (search_nhits == search_hitcap) {
                int nc = search_hitcap ? search_hitcap * 2 : 64;
                size_t *nh = realloc(search_hits, sizeof(size_t) * (size_t)nc);
                if (!nh) break;
                search_hits = nh; search_hitcap = nc;
            }
            search_hits[search_nhits++] = i;
            size_t qi = i; int advc = 0;
            while (advc < qcp && qi < text_len) { qi = u8nexti(text_buf, (int)qi); advc++; }
            if (qi <= i) qi = i + 1;
            i = qi;
        } else {
            size_t ni = u8nexti(text_buf, (int)i);
            if (ni == i) ni = i + 1;
            i = ni;
        }
    }
    if (search_nhits > 0) {
        text_select_match(0);
        set_msg("%d match%s", search_nhits, search_nhits == 1 ? "" : "es");
    } else {
        set_msg("No matches");
    }
    dirty = 1;
}

static void text_search_next(void) {
    if (search_nhits <= 0) return;
    int ni = search_hit_idx + 1;
    if (ni >= search_nhits) ni = 0;
    text_select_match(ni);
    hover_sb = 2;
    hover_sb_clear_at = now_ms() + 100;
    dirty = 1;
}
static void text_search_prev(void) {
    if (search_nhits <= 0) return;
    int ni = search_hit_idx - 1;
    if (ni < 0) ni = search_nhits - 1;
    text_select_match(ni);
    hover_sb = 1;
    hover_sb_clear_at = now_ms() + 100;
    dirty = 1;
}


static void text_key(XKeyEvent *ke) {
    KeySym ks, lat;
    char b[64];
    int n;
    get_key(ke, main_ic, &ks, &lat, b, &n);
    unsigned st = ke->state;
    int ctrl = (st & ControlMask) != 0, shift = (st & ShiftMask) != 0, alt = (st & Mod1Mask) != 0;
    dirty = 1;
    cursor_blink_visible = 1;
    cursor_blink_last = now_ms();

    /* Search field focused? */
    if (search_active) {
        if (ks == XK_Escape) {
            search_active = 0;
            search_pending = 0;
            cursor_blink_visible = 1;
            cursor_blink_last = now_ms();
            dirty = 1;
            return;
        }
        if (ks == XK_Return || ks == XK_KP_Enter) { search_pending = 0; text_do_find(); return; }
        if (ks == XK_Left) { text_search_prev(); return; }
        if (ks == XK_Right) { text_search_next(); return; }
        cursor_blink_visible = 1;
        cursor_blink_last = now_ms();
        edit_key(&search_ed, ks, lat, b, n, st);
        /* Rescan after a short pause, not for every character typed. */
        search_pending = 1;
        search_due = now_ms() + 250;
        return;
    }
    if (ctrl) {
        switch (lat) {
        case XK_s:
            if (shift) {
                text_save_as_prompt();
            } else {
                text_save();
            }
            return;
        case XK_f:
            if (!search_origin_saved) {
                search_origin_cur = text_cur;
                search_origin_has_sel = text_has_sel;
                search_origin_sel0 = text_sel0;
                search_origin_sel1 = text_sel1;
                search_origin_saved = 1;
            }
            search_active = 1;
            if (!search_ed.s[0]) edit_set(&search_ed, "");
            search_ed.sel_start = search_ed.sel_end = -1;
            search_ed.cur = (int)strlen(search_ed.s);
            cursor_blink_visible = 1;
            cursor_blink_last = now_ms();
            dirty = 1;
            return;
        case XK_l:
            edit_active = 1;
            edit_set(&pathed, text_path);
            pathed.readonly = 1;
            pathed.sel_start = 0;
            pathed.sel_end = (int)strlen(pathed.s);
            pathed.cur = pathed.sel_end;
            cursor_blink_visible = 1;
            cursor_blink_last = now_ms();
            edit_drag_anchor = -1;
            return;
        case XK_a: text_select_all(); return;
        case XK_c: text_copy(); return;
        case XK_x: text_cut(); return;
        case XK_v: text_paste(); return;
        case XK_z:
            if (shift) text_redo(); else text_undo();
            return;
        case XK_Home: text_cur = 0; text_has_sel = 0; return;
        case XK_End: text_cur = text_len; text_has_sel = 0; return;
        }
    }

    /* Escape: clear selection first, then close */
    if (ks == XK_Escape) {
        if (text_has_sel) { text_has_sel = 0; }
        else { text_close(); }
        return;
    }
    /* Backspace: close if at start with no selection, else delete */
    if (ks == XK_BackSpace) {
        if (text_has_sel) text_delete_selection();
        else if (text_cur > 0) text_backspace();
        return;
    }
    if (ks == XK_Delete || ks == XK_KP_Delete) { text_delete_fwd(); return; }
    if (ks == XK_Return || ks == XK_KP_Enter) {
        text_insert("\n", 1);
        /* ensure cursor visible handled in draw */
        return;
    }
    if (ks == XK_Tab) { text_insert("    ", 4); return; }
    if (ks == XK_Left) {
        if (shift) {
            if (!text_has_sel) { text_sel0 = text_sel1 = text_cur; text_has_sel = 1; }
            int _hs = text_has_sel; text_has_sel = 0;
            text_move_left();
            text_has_sel = _hs;
            text_sel1 = text_cur;
        } else {
            text_move_left();
        }
        return;
    }
    if (ks == XK_Right) {
        if (shift) {
            if (!text_has_sel) { text_sel0 = text_sel1 = text_cur; text_has_sel = 1; }
            int _hs = text_has_sel; text_has_sel = 0;
            text_move_right();
            text_has_sel = _hs;
            text_sel1 = text_cur;
        } else {
            text_move_right();
        }
        return;
    }
    if (ks == XK_Up) {
        if (shift) {
            if (!text_has_sel) { text_sel0 = text_sel1 = text_cur; text_has_sel = 1; }
            int _hs = text_has_sel; text_has_sel = 0;
            text_move_up();
            text_has_sel = _hs;
            text_sel1 = text_cur;
        } else {
            text_move_up();
        }
        return;
    }
    if (ks == XK_Down) {
        if (shift) {
            if (!text_has_sel) { text_sel0 = text_sel1 = text_cur; text_has_sel = 1; }
            int _hs = text_has_sel; text_has_sel = 0;
            text_move_down();
            text_has_sel = _hs;
            text_sel1 = text_cur;
        } else {
            text_move_down();
        }
        return;
    }
    if (ks == XK_Home) { text_home(); return; }
    if (ks == XK_End) { text_end(); return; }
    if (ks == XK_Page_Up) { text_page_up((win_h - TB_H - ST_H) / (font_h + 4)); return; }
    if (ks == XK_Page_Down) { text_page_down((win_h - TB_H - ST_H) / (font_h + 4)); return; }
    /* typed text */
    if (n > 0 && !alt && (unsigned char)b[0] >= 0x20) {
        if (text_has_sel) text_delete_selection();
        text_insert(b, (size_t)n);
    }
}

/* draw text view */
static void draw_text_view(void) {
    int w = win_w, h = win_h;
    fill(buf, 0, 0, w, h, C_BG);
    /* toolbar (как в файловом менеджере) */
    fill(buf, 0, 0, w, TB_H, C_PANEL);
    fill(buf, 0, TB_H - 1, w, 1, C_LINE);
    static const int bk[NBTN] = {IK_MENU, IK_BACK, IK_FWD, IK_UP};
    for (int b = 0; b < NBTN; b++) {
        int enabled = 1;
        if (b == 1 && undo_n == 0) enabled = 0;
        if (b == 2 && redo_n == 0) enabled = 0;
        if (enabled) {
            draw_button(6 + b * 32, 4, 28, TB_H - 9, bk[b], hover_btn == b);
        } else {
            draw_button(6 + b * 32, 4, 28, TB_H - 9, bk[b], 0);
            XSetForeground(dpy, gc, pix(C_PANEL));
            XSetFillStyle(dpy, gc, FillStippled);
            static Pixmap stip;
            if (!stip) {
                static const char bits[] = {0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa};
                stip = XCreateBitmapFromData(dpy, root, bits, 8, 8);
            }
            XSetStipple(dpy, gc, stip);
            XFillRectangle(dpy, buf, gc, 6 + b * 32, 4, 28, (unsigned)(TB_H - 9));
            XSetFillStyle(dpy, gc, FillSolid);
        }
    }
    {
        int px = 6 + NBTN * 32 + 6;
        if (!edit_active) snprintf(pathed.s, sizeof pathed.s, "%s", text_path);
        edit_draw(buf, px, 4, w - px - 6, TB_H - 9, &pathed, edit_active);
    }
    /* text area */
    int y = TB_H;
    int line_h = font_h + 4;
    int max_lines = (h - y - ST_H) / line_h;
    if (max_lines < 1) max_lines = 1;
    int total = text_line_count();
    if (text_scroll_y > total - max_lines && total > max_lines) text_scroll_y = total - max_lines;
    if (text_scroll_y < 0) text_scroll_y = 0;
    /* ensure cursor visible */
    int cur_row = text_line_index(text_cur);
    if (cur_row < text_scroll_y) text_scroll_y = cur_row;
    if (cur_row >= text_scroll_y + max_lines) text_scroll_y = cur_row - max_lines + 1;
    if (text_scroll_y < 0) text_scroll_y = 0;
    for (int li = 0; li < max_lines; li++) {
        int idx = text_scroll_y + li;
        if (idx >= total) break;
        size_t ls = text_line_start_by_index(idx);
        size_t le = text_line_end(ls);
        int cy = y + li * line_h + line_h / 2;
        /* selection columns within this visual row */
        int sel_start_col = -1, sel_end_col = -1;
        if (text_has_sel) {
            size_t sa = text_sel0 < text_sel1 ? text_sel0 : text_sel1;
            size_t sb = text_sel0 < text_sel1 ? text_sel1 : text_sel0;
            size_t a = sa > ls ? sa : ls;
            size_t b = sb < le ? sb : le;
            if (a < b && a >= ls && b <= le) {
                int ca = 0, cb = 0;
                size_t pp = ls;
                while (pp < a) { if (text_buf[pp] == '\t') ca += 4; else ca++; pp = u8nexti(text_buf, (int)pp); }
                pp = ls;
                while (pp < b) { if (text_buf[pp] == '\t') cb += 4; else cb++; pp = u8nexti(text_buf, (int)pp); }
                sel_start_col = ca;
                sel_end_col = cb;
            }
        }
        int cw = mono_w ? mono_w : 8;
        if (sel_start_col >= 0) {
            int x0 = 6 + sel_start_col * cw;
            int x1 = 6 + sel_end_col * cw;
            if (x0 < 6) x0 = 6;
            if (x1 > w - 6) x1 = w - 6;
            if (x1 > x0) fill(buf, x0, y + li * line_h, x1 - x0, line_h, C_SEL);
        }
        /* build line buffer */
        char linebuf[4096];
        size_t lb = 0;
        size_t lp = ls;
        while (lp < le && lb < sizeof linebuf - 1) {
            int c = (unsigned char)text_buf[lp];
            if (c == '\t') { if (lb + 4 < sizeof linebuf) { linebuf[lb++]=' '; linebuf[lb++]=' '; linebuf[lb++]=' '; linebuf[lb++]=' '; } }
            else linebuf[lb++] = (char)c;
            lp = u8nexti(text_buf, (int)lp);
        }
        linebuf[lb] = 0;
        draw_text(buf, 6, cy, linebuf, C_TEXT);
        /* cursor */
        if (text_cur >= ls && text_cur <= le && text_line_index(text_cur) == idx) {
            /* tab expansion for cursor column */
            int ccol2 = 0;
            size_t pp = ls;
            while (pp < text_cur) { if (text_buf[pp] == '\t') ccol2 += 4; else ccol2++; pp = u8nexti(text_buf, (int)pp); }
            int cxp = 6 + ccol2 * cw;
            if (!search_active && cursor_blink_visible && cxp >= 6 && cxp < w - 6) fill(buf, cxp, y + li * line_h + (line_h - font_h) / 2, 2, font_h, 0xffffff);
        }
    }
    /* status bar */
    fill(buf, 0, h - ST_H, w, ST_H, C_PANEL);
    fill(buf, 0, h - ST_H, w, 1, C_LINE);
    char st[256];
    size_t rs = text_line_start(text_cur);
    int ccol = 0; size_t pp = rs;
    while (pp < text_cur) { pp = u8nexti(text_buf, (int)pp); ccol++; }
    snprintf(st, sizeof st, "Ln %d/%d  Col %d  %s", text_line_index(text_cur) + 1, total, ccol + 1, text_modified ? "modified" : "saved");
    char stfit[256];
    fit_text(st, 190, stfit, sizeof stfit);
    /* search UI at left edge */
    int sy = h - ST_H, sh = ST_H;
    int sx = 6;
    draw_text(buf, sx, h - ST_H / 2, "Find:", C_DIM);
    sx += 40;
    int sw = 120;
    if (hover_sb == 0) { fill(buf, sx, sy, sw, sh, C_SEL); frame(buf, sx, sy, sw, sh, C_ACC); }
    edit_draw(buf, sx, sy, sw, sh, &search_ed, search_active);
    int px = sx + sw + 4;
    int nav_enabled = (search_nhits > 0);
    if (nav_enabled && hover_sb == 1) { fill(buf, px, sy, 20, sh, C_SEL); frame(buf, px, sy, 20, sh, C_ACC); }
    draw_text(buf, px + 6, h - ST_H / 2, "<", (nav_enabled && hover_sb == 1) ? C_TEXT : C_DIM);
    if (nav_enabled && hover_sb == 2) { fill(buf, px + 24, sy, 20, sh, C_SEL); frame(buf, px + 24, sy, 20, sh, C_ACC); }
    draw_text(buf, px + 24 + 6, h - ST_H / 2, ">", (nav_enabled && hover_sb == 2) ? C_TEXT : C_DIM);
    char cnt[64];
    if (search_nhits > 0) snprintf(cnt, sizeof cnt, "%d/%d", search_hit_idx + 1, search_nhits);
    else if (search_ed.s[0]) snprintf(cnt, sizeof cnt, "0");
    else cnt[0] = 0;
    int cntw = cnt[0] ? text_w(cnt) + 4 : 0;
    if (cnt[0]) draw_text(buf, px + 48, h - ST_H / 2, cnt, C_DIM);
    /* status text after count with small gap */
    draw_text(buf, px + 48 + cntw + 8, h - ST_H / 2, stfit, C_DIM);
    dirty = 0;
    XCopyArea(dpy, buf, mainwin, gc, 0, 0, (unsigned)w, (unsigned)h, 0, 0);
}

/* ================================================================ text view */

/* ---------------------------------------------------------------- drawing */

static int col_size_x, col_date_x, col_name_w; /* computed in draw */
static int show_date;

static void fmt_size(off_t sz, char *out, size_t osz) {
    static const char *u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = (double)sz;
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    if (i == 0) snprintf(out, osz, "%lld B", (long long)sz);
    else snprintf(out, osz, "%.1f %s", v, u[i]);
}
static int is_audio(const char *name) {
    static const char *ex[] = {"wav", "flac", "mp3", "ogg", "oga", "opus", "aif", "aiff", "mid",
                               "midi", "m4a", "aac", NULL};
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return 0;
    for (int i = 0; ex[i]; i++)
        if (!strcasecmp(dot + 1, ex[i])) return 1;
    return 0;
}
static int in_clip_cut(const char *name) {
    if (!clip_cut || !clip_n) return 0;
    char p[PATH_MAX];
    full_path(p, sizeof p, cwd, name);
    for (int i = 0; i < clip_n; i++)
        if (!strcmp(clip[i], p)) return 1;
    return 0;
}
static void layout_cols(void) {
    int lw = list_w() - SCROLL_W;
    int size_w = w_size_ref + 24;
    int date_w = w_date_ref + 24;
    show_date = lw >= 480;
    col_size_x = list_x() + lw - size_w - (show_date ? date_w : 0);
    col_date_x = list_x() + lw - date_w;
    col_name_w = col_size_x - (list_x() + 6 + 16 + 6) - 6;
}

static void draw_button(int x, int y, int w, int h, int icon, int hov) {
    if (hov) fill(buf, x, y, w, h, 0x444444);
    draw_icon(buf, x + (w - 16) / 2, y + (h - 16) / 2, icon, hov ? 0x444444 : C_PANEL);
}
static int btn_enabled(int b) {
    if (b == 0) return 1;
    if (b == 1) return hist_pos > 0;
    if (b == 2) return hist_pos + 1 < hist_n;
    return strcmp(cwd, "/") != 0;
}
static void draw_main(void) {
    if (!buf) return;
    if (text_mode) { draw_text_view(); return; }
    int rh = row_h();
    layout_cols();
    fill(buf, 0, 0, win_w, win_h, C_BG);
    /* list rows */
    for (int i = scroll_row; i < nents; i++) {
        int y = list_y() + (i - scroll_row) * rh;
        if (y >= list_y() + list_h()) break;
        unsigned bg = sel[i] ? C_SEL : C_BG;
        fill(buf, list_x(), y, list_w() - SCROLL_W, rh, bg);
        Entry *e = &ents[i];
        int kind = e->is_dir ? IK_FOLDER : is_audio(e->name) ? IK_AUDIO : IK_FILE;
        if (e->is_link) kind |= IK_LINK;
        draw_icon(buf, list_x() + 6, y + (rh - 16) / 2, kind, bg);
        unsigned tc = in_clip_cut(e->name) ? 0x777777 : C_TEXT;
        char t[1100];
        fit_text(e->name, col_name_w, t, sizeof t);
        draw_text(buf, list_x() + 6 + 16 + 6, y + rh / 2, t, tc);
        {
            char s[40];
            if (e->size < 0) snprintf(s, sizeof s, "...");
            else fmt_size(e->size, s, sizeof s);
            draw_text(buf, col_size_x + 24 + w_size_ref - text_w(s), y + rh / 2, s, sel[i] ? C_TEXT : C_DIM);
        }
        if (show_date) {
            char d[40];
            struct tm tmv;
            localtime_r(&e->mtime, &tmv);
            strftime(d, sizeof d, "%d-%m-%Y %H:%M", &tmv);
            draw_text(buf, col_date_x + 12, y + rh / 2, d, sel[i] ? C_TEXT : C_DIM);
        }
        if (i == cur) frame(buf, list_x(), y, list_w() - SCROLL_W, rh, C_ACC);
    }
    if (nents == 0) draw_text(buf, list_x() + 14, list_y() + 20, "(empty folder)", C_DIM);
    /* scrollbar */
    {
        int x = win_w - SCROLL_W, y = list_y(), h = list_h();
        fill(buf, x, y, SCROLL_W, h, C_PANEL);
        int vr = view_rows();
        if (nents > vr) {
            int th = h * vr / nents;
            if (th < 24) th = 24;
            int ty = y + (h - th) * scroll_row / (nents - vr);
            fill(buf, x + 1, ty, SCROLL_W - 2, th, 0x666666);
        }
    }
    /* header */
    fill(buf, list_x(), TB_H, list_w(), HDR_H, C_PANEL);
    fill(buf, list_x(), TB_H + HDR_H - 1, list_w(), 1, C_LINE);
    {
        const char *arrow = sort_desc ? " v" : " ^";
        char t[40];
        snprintf(t, sizeof t, "Name%s", sort_col == 0 ? arrow : "");
        draw_text(buf, list_x() + 6 + 16 + 6, TB_H + HDR_H / 2, t, C_DIM);
        snprintf(t, sizeof t, "Size%s", sort_col == 1 ? arrow : "");
        draw_text(buf, col_size_x + 24 + w_size_ref - text_w(t), TB_H + HDR_H / 2, t, C_DIM);
        if (show_date) {
            snprintf(t, sizeof t, "Modified%s", sort_col == 2 ? arrow : "");
            draw_text(buf, col_date_x + 12, TB_H + HDR_H / 2, t, C_DIM);
        }
    }
    /* toolbar */
    fill(buf, 0, 0, win_w, TB_H, C_PANEL);
    fill(buf, 0, TB_H - 1, win_w, 1, C_LINE);
    static const int bk[NBTN] = {IK_MENU, IK_BACK, IK_FWD, IK_UP};
    for (int b = 0; b < NBTN; b++) {
        int en = btn_enabled(b);
        draw_button(6 + b * 32, 4, 28, TB_H - 9, bk[b], hover_btn == b && en);
        if (!en) { /* dim by overdrawing a stipple */
            XSetForeground(dpy, gc, pix(C_PANEL));
            XSetFillStyle(dpy, gc, FillStippled);
            static Pixmap stip;
            if (!stip) {
                static const char bits[] = {0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa};
                stip = XCreateBitmapFromData(dpy, root, bits, 8, 8);
            }
            XSetStipple(dpy, gc, stip);
            XFillRectangle(dpy, buf, gc, 6 + b * 32, 4, 28, (unsigned)(TB_H - 9));
            XSetFillStyle(dpy, gc, FillSolid);
        }
    }
    {
        int px = 6 + NBTN * 32 + 6;
        if (!edit_active) snprintf(pathed.s, sizeof pathed.s, "%s", cwd);
        edit_draw(buf, px, 4, win_w - px - 6, TB_H - 9, &pathed, edit_active);
    }
    /* status bar */
    fill(buf, 0, win_h - ST_H, win_w, ST_H, C_PANEL);
    fill(buf, 0, win_h - ST_H, win_w, 1, C_LINE);
    {
        char t[800];
        long now = now_ms();
        if (jpid > 0) {
            int pct = jcur.pct;
            if (pct < 0 && jcur.ptotal > 0) {
                pct = (int)(jcur.pdone * 100 / jcur.ptotal);
                if (pct > 100) pct = 100;
            }
            if (pct < 0 && batch_total > 0) {
                int curpct = jcur.pdone > 0 ? 50 : 0;
                pct = (int)((batch_done * 100 + curpct) / batch_total);
                if (pct > 100) pct = 100;
            }
            if (jcur.pitem[0]) {
                if (pct >= 0) snprintf(t, sizeof t, "%s: %s — %d%%", jcur.desc, jcur.pitem, pct);
                else snprintf(t, sizeof t, "%s: %s", jcur.desc, jcur.pitem);
            } else {
                if (pct >= 0) snprintf(t, sizeof t, "%s — %d%%", jcur.desc, pct);
                else snprintf(t, sizeof t, "%s... %lds", jcur.desc, (now - jstart) / 1000);
            }
            if (jq_n) snprintf(t + strlen(t), sizeof t - strlen(t), "  (+%d queued)", jq_n);
            snprintf(t + strlen(t), sizeof t - strlen(t), "   (Esc to cancel)");
        } else if (msg[0] && now < t_msg) {
            snprintf(t, sizeof t, "%s", msg);
        } else {
            int n = nsel();
            if (n) {
                off_t tot = 0;
                for (int i = 0; i < nents; i++) if (sel[i] && ents[i].size > 0) tot += ents[i].size;
                char s[40];
                fmt_size(tot, s, sizeof s);
                snprintf(t, sizeof t, "%d of %d selected, %s", n, nents, s);
            } else {
                snprintf(t, sizeof t, "%d item%s", nents, nents == 1 ? "" : "s");
            }
            if (typebuf[0] && now < t_type) snprintf(t + strlen(t), sizeof t - strlen(t), "   search: %s", typebuf);
        }
        char f[900];
        fit_text(t, win_w - 16, f, sizeof f);
        draw_text(buf, 8, win_h - ST_H / 2 + 1, f, C_DIM);
    }
    XCopyArea(dpy, buf, mainwin, gc, 0, 0, (unsigned)win_w, (unsigned)win_h, 0, 0);
    dirty = 0;
}

/* ----------------------------------------------------------- modal dialog */

static struct {
    Window win;
    Pixmap buf;
    XIC ic;
    int w, h, result, hover;
    char lines[10][200];
    int nlines;
    Edit *ed;
    int cancel_btn;
    int ok_x, ok_w, cancel_x, cancel_w, btn_y, btn_h, entry_y, entry_h, entry_x, entry_w;
} dlg;


static void wrap_text(const char *text, int maxw) {
    dlg.nlines = 0;
    char word[200], line[200] = "";
    const char *p = text;
    while (*p && dlg.nlines < 10) {
        int n = 0;
        while (*p && *p != ' ' && n < 190) word[n++] = *p++;
        word[n] = 0;
        while (*p == ' ') p++;
        char test[420];
        snprintf(test, sizeof test, "%s%s%s", line, line[0] ? " " : "", word);
        if (line[0] && text_w(test) > maxw) {
            snprintf(dlg.lines[dlg.nlines++], sizeof dlg.lines[0], "%s", line);
            snprintf(line, sizeof line, "%s", word);
        } else {
            snprintf(line, sizeof line, "%s", test);
        }
    }
    if (line[0] && dlg.nlines < 10) snprintf(dlg.lines[dlg.nlines++], sizeof dlg.lines[0], "%s", line);
}
static void dlg_button(int x, int w, int icon, int hov, const char *label) {
    unsigned bg = hov ? 0x444444 : 0x222222;
    fill(dlg.buf, x, dlg.btn_y, w, dlg.btn_h, bg);
    draw_icon(dlg.buf, x + 10, dlg.btn_y + (dlg.btn_h - 16) / 2, icon, bg);
    draw_text(dlg.buf, x + 32, dlg.btn_y + dlg.btn_h / 2, label, C_TEXT);
}
static void draw_dialog(void) {
    if (!dlg.buf) return;
    fill(dlg.buf, 0, 0, dlg.w, dlg.h, 0x222222);
    int lh = font_h + 4;
    for (int i = 0; i < dlg.nlines; i++) draw_text(dlg.buf, 12, 12 + lh / 2 + i * lh, dlg.lines[i], C_TEXT);
    if (dlg.ed) edit_draw(dlg.buf, dlg.entry_x, dlg.entry_y, dlg.entry_w, dlg.entry_h, dlg.ed, 1);
    dlg_button(dlg.ok_x, dlg.ok_w, IK_CHECK, dlg.hover == 1, "OK");
    if (dlg.cancel_btn) dlg_button(dlg.cancel_x, dlg.cancel_w, IK_CROSS, dlg.hover == 2, "Cancel");
    XCopyArea(dpy, dlg.buf, dlg.win, gc, 0, 0, (unsigned)dlg.w, (unsigned)dlg.h, 0, 0);
}
static void get_key(XKeyEvent *ke, XIC ic, KeySym *ks, KeySym *lat, char *b, int *n) {
    Status st = 0;
    *ks = NoSymbol;
    if (ic) {
        *n = Xutf8LookupString(ic, ke, b, 63, ks, &st);
        if (st == XBufferOverflow) *n = 0;
    } else {
        *n = XLookupString(ke, b, 63, ks, NULL);
    }
    if (*n < 0) *n = 0;
    b[*n] = 0;
    *lat = XLookupKeysym(ke, 0);
    if (*ks == NoSymbol) *ks = *lat;
}
static int dlg_hit(int x, int y) {
    if (y >= dlg.btn_y && y < dlg.btn_y + dlg.btn_h) {
        if (x >= dlg.ok_x && x < dlg.ok_x + dlg.ok_w) return 1;
        if (dlg.cancel_btn && x >= dlg.cancel_x && x < dlg.cancel_x + dlg.cancel_w) return 2;
    }
    return 0;
}
static void dialog_event(XEvent *ev) {
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0) draw_dialog();
        break;
    case KeyPress: {
        KeySym ks, lat;
        char b[64];
        int n;
        get_key(&ev->xkey, dlg.ic, &ks, &lat, b, &n);
        if (ks == XK_Return || ks == XK_KP_Enter) { dlg.result = 1; break; }
        if (ks == XK_Escape) { dlg.result = 2; break; }
        if (dlg.ed && edit_key(dlg.ed, ks, lat, b, n, ev->xkey.state)) draw_dialog();
        break;
    }
    case MotionNotify: {
        int h = dlg_hit(ev->xmotion.x, ev->xmotion.y);
        if (h != dlg.hover) { dlg.hover = h; draw_dialog(); }
        break;
    }
    case ButtonPress:
        if (dlg.ed && ev->xbutton.button == Button1 && ev->xbutton.y >= dlg.entry_y &&
            ev->xbutton.y < dlg.entry_y + dlg.entry_h) {
            edit_click(dlg.ed, ev->xbutton.x - dlg.entry_x);
            draw_dialog();
        }
        break;
    case ButtonRelease:
        if (ev->xbutton.button == Button1) {
            int h = dlg_hit(ev->xbutton.x, ev->xbutton.y);
            if (h) dlg.result = h;
        }
        break;
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == A_DELETE) dlg.result = 2;
        break;
    }
}
static void main_iter(int max_wait);
static int ask(const char *title, const char *text, Edit *ed, int cancel_btn) {
    memset(&dlg, 0, sizeof dlg);
    dlg.ed = ed;
    dlg.cancel_btn = cancel_btn;
    wrap_text(text, 340);
    int tw = 0;
    for (int i = 0; i < dlg.nlines; i++) {
        int w = text_w(dlg.lines[i]);
        if (w > tw) tw = w;
    }
    dlg.btn_h = 26;
    dlg.ok_w = 32 + text_w("OK") + 12;
    dlg.cancel_w = 32 + text_w("Cancel") + 12;
    int content_w = tw > (ed ? 320 : 140) ? tw : (ed ? 320 : 140);
    int bt = dlg.ok_w + (cancel_btn ? 8 + dlg.cancel_w : 0);
    if (bt > content_w) content_w = bt;
    dlg.w = content_w + 24;
    int lh = font_h + 4, y = 12 + lh * dlg.nlines + 8;
    if (ed) {
        dlg.entry_x = 12; dlg.entry_w = content_w; dlg.entry_y = y; dlg.entry_h = 26;
        y += dlg.entry_h + 12;
    }
    dlg.btn_y = y;
    dlg.h = y + dlg.btn_h + 12;
    /* Buttons are centered in the dialog instead of pinned to the right. */
    {
        int total = dlg.ok_w + (cancel_btn ? 8 + dlg.cancel_w : 0);
        dlg.ok_x = (dlg.w - total) / 2;
        if (cancel_btn) dlg.cancel_x = dlg.ok_x + dlg.ok_w + 8;
    }
    int x = (win_w > 0 ? 0 : 0), yy = 0;
    Window dummy;
    int rx, ry;
    XTranslateCoordinates(dpy, mainwin, root, 0, 0, &rx, &ry, &dummy);
    x = rx + (win_w - dlg.w) / 2;
    yy = ry + (win_h - dlg.h) / 3;
    x = clampi(x, 0, scr_w - dlg.w);
    yy = clampi(yy, 0, scr_h - dlg.h);
    XSetWindowAttributes at;
    at.background_pixel = pix(0x222222);
    at.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
                    PointerMotionMask | StructureNotifyMask;
    dlg.win = XCreateWindow(dpy, root, x, yy, (unsigned)dlg.w, (unsigned)dlg.h, 0, depth, InputOutput,
                            vis, CWBackPixel | CWEventMask, &at);
    XChangeProperty(dpy, dlg.win, A_NAME, A_UTF8, 8, PropModeReplace, (unsigned char *)title, (int)strlen(title));
    XStoreName(dpy, dlg.win, title);
    XClassHint ch = {(char *)"xfiles-dialog", (char *)"Xfiles"};
    XSetClassHint(dpy, dlg.win, &ch);
    XWMHints wmh;
    memset(&wmh, 0, sizeof wmh);
    wmh.flags = InputHint;
    wmh.input = True;
    XSetWMHints(dpy, dlg.win, &wmh);
    XSizeHints sh;
    memset(&sh, 0, sizeof sh);
    sh.flags = PMinSize | PMaxSize | USPosition;
    sh.min_width = sh.max_width = dlg.w;
    sh.min_height = sh.max_height = dlg.h;
    sh.x = x; sh.y = yy;
    XSetWMNormalHints(dpy, dlg.win, &sh);
    XSetTransientForHint(dpy, dlg.win, mainwin);
    Atom type = A_TYPE_DIALOG;
    XChangeProperty(dpy, dlg.win, A_TYPE, XA_ATOM, 32, PropModeReplace, (unsigned char *)&type, 1);
    Atom prot = A_DELETE;
    XChangeProperty(dpy, dlg.win, A_PROTOCOLS, XA_ATOM, 32, PropModeReplace, (unsigned char *)&prot, 1);
    if (xim)
        dlg.ic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow,
                           dlg.win, XNFocusWindow, dlg.win, (char *)NULL);
    dlg.buf = XCreatePixmap(dpy, dlg.win, (unsigned)dlg.w, (unsigned)dlg.h, (unsigned)depth);
    XMapRaised(dpy, dlg.win);
    XFlush(dpy);
    while (!dlg.result && !quit_flag) main_iter(100);
    int res = dlg.result == 1;
    if (dlg.ic) XDestroyIC(dlg.ic);
    XFreePixmap(dpy, dlg.buf);
    XDestroyWindow(dpy, dlg.win);
    dlg.win = 0;
    dlg.buf = 0;
    XFlush(dpy);
    dirty = 1;
    return res;
}

/* --------------------------------------------------------------- zip */

static void zip_selected(void) {
    if (in_archive) { set_msg("Already inside an archive"); return; }
    int n = nsel();
    if (!n) return;
    if (!find_tool("zip")) { set_msg("zip is not installed"); return; }
    char outname[PATH_MAX];
    if (n == 1) {
        int k = -1;
        for (int i = 0; i < nents; i++) if (sel[i]) { k = i; break; }
        snprintf(outname, sizeof outname, "%s.zip", ents[k].name);
    } else {
        Edit e;
        memset(&e, 0, sizeof e);
        edit_set(&e, "archive.zip");
        if (!ask("Archive", "Archive name:", &e, 1)) return;
        snprintf(outname, sizeof outname, "%s", e.s);
        if (!ends_with_ci(outname, ".zip")) {
            size_t l = strlen(outname);
            if (l + 4 < sizeof outname) memcpy(outname + l, ".zip", 5);
        }
    }
    if (!valid_name(outname)) { show_message("Invalid name."); return; }
    char outpath[PATH_MAX];
    unique_path(outpath, sizeof outpath, cwd, outname, 0);
    const char *outbase = base_of(outpath);
    char *cmd = NULL;
    size_t cap = 0;
    FILE *m = open_memstream(&cmd, &cap);
    if (!m) { set_msg("Out of memory"); return; }
    char qout[PATH_MAX * 4 + 4];
    if (shquote(outpath, qout, sizeof qout) != 0) {
        fclose(m); free(cmd); set_msg("Path is too long for zip"); return;
    }
    fputs("zip -r -y ", m);
    fputs(qout, m);
    char q[PATH_MAX * 4 + 4];
    int bad = 0;
    for (int i = 0; i < nents && !bad; i++) {
        if (!sel[i]) continue;
        char nm[PATH_MAX + 4];
        if (ents[i].name[0] == '-') snprintf(nm, sizeof nm, "./%s", ents[i].name);
        else snprintf(nm, sizeof nm, "%s", ents[i].name);
        if (shquote(nm, q, sizeof q) != 0) { bad = 1; break; }
        fputc(' ', m);
        fputs(q, m);
    }
    if (fclose(m) != 0) bad = 1;
    if (bad) { free(cmd); set_msg("Path is too long for zip"); return; }
    char desc[160];
    snprintf(desc, sizeof desc, "Creating %s", outbase);
    int before = jq_n;
    job_add(0, desc, "sh", "-c", cmd, NULL);
    { Job *j = jq_n > before ? job_last() : NULL; if (j) { j->pmode = 2; j->pct = -1; } }
    free(cmd);
    set_msg("Creating %s", outbase);
}

/* ------------------------------------------------------------ popup menu */

enum { M_OPEN = 1, M_CUT, M_COPY, M_PASTE, M_RENAME, M_TRASH, M_DELETE, M_NEWDIR, M_NEWFILE,
       M_ZIP, M_EXTRACT, M_EXTRACTTO, M_ARCDELETE, M_HIDDEN, M_RESTORE, M_EMPTY, M_EJECT, M_XTERM };
typedef struct { const char *label, *hint; int id, enabled; } MItem;
static struct {
    Window win;
    Pixmap buf;
    int x, y, w, h, n, hover, done, result;
    long opened;
    MItem it[24];
    int top[25];
} pm;

static int item_h(const MItem *m) { return m->id < 0 ? 7 : 24; }
static void draw_menu(void) {
    if (!pm.buf) return;
    fill(pm.buf, 0, 0, pm.w, pm.h, 0x252525);
    frame(pm.buf, 0, 0, pm.w, pm.h, 0x555555);
    for (int i = 0; i < pm.n; i++) {
        MItem *m = &pm.it[i];
        if (m->id < 0) { fill(pm.buf, 6, pm.top[i] + 3, pm.w - 12, 1, 0x555555); continue; }
        if (i == pm.hover && m->enabled) {
            fill(pm.buf, 2, pm.top[i], pm.w - 4, 24, C_SEL);
            frame(pm.buf, 2, pm.top[i], pm.w - 4, 24, C_ACC);
        }
        unsigned c = m->enabled ? C_TEXT : 0x777777;
        draw_text(pm.buf, 12, pm.top[i] + 12, m->label, c);
        if (m->hint) draw_text(pm.buf, pm.w - 12 - text_w(m->hint), pm.top[i] + 12, m->hint, 0x888888);
    }
    XCopyArea(dpy, pm.buf, pm.win, gc, 0, 0, (unsigned)pm.w, (unsigned)pm.h, 0, 0);
}
static int menu_item_at(int y) {
    for (int i = 0; i < pm.n; i++)
        if (y >= pm.top[i] && y < pm.top[i] + item_h(&pm.it[i])) return i;
    return -1;
}
static void menu_event(XEvent *ev) {
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0) draw_menu();
        break;
    case MotionNotify: {
        int i = menu_item_at(ev->xmotion.y);
        if (ev->xmotion.x < 0 || ev->xmotion.x >= pm.w) i = -1;
        if (i >= 0 && (pm.it[i].id < 0)) i = -1;
        if (i != pm.hover) { pm.hover = i; draw_menu(); }
        break;
    }
    case ButtonPress:
        if (ev->xbutton.x < 0 || ev->xbutton.y < 0 || ev->xbutton.x >= pm.w || ev->xbutton.y >= pm.h) {
            pm.done = 1;
            pm.result = -1;
        }
        break;
    case ButtonRelease:
        if (now_ms() - pm.opened > 300 && ev->xbutton.button == Button1) {
            int i = menu_item_at(ev->xbutton.y);
            if (ev->xbutton.x >= 0 && ev->xbutton.x < pm.w && i >= 0 && pm.it[i].id > 0 && pm.it[i].enabled) {
                pm.done = 1;
                pm.result = pm.it[i].id;
            }
        }
        break;
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (ks == XK_Escape) { pm.done = 1; pm.result = -1; }
        else if (ks == XK_Return || ks == XK_KP_Enter) {
            if (pm.hover >= 0 && pm.it[pm.hover].enabled) { pm.done = 1; pm.result = pm.it[pm.hover].id; }
        } else if (ks == XK_Down || ks == XK_Up) {
            int d = ks == XK_Down ? 1 : -1, i = pm.hover;
            for (int k = 0; k < pm.n; k++) {
                i = (i + d + pm.n) % pm.n;
                if (pm.it[i].id > 0 && pm.it[i].enabled) { pm.hover = i; break; }
            }
            draw_menu();
        }
        break;
    }
    }
}
/* Returns the chosen item id or -1. */
static int menu_run(int x, int y, MItem *items, int n) {
    memset(&pm, 0, sizeof pm);
    int w = 120, h = 2;
    for (int i = 0; i < n; i++) {
        pm.it[i] = items[i];
        pm.top[i] = h;
        h += item_h(&items[i]);
        if (items[i].id > 0) {
            int tw = text_w(items[i].label) + 24 + (items[i].hint ? text_w(items[i].hint) + 24 : 0);
            if (tw > w) w = tw;
        }
    }
    pm.n = n;
    pm.w = w;
    pm.h = h + 2;
    pm.x = clampi(x, 0, scr_w - pm.w);
    pm.y = y + pm.h > scr_h ? (y - pm.h > 0 ? y - pm.h : 0) : y;
    pm.hover = -1;
    XSetWindowAttributes at;
    at.override_redirect = True;
    at.background_pixel = pix(0x2a2a2a);
    at.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask;
    pm.win = XCreateWindow(dpy, root, pm.x, pm.y, (unsigned)pm.w, (unsigned)pm.h, 0, depth, InputOutput,
                           vis, CWOverrideRedirect | CWBackPixel | CWEventMask, &at);
    pm.buf = XCreatePixmap(dpy, pm.win, (unsigned)pm.w, (unsigned)pm.h, (unsigned)depth);
    XMapRaised(dpy, pm.win);
    int g = XGrabPointer(dpy, pm.win, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
    XGrabKeyboard(dpy, pm.win, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    pm.opened = now_ms();
    pm.result = -1;
    if (g != GrabSuccess) pm.done = 1;
    draw_menu();
    while (!pm.done && !quit_flag) main_iter(100);
    XUngrabPointer(dpy, CurrentTime);
    XUngrabKeyboard(dpy, CurrentTime);
    XFreePixmap(dpy, pm.buf);
    XDestroyWindow(dpy, pm.win);
    pm.win = 0;
    pm.buf = 0;
    XFlush(dpy);
    dirty = 1;
    return pm.result;
}

/* --------------------------------------------------- address bar menu */
enum { A_SELALL = 200, A_DEL, A_CUT, A_COPY, A_PASTE };

static int addr_has_sel(void) {
    return pathed.sel_start >= 0 && pathed.sel_end >= 0 && pathed.sel_start != pathed.sel_end;
}

/* Focus the field without touching an existing selection. */
static void addr_focus(void) {
    if (edit_active) return;
    edit_active = 1;
    if (text_mode) { edit_set(&pathed, text_path); pathed.readonly = 1; }
    else { edit_set(&pathed, cwd); pathed.readonly = in_archive; }
    pathed.sel_start = pathed.sel_end = -1;
    pathed.cur = (int)strlen(pathed.s);
    cursor_blink_visible = 1;
    cursor_blink_last = now_ms();
}

static void addr_sel_all(void) {
    pathed.sel_start = 0;
    pathed.sel_end = (int)strlen(pathed.s);
    pathed.cur = pathed.sel_end;
    cursor_blink_visible = 1;
    cursor_blink_last = now_ms();
    dirty = 1;
}

static void addr_copy(int cut) {
    if (!addr_has_sel()) return;
    int a = pathed.sel_start < pathed.sel_end ? pathed.sel_start : pathed.sel_end;
    int b = pathed.sel_start < pathed.sel_end ? pathed.sel_end : pathed.sel_start;
    free(edit_clip); edit_clip = malloc((size_t)(b - a) + 1);
    if (edit_clip) {
        memcpy(edit_clip, pathed.s + a, (size_t)(b - a));
        edit_clip[b - a] = 0;
        edit_clip_len = (size_t)(b - a);
        edit_clip_own();
    } else edit_clip_len = 0;
    if (cut) {
        int len = (int)strlen(pathed.s);
        edit_undo_save(&pathed);
        memmove(pathed.s + a, pathed.s + b, (size_t)(len - b + 1));
        pathed.cur = a;
        pathed.sel_start = pathed.sel_end = -1;
    }
    dirty = 1;
}

static void addr_del(void) {
    if (!addr_has_sel()) return;
    int a = pathed.sel_start < pathed.sel_end ? pathed.sel_start : pathed.sel_end;
    int b = pathed.sel_start < pathed.sel_end ? pathed.sel_end : pathed.sel_start;
    int len = (int)strlen(pathed.s);
    edit_undo_save(&pathed);
    memmove(pathed.s + a, pathed.s + b, (size_t)(len - b + 1));
    pathed.cur = a;
    pathed.sel_start = pathed.sel_end = -1;
    dirty = 1;
}

static void addr_paste(void) {
    if (!edit_clip || !edit_clip_len) return;
    int len = (int)strlen(pathed.s);
    edit_undo_save(&pathed);
    if (addr_has_sel()) {
        int a = pathed.sel_start < pathed.sel_end ? pathed.sel_start : pathed.sel_end;
        int b = pathed.sel_start < pathed.sel_end ? pathed.sel_end : pathed.sel_start;
        memmove(pathed.s + a, pathed.s + b, (size_t)(len - b + 1));
        pathed.cur = a;
        pathed.sel_start = pathed.sel_end = -1;
        len = (int)strlen(pathed.s);
    }
    if (len + (int)edit_clip_len < (int)sizeof(pathed.s) - 1) {
        memmove(pathed.s + pathed.cur + edit_clip_len, pathed.s + pathed.cur, (size_t)(len - pathed.cur + 1));
        memcpy(pathed.s + pathed.cur, edit_clip, edit_clip_len);
        pathed.cur += (int)edit_clip_len;
    }
    dirty = 1;
}

static void addr_context_menu(int x, int y) {
    addr_focus();
    MItem m[8];
    int n = 0, has = addr_has_sel();
    int len = (int)strlen(pathed.s);
    int a = has ? (pathed.sel_start < pathed.sel_end ? pathed.sel_start : pathed.sel_end) : -1;
    int b = has ? (pathed.sel_start < pathed.sel_end ? pathed.sel_end : pathed.sel_start) : -1;
    int full = has && a == 0 && b == len;   /* whole line already selected */
    m[n++] = (MItem){"Cut", "Ctrl+X", A_CUT, has};
    m[n++] = (MItem){"Copy", "Ctrl+C", A_COPY, has};
    m[n++] = (MItem){"Paste", "Ctrl+V", A_PASTE, edit_clip && edit_clip_len};
    m[n++] = (MItem){"Delete", "Del", A_DEL, has};
    m[n++] = (MItem){"Select all", "Ctrl+A", A_SELALL, len > 0 && !full};
    int id = menu_run(x, y, m, n);
    switch (id) {
    case A_SELALL: addr_sel_all(); break;
    case A_DEL: addr_del(); break;
    case A_CUT: addr_copy(1); break;
    case A_COPY: addr_copy(0); break;
    case A_PASTE: addr_paste(); break;
    }
}

/* ------------------------------------------------------------ actions */

static void open_selected(void) {
    int n = nsel();
    if (!n) return;
    /* Copy the names before opening anything: opening an archive or a text
     * file reloads the listing and frees ents[], so walking ents[] while
     * calling open_entry() is a use-after-free. */
    char **names = calloc((size_t)n, sizeof(char *));
    int *dirs = calloc((size_t)n, sizeof(int));
    if (!names || !dirs) { free(names); free(dirs); set_msg("Out of memory"); return; }
    int k = 0;
    for (int i = 0; i < nents && k < n; i++) {
        if (!sel[i]) continue;
        if (n > 1 && ents[i].is_dir) continue;
        names[k] = strdup(ents[i].name);
        if (!names[k]) continue;
        dirs[k] = ents[i].is_dir;
        k++;
    }
    for (int i = 0; i < k; i++) {
        Entry e;
        memset(&e, 0, sizeof e);
        e.name = names[i];
        e.is_dir = dirs[i];
        open_entry(&e);
        free(names[i]);
    }
    free(names);
    free(dirs);
}
static void select_only(int i) {
    memset(sel, 0, (size_t)capents);
    if (i >= 0 && i < nents) sel[i] = 1;
    cur = anchor = i;
}
static void move_cursor(int i, int extend) {
    if (nents == 0) return;
    i = clampi(i, 0, nents - 1);
    if (extend && anchor >= 0) {
        memset(sel, 0, (size_t)capents);
        int a = anchor < i ? anchor : i, b = anchor < i ? i : anchor;
        for (int k = a; k <= b; k++) sel[k] = 1;
        cur = i;
    } else {
        select_only(i);
    }
    ensure_visible(i);
    dirty = 1;
}

static void do_action(int id, int arg) {
    switch (id) {
    case M_OPEN:
        if (arg >= 0) go(drives[arg].mp, 1, NULL);
        else open_selected();
        break;
    case M_CUT: clip_set(1); break;
    case M_COPY: clip_set(0); break;
    case M_PASTE: paste(); break;
    case M_RENAME: rename_selected(); break;
    case M_TRASH: delete_selected(0); break;
    case M_DELETE: delete_selected(1); break;
    case M_NEWDIR: new_folder(); break;
    case M_NEWFILE: new_file(); break;
    case M_ZIP: zip_selected(); break;
    case M_EXTRACT: extract_selected(); break;
    case M_EXTRACTTO:
        if (in_archive) arc_extract_to_prompt();
        else extract_to_prompt();
        break;
    case M_ARCDELETE: arc_delete_selected(); break;
    case M_HIDDEN: show_hidden = !show_hidden; reload(); break;
    case M_RESTORE: restore_selected(); break;
    case M_EMPTY: empty_trash(); break;
    case M_EJECT: eject_drive(arg); break;
    case M_XTERM: {
        /* on a single folder: its terminal; otherwise the current folder */
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", cwd);
        if (nsel() == 1)
            for (int i = 0; i < nents; i++)
                if (sel[i] && ents[i].is_dir) full_path(dir, sizeof dir, cwd, ents[i].name);
        char *argv[] = {"xterm", "-geometry", "116x38", NULL};
        child_dir = dir;
        start_child("xterm", argv);
        child_dir = NULL;
        break;
    }
    }
    dirty = 1;
}

static void context_menu(int x, int y, int on_item) {
    MItem m[20];
    int n = 0, in_trash = in_a_trash();
    int has = nsel() > 0 && on_item;
    if (has) {
        m[n++] = (MItem){"Open", "Enter", M_OPEN, 1};
        if (!in_trash) m[n++] = (MItem){"xterm", NULL, M_XTERM, 1};
        if (in_trash) m[n++] = (MItem){"Restore", NULL, M_RESTORE, 1};
        m[n++] = (MItem){"", NULL, -1, 0};
        m[n++] = (MItem){"Cut", "Ctrl+X", M_CUT, !in_archive};
        m[n++] = (MItem){"Copy", "Ctrl+C", M_COPY, !in_archive};
    }
    m[n++] = (MItem){"Paste", "Ctrl+V", M_PASTE, clip_n > 0 && !in_trash && !in_archive};
    if (has) {
        m[n++] = (MItem){"", NULL, -1, 0};
        m[n++] = (MItem){"Rename", "F2", M_RENAME, nsel() == 1 && !in_trash && !in_archive};
        if (in_archive) {
            m[n++] = (MItem){"Extract to...", NULL, M_EXTRACTTO, 1};
            m[n++] = (MItem){"Delete", "Del", M_ARCDELETE, 1};
        } else if (!in_trash) {
            m[n++] = (MItem){"Archive", NULL, M_ZIP, 1};
            m[n++] = (MItem){"Extract", NULL, M_EXTRACT, sel_has_archive()};
            m[n++] = (MItem){"Extract to...", NULL, M_EXTRACTTO, sel_has_archive()};
        }
        if (in_trash) m[n++] = (MItem){"Delete permanently", "Del", M_DELETE, 1};
        else if (!in_archive) {
            m[n++] = (MItem){"Move to trash", "Del", M_TRASH, 1};
            m[n++] = (MItem){"Delete permanently", "Shift+Del", M_DELETE, 1};
        }
    }
    m[n++] = (MItem){"", NULL, -1, 0};
    if (!in_trash) {
        if (!has) m[n++] = (MItem){"xterm", NULL, M_XTERM, !in_archive};
        m[n++] = (MItem){"New file", "Ctrl+Shift+N", M_NEWFILE, !in_archive};
        m[n++] = (MItem){"New folder", "Ctrl+N", M_NEWDIR, !in_archive};
    }
    else m[n++] = (MItem){"Empty trash", NULL, M_EMPTY, 1};
    m[n++] = (MItem){show_hidden ? "Hide hidden files" : "Show hidden files", "Ctrl+H", M_HIDDEN, 1};
    int id = menu_run(x, y, m, n);
    if (id > 0) do_action(id, -1);
}
/* Keyboard equivalent of the Menu key / right click on the current item. */
static void open_context_menu_key(void) {
    int y = cur >= 0 ? list_y() + (cur - scroll_row + 1) * row_h() : list_y();
    Window d; int rx, ry;
    XTranslateCoordinates(dpy, mainwin, root, list_x() + 40, y, &rx, &ry, &d);
    context_menu(rx, ry, cur >= 0);
}
/* The "burger" button: Home, Computer, Trash and the mounted drives. */
enum { G_HOME = 100, G_ROOT, G_TRASH, G_DRIVE = 110, G_EJECT = 130 };
static void places_menu(int x, int y) {
    static char lab[2][8][140];
    MItem m[24];
    int n = 0;
    m[n++] = (MItem){"Home", NULL, G_HOME, 1};
    m[n++] = (MItem){"/", NULL, G_ROOT, 1};
    m[n++] = (MItem){"Trash", NULL, G_TRASH, 1};
    if (ndrives) m[n++] = (MItem){"", NULL, -1, 0};
    for (int i = 0; i < ndrives && i < 8; i++) {
        snprintf(lab[0][i], sizeof lab[0][i], "%s", drives[i].name);
        snprintf(lab[1][i], sizeof lab[1][i], "Eject %s", drives[i].name);
        m[n++] = (MItem){lab[0][i], NULL, G_DRIVE + i, 1};
        m[n++] = (MItem){lab[1][i], NULL, G_EJECT + i, 1};
    }
    int id = menu_run(x, y, m, n);
    if (id == G_HOME) go(home_dir(), 1, NULL);
    else if (id == G_ROOT) go("/", 1, NULL);
    else if (id == G_TRASH) { trash_ensure(); go(trash_files, 1, NULL); }
    else if (id >= G_DRIVE && id < G_DRIVE + 8 && id - G_DRIVE < ndrives) go(drives[id - G_DRIVE].mp, 1, NULL);
    else if (id >= G_EJECT && id < G_EJECT + 8) eject_drive(id - G_EJECT);
}
/* Same anchor as the burger button, so keyboard and mouse open it identically. */
static void open_places_menu(void) {
    Window d; int rx, ry;
    XTranslateCoordinates(dpy, mainwin, root, 6, TB_H, &rx, &ry, &d);
    draw_main();
    places_menu(rx, ry + 2);
}

/* ----------------------------------------------------------------- events */

static void path_go(void) {
    char p[PATH_MAX];
    const char *s = pathed.s;
    while (*s == ' ') s++;
    if (s[0] == '~' && (s[1] == 0 || s[1] == '/')) snprintf(p, sizeof p, "%s%s", home_dir(), s + 1);
    else if (s[0] != '/') full_path(p, sizeof p, cwd, s);
    else snprintf(p, sizeof p, "%s", s);
    struct stat st;
    if (stat(p, &st) == 0 && !S_ISDIR(st.st_mode)) {
        char dir[PATH_MAX], name[256];
        snprintf(dir, sizeof dir, "%s", p);
        char *sl = strrchr(dir, '/');
        snprintf(name, sizeof name, "%s", sl + 1);
        if (sl == dir) dir[1] = 0; else *sl = 0;
        go(dir, 1, name);
    } else {
        go(p, 1, NULL);
    }
}

static int sort_hit(int x) {
    if (x >= col_size_x && x < col_date_x) return 1;
    if (show_date && x >= col_date_x) return 2;
    if (x < col_size_x) return 0;
    return 1;
}

static void main_key(XKeyEvent *ke) {
    KeySym ks, lat;
    char b[64];
    int n;
    get_key(ke, main_ic, &ks, &lat, b, &n);
    unsigned st = ke->state;
    int ctrl = (st & ControlMask) != 0, alt = (st & Mod1Mask) != 0, shift = (st & ShiftMask) != 0;
    if (edit_active) {
        if (ks == XK_Return || ks == XK_KP_Enter) { if (pathed.readonly) edit_blur(); else path_go(); }
        else if (ks == XK_Escape) edit_blur();
        else edit_key(&pathed, ks, lat, b, n, st);
        dirty = 1;
        return;
    }
    dirty = 1;
    if (ks == XK_Escape) {
        edit_blur();   /* clear any leftover address-bar selection */
        if (jpid > 0 || jq_n > 0) cancel_jobs();
        else { select_only(-1); typebuf[0] = 0; }
        return;
    }
    if (alt && ks == XK_Up) { go_up(); return; }
    if (alt && ks == XK_Left) { go_hist(-1); return; }
    if (alt && ks == XK_Right) { go_hist(1); return; }
    if (alt && ks == XK_Home) { go(home_dir(), 1, NULL); return; }
    if (ctrl) {
        switch (lat) {
        case XK_a: for (int i = 0; i < nents; i++) sel[i] = 1; return;
        case XK_c: if (in_archive) { set_msg("Copy is not available inside an archive"); return; } clip_set(0); return;
        case XK_x: if (in_archive) { set_msg("Cut is not available inside an archive"); return; } clip_set(1); return;
        case XK_v: paste(); return;
        case XK_z:
            if (last_op.type == 0) { set_msg("Nothing to undo"); return; }
            if (last_op.type == 1) {
                restore_last_deleted();
            } else if (last_op.type == 2) {
                /* undo copy: trash the copied files */
                int n = 0;
                for (int i = 0; i < last_op.ndst; i++) {
                    if (trash_one(last_op.dst[i]) == 0) n++;
                }
                set_msg("Undone: removed %d copied item(s)", n);
                reload();
                dirty = 1;
            } else if (last_op.type == 3) {
                /* undo move: move destinations back to sources */
                int n = 0;
                for (int i = 0; i < last_op.ndst && i < last_op.nsrc; i++) {
                    if (rename(last_op.dst[i], last_op.src[i]) == 0) n++;
                }
                set_msg("Undone: restored %d moved item(s)", n);
                reload();
                dirty = 1;
            }
            last_op_clear();
            return;
        case XK_h: show_hidden = !show_hidden; reload(); return;
        case XK_l: edit_active = 1; edit_set(&pathed, cwd); pathed.readonly = in_archive || text_mode; pathed.sel_start = 0; pathed.sel_end = (int)strlen(pathed.s); pathed.cur = pathed.sel_end; cursor_blink_visible = 1; cursor_blink_last = now_ms(); edit_drag_anchor = -1; return;
        case XK_m:
            if (shift) open_context_menu_key(); else open_places_menu();
            return;
        case XK_n: if (shift) new_file(); else new_folder(); return;
        case XK_q: case XK_w: quit_flag = 1; return;
        case XK_r: reload(); update_drives(); return;
        }
    }
    switch (ks) {
    case XK_Return: case XK_KP_Enter: open_selected(); return;
    case XK_BackSpace: go_up(); return;
    case XK_Up:
        if (cur < 0) move_cursor(nents - 1, shift);
        else if (cur == 0) move_cursor(nents - 1, shift);
        else move_cursor(cur - 1, shift);
        return;
    case XK_Down:
        if (cur < 0) move_cursor(0, shift);
        else if (cur >= nents - 1) move_cursor(0, shift);
        else move_cursor(cur + 1, shift);
        return;
    case XK_Page_Up: move_cursor((cur < 0 ? 0 : cur) - view_rows(), shift); return;
    case XK_Page_Down: move_cursor((cur < 0 ? 0 : cur) + view_rows(), shift); return;
    case XK_Home: move_cursor(0, shift); return;
    case XK_End: move_cursor(nents - 1, shift); return;
    case XK_Delete: case XK_KP_Delete:
        if (in_archive) arc_delete_selected();
        else delete_selected(shift);
        return;
    case XK_F2: rename_selected(); return;
    case XK_F5: reload(); update_drives(); return;
    case XK_F7: new_folder(); return;
    case XK_F10: open_places_menu(); return;
    case XK_Menu: open_context_menu_key(); return;
    }
    if (n > 0 && !ctrl && !alt && (unsigned char)b[0] >= 0x20 && b[0] != 0x7f) {
        long now = now_ms();
        if (now > t_type) typebuf[0] = 0;
        if (strlen(typebuf) + (size_t)n < sizeof typebuf) strcat(typebuf, b);
        t_type = now + 1000;
        size_t tl = strlen(typebuf);
        for (int pass = 0; pass < 2; pass++) {
            int start = (pass == 0 && cur >= 0 && tl == (size_t)n) ? cur + 1 : 0;
            for (int i = start; i < nents; i++) {
                /* case-insensitive prefix compare on code points */
                const unsigned char *p = (const unsigned char *)ents[i].name, *q = (const unsigned char *)typebuf;
                int ok = 1;
                while (*q) {
                    if (!*p) { ok = 0; break; }
                    int ca = (int)towlower((wint_t)u8next(&p)), cb = (int)towlower((wint_t)u8next(&q));
                    if (ca != cb) { ok = 0; break; }
                }
                if (ok) { move_cursor(i, 0); return; }
            }
        }
    }
}

static void list_press(XButtonEvent *be) {
    int i = scroll_row + (be->y - list_y()) / row_h();
    int valid = i >= 0 && i < nents && be->y >= list_y();
    unsigned st = be->state;
    if (be->button == Button3) {
        if (valid && !sel[i]) select_only(i);
        else if (!valid) select_only(-1);
        dirty = 1;
        Window d; int rx, ry;
        XTranslateCoordinates(dpy, mainwin, root, be->x, be->y, &rx, &ry, &d);
        draw_main();
        context_menu(rx + 2, ry + 2, valid);
        return;
    }
    if (be->button != Button1) return;
    if (!valid) { if (!(st & ControlMask)) select_only(-1); return; }
    long now = now_ms();
    if (st & ShiftMask) {
        move_cursor(i, 1);
    } else if (st & ControlMask) {
        sel[i] = !sel[i];
        cur = anchor = i;
    } else {
        if (i == click_idx && now - t_click < 400) {
            click_idx = -1;
            select_only(i);
            open_selected();
            return;
        }
        select_only(i);
    }
    click_idx = i;
    t_click = now;
    dirty = 1;
}

static void sb_set(int y) {
    int mx = nents - view_rows();
    if (mx <= 0) return;
    int h = list_h();
    scroll_row = clampi((y - list_y()) * mx / (h > 0 ? h : 1), 0, mx);
    dirty = 1;
}

static void text_byte_at_xy(int x, int y, size_t *out_pos) {
    int line_h = font_h + 4;
    int yy = y - TB_H;
    if (yy < 0) yy = 0;
    int li = yy / line_h;
    if (li < 0) li = 0;
    int idx = text_scroll_y + li;
    int total = text_line_count();
    if (idx >= total) idx = total - 1;
    if (idx < 0) idx = 0;
    size_t ls = text_line_start_by_index(idx);
    size_t le = text_line_end(ls);
    int cw = mono_w ? mono_w : 8;
    int col = (x - 6) / cw;
    if (col < 0) col = 0;
    size_t pos = ls;
    int c = 0;
    while (c < col && pos < le) {
        if (text_buf[pos] == '\t') {
            int adv = 4 - (c % 4);
            if (adv == 0) adv = 4;
            if (c + adv > col) break;
            c += adv;
        } else {
            c++;
        }
        pos = u8nexti(text_buf, (int)pos);
    }
    *out_pos = pos;
}

static void main_button(XButtonEvent *be) {
    /* A click anywhere outside the address-bar field removes focus and the
     * selection, so the old highlight does not stay visible. */
    int on_addr = be->y < TB_H && be->x >= 6 + NBTN * 32 + 6;
    if (!on_addr) edit_blur();
    if (text_mode) {
        int x = be->x, y = be->y, w = win_w;
        if (be->button == Button4) { text_scroll_y -= 3; if (text_scroll_y < 0) text_scroll_y = 0; dirty = 1; return; }
        if (be->button == Button5) { text_scroll_y += 3; dirty = 1; return; }
        if (be->button == Button3) {
            int apx = 6 + NBTN * 32 + 6;
            if (y < TB_H && x >= apx) {
                Window d; int rx, ry;
                XTranslateCoordinates(dpy, mainwin, root, x, y, &rx, &ry, &d);
                addr_context_menu(rx, ry);
                dirty = 1;
                return;
            }
            Window d; int rx, ry;
            XTranslateCoordinates(dpy, mainwin, root, x, y, &rx, &ry, &d);
            MItem m[12];
            int n = 0;
            m[n++] = (MItem){"Copy", "Ctrl+C", 1, text_has_sel};
            m[n++] = (MItem){"Cut", "Ctrl+X", 2, text_has_sel};
            m[n++] = (MItem){"Paste", "Ctrl+V", 3, 1};
            m[n++] = (MItem){"Select all", "Ctrl+A", 4, 1};
            m[n++] = (MItem){"", NULL, -1, 0};
            m[n++] = (MItem){"Save", "Ctrl+S", 5, 1};
            m[n++] = (MItem){"Save as...", "Ctrl+Shift+S", 6, 1};
            m[n++] = (MItem){"", NULL, -1, 0};
            m[n++] = (MItem){"Close", "Esc", 7, 1};
            int id = menu_run(rx, ry, m, n);
            switch (id) {
            case 1: text_copy(); break;
            case 2: text_cut(); break;
            case 3: text_paste(); break;
            case 4: text_select_all(); break;
            case 5: text_save(); break;
            case 6: text_save_as_prompt(); break;
            case 7: text_close(); break;
            }
            dirty = 1;
            return;
        }
        if (be->button != Button1) return;
        if (y < TB_H) {
            /* toolbar buttons active in text mode */
            if (x >= 6 && x < 6 + 28 && y >= 4 && y < TB_H - 5) {
                Window d; int rx, ry;
                XTranslateCoordinates(dpy, mainwin, root, 6, 4, &rx, &ry, &d);
                MItem m[6];
                int n = 0;
                m[n++] = (MItem){"Save", "Ctrl+S", 1, 1};
                m[n++] = (MItem){"Save as...", "Ctrl+Shift+S", 2, 1};
                int id = menu_run(rx, ry + (TB_H - 9), m, n);
                if (id == 1) text_save();
                else if (id == 2) text_save_as_prompt();
                dirty = 1;
                return;
            }
            if (x >= 6 + 32 && x < 6 + 32 + 28 && y >= 4 && y < TB_H - 5) {
                if (undo_n > 0) { text_undo(); dirty = 1; } return;
            }
            if (x >= 6 + 64 && x < 6 + 64 + 28 && y >= 4 && y < TB_H - 5) {
                if (redo_n > 0) { text_redo(); dirty = 1; } return;
            }
            if (x >= 6 + 96 && x < 6 + 96 + 28 && y >= 4 && y < TB_H - 5) {
                text_close(); dirty = 1; return;
            }
            int px = 6 + NBTN * 32 + 6;
            if (x >= px) {
                if (!edit_active) { edit_active = 1; edit_set(&pathed, text_path); pathed.readonly = 1; pathed.sel_start = 0; pathed.sel_end = (int)strlen(pathed.s); pathed.cur = pathed.sel_end; cursor_blink_visible = 1; cursor_blink_last = now_ms(); }
                else edit_click(&pathed, x - px);
                dirty = 1;
            }
            return;
        }
        /* status bar: search + icons */
        if (y >= win_h - ST_H) {
            int sy = win_h - ST_H, sh = ST_H;
            /* search field */
            int sx = 6 + 40;
            if (x >= sx && x < sx + 120 && y >= sy && y < sy + sh) {
                if (!search_origin_saved) {
                    search_origin_cur = text_cur;
                    search_origin_has_sel = text_has_sel;
                    search_origin_sel0 = text_sel0;
                    search_origin_sel1 = text_sel1;
                    search_origin_saved = 1;
                }
                search_active = 1;
                if (!search_ed.s[0]) edit_set(&search_ed, "");
                search_ed.sel_start = search_ed.sel_end = -1;
                search_ed.cur = (int)strlen(search_ed.s);
                cursor_blink_visible = 1;
                cursor_blink_last = now_ms();
                dirty = 1; return;
            }
            /* prev/next */
            int px = sx + 120 + 4;
            if (x >= px && x < px + 20 && y >= sy && y < sy + sh) { text_search_prev(); return; }
            if (x >= px + 24 && x < px + 44 && y >= sy && y < sy + sh) { text_search_next(); return; }
            /* burger button */
            int bw = 28, bh = ST_H - 4, byy = win_h - ST_H + 2;
            int bx = w - bw - 6;
            if (x >= bx && x < bx + bw && y >= byy && y < byy + bh) {
                Window d; int rx, ry;
                XTranslateCoordinates(dpy, mainwin, root, bx, byy, &rx, &ry, &d);
                MItem m[6];
                int n = 0;
                m[n++] = (MItem){"Save", "Ctrl+S", 1, 1};
                m[n++] = (MItem){"Save as...", "Ctrl+Shift+S", 2, 1};
                m[n++] = (MItem){"", NULL, -1, 0};
                m[n++] = (MItem){"Close", "Esc", 3, 1};
                int id = menu_run(rx, ry + bh, m, n);
                if (id == 1) text_save();
                else if (id == 2) text_save_as_prompt();
                else if (id == 3) text_close();
                dirty = 1;
                return;
            }
            search_active = 0;
            search_pending = 0;
            dirty = 1;
            return;
        }
        size_t pos; text_byte_at_xy(x, y, &pos);
        if (be->state & ShiftMask) {
            if (!text_has_sel) { text_sel0 = text_sel1 = text_cur; text_has_sel = 1; }
            text_cur = pos;
            text_sel1 = text_cur;
        } else {
            text_cur = pos;
            text_sel0 = text_sel1 = pos;
            text_has_sel = 0;
        }
        dirty = 1;
        return;
    }
    int x = be->x, y = be->y;
    if (be->button == Button4 || be->button == Button5) {
        scroll_row += be->button == Button4 ? -3 : 3;
        clamp_scroll();
        dirty = 1;
        return;
    }
    if (y < TB_H) {
        int px = 6 + NBTN * 32 + 6;
        if (be->button == Button3 && x >= px) {
            Window d; int rx, ry;
            XTranslateCoordinates(dpy, mainwin, root, x, y, &rx, &ry, &d);
            addr_context_menu(rx, ry);
            dirty = 1;
            return;
        }
        if (be->button != Button1) return;
        for (int b = 0; b < NBTN; b++)
            if (x >= 6 + b * 32 && x < 34 + b * 32 && btn_enabled(b)) {
                if (b == 0) open_places_menu();
                else if (b == 1) go_hist(-1);
                else if (b == 2) go_hist(1);
                else go_up();
                return;
            }
        if (x >= px) {
            if (!edit_active) { edit_active = 1; edit_set(&pathed, cwd); pathed.readonly = in_archive || text_mode; pathed.sel_start = 0; pathed.sel_end = (int)strlen(pathed.s); pathed.cur = pathed.sel_end; cursor_blink_visible = 1; cursor_blink_last = now_ms(); }
            else edit_click(&pathed, x - px);
            dirty = 1;
        }
        return;
    }
    edit_blur();
    if (y < list_y()) {
        if (be->button == Button1) {
            int c = sort_hit(x);
            if (c == sort_col) sort_desc = !sort_desc; else { sort_col = c; sort_desc = 0; }
            reload();
        }
        return;
    }
    if (x >= win_w - SCROLL_W && be->button == Button1) {
        drag_sb = 1;
        sb_set(y);
        return;
    }
    list_press(be);
}

static void handle_event(XEvent *ev) {
    Window w = ev->xany.window;
    if (pm.win && w == pm.win) { menu_event(ev); return; }
    if (dlg.win && w == dlg.win) { dialog_event(ev); return; }
    if (w != mainwin) return;
    int modal = pm.win || dlg.win;
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0) dirty = 1;
        break;
    case ConfigureNotify:
        if (ev->xconfigure.width != win_w || ev->xconfigure.height != win_h) {
            win_w = ev->xconfigure.width;
            win_h = ev->xconfigure.height;
            if (buf) XFreePixmap(dpy, buf);
            buf = XCreatePixmap(dpy, mainwin, (unsigned)win_w, (unsigned)win_h, (unsigned)depth);
            clamp_scroll();
            if (text_mode) rebuild_vrows();
            dirty = 1;
        }
        break;
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == A_DELETE) {
            if (text_mode) { if (text_close()) quit_flag = 1; }
            else quit_flag = 1;
        }
        break;
    case SelectionClear: {
        Atom sel = ev->xselectionclear.selection;
        if (sel == XA_PRIMARY) {
            text_primary_owner = 0;
        } else if (sel == XInternAtom(dpy, "CLIPBOARD", False)) {
            text_clip_owner = 0;
            edit_clip_owner = 0;
        }
        break;
    }
    case SelectionRequest: {
        XSelectionRequestEvent *sr = &ev->xselectionrequest;
        XEvent resp;
        memset(&resp, 0, sizeof resp);
        resp.xselection.type = SelectionNotify;
        resp.xselection.display = sr->display;
        resp.xselection.requestor = sr->requestor;
        resp.xselection.selection = sr->selection;
        resp.xselection.target = sr->target;
        resp.xselection.time = sr->time;
        resp.xselection.property = None;
        char *sel_data = NULL;
        size_t sel_len = 0;
        Atom xa_clip = XInternAtom(dpy, "CLIPBOARD", False);
        if (sr->selection == XA_PRIMARY) {
            if (text_primary_owner) { sel_data = text_clip; sel_len = text_clip_len; }
        } else if (sr->selection == xa_clip) {
            if (text_clip_owner) { sel_data = text_clip; sel_len = text_clip_len; }
            else if (edit_clip_owner) { sel_data = edit_clip; sel_len = edit_clip_len; }
        }
        if (sel_data && sel_len) {
            if (sr->target == XA_STRING || sr->target == XInternAtom(dpy, "UTF8_STRING", False)) {
                XChangeProperty(dpy, sr->requestor, sr->property, sr->target, 8, PropModeReplace,
                                (unsigned char *)sel_data, (int)sel_len);
                resp.xselection.property = sr->property;
            }
        }
        XSendEvent(dpy, sr->requestor, False, 0, &resp);
        break;
    }
    case SelectionNotify: {
        if (text_mode && ev->xselection.property != None) {
            Atom type; int fmt; unsigned long n, after; unsigned char *data = NULL;
            if (XGetWindowProperty(dpy, mainwin, ev->xselection.property, 0, 65536, True,
                                   AnyPropertyType, &type, &fmt, &n, &after, &data) == Success && data) {
                /* insert */
                text_insert((const char *)data, n);
                XFree(data);
            }
        }
        break;
    }
    case KeyPress:
        if (!modal) {
            if (text_mode && !edit_active) text_key(&ev->xkey);
            else main_key(&ev->xkey);
        }
        break;
    case ButtonPress:
        if (!modal) main_button(&ev->xbutton);
        break;
    case ButtonRelease:
        drag_sb = 0;
        edit_drag_anchor = -1;
        break;
    case MotionNotify: {
        if (modal) break;
        if (edit_active && (!text_mode || ev->xmotion.y < TB_H) && (ev->xmotion.state & Button1Mask)) {
            int px = 6 + NBTN * 32 + 6;
            int x = ev->xmotion.x;
            if (x >= px) {
                /* drag selection in edit field */
                Edit *e = &pathed;
                int relx = x - px;
                int cx = relx + e->off - 6, best = 0, bd = 1 << 30;
                for (int i = 0;; i = u8nexti(e->s, i)) {
                    int d = abs(text_wn(e->s, i) - cx);
                    if (d < bd) { bd = d; best = i; }
                    if (!e->s[i]) break;
                }
                if (edit_drag_anchor < 0) edit_drag_anchor = e->cur;
                e->cur = best;
                e->sel_start = edit_drag_anchor < best ? edit_drag_anchor : best;
                e->sel_end = edit_drag_anchor < best ? best : edit_drag_anchor;
                if (e->sel_start == e->sel_end) { e->sel_start = e->sel_end = -1; }
                dirty = 1;
            }
            break;
        }
        if (text_mode) {
            if (ev->xmotion.state & Button1Mask) {
                size_t pos; text_byte_at_xy(ev->xmotion.x, ev->xmotion.y, &pos);
                if (!text_has_sel) { text_sel0 = text_sel1 = text_cur; text_has_sel = 1; }
                text_cur = pos;
                text_sel1 = text_cur;
                dirty = 1;
            }
            int x = ev->xmotion.x, y = ev->xmotion.y;
            int newhb = -1;
            if (y >= 4 && y < TB_H - 5) {
                if (x >= 6 && x < 6 + 28) newhb = 0;
                else if (x >= 6 + 32 && x < 6 + 32 + 28 && undo_n > 0) newhb = 1;
                else if (x >= 6 + 64 && x < 6 + 64 + 28 && redo_n > 0) newhb = 2;
                else if (x >= 6 + 96 && x < 6 + 96 + 28) newhb = 3;
            }
            if (newhb != hover_btn) {
                hover_btn = newhb;
                dirty = 1;
            }
            /* hover tracking for status bar items */
            int newh = -1;
            if (y >= win_h - ST_H) {
                int sy = win_h - ST_H, sh = ST_H;
                int sx = 6 + 40;
                if (x >= sx && x < sx + 120 && y >= sy && y < sy + sh) newh = 0;
                if (search_nhits > 0) {
                    /* no hover highlight for nav buttons; highlight only on click/keyboard */
                }
                /* burger on toolbar, not status bar; no hover here */
            }
            if (newh != hover_sb) { hover_sb = newh; dirty = 1; }
            break;
        }
        int x = ev->xmotion.x, y = ev->xmotion.y;
        if (drag_sb) { sb_set(y); break; }
        int hb = -1;
        if (y < TB_H)
            for (int b = 0; b < NBTN; b++) if (x >= 6 + b * 32 && x < 34 + b * 32) hb = b;
        if (hb != hover_btn) { hover_btn = hb; dirty = 1; }
        break;
    }
    case LeaveNotify:
        if (hover_btn != -1) { hover_btn = -1; dirty = 1; }
        break;
    }
}

static void drain_inotify(void) {
    char b[4096];
    ssize_t k;
    int any = 0;
    while ((k = read(ifd, b, sizeof b)) > 0) any = 1;
    if (any && !t_reload) t_reload = now_ms() + 200;
}

static void main_iter(int max_wait) {
    long now = now_ms();
    long next = now + max_wait;
    if (t_reload && t_reload < next) next = t_reload;
    if ((jpid > 0 || du_pid > 0 || any_open() || jq_n) && now + 300 < next) next = now + 300;
    if (msg[0] && t_msg > now && t_msg < next) next = t_msg;
    if (t_type > now && t_type < next) next = t_type;
    if (search_pending && search_due < next) next = search_due;
    if (text_mode && hover_sb_clear_at > now && hover_sb_clear_at < next) next = hover_sb_clear_at;
    if ((text_mode || edit_active) && cursor_blink_last + 500 > now && cursor_blink_last + 500 < next) next = cursor_blink_last + 500;
    int timeout = (int)(next - now);
    if (timeout < 0) timeout = 0;
    if (dirty && !pm.win && !dlg.win) draw_main();
    XFlush(dpy);
    if (!XPending(dpy)) {
        struct pollfd pf[2] = {{ConnectionNumber(dpy), POLLIN, 0}, {ifd, POLLIN, 0}};
        poll(pf, 2, timeout);
        if (pf[1].revents & POLLIN) drain_inotify();
    }
    /* Периодическая проверка монтирований (раз в 2 сек), без busy-loop на /proc. */
    static long last_mounts = 0;
    long nowm = now_ms();
    if (nowm - last_mounts > 2000) { last_mounts = nowm; update_drives(); }

    if (text_mode || edit_active) {
        long nowc = now_ms();
        if (nowc - cursor_blink_last > 500) {
            cursor_blink_last = nowc;
            cursor_blink_visible = !cursor_blink_visible;
            dirty = 1;
        }
        if (hover_sb_clear_at && nowc >= hover_sb_clear_at) {
            hover_sb_clear_at = 0;
            hover_sb = -1;
            dirty = 1;
        }
    }
    while (XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (XFilterEvent(&ev, None)) continue;
        handle_event(&ev);
    }
    now = now_ms();
    if (search_pending && now >= search_due) { search_pending = 0; text_do_find(); }
    if (t_reload && now >= t_reload) {
        t_reload = 0;
        reload();
    }
    du_tick();
    if (jpid > 0 || jq_n) poll_jobs();
    if (any_open()) poll_opens();
    if (msg[0] && now >= t_msg) { msg[0] = 0; dirty = 1; }
    if (typebuf[0] && now >= t_type) { typebuf[0] = 0; dirty = 1; }
    /* Перерисовка при активной задаче — только по завершении (poll_jobs ставит dirty). */
    if (job_err[0] && !pm.win && !dlg.win) {
        char e[800];
        snprintf(e, sizeof e, "%s", job_err);
        job_err[0] = 0;
        show_message(e);
    }
    if (dirty && !pm.win && !dlg.win) draw_main();
}

static void on_term(int sig) { (void)sig; quit_flag = 1; }
static int on_xerror(Display *d, XErrorEvent *ev) {
    (void)d; (void)ev;
    /* Игнорируем ошибки для разрушенных окон (WM и т.п.), чтобы FM не падал. */
    return 0;
}

/* The window size is remembered in ~/.config/xfiles/size ("width height"). */
static void size_path(char *out, size_t osz) {
    const char *xc = getenv("XDG_CONFIG_HOME");
    if (xc && *xc) snprintf(out, osz, "%s/xfiles/size", xc);
    else snprintf(out, osz, "%s/.config/xfiles/size", home_dir());
}
static void load_size(void) {
    char p[PATH_MAX];
    size_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    int w, h;
    if (fscanf(f, "%d %d", &w, &h) == 2 && w >= 300 && h >= 200 && w <= scr_w && h <= scr_h) {
        win_w = w;
        win_h = h;
    }
    fclose(f);
}
static void save_size(void) {
    char p[PATH_MAX], d[PATH_MAX];
    size_path(p, sizeof p);
    snprintf(d, sizeof d, "%s", p);
    char *sl = strrchr(d, '/');
    if (!sl) return;
    *sl = 0;
    char *sl2 = strrchr(d, '/');
    if (sl2) { *sl2 = 0; mkdir(d, 0755); *sl2 = '/'; }
    mkdir(d, 0755);
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "%d %d\n", win_w, win_h);
    fclose(f);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--version")) {
            printf("xfiles (Xlib), built %s %s\n", __DATE__, __TIME__);
            return 0;
        }
    setlocale(LC_ALL, "");
    if (!XSupportsLocale()) {
        setlocale(LC_ALL, "C.UTF-8");
        if (!XSupportsLocale()) setlocale(LC_ALL, "C");
    }
    XSetLocaleModifiers("");
    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "xfiles: cannot open the X display\n"); return 1; }
    scr = DefaultScreen(dpy);
    root = RootWindow(dpy, scr);
    vis = DefaultVisual(dpy, scr);
    depth = DefaultDepth(dpy, scr);
    scr_w = DisplayWidth(dpy, scr);
    scr_h = DisplayHeight(dpy, scr);
    if (vis->class != TrueColor && vis->class != DirectColor) {
        fprintf(stderr, "xfiles: a TrueColor display is required\n");
        return 1;
    }
    gc = XCreateGC(dpy, root, 0, NULL);
    font = load_font();
    if (!font) { fprintf(stderr, "xfiles: no usable X font (package xfonts-base)\n"); return 1; }
    XSetFont(dpy, gc, font->fid);
    font_h = font->ascent + font->descent;
    font_asc = font->ascent;
    if (!font->per_char && font->min_bounds.width > 0 &&
        font->min_bounds.width == font->max_bounds.width)
        mono_w = font->min_bounds.width;
    if (!mono_w) mono_w = font->max_bounds.width > 0 ? font->max_bounds.width : 8;
    if (!mono_w) mono_w = font->max_bounds.width > 0 ? font->max_bounds.width : 8;
    w_size_ref = text_w("1023.9 MiB");
    w_date_ref = text_w("0000-00-00 00:00");
    A_PROTOCOLS = XInternAtom(dpy, "WM_PROTOCOLS", False);
    A_DELETE = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    A_NAME = XInternAtom(dpy, "_NET_WM_NAME", False);
    A_UTF8 = XInternAtom(dpy, "UTF8_STRING", False);
    A_TYPE = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    A_TYPE_DIALOG = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
    xim = XOpenIM(dpy, NULL, NULL, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    XSetErrorHandler(on_xerror);

    snprintf(trash_files, sizeof trash_files, "%s/.local/share/Trash/files", home_dir());
    snprintf(trash_info, sizeof trash_info, "%s/.local/share/Trash/info", home_dir());
    trash_ensure();

    ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    mounts_fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (mounts_fd >= 0) {
        char junk[256];
        while (read(mounts_fd, junk, sizeof junk) > 0) {}
    }

    XSetWindowAttributes at;
    at.background_pixel = pix(C_BG);
    at.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
                    PointerMotionMask | LeaveWindowMask | StructureNotifyMask;
    load_size();
    mainwin = XCreateWindow(dpy, root, (scr_w - win_w) / 2, (scr_h - win_h) / 2, (unsigned)win_w,
                            (unsigned)win_h, 0, depth, InputOutput, vis, CWBackPixel | CWEventMask, &at);
    XClassHint ch = {(char *)"xfiles", (char *)"Xfiles"};
    XSetClassHint(dpy, mainwin, &ch);
    XWMHints wmh;
    memset(&wmh, 0, sizeof wmh);
    wmh.flags = InputHint;
    wmh.input = True;
    XSetWMHints(dpy, mainwin, &wmh);
    XSizeHints sh;
    memset(&sh, 0, sizeof sh);
    sh.flags = PMinSize;
    sh.min_width = 420;
    sh.min_height = 260;
    XSetWMNormalHints(dpy, mainwin, &sh);
    Atom prot = A_DELETE;
    XChangeProperty(dpy, mainwin, A_PROTOCOLS, XA_ATOM, 32, PropModeReplace, (unsigned char *)&prot, 1);
    if (xim)
        main_ic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow,
                            mainwin, XNFocusWindow, mainwin, (char *)NULL);
    buf = XCreatePixmap(dpy, mainwin, (unsigned)win_w, (unsigned)win_h, (unsigned)depth);

    char start[PATH_MAX];
    snprintf(start, sizeof start, "%s", home_dir());
    const char *sel_name = NULL;
    char selbuf[256];
    if (argc > 1 && argv[1][0] != '-') {
        struct stat st;
        if (stat(argv[1], &st) == 0) {
            if (S_ISDIR(st.st_mode)) snprintf(start, sizeof start, "%s", argv[1]);
            else {
                char rp[PATH_MAX];
                if (realpath(argv[1], rp)) {
                    char *sl = strrchr(rp, '/');
                    snprintf(selbuf, sizeof selbuf, "%s", sl + 1);
                    sel_name = selbuf;
                    if (sl == rp) rp[1] = 0; else *sl = 0;
                    snprintf(start, sizeof start, "%s", rp);
                }
            }
        }
    }
    update_drives();
    if (!go(start, 1, sel_name) && !go(home_dir(), 1, NULL)) go("/", 1, NULL);
    if (sel_name) open_selected();
    XMapWindow(dpy, mainwin);
    XFlush(dpy);

    while (!quit_flag) main_iter(1000);
    if (jpid > 0) kill(jpid, SIGTERM);
    save_size();
    free(hist);
    text_free();
    arc_leave_all();
    return 0;
}
