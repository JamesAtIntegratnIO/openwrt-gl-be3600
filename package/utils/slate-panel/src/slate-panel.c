// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * slate-panel - travel-router panel for the GL.iNet Slate 7 (GL-BE3600)
 * side screen (284x76 RGB565 /dev/fb0, CST816S touch on evdev).
 *
 * Screens:
 *   STATUS  tunnel state, uplink, client count. Shown while locked.
 *   PIN     2x5 digit pad. Needed before anything below is reachable.
 *   MENU    [Tunnel on/off] [Wi-Fi QR] [Lock]
 *   QR      join code for the private SSID
 *   BUSY    while /usr/bin/home-tunnel runs
 *
 * The PIN is the content of /etc/slate-panel.pin (digits, mode 0600). With
 * no PIN file the panel shows status only and refuses the menu.
 * Wrong PINs: 5 tries, then a lockout that doubles from 30 s up to 15 min.
 * The panel locks itself again after 30 s without a touch.
 *
 * Status comes from /usr/libexec/slate-panel-status (shell), run in the
 * background every 5 s so a slow command never blocks the touch loop.
 *
 *   slate-panel [-f /dev/fb0] [-r 0|90|180|270] [-b brightness]
 *               [-i /dev/input/eventN]
 *               [-t prefix]   render every screen to prefix-NAME.ppm and exit
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "font_data.h"
#include "qr.h"

#define W 284
#define H 76

#define STATUS_HELPER	"/usr/libexec/slate-panel-status"
#define STATUS_FILE	"/tmp/slate-panel.status"
#define PIN_FILE	"/etc/slate-panel.pin"
#define TUNNEL_CMD	"/usr/bin/home-tunnel"

#define STATUS_EVERY_MS	5000
#define AUTOLOCK_MS	30000
#define DIM_MS		60000
#define MAX_TRIES	5
#define LOCKOUT_MIN_S	30
#define LOCKOUT_MAX_S	900

struct rgb { uint8_t r, g, b; };
static const struct rgb C_BLACK = { 0, 0, 0 }, C_WHITE = { 255, 255, 255 },
	C_GREY = { 150, 150, 150 }, C_DARK = { 38, 38, 44 },
	C_GREEN = { 80, 200, 120 }, C_ORANGE = { 217, 119, 87 },
	C_RED = { 230, 70, 70 };

static uint8_t canvas[H][W][3];
static volatile sig_atomic_t stop;

static void on_signal(int sig) { (void)sig; stop = 1; }

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* --- drawing ---------------------------------------------------------- */

static void fill(int x0, int y0, int w, int h, const struct rgb *c)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			if (x >= 0 && x < W && y >= 0 && y < H) {
				canvas[y][x][0] = c->r;
				canvas[y][x][1] = c->g;
				canvas[y][x][2] = c->b;
			}
}

static const struct sg_glyph *find_glyph(uint32_t cp)
{
	for (int i = 0; i < sg_main.nglyphs; i++)
		if (sg_main.glyphs[i].cp == cp)
			return &sg_main.glyphs[i];
	return cp == '?' ? NULL : find_glyph('?');
}

/* ASCII only; col NULL measures. Returns the pen x after the text */
static int text(int pen_x, int base_y, const char *s, const struct rgb *col)
{
	int x16 = pen_x * 16;

	for (; *s; s++) {
		const struct sg_glyph *g = find_glyph((unsigned char)*s < 0x80 ? *s : '?');
		const uint8_t *bm;

		if (!g)
			continue;
		bm = sg_main.pixels + g->off;
		for (int j = 0; col && j < g->h; j++)
			for (int i = 0; i < g->w; i++) {
				int x = (x16 >> 4) + g->bx + i, y = base_y + g->by + j;
				int a = bm[j * g->w + i];
				uint8_t *px;

				if (!a || x < 0 || x >= W || y < 0 || y >= H)
					continue;
				px = canvas[y][x];
				px[0] += (col->r - px[0]) * a / 255;
				px[1] += (col->g - px[1]) * a / 255;
				px[2] += (col->b - px[2]) * a / 255;
			}
		x16 += g->adv16;
	}
	return (x16 + 15) >> 4;
}

