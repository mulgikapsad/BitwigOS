/*
 * xpanel - a tiny panel for Openbox, written with plain Xlib only.
 *
 * Shows brightness, volume, Wi-Fi and battery in the bottom-right corner of
 * the screen. No Qt, no GTK, no icon theme, no Xft: icons are drawn by this
 * program, text uses the core X fonts (the same ones xterm uses).
 *
 * Build:  cc -O2 -Wall -o xpanel xpanel.c -lX11 -lm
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
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define K_FAST_MS 300          /* brightness poll interval (sysfs read only) */
#define K_REFRESH_MS 10000     /* battery / volume / Wi-Fi refresh interval */
#define K_MARGIN 5             /* gap to screen edges and above the panel */
#define K_MAX_NETWORKS 12
#define K_CONNECT_TIMEOUT 25   /* seconds to wait for an association */
#define BUFSZ 32768

/* ------------------------------------------------------------------ utils */

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' ||
                 s[n - 1] == '\t'))
        s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')
        i++;
    if (i)
        memmove(s, s + i, strlen(s + i) + 1);
}

static int read_file(const char *path, char *buf, size_t sz) {
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = 0;
    trim(buf);
    return 1;
}

static int read_int(const char *path) {
    char b[64];
    if (!read_file(path, b, sizeof b) || !*b)
        return -1;
    char *end;
    long v = strtol(b, &end, 10);
    return *end ? -1 : (int)v;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* UTF-8 helpers ---------------------------------------------------------- */

static int u8next(const unsigned char **pp) {
    const unsigned char *p = *pp;
    int c = *p++, n = 0;
    if (c < 0x80) {
        *pp = p;
        return c;
    }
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

/* Number of code points; shortens to max (with "...") if longer. */
static void short_text(char *s, int max) {
    const unsigned char *p = (const unsigned char *)s;
    int count = 0, cut = -1;
    while (*p) {
        if (count == max - 3)
            cut = (int)((const char *)p - s);
        u8next(&p);
        count++;
    }
    if (count > max && cut >= 0)
        strcpy(s + cut, "...");
}

/* Remove the last UTF-8 character. */
static void u8_backspace(char *s) {
    size_t n = strlen(s);
    if (!n)
        return;
    n--;
    while (n > 0 && (((unsigned char)s[n]) & 0xC0) == 0x80)
        n--;
    s[n] = 0;
}

/* ---------------------------------------------------------------- X state */

static Display *dpy;
static int scr, scr_w, scr_h;
static int mon_x, mon_y, mon_w, mon_h; /* the main monitor (panel, dialogs, switcher) */
static Window root;
static Visual *vis;
static int depth;
static GC gc;
static XFontStruct *font;
static int font_h, font_asc;
static XIM xim;
static Atom A_PROTOCOLS, A_DELETE, A_NAME, A_UTF8, A_TYPE, A_TYPE_SPLASH, A_TYPE_DIALOG,
    A_STATE, A_BELOW, A_ABOVE, A_SKIP_TB, A_SKIP_PG, A_STICKY, A_DESKTOP, A_ACTIVE;

static unsigned long pix(unsigned rgb) {
    int r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    unsigned long res = 0;
    unsigned long masks[3] = {vis->red_mask, vis->green_mask, vis->blue_mask};
    int vals[3] = {r, g, b};
    for (int i = 0; i < 3; i++) {
        unsigned long m = masks[i];
        int shift = 0;
        while (m && !(m & 1)) { m >>= 1; shift++; }
        res |= ((unsigned long)(vals[i] * (int)m / 255)) << shift;
    }
    return res;
}

static void fill(Drawable d, int x, int y, int w, int h, unsigned rgb) {
    if (w <= 0 || h <= 0)
        return;
    XSetForeground(dpy, gc, pix(rgb));
    XFillRectangle(dpy, d, gc, x, y, w, h);
}

static void frame(Drawable d, int x, int y, int w, int h, unsigned rgb) {
    XSetForeground(dpy, gc, pix(rgb));
    XDrawRectangle(dpy, d, gc, x, y, w - 1, h - 1);
}

static int to_chars16(const char *s, XChar2b *out, int max) {
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p && n < max) {
        int c = u8next(&p);
        if (c > 0xFFFF)
            c = '?';
        out[n].byte1 = (c >> 8) & 255;
        out[n].byte2 = c & 255;
        n++;
    }
    return n;
}

static int text_w(const char *s) {
    XChar2b buf[512];
    int n = to_chars16(s, buf, 512);
    return n ? XTextWidth16(font, buf, n) : 0;
}

/* y is the vertical centre of the line. */
static void draw_text(Drawable d, int x, int cy, const char *s, unsigned rgb) {
    XChar2b buf[512];
    int n = to_chars16(s, buf, 512);
    if (!n)
        return;
    XSetForeground(dpy, gc, pix(rgb));
    XDrawString16(dpy, d, gc, x, cy - font_h / 2 + font_asc, buf, n);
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
        if (f)
            return f;
    }
    return NULL;
}

/* ------------------------------------------------------- icon rasterizer */

/* Icons are drawn by a tiny anti-aliasing rasterizer (4x4 supersampling) and
 * put on the window with XPutImage, so there is no dependency on Xrender,
 * Cairo or an icon theme. */
enum { S_SEG, S_ARC, S_CIRCLE, S_RECT, S_POLY };
typedef struct {
    int type;
    double x0, y0, x1, y1, r, w, a0, a1;
    double px[8], py[8];
    int n;
    unsigned color;
} Shape;
typedef struct { Shape s[24]; int n; } Icon;

static void sh_seg(Icon *ic, double x0, double y0, double x1, double y1, double w, unsigned c) {
    Shape *s = &ic->s[ic->n++];
    memset(s, 0, sizeof *s);
    s->type = S_SEG; s->x0 = x0; s->y0 = y0; s->x1 = x1; s->y1 = y1; s->w = w; s->color = c;
}
static void sh_arc(Icon *ic, double cx, double cy, double r, double a0, double a1, double w, unsigned c) {
    Shape *s = &ic->s[ic->n++];
    memset(s, 0, sizeof *s);
    s->type = S_ARC; s->x0 = cx; s->y0 = cy; s->r = r; s->a0 = a0; s->a1 = a1; s->w = w; s->color = c;
}
static void sh_circle(Icon *ic, double cx, double cy, double r, unsigned c) {
    Shape *s = &ic->s[ic->n++];
    memset(s, 0, sizeof *s);
    s->type = S_CIRCLE; s->x0 = cx; s->y0 = cy; s->r = r; s->color = c;
}
static void sh_rect(Icon *ic, double x0, double y0, double x1, double y1, unsigned c) {
    Shape *s = &ic->s[ic->n++];
    memset(s, 0, sizeof *s);
    s->type = S_RECT; s->x0 = x0; s->y0 = y0; s->x1 = x1; s->y1 = y1; s->color = c;
}
static void sh_poly(Icon *ic, const double *pts, int n, unsigned c) {
    Shape *s = &ic->s[ic->n++];
    memset(s, 0, sizeof *s);
    s->type = S_POLY; s->n = n; s->color = c;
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
    case S_SEG:
        return seg_dist(x, y, s->x0, s->y0, s->x1, s->y1) <= s->w / 2;
    case S_CIRCLE:
        return hypot(x - s->x0, y - s->y0) <= s->r;
    case S_RECT:
        return x >= s->x0 && x <= s->x1 && y >= s->y0 && y <= s->y1;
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
        if (fabs(d - s->r) > s->w / 2 + 0.0001)
            return 0;
        if (s->a1 - s->a0 >= 359.9)
            return 1;
        double a = atan2(-(y - s->y0), x - s->x0) * 180.0 / M_PI;
        while (a < s->a0) a += 360;
        while (a > s->a0 + 360) a -= 360;
        if (a <= s->a1)
            return 1;
        /* round caps */
        double r0 = s->a0 * M_PI / 180, r1 = s->a1 * M_PI / 180;
        if (hypot(x - (s->x0 + s->r * cos(r0)), y - (s->y0 - s->r * sin(r0))) <= s->w / 2)
            return 1;
        if (hypot(x - (s->x0 + s->r * cos(r1)), y - (s->y0 - s->r * sin(r1))) <= s->w / 2)
            return 1;
        return 0;
    }
    }
    return 0;
}

#define IC_FG 0xeeeeee
#define IC_DIM 0x777777

static void icon_sun(Icon *ic) {
    sh_arc(ic, 8, 8, 3.0, 0, 360, 1.4, IC_FG);
    for (int i = 0; i < 8; i++) {
        double a = i * M_PI / 4.0;
        sh_seg(ic, 8 + 5.0 * cos(a), 8 + 5.0 * sin(a), 8 + 7.0 * cos(a), 8 + 7.0 * sin(a), 1.4, IC_FG);
    }
}
static void icon_sound(Icon *ic, int level) {
    static const double sp[] = {1.5, 6, 4.5, 6, 8, 3, 8, 13, 4.5, 10, 1.5, 10};
    sh_poly(ic, sp, 6, IC_FG);
    if (level <= 0) {
        sh_seg(ic, 10.5, 6, 14.5, 10, 1.4, IC_FG);
        sh_seg(ic, 14.5, 6, 10.5, 10, 1.4, IC_FG);
    } else {
        sh_arc(ic, 8, 8, 3.0, -45, 45, 1.4, IC_FG);
        if (level > 40)
            sh_arc(ic, 8, 8, 5.0, -45, 45, 1.4, IC_FG);
    }
}
static void icon_wifi(Icon *ic, int level, int inactive) {
    unsigned on = inactive ? IC_DIM : IC_FG;
    static const double radii[3] = {3.6, 6.8, 10.0};
    for (int i = 0; i < 3; i++)
        sh_arc(ic, 8, 13, radii[i], 45, 135, 1.5, i < level ? on : IC_DIM);
    sh_circle(ic, 8, 13, 1.3, on);
}
static void icon_battery(Icon *ic, int level, int charging) {
    sh_seg(ic, 1.2, 4.2, 12.8, 4.2, 1.4, IC_FG);
    sh_seg(ic, 12.8, 4.2, 12.8, 11.8, 1.4, IC_FG);
    sh_seg(ic, 12.8, 11.8, 1.2, 11.8, 1.4, IC_FG);
    sh_seg(ic, 1.2, 11.8, 1.2, 4.2, 1.4, IC_FG);
    sh_rect(ic, 13.2, 6.5, 14.8, 9.5, IC_FG);
    double w = 9.0 * clampi(level, 0, 100) / 100.0;
    if (w > 0.3)
        sh_rect(ic, 2.5, 5.5, 2.5 + w, 10.5, (level <= 15 && !charging) ? 0xe5534b : IC_FG);
    if (charging) {
        static const double b[] = {8.6, 2.6, 5.4, 8.4, 7.6, 8.4, 6.6, 13.4, 10.6, 7.2, 8.2, 7.2};
        sh_poly(ic, b, 6, 0xffd54a);
        for (int i = 0; i < 6; i++)
            sh_seg(ic, b[2 * i], b[2 * i + 1], b[2 * ((i + 1) % 6)], b[2 * ((i + 1) % 6) + 1], 1.0, 0x222222);
    }
}
static void icon_usb(Icon *ic) {
    /* a flash drive: connector on top, body with a dot */
    sh_seg(ic, 5.5, 1.5, 10.5, 1.5, 1.2, IC_FG);
    sh_seg(ic, 10.5, 1.5, 10.5, 4.5, 1.2, IC_FG);
    sh_seg(ic, 5.5, 1.5, 5.5, 4.5, 1.2, IC_FG);
    sh_seg(ic, 4.0, 4.5, 12.0, 4.5, 1.4, IC_FG);
    sh_seg(ic, 12.0, 4.5, 12.0, 14.5, 1.4, IC_FG);
    sh_seg(ic, 12.0, 14.5, 4.0, 14.5, 1.4, IC_FG);
    sh_seg(ic, 4.0, 14.5, 4.0, 4.5, 1.4, IC_FG);
    sh_circle(ic, 8.0, 10.0, 1.4, IC_FG);
}
static void icon_check(Icon *ic) {
    sh_seg(ic, 3.0, 8.5, 6.5, 12.0, 1.8, IC_FG);
    sh_seg(ic, 6.5, 12.0, 13.0, 4.5, 1.8, IC_FG);
}
static void icon_cross(Icon *ic) {
    sh_seg(ic, 4.0, 4.0, 12.0, 12.0, 1.8, IC_FG);
    sh_seg(ic, 12.0, 4.0, 4.0, 12.0, 1.8, IC_FG);
}

static void put_icon(Drawable d, int x, int y, const Icon *ic, unsigned bg) {
    enum { N = 16, SS = 4 };
    XImage *im = XCreateImage(dpy, vis, depth, ZPixmap, 0, NULL, N, N, 32, 0);
    if (!im)
        return;
    im->data = malloc((size_t)im->bytes_per_line * N);
    if (!im->data) {
        XFree(im);
        return;
    }
    for (int py = 0; py < N; py++)
        for (int px = 0; px < N; px++) {
            int r = 0, g = 0, b = 0;
            for (int j = 0; j < SS; j++)
                for (int i = 0; i < SS; i++) {
                    double sx = px + (i + 0.5) / SS, sy = py + (j + 0.5) / SS;
                    unsigned c = bg;
                    for (int k = 0; k < ic->n; k++)
                        if (covers(&ic->s[k], sx, sy))
                            c = ic->s[k].color;
                    r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
                }
            unsigned rgb = ((r / (SS * SS)) << 16) | ((g / (SS * SS)) << 8) | (b / (SS * SS));
            XPutPixel(im, px, py, pix(rgb));
        }
    XPutImage(dpy, d, gc, im, 0, 0, x, y, N, N);
    XDestroyImage(im);
}

/* ------------------------------------------------------- running commands */

/* The PATH of a normal Debian user has no sbin directories, but wpa_cli and
 * friends live there. */
