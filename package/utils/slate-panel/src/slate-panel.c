// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * slate-panel - travel-router panel for the GL.iNet Slate 7 (GL-BE3600)
 * side screen (284x76 RGB565 /dev/fb0, CST816S touch on evdev).
 *
 * Screens:
 *   STATUS  tunnel state, uplink, client count. Shown while locked.
 *   PIN     2x5 digit pad. Needed before anything below is reachable.
 *   MENU    [Tunnel on/off] [Uplink] [Wi-Fi QR] [Lock]
 *   UPLINK  nearby networks; tap a saved or open one to join it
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
 *               [-l]          light theme (dark text on white)
 *               [-q]          print the Wi-Fi join QR code as rows of 0/1 and exit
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

#include "panel_font.h"
#include "qr.h"

#define W 284
#define H 76

#define STATUS_HELPER	"/usr/libexec/slate-panel-status"
#define STATUS_FILE	"/tmp/slate-panel.status"
#define PIN_FILE	"/etc/slate-panel.pin"
#define TUNNEL_CMD	"/usr/bin/home-tunnel"
#define UPLINK_HELPER	"/usr/libexec/slate-panel-uplink"
#define SCAN_FILE	"/tmp/slate-panel.scan"

#define STATUS_EVERY_MS	5000
#define AUTOLOCK_MS	30000
#define MAX_TRIES	5
#define LOCKOUT_MIN_S	30
#define LOCKOUT_MAX_S	900

struct rgb { uint8_t r, g, b; };
/* C_BG..C_CARD_HI follow the theme; the rest are fixed */
static const struct rgb C_BLACK = { 0, 0, 0 }, C_WHITE = { 255, 255, 255 },
	C_INK = { 10, 12, 16 }, C_GREEN = { 64, 196, 112 }, C_AMBER = { 242, 166, 60 },
	C_RED = { 236, 82, 82 };
static struct rgb C_BG = { 0, 0, 0 }, C_TEXT = { 255, 255, 255 }, C_DIM = { 190, 196, 208 },
	C_CARD = { 30, 33, 40 }, C_CARD_HI = { 58, 63, 75 }, C_BLUE = { 96, 165, 255 },
	C_WARN = { 242, 166, 60 }, C_OK = { 64, 196, 112 }, C_BAD = { 236, 82, 82 };

static bool card_outline = true;	/* see card() */

/* The panel shows dark colours washed out; a white background reads better */
static void theme_light(void)
{
	card_outline = false;
	C_BG = (struct rgb){ 255, 255, 255 };
	C_TEXT = (struct rgb){ 10, 12, 16 };
	C_DIM = (struct rgb){ 84, 92, 108 };
	C_CARD = (struct rgb){ 226, 230, 238 };
	C_CARD_HI = (struct rgb){ 186, 192, 204 };
	C_BLUE = (struct rgb){ 20, 92, 200 };
	C_WARN = (struct rgb){ 168, 92, 0 };
	C_OK = (struct rgb){ 14, 122, 62 };
	C_BAD = (struct rgb){ 196, 32, 32 };
}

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

static void put(int x, int y, const struct rgb *c, int a)
{
	uint8_t *px;

	if (a <= 0 || x < 0 || x >= W || y < 0 || y >= H)
		return;
	px = canvas[y][x];
	px[0] += (c->r - px[0]) * a / 255;
	px[1] += (c->g - px[1]) * a / 255;
	px[2] += (c->b - px[2]) * a / 255;
}

static void fill(int x0, int y0, int w, int h, const struct rgb *c)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			put(x, y, c, 255);
}

/* filled rectangle with radius-r corners, 4x4 supersampled edges */
static void rrect(int x0, int y0, int w, int h, int r, const struct rgb *c)
{
	if (r * 2 > w)
		r = w / 2;
	if (r * 2 > h)
		r = h / 2;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			int cx = x < r ? r : x >= w - r ? w - r : -1;
			int cy = y < r ? r : y >= h - r ? h - r : -1;
			int n = 0;

			if (cx < 0 || cy < 0) {
				put(x0 + x, y0 + y, c, 255);
				continue;
			}
			/* subsample centres in 1/8 px against the corner circle */
			for (int sy = 1; sy < 8; sy += 2)
				for (int sx = 1; sx < 8; sx += 2) {
					int dx = x * 8 + sx - cx * 8, dy = y * 8 + sy - cy * 8;

					n += dx * dx + dy * dy <= r * r * 64;
				}
			put(x0 + x, y0 + y, c, n * 255 / 16);
		}
}