static void text_centered(int x0, int w, int base_y, const char *s, const struct rgb *col)
{
	text(x0 + (w - text(0, 0, s, NULL)) / 2, base_y, s, col);
}

/* draw s, cut with ".." if wider than max_w */
static void text_fit(int x, int base_y, const char *s, int max_w, const struct rgb *col)
{
	char buf[80];
	int n;

	snprintf(buf, sizeof(buf), "%s", s);
	n = strlen(buf);
	while (n > 2 && text(0, 0, buf, NULL) > max_w) {
		n--;
		buf[n] = 0;
		buf[n - 1] = '.';
		buf[n - 2] = '.';
	}
	text(x, base_y, buf, col);
}

static void button(int x, int y, int w, int h, const char *l1, const char *l2,
		   const struct rgb *bg, const struct rgb *fg)
{
	fill(x + 1, y + 1, w - 2, h - 2, bg);
	if (l2) {
		text_centered(x, w, y + h / 2 - 5, l1, fg);
		text_centered(x, w, y + h / 2 + 16, l2, fg);
	} else {
		text_centered(x, w, y + h / 2 + 6, l1, fg);
	}
}

/* --- state ------------------------------------------------------------ */

enum screen { S_STATUS, S_PIN, S_MENU, S_QR, S_BUSY };

struct status {
	char tunnel[16];	/* home | off | down | paused */
	char uplink[64];
	char clients[8];
};

struct app {
	enum screen screen;
	struct status st;
	char pin[16];		/* configured PIN, "" if none */
	char entry[16];
	int tries;
	int lockout_s;		/* current lockout length */
	int64_t locked_until;
	int64_t last_touch;
	int64_t next_status;
	pid_t status_pid, busy_pid;
	char busy_msg[32];
	struct qr qr;
	char qr_ssid[40];
	bool qr_ok;
	bool dimmed;
	int brightness;
	const char *msg;	/* one-line notice on the status screen */
	int64_t msg_until;
};

static void load_pin(struct app *a)
{
	FILE *f = fopen(PIN_FILE, "r");
	size_t n = 0;

	a->pin[0] = 0;
	if (!f)
		return;
	if (fgets(a->pin, sizeof(a->pin), f)) {
		while (a->pin[n] >= '0' && a->pin[n] <= '9')
			n++;
	}
	a->pin[n] = 0;
	fclose(f);
}

static void read_status(struct app *a)
{
	FILE *f = fopen(STATUS_FILE, "r");
	char line[128];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *v = strchr(line, '=');

		if (!v)
			continue;
		*v++ = 0;
		v[strcspn(v, "\r\n")] = 0;
		if (!strcmp(line, "tunnel"))
			snprintf(a->st.tunnel, sizeof(a->st.tunnel), "%s", v);
		else if (!strcmp(line, "uplink"))
			snprintf(a->st.uplink, sizeof(a->st.uplink), "%s", v);
		else if (!strcmp(line, "clients"))
			snprintf(a->st.clients, sizeof(a->st.clients), "%s", v);
	}
	fclose(f);
}

static pid_t spawn(const char *cmd)
{
	pid_t pid = fork();

	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);

		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
		}
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	return pid;
}

#define WIFI_SPECIAL "\\;,:\""

/* copy in to out, escaping the characters special in a WIFI: string */
static void wifi_escape(char *out, size_t len, const char *in)
{
	size_t n = 0;

	for (; *in && n + 2 < len; in++) {
		if (strchr(WIFI_SPECIAL, *in))
			out[n++] = '\\';
		out[n++] = *in;
	}
	out[n] = 0;
}