static const char *find_tool(const char *name) {
    static char path[512];
    const char *env = getenv("PATH");
    char list[2048];
    snprintf(list, sizeof list, "%s:/usr/local/sbin:/usr/sbin:/sbin", env ? env : "/usr/bin:/bin");
    char *save = NULL;
    for (char *dir = strtok_r(list, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        snprintf(path, sizeof path, "%s/%s", dir, name);
        if (access(path, X_OK) == 0)
            return path;
    }
    return NULL;
}

/* Runs a program without a shell. Returns its exit code, or -1 if it could
 * not be run or timed out (err then holds the reason). */
static int run_cmd(const char *prog, const char *const *args, int timeout_ms,
                   char *out, size_t osz, char *err, size_t esz) {
    if (out) out[0] = 0;
    if (err) err[0] = 0;
    const char *exe = find_tool(prog);
    if (!exe) {
        if (err) snprintf(err, esz, "%s not found", prog);
        return -1;
    }
    char exe_copy[512];
    snprintf(exe_copy, sizeof exe_copy, "%s", exe);
    int po[2], pe[2];
    if (pipe2(po, O_CLOEXEC) < 0)
        return -1;
    if (pipe2(pe, O_CLOEXEC) < 0) {
        close(po[0]); close(po[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(po[0]); close(po[1]); close(pe[0]); close(pe[1]);
        if (err) snprintf(err, esz, "cannot start %s", prog);
        return -1;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        dup2(po[1], 1);
        dup2(pe[1], 2);
        const char *argv[32];
        int n = 0;
        argv[n++] = exe_copy;
        for (int i = 0; args[i] && n < 30; i++)
            argv[n++] = args[i];
        argv[n] = NULL;
        execv(exe_copy, (char *const *)argv);
        _exit(127);
    }
    close(po[1]);
    close(pe[1]);
    size_t on = 0, en = 0;
    long deadline = now_ms() + timeout_ms;
    int open_out = 1, open_err = 1, timed_out = 0;
    while (open_out || open_err) {
        long left = deadline - now_ms();
        if (left <= 0) { timed_out = 1; break; }
        struct pollfd pf[2];
        int np = 0, idx_o = -1, idx_e = -1;
        if (open_out) { pf[np].fd = po[0]; pf[np].events = POLLIN; idx_o = np++; }
        if (open_err) { pf[np].fd = pe[0]; pf[np].events = POLLIN; idx_e = np++; }
        int r = poll(pf, np, (int)left);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (idx_o >= 0 && (pf[idx_o].revents & (POLLIN | POLLHUP))) {
            char tmp[4096];
            ssize_t k = read(po[0], tmp, sizeof tmp);
            if (k <= 0) open_out = 0;
            else if (out && on + 1 < osz) {
                size_t c = (size_t)k < osz - 1 - on ? (size_t)k : osz - 1 - on;
                memcpy(out + on, tmp, c);
                on += c;
            }
        }
        if (idx_e >= 0 && (pf[idx_e].revents & (POLLIN | POLLHUP))) {
            char tmp[1024];
            ssize_t k = read(pe[0], tmp, sizeof tmp);
            if (k <= 0) open_err = 0;
            else if (err && en + 1 < esz) {
                size_t c = (size_t)k < esz - 1 - en ? (size_t)k : esz - 1 - en;
                memcpy(err + en, tmp, c);
                en += c;
            }
        }
    }
    close(po[0]);
    close(pe[0]);
    if (out) { out[on] = 0; trim(out); }
    if (err) { err[en] = 0; trim(err); }
    int status = 0;
    if (timed_out) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        if (err) snprintf(err, esz, "%s timed out", prog);
        return -1;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status))
        return -1;
    if (WEXITSTATUS(status) == 127 && err && !*err)
        snprintf(err, esz, "cannot start %s", prog);
    return WEXITSTATUS(status);
}

/* ------------------------------------------------------------------ state */

typedef struct {
    char ssid[40];
    int ssid_len;
    int signal;
    char flags[160];
    int secured;
    char unsupported[32];
} Network;

typedef struct {
    int id;
    char ssid[40];
    int ssid_len;
    char flags[128];
} Saved;

enum { IT_USB, IT_BRIGHT, IT_SOUND, IT_WIFI, IT_BATT, IT_COUNT };
typedef struct {
    int kind, level, flag, visible;
    char text[96];
    int x, w;
} Item;

static Item items[IT_COUNT];
static Window panel_win;
static Pixmap panel_buf;
static int panel_w, panel_h, panel_x, panel_y;
static int hover_item = -1, press_item = -1, active_item = -1;
/* keyboard control of the raised panel: selected icon (-1 = off) */
static int kb_sel = -1, kb_grabbed;
static long kb_t_try, kb_t_idle;
#define KB_IDLE_MS 20000
static void set_raised(int on);
static int dialog_open = 0;

static int sound_muted = 0;
static char bl_dir[256];

/* Wi-Fi */
static char wifi_if[32];
static int wpa_ok;
static char wpa_error[256];
static char wpa_state[32];
static char cur_ssid[40];
static int cur_ssid_len;
static int has_ip;
static int scanning, scan_ticks;
static char scan_error[128];
static char last_scan[BUFSZ], scan_baseline[BUFSZ];
static int connecting, connect_id, connect_created, connect_ticks;
static char connect_ssid[40];
static int connect_ssid_len;

/* timers */
static long t_refresh, t_fast, t_scan, t_conn;
static int scan_active, conn_active, has_backlight;
static long t_delayed[8];
static int sig_pipe[2] = {-1, -1};
static volatile sig_atomic_t quit_flag;
static char pid_path[256];

enum { ACT_NONE, ACT_SCAN, ACT_RETRY, ACT_CONNECT, ACT_OPEN, ACT_EJECT, ACT_POWEROFF, ACT_REBOOT };
static struct { int act, arg; } pending = {ACT_NONE, 0};
static char pending_mp[256];
static int busy;
static Network menu_nets[K_MAX_NETWORKS];
static int menu_nnets;

static void relayout(void);
static void update_wifi(void);
static void update_usb(void);
static void show_usb_menu(void);
static void show_power_menu(void);
static void do_power(const char *what);
static void start_eject(const char *mp);
static void open_drive(const char *mp);
static void show_message(const char *text);
static void main_iter(int max_wait);

/* -------------------------------------------------------------- data feed */

static void unescape_ssid(const char *in, char *out, int outsz, int *outlen) {
    int n = 0;
    size_t len = strlen(in);
    for (size_t i = 0; i < len && n < outsz - 1; i++) {
        char c = in[i];
        if (c != '\\' || i + 1 >= len) {
            out[n++] = c;
            continue;
        }
        char nx = in[++i];
        switch (nx) {
        case 'n': out[n++] = '\n'; break;
        case 'r': out[n++] = '\r'; break;
        case 't': out[n++] = '\t'; break;
        case 'e': out[n++] = 0x1b; break;
        case '\\': out[n++] = '\\'; break;
        case '"': out[n++] = '"'; break;
        case 'x':
            if (i + 2 < len && isxdigit((unsigned char)in[i + 1]) &&
                isxdigit((unsigned char)in[i + 2])) {
                char h[3] = {in[i + 1], in[i + 2], 0};
                out[n++] = (char)strtol(h, NULL, 16);
                i += 2;
            } else {
                out[n++] = 'x';
            }
            break;
        default: out[n++] = nx; break;
        }
    }
    out[n] = 0;
    *outlen = n;
}

static int wifi_find_interface(void) {
    DIR *d = opendir("/sys/class/net");
    if (!d)
        return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char p[300];
        snprintf(p, sizeof p, "/sys/class/net/%s/wireless", e->d_name);
        if (access(p, F_OK) == 0) {
            snprintf(wifi_if, sizeof wifi_if, "%s", e->d_name);
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

/* wpa_cli through the running wpa_supplicant. Returns 1 if wpa_cli exited
 * with 0; otherwise 0 and wpa_error says why. Terminate args with NULL. */
static int wpa(char *out, size_t osz, ...) {
    char tmp[BUFSZ];
    if (!out) { out = tmp; osz = sizeof tmp; }
    out[0] = 0;
    if (!wifi_if[0] && !wifi_find_interface()) {
        snprintf(wpa_error, sizeof wpa_error, "No wireless interface");
        return 0;
    }
    const char *args[24];
    int n = 0;
    args[n++] = "-i";
    args[n++] = wifi_if;
    va_list ap;
    va_start(ap, osz);
    const char *a;
    while (n < 22 && (a = va_arg(ap, const char *)))
        args[n++] = a;
    va_end(ap);
    args[n] = NULL;
    char err[256];
    int code = run_cmd("wpa_cli", args, 5000, out, osz, err, sizeof err);
    if (code != 0) {
        /* wpa_cli prints "Failed to connect to non-global ctrl_ifname ..." and
         * exits with a non-zero status when the socket is unusable. */
        snprintf(wpa_error, sizeof wpa_error, "%s", *out ? out : err);
        if (!wpa_error[0])
            snprintf(wpa_error, sizeof wpa_error, "wpa_cli failed");
        out[0] = 0;
        return 0;
    }
    return 1;
}

typedef struct {
    int ok;
    char state[32];
    char ssid[40];
    int ssid_len;
    int has_ip;
} WStatus;

static WStatus wpa_status(void) {
    WStatus st;
    memset(&st, 0, sizeof st);
    char buf[4096];
    if (!wpa(buf, sizeof buf, "status", (char *)NULL) || !*buf)
        return st;
    st.ok = 1;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *val = eq + 1;
        trim(val);
        if (!strcmp(line, "wpa_state"))
            snprintf(st.state, sizeof st.state, "%s", val);
        else if (!strcmp(line, "ip_address"))
            st.has_ip = 1;
        else if (!strcmp(line, "ssid"))
            unescape_ssid(val, st.ssid, sizeof st.ssid, &st.ssid_len);
    }
    if (strcmp(st.state, "COMPLETED") != 0) {
        st.ssid[0] = 0;
        st.ssid_len = 0;
    }
    return st;
}

static int saved_networks(Saved *list, int max) {
    char buf[8192];
    int n = 0;
    if (!wpa(buf, sizeof buf, "list_networks", (char *)NULL))
        return 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
        char *f[4] = {0, 0, 0, 0};
        int nf = 0;
        char *p = line;
        while (nf < 4) {
            f[nf++] = p;
            char *t = strchr(p, '\t');
            if (!t)
                break;
            *t = 0;
            p = t + 1;
        }
        if (nf < 2)
            continue;
        char *end;
        long id = strtol(f[0], &end, 10);
        if (*end || end == f[0])
            continue; /* header line */
        Saved *s = &list[n++];
        s->id = (int)id;
        unescape_ssid(f[1], s->ssid, sizeof s->ssid, &s->ssid_len);
        snprintf(s->flags, sizeof s->flags, "%s", nf > 3 ? f[3] : "");
    }
    return n;
}

/* Networks disabled by select_network are re-enabled, so roaming between
 * saved networks keeps working and save_config does not store them disabled. */
static void reenable_others(int except_id) {
    Saved list[32];
    int n = saved_networks(list, 32);
    for (int i = 0; i < n; i++)
        if (list[i].id != except_id && strstr(list[i].flags, "[DISABLED]")) {
            char idb[16];
            snprintf(idb, sizeof idb, "%d", list[i].id);
            wpa(NULL, 0, "enable_network", idb, (char *)NULL);
        }
}

static void refresh_wifi_state(void) {
    wpa_ok = 0;
    wpa_error[0] = 0;
    wpa_state[0] = 0;
    cur_ssid[0] = 0;
    cur_ssid_len = 0;
    has_ip = 0;
    if (!wifi_if[0] && !wifi_find_interface())
        return;
    WStatus st = wpa_status();
    if (!st.ok)
        return;
    wpa_ok = 1;
    snprintf(wpa_state, sizeof wpa_state, "%s", st.state);
    has_ip = st.has_ip;
    memcpy(cur_ssid, st.ssid, sizeof cur_ssid);
    cur_ssid_len = st.ssid_len;
}

/* ------------------------------------------------------------- panel items */

static void set_item(int i, int kind, int level, int flag, const char *text) {
    Item *it = &items[i];
    if (it->kind == kind && it->level == level && it->flag == flag && !strcmp(it->text, text))
        return;
    it->kind = kind;
    it->level = level;
    it->flag = flag;
    snprintf(it->text, sizeof it->text, "%s", text);
    relayout();
}

static void update_battery(void) {
    DIR *d = opendir("/sys/class/power_supply");
    char name[128] = "";
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)))
            if (!strncmp(e->d_name, "BAT", 3)) {
                snprintf(name, sizeof name, "%s", e->d_name);
                break;
            }
        closedir(d);
    }
    if (!name[0]) {
        set_item(IT_BATT, 0, 0, 0, "n/a");
        return;
    }
    char p[300];
    snprintf(p, sizeof p, "/sys/class/power_supply/%s/capacity", name);
    int v = read_int(p);
    if (v < 0) {
        set_item(IT_BATT, 0, 0, 0, "?");
        return;
    }
    char status[64] = "";
    snprintf(p, sizeof p, "/sys/class/power_supply/%s/status", name);
    read_file(p, status, sizeof status);
    char t[32];
    snprintf(t, sizeof t, "%d%%", v);
    set_item(IT_BATT, 0, v, !strcmp(status, "Charging"), t);
}

static int current_volume(void) {
    char out[256], err[128];
    const char *a1[] = {"get-volume", "@DEFAULT_AUDIO_SINK@", NULL};
    run_cmd("wpctl", a1, 4000, out, sizeof out, err, sizeof err);
    sound_muted = strstr(out, "[MUTED]") != NULL;
    char *p = strstr(out, "Volume:");
    if (p) {
        double v = strtod(p + 7, NULL);
        return clampi((int)lround(v * 100.0), 0, 150);
    }
    const char *a2[] = {"get-sink-volume", "@DEFAULT_SINK@", NULL};
    run_cmd("pactl", a2, 4000, out, sizeof out, err, sizeof err);
    char *pc = strchr(out, '%');
    if (pc) {
        char *s = pc;
        while (s > out && isdigit((unsigned char)s[-1]))
            s--;
        if (s != pc)
            return atoi(s);
    }
    return -1;
}