/* ASCII only; col NULL measures. Returns the pen x after the text */
static int text(const struct pf_face *f, int pen_x, int base_y, const char *s,
		const struct rgb *col)
{
	int x16 = pen_x * 16;

	for (; *s; s++) {
		unsigned char ch = *s >= 32 && *s < 127 ? *s : '?';
		const struct pf_glyph *g = &f->glyphs[ch - 32];
		const uint8_t *bm = f->pixels + g->off;

		for (int j = 0; col && j < g->h; j++)
			for (int i = 0; i < g->w; i++)
				put((x16 >> 4) + g->bx + i, base_y + g->by + j, col,
				    bm[j * g->w + i]);
		x16 += g->adv16;
	}
	return (x16 + 15) >> 4;
}

static void text_centered(const struct pf_face *f, int x0, int w, int base_y,
			  const char *s, const struct rgb *col)
{
	text(f, x0 + (w - text(f, 0, 0, s, NULL)) / 2, base_y, s, col);
}

static void text_right(const struct pf_face *f, int x1, int base_y, const char *s,
		       const struct rgb *col)
{
	text(f, x1 - text(f, 0, 0, s, NULL), base_y, s, col);
}

/* draw s, cut with ".." if wider than max_w */
static void text_fit(const struct pf_face *f, int x, int base_y, const char *s,
		     int max_w, const struct rgb *col)
{
	char buf[80];
	int n;

	snprintf(buf, sizeof(buf), "%s", s);
	n = strlen(buf);
	while (n > 2 && text(f, 0, 0, buf, NULL) > max_w) {
		n--;
		buf[n] = 0;
		buf[n - 1] = '.';
		buf[n - 2] = '.';
	}
	text(f, x, base_y, buf, col);
}

/* four signal bars, 22x14, level 0-4 lit */
static void bars(int x, int y, int level, const struct rgb *on)
{
	for (int i = 0; i < 4; i++) {
		int h = 5 + i * 3;

		rrect(x + i * 6, y + 14 - h, 4, h, 1, i < level ? on : &C_CARD_HI);
	}
}

/* padlock, 11x14 */
static void padlock(int x, int y, const struct rgb *c, const struct rgb *bg)
{
	rrect(x + 1, y, 9, 10, 4, c);
	rrect(x + 3, y + 2, 5, 8, 2, bg);
	rrect(x, y + 6, 11, 8, 2, c);
}

/* Neutral card. In the dark theme it is an outline on the background: the
 * panel lifts dark greys so far that a filled dark card swallows its label.
 */
static void card(int x, int y, int w, int h)
{
	if (card_outline) {
		rrect(x, y, w, h, 7, &C_CARD_HI);
		rrect(x + 1, y + 1, w - 2, h - 2, 6, &C_BG);
	} else {
		rrect(x, y, w, h, 7, &C_CARD);
	}
}

/* a key or tile: rounded card with up to two centred lines */
static void tile(int x, int y, int w, int h, const struct rgb *bg,
		 const struct pf_face *f1, const char *l1, const struct rgb *c1,
		 const struct pf_face *f2, const char *l2, const struct rgb *c2)
{
	if (bg == &C_CARD)
		card(x, y, w, h);
	else
		rrect(x, y, w, h, 7, bg);
	if (l1 && l2) {
		int gap = 5, th = f1->ascent + gap + f2->ascent;
		int top = y + (h - th) / 2;

		text_centered(f1, x, w, top + f1->ascent - 1, l1, c1);
		text_centered(f2, x, w, top + th - 1, l2, c2);
	} else if (l1) {
		text_centered(f1, x, w, y + (h + f1->ascent) / 2 - 2, l1, c1);
	}
}

/* --- state ------------------------------------------------------------ */

enum screen { S_STATUS, S_PIN, S_MENU, S_UPLINK, S_QR, S_BUSY };

struct status {
	char tunnel[16];	/* home | off | down | paused | signin | direct */
	bool want_on;		/* the tunnel switch itself */
	char uplink[64];
	char clients[8];
	int bars;		/* Wi-Fi uplink signal 0-4, -1 if not Wi-Fi */
};