static void load_qr(struct app *a)
{
	FILE *p = popen(STATUS_HELPER " wifi 2>/dev/null", "r");
	char line[160], ssid[40] = "", key[80] = "", es[80], ek[160], payload[280];

	a->qr_ok = false;
	if (!p)
		return;
	while (fgets(line, sizeof(line), p)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "ssid=", 5))
			snprintf(ssid, sizeof(ssid), "%.32s", line + 5);
		else if (!strncmp(line, "key=", 4))
			snprintf(key, sizeof(key), "%.64s", line + 4);
	}
	pclose(p);
	if (!ssid[0] || !key[0])
		return;
	wifi_escape(es, sizeof(es), ssid);
	wifi_escape(ek, sizeof(ek), key);
	snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", es, ek);
	snprintf(a->qr_ssid, sizeof(a->qr_ssid), "%s", ssid);
	a->qr_ok = qr_encode(&a->qr, payload, -1) == 0;
	memset(payload, 0, sizeof(payload));
	memset(key, 0, sizeof(key));
	memset(ek, 0, sizeof(ek));
}

/* --- screens ---------------------------------------------------------- */

#define PAD_W 47
#define PAD_H 38

static void draw(struct app *a, int64_t now)
{
	char buf[96];

	fill(0, 0, W, H, &C_BLACK);
	switch (a->screen) {
	case S_STATUS: {
		const struct rgb *tc = &C_ORANGE;
		const char *tl = "Tunnel off: direct internet";

		if (!strcmp(a->st.tunnel, "home")) {
			tc = &C_GREEN;
			tl = "Tunnel: all traffic via home";
		} else if (!strcmp(a->st.tunnel, "down")) {
			tc = &C_RED;
			tl = "Tunnel DOWN: no internet";
		} else if (!strcmp(a->st.tunnel, "paused")) {
			tc = &C_RED;
			tl = "Home routes paused (clash)";
		} else if (!a->st.tunnel[0]) {
			tc = &C_GREY;
			tl = "Starting...";
		}
		fill(0, 0, 6, H, tc);
		text_fit(14, 20, tl, W - 18, tc);
		snprintf(buf, sizeof(buf), "Uplink: %s", a->st.uplink[0] ? a->st.uplink : "none");
		text_fit(14, 44, buf, W - 18, &C_WHITE);
		if (a->msg && now < a->msg_until)
			snprintf(buf, sizeof(buf), "%s", a->msg);
		else if (now < a->locked_until)
			snprintf(buf, sizeof(buf), "Locked for %d s", (int)((a->locked_until - now) / 1000) + 1);
		else
			snprintf(buf, sizeof(buf), "%s clients   tap to unlock", a->st.clients[0] ? a->st.clients : "0");
		text_fit(14, 68, buf, W - 18, &C_GREY);
		break;
	}
	case S_PIN: {
		static const char digits[] = "1234567890";
		int n = strlen(a->entry), want = strlen(a->pin);

		for (int i = 0; i < 10; i++) {
			char l[2] = { digits[i], 0 };

			button((i % 5) * PAD_W, (i / 5) * PAD_H, PAD_W, PAD_H, l, NULL, &C_DARK, &C_WHITE);
		}
		/* right column: progress dots on top, cancel below */
		for (int i = 0; i < want; i++)
			fill(5 * PAD_W + 6 + (i % 4) * 10, 10 + (i / 4) * 10, 7, 7,
			     i < n ? &C_GREEN : &C_DARK);
		button(5 * PAD_W, PAD_H, W - 5 * PAD_W, PAD_H, "X", NULL, &C_DARK, &C_ORANGE);
		break;
	}
	case S_MENU: {
		bool on = !strcmp(a->st.tunnel, "home") || !strcmp(a->st.tunnel, "down");

		button(0, 0, 100, H, "Tunnel", on ? "turn OFF" : "turn ON",
		       on ? &C_GREEN : &C_ORANGE, &C_BLACK);
		button(100, 0, 92, H, "Wi-Fi", "QR code", &C_DARK, &C_WHITE);
		button(192, 0, 92, H, "Lock", NULL, &C_DARK, &C_WHITE);
		break;
	}
	case S_QR: {
		fill(0, 0, W, H, &C_WHITE);
		if (!a->qr_ok) {
			text(10, 44, "No Wi-Fi key set, or too long", &C_BLACK);
			break;
		}
		int px = 2, side = a->qr.size * px, oy = (H - side) / 2, ox = oy < 8 ? 8 : oy;

		for (int y = 0; y < a->qr.size; y++)
			for (int x = 0; x < a->qr.size; x++)
				if (a->qr.m[y][x])
					fill(ox + x * px, oy + y * px, px, px, &C_BLACK);
		text_fit(ox + side + 12, 26, "Scan to join", W - ox - side - 14, &C_BLACK);
		text_fit(ox + side + 12, 48, a->qr_ssid, W - ox - side - 14, &C_BLACK);
		text_fit(ox + side + 12, 70, "tap to close", W - ox - side - 14, &C_GREY);
		break;
	}
	case S_BUSY:
		text_centered(0, W, 44, a->busy_msg, &C_WHITE);
		break;
	}
}