static void set_volume(int value) {
    char val[32];
    if (find_tool("wpctl")) {
        snprintf(val, sizeof val, "%.2f", value / 100.0);
        const char *a[] = {"set-volume", "@DEFAULT_AUDIO_SINK@", val, NULL};
        run_cmd("wpctl", a, 4000, NULL, 0, NULL, 0);
    } else {
        snprintf(val, sizeof val, "%d%%", value);
        const char *a[] = {"set-sink-volume", "@DEFAULT_SINK@", val, NULL};
        run_cmd("pactl", a, 4000, NULL, 0, NULL, 0);
    }
}

static void update_sound(void) {
    int v = current_volume();
    char t[32];
    if (v < 0) snprintf(t, sizeof t, "?");
    else if (sound_muted) snprintf(t, sizeof t, "mute");
    else snprintf(t, sizeof t, "%d%%", v);
    set_item(IT_SOUND, 1, sound_muted ? 0 : (v > 0 ? v : 0), 0, t);
}

/* Backlight device in sysfs: the kernel documentation says to prefer
 * "firmware", then "platform", then "raw". */
static const char *backlight_dir(void) {
    if (bl_dir[0])
        return bl_dir;
    DIR *d = opendir("/sys/class/backlight");
    if (!d)
        return "";
    struct dirent *e;
    int best_rank = -1;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char p[300], type[64] = "";
        snprintf(p, sizeof p, "/sys/class/backlight/%s/type", e->d_name);
        read_file(p, type, sizeof type);
        int rank = !strcmp(type, "firmware") ? 3 : !strcmp(type, "platform") ? 2 : 1;
        if (rank > best_rank) {
            best_rank = rank;
            snprintf(bl_dir, sizeof bl_dir, "/sys/class/backlight/%s", e->d_name);
        }
    }
    closedir(d);
    return bl_dir;
}

static int current_brightness(void) {
    const char *dir = backlight_dir();
    if (!*dir)
        return -1;
    char p[300];
    snprintf(p, sizeof p, "%s/brightness", dir);
    int cur = read_int(p);
    snprintf(p, sizeof p, "%s/max_brightness", dir);
    int max = read_int(p);
    if (cur < 0 || max <= 0)
        return -1;
    return clampi((int)lround(cur * 100.0 / max), 0, 100);
}

static void update_brightness(void) {
    int v = current_brightness();
    char t[32];
    if (v < 0) snprintf(t, sizeof t, "?");
    else snprintf(t, sizeof t, "%d%%", v);
    set_item(IT_BRIGHT, 3, 0, 0, t);
}

/* Writes straight to sysfs; the installer adds a udev rule that makes the
 * file writable for the "video" group. The floor keeps the screen lit. */
static int set_brightness(int percent) {
    percent = clampi(percent, 5, 100);
    const char *dir = backlight_dir();
    char p[300];
    snprintf(p, sizeof p, "%s/max_brightness", dir);
    int max = *dir ? read_int(p) : -1;
    if (max <= 0)
        return 0;
    snprintf(p, sizeof p, "%s/brightness", dir);
    int fd = open(p, O_WRONLY | O_TRUNC);
    int ok = 0;
    if (fd >= 0) {
        char v[32];
        int n = snprintf(v, sizeof v, "%d", (int)lround(max * percent / 100.0));
        ok = write(fd, v, (size_t)n) > 0;
        close(fd);
    }
    update_brightness();
    return ok;
}

static void update_wifi(void) {
    refresh_wifi_state();
    char text[96] = "";
    int arcs = 0, inactive = 1;
    if (!wifi_if[0]) {
        snprintf(text, sizeof text, "n/a");
    } else if (!wpa_ok) {
        snprintf(text, sizeof text, "!");
    } else if (connecting) {
        snprintf(text, sizeof text, "...");
        arcs = 1;
    } else if (cur_ssid_len > 0) {
        snprintf(text, sizeof text, "%s", cur_ssid);
        short_text(text, 18);
        if (!has_ip)
            strncat(text, " (no IP)", sizeof text - strlen(text) - 1);
        arcs = 3;
        inactive = 0;
    }
    set_item(IT_WIFI, 2, arcs, inactive, text);
}

/* ------------------------------------------------------------ panel window */

static void set_atom_prop(Window w, Atom prop, Atom *vals, int n) {
    XChangeProperty(dpy, w, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)vals, n);
}

static void set_title(Window w, const char *title) {
    XStoreName(dpy, w, title);
    XChangeProperty(dpy, w, A_NAME, A_UTF8, 8, PropModeReplace, (unsigned char *)title,
                    (int)strlen(title));
}

static void set_size_hints(Window w, int x, int y, int ww, int hh) {
    XSizeHints sh;
    memset(&sh, 0, sizeof sh);
    sh.flags = USPosition | PPosition | PSize | PMinSize | PMaxSize;
    sh.x = x; sh.y = y; sh.width = ww; sh.height = hh;
    sh.min_width = sh.max_width = ww;
    sh.min_height = sh.max_height = hh;
    XSetWMNormalHints(dpy, w, &sh);
}

static void draw_panel(void) {
    if (!panel_buf)
        return;
    fill(panel_buf, 0, 0, panel_w, panel_h, 0x222222);
    for (int i = 0; i < IT_COUNT; i++) {
        Item *it = &items[i];
        if (!it->visible)
            continue;
        unsigned bg = 0x222222;
        if (i == hover_item || i == active_item || i == kb_sel)
            bg = 0x444444;
        fill(panel_buf, it->x, 2, it->w, panel_h - 4, bg);
        Icon ic;
        ic.n = 0;
        switch (i) {
        case IT_USB: icon_usb(&ic); break;
        case IT_BRIGHT: icon_sun(&ic); break;
        case IT_SOUND: icon_sound(&ic, it->level); break;
        case IT_WIFI: icon_wifi(&ic, it->level, it->flag); break;
        case IT_BATT: icon_battery(&ic, it->level, it->flag); break;
        }
        put_icon(panel_buf, it->x + 7, (panel_h - 16) / 2, &ic, bg);
        if (it->text[0])
            draw_text(panel_buf, it->x + 7 + 16 + 4, panel_h / 2, it->text, 0xeeeeee);
    }
    XCopyArea(dpy, panel_buf, panel_win, gc, 0, 0, panel_w, panel_h, 0, 0);
}

/* Bottom-right corner of the screen, K_MARGIN px from the right and bottom
 * edges. The panel grows to the left when its text gets longer. */
/* The panel lives on the main (primary) monitor only. The monitor is found
 * with "xrandr --listmonitors" (x11-xserver-utils, installed by setup.sh):
 * the one marked with '*', otherwise the first one. Without xrandr, or on a
 * single screen, the whole X screen is used. */
static void update_monitor(void) {
    mon_x = mon_y = 0;
    mon_w = scr_w;
    mon_h = scr_h;
    char out[4096], err[128];
    const char *args[] = {"--listmonitors", NULL};
    if (run_cmd("xrandr", args, 2000, out, sizeof out, err, sizeof err) != 0)
        return;
    int found = 0;
    char *save = NULL;
    for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        char *p = colon + 1;
        while (*p == ' ')
            p++;
        int primary = 0;
        while (*p == '+' || *p == '*') {
            if (*p == '*')
                primary = 1;
            p++;
        }
        char name[64];
        int w, h, x, y;
        if (sscanf(p, "%63s %d/%*d x%d/%*d+%d+%d", name, &w, &h, &x, &y) != 5 &&
            sscanf(p, "%63s %d/%*dx%d/%*d+%d+%d", name, &w, &h, &x, &y) != 5)
            continue;
        if (w <= 0 || h <= 0)
            continue;
        if (!found || primary) {
            mon_x = x; mon_y = y; mon_w = w; mon_h = h;
            found = 1;
        }
        if (primary)
            break;
    }
}

static void relayout(void) {
    if (!panel_win)
        return;
    int ih = (font_h > 16 ? font_h : 16) + 8;
    int x = 5, count = 0;
    for (int i = 0; i < IT_COUNT; i++) {
        Item *it = &items[i];
        if (!it->visible)
            continue;
        if (count++)
            x += 4;
        it->x = x;
        it->w = 7 + 16 + (it->text[0] ? 4 + text_w(it->text) : 0) + 7;
        x += it->w;
    }
    int w = x + 5, h = ih + 4;
    int nx = mon_x + mon_w - w - K_MARGIN, ny = mon_y + mon_h - h - K_MARGIN;
    if (w != panel_w || h != panel_h || nx != panel_x || ny != panel_y) {
        panel_w = w; panel_h = h; panel_x = nx; panel_y = ny;
        if (panel_buf)
            XFreePixmap(dpy, panel_buf);
        panel_buf = XCreatePixmap(dpy, panel_win, (unsigned)w, (unsigned)h, (unsigned)depth);
        set_size_hints(panel_win, nx, ny, w, h);
        XMoveResizeWindow(dpy, panel_win, nx, ny, (unsigned)w, (unsigned)h);
    }
    draw_panel();
}

static void create_panel(void) {
    XSetWindowAttributes at;
    at.background_pixel = pix(0x222222);
    at.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | EnterWindowMask |
                    LeaveWindowMask | PointerMotionMask | StructureNotifyMask | KeyPressMask;
    panel_win = XCreateWindow(dpy, root, 0, 0, 100, 28, 0, depth, InputOutput, vis,
                              CWBackPixel | CWEventMask, &at);
    set_title(panel_win, "xpanel");
    XClassHint ch = {(char *)"xpanel", (char *)"Xpanel"};
    XSetClassHint(dpy, panel_win, &ch);
    XWMHints wmh;
    memset(&wmh, 0, sizeof wmh);
    wmh.flags = InputHint;
    wmh.input = False; /* never takes the keyboard focus */
    XSetWMHints(dpy, panel_win, &wmh);
    /* A splash-type window at the very bottom of the stack: Openbox leaves it
     * out of Alt-Tab, and every normal window (even a full-screen one) covers
     * it instead of the panel covering them. */
    Atom type[1] = {A_TYPE_SPLASH};
    set_atom_prop(panel_win, A_TYPE, type, 1);
    Atom state[4] = {A_BELOW, A_SKIP_TB, A_SKIP_PG, A_STICKY};
    set_atom_prop(panel_win, A_STATE, state, 4);
    long all = -1;
    XChangeProperty(dpy, panel_win, A_DESKTOP, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&all, 1);
    /* no decorations, in case the window manager asks Motif hints */
    Atom motif = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
    long mw[5] = {2, 0, 0, 0, 0};
    XChangeProperty(dpy, panel_win, motif, motif, 32, PropModeReplace, (unsigned char *)mw, 5);
    relayout();
    XMapWindow(dpy, panel_win);
}

/* Actual position of the panel on the screen (the window manager decides). */
static void panel_geometry(int *x, int *y, int *w, int *h) {
    int rx = panel_x, ry = panel_y;
    Window child;
    XTranslateCoordinates(dpy, panel_win, root, 0, 0, &rx, &ry, &child);
    *x = rx; *y = ry; *w = panel_w; *h = panel_h;
}

/* ------------------------------------------------------------------ popup */

enum { P_NONE, P_WIFI, P_SLIDER, P_USB, P_POWER };
typedef struct {
    char text[200];
    int enabled, sep, keep_open, act, arg;
    int y, h;
} MItem;

static struct {
    int kind;
    Window win;
    Pixmap buf;
    int x, y, w, h;
    MItem it[40];
    int n, hover, press;
    /* slider */
    int which; /* 0 volume, 1 brightness */
    int sl_x0, val, vmin, vmax, dragging, dirty;
    long last_apply;
    char label[24];
} pop;

#define SLIDER_W 150

static int item_h(void) { return font_h + 12; }

static void popup_geometry(void) {
    int px, py, pw, ph;
    panel_geometry(&px, &py, &pw, &ph);
    int right = mon_x + mon_w - K_MARGIN;
    pop.y = py - K_MARGIN - pop.h;
    if (pop.y < mon_y)
        pop.y = mon_y;
    if (pop.kind == P_WIFI) {
        pop.x = right - pop.w;
    } else {
        pop.x = items[active_item].x + px;
        if (pop.x + pop.w > right)
            pop.x = right - pop.w;
    }
    if (pop.x < mon_x + K_MARGIN)
        pop.x = mon_x + K_MARGIN;
}

static void popup_apply_size(void) {
    popup_geometry();
    if (pop.buf)
        XFreePixmap(dpy, pop.buf);
    pop.buf = XCreatePixmap(dpy, pop.win, (unsigned)pop.w, (unsigned)pop.h, (unsigned)depth);
    XMoveResizeWindow(dpy, pop.win, pop.x, pop.y, (unsigned)pop.w, (unsigned)pop.h);
}

static void draw_popup(void) {
    if (pop.kind == P_NONE || !pop.buf)
        return;
    fill(pop.buf, 0, 0, pop.w, pop.h, 0x252525);
    frame(pop.buf, 0, 0, pop.w, pop.h, 0x555555);
    if (pop.kind != P_SLIDER) {
        for (int i = 0; i < pop.n; i++) {
            MItem *m = &pop.it[i];
            if (m->sep) {
                fill(pop.buf, 7, m->y + 3, pop.w - 14, 1, 0x555555);
                continue;
            }
            if (i == pop.hover && m->enabled) {
                fill(pop.buf, 2, m->y, pop.w - 4, m->h, 0x444444);
                frame(pop.buf, 2, m->y, pop.w - 4, m->h, 0x888888);
            }
            draw_text(pop.buf, 15, m->y + m->h / 2, m->text, m->enabled ? 0xeeeeee : 0x999999);
        }
    } else {
        int cy = pop.h / 2;
        draw_text(pop.buf, 11, cy, pop.label, 0xeeeeee);
        int x0 = pop.sl_x0;
        fill(pop.buf, x0, cy - 1, SLIDER_W, 2, 0x555555);
        int span = SLIDER_W - 5;
        int hx = x0 + (pop.vmax > pop.vmin ? span * (pop.val - pop.vmin) / (pop.vmax - pop.vmin) : 0);
        fill(pop.buf, hx, cy - 2, 5, 4, 0xdddddd);
    }
    XCopyArea(dpy, pop.buf, pop.win, gc, 0, 0, (unsigned)pop.w, (unsigned)pop.h, 0, 0);
}

