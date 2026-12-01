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
static int to_chars16(const char *s, XChar2b *out, int max) {
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p && n < max) {
        int c = u8next(&p);
        if (c > 0xFFFF) c = '?';
        out[n].byte1 = (c >> 8) & 255;
        out[n].byte2 = c & 255;
        n++;
    }
    return n;
}
static int text_w(const char *s) {
    XChar2b b[600];
    int n = to_chars16(s, b, 600);
    return n ? XTextWidth16(font, b, n) : 0;
}
static int text_wn(const char *s, int bytes) {
    char t[700];
    if (bytes > 690) bytes = 690;
    memcpy(t, s, (size_t)bytes);
    t[bytes] = 0;
    return text_w(t);
}
static void draw_text(Drawable d, int x, int cy, const char *s, unsigned rgb) {
    XChar2b b[600];
    int n = to_chars16(s, b, 600);
    if (!n) return;
    XSetForeground(dpy, gc, pix(rgb));
    XDrawString16(dpy, d, gc, x, cy - font_h / 2 + font_asc, b, n);
}
static void fit_text(const char *s, int maxw, char *out, size_t osz) {
    snprintf(out, osz, "%s", s);
    if (text_w(out) <= maxw) return;
    int len = (int)strlen(out);
    while (len > 0) {
        len = u8prev(out, len);
        out[len] = 0;
        char t[800];
        snprintf(t, sizeof t, "%s...", out);
        if (text_w(t) <= maxw) { snprintf(out, osz, "%s", t); return; }
    }
    out[0] = 0;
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
    im->data = malloc((size_t)im->bytes_per_line * N);
    if (!im->data) { XFree(im); return; }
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
    XDestroyImage(im);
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
    int cur, sel, off;
} Edit;
#define EDIT_MAX 500