static void lock(struct app *a)
{
	a->screen = S_STATUS;
	a->entry[0] = 0;
	memset(&a->qr, 0, sizeof(a->qr));
	a->qr_ok = false;
}

static void pin_digit(struct app *a, char d, int64_t now)
{
	size_t n = strlen(a->entry);

	if (n + 1 < sizeof(a->entry)) {
		a->entry[n++] = d;
		a->entry[n] = 0;
	}
	if (n < strlen(a->pin))
		return;
	if (!strcmp(a->entry, a->pin)) {
		a->tries = 0;
		a->lockout_s = 0;
		a->entry[0] = 0;
		a->screen = S_MENU;
		return;
	}
	a->entry[0] = 0;
	if (++a->tries >= MAX_TRIES) {
		a->tries = 0;
		a->lockout_s = a->lockout_s ? a->lockout_s * 2 : LOCKOUT_MIN_S;
		if (a->lockout_s > LOCKOUT_MAX_S)
			a->lockout_s = LOCKOUT_MAX_S;
		a->locked_until = now + a->lockout_s * 1000LL;
		a->screen = S_STATUS;
	}
}

static void tap(struct app *a, int x, int y, int64_t now)
{
	switch (a->screen) {
	case S_STATUS:
		if (now < a->locked_until)
			break;
		load_pin(a);
		if (!a->pin[0]) {
			a->msg = "No PIN set: run travel-firstboot";
			a->msg_until = now + 4000;
			break;
		}
		a->entry[0] = 0;
		a->screen = S_PIN;
		break;
	case S_PIN:
		if (x < 5 * PAD_W) {
			int i = (y / PAD_H) * 5 + x / PAD_W;

			if (i >= 0 && i < 10)
				pin_digit(a, "1234567890"[i], now);
		} else if (y >= PAD_H) {
			lock(a);
		}
		break;
	case S_MENU:
		if (x < 100) {
			bool on = !strcmp(a->st.tunnel, "home") || !strcmp(a->st.tunnel, "down");

			snprintf(a->busy_msg, sizeof(a->busy_msg), on ? "Turning tunnel off..." : "Connecting home...");
			a->busy_pid = spawn(on ? TUNNEL_CMD " off" : TUNNEL_CMD " on");
			a->screen = S_BUSY;
		} else if (x < 192) {
			load_qr(a);
			a->screen = S_QR;
		} else {
			lock(a);
		}
		break;
	case S_QR:
		memset(&a->qr, 0, sizeof(a->qr));
		a->screen = S_MENU;
		break;
	case S_BUSY:
		break;
	}
}

/* --- touch ------------------------------------------------------------ */

struct touch { int fd, x, y; bool down; int64_t next_scan; char path[64]; };

static int touch_find(char *path, size_t len)
{
	DIR *d = opendir("/sys/class/input");
	struct dirent *e;
	int found = 0;

	if (!d)
		return 0;
	while (!found && (e = readdir(d))) {
		char np[256], name[128] = "";
		FILE *f;

		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(np, sizeof(np), "/sys/class/input/%.32s/device/name", e->d_name);
		f = fopen(np, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) &&
		    (strstr(name, "CST816") || strstr(name, "cst816") || strstr(name, "Touchscreen"))) {
			snprintf(path, len, "/dev/input/%.32s", e->d_name);
			found = 1;
		}
		fclose(f);
	}
	closedir(d);
	return found;
}