static void kb_grab(void) {
    if (XGrabKeyboard(dpy, panel_win, False, GrabModeAsync, GrabModeAsync, CurrentTime) ==
        GrabSuccess)
        kb_grabbed = 1;
}

static void kb_begin(void) {
    kb_sel = -1;
    for (int i = IT_COUNT - 1; i >= 0 && kb_sel < 0; i--)
        if (items[i].visible)
            kb_sel = i;
    kb_grabbed = 0;
    kb_t_try = now_ms();
    kb_t_idle = kb_t_try + KB_IDLE_MS;
    kb_grab();
    draw_panel();
}

static void kb_end(void) {
    if (kb_sel < 0)
        return;
    kb_sel = -1;
    if (kb_grabbed)
        XUngrabKeyboard(dpy, CurrentTime);
    kb_grabbed = 0;
    kb_t_idle = 0;
    draw_panel();
}

static void popup_close(void) {
    if (pop.kind == P_NONE)
        return;
    XUngrabPointer(dpy, CurrentTime);
    XUngrabKeyboard(dpy, CurrentTime);
    XDestroyWindow(dpy, pop.win);
    if (pop.buf)
        XFreePixmap(dpy, pop.buf);
    pop.buf = 0;
    pop.win = 0;
    if (pop.kind == P_SLIDER && pop.dirty) {
        /* the last value is always applied */
        if (pop.which == 0) set_volume(pop.val);
        else set_brightness(pop.val);
        pop.dirty = 0;
    }
    pop.kind = P_NONE;
    active_item = -1;
    if (kb_sel >= 0) {
        kb_grab(); /* back to keyboard control of the panel */
        kb_t_idle = now_ms() + KB_IDLE_MS;
    }
    draw_panel();
    XFlush(dpy);
}

static int popup_open_window(void) {
    XSetWindowAttributes at;
    at.override_redirect = True;
    at.background_pixel = pix(0x252525);
    at.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                    KeyPressMask;
    pop.win = XCreateWindow(dpy, root, pop.x, pop.y, (unsigned)pop.w, (unsigned)pop.h, 0, depth,
                            InputOutput, vis, CWOverrideRedirect | CWBackPixel | CWEventMask, &at);
    pop.buf = XCreatePixmap(dpy, pop.win, (unsigned)pop.w, (unsigned)pop.h, (unsigned)depth);
    XMapRaised(dpy, pop.win);
    XSync(dpy, False);
    int ok = 0;
    for (int i = 0; i < 10 && !ok; i++) {
        if (XGrabPointer(dpy, pop.win, False,
                         ButtonPressMask | ButtonReleaseMask | PointerMotionMask, GrabModeAsync,
                         GrabModeAsync, None, None, CurrentTime) == GrabSuccess)
            ok = 1;
        else
            usleep(10000);
    }
    if (!ok) {
        XDestroyWindow(dpy, pop.win);
        XFreePixmap(dpy, pop.buf);
        pop.buf = 0;
        pop.kind = P_NONE;
        active_item = -1;
        return 0;
    }
    XGrabKeyboard(dpy, pop.win, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    return 1;
}

static void open_slider(int which, int item) {
    memset(&pop, 0, sizeof pop);
    pop.kind = P_SLIDER;
    pop.which = which;
    active_item = item;
    int lw;
    if (which == 0) {
        snprintf(pop.label, sizeof pop.label, "Volume");
        lw = text_w("Volume");
        pop.vmin = 0;
        pop.vmax = 100;
        pop.val = clampi(current_volume(), 0, 100);
    } else {
        snprintf(pop.label, sizeof pop.label, "Brightness");
        lw = text_w("Brightness");
        if (text_w("No access") > lw)
            lw = text_w("No access");
        pop.vmin = 5;
        pop.vmax = 100;
        pop.val = clampi(current_brightness(), 5, 100);
    }
    pop.sl_x0 = 1 + 10 + lw + 8;
    pop.w = pop.sl_x0 + SLIDER_W + 10 + 1;
    pop.h = 2 + 8 + 16 + 8;
    popup_geometry();
    if (!popup_open_window())
        return;
    draw_panel();
    draw_popup();
}

static void slider_set_from_x(int x) {
    int span = SLIDER_W - 5;
    int v = pop.vmin + (int)lround((double)(x - pop.sl_x0 - 2) * (pop.vmax - pop.vmin) / span);
    v = clampi(v, pop.vmin, pop.vmax);
    if (v == pop.val)
        return;
    pop.val = v;
    pop.dirty = 1;
    draw_popup();
}

/* Applies the slider value, at most every 60 ms while dragging. */
static void slider_apply(void) {
    if (pop.kind != P_SLIDER || !pop.dirty)
        return;
    if (now_ms() - pop.last_apply < 60)
        return;
    pop.last_apply = now_ms();
    pop.dirty = 0;
    if (pop.which == 0) {
        set_volume(pop.val);
        update_sound();
    } else {
        int ok = set_brightness(pop.val);
        snprintf(pop.label, sizeof pop.label, "%s", ok ? "Brightness" : "No access");
        draw_popup();
    }
}

/* ------------------------------------------------------------- Wi-Fi menu */

static void add_item(const char *text, int enabled, int keep_open, int act, int arg) {
    if (pop.n >= 40)
        return;
    MItem *m = &pop.it[pop.n++];
    memset(m, 0, sizeof *m);
    snprintf(m->text, sizeof m->text, "%s", text);
    m->enabled = enabled;
    m->keep_open = keep_open;
    m->act = act;
    m->arg = arg;
}
static void add_sep(void) {
    if (pop.n >= 40)
        return;
    MItem *m = &pop.it[pop.n++];
    memset(m, 0, sizeof *m);
    m->sep = 1;
}

static int parse_scan(const char *results, Network *out, int max) {
    Network all[64];
    int n = 0;
    char *copy = strdup(results);
    if (!copy)
        return 0;
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line && n < 64; line = strtok_r(NULL, "\n", &save)) {
        /* bssid <TAB> frequency <TAB> signal <TAB> flags <TAB> ssid */
        char *f[5];
        int nf = 0;
        char *p = line;
        while (nf < 5) {
            f[nf++] = p;
            char *t = strchr(p, '\t');
            if (!t)
                break;
            *t = 0;
            p = t + 1;
        }
        if (nf < 5)
            continue;
        Network net;
        memset(&net, 0, sizeof net);
        unescape_ssid(f[4], net.ssid, sizeof net.ssid, &net.ssid_len);
        int hidden = 1;
        for (int i = 0; i < net.ssid_len; i++)
            if (net.ssid[i])
                hidden = 0;
        if (net.ssid_len == 0 || hidden)
            continue;
        net.signal = atoi(f[2]);
        snprintf(net.flags, sizeof net.flags, "%s", f[3]);
        int eap = strstr(net.flags, "EAP") != NULL;
        int sae = strstr(net.flags, "SAE") != NULL;
        int psk = strstr(net.flags, "PSK") != NULL;
        int wep = strstr(net.flags, "WEP") != NULL;
        int wpaf = strstr(net.flags, "WPA") || strstr(net.flags, "RSN");
        net.secured = wpaf || wep;
        if (eap) snprintf(net.unsupported, sizeof net.unsupported, "802.1X");
        else if (wep) snprintf(net.unsupported, sizeof net.unsupported, "WEP");
        else if (strstr(net.flags, "OWE")) snprintf(net.unsupported, sizeof net.unsupported, "OWE");
        else if (wpaf && !psk)
            snprintf(net.unsupported, sizeof net.unsupported, "%s", sae ? "WPA3" : "this security type");
        int dup = -1;
        for (int i = 0; i < n; i++)
            if (all[i].ssid_len == net.ssid_len && !memcmp(all[i].ssid, net.ssid, (size_t)net.ssid_len))
                dup = i;
        if (dup < 0)
            all[n++] = net;
        else if (net.signal > all[dup].signal)
            all[dup] = net;
    }
    free(copy);
    for (int i = 1; i < n; i++) { /* insertion sort, strongest first */
        Network t = all[i];
        int j = i - 1;
        while (j >= 0 && all[j].signal < t.signal) {
            all[j + 1] = all[j];
            j--;
        }
        all[j + 1] = t;
    }
    if (n > max)
        n = max;
    memcpy(out, all, sizeof(Network) * (size_t)n);
    return n;
}

static void start_scan(void);
static void menu_layout(void) {
    int y = 1, wmax = 80;
    for (int i = 0; i < pop.n; i++) {
        MItem *m = &pop.it[i];
        m->y = y;
        m->h = m->sep ? 7 : item_h();
        y += m->h;
        if (!m->sep) {
            int w = text_w(m->text) + 28 + 2;
            if (w > wmax)
                wmax = w;
        }
    }
    pop.w = wmax;
    pop.h = y + 1;
}

/* Builds the one Wi-Fi menu: status line, "Scan for networks", then the
 * networks found by the last scan. */
static void rebuild_wifi_menu(void) {
    int open = pop.kind == P_WIFI && pop.win;
    pop.n = 0;
    pop.hover = -1;
    char t[300];
    if (!wifi_if[0]) {
        add_item("Wireless interface not found", 0, 0, ACT_NONE, 0);
    } else if (!wpa_ok) {
        add_item("wpa_supplicant is not reachable", 0, 0, ACT_NONE, 0);
        if (strstr(wpa_error, "not found"))
            snprintf(t, sizeof t, "wpa_cli is missing (package wpasupplicant)");
        else if (strstr(wpa_error, "Permission denied"))
            snprintf(t, sizeof t, "No access: the user must be in group netdev");
        else if (strstr(wpa_error, "No such file"))
            snprintf(t, sizeof t, "wpa_supplicant is not running for this interface");
        else {
            snprintf(t, sizeof t, "%s", wpa_error);
            char *nl = strchr(t, '\n');
            if (nl) *nl = 0;
            short_text(t, 60);
        }
        if (t[0])
            add_item(t, 0, 0, ACT_NONE, 0);
        add_sep();
        add_item("Retry", 1, 1, ACT_RETRY, 0);
    } else {
        if (connecting) add_item("Connecting...", 0, 0, ACT_NONE, 0);
        else if (cur_ssid_len > 0) {
            snprintf(t, sizeof t, "Connected: %s", cur_ssid);
            add_item(t, 0, 0, ACT_NONE, 0);
        } else add_item("Not connected", 0, 0, ACT_NONE, 0);
        add_item(scanning ? "Scanning..." : "Scan for networks", !scanning && !connecting, 1,
                 ACT_SCAN, 0);
        if (scan_error[0])
            add_item(scan_error, 0, 0, ACT_NONE, 0);
        add_sep();
        menu_nnets = parse_scan(last_scan, menu_nets, K_MAX_NETWORKS);
        if (menu_nnets == 0)
            add_item(scanning ? "Searching..." : "(No networks found)", 0, 0, ACT_NONE, 0);
        for (int i = 0; i < menu_nnets; i++) {
            Network *n = &menu_nets[i];
            char label[300];
            snprintf(label, sizeof label, "%s  %d dBm", n->ssid, n->signal);
            if (n->ssid_len == cur_ssid_len && !memcmp(n->ssid, cur_ssid, (size_t)cur_ssid_len))
                strncat(label, "  [connected]", sizeof label - strlen(label) - 1);
            else if (n->unsupported[0]) {
                strncat(label, "  [", sizeof label - strlen(label) - 1);
                strncat(label, n->unsupported, sizeof label - strlen(label) - 1);
                strncat(label, ": not supported]", sizeof label - strlen(label) - 1);
            } else if (n->secured)
                strncat(label, "  [locked]", sizeof label - strlen(label) - 1);
            add_item(label, !n->unsupported[0] && !connecting, 0, ACT_CONNECT, i);
        }
    }
    menu_layout();
    if (open) {
        popup_apply_size();
        draw_popup();
    }
}

static void start_scan(void) {
    if (!wpa_ok || scanning)
        return;
    scan_error[0] = 0;
    snprintf(scan_baseline, sizeof scan_baseline, "%s", last_scan);
    char r[128];
    wpa(r, sizeof r, "scan", (char *)NULL);
    if (strcmp(r, "OK") != 0 && !strstr(r, "BUSY")) {
        /* FAIL: for example the interface is down or a scan was rejected */
        snprintf(scan_error, sizeof scan_error, "Scan failed%s%s", r[0] ? ": " : "", r);
        if (pop.kind == P_WIFI)
            rebuild_wifi_menu();
        return;
    }
    scanning = 1;
    scan_ticks = 0;
    scan_active = 1;
    t_scan = now_ms() + 1200;
    if (pop.kind == P_WIFI)
        rebuild_wifi_menu();
}

/* wpa_supplicant has no "scan finished" reply for a one-shot command, so the
 * results are polled. The scan counts as finished when the list has changed,
 * or after about 7 seconds. */
static void poll_scan(void) {
    ++scan_ticks;
    static char r[BUFSZ];
    wpa(r, sizeof r, "scan_results", (char *)NULL);
    int changed = r[0] && strcmp(r, last_scan) != 0;
    if (changed)
        snprintf(last_scan, sizeof last_scan, "%s", r);
    int done = (r[0] && strcmp(r, scan_baseline) != 0 && scan_ticks >= 2) || scan_ticks >= 6;
    if (done) {
        scanning = 0;
        scan_active = 0;
    } else {
        t_scan = now_ms() + 1200;
    }
    if ((changed || done) && pop.kind == P_WIFI)
        rebuild_wifi_menu();
}

static void show_wifi_menu(void) {
    refresh_wifi_state();
    update_wifi();
    scan_error[0] = 0;
    if (wpa_ok)
        wpa(last_scan, sizeof last_scan, "scan_results", (char *)NULL);
    else
        last_scan[0] = 0;
    snprintf(scan_baseline, sizeof scan_baseline, "%s", last_scan);
    scanning = 0;
    scan_active = 0;
    if (wpa_ok && !connecting)
        start_scan();
    memset(&pop, 0, sizeof pop);
    pop.kind = P_WIFI;
    active_item = IT_WIFI;
    pop.hover = -1;
    rebuild_wifi_menu();
    popup_geometry();
    if (!popup_open_window())
        return;
    draw_panel();
    draw_popup();
}