#define MAX_NETS 8
struct net {
	int line;		/* 1-based line in SCAN_FILE */
	int bars;
	char flag[8];		/* inuse | saved | open | locked */
	char ssid[40];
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
	pid_t status_pid, busy_pid, scan_pid;
	char busy_msg[40];
	struct net nets[MAX_NETS];
	int nnet, page;
	struct qr qr;
	char qr_ssid[40];
	bool qr_ok;
	bool dimmed;		/* backlight off after the idle timeout */
	int timeout_s;		/* 0 = stay on */
	char seen_tunnel[16];
	int brightness;
	const char *msg;	/* one-line notice */
	int64_t msg_until;
};

/* SCAN_FILE lines: bars|flag|radio|ssid (the SSID may itself contain '|') */
static void read_scan(struct app *a)
{
	FILE *f = fopen(SCAN_FILE, "r");
	char line[160];
	int ln = 0;

	a->nnet = 0;
	if (!f)
		return;
	while (a->nnet < MAX_NETS && fgets(line, sizeof(line), f)) {
		struct net *n = &a->nets[a->nnet];
		char *p1, *p2, *p3;

		ln++;
		line[strcspn(line, "\r\n")] = 0;
		if (!(p1 = strchr(line, '|')) || !(p2 = strchr(p1 + 1, '|')) ||
		    !(p3 = strchr(p2 + 1, '|')) || !p3[1])
			continue;
		*p2 = 0;
		n->line = ln;
		n->bars = atoi(line);
		snprintf(n->flag, sizeof(n->flag), "%s", p1 + 1);
		snprintf(n->ssid, sizeof(n->ssid), "%s", p3 + 1);
		a->nnet++;
	}
	fclose(f);
}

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
		else if (!strcmp(line, "mode"))
			a->st.want_on = !strcmp(v, "on");
		else if (!strcmp(line, "bars"))
			a->st.bars = atoi(v);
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
#define SIDE_X (5 * PAD_W)		/* right-hand column of PIN / uplink screens */
#define ROW_H 37
#define ROWS 2

static bool tunnel_on(const struct app *a)
{
	return a->st.want_on;
}

static void draw_status(struct app *a, int64_t now)
{
	const struct rgb *tc = &C_AMBER, *nc = &C_DIM;
	const char *cap = "TUNNEL", *word = "OFF", *note = NULL;
	char buf[96];
	int x = 126, xr = W - 6;

	if (!strcmp(a->st.tunnel, "home")) {
		tc = &C_GREEN;
		word = "HOME";
	} else if (!strcmp(a->st.tunnel, "down")) {
		tc = &C_RED;
		word = "DOWN";
		note = "No internet until it reconnects";
	} else if (!strcmp(a->st.tunnel, "paused")) {
		tc = &C_RED;
		cap = "HOME ROUTES";
		word = "PAUSED";
		note = "Same addresses as home";
	} else if (!strcmp(a->st.tunnel, "signin")) {
		cap = "HOTEL WI-FI";
		word = "SIGN IN";
		note = "Open any site to sign in";
	} else if (!strcmp(a->st.tunnel, "direct")) {
		word = "WAITING";
		note = "Home unreachable, going direct";
	} else if (!a->st.tunnel[0]) {
		tc = &C_CARD_HI;
		cap = "";
		word = "...";
	}
	rrect(4, 4, 112, 68, 9, tc);
	text_centered(&pf_small, 4, 112, 26, cap, &C_INK);
	text_centered(&pf_big, 4, 112, 54, word, &C_INK);

	text(&pf_small, x, 19, "UPLINK", &C_DIM);
	if (a->st.bars >= 0)
		bars(xr - 22, 6, a->st.bars, &C_TEXT);
	text_fit(&pf_body, x, 43, a->st.uplink[0] ? a->st.uplink : "No internet", xr - x,
		 a->st.uplink[0] ? &C_TEXT : &C_WARN);

	if (a->msg && now < a->msg_until) {
		note = a->msg;
		nc = &C_WARN;
	} else if (now < a->locked_until) {
		snprintf(buf, sizeof(buf), "Locked for %d s", (int)((a->locked_until - now) / 1000) + 1);
		note = buf;
		nc = &C_BAD;
	} else if (note) {
		nc = tc == &C_RED ? &C_BAD : &C_WARN;
	}
	if (note) {
		text_fit(&pf_small, x, 65, note, xr - x, nc);
	} else {
		snprintf(buf, sizeof(buf), "%s device%s", a->st.clients[0] ? a->st.clients : "0",
			 !strcmp(a->st.clients, "1") ? "" : "s");
		text(&pf_small, x, 65, buf, &C_DIM);
		text_right(&pf_small, xr, 65, "unlock", &C_DIM);
		padlock(xr - text(&pf_small, 0, 0, "unlock", NULL) - 16, 53, &C_DIM, &C_BG);
	}
}