/* returns true once per completed tap, coordinates in *x, *y */
static bool touch_poll(struct touch *t, int64_t now, int *x, int *y)
{
	struct input_event ev[32];
	bool tapped = false;
	ssize_t r;

	if (t->fd < 0) {
		char path[64];

		if (now < t->next_scan)
			return false;
		t->next_scan = now + 2000;
		if (t->path[0])
			snprintf(path, sizeof(path), "%s", t->path);
		else if (!touch_find(path, sizeof(path)))
			return false;
		t->fd = open(path, O_RDONLY | O_NONBLOCK);
		return false;
	}
	while ((r = read(t->fd, ev, sizeof(ev))) > 0)
		for (int i = 0; i < (int)(r / sizeof(ev[0])); i++) {
			if (ev[i].type == EV_ABS && ev[i].code == ABS_X)
				t->x = ev[i].value;
			else if (ev[i].type == EV_ABS && ev[i].code == ABS_Y)
				t->y = ev[i].value;
			else if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH) {
				if (!ev[i].value && t->down) {
					tapped = true;
					*x = t->x;
					*y = t->y;
				}
				t->down = ev[i].value != 0;
			}
		}
	if (r < 0 && errno != EAGAIN) {
		close(t->fd);
		t->fd = -1;
		t->down = false;
	}
	return tapped;
}

/* --- framebuffer ------------------------------------------------------ */

struct fbdev {
	int fd;
	uint8_t *mem, *stage;
	size_t size;
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	int rotation;
};

static int fb_open(struct fbdev *fb, const char *path, int rotation)
{
	int want_w = W, want_h = H;

	fb->fd = open(path, O_RDWR);
	if (fb->fd < 0)
		return -errno;
	if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->var) ||
	    ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->fix)) {
		close(fb->fd);
		return -EIO;
	}
	if (rotation == 90 || rotation == 270) {
		want_w = H;
		want_h = W;
	}
	if (fb->var.bits_per_pixel != 16 || fb->var.xres != (unsigned)want_w ||
	    fb->var.yres != (unsigned)want_h) {
		fprintf(stderr, "%s is %ux%u @ %u bpp, need %dx%d @ 16\n", path,
			fb->var.xres, fb->var.yres, fb->var.bits_per_pixel, want_w, want_h);
		close(fb->fd);
		return -EINVAL;
	}
	fb->size = (size_t)fb->fix.line_length * fb->var.yres;
	fb->mem = mmap(NULL, fb->size, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
	if (fb->mem == MAP_FAILED) {
		close(fb->fd);
		return -errno;
	}
	fb->stage = calloc(1, fb->size);
	fb->rotation = rotation;
	return fb->stage ? 0 : -ENOMEM;
}

static void fb_blit(struct fbdev *fb)
{
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			const uint8_t *p = canvas[y][x];
			int fx = x, fy = y;

			if (fb->rotation == 90) {
				fx = H - 1 - y;
				fy = x;
			} else if (fb->rotation == 180) {
				fx = W - 1 - x;
				fy = H - 1 - y;
			} else if (fb->rotation == 270) {
				fx = y;
				fy = W - 1 - x;
			}
			*(uint16_t *)(fb->stage + fy * fb->fix.line_length + fx * 2) =
				((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3);
		}
	memcpy(fb->mem, fb->stage, fb->size);
}

static void set_brightness(int level)
{
	glob_t g;

	if (level < 0)
		return;
	if (glob("/sys/class/backlight/*/brightness", 0, NULL, &g) == 0)
		for (size_t i = 0; i < g.gl_pathc; i++) {
			FILE *f = fopen(g.gl_pathv[i], "w");

			if (f) {
				fprintf(f, "%d\n", level);
				fclose(f);
			}
		}
	globfree(&g);
}

static int write_ppm(const char *prefix, const char *name)
{
	char path[256];
	FILE *f;

	snprintf(path, sizeof(path), "%s-%s.ppm", prefix, name);
	f = fopen(path, "wb");
	if (!f)
		return -errno;
	fprintf(f, "P6\n%d %d\n255\n", W, H);
	fwrite(canvas, 1, sizeof(canvas), f);
	fclose(f);
	return 0;
}