/* ----------------------------------------------------------------- dialog */

static struct {
    Window win;
    Pixmap buf;
    XIC ic;
    int w, h, result, hover, has_input;
    char title[64];
    char lines[10][160];
    int nlines;
    char input[200];
    int ok_x, ok_w, cancel_x, cancel_w, btn_y, btn_h, entry_y, entry_h, entry_x, entry_w;
} dlg;

static void wrap_text(const char *text, int maxw) {
    dlg.nlines = 0;
    char word[160];
    char line[160] = "";
    const char *p = text;
    while (*p && dlg.nlines < 10) {
        int n = 0;
        while (*p && *p != ' ' && n < 150)
            word[n++] = *p++;
        word[n] = 0;
        while (*p == ' ')
            p++;
        char test[320];
        snprintf(test, sizeof test, "%s%s%s", line, line[0] ? " " : "", word);
        if (line[0] && text_w(test) > maxw) {
            snprintf(dlg.lines[dlg.nlines++], sizeof dlg.lines[0], "%s", line);
            snprintf(line, sizeof line, "%s", word);
        } else {
            snprintf(line, sizeof line, "%s", test);
        }
    }
    if (line[0] && dlg.nlines < 10)
        snprintf(dlg.lines[dlg.nlines++], sizeof dlg.lines[0], "%s", line);
}

static void draw_button(int x, int w, int is_ok, int hovered, const char *label) {
    fill(dlg.buf, x, dlg.btn_y, w, dlg.btn_h, hovered ? 0x444444 : 0x222222);
    Icon ic;
    ic.n = 0;
    if (is_ok) icon_check(&ic); else icon_cross(&ic);
    put_icon(dlg.buf, x + 10, dlg.btn_y + (dlg.btn_h - 16) / 2, &ic, hovered ? 0x444444 : 0x222222);
    draw_text(dlg.buf, x + 10 + 16 + 6, dlg.btn_y + dlg.btn_h / 2, label, 0xeeeeee);
}

static void draw_dialog(void) {
    if (!dlg.buf)
        return;
    fill(dlg.buf, 0, 0, dlg.w, dlg.h, 0x222222);
    int lh = font_h + 4;
    for (int i = 0; i < dlg.nlines; i++)
        draw_text(dlg.buf, 12, 12 + lh / 2 + i * lh, dlg.lines[i], 0xeeeeee);
    if (dlg.has_input == 1) {
        fill(dlg.buf, dlg.entry_x, dlg.entry_y, dlg.entry_w, dlg.entry_h, 0x1a1a1a);
        frame(dlg.buf, dlg.entry_x, dlg.entry_y, dlg.entry_w, dlg.entry_h, 0xffffff);
        int nchars = 0;
        const unsigned char *p = (const unsigned char *)dlg.input;
        while (*p) { u8next(&p); nchars++; }
        int maxdots = (dlg.entry_w - 16) / 9;
        int first = nchars > maxdots ? nchars - maxdots : 0;
        int cx = dlg.entry_x + 8;
        for (int i = first; i < nchars; i++) {
            XSetForeground(dpy, gc, pix(0xeeeeee));
            XFillArc(dpy, dlg.buf, gc, cx, dlg.entry_y + dlg.entry_h / 2 - 3, 6, 6, 0, 360 * 64);
            cx += 9;
        }
        fill(dlg.buf, cx, dlg.entry_y + 5, 1, dlg.entry_h - 10, 0xeeeeee);
    }
    draw_button(dlg.ok_x, dlg.ok_w, 1, dlg.hover == 1, "Enter");
    if (dlg.has_input)
        draw_button(dlg.cancel_x, dlg.cancel_w, 0, dlg.hover == 2, "Escape");
    XCopyArea(dpy, dlg.buf, dlg.win, gc, 0, 0, (unsigned)dlg.w, (unsigned)dlg.h, 0, 0);
}

static void dialog_key(XKeyEvent *ke) {
    char buf[64];
    KeySym ks = NoSymbol;
    int n = 0;
    Status st;
    if (dlg.ic)
        n = Xutf8LookupString(dlg.ic, ke, buf, sizeof buf - 1, &ks, &st);
    else
        n = XLookupString(ke, buf, sizeof buf - 1, &ks, NULL);
    if (ks == XK_Return || ks == XK_KP_Enter) {
        dlg.result = 1;
        return;
    }
    if (ks == XK_Escape) {
        dlg.result = 2;
        return;
    }
    if (dlg.has_input != 1)
        return;
    if (ks == XK_BackSpace) {
        u8_backspace(dlg.input);
        draw_dialog();
        return;
    }
    if (n > 0 && !(ke->state & (ControlMask | Mod1Mask))) {
        buf[n] = 0;
        if ((unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f &&
            strlen(dlg.input) + (size_t)n < sizeof dlg.input - 1) {
            strcat(dlg.input, buf);
            draw_dialog();
        }
    }
}

static int dlg_hit(int x, int y) {
    if (y >= dlg.btn_y && y < dlg.btn_y + dlg.btn_h) {
        if (x >= dlg.ok_x && x < dlg.ok_x + dlg.ok_w)
            return 1;
        if (dlg.has_input && x >= dlg.cancel_x && x < dlg.cancel_x + dlg.cancel_w)
            return 2;
    }
    return 0;
}

static void dialog_event(XEvent *ev) {
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            draw_dialog();
        break;
    case KeyPress:
        dialog_key(&ev->xkey);
        break;
    case MotionNotify: {
        int h = dlg_hit(ev->xmotion.x, ev->xmotion.y);
        if (h != dlg.hover) {
            dlg.hover = h;
            draw_dialog();
        }
        break;
    }
    case LeaveNotify:
        if (dlg.hover) {
            dlg.hover = 0;
            draw_dialog();
        }
        break;
    case ButtonRelease:
        if (ev->xbutton.button == Button1) {
            int h = dlg_hit(ev->xbutton.x, ev->xbutton.y);
            if (h == 1) dlg.result = 1;
            else if (h == 2) dlg.result = 2;
        }
        break;
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == A_DELETE)
            dlg.result = 2;
        break;
    }
}

/* has_input: 0 = message with OK, 1 = password entry with OK/Cancel,
 * 2 = question with OK/Cancel (no entry).
 * Shows a dialog above all windows and waits for it. With has_input 1 it asks
 * for a password. Returns 1 for OK. */
static int run_dialog(const char *title, const char *text, int has_input, char *input, size_t isz) {
    memset(&dlg, 0, sizeof dlg);
    dlg.has_input = has_input;
    snprintf(dlg.title, sizeof dlg.title, "%s", title);
    wrap_text(text, 340);
    int tw = 0;
    for (int i = 0; i < dlg.nlines; i++) {
        int w = text_w(dlg.lines[i]);
        if (w > tw) tw = w;
    }
    dlg.btn_h = 26;
    int ok_label_w = text_w("Enter"), cancel_label_w = text_w("Escape");
    dlg.ok_w = 10 + 16 + 6 + ok_label_w + 10;
    dlg.cancel_w = 10 + 16 + 6 + cancel_label_w + 10;
    int btn_total = dlg.ok_w + (has_input ? 8 + dlg.cancel_w : 0);
    int content_w = tw > (has_input == 1 ? 240 : 120) ? tw : (has_input == 1 ? 240 : 120);
    if (btn_total > content_w)
        content_w = btn_total;
    dlg.w = content_w + 24;
    int lh = font_h + 4;
    int y = dlg.nlines ? 12 + lh * dlg.nlines + 8 : 12;
    if (has_input == 1) {
        dlg.entry_x = 12; dlg.entry_w = content_w; dlg.entry_y = y; dlg.entry_h = 26;
        y += dlg.entry_h + 12;
    }
    dlg.btn_y = y;
    dlg.h = y + dlg.btn_h + 12;
    /* the buttons are always centred in the window */
    dlg.ok_x = (dlg.w - btn_total) / 2;
    dlg.cancel_x = dlg.ok_x + dlg.ok_w + 8;

    int x = mon_x + (mon_w - dlg.w) / 2, yy = mon_y + (mon_h - dlg.h) / 2;
    XSetWindowAttributes at;
    at.background_pixel = pix(0x222222);
    at.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
                    PointerMotionMask | LeaveWindowMask | StructureNotifyMask | FocusChangeMask;
    dlg.win = XCreateWindow(dpy, root, x, yy, (unsigned)dlg.w, (unsigned)dlg.h, 0, depth,
                            InputOutput, vis, CWBackPixel | CWEventMask, &at);
    set_title(dlg.win, title);
    XClassHint ch = {(char *)"xpanel-dialog", (char *)"Xpanel"};
    XSetClassHint(dpy, dlg.win, &ch);
    XWMHints wmh;
    memset(&wmh, 0, sizeof wmh);
    wmh.flags = InputHint;
    wmh.input = True;
    XSetWMHints(dpy, dlg.win, &wmh);
    set_size_hints(dlg.win, x, yy, dlg.w, dlg.h);
    /* A normal dialog window that stays above the others (it is deliberately
     * not transient for the panel, which lies at the bottom of the stack). */
    Atom type[1] = {A_TYPE_DIALOG};
    set_atom_prop(dlg.win, A_TYPE, type, 1);
    Atom state[1] = {A_ABOVE};
    set_atom_prop(dlg.win, A_STATE, state, 1);
    Atom protos[1] = {A_DELETE};
    XChangeProperty(dpy, dlg.win, A_PROTOCOLS, XA_ATOM, 32, PropModeReplace, (unsigned char *)protos, 1);
    if (xim)
        dlg.ic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                           XNClientWindow, dlg.win, XNFocusWindow, dlg.win, (char *)NULL);
    dlg.buf = XCreatePixmap(dpy, dlg.win, (unsigned)dlg.w, (unsigned)dlg.h, (unsigned)depth);
    XMapRaised(dpy, dlg.win);
    XFlush(dpy);

    dialog_open = 1;
    busy++;
    while (!dlg.result && !quit_flag)
        main_iter(100);
    busy--;
    dialog_open = 0;
    if (has_input == 1 && dlg.result == 1 && input)
        snprintf(input, isz, "%s", dlg.input);
    int res = dlg.result == 1;
    memset(dlg.input, 0, sizeof dlg.input);
    if (dlg.ic)
        XDestroyIC(dlg.ic);
    XFreePixmap(dpy, dlg.buf);
    XDestroyWindow(dpy, dlg.win);
    dlg.win = 0;
    dlg.buf = 0;
    XFlush(dpy);
    return res;
}

static void show_message(const char *text) {
    run_dialog("xpanel", text, 0, NULL, 0);
}


/* ------------------------------------------------------------- USB drives */

/* A flash drive is any block device mounted below /media (that is where the
 * udev rule from setup.sh mounts them). */
#define MOUNTS_PATH "/proc/mounts"
#define MOUNTINFO_PATH "/proc/self/mountinfo"
#define USB_MAX 8
typedef struct {
    char mp[256];
    char name[96];
    char dev[64];
    char fs[24];
} UsbDrive;
static UsbDrive usb[USB_MAX];
static int usb_n;
static int mounts_fd = -1;
static pid_t eject_pid;
static int eject_fd = -1;
static long t_eject, eject_started;
static char eject_name[96];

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

static int scan_usb(UsbDrive *out, int max) {
    FILE *f = fopen(MOUNTS_PATH, "r");
    if (!f)
        return 0;
    char line[1024];
    int n = 0;
    while (n < max && fgets(line, sizeof line, f)) {
        char dev[256], mp[256], fs[64];
        if (sscanf(line, "%255s %255s %63s", dev, mp, fs) != 3)
            continue;
        unescape_mount(mp);
        if (strncmp(dev, "/dev/", 5) != 0 || strncmp(mp, "/media/", 7) != 0 || !mp[7] ||
            strchr(mp + 7, '/'))
            continue;
        UsbDrive *d = &out[n++];
        snprintf(d->mp, sizeof d->mp, "%s", mp);
        snprintf(d->name, sizeof d->name, "%s", mp + 7);
        snprintf(d->dev, sizeof d->dev, "%s", dev);
        snprintf(d->fs, sizeof d->fs, "%s", fs);
    }
    fclose(f);
    return n;
}

static void rebuild_usb_menu(void) {
    int open = pop.kind == P_USB && pop.win;
    pop.n = 0;
    pop.hover = -1;
    for (int i = 0; i < usb_n; i++) {
        char t[300];
        if (i)
            add_sep();
        snprintf(t, sizeof t, "%s  (%s, %s)", usb[i].name, usb[i].dev + 5, usb[i].fs);
        add_item(t, 0, 0, ACT_NONE, 0);
        add_item("Open", 1, 0, ACT_OPEN, i);
        add_item(eject_pid > 0 ? "Ejecting..." : "Eject", eject_pid <= 0, 0, ACT_EJECT, i);
    }
    menu_layout();
    if (open) {
        popup_apply_size();
        draw_popup();
    }
}

/* Re-reads the list of mounted drives and updates the panel item (shown only
 * while a drive is mounted or being ejected). */
static void update_usb(void) {
    UsbDrive now_list[USB_MAX];
    int n = scan_usb(now_list, USB_MAX);
    int changed = n != usb_n;
    for (int i = 0; !changed && i < n; i++)
        if (strcmp(now_list[i].mp, usb[i].mp) != 0 || strcmp(now_list[i].dev, usb[i].dev) != 0)
            changed = 1;
    memcpy(usb, now_list, sizeof(UsbDrive) * (size_t)n);
    usb_n = n;
    int want = n > 0 || eject_pid > 0;
    if (items[IT_USB].visible != want) {
        items[IT_USB].visible = want;
        relayout();
    }
    if (want) {
        char t[96];
        if (eject_pid > 0) {
            snprintf(t, sizeof t, "Ejecting...");
        } else {
            char nm[96];
            snprintf(nm, sizeof nm, "%s", usb[0].name);
            short_text(nm, 14);
            if (n > 1) snprintf(t, sizeof t, "%s +%d", nm, n - 1);
            else snprintf(t, sizeof t, "%s", nm);
        }
        set_item(IT_USB, 4, 0, 0, t);
    }
    if (changed && pop.kind == P_USB) {
        if (n == 0) popup_close();
        else rebuild_usb_menu();
    }
}