static void draw_uplink(struct app *a, int64_t now)
{
	int pages = (a->nnet + ROWS - 1) / ROWS;

	if (a->msg && now < a->msg_until) {
		/* two lines, split at the newline */
		const char *nl = strchr(a->msg, '\n');
		char l1[48];

		snprintf(l1, sizeof(l1), "%.*s", nl ? (int)(nl - a->msg) : 47, a->msg);
		text_centered(&pf_body, 0, SIDE_X, nl ? 32 : 43, l1, &C_TEXT);
		if (nl)
			text_centered(&pf_small, 0, SIDE_X, 54, nl + 1, &C_WARN);
	} else if (a->scan_pid > 0) {
		text_centered(&pf_body, 0, SIDE_X, 43, "Looking for networks...", &C_DIM);
	} else if (!a->nnet) {
		text_centered(&pf_body, 0, SIDE_X, 43, "No networks found", &C_DIM);
	}
	for (int i = 0; i < ROWS && !(a->msg && now < a->msg_until) && a->scan_pid <= 0; i++) {
		const struct net *n = a->page * ROWS + i < a->nnet ? &a->nets[a->page * ROWS + i] : NULL;
		const struct rgb *fc = &C_DIM;
		const char *flag = "locked";
		int y = 2 + i * ROW_H, fw;

		if (!n)
			break;
		if (!strcmp(n->flag, "inuse")) {
			fc = &C_OK;
			flag = "in use";
		} else if (!strcmp(n->flag, "saved")) {
			fc = &C_OK;
			flag = "saved";
		} else if (!strcmp(n->flag, "open")) {
			fc = &C_BLUE;
			flag = "open";
		}
		card(2, y, SIDE_X - 4, ROW_H - 2);
		bars(11, y + 10, n->bars, &C_TEXT);
		fw = text(&pf_small, 0, 0, flag, NULL);
		text(&pf_small, SIDE_X - 12 - fw, y + 22, flag, fc);
		text_fit(&pf_body, 42, y + 23, n->ssid, SIDE_X - 12 - fw - 8 - 42, &C_TEXT);
	}
	tile(SIDE_X, 2, W - SIDE_X - 2, ROW_H - 2, &C_CARD, &pf_small,
	     pages > 1 ? "More" : "Rescan", &C_TEXT, NULL, NULL, NULL);
	tile(SIDE_X, 2 + ROW_H, W - SIDE_X - 2, ROW_H - 2, &C_CARD, &pf_small, "Back", &C_WARN,
	     NULL, NULL, NULL);
}