static int render_test(const char *prefix)
{
	struct app a = { 0 };

	snprintf(a.st.uplink, sizeof(a.st.uplink), "Marriott_Guest (wifi)");
	snprintf(a.st.clients, sizeof(a.st.clients), "3");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "home");
	draw(&a, 0); write_ppm(prefix, "status-home");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "off");
	draw(&a, 0); write_ppm(prefix, "status-off");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "down");
	a.locked_until = 25000;
	draw(&a, 0); write_ppm(prefix, "status-down-lockout");
	a.locked_until = 0;
	snprintf(a.pin, sizeof(a.pin), "482915");
	snprintf(a.entry, sizeof(a.entry), "48");
	a.screen = S_PIN;
	draw(&a, 0); write_ppm(prefix, "pin");
	a.screen = S_MENU;
	draw(&a, 0); write_ppm(prefix, "menu");
	a.screen = S_QR;
	snprintf(a.qr_ssid, sizeof(a.qr_ssid), "TravelAndChill");
	a.qr_ok = qr_encode(&a.qr, "WIFI:T:WPA;S:TravelAndChill;P:example-passphrase-123;;", -1) == 0;
	draw(&a, 0); write_ppm(prefix, "qr");
	a.screen = S_BUSY;
	snprintf(a.busy_msg, sizeof(a.busy_msg), "Connecting home...");
	draw(&a, 0); write_ppm(prefix, "busy");
	return 0;
}

int main(int argc, char **argv)
{
	const char *fbpath = "/dev/fb0", *test = NULL;
	struct app a = { .brightness = 8 };
	struct touch t = { .fd = -1 };
	struct fbdev fb = { 0 };
	int rotation = 0, opt;

	while ((opt = getopt(argc, argv, "f:r:b:i:t:")) != -1) {
		switch (opt) {
		case 'f': fbpath = optarg; break;
		case 'r': rotation = atoi(optarg); break;
		case 'b': a.brightness = atoi(optarg); break;
		case 'i': snprintf(t.path, sizeof(t.path), "%s", optarg); break;
		case 't': test = optarg; break;
		default:
			fprintf(stderr, "usage: slate-panel [-f fb] [-r rot] [-b brightness] [-i evdev] [-t prefix]\n");
			return 2;
		}
	}
	if (test)
		return render_test(test);

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	for (int i = 0; i < 60 && fb_open(&fb, fbpath, rotation) && !stop; i++)
		sleep(1);
	if (!fb.mem) {
		fprintf(stderr, "no usable framebuffer at %s\n", fbpath);
		return 1;
	}
	set_brightness(a.brightness);
	a.last_touch = now_ms();

	while (!stop) {
		int64_t now = now_ms();
		struct pollfd pfd = { .fd = t.fd, .events = POLLIN };
		int x = 0, y = 0, st;

		if (a.status_pid > 0 && waitpid(a.status_pid, &st, WNOHANG) == a.status_pid) {
			a.status_pid = 0;
			read_status(&a);
		}
		if (a.status_pid <= 0 && now >= a.next_status) {
			a.status_pid = spawn(STATUS_HELPER " > " STATUS_FILE ".tmp && mv " STATUS_FILE ".tmp " STATUS_FILE);
			a.next_status = now + STATUS_EVERY_MS;
		}
		if (a.busy_pid > 0 && waitpid(a.busy_pid, &st, WNOHANG) == a.busy_pid) {
			a.busy_pid = 0;
			a.next_status = 0;
			a.st.tunnel[0] = 0;
			a.last_touch = now;
			lock(&a);
		}

		if (touch_poll(&t, now, &x, &y)) {
			a.last_touch = now;
			if (a.dimmed) {
				a.dimmed = false;
				set_brightness(a.brightness);
			} else {
				tap(&a, x, y, now);
			}
		}
		if (a.screen != S_STATUS && a.screen != S_BUSY && now - a.last_touch > AUTOLOCK_MS)
			lock(&a);
		if (!a.dimmed && now - a.last_touch > DIM_MS) {
			a.dimmed = true;
			set_brightness(a.brightness > 1 ? 1 : a.brightness);
		}

		draw(&a, now);
		fb_blit(&fb);
		poll(&pfd, t.fd >= 0 ? 1 : 0, 200);
	}
	memset(fb.mem, 0, fb.size);
	return 0;
}