/* Power menu in the right corner: Quit = shut down, Reboot. */
static void show_power_menu(void) {
    memset(&pop, 0, sizeof pop);
    pop.kind = P_POWER;
    active_item = IT_BATT;
    pop.hover = -1;
    add_item("Quit", 1, 0, ACT_POWEROFF, 0);
    add_item("Reboot", 1, 0, ACT_REBOOT, 0);
    menu_layout();
    popup_geometry();
    if (!popup_open_window())
        return;
    draw_panel();
    draw_popup();
}

/* Asks for confirmation (like the old Openbox menu did), then runs
 * "systemctl poweroff" / "systemctl reboot" as the normal user, without sudo. */
static void do_power(const char *what) {
    int reboot = !strcmp(what, "reboot");
    if (!run_dialog(reboot ? "Reboot" : "Quit", "", 2, NULL, 0))
        return;
    char out[400], err[400];
    const char *args[] = {what, NULL};
    int rc = run_cmd("systemctl", args, 20000, out, sizeof out, err, sizeof err);
    if (rc != 0) {
        char t[900];
        trim(out);
        trim(err);
        snprintf(t, sizeof t, "Cannot %s the computer%s%s", reboot ? "reboot" : "shut down",
                 (err[0] || out[0]) ? ": " : ".", err[0] ? err : out);
        show_message(t);
    }
}

static void show_usb_menu(void) {
    update_usb();
    if (usb_n == 0)
        return;
    memset(&pop, 0, sizeof pop);
    pop.kind = P_USB;
    active_item = IT_USB;
    pop.hover = -1;
    rebuild_usb_menu();
    popup_geometry();
    if (!popup_open_window())
        return;
    draw_panel();
    draw_popup();
}

/* Starts a program that outlives us and is not our child (double fork), so it
 * leaves no zombie behind. */
static int spawn_detached(const char *prog, const char *arg) {
    const char *exe = find_tool(prog);
    if (!exe)
        return 0;
    char path[512];
    snprintf(path, sizeof path, "%s", exe);
    pid_t p = fork();
    if (p < 0)
        return 0;
    if (p == 0) {
        setsid();
        if (fork() != 0)
            _exit(0);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
        }
        if (arg && chdir(arg) != 0) {}
        execl(path, path, arg, (char *)NULL);
        _exit(127);
    }
    int st;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) {}
    return 1;
}

static void open_drive(const char *mp) {
    const char *fm = "xfiles"; /* our file manager */
    if (!spawn_detached(fm, mp)) {
        char t[200];
        snprintf(t, sizeof t, "Cannot start the file manager \"%s\".", fm);
        show_message(t);
    }
}

/* Unmounting needs root: the helper /usr/local/sbin/usb-eject (installed by
 * setup.sh, allowed in sudoers for this user) does it. It can take a while
 * (data is written out), so it runs in the background and is polled. */
static void start_eject(const char *mp) {
    if (eject_pid > 0)
        return;
    const char *sudo = find_tool("sudo");
    if (!sudo) {
        show_message("Cannot eject: sudo is not installed.");
        return;
    }
    char sudo_path[512];
    snprintf(sudo_path, sizeof sudo_path, "%s", sudo);
    for (int i = 0; i < usb_n; i++)
        if (!strcmp(usb[i].mp, mp))
            snprintf(eject_name, sizeof eject_name, "%s", usb[i].name);
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0)
        return;
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        dup2(p[1], 1);
        dup2(p[1], 2);
        execl(sudo_path, sudo_path, "-n", "/usr/local/sbin/usb-eject", mp, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    eject_pid = pid;
    eject_fd = p[0];
    eject_started = now_ms();
    t_eject = now_ms() + 200;
    update_usb();
}

static void poll_eject(void) {
    int status = 0;
    pid_t r = waitpid(eject_pid, &status, WNOHANG);
    if (r == 0) {
        if (now_ms() - eject_started > 120000)
            kill(eject_pid, SIGKILL);
        t_eject = now_ms() + 200;
        return;
    }
    char out[512];
    ssize_t k = read(eject_fd, out, sizeof out - 1);
    out[k > 0 ? k : 0] = 0;
    trim(out);
    close(eject_fd);
    eject_fd = -1;
    eject_pid = 0;
    int ok = r > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    update_usb();
    if (!ok) {
        char msg[700];
        snprintf(msg, sizeof msg, "Could not eject %s%s%s", eject_name, out[0] ? ": " : ".", out);
        show_message(msg);
    }
}

/* ------------------------------------------------------------ connecting */

static int is_hex64(const char *s) {
    if (strlen(s) != 64)
        return 0;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)s[i]))
            return 0;
    return 1;
}

static void to_hex(const char *in, int len, char *out) {
    for (int i = 0; i < len; i++)
        sprintf(out + 2 * i, "%02x", (unsigned char)in[i]);
    out[2 * len] = 0;
}

static void connect_to_network(Network n) {
    if (connecting)
        return;
    char password[200] = "";
    if (n.secured) {
        char title[200];
        snprintf(title, sizeof title, "Connect to %s", n.ssid);
        if (!run_dialog(title, "Password:", 1, password, sizeof password))
            return;
        if (!is_hex64(password) && (strlen(password) < 8 || strlen(password) > 63)) {
            show_message("For WPA/WPA2, the password must be 8-63 characters.");
            return;
        }
    }
    /* Reuse an already saved network entry for this SSID, so that repeated
     * attempts do not pile up duplicates. */
    int id = -1, created = 0;
    Saved list[32];
    int ns = saved_networks(list, 32);
    for (int i = 0; i < ns; i++)
        if (list[i].ssid_len == n.ssid_len && !memcmp(list[i].ssid, n.ssid, (size_t)n.ssid_len)) {
            id = list[i].id;
            break;
        }
    if (id < 0) {
        char reply[64];
        wpa(reply, sizeof reply, "add_network", (char *)NULL);
        char *end;
        long v = strtol(reply, &end, 10);
        if (!reply[0] || *end) {
            show_message("Cannot add a network. Check the wpa_supplicant control-socket "
                         "permissions (netdev group).");
            return;
        }
        id = (int)v;
        created = 1;
    }
    char ids[16], r[64];
    snprintf(ids, sizeof ids, "%d", id);
#define SETNET(key, val) (wpa(r, sizeof r, "set_network", ids, key, val, (char *)NULL) && !strcmp(r, "OK"))
#define FAIL(msg)                                                              \
    do {                                                                       \
        if (created) wpa(NULL, 0, "remove_network", ids, (char *)NULL);        \
        show_message(msg);                                                     \
        memset(password, 0, sizeof password);                                  \
        return;                                                                \
    } while (0)
    /* The SSID goes as hex, so quotes, spaces and non-ASCII are safe. */
    char hex[100];
    to_hex(n.ssid, n.ssid_len, hex);
    if (!SETNET("ssid", hex))
        FAIL("Could not set the network name.");
    if (n.secured) {
        char psk[260];
        if (is_hex64(password)) snprintf(psk, sizeof psk, "%s", password);
        else snprintf(psk, sizeof psk, "\"%s\"", password);
        if (!SETNET("key_mgmt", "WPA-PSK") || !SETNET("psk", psk))
            FAIL("Could not set the Wi-Fi password.");
    } else if (!SETNET("key_mgmt", "NONE")) {
        FAIL("Could not configure the open network.");
    }
    memset(password, 0, sizeof password);
    wpa(NULL, 0, "enable_network", ids, (char *)NULL);
    if (!(wpa(r, sizeof r, "select_network", ids, (char *)NULL) && !strcmp(r, "OK")))
        FAIL("wpa_supplicant refused to select the network.");
#undef SETNET
#undef FAIL
    connecting = 1;
    connect_id = id;
    connect_created = created;
    memcpy(connect_ssid, n.ssid, sizeof connect_ssid);
    connect_ssid_len = n.ssid_len;
    connect_ticks = 0;
    update_wifi();
    conn_active = 1;
    t_conn = now_ms() + 1000;
}

static void finish_connect(int ok, const char *message) {
    conn_active = 0;
    connecting = 0;
    reenable_others(connect_id);
    char ids[16];
    snprintf(ids, sizeof ids, "%d", connect_id);
    if (!ok) {
        if (connect_created)
            wpa(NULL, 0, "remove_network", ids, (char *)NULL);
        update_wifi();
        show_message(message);
        return;
    }
    char r[64];
    int saved = wpa(r, sizeof r, "save_config", (char *)NULL) && !strcmp(r, "OK");
    update_wifi();
    /* The address comes from the system (ifupdown, wpa-roam) a few seconds
     * after the association; refresh the indicator a few times. */
    for (int i = 0; i < 8; i++)
        t_delayed[i] = now_ms() + (i + 1) * 2500L;
    if (!saved)
        show_message("Connected, but the network could not be saved: update_config=1 is "
                     "missing in the wpa_supplicant configuration. It will be forgotten "
                     "after a reboot.");
}

/* Called every second while a connection attempt is in progress. */
static void poll_connect(void) {
    ++connect_ticks;
    WStatus st = wpa_status();
    if (st.ok && !strcmp(st.state, "COMPLETED") && st.ssid_len == connect_ssid_len &&
        !memcmp(st.ssid, connect_ssid, (size_t)st.ssid_len)) {
        finish_connect(1, "");
        return;
    }
    /* After repeated failures wpa_supplicant temporarily disables the
     * network; that is what a wrong password looks like. */
    Saved list[32];
    int ns = saved_networks(list, 32);
    for (int i = 0; i < ns; i++)
        if (list[i].id == connect_id && strstr(list[i].flags, "TEMP-DISABLED")) {
            finish_connect(0, "Authentication failed. Wrong password?");
            return;
        }
    if (connect_ticks >= K_CONNECT_TIMEOUT) {
        finish_connect(0, "The connection timed out.");
        return;
    }
    update_wifi();
    t_conn = now_ms() + 1000;
}

/* ------------------------------------------------------------ main events */

static int item_at(int x, int y) {
    if (y < 0 || y >= panel_h)
        return -1;
    for (int i = 0; i < IT_COUNT; i++)
        if (items[i].visible && x >= items[i].x && x < items[i].x + items[i].w)
            return i;
    return -1;
}

static void panel_click(int i) {
    if (dialog_open || pop.kind != P_NONE)
        return;
    if (i == IT_BRIGHT) open_slider(1, i);
    else if (i == IT_SOUND) open_slider(0, i);
    else if (i == IT_WIFI) show_wifi_menu();
    else if (i == IT_USB) show_usb_menu();
    else if (i == IT_BATT) show_power_menu();
}

static void trigger_item(int i) {
    MItem *m = &pop.it[i];
    if (!m->enabled || m->sep || m->act == ACT_NONE)
        return;
    if (m->keep_open) {
        if (m->act == ACT_SCAN) {
            start_scan();
        } else if (m->act == ACT_RETRY) {
            refresh_wifi_state();
            update_wifi();
            if (wpa_ok)
                wpa(last_scan, sizeof last_scan, "scan_results", (char *)NULL);
            else
                last_scan[0] = 0;
            snprintf(scan_baseline, sizeof scan_baseline, "%s", last_scan);
            if (wpa_ok)
                start_scan();
            rebuild_wifi_menu();
        }
        return;
    }
    pending.act = m->act;
    pending.arg = m->arg;
    pending_mp[0] = 0;
    if ((m->act == ACT_OPEN || m->act == ACT_EJECT) && m->arg >= 0 && m->arg < usb_n)
        snprintf(pending_mp, sizeof pending_mp, "%s", usb[m->arg].mp);
    int was_kb = kb_sel >= 0;
    kb_end();
    popup_close();
    if (was_kb)
        set_raised(0);
}

static void popup_event(XEvent *ev) {
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            draw_popup();
        break;
    case MotionNotify: {
        int x = ev->xmotion.x, y = ev->xmotion.y;
        if (pop.kind == P_SLIDER && pop.dragging) {
            slider_set_from_x(x);
            slider_apply();
        } else if (pop.kind != P_SLIDER) {
            int h = -1;
            for (int i = 0; i < pop.n; i++)
                if (!pop.it[i].sep && y >= pop.it[i].y && y < pop.it[i].y + pop.it[i].h &&
                    x >= 0 && x < pop.w)
                    h = i;
            if (h != pop.hover) {
                pop.hover = h;
                draw_popup();
            }
        }
        break;
    }
    case ButtonPress: {
        int x = ev->xbutton.x, y = ev->xbutton.y;
        if (x < 0 || y < 0 || x >= pop.w || y >= pop.h) {
            popup_close(); /* click outside */
            break;
        }
        if (ev->xbutton.button != Button1)
            break;
        if (pop.kind == P_SLIDER) {
            pop.dragging = 1;
            slider_set_from_x(x);
            slider_apply();
        } else {
            pop.press = pop.hover;
        }
        break;
    }
    case ButtonRelease:
        if (pop.kind == P_SLIDER) {
            if (pop.dragging) {
                pop.dragging = 0;
                pop.last_apply = 0;
                slider_apply();
            }
        } else if (ev->xbutton.button == Button1 && pop.press >= 0 && pop.press == pop.hover) {
            int i = pop.press;
            pop.press = -1;
            trigger_item(i);
        }
        break;
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (kb_sel >= 0)
            kb_t_idle = now_ms() + KB_IDLE_MS;
        if (ks == XK_Escape) {
            popup_close();
        } else if (ks == XK_Super_L || ks == XK_Super_R) {
            popup_close();
            set_raised(0);
        } else if (pop.kind == P_SLIDER) {
            int step = (ks == XK_Prior || ks == XK_Next) ? 10 : 1;
            if (ks == XK_Left || ks == XK_Down || ks == XK_Next) {
                pop.val = clampi(pop.val - step, pop.vmin, pop.vmax);
                pop.dirty = 1;
                draw_popup();
                slider_apply();
            } else if (ks == XK_Right || ks == XK_Up || ks == XK_Prior) {
                pop.val = clampi(pop.val + step, pop.vmin, pop.vmax);
                pop.dirty = 1;
                draw_popup();
                slider_apply();
            } else if (ks == XK_Return || ks == XK_KP_Enter) {
                popup_close();
            }
        } else if (pop.kind != P_SLIDER) {
            int dir = ks == XK_Down ? 1 : ks == XK_Up ? -1 : 0;
            if (dir) {
                int i = pop.hover < 0 ? (dir > 0 ? -1 : 0) : pop.hover;
                for (int k = 0; k < pop.n; k++) {
                    i = (i + dir + pop.n) % pop.n;
                    if (!pop.it[i].sep && pop.it[i].enabled)
                        break;
                }
                pop.hover = i;
                draw_popup();
            } else if ((ks == XK_Return || ks == XK_KP_Enter) && pop.hover >= 0) {
                trigger_item(pop.hover);
            }
        }
        break;
    }
    }
}