static void edit_set(Edit *e, const char *t) {
    snprintf(e->s, sizeof e->s, "%.*s", EDIT_MAX, t);
    e->cur = (int)strlen(e->s);
    e->sel = 1;
    e->off = 0;
}
static void edit_insert(Edit *e, const char *t, int n) {
    if (e->sel) { e->s[0] = 0; e->cur = 0; e->sel = 0; }
    int len = (int)strlen(e->s);
    if (len + n > EDIT_MAX) return;
    memmove(e->s + e->cur + n, e->s + e->cur, (size_t)(len - e->cur + 1));
    memcpy(e->s + e->cur, t, (size_t)n);
    e->cur += n;
}
/* Returns 1 if the key was used. lat = Latin keysym (layout independent). */
static int edit_key(Edit *e, KeySym ks, KeySym lat, const char *txt, int n, unsigned st) {
    int len = (int)strlen(e->s);
    if ((st & ControlMask) && lat == XK_a) { e->sel = 1; e->cur = len; return 1; }
    if (ks == XK_BackSpace) {
        if (e->sel) { e->s[0] = 0; e->cur = 0; e->sel = 0; }
        else if (e->cur > 0) {
            int p = u8prev(e->s, e->cur);
            memmove(e->s + p, e->s + e->cur, (size_t)(len - e->cur + 1));
            e->cur = p;
        }
        return 1;
    }
    if (ks == XK_Delete || ks == XK_KP_Delete) {
        if (e->sel) { e->s[0] = 0; e->cur = 0; e->sel = 0; }
        else if (e->cur < len) {
            int q = u8nexti(e->s, e->cur);
            memmove(e->s + e->cur, e->s + q, (size_t)(len - q + 1));
        }
        return 1;
    }
    if (ks == XK_Left) { e->sel = 0; e->cur = u8prev(e->s, e->cur); return 1; }
    if (ks == XK_Right) { e->sel = 0; e->cur = u8nexti(e->s, e->cur); return 1; }
    if (ks == XK_Home) { e->sel = 0; e->cur = 0; return 1; }
    if (ks == XK_End) { e->sel = 0; e->cur = len; return 1; }
    if (n > 0 && !(st & (ControlMask | Mod1Mask)) && (unsigned char)txt[0] >= 0x20 &&
        txt[0] != 0x7f) {
        edit_insert(e, txt, n);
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
    e->sel = 0;
}
static void edit_draw(Drawable d, int x, int y, int w, int h, Edit *e, int focused) {
    fill(d, x, y, w, h, 0x1a1a1a);
    frame(d, x, y, w, h, focused ? C_ACC : 0x444444);
    int tw = text_w(e->s), cx = text_wn(e->s, e->cur), avail = w - 14;
    if (cx - e->off > avail) e->off = cx - avail;
    if (cx - e->off < 0) e->off = cx;
    if (e->off > 0 && tw - e->off < avail) e->off = tw > avail ? tw - avail : 0;
    XRectangle r = {(short)(x + 3), (short)(y + 1), (unsigned short)(w - 6), (unsigned short)(h - 2)};
    XSetClipRectangles(dpy, gc, 0, 0, &r, 1, Unsorted);
    if (e->sel && e->s[0]) fill(d, x + 6 - e->off, y + 4, tw, h - 8, C_SEL);
    draw_text(d, x + 6 - e->off, y + h / 2, e->s, C_TEXT);
    if (focused && !e->sel) fill(d, x + 6 - e->off + cx, y + 4, 1, h - 8, C_TEXT);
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
static char trash_files[PATH_MAX], trash_info[PATH_MAX];
static int cur = -1, anchor = -1, scroll_row;
static int sort_col, sort_desc; /* 0 name, 1 size, 2 date */
static int show_hidden;
static int dirty = 1;
static char hist[32][PATH_MAX];
static int hist_n, hist_pos = -1;
static int hover_btn = -1;
static int drag_sb;

static Edit pathed;
static int edit_active;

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
static char du_cwd[PATH_MAX], du_buf[8192];
static void duc_clear(void) {
    for (int i = 0; i < duc_n; i++) free(duc[i].name);
    duc_n = 0;
}
static void duc_set(const char *name, off_t size) {
    for (int i = 0; i < duc_n; i++)
        if (!strcmp(duc[i].name, name)) { duc[i].size = size; return; }
    if (duc_n == duc_cap) {
        duc_cap = duc_cap ? duc_cap * 2 : 64;
        duc = realloc(duc, sizeof(DuSize) * (size_t)duc_cap);
        if (!duc) exit(1);
    }
    duc[duc_n].name = strdup(name);
    duc[duc_n++].size = size;
}
static void free_ents(void) {
    for (int i = 0; i < nents; i++) free(ents[i].name);
    nents = 0;
}
static int load_dir(void) {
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
        if (nents == capents) {
            capents = capents ? capents * 2 : 256;
            ents = realloc(ents, sizeof(Entry) * (size_t)capents);
            sel = realloc(sel, (size_t)capents);
            if (!ents || !sel) exit(1);
        }
        Entry *e = &ents[nents++];
        e->name = strdup(n);
        e->size = S_ISDIR(st.st_mode) ? -1 : st.st_size;
        e->mtime = ls.st_mtime;
        e->is_dir = S_ISDIR(st.st_mode);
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
    const char *b = strrchr(cwd, '/');
    b = (b && b[1]) ? b + 1 : cwd;
    char t[PATH_MAX + 20];
    snprintf(t, sizeof t, "%s - xfiles", b);
    XChangeProperty(dpy, mainwin, A_NAME, A_UTF8, 8, PropModeReplace, (unsigned char *)t, (int)strlen(t));
    XStoreName(dpy, mainwin, t);
}

/* inotify and mounts */
static int ifd = -1, iwatch = -1, mounts_fd = -1;

static void watch_cwd(void) {
    if (ifd < 0) return;
    if (iwatch >= 0) inotify_rm_watch(ifd, iwatch);
    iwatch = inotify_add_watch(ifd, cwd,
                               IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_MODIFY |
                                   IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_CLOSE_WRITE);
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
        for (int i = 0; i < nents; i++)
            if (sel[i]) names[nn++] = strdup(ents[i].name);
    }
    int sc = scroll_row;
    if (!load_dir()) {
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
    if (stat(rp, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_msg("Not a folder: %s", rp);
        return 0;
    }
    if (access(rp, R_OK | X_OK) != 0) {
        set_msg("Cannot open %s: %s", rp, strerror(errno));
        return 0;
    }
    char old[PATH_MAX];
    snprintf(old, sizeof old, "%s", cwd);
    snprintf(cwd, sizeof cwd, "%s", rp);
    if (!load_dir()) {
        snprintf(cwd, sizeof cwd, "%s", old);
        set_msg("Cannot open %s: %s", rp, strerror(errno));
        return 0;
    }
    if (push && !(hist_pos >= 0 && !strcmp(hist[hist_pos], rp))) {
        hist_n = hist_pos + 1;
        if (hist_n == 32) {
            memmove(hist[0], hist[1], sizeof hist[0] * 31);
            hist_n = 31;
        }
        snprintf(hist[hist_n], PATH_MAX, "%s", rp);
        hist_pos = hist_n;
        hist_n++;
    }
    edit_active = 0;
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
    if (!strcmp(cwd, "/")) return;
    char p[PATH_MAX], name[256];
    snprintf(p, sizeof p, "%s", cwd);
    char *s = strrchr(p, '/');
    snprintf(name, sizeof name, "%s", s + 1);
    if (s == p) p[1] = 0; else *s = 0;
    go(p, 1, name);
}
static void go_hist(int dir) {
    int np = hist_pos + dir;
    if (np < 0 || np >= hist_n) return;
    hist_pos = np;
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", hist[np]);
    if (!go(p, 0, NULL)) { /* directory gone: drop to where we were */ }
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
static int scan_drives(Drive *out, int max) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[1024];
    int n = 0;
    while (n < max && fgets(line, sizeof line, f)) {
        char dev[256], mp[256], fs[64];
        if (sscanf(line, "%255s %255s %63s", dev, mp, fs) != 3) continue;
        unescape_mount(mp);
        if (strncmp(dev, "/dev/", 5) || strncmp(mp, "/media/", 7) || !mp[7] || strchr(mp + 7, '/'))
            continue;
        Drive *d = &out[n++];
        snprintf(d->mp, sizeof d->mp, "%s", mp);
        snprintf(d->name, sizeof d->name, "%s", mp + 7);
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
        if (under(cwd, "/media") && strcmp(cwd, "/media") && access(cwd, F_OK) != 0) reload();
    }
}

/* ------------------------------------------------------------ job queue */

typedef struct {
    char *argv[8];
    char desc[200];
    int kind; /* 0 plain, 1 eject, 2 move (clears clipboard) */
} Job;
static Job jq[256];
static int jq_head, jq_n;
static Job jcur;
static pid_t jpid;
static int jfd = -1, jcancel;
static long jstart;
static char jout[600];
static int jout_n;
static char job_err[800];

static void free_job(Job *j) {
    for (int i = 0; j->argv[i] && i < 8; i++) { free(j->argv[i]); j->argv[i] = NULL; }
}
static void job_add(int kind, const char *desc, ...) {
    if (jq_n >= 256) { set_msg("Too many queued operations"); return; }
    Job *j = &jq[(jq_head + jq_n) % 256];
    memset(j, 0, sizeof *j);
    snprintf(j->desc, sizeof j->desc, "%s", desc);
    j->kind = kind;
    va_list ap;
    va_start(ap, desc);
    int n = 0;
    const char *a;
    while ((a = va_arg(ap, const char *)) && n < 7) j->argv[n++] = strdup(a);
    va_end(ap);
    jq_n++;
    dirty = 1;
}
static const char *find_tool(const char *name) {
    static char path[512];
    const char *env = getenv("PATH");
    char list[2048];
    snprintf(list, sizeof list, "%s:/usr/local/sbin:/usr/sbin:/sbin", env ? env : "/usr/bin:/bin");
    char *save = NULL;
    for (char *dir = strtok_r(list, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        snprintf(path, sizeof path, "%s/%s", dir, name);
        if (access(path, X_OK) == 0) return path;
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
            int any = 0;
            for (int i = 0; i < nents; i++)
                if (ents[i].is_dir && ents[i].size < 0) ents[i].size = 0;
            (void)any;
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
        jq_head = (jq_head + 1) % 256;
        jq_n--;
        const char *exe = find_tool(jcur.argv[0]);
        if (!exe) {
            snprintf(job_err, sizeof job_err, "%s: %s not found", jcur.desc, jcur.argv[0]);
            free_job(&jcur);
            continue;
        }
        char path[512];
        snprintf(path, sizeof path, "%s", exe);
        int p[2];
        if (pipe2(p, O_CLOEXEC) < 0) { free_job(&jcur); continue; }
        pid_t pid = fork();
        if (pid < 0) { close(p[0]); close(p[1]); free_job(&jcur); continue; }
        if (pid == 0) {
            int nul = open("/dev/null", O_RDONLY);
            if (nul >= 0) dup2(nul, 0);
            dup2(p[1], 1);
            dup2(p[1], 2);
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
        dirty = 1;
    }
}
static void job_drain(void) {
    char tmp[512];
    ssize_t k;
    while (jfd >= 0 && (k = read(jfd, tmp, sizeof tmp)) > 0)
        if (jout_n + 1 < (int)sizeof jout) {
            int c = (int)k < (int)sizeof jout - 1 - jout_n ? (int)k : (int)sizeof jout - 1 - jout_n;
            memcpy(jout + jout_n, tmp, (size_t)c);
            jout_n += c;
        }
    jout[jout_n] = 0;
}
static void poll_jobs(void) {
    if (jpid > 0) {
        job_drain();
        int st = 0;
        pid_t r = waitpid(jpid, &st, WNOHANG);
        if (r == jpid) {
            job_drain();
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
            free_job(&jcur);
            reload();
            update_drives();
            dirty = 1;
        }
    }
    if (jpid <= 0) start_next_job();
}
static void cancel_jobs(void) {
    while (jq_n > 0) {
        free_job(&jq[jq_head]);
        jq_head = (jq_head + 1) % 256;
        jq_n--;
    }
    if (jpid > 0) {
        jcancel = 1;
        kill(jpid, SIGTERM);
    }
    set_msg("Cancelled");
}

/* ---------------------------------------------------- opening files */

typedef struct { pid_t pid; long start; char name[64]; } OpenChild;
static OpenChild opens[8];

static void shquote(const char *s, char *out, size_t osz) {
    size_t n = 0;
    out[n++] = '\'';
    for (; *s && n + 6 < osz; s++) {
        if (*s == '\'') { memcpy(out + n, "'\\''", 4); n += 4; }
        else out[n++] = *s;
    }
    out[n++] = '\'';
    out[n] = 0;
}
static const char *child_dir; /* working folder of the next child (default: cwd) */
static void start_child(const char *name, char *const argv[]) {
    int slot = -1;
    for (int i = 0; i < 8; i++)
        if (!opens[i].pid) { slot = i; break; }
    if (slot < 0) { set_msg("Too many programs starting"); return; }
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
}
static void poll_opens(void) {
    for (int i = 0; i < 8; i++) {
        if (!opens[i].pid) continue;
        int st;
        if (waitpid(opens[i].pid, &st, WNOHANG) == opens[i].pid) {
            if ((!WIFEXITED(st) || WEXITSTATUS(st) != 0) && now_ms() - opens[i].start < 4000)
                set_msg("Cannot open %s (no program for this file type? see README)", opens[i].name);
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
static void open_entry(const Entry *e) {
    char p[PATH_MAX];
    full_path(p, sizeof p, cwd, e->name);
    if (e->is_dir) { go(p, 1, NULL); return; }
    char cmd[1200], q[PATH_MAX * 2];
    shquote(p, q, sizeof q);
    char opener[900];
    if (find_opener(e->name, opener, sizeof opener)) {
        char *pc = strstr(opener, "%f");
        if (pc) snprintf(cmd, sizeof cmd, "%.*s%s%s", (int)(pc - opener), opener, q, pc + 2);
        else snprintf(cmd, sizeof cmd, "%s %s", opener, q);
        char *argv[] = {"sh", "-c", cmd, NULL};
        start_child(e->name, argv);
    } else {
        char *argv[] = {"xdg-open", p, NULL};
        start_child(e->name, argv);
    }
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
    int n = nsel();
    if (!n) return;
    clip_clear();
    clip = malloc(sizeof(char *) * (size_t)n);
    for (int i = 0; i < nents; i++)
        if (sel[i]) {
            char p[PATH_MAX];
            full_path(p, sizeof p, cwd, ents[i].name);
            clip[clip_n++] = strdup(p);
        }
    clip_cut = cut;
    set_msg("%d item%s %s", n, n == 1 ? "" : "s", cut ? "cut" : "copied");
}
static const char *base_of(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}
/* A name that does not exist yet in dir: "a (copy).txt", "a (copy 2).txt" */
static void unique_path(char *out, size_t osz, const char *dir, const char *name, int is_dir) {
    full_path(out, osz, dir, name);
    if (!exists_lstat(out)) return;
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
        if (!exists_lstat(out)) return;
    }
}

static void paste(void) {
    if (!clip_n) return;
    int queued = 0;
    for (int i = 0; i < clip_n; i++) {
        struct stat st;
        if (lstat(clip[i], &st) != 0) { set_msg("%s no longer exists", base_of(clip[i])); continue; }
        int isdir = S_ISDIR(st.st_mode);
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", clip[i]);
        char *sl = strrchr(dir, '/');
        if (sl == dir) dir[1] = 0; else if (sl) *sl = 0;
        if (clip_cut && !strcmp(dir, cwd)) continue; /* moving onto itself */
        if (isdir && under(cwd, clip[i])) {
            set_msg("Cannot put a folder into itself: %s", base_of(clip[i]));
            continue;
        }
        char dest[PATH_MAX], d[260];
        unique_path(dest, sizeof dest, cwd, base_of(clip[i]), isdir);
        snprintf(d, sizeof d, "%s %s", clip_cut ? "Moving" : "Copying", base_of(clip[i]));
        if (clip_cut) job_add(2, d, "mv", "--", clip[i], dest, (char *)NULL);
        else job_add(0, d, "cp", "-a", "--", clip[i], dest, (char *)NULL);
        queued++;
    }
    if (queued) start_next_job();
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

/* Moves one path into the trash. Returns 0 ok, 1 EXDEV/failed (cannot trash). */
static int trash_one(const char *path) {
    trash_ensure();
    char name[300], tp[PATH_MAX], ip[PATH_MAX];
    snprintf(name, sizeof name, "%s", base_of(path));
    for (int i = 0; i < 100000; i++) {
        if (i == 0) snprintf(tp, sizeof tp, "%s/%s", trash_files, name);
        else snprintf(tp, sizeof tp, "%s/%s.%d", trash_files, name, i);
        snprintf(ip, sizeof ip, "%s/%s.trashinfo", trash_info, base_of(tp));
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
    if (rename(path, tp) != 0) { unlink(ip); return 1; }
    return 0;
}

static void perm_delete(char **paths, int n) {
    for (int i = 0; i < n; i++) {
        char d[300];
        snprintf(d, sizeof d, "Deleting %s", base_of(paths[i]));
        job_add(0, d, "rm", "-rf", "--", paths[i], (char *)NULL);
    }
    start_next_job();
}

static void delete_selected(int permanent) {
    int n = nsel();
    if (!n) return;
    char **paths = malloc(sizeof(char *) * (size_t)n);
    int k = 0;
    for (int i = 0; i < nents; i++)
        if (sel[i]) {
            char p[PATH_MAX];
            full_path(p, sizeof p, cwd, ents[i].name);
            paths[k++] = strdup(p);
        }
    int in_trash = under(cwd, trash_files);
    if (permanent || in_trash) {
        char t[300];
        if (n == 1) snprintf(t, sizeof t, "Permanently delete \"%s\"? This cannot be undone.", base_of(paths[0]));
        else snprintf(t, sizeof t, "Permanently delete %d items? This cannot be undone.", n);
        if (ask("Delete", t, NULL, 1)) perm_delete(paths, n);
    } else {
        char **failed = malloc(sizeof(char *) * (size_t)n);
        int nf = 0;
        for (int i = 0; i < n; i++)
            if (trash_one(paths[i]) != 0) failed[nf++] = paths[i];
        if (nf) {
            char t[400];
            snprintf(t, sizeof t,
                     "%d item%s cannot be moved to the trash (for example on a flash drive). Delete permanently?",
                     nf, nf == 1 ? "" : "s");
            if (ask("Delete", t, NULL, 1)) perm_delete(failed, nf);
        }
        free(failed);
        reload();
    }
    for (int i = 0; i < n; i++) free(paths[i]);
    free(paths);
}

static void empty_trash(void) {
    if (!ask("Empty trash", "Permanently delete everything in the trash?", NULL, 1)) return;
    job_add(0, "Emptying trash", "find", trash_files, "-mindepth", "1", "-delete", (char *)NULL);
    job_add(0, "Emptying trash", "find", trash_info, "-mindepth", "1", "-delete", (char *)NULL);
    start_next_job();
}

static void restore_selected(void) {
    for (int i = 0; i < nents; i++) {
        if (!sel[i]) continue;
        char ip[PATH_MAX], tp[PATH_MAX];
        full_path(tp, sizeof tp, trash_files, ents[i].name);
        snprintf(ip, sizeof ip, "%s/%s.trashinfo", trash_info, ents[i].name);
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
    if (nsel() != 1) return;
    int idx = -1;
    for (int i = 0; i < nents; i++) if (sel[i]) idx = i;
    Edit e;
    memset(&e, 0, sizeof e);
    edit_set(&e, ents[idx].name);
    if (!ask("Rename", "New name:", &e, 1)) return;
    if (!valid_name(e.s)) { show_message("Invalid name."); return; }
    if (!strcmp(e.s, ents[idx].name)) return;
    char a[PATH_MAX], b[PATH_MAX];
    full_path(a, sizeof a, cwd, ents[idx].name);
    full_path(b, sizeof b, cwd, e.s);
    if (exists_lstat(b)) { show_message("A file with this name already exists."); return; }
    if (rename(a, b) != 0) {
        char t[300];
        snprintf(t, sizeof t, "Cannot rename: %s", strerror(errno));
        show_message(t);
        return;
    }
    reload();
    memset(sel, 0, (size_t)capents);
    int i = find_ent(e.s);
    if (i >= 0) { sel[i] = 1; cur = anchor = i; ensure_visible(i); }
}
static void new_folder(void) {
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
    reload();
    memset(sel, 0, (size_t)capents);
    int i = find_ent(e.s);
    if (i >= 0) { sel[i] = 1; cur = anchor = i; ensure_visible(i); }
}

static void eject_drive(int di) {
    if (di < 0 || di >= ndrives) return;
    if (under(cwd, drives[di].mp)) go(home_dir(), 1, NULL);
    char d[200];
    snprintf(d, sizeof d, "Ejecting %s", drives[di].name);
    job_add(1, d, "sudo", "-n", "/usr/local/sbin/usb-eject", drives[di].mp, (char *)NULL);
    start_next_job();
}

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
    int size_w = text_w("1023.9 MiB") + 24;
    int date_w = text_w("0000-00-00 00:00") + 24;
    show_date = lw >= 480;
    col_size_x = list_x() + lw - size_w - (show_date ? date_w : 0);
    col_date_x = list_x() + lw - date_w;
    col_name_w = col_size_x - (list_x() + 6 + 16 + 6) - 6;
}

static void draw_button(int x, int y, int w, int h, int icon, int hov) {
    if (hov) fill(buf, x, y, w, h, 0x444444);
    draw_icon(buf, x + (w - 16) / 2, y + (h - 16) / 2, icon, hov ? 0x444444 : C_PANEL);
}
#define NBTN 4
static int btn_enabled(int b) {
    if (b == 0) return 1;
    if (b == 1) return hist_pos > 0;
    if (b == 2) return hist_pos + 1 < hist_n;
    return strcmp(cwd, "/") != 0;
}
static void draw_main(void) {
    if (!buf) return;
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
            draw_text(buf, col_size_x + 24 + text_w("1023.9 MiB") - text_w(s), y + rh / 2, s, sel[i] ? C_TEXT : C_DIM);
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
        draw_text(buf, col_size_x + 24 + text_w("1023.9 MiB") - text_w(t), TB_H + HDR_H / 2, t, C_DIM);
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
        char t[600];
        long now = now_ms();
        if (jpid > 0) {
            snprintf(t, sizeof t, "%s... %lds%s   (Esc to cancel)", jcur.desc, (now - jstart) / 1000,
                     jq_n ? "" : "");
            if (jq_n) snprintf(t + strlen(t), sizeof t - strlen(t), "  +%d queued", jq_n);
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
        char f[700];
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
    if (cancel_btn) {
        dlg.cancel_x = dlg.w - 12 - dlg.cancel_w;
        dlg.ok_x = dlg.cancel_x - 8 - dlg.ok_w;
    } else {
        dlg.ok_x = dlg.w - 12 - dlg.ok_w;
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

/* ------------------------------------------------------------ popup menu */

enum { M_OPEN = 1, M_CUT, M_COPY, M_PASTE, M_RENAME, M_TRASH, M_DELETE, M_NEWDIR, M_HIDDEN,
       M_RESTORE, M_EMPTY, M_EJECT, M_XTERM };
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

/* ------------------------------------------------------------ actions */

static void open_selected(void) {
    int n = nsel();
    if (!n) return;
    if (n == 1) {
        for (int i = 0; i < nents; i++) if (sel[i]) { Entry e = ents[i]; e.name = strdup(ents[i].name); open_entry(&e); free(e.name); break; }
        return;
    }
    for (int i = 0; i < nents; i++)
        if (sel[i] && !ents[i].is_dir) open_entry(&ents[i]);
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
    MItem m[16];
    int n = 0, in_trash = under(cwd, trash_files);
    int has = nsel() > 0 && on_item;
    if (has) {
        m[n++] = (MItem){"Open", "Enter", M_OPEN, 1};
        if (!in_trash) m[n++] = (MItem){"xterm", NULL, M_XTERM, 1};
        if (in_trash) m[n++] = (MItem){"Restore", NULL, M_RESTORE, 1};
        m[n++] = (MItem){"", NULL, -1, 0};
        m[n++] = (MItem){"Cut", "Ctrl+X", M_CUT, 1};
        m[n++] = (MItem){"Copy", "Ctrl+C", M_COPY, 1};
    }
    m[n++] = (MItem){"Paste", "Ctrl+V", M_PASTE, clip_n > 0 && !in_trash};
    if (has) {
        m[n++] = (MItem){"", NULL, -1, 0};
        m[n++] = (MItem){"Rename", "F2", M_RENAME, nsel() == 1 && !in_trash};
        if (in_trash) m[n++] = (MItem){"Delete permanently", "Del", M_DELETE, 1};
        else {
            m[n++] = (MItem){"Move to trash", "Del", M_TRASH, 1};
            m[n++] = (MItem){"Delete permanently", "Shift+Del", M_DELETE, 1};
        }
    }
    m[n++] = (MItem){"", NULL, -1, 0};
    if (!in_trash) {
        if (!has) m[n++] = (MItem){"xterm", NULL, M_XTERM, 1};
        m[n++] = (MItem){"New folder", "F7", M_NEWDIR, 1};
    }
    else m[n++] = (MItem){"Empty trash", NULL, M_EMPTY, 1};
    m[n++] = (MItem){show_hidden ? "Hide hidden files" : "Show hidden files", "Ctrl+H", M_HIDDEN, 1};
    int id = menu_run(x, y, m, n);
    if (id > 0) do_action(id, -1);
}
/* The "burger" button: Home, Computer, Trash and the mounted drives. */
enum { G_HOME = 100, G_ROOT, G_TRASH, G_DRIVE = 110, G_EJECT = 130 };
static void places_menu(int x, int y) {
    static char lab[2][8][140];
    MItem m[24];
    int n = 0;
    m[n++] = (MItem){"Home", NULL, G_HOME, 1};
    m[n++] = (MItem){"Computer", NULL, G_ROOT, 1};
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
        if (ks == XK_Return || ks == XK_KP_Enter) path_go();
        else if (ks == XK_Escape) edit_active = 0;
        else edit_key(&pathed, ks, lat, b, n, st);
        dirty = 1;
        return;
    }
    dirty = 1;
    if (ks == XK_Escape) {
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
        case XK_c: clip_set(0); return;
        case XK_x: clip_set(1); return;
        case XK_v: paste(); return;
        case XK_h: show_hidden = !show_hidden; reload(); return;
        case XK_l: edit_active = 1; edit_set(&pathed, cwd); return;
        case XK_n: if (shift) new_folder(); return;
        case XK_q: case XK_w: quit_flag = 1; return;
        case XK_r: reload(); update_drives(); return;
        }
    }
    switch (ks) {
    case XK_Return: case XK_KP_Enter: open_selected(); return;
    case XK_BackSpace: go_up(); return;
    case XK_Up: move_cursor((cur < 0 ? nents : cur) - 1, shift); return;
    case XK_Down: move_cursor(cur < 0 ? 0 : cur + 1, shift); return;
    case XK_Page_Up: move_cursor((cur < 0 ? 0 : cur) - view_rows(), shift); return;
    case XK_Page_Down: move_cursor((cur < 0 ? 0 : cur) + view_rows(), shift); return;
    case XK_Home: move_cursor(0, shift); return;
    case XK_End: move_cursor(nents - 1, shift); return;
    case XK_Delete: case XK_KP_Delete: delete_selected(shift); return;
    case XK_F2: rename_selected(); return;
    case XK_F5: reload(); update_drives(); return;
    case XK_F7: new_folder(); return;
    case XK_Menu: {
        int y = cur >= 0 ? list_y() + (cur - scroll_row + 1) * row_h() : list_y();
        Window d; int rx, ry;
        XTranslateCoordinates(dpy, mainwin, root, list_x() + 40, y, &rx, &ry, &d);
        context_menu(rx, ry, cur >= 0);
        return;
    }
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

static void main_button(XButtonEvent *be) {
    int x = be->x, y = be->y;
    if (be->button == Button4 || be->button == Button5) {
        scroll_row += be->button == Button4 ? -3 : 3;
        clamp_scroll();
        dirty = 1;
        return;
    }
    if (y < TB_H) {
        int px = 6 + NBTN * 32 + 6;
        if (be->button != Button1) return;
        for (int b = 0; b < NBTN; b++)
            if (x >= 6 + b * 32 && x < 34 + b * 32 && btn_enabled(b)) {
                if (b == 0) {
                    Window d; int rx, ry;
                    XTranslateCoordinates(dpy, mainwin, root, 6, TB_H, &rx, &ry, &d);
                    draw_main();
                    places_menu(rx, ry + 2);
                } else if (b == 1) go_hist(-1);
                else if (b == 2) go_hist(1);
                else go_up();
                return;
            }
        if (x >= px) {
            if (!edit_active) { edit_active = 1; edit_set(&pathed, cwd); }
            else edit_click(&pathed, x - px);
            dirty = 1;
        }
        return;
    }
    if (edit_active) { edit_active = 0; dirty = 1; }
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
            dirty = 1;
        }
        break;
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == A_DELETE) quit_flag = 1;
        break;
    case KeyPress:
        if (!modal) main_key(&ev->xkey);
        break;
    case ButtonPress:
        if (!modal) main_button(&ev->xbutton);
        break;
    case ButtonRelease:
        drag_sb = 0;
        break;
    case MotionNotify: {
        if (modal) break;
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
    if ((jpid > 0 || du_pid > 0 || any_open() || jq_n) && now + 150 < next) next = now + 150;
    if (msg[0] && t_msg > now && t_msg < next) next = t_msg;
    if (t_type > now && t_type < next) next = t_type;
    int timeout = (int)(next - now);
    if (timeout < 0) timeout = 0;
    if (dirty && !pm.win && !dlg.win) draw_main();
    XFlush(dpy);
    if (!XPending(dpy)) {
        struct pollfd pf[3] = {{ConnectionNumber(dpy), POLLIN, 0}, {ifd, POLLIN, 0},
                               {mounts_fd, POLLPRI | POLLERR, 0}};
        poll(pf, mounts_fd >= 0 ? 3 : 2, timeout);
        if (pf[1].revents & POLLIN) drain_inotify();
        if (mounts_fd >= 0 && (pf[2].revents & (POLLPRI | POLLERR))) {
            char junk[256];
            lseek(mounts_fd, 0, SEEK_SET);
            while (read(mounts_fd, junk, sizeof junk) > 0) {}
            update_drives();
        }
    }
    while (XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (XFilterEvent(&ev, None)) continue;
        handle_event(&ev);
    }
    now = now_ms();
    if (t_reload && now >= t_reload) {
        t_reload = 0;
        reload();
    }
    du_tick();
    if (jpid > 0 || jq_n) poll_jobs();
    if (any_open()) poll_opens();
    if (msg[0] && now >= t_msg) { msg[0] = 0; dirty = 1; }
    if (typebuf[0] && now >= t_type) { typebuf[0] = 0; dirty = 1; }
    if (jpid > 0) dirty = 1; /* elapsed time in the status bar */
    if (job_err[0] && !pm.win && !dlg.win) {
        char e[800];
        snprintf(e, sizeof e, "%s", job_err);
        job_err[0] = 0;
        show_message(e);
    }
    if (dirty && !pm.win && !dlg.win) draw_main();
}

static void on_term(int sig) { (void)sig; quit_flag = 1; }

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
    XMapWindow(dpy, mainwin);
    XFlush(dpy);

    while (!quit_flag) main_iter(1000);
    if (jpid > 0) kill(jpid, SIGTERM);
    save_size();
    return 0;
}