static void draw(struct app *a, int64_t now)
{
	fill(0, 0, W, H, &C_BG);
	switch (a->screen) {
	case S_STATUS:
		draw_status(a, now);
		break;
	case S_PIN: {
		static const char digits[] = "1234567890";
		int n = strlen(a->entry), want = strlen(a->pin);

		for (int i = 0; i < 10; i++) {
			char l[2] = { digits[i], 0 };

			tile((i % 5) * PAD_W + 2, (i / 5) * PAD_H + 2, PAD_W - 3, PAD_H - 3, &C_CARD,
			     &pf_big, l, &C_TEXT, NULL, NULL, NULL);
		}
		/* right column: progress dots on top, back below */
		for (int i = 0; i < want; i++)
			rrect(SIDE_X + 5 + (i % 4) * 10, 10 + (i / 4) * 11, 7, 7, 3,
			      i < n ? &C_OK : &C_CARD_HI);
		tile(SIDE_X, PAD_H + 2, W - SIDE_X - 2, PAD_H - 3, &C_CARD, &pf_small, "Back",
		     &C_WARN, NULL, NULL, NULL);
		break;
	}
	case S_MENU: {
		bool on = tunnel_on(a);

		tile(3, 4, 68, 68, on ? &C_GREEN : &C_AMBER, &pf_small, "TUNNEL", &C_INK,
		     &pf_big, on ? "ON" : "OFF", &C_INK);
		tile(73, 4, 68, 68, &C_CARD, &pf_small, "UPLINK", &C_DIM, &pf_body, "Change", &C_TEXT);
		tile(143, 4, 68, 68, &C_CARD, &pf_small, "WI-FI", &C_DIM, &pf_body, "QR code", &C_TEXT);
		tile(213, 4, 68, 68, &C_CARD, &pf_small, "SCREEN", &C_DIM, &pf_body, "Lock", &C_TEXT);
		break;
	}
	case S_UPLINK:
		draw_uplink(a, now);
		break;
	case S_QR: {
		fill(0, 0, W, H, &C_WHITE);
		if (!a->qr_ok) {
			text(&pf_body, 10, 43, "No Wi-Fi key set, or too long", &C_BLACK);
			break;
		}
		int px = 2, side = a->qr.size * px, oy = (H - side) / 2, ox = oy < 8 ? 8 : oy;
		int tx = ox + side + 14;

		for (int y = 0; y < a->qr.size; y++)
			for (int x = 0; x < a->qr.size; x++)
				if (a->qr.m[y][x])
					fill(ox + x * px, oy + y * px, px, px, &C_BLACK);
		text(&pf_small, tx, 21, "SCAN TO JOIN", &C_DIM);
		text_fit(&pf_big, tx, 47, a->qr_ssid, W - tx - 4, &C_INK);
		text(&pf_small, tx, 66, "Tap to close", &C_DIM);
		break;
	}
	case S_BUSY:
		text_centered(&pf_body, 0, W, 43, a->busy_msg, &C_TEXT);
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

static void start_scan(struct app *a)
{
	a->nnet = 0;
	a->page = 0;
	if (a->scan_pid <= 0)
		a->scan_pid = spawn(UPLINK_HELPER " scan");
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
		if (x < SIDE_X) {
			int i = (y / PAD_H) * 5 + x / PAD_W;

			if (i >= 0 && i < 10)
				pin_digit(a, "1234567890"[i], now);
		} else if (y >= PAD_H) {
			lock(a);
		}
		break;
	case S_MENU:
		if (x < 72) {
			bool on = tunnel_on(a);

			snprintf(a->busy_msg, sizeof(a->busy_msg), on ? "Turning tunnel off..." : "Connecting home...");
			a->busy_pid = spawn(on ? TUNNEL_CMD " off" : TUNNEL_CMD " on");
			a->screen = S_BUSY;
		} else if (x < 142) {
			a->msg_until = 0;
			start_scan(a);
			a->screen = S_UPLINK;
		} else if (x < 212) {
			load_qr(a);
			a->screen = S_QR;
		} else {
			lock(a);
		}
		break;
	case S_UPLINK:
		if (x >= SIDE_X) {
			if (y >= ROW_H) {
				a->screen = S_MENU;
			} else if (a->nnet > ROWS) {
				a->page = (a->page + 1) % ((a->nnet + ROWS - 1) / ROWS);
			} else {
				start_scan(a);
			}
		} else if (a->scan_pid <= 0 && now >= a->msg_until) {
			int i = a->page * ROWS + y / ROW_H;
			char cmd[96];

			if (i >= a->nnet)
				break;
			if (!strcmp(a->nets[i].flag, "locked")) {
				a->msg = "This one needs a password\nOn your phone: http://192.168.111.1";
				a->msg_until = now + 3500;
				break;
			}
			/* by line number: the SSID itself never reaches a shell */
			snprintf(cmd, sizeof(cmd), UPLINK_HELPER " join %d", a->nets[i].line);
			snprintf(a->busy_msg, sizeof(a->busy_msg), "Joining %.20s...", a->nets[i].ssid);
			a->busy_pid = spawn(cmd);
			a->screen = S_BUSY;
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
	struct app a = { .st.bars = 3 };
	static const struct net demo[] = {
		{ 1, 4, "inuse", "Marriott_Guest" }, { 2, 3, "saved", "James iPhone" },
		{ 3, 3, "open", "Lobby Free WiFi" }, { 4, 1, "locked", "CONF-ROOM-5G" },
	};

	snprintf(a.st.uplink, sizeof(a.st.uplink), "Marriott_Guest");
	snprintf(a.st.clients, sizeof(a.st.clients), "3");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "home");
	draw(&a, 0); write_ppm(prefix, "status-home");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "off");
	draw(&a, 0); write_ppm(prefix, "status-off");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "signin");
	draw(&a, 0); write_ppm(prefix, "status-signin");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "paused");
	snprintf(a.st.uplink, sizeof(a.st.uplink), "Wired");
	a.st.bars = -1;
	draw(&a, 0); write_ppm(prefix, "status-paused");
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "down");
	a.st.uplink[0] = 0;
	a.locked_until = 25000;
	draw(&a, 0); write_ppm(prefix, "status-down-lockout");
	a.locked_until = 0;
	a.st.want_on = false;
	snprintf(a.st.tunnel, sizeof(a.st.tunnel), "off");
	snprintf(a.pin, sizeof(a.pin), "482915");
	snprintf(a.entry, sizeof(a.entry), "48");
	a.screen = S_PIN;
	draw(&a, 0); write_ppm(prefix, "pin");
	a.screen = S_MENU;
	draw(&a, 0); write_ppm(prefix, "menu");
	a.screen = S_UPLINK;
	memcpy(a.nets, demo, sizeof(demo));
	a.nnet = 4;
	draw(&a, 0); write_ppm(prefix, "uplink");
	a.msg = "This one needs a password\nOn your phone: http://192.168.111.1";
	a.msg_until = 1;
	draw(&a, 0); write_ppm(prefix, "uplink-msg");
	a.msg = NULL;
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
	struct app a = { .brightness = 5, .timeout_s = 60, .st.bars = -1 };
	struct touch t = { .fd = -1 };
	struct fbdev fb = { 0 };
	int rotation = 0, opt;
	bool print_qr = false;

	while ((opt = getopt(argc, argv, "f:r:b:i:t:s:ql")) != -1) {
		switch (opt) {
		case 'f': fbpath = optarg; break;
		case 'r': rotation = atoi(optarg); break;
		case 'b': a.brightness = atoi(optarg); break;
		case 's': a.timeout_s = atoi(optarg); break;
		case 'i': snprintf(t.path, sizeof(t.path), "%s", optarg); break;
		case 't': test = optarg; break;
		case 'q': print_qr = true; break;
		case 'l': theme_light(); break;
		default:
			fprintf(stderr, "usage: slate-panel [-f fb] [-r rot] [-b brightness] [-s screen-off-seconds] [-l] [-i evdev] [-t prefix] [-q]\n");
			return 2;
		}
	}
	if (test)
		return render_test(test);
	if (print_qr) {
		/* the Wi-Fi join code as rows of 0/1, for the web page */
		load_qr(&a);
		for (int y = 0; a.qr_ok && y < a.qr.size; y++) {
			for (int x = 0; x < a.qr.size; x++)
				putchar(a.qr.m[y][x] ? '1' : '0');
			putchar('\n');
		}
		return a.qr_ok ? 0 : 1;
	}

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
			/* something changed that the owner should see (sign-in needed,
			 * tunnel down, back online): light the screen for one timeout */
			if (strcmp(a.seen_tunnel, a.st.tunnel)) {
				if (a.seen_tunnel[0] && a.dimmed) {
					a.dimmed = false;
					a.last_touch = now;
					set_brightness(a.brightness);
				}
				snprintf(a.seen_tunnel, sizeof(a.seen_tunnel), "%s", a.st.tunnel);
			}
		}
		if (a.status_pid <= 0 && now >= a.next_status) {
			a.status_pid = spawn(STATUS_HELPER " > " STATUS_FILE ".tmp && mv " STATUS_FILE ".tmp " STATUS_FILE);
			a.next_status = now + STATUS_EVERY_MS;
		}
		if (a.scan_pid > 0 && waitpid(a.scan_pid, &st, WNOHANG) == a.scan_pid) {
			a.scan_pid = 0;
			read_scan(&a);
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
		if (a.timeout_s > 0 && !a.dimmed && a.screen != S_BUSY &&
		    now - a.last_touch > a.timeout_s * 1000LL) {
			/* screen off; the first touch only wakes it */
			a.dimmed = true;
			lock(&a);
			set_brightness(0);
		}

		draw(&a, now);
		fb_blit(&fb);
		poll(&pfd, t.fd >= 0 ? 1 : 0, 200);
	}
	memset(fb.mem, 0, fb.size);
	return 0;
}