/* ---------------------------------------------------------- window switcher */

/* Alt-Tab: Openbox runs "xpanel --switch" (or --switch-back); that sends a
 * message to the running panel, which shows a plain list of window titles
 * (no icons) while Alt is held. The selected entry has a 1-pixel white frame,
 * and the selected window gets a 1-pixel white outline. */
#define SW_MAX 24
static struct {
    int active, grabbed, n, sel, w, h, rowh;
    long t_try, t_start;
    Window win, ol[4];
    Pixmap buf;
    struct { Window w; char title[160]; int x, y, wd, ht, hidden; } list[SW_MAX];
} sw;
static Atom A_CMD, A_PANELWIN, A_CLIENTS, A_TYPE_DOCK, A_TYPE_DESKTOP, A_TYPE_NOTIF, A_FRAMEEXT,
    A_HIDDEN, A_ACTIVE_REQ;

static int prop_atoms(Window w, Atom prop, Atom *out, int max) {
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, w, prop, 0, 64, False, XA_ATOM, &type, &fmt, &n, &after, &data) != Success ||
        !data)
        return 0;
    int k = 0;
    if (type == XA_ATOM && fmt == 32)
        for (unsigned long i = 0; i < n && k < max; i++)
            out[k++] = ((Atom *)data)[i];
    XFree(data);
    return k;
}
static int has_atom(Window w, Atom prop, Atom a) {
    Atom l[64];
    int n = prop_atoms(w, prop, l, 64);
    for (int i = 0; i < n; i++)
        if (l[i] == a)
            return 1;
    return 0;
}
static void sw_title(Window w, char *out, size_t osz) {
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    out[0] = 0;
    if (XGetWindowProperty(dpy, w, A_NAME, 0, 64, False, A_UTF8, &type, &fmt, &n, &after, &data) == Success &&
        data && n > 0)
        snprintf(out, osz, "%s", (char *)data);
    if (data)
        XFree(data);
    if (!out[0]) {
        char *nm = NULL;
        if (XFetchName(dpy, w, &nm) && nm) {
            snprintf(out, osz, "%s", nm);
            XFree(nm);
        }
    }
    if (!out[0])
        snprintf(out, osz, "(window)");
    /* the program name always goes first: "xterm - user@host: ~",
     * "folder - xfiles" -> "xfiles - folder" */
    XClassHint ch;
    if (XGetClassHint(dpy, w, &ch)) {
        const char *app = ch.res_name && ch.res_name[0] ? ch.res_name : ch.res_class;
        char *sep = NULL, *p = out;
        while ((p = strstr(p, " - ")) != NULL) {
            sep = p;
            p += 3;
        }
        char t[200];
        if (app && sep && (!strcasecmp(sep + 3, app) ||
                           (ch.res_class && !strcasecmp(sep + 3, ch.res_class)))) {
            *sep = 0;
            snprintf(t, sizeof t, "%s - %s", sep + 3, out);
            snprintf(out, osz, "%s", t);
        } else if (app && strncasecmp(out, app, strlen(app)) != 0) {
            snprintf(t, sizeof t, "%s - %s", app, out);
            snprintf(out, osz, "%s", t);
        }
        if (ch.res_class) XFree(ch.res_class);
        if (ch.res_name) XFree(ch.res_name);
    }
    short_text(out, 60);
}
static void sw_build_list(void) {
    sw.n = 0;
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, root, A_CLIENTS, 0, 1024, False, XA_WINDOW, &type, &fmt, &n, &after,
                           &data) != Success || !data)
        return;
    Window *ws = (Window *)data;
    for (long i = (long)n - 1; i >= 0 && sw.n < SW_MAX; i--) { /* top of the stack first */
        Window w = ws[i];
        if (w == panel_win || w == dlg.win)
            continue;
        if (has_atom(w, A_TYPE, A_TYPE_DOCK) || has_atom(w, A_TYPE, A_TYPE_DESKTOP) ||
            has_atom(w, A_TYPE, A_TYPE_SPLASH) || has_atom(w, A_TYPE, A_TYPE_NOTIF) ||
            has_atom(w, A_STATE, A_SKIP_TB))
            continue;
        int k = sw.n++;
        sw.list[k].w = w;
        sw_title(w, sw.list[k].title, sizeof sw.list[k].title);
        sw.list[k].hidden = has_atom(w, A_STATE, A_HIDDEN);
        XWindowAttributes wa;
        int rx = 0, ry = 0;
        Window dummy;
        sw.list[k].wd = sw.list[k].ht = 0;
        if (XGetWindowAttributes(dpy, w, &wa)) {
            XTranslateCoordinates(dpy, w, root, 0, 0, &rx, &ry, &dummy);
            long ext[4] = {0, 0, 0, 0};
            Atom t2;
            int f2;
            unsigned long n2, a2;
            unsigned char *d2 = NULL;
            if (XGetWindowProperty(dpy, w, A_FRAMEEXT, 0, 4, False, XA_CARDINAL, &t2, &f2, &n2, &a2, &d2) ==
                    Success && d2) {
                if (n2 == 4)
                    for (int j = 0; j < 4; j++)
                        ext[j] = ((long *)d2)[j];
                XFree(d2);
            }
            sw.list[k].x = rx - (int)ext[0];
            sw.list[k].y = ry - (int)ext[2];
            sw.list[k].wd = wa.width + (int)ext[0] + (int)ext[1];
            sw.list[k].ht = wa.height + (int)ext[2] + (int)ext[3];
        }
    }
    XFree(data);
}
static void sw_draw(void) {
    if (!sw.buf)
        return;
    fill(sw.buf, 0, 0, sw.w, sw.h, 0x252525);
    frame(sw.buf, 0, 0, sw.w, sw.h, 0x555555);
    for (int i = 0; i < sw.n; i++) {
        int y = 6 + i * sw.rowh;
        if (i == sw.sel) {
            fill(sw.buf, 2, y, sw.w - 4, sw.rowh, 0x444444);
            frame(sw.buf, 2, y, sw.w - 4, sw.rowh, 0x888888);
        }
        draw_text(sw.buf, 14, y + sw.rowh / 2, sw.list[i].title, i == sw.sel ? 0xeeeeee : 0x999999);
    }
    XCopyArea(dpy, sw.buf, sw.win, gc, 0, 0, (unsigned)sw.w, (unsigned)sw.h, 0, 0);
}
static void sw_outline(void) {
    int i = sw.sel;
    if (i < 0 || i >= sw.n || sw.list[i].hidden || sw.list[i].wd <= 0) {
        for (int k = 0; k < 4; k++)
            if (sw.ol[k])
                XUnmapWindow(dpy, sw.ol[k]);
        return;
    }
    /* the 1-pixel line lies exactly on the window's own border */
    int x = sw.list[i].x, y = sw.list[i].y, w = sw.list[i].wd, h = sw.list[i].ht;
    int g[4][4] = {{x, y, w, 1}, {x, y + h - 1, w, 1}, {x, y, 1, h}, {x + w - 1, y, 1, h}};
    for (int k = 0; k < 4; k++) {
        if (!sw.ol[k]) {
            XSetWindowAttributes at;
            at.override_redirect = True;
            at.background_pixel = pix(0xffffff);
            sw.ol[k] = XCreateWindow(dpy, root, 0, 0, 1, 1, 0, depth, InputOutput, vis,
                                     CWOverrideRedirect | CWBackPixel, &at);
        }
        XMoveResizeWindow(dpy, sw.ol[k], g[k][0], g[k][1], (unsigned)g[k][2], (unsigned)g[k][3]);
        XMapRaised(dpy, sw.ol[k]);
    }
    XRaiseWindow(dpy, sw.win);
}
static int alt_down(void) {
    char keys[32];
    XQueryKeymap(dpy, keys);
    KeySym syms[3] = {XK_Alt_L, XK_Alt_R, XK_Meta_L};
    for (int i = 0; i < 3; i++) {
        KeyCode kc = XKeysymToKeycode(dpy, syms[i]);
        if (kc && (keys[kc / 8] & (1 << (kc % 8))))
            return 1;
    }
    return 0;
}
static void sw_close(void) {
    if (!sw.active)
        return;
    sw.active = 0;
    if (sw.grabbed)
        XUngrabKeyboard(dpy, CurrentTime);
    sw.grabbed = 0;
    for (int k = 0; k < 4; k++)
        if (sw.ol[k])
            XUnmapWindow(dpy, sw.ol[k]);
    if (sw.buf)
        XFreePixmap(dpy, sw.buf);
    sw.buf = 0;
    if (sw.win)
        XDestroyWindow(dpy, sw.win);
    sw.win = 0;
    XFlush(dpy);
}
static void sw_commit(void) {
    Window target = (sw.sel >= 0 && sw.sel < sw.n) ? sw.list[sw.sel].w : 0;
    sw_close();
    if (!target)
        return;
    XEvent e;
    memset(&e, 0, sizeof e);
    e.xclient.type = ClientMessage;
    e.xclient.window = target;
    e.xclient.message_type = A_ACTIVE_REQ;
    e.xclient.format = 32;
    e.xclient.data.l[0] = 2; /* request comes from a pager */
    XSendEvent(dpy, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XFlush(dpy);
}
static void sw_step(int dir) {
    if (sw.n < 2)
        return;
    sw.sel = (sw.sel + dir + sw.n) % sw.n;
    sw_draw();
    sw_outline();
}
static void sw_try_grab(void) {
    if (!sw.active || sw.grabbed)
        return;
    if (!alt_down()) { /* Alt was already released: just switch */
        sw_commit();
        return;
    }
    if (XGrabKeyboard(dpy, sw.win, False, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess) {
        sw.grabbed = 1;
        return;
    }
    if (now_ms() - sw.t_start > 800) { /* cannot get the keyboard: switch once */
        sw_commit();
        return;
    }
    sw.t_try = now_ms() + 20;
}
static void sw_start(int dir) {
    if (sw.active) {
        sw_step(dir);
        return;
    }
    if (dialog_open || pop.kind != P_NONE)
        return;
    sw_build_list();
    if (sw.n < 2)
        return;
    sw.sel = dir > 0 ? 1 : sw.n - 1;
    sw.rowh = font_h + 8 < 24 ? 24 : font_h + 8;
    int tw = 200;
    for (int i = 0; i < sw.n; i++) {
        int w = text_w(sw.list[i].title);
        if (w > tw)
            tw = w;
    }
    sw.w = tw + 28;
    sw.h = sw.n * sw.rowh + 12;
    XSetWindowAttributes at;
    at.override_redirect = True;
    at.background_pixel = pix(0x222222);
    at.event_mask = ExposureMask | KeyPressMask | KeyReleaseMask;
    sw.win = XCreateWindow(dpy, root, mon_x + (mon_w - sw.w) / 2, mon_y + (mon_h - sw.h) / 2, (unsigned)sw.w, (unsigned)sw.h,
                           0, depth, InputOutput, vis, CWOverrideRedirect | CWBackPixel | CWEventMask, &at);
    sw.buf = XCreatePixmap(dpy, sw.win, (unsigned)sw.w, (unsigned)sw.h, (unsigned)depth);
    sw.active = 1;
    sw.grabbed = 0;
    sw.t_start = now_ms();
    XMapRaised(dpy, sw.win);
    sw_draw();
    sw_outline();
    XFlush(dpy);
    sw_try_grab();
}
static void sw_event(XEvent *ev) {
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            sw_draw();
        break;
    case KeyPress: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (ks == XK_Tab || ks == XK_ISO_Left_Tab)
            sw_step((ev->xkey.state & ShiftMask) || ks == XK_ISO_Left_Tab ? -1 : 1);
        else if (ks == XK_Down || ks == XK_Right)
            sw_step(1);
        else if (ks == XK_Up || ks == XK_Left)
            sw_step(-1);
        else if (ks == XK_Escape)
            sw_close();
        else if (ks == XK_Return || ks == XK_KP_Enter)
            sw_commit();
        break;
    }
    case KeyRelease: {
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        if (ks == XK_Alt_L || ks == XK_Alt_R || ks == XK_Meta_L)
            sw_commit();
        break;
    }
    }
}

/* The panel normally lies below all windows. The Super key (xpanel --toggle,
 * bound in Openbox) lifts it above them; it goes back down when the active
 * window changes or on the next press. */
static int raised;
static void send_state(long action, Atom a) {
    XEvent e;
    memset(&e, 0, sizeof e);
    e.xclient.type = ClientMessage;
    e.xclient.window = panel_win;
    e.xclient.message_type = A_STATE;
    e.xclient.format = 32;
    e.xclient.data.l[0] = action;
    e.xclient.data.l[1] = (long)a;
    e.xclient.data.l[3] = 1;
    XSendEvent(dpy, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
}
static void set_raised(int on) {
    if (on == raised)
        return;
    raised = on;
    if (on) {
        send_state(0, A_BELOW);
        send_state(1, A_ABOVE);
    } else {
        send_state(0, A_ABOVE);
        send_state(1, A_BELOW);
    }
    if (on)
        kb_begin();
    else
        kb_end();
    XFlush(dpy);
}

static void handle_event(XEvent *ev) {
    Window w = ev->xany.window;
    if (sw.win && w == sw.win) {
        sw_event(ev);
        return;
    }
    if (ev->type == ClientMessage && w == panel_win && ev->xclient.message_type == A_CMD) {
        long c = ev->xclient.data.l[0];
        if (c == 1 || c == 2)
            sw_start(c == 1 ? 1 : -1);
        return;
    }
    if (w == root && ev->type == ConfigureNotify) {
        /* screen layout changed (monitor plugged or unplugged) */
        scr_w = ev->xconfigure.width;
        scr_h = ev->xconfigure.height;
        update_monitor();
        if (pop.kind != P_NONE)
            popup_close();
        relayout();
        return;
    }
    if (w == root && ev->type == PropertyNotify && ev->xproperty.atom == A_ACTIVE) {
        if (raised && !dialog_open && pop.kind == P_NONE)
            set_raised(0);
        return;
    }
    if (pop.kind != P_NONE && w == pop.win) {
        popup_event(ev);
        return;
    }
    if (dlg.win && w == dlg.win) {
        dialog_event(ev);
        return;
    }
    if (w != panel_win)
        return;
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0)
            draw_panel();
        break;
    case MotionNotify:
    case EnterNotify: {
        int i = item_at(ev->xmotion.x, ev->xmotion.y);
        if (ev->type == EnterNotify)
            i = item_at(ev->xcrossing.x, ev->xcrossing.y);
        if (i != hover_item) {
            hover_item = i;
            draw_panel();
        }
        break;
    }
    case LeaveNotify:
        if (ev->xcrossing.mode == NotifyNormal && hover_item != -1) {
            hover_item = -1;
            draw_panel();
        }
        break;
    case KeyPress: {
        if (kb_sel < 0 || dialog_open || pop.kind != P_NONE)
            break;
        KeySym ks = XLookupKeysym(&ev->xkey, 0);
        kb_t_idle = now_ms() + KB_IDLE_MS;
        if (ks == XK_Left || ks == XK_Right) {
            int d = ks == XK_Left ? -1 : 1, i = kb_sel;
            for (int k = 0; k < IT_COUNT; k++) {
                i = (i + d + IT_COUNT) % IT_COUNT;
                if (items[i].visible)
                    break;
            }
            kb_sel = i;
            draw_panel();
        } else if (ks == XK_Return || ks == XK_KP_Enter) {
            panel_click(kb_sel);
        } else if (ks == XK_Escape || ks == XK_Super_L || ks == XK_Super_R) {
            set_raised(0);
        }
        break;
    }
    case ButtonPress:
        if (ev->xbutton.button == Button1)
            press_item = item_at(ev->xbutton.x, ev->xbutton.y);
        break;
    case ButtonRelease:
        if (ev->xbutton.button == Button1) {
            int i = item_at(ev->xbutton.x, ev->xbutton.y);
            if (i >= 0 && i == press_item)
                panel_click(i);
            press_item = -1;
        }
        break;
    }
}

static void run_pending(void) {
    if (busy || pending.act == ACT_NONE)
        return;
    int act = pending.act, arg = pending.arg;
    pending.act = ACT_NONE;
    busy++;
    if (act == ACT_OPEN && pending_mp[0]) open_drive(pending_mp);
    if (act == ACT_EJECT && pending_mp[0]) start_eject(pending_mp);
    if (act == ACT_POWEROFF) do_power("poweroff");
    if (act == ACT_REBOOT) do_power("reboot");
    if (act == ACT_CONNECT && arg >= 0 && arg < menu_nnets) {
        Network n = menu_nets[arg];
        connect_to_network(n);
    }
    busy--;
}

static void on_signal(int sig) {
    char c = sig == SIGUSR1 ? 'u' : sig == SIGUSR2 ? 'r' : 'q';
    if (sig != SIGUSR1 && sig != SIGUSR2)
        quit_flag = 1;
    if (write(sig_pipe[1], &c, 1) < 0) {}
}

static void main_iter(int max_wait) {
    long now = now_ms();
    long next = now + max_wait;
    long cands[6] = {t_refresh, has_backlight ? t_fast : next, scan_active ? t_scan : next,
                     conn_active ? t_conn : next, eject_pid > 0 ? t_eject : next, next};
    for (int i = 0; i < 6; i++)
        if (cands[i] < next)
            next = cands[i];
    if (sw.active && !sw.grabbed && sw.t_try < next)
        next = sw.t_try;
    if (kb_sel >= 0 && !kb_grabbed && pop.kind == P_NONE && now + 20 < next)
        next = now + 20;
    if (kb_sel >= 0 && kb_t_idle && kb_t_idle < next)
        next = kb_t_idle;
    for (int i = 0; i < 8; i++)
        if (t_delayed[i] && t_delayed[i] < next)
            next = t_delayed[i];
    int timeout = (int)(next - now);
    if (timeout < 0) timeout = 0;
    XFlush(dpy);
    if (!XPending(dpy)) {
        struct pollfd pf[3] = {{ConnectionNumber(dpy), POLLIN, 0},
                               {sig_pipe[0], POLLIN, 0},
                               {mounts_fd, POLLPRI | POLLERR, 0}};
        poll(pf, mounts_fd >= 0 ? 3 : 2, timeout);
        if (mounts_fd >= 0 && (pf[2].revents & (POLLPRI | POLLERR))) {
            /* the mount table changed: re-arm the notification and re-read */
            char junk[256];
            lseek(mounts_fd, 0, SEEK_SET);
            while (read(mounts_fd, junk, sizeof junk) > 0) {}
            update_usb();
        }
    }
    char sb[64];
    int usr1 = 0, usr2 = 0;
    ssize_t k;
    while ((k = read(sig_pipe[0], sb, sizeof sb)) > 0)
        for (ssize_t i = 0; i < k; i++)
            if (sb[i] == 'u') usr1 = 1;
            else if (sb[i] == 'r') usr2 = 1;
    if (usr2) {
        if (pop.kind != P_NONE)
            popup_close();
        set_raised(!raised);
    }
    if (usr1) {
        update_sound();
        update_brightness();
    }
    while (XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (XFilterEvent(&ev, None))
            continue;
        handle_event(&ev);
    }
    if (pop.kind == P_SLIDER)
        slider_apply();
    now = now_ms();
    if (now >= t_refresh) {
        t_refresh = now + K_REFRESH_MS;
        update_battery();
        update_usb();
        update_sound();
        update_brightness();
        if (!connecting)
            update_wifi();
    }
    if (has_backlight && now >= t_fast) {
        t_fast = now + K_FAST_MS;
        update_brightness();
    }
    if (scan_active && now >= t_scan)
        poll_scan();
    if (conn_active && now >= t_conn)
        poll_connect();
    if (eject_pid > 0 && now >= t_eject)
        poll_eject();
    for (int i = 0; i < 8; i++)
        if (t_delayed[i] && now >= t_delayed[i]) {
            t_delayed[i] = 0;
            if (!connecting)
                update_wifi();
        }
    if (sw.active && !sw.grabbed && now >= sw.t_try)
        sw_try_grab();
    if (kb_sel >= 0 && !kb_grabbed && pop.kind == P_NONE && now < kb_t_try + 1000)
        kb_grab();
    if (kb_sel >= 0 && !dialog_open && pop.kind == P_NONE && now >= kb_t_idle)
        set_raised(0);
    run_pending();
}

static void cleanup(void) {
    if (pid_path[0])
        unlink(pid_path);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--switch") || !strcmp(argv[i], "--switch-back")) {
            /* ask the running panel to show the window switcher */
            Display *d = XOpenDisplay(NULL);
            if (!d)
                return 1;
            Atom pw = XInternAtom(d, "XPANEL_WINDOW", False), cmd = XInternAtom(d, "XPANEL_COMMAND", False);
            Atom type;
            int fmt;
            unsigned long n, after;
            unsigned char *data = NULL;
            int ok = 0;
            if (XGetWindowProperty(d, DefaultRootWindow(d), pw, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &after,
                                   &data) == Success && data && n == 1) {
                XEvent e;
                memset(&e, 0, sizeof e);
                e.xclient.type = ClientMessage;
                e.xclient.window = *(Window *)data;
                e.xclient.message_type = cmd;
                e.xclient.format = 32;
                e.xclient.data.l[0] = !strcmp(argv[i], "--switch") ? 1 : 2;
                ok = XSendEvent(d, e.xclient.window, False, NoEventMask, &e) != 0;
            }
            if (data)
                XFree(data);
            XSync(d, False);
            XCloseDisplay(d);
            return ok ? 0 : 1;
        }
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--toggle")) { /* lift/lower the running panel */
            char pp[256];
            const char *rd0 = getenv("XDG_RUNTIME_DIR");
            snprintf(pp, sizeof pp, "%s/xpanel-%d.pid", rd0 && *rd0 ? rd0 : "/tmp", (int)getuid());
            FILE *f = fopen(pp, "r");
            int pid = 0;
            if (f) {
                if (fscanf(f, "%d", &pid) != 1) pid = 0;
                fclose(f);
            }
            return pid > 1 && kill(pid, SIGUSR2) == 0 ? 0 : 1;
        }
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--version")) {
            printf("xpanel (Xlib), built %s %s\n", __DATE__, __TIME__);
            return 0;
        }
    setlocale(LC_ALL, "");
    if (!XSupportsLocale()) {
        setlocale(LC_ALL, "C.UTF-8");
        if (!XSupportsLocale())
            setlocale(LC_ALL, "C");
    }
    XSetLocaleModifiers("");
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "xpanel: cannot open the X display\n");
        return 1;
    }
    scr = DefaultScreen(dpy);
    root = RootWindow(dpy, scr);
    vis = DefaultVisual(dpy, scr);
    depth = DefaultDepth(dpy, scr);
    scr_w = DisplayWidth(dpy, scr);
    scr_h = DisplayHeight(dpy, scr);
    mon_w = scr_w;
    mon_h = scr_h;
    if (vis->class != TrueColor && vis->class != DirectColor) {
        fprintf(stderr, "xpanel: a TrueColor display is required\n");
        return 1;
    }
    gc = XCreateGC(dpy, root, 0, NULL);
    font = load_font();
    if (!font) {
        fprintf(stderr, "xpanel: no usable X font (package xfonts-base)\n");
        return 1;
    }
    XSetFont(dpy, gc, font->fid);
    font_h = font->ascent + font->descent;
    font_asc = font->ascent;
    A_PROTOCOLS = XInternAtom(dpy, "WM_PROTOCOLS", False);
    A_DELETE = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    A_NAME = XInternAtom(dpy, "_NET_WM_NAME", False);
    A_UTF8 = XInternAtom(dpy, "UTF8_STRING", False);
    A_TYPE = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    A_TYPE_SPLASH = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_SPLASH", False);
    A_TYPE_DIALOG = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
    A_STATE = XInternAtom(dpy, "_NET_WM_STATE", False);
    A_BELOW = XInternAtom(dpy, "_NET_WM_STATE_BELOW", False);
    A_ABOVE = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    A_SKIP_TB = XInternAtom(dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
    A_SKIP_PG = XInternAtom(dpy, "_NET_WM_STATE_SKIP_PAGER", False);
    A_STICKY = XInternAtom(dpy, "_NET_WM_STATE_STICKY", False);
    A_DESKTOP = XInternAtom(dpy, "_NET_WM_DESKTOP", False);
    A_ACTIVE = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    A_ACTIVE_REQ = A_ACTIVE;
    A_CMD = XInternAtom(dpy, "XPANEL_COMMAND", False);
    A_PANELWIN = XInternAtom(dpy, "XPANEL_WINDOW", False);
    A_CLIENTS = XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False);
    A_TYPE_DOCK = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    A_TYPE_DESKTOP = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    A_TYPE_NOTIF = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_NOTIFICATION", False);
    A_FRAMEEXT = XInternAtom(dpy, "_NET_FRAME_EXTENTS", False);
    A_HIDDEN = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", False);
    XSelectInput(dpy, root, PropertyChangeMask | StructureNotifyMask);
    xim = XOpenIM(dpy, NULL, NULL, NULL);

    /* SIGUSR1 means "refresh the values now" (sent by the volume-key helper). */
    if (pipe2(sig_pipe, O_NONBLOCK | O_CLOEXEC) < 0)
        return 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    const char *rd = getenv("XDG_RUNTIME_DIR");
    snprintf(pid_path, sizeof pid_path, "%s/xpanel-%d.pid", rd && *rd ? rd : "/tmp", (int)getuid());
    FILE *pf = fopen(pid_path, "w");
    if (pf) {
        fprintf(pf, "%d", (int)getpid());
        fclose(pf);
    } else {
        pid_path[0] = 0;
    }
    atexit(cleanup);

    has_backlight = backlight_dir()[0] != 0;
    for (int i = 0; i < IT_COUNT; i++)
        items[i].visible = 1;
    items[IT_BRIGHT].visible = has_backlight; /* hidden without a backlight */
    items[IT_USB].visible = 0; /* shown only while a drive is mounted */
    items[IT_USB].kind = items[IT_BRIGHT].kind = items[IT_SOUND].kind = items[IT_WIFI].kind =
        items[IT_BATT].kind = -1;
    mounts_fd = open(MOUNTINFO_PATH, O_RDONLY | O_CLOEXEC);
    if (mounts_fd >= 0) {
        char junk[256];
        while (read(mounts_fd, junk, sizeof junk) > 0) {}
    }

    update_monitor();
    create_panel();
    XChangeProperty(dpy, root, A_PANELWIN, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&panel_win, 1);
    update_battery();
    update_usb();
    update_sound();
    update_wifi();
    update_brightness();
    long now = now_ms();
    t_refresh = now + K_REFRESH_MS;
    t_fast = now + K_FAST_MS;
    relayout();
    XFlush(dpy);

    while (!quit_flag)
        main_iter(1000);
    popup_close();
    return 0;
}
