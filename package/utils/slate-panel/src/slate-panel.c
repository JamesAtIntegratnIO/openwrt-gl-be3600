// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * slate-panel - travel-router panel for the GL.iNet Slate 7 (GL-BE3600)
 * side screen (284x76 RGB565 /dev/fb0, CST816S touch on evdev).
 *
 * A row of cards; swipe left/right to move between them, swipe down for the
 * screen sheet (brightness, lock, restart), swipe up to close it.
 *
 *   Overview   clock, download/upload speed, CPU, memory, and which links
 *              are up (cable, Wi-Fi repeater, phone, home tunnel)
 *   Tunnel     home tunnel state and its on/off button
 *   Internet   the uplink in use; tap for the list of nearby networks
 *   Connect    cable / repeater / phone tether picker
 *   Wi-Fi      one card per private SSID: QR code, name, key
 *   Ads        adblock list size and on/off      (if adblock is installed)
 *   Threats    banIP list size and on/off        (if banIP is installed)
 *   Devices    connected Wi-Fi clients
 *   System     CPU, memory, temperature, uptime, firmware slot and release
 *
 * Looking is free. Anything that changes the router, shows the Wi-Fi key or
 * names devices asks for the PIN (/etc/slate-panel.pin, digits, 0600) first.
 * With no PIN file those actions are refused. Wrong PINs: 5 tries, then a
 * lockout that doubles from 30 s up to 15 min. Unlocked, the panel locks
 * itself again after 30 s without a touch.
 *
 * Status comes from /usr/libexec/slate-panel-status (shell), run in the
 * background every 5 s so a slow command never blocks the touch loop. Speeds,
 * CPU and memory are read from /proc and /sys once a second.
 *
 *   slate-panel [-f /dev/fb0] [-r 0|90|180|270] [-b brightness]
 *               [-i /dev/input/eventN] [-s screen-off-seconds]
 *               [-t prefix]   render every screen to prefix-NAME.ppm and exit
 *               [-l]          light theme
 *               [-q]          print the Wi-Fi join QR code as rows of 0/1 and exit
 *               [-S what]     draw the boot|stop|upgrade splash once and exit
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "panel_font.h"
#include "panel_logo.h"
#include "qr.h"

#define W 284
#define H 76

#define STATUS_HELPER	"/usr/libexec/slate-panel-status"
#define STATUS_FILE	"/tmp/slate-panel.status"
#define PIN_FILE	"/etc/slate-panel.pin"
#define TUNNEL_CMD	"/usr/bin/home-tunnel"
#define UPDATE_CMD	"/usr/libexec/travel-update"
#define UPLINK_HELPER	"/usr/libexec/slate-panel-uplink"
#define SCAN_FILE	"/tmp/slate-panel.scan"
#define SWITCH_FILE	"/tmp/slate-panel.switch"

#define STATUS_EVERY_MS	5000
#define AUTOLOCK_MS	30000
#define MAX_TRIES	5
#define LOCKOUT_MIN_S	30
#define LOCKOUT_MAX_S	900
#define ANIM_MS		170
#define SWIPE_PX	40	/* horizontal travel that turns a drag into a card change */
#define TAP_PX		14	/* more movement than this is not a tap */

/* --- theme: Night Shift Ledger tokens, nothing else picks a colour -------- */

struct rgb { uint8_t r, g, b; };
struct theme {
	struct rgb ground, well, panel, raise, line, text, said, dim, faint, ok, warn, bad;
	struct rgb paper, ink;	/* the QR code: always dark on light */
};
static struct theme T = {
	.ground = { 0x0a, 0x0c, 0x10 }, .well = { 0x14, 0x17, 0x1d }, .panel = { 0x1d, 0x21, 0x26 },
	.raise = { 0x26, 0x2a, 0x30 }, .line = { 0x39, 0x3e, 0x43 }, .text = { 0xf3, 0xf7, 0xfc },
	.said = { 0xcf, 0xd5, 0xdc }, .dim = { 0xac, 0xb2, 0xb9 }, .faint = { 0x8d, 0x93, 0x9a },
	.ok = { 0x42, 0xc1, 0x61 }, .warn = { 0xcf, 0x9a, 0x43 }, .bad = { 0xf4, 0x79, 0x83 },
	.paper = { 0xf3, 0xf7, 0xfc }, .ink = { 0x0a, 0x0c, 0x10 },
};

static void theme_light(void)
{
	T = (struct theme){
		.ground = { 0xde, 0xe2, 0xe7 }, .well = { 0xd2, 0xd7, 0xdd }, .panel = { 0xe8, 0xeb, 0xf1 },
		.raise = { 0xf3, 0xf7, 0xfc }, .line = { 0xac, 0xb2, 0xb9 }, .text = { 0x0a, 0x0c, 0x10 },
		.said = { 0x26, 0x2a, 0x30 }, .dim = { 0x39, 0x3e, 0x43 }, .faint = { 0x51, 0x56, 0x5c },
		.ok = { 0x00, 0x6c, 0x24 }, .warn = { 0x76, 0x4f, 0x00 }, .bad = { 0x8f, 0x36, 0x40 },
		.paper = { 0xf3, 0xf7, 0xfc }, .ink = { 0x0a, 0x0c, 0x10 },
	};
}

static struct rgb mix(struct rgb a, struct rgb b, float t)
{
	return (struct rgb){ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t };
}

static uint8_t canvas[H][W][3], buf_a[H][W][3], buf_b[H][W][3];
static uint8_t (*cv)[W][3] = canvas;	/* where drawing goes */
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
	if (a > 255)
		a = 255;
	px = cv[y][x];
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

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* coverage from a signed distance (negative inside), one pixel of antialias */
static void cover(int x, int y, const struct rgb *c, float d)
{
	put(x, y, c, (int)(clampf(0.5f - d, 0, 1) * 255 + 0.5f));
}

static float sd_rbox(float px, float py, float x0, float y0, float x1, float y1, float r)
{
	float hw = (x1 - x0) / 2, hh = (y1 - y0) / 2;
	float qx = fabsf(px - (x0 + hw)) - hw + r, qy = fabsf(py - (y0 + hh)) - hh + r;
	float ox = fmaxf(qx, 0), oy = fmaxf(qy, 0);

	return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
}

/* rounded box; w == 0 fills it, otherwise a w-wide outline centred on the edge */
static void rbox(float x0, float y0, float x1, float y1, float r, float w, const struct rgb *c)
{
	for (int y = (int)floorf(y0 - w - 1); y <= (int)ceilf(y1 + w + 1); y++)
		for (int x = (int)floorf(x0 - w - 1); x <= (int)ceilf(x1 + w + 1); x++) {
			float d = sd_rbox(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r);

			cover(x, y, c, w > 0 ? fabsf(d) - w / 2 : d);
		}
}

/* the integer-rect version the PIN pad and lists use */
static void rrect(int x0, int y0, int w, int h, int r, const struct rgb *c)
{
	rbox(x0, y0, x0 + w, y0 + h, r, 0, c);
}

static void disc(float cx, float cy, float r, const struct rgb *c)
{
	for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
		for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++)
			cover(x, y, c, hypotf(x + 0.5f - cx, y + 0.5f - cy) - r);
}

/* polyline through n points, round joins and caps */
static void path(const float *p, int n, bool closed, float w, const struct rgb *c)
{
	float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, r = w / 2;

	for (int i = 0; i < n; i++) {
		x0 = fminf(x0, p[2 * i]);
		x1 = fmaxf(x1, p[2 * i]);
		y0 = fminf(y0, p[2 * i + 1]);
		y1 = fmaxf(y1, p[2 * i + 1]);
	}
	for (int y = (int)floorf(y0 - r - 1); y <= (int)ceilf(y1 + r + 1); y++)
		for (int x = (int)floorf(x0 - r - 1); x <= (int)ceilf(x1 + r + 1); x++) {
			float px = x + 0.5f, py = y + 0.5f, best = 1e9f;

			for (int i = 0; i < n - 1 + closed; i++) {
				const float *a = p + 2 * i, *b = p + 2 * ((i + 1) % n);
				float dx = b[0] - a[0], dy = b[1] - a[1], l2 = dx * dx + dy * dy;
				float t = l2 > 0 ? clampf(((px - a[0]) * dx + (py - a[1]) * dy) / l2, 0, 1) : 0;

				best = fminf(best, hypotf(px - a[0] - t * dx, py - a[1] - t * dy));
			}
			cover(x, y, c, best - r);
		}
}

static void line(float x0, float y0, float x1, float y1, float w, const struct rgb *c)
{
	float p[] = { x0, y0, x1, y1 };

	path(p, 2, false, w, c);
}

/* arc of radius r, angles in degrees (0 = right, 90 = up), round caps */
static void arc(float cx, float cy, float r, float w, float a0, float a1, const struct rgb *c)
{
	bool full = a1 - a0 >= 360;
	float c0x = cx + r * cosf(a0 * (float)M_PI / 180), c0y = cy - r * sinf(a0 * (float)M_PI / 180);
	float c1x = cx + r * cosf(a1 * (float)M_PI / 180), c1y = cy - r * sinf(a1 * (float)M_PI / 180);

	for (int y = (int)(cy - r - w - 1); y <= (int)(cy + r + w + 1); y++)
		for (int x = (int)(cx - r - w - 1); x <= (int)(cx + r + w + 1); x++) {
			float px = x + 0.5f - cx, py = y + 0.5f - cy, d;
			float ang = atan2f(-py, px) * 180 / (float)M_PI;

			while (ang < a0)
				ang += 360;
			while (ang >= a0 + 360)
				ang -= 360;
			if (full || ang <= a1)
				d = fabsf(hypotf(px, py) - r);
			else
				d = fminf(hypotf(x + 0.5f - c0x, y + 0.5f - c0y),
					  hypotf(x + 0.5f - c1x, y + 0.5f - c1y));
			cover(x, y, c, d - w / 2);
		}
}

/* ellipse outline (approximate distance; fine at icon sizes) */
static void ellipse(float cx, float cy, float rx, float ry, float w, const struct rgb *c)
{
	for (int y = (int)(cy - ry - w - 1); y <= (int)(cy + ry + w + 1); y++)
		for (int x = (int)(cx - rx - w - 1); x <= (int)(cx + rx + w + 1); x++) {
			float px = (x + 0.5f - cx) / rx, py = (y + 0.5f - cy) / ry;
			float k = hypotf(px, py), g = hypotf(px / rx, py / ry);
			float d = g > 0 ? (k * (k - 1)) / g : 0;

			cover(x, y, c, fabsf(d) - w / 2);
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

static int text_w(const struct pf_face *f, const char *s) { return text(f, 0, 0, s, NULL); }

static void text_centered(const struct pf_face *f, int x0, int w, int base_y,
			  const char *s, const struct rgb *col)
{
	text(f, x0 + (w - text_w(f, s)) / 2, base_y, s, col);
}

/* draw s, cut with ".." if wider than max_w; returns the pen x */
static int text_fit(const struct pf_face *f, int x, int base_y, const char *s,
		    int max_w, const struct rgb *col)
{
	char buf[160];
	int n;

	snprintf(buf, sizeof(buf), "%s", s);
	n = strlen(buf);
	while (n > 2 && text_w(f, buf) > max_w) {
		n--;
		buf[n] = 0;
		buf[n - 1] = '.';
		buf[n - 2] = '.';
	}
	return text(f, x, base_y, buf, col);
}

/* four signal bars, 22x14, level 0-4 lit */
static void bars(int x, int y, int level, const struct rgb *on)
{
	for (int i = 0; i < 4; i++) {
		int h = 5 + i * 3;

		rrect(x + i * 6, y + 14 - h, 4, h, 1, i < level ? on : &T.line);
	}
}

/* --- icons: our own line drawings on a 24-unit grid ------------------- */

enum icon {
	IC_HOME, IC_GLOBE, IC_WIFI, IC_CABLE, IC_PHONE, IC_SHIELD, IC_WALL, IC_DEVICES,
	IC_CHIP, IC_POWER, IC_CHEVRON, IC_LOCK, IC_UNLOCK, IC_RESTART, IC_DIMMER, IC_BRIGHTER,
	IC_DOWN, IC_UP,
};

static float ic_x, ic_y, ic_s, ic_w;
static const struct rgb *ic_c;

#define GX(u) (ic_x + ((u) - 12) * ic_s)
#define GY(u) (ic_y + ((u) - 12) * ic_s)

/* grid polyline: pairs of grid coordinates */
static void gpath(bool closed, int n, const float *g)
{
	float p[32];

	for (int i = 0; i < n && i < 16; i++) {
		p[2 * i] = GX(g[2 * i]);
		p[2 * i + 1] = GY(g[2 * i + 1]);
	}
	path(p, n, closed, ic_w, ic_c);
}
#define GP(closed, ...) do { static const float g_[] = { __VA_ARGS__ }; \
	gpath(closed, sizeof(g_) / sizeof(g_[0]) / 2, g_); } while (0)

static void gbox(float x0, float y0, float x1, float y1, float r)
{
	rbox(GX(x0), GY(y0), GX(x1), GY(y1), r * ic_s, ic_w, ic_c);
}

static void sun(void)
{
	arc(GX(12), GY(12), 4 * ic_s, ic_w, 0, 360, ic_c);
	for (int i = 0; i < 8; i++) {
		float a = i * (float)M_PI / 4, ca = cosf(a), sa = sinf(a);

		line(GX(12 + 7 * ca), GY(12 + 7 * sa), GX(12 + 9.5f * ca), GY(12 + 9.5f * sa), ic_w, ic_c);
	}
}

/* size: the 24-unit grid's width in pixels; w: stroke width in pixels */
static void icon(enum icon ic, float cx, float cy, float size, float w, const struct rgb *c)
{
	ic_x = cx;
	ic_y = cy;
	ic_s = size / 24;
	ic_w = w;
	ic_c = c;
	switch (ic) {
	case IC_HOME:		/* house with a door: the tunnel home */
		GP(false, 2.5f, 11.5f, 12, 3, 21.5f, 11.5f);
		GP(false, 5, 9.5f, 5, 21, 19, 21, 19, 9.5f);
		GP(false, 10, 21, 10, 15, 14, 15, 14, 21);
		break;
	case IC_GLOBE:
		arc(GX(12), GY(12), 9.5f * ic_s, w, 0, 360, c);
		ellipse(GX(12), GY(12), 4 * ic_s, 9.5f * ic_s, w, c);
		GP(false, 2.5f, 12, 21.5f, 12);
		break;
	case IC_WIFI:
		for (int i = 1; i <= 3; i++)
			arc(GX(12), GY(19), (i * 5.2f) * ic_s, w, 47, 133, c);
		disc(GX(12), GY(19), 1.3f * w, c);
		break;
	case IC_CABLE:		/* network plug, latch down */
		gbox(5, 4, 19, 15, 1.5f);
		GP(false, 9, 15, 9, 19.5f, 15, 19.5f, 15, 15);
		GP(false, 8.5f, 4, 8.5f, 8);
		GP(false, 12, 4, 12, 8);
		GP(false, 15.5f, 4, 15.5f, 8);
		break;
	case IC_PHONE:
		gbox(7, 2.5f, 17, 21.5f, 2.5f);
		GP(false, 10.5f, 5.5f, 13.5f, 5.5f);
		disc(GX(12), GY(18.3f), 0.9f * w, c);
		break;
	case IC_SHIELD:		/* shield with a tick: ad blocking works for you */
		GP(true, 12, 2.5f, 20, 5.5f, 20, 11, 18.5f, 15.5f, 12, 21.5f, 5.5f, 15.5f, 4, 11, 4, 5.5f);
		GP(false, 8.2f, 12, 11, 14.8f, 15.8f, 9.5f);
		break;
	case IC_WALL:		/* firewall bricks */
		gbox(3, 5, 21, 19, 1.5f);
		GP(false, 3, 9.67f, 21, 9.67f);
		GP(false, 3, 14.33f, 21, 14.33f);
		GP(false, 12, 5, 12, 9.67f);
		GP(false, 7.5f, 9.67f, 7.5f, 14.33f);
		GP(false, 16.5f, 9.67f, 16.5f, 14.33f);
		GP(false, 12, 14.33f, 12, 19);
		break;
	case IC_DEVICES:	/* laptop and phone */
		gbox(3, 5, 16, 14, 1.2f);
		GP(false, 1, 17.5f, 15, 17.5f);
		gbox(17.5f, 9, 23, 19, 1.2f);
		break;
	case IC_CHIP:
		gbox(6, 6, 18, 18, 2);
		gbox(9.7f, 9.7f, 14.3f, 14.3f, 0.6f);
		for (int i = 0; i < 3; i++) {
			float k = 9 + i * 3;

			line(GX(k), GY(2.5f), GX(k), GY(6), w, c);
			line(GX(k), GY(18), GX(k), GY(21.5f), w, c);
			line(GX(2.5f), GY(k), GX(6), GY(k), w, c);
			line(GX(18), GY(k), GX(21.5f), GY(k), w, c);
		}
		break;
	case IC_POWER:
		arc(GX(12), GY(13), 7.5f * ic_s, w, 125, 415, c);
		GP(false, 12, 3, 12, 11);
		break;
	case IC_CHEVRON:
		GP(false, 9.5f, 5.5f, 16, 12, 9.5f, 18.5f);
		break;
	case IC_LOCK:
	case IC_UNLOCK:
		rbox(GX(4.5f), GY(11), GX(19.5f), GY(21.5f), 2 * ic_s, 0, c);
		if (ic == IC_LOCK) {
			arc(GX(12), GY(8.5f), 5 * ic_s, w, 0, 180, c);
			line(GX(7), GY(8.5f), GX(7), GY(11), w, c);
			line(GX(17), GY(8.5f), GX(17), GY(11), w, c);
		} else {
			arc(GX(19), GY(6.5f), 5 * ic_s, w, 20, 180, c);
			line(GX(14), GY(6.5f), GX(14), GY(11), w, c);
		}
		break;
	case IC_RESTART:
		arc(GX(12), GY(12.5f), 8 * ic_s, w, -200, 70, c);
		GP(false, 9.7f, 1.8f, 14.8f, 4.9f, 11.3f, 9.2f);
		break;
	case IC_DIMMER:
		sun();
		break;
	case IC_BRIGHTER:
		sun();
		disc(GX(12), GY(12), 3.5f * ic_s, c);
		break;
	case IC_DOWN:
		GP(false, 12, 3, 12, 20);
		GP(false, 5.5f, 14, 12, 20.5f, 18.5f, 14);
		break;
	case IC_UP:
		GP(false, 12, 21, 12, 4);
		GP(false, 5.5f, 10, 12, 3.5f, 18.5f, 10);
		break;
	}
}

/* --- state ------------------------------------------------------------ */

enum screen { S_CARDS, S_PIN, S_UPLINK, S_SHEET, S_CONFIRM, S_BUSY };
enum card { K_OVERVIEW, K_TUNNEL, K_INTERNET, K_CONNECT, K_WIFI, K_ADBLOCK, K_BANIP,
	    K_DEVICES, K_SYSTEM, K_FIRMWARE };
enum act { A_NONE, A_TUNNEL, A_SCAN, A_REVEAL, A_ADBLOCK, A_BANIP, A_RESTART, A_UPGRADE };

#define MAX_AP 3
struct ap {
	char bands[24];		/* "2g,5g" */
	char ssid[40];
	char key[72];		/* only while unlocked */
	struct qr qr;
	bool qr_ok;
};

struct status {
	char tunnel[16];	/* home | off | down | paused | signin | direct */
	bool want_on;		/* the tunnel switch itself */
	char uplink[64];
	char clients[8];
	int bars;		/* Wi-Fi uplink signal 0-4, -1 if not Wi-Fi */
	char kind[12];		/* wired | repeater | tether | none */
	char dev[24];
	bool wired, phone, clock, update;
	char ts[20], exitn[48];
	int adblock, banip;	/* -1 not installed, 0 off, 1 on */
	char adblock_status[20];
	long adblock_n, banip_n, lists_at;
	int temp;
	char slot[4], tag[48], sw[8];
	char uphase[16], upto[48];	/* travel-update phase and offered release */
	char names[200];
	int nap;
	struct ap ap[MAX_AP];
};

#define MAX_NETS 8
struct net {
	int line;		/* 1-based line in SCAN_FILE */
	int bars;
	char flag[8];		/* inuse | saved | open | locked */
	char ssid[40];
};

struct metrics {
	unsigned long long cpu_busy, cpu_all, rx, tx;
	char dev[24];
	int cpu;		/* % */
	int mem;		/* % used */
	double down, up;	/* bytes/s */
	bool have_rate;
	int64_t next;
};

struct cardref { enum card k; int arg; };
#define MAX_CARDS 12

struct app {
	enum screen screen;
	struct status st;
	struct metrics m;
	struct cardref cards[MAX_CARDS];
	int ncards, card;
	char pin[16];		/* configured PIN, "" if none */
	char entry[16];
	int tries;
	int lockout_s;		/* current lockout length */
	int64_t locked_until;
	bool unlocked;
	bool keys;		/* Wi-Fi keys loaded into st.ap */
	enum act pending;	/* what the PIN is for */
	int64_t last_touch;
	int64_t next_status;
	pid_t status_pid, busy_pid, scan_pid;
	char busy_msg[40];
	enum act confirm;	/* what S_CONFIRM asks about */
	struct net nets[MAX_NETS];
	int nnet, page;
	bool dimmed;		/* backlight off after the idle timeout */
	int timeout_s;		/* 0 = stay on */
	char seen_tunnel[16];
	int brightness;
	bool touch_off;		/* side switch set to "pocket": touches ignored */
	time_t switch_mtime;
	char msg[64];		/* one-line notice */
	const struct rgb *msg_col;
	int64_t msg_until;
	/* swipe */
	int drag;		/* current card offset while a finger drags it */
	bool dragging;
	int anim_from, anim_to, anim_dir;
	int64_t anim_t0;
	bool animating;
	time_t fake_now;	/* render test: fixed clock */
};

static void notice(struct app *a, const char *m, const struct rgb *col, int64_t now, int ms)
{
	snprintf(a->msg, sizeof(a->msg), "%s", m);
	a->msg_col = col;
	a->msg_until = now + ms;
}

static bool notice_on(const struct app *a, int64_t now) { return a->msg[0] && now < a->msg_until; }

/* SCAN_FILE lines: bars|flag|radio|ssid (the SSID may itself contain '|') */
static void read_scan(struct app *a)
{
	FILE *f = fopen(SCAN_FILE, "r");
	char ln_[160];
	int ln = 0;

	a->nnet = 0;
	if (!f)
		return;
	while (a->nnet < MAX_NETS && fgets(ln_, sizeof(ln_), f)) {
		struct net *n = &a->nets[a->nnet];
		char *p1, *p2, *p3;

		ln++;
		ln_[strcspn(ln_, "\r\n")] = 0;
		if (!(p1 = strchr(ln_, '|')) || !(p2 = strchr(p1 + 1, '|')) ||
		    !(p3 = strchr(p2 + 1, '|')) || !p3[1])
			continue;
		*p2 = 0;
		n->line = ln;
		n->bars = atoi(ln_);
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

#define SET(field) snprintf(st->field, sizeof(st->field), "%s", v)

static void read_status(struct app *a)
{
	FILE *f = fopen(STATUS_FILE, "r");
	struct status *st = &a->st;
	char ln[256];
	int nap = 0;

	if (!f)
		return;
	while (fgets(ln, sizeof(ln), f)) {
		char *v = strchr(ln, '=');

		if (!v)
			continue;
		*v++ = 0;
		v[strcspn(v, "\r\n")] = 0;
		if (!strcmp(ln, "tunnel")) SET(tunnel);
		else if (!strcmp(ln, "uplink")) SET(uplink);
		else if (!strcmp(ln, "clients")) SET(clients);
		else if (!strcmp(ln, "mode")) st->want_on = !strcmp(v, "on");
		else if (!strcmp(ln, "bars")) st->bars = atoi(v);
		else if (!strcmp(ln, "kind")) SET(kind);
		else if (!strcmp(ln, "dev")) SET(dev);
		else if (!strcmp(ln, "wired")) st->wired = atoi(v);
		else if (!strcmp(ln, "phone")) st->phone = atoi(v);
		else if (!strcmp(ln, "ts")) SET(ts);
		else if (!strcmp(ln, "exit")) SET(exitn);
		else if (!strcmp(ln, "adblock")) st->adblock = atoi(v);
		else if (!strcmp(ln, "adblock_status")) SET(adblock_status);
		else if (!strcmp(ln, "adblock_n")) st->adblock_n = atol(v);
		else if (!strcmp(ln, "banip")) st->banip = atoi(v);
		else if (!strcmp(ln, "banip_n")) st->banip_n = atol(v);
		else if (!strcmp(ln, "lists_at")) st->lists_at = atol(v);
		else if (!strcmp(ln, "temp")) st->temp = atoi(v);
		else if (!strcmp(ln, "slot")) SET(slot);
		else if (!strcmp(ln, "tag")) SET(tag);
		else if (!strcmp(ln, "update")) st->update = atoi(v);
		else if (!strcmp(ln, "update_phase")) SET(uphase);
		else if (!strcmp(ln, "update_to")) SET(upto);
		else if (!strcmp(ln, "clock")) st->clock = atoi(v);
		else if (!strcmp(ln, "switch")) SET(sw);
		else if (!strcmp(ln, "names")) SET(names);
		else if (!strcmp(ln, "ap") && nap < MAX_AP) {
			/* BANDS|SSID; the key stays out of this file */
			char *bar = strchr(v, '|');
			struct ap *p = &st->ap[nap];

			if (!bar)
				continue;
			*bar = 0;
			if (strcmp(p->ssid, bar + 1)) {
				memset(p, 0, sizeof(*p));
				snprintf(p->ssid, sizeof(p->ssid), "%s", bar + 1);
				a->keys = false;
			}
			snprintf(p->bands, sizeof(p->bands), "%s", v);
			nap++;
		}
	}
	fclose(f);
	st->nap = nap;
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

/* run cmd without keeping it as our child: the main loop only waits for
 * the status, scan and busy helpers it tracks */
static void spawn_bg(const char *cmd)
{
	pid_t pid = fork();

	if (pid == 0) {
		if (fork() == 0) {
			int fd = open("/dev/null", O_RDWR);

			if (fd >= 0) {
				dup2(fd, 0);
				dup2(fd, 1);
				dup2(fd, 2);
			}
			execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		}
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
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

static void wipe_keys(struct app *a)
{
	for (int i = 0; i < MAX_AP; i++) {
		memset(a->st.ap[i].key, 0, sizeof(a->st.ap[i].key));
		memset(&a->st.ap[i].qr, 0, sizeof(a->st.ap[i].qr));
		a->st.ap[i].qr_ok = false;
	}
	a->keys = false;
}

/* Read band/ssid/key of every private AP and build one QR per SSID. With
 * by_status the SSIDs from the status file decide the order; otherwise the
 * helper's list replaces it (-q has no status file).
 */
static void load_keys(struct app *a, bool by_status)
{
	FILE *p = popen(STATUS_HELPER " wifi-all 2>/dev/null", "r");
	char ln[200], band[12] = "", ssid[40] = "";

	wipe_keys(a);
	if (!p)
		return;
	if (!by_status)
		a->st.nap = 0;
	while (fgets(ln, sizeof(ln), p)) {
		struct ap *ap = NULL;

		ln[strcspn(ln, "\r\n")] = 0;
		if (!strncmp(ln, "band=", 5)) {
			snprintf(band, sizeof(band), "%.11s", ln + 5);
			continue;
		}
		if (!strncmp(ln, "ssid=", 5)) {
			snprintf(ssid, sizeof(ssid), "%.32s", ln + 5);
			continue;
		}
		if (strncmp(ln, "key=", 4))
			continue;
		for (int i = 0; i < a->st.nap; i++)
			if (!strcmp(a->st.ap[i].ssid, ssid))
				ap = &a->st.ap[i];
		if (!ap && !by_status && a->st.nap < MAX_AP) {
			ap = &a->st.ap[a->st.nap++];
			memset(ap, 0, sizeof(*ap));
			snprintf(ap->ssid, sizeof(ap->ssid), "%s", ssid);
			snprintf(ap->bands, sizeof(ap->bands), "%s", band);
		}
		if (ap && !ap->key[0]) {
			char es[80], ek[160], payload[280];

			snprintf(ap->key, sizeof(ap->key), "%.64s", ln + 4);
			wifi_escape(es, sizeof(es), ap->ssid);
			wifi_escape(ek, sizeof(ek), ap->key);
			snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", es, ek);
			ap->qr_ok = qr_encode(&ap->qr, payload, -1) == 0;
			memset(payload, 0, sizeof(payload));
			memset(ek, 0, sizeof(ek));
		}
		memset(ln, 0, sizeof(ln));
	}
	pclose(p);
	a->keys = true;
}

/* --- metrics: once a second from /proc and /sys ------------------------ */

static unsigned long long read_ull(const char *path)
{
	FILE *f = fopen(path, "r");
	unsigned long long v = 0;

	if (f) {
		if (fscanf(f, "%llu", &v) != 1)
			v = 0;
		fclose(f);
	}
	return v;
}

static void sample(struct app *a, int64_t now)
{
	struct metrics *m = &a->m;
	unsigned long long u, n, s, i, w, irq, sirq, st = 0, busy, all, rx, tx;
	char path[96], ln[128];
	long total = 0, avail = 0;
	FILE *f;

	if (now < m->next)
		return;
	m->next = now + 1000;

	if ((f = fopen("/proc/stat", "r"))) {
		if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &u, &n, &s, &i, &w,
			   &irq, &sirq, &st) >= 7) {
			busy = u + n + s + irq + sirq + st;
			all = busy + i + w;
			if (m->cpu_all && all > m->cpu_all)
				m->cpu = (int)((busy - m->cpu_busy) * 100 / (all - m->cpu_all));
			m->cpu_busy = busy;
			m->cpu_all = all;
		}
		fclose(f);
	}
	if ((f = fopen("/proc/meminfo", "r"))) {
		while (fgets(ln, sizeof(ln), f)) {
			sscanf(ln, "MemTotal: %ld", &total);
			sscanf(ln, "MemAvailable: %ld", &avail);
		}
		fclose(f);
		if (total > 0)
			m->mem = (int)((total - avail) * 100 / total);
	}
	if (!a->st.dev[0] || strchr(a->st.dev, '/')) {
		m->have_rate = false;
		m->dev[0] = 0;
		return;
	}
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_bytes", a->st.dev);
	rx = read_ull(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", a->st.dev);
	tx = read_ull(path);
	if (!strcmp(m->dev, a->st.dev) && rx >= m->rx && tx >= m->tx) {
		m->down = rx - m->rx;
		m->up = tx - m->tx;
		m->have_rate = true;
	} else {
		m->have_rate = false;
	}
	snprintf(m->dev, sizeof(m->dev), "%s", a->st.dev);
	m->rx = rx;
	m->tx = tx;
}

static void fmt_rate(char *b, size_t n, double bps)
{
	if (bps < 1e3)
		snprintf(b, n, "%.0f B/s", bps);
	else if (bps < 1e5)
		snprintf(b, n, "%.1f KB/s", bps / 1e3);
	else if (bps < 1e6)
		snprintf(b, n, "%.0f KB/s", bps / 1e3);
	else if (bps < 1e8)
		snprintf(b, n, "%.1f MB/s", bps / 1e6);
	else
		snprintf(b, n, "%.0f MB/s", bps / 1e6);
}

/* 615002 -> "615,002" */
static void fmt_count(char *b, size_t n, long v)
{
	char raw[24];
	int len, o = 0;

	snprintf(raw, sizeof(raw), "%ld", v < 0 ? 0 : v);
	len = strlen(raw);
	for (int i = 0; i < len && o + 2 < (int)n; i++) {
		if (i && (len - i) % 3 == 0)
			b[o++] = ',';
		b[o++] = raw[i];
	}
	b[o] = 0;
}

static void fmt_age(char *b, size_t n, long secs)
{
	if (secs < 0)
		secs = 0;
	if (secs < 3600)
		snprintf(b, n, "%ld min ago", secs / 60);
	else if (secs < 2 * 86400)
		snprintf(b, n, "%ld h ago", secs / 3600);
	else
		snprintf(b, n, "%ld days ago", secs / 86400);
}

static void fmt_uptime(char *b, size_t n)
{
	FILE *f = fopen("/proc/uptime", "r");
	double up = 0;

	if (f) {
		if (fscanf(f, "%lf", &up) != 1)
			up = 0;
		fclose(f);
	}
	if (up >= 86400)
		snprintf(b, n, "%dd %dh", (int)(up / 86400), (int)(up / 3600) % 24);
	else
		snprintf(b, n, "%dh %dm", (int)(up / 3600), (int)(up / 60) % 60);
}

/* --- cards ------------------------------------------------------------- */

static void build_cards(struct app *a)
{
	int n = 0;

	a->cards[n++] = (struct cardref){ K_OVERVIEW, 0 };
	a->cards[n++] = (struct cardref){ K_TUNNEL, 0 };
	a->cards[n++] = (struct cardref){ K_INTERNET, 0 };
	a->cards[n++] = (struct cardref){ K_CONNECT, 0 };
	for (int i = 0; i < a->st.nap; i++)
		a->cards[n++] = (struct cardref){ K_WIFI, i };
	if (a->st.adblock >= 0)
		a->cards[n++] = (struct cardref){ K_ADBLOCK, 0 };
	if (a->st.banip >= 0)
		a->cards[n++] = (struct cardref){ K_BANIP, 0 };
	a->cards[n++] = (struct cardref){ K_DEVICES, 0 };
	a->cards[n++] = (struct cardref){ K_SYSTEM, 0 };
	if (a->st.tag[0])
		a->cards[n++] = (struct cardref){ K_FIRMWARE, 0 };
	a->ncards = n;
	if (a->card >= n)
		a->card = n - 1;
}

static int card_index(const struct app *a, enum card k)
{
	for (int i = 0; i < a->ncards; i++)
		if (a->cards[i].k == k)
			return i;
	return 0;
}

/* card layout */
#define TILE_X	8
#define TILE_Y	9
#define TILE	50
#define TX	68		/* text column */
#define BTN_CX	(W - 30)
#define BTN_CY	34
#define BTN_R	19
#define TX_END	(W - 58)	/* text stops here when there is a button */
#define BASE1	30		/* title baseline */
#define BASE2	47
#define BASE3	62

static void watermark(enum icon ic)
{
	struct rgb c = mix(T.ground, T.line, 0.32f);

	icon(ic, W - 44, 30, 118, 8, &c);
}

static void frame(enum icon ic)
{
	fill(0, 0, W, H, &T.ground);
	watermark(ic);
	rbox(TILE_X, TILE_Y, TILE_X + TILE, TILE_Y + TILE, 11, 0, &T.panel);
	rbox(TILE_X + 0.5f, TILE_Y + 0.5f, TILE_X + TILE - 0.5f, TILE_Y + TILE - 0.5f, 10.5f, 1, &T.line);
	icon(ic, TILE_X + TILE / 2.f, TILE_Y + TILE / 2.f, 30, 2.4f, &T.text);
}

/* round action button on the right: on = filled with the text colour */
static void button(enum icon ic, bool on)
{
	if (on) {
		disc(BTN_CX, BTN_CY, BTN_R, &T.text);
		icon(ic, BTN_CX, BTN_CY, 22, 2.4f, &T.ground);
	} else {
		disc(BTN_CX, BTN_CY, BTN_R, &T.panel);
		arc(BTN_CX, BTN_CY, BTN_R - 0.5f, 1, 0, 360, &T.line);
		icon(ic, BTN_CX, BTN_CY, 22, 2.4f, &T.dim);
	}
}

/* a verdict word in its colour, then the rest in "said"; returns the pen x */
static int verdict(int x, int base, const char *word, const struct rgb *wc, const char *rest,
		   int x_end)
{
	x = text(&pf_small, x, base, word, wc);
	if (rest && *rest) {
		x = text(&pf_small, x, base, "  ", NULL);
		x = text_fit(&pf_small, x, base, rest, x_end - x, &T.said);
	}
	return x;
}

/* musl takes the zone from TZ, else /etc/TZ (written from uci system.timezone) */
static bool zone_is_utc(void)
{
	const char *tz = getenv("TZ");
	char b[32] = "";
	FILE *f;

	if (tz && *tz)
		snprintf(b, sizeof(b), "%s", tz);
	else if ((f = fopen("/etc/TZ", "r"))) {
		if (!fgets(b, sizeof(b), f))
			b[0] = 0;
		fclose(f);
	}
	b[strcspn(b, "\r\n")] = 0;
	return !b[0] || !strcmp(b, "UTC") || !strcmp(b, "UTC0") || !strcmp(b, "GMT0");
}

static void draw_overview(struct app *a)
{
	const struct status *st = &a->st;
	char b[32];
	time_t t = a->fake_now ? a->fake_now : time(NULL);
	struct tm tm;
	int x1 = 122, x2 = 204;

	fill(0, 0, W, H, &T.ground);
	localtime_r(&t, &tm);
	strftime(b, sizeof(b), "%H:%M", &tm);
	text(&pf_clock, 9, 31, b, st->clock ? &T.text : &T.faint);
	if (st->clock) {
		strftime(b, sizeof(b), "%a %e %b", &tm);
		if (zone_is_utc())	/* nobody set a time zone: say so */
			snprintf(b + strlen(b), sizeof(b) - strlen(b), "  UTC");
	} else
		snprintf(b, sizeof(b), "clock not set");
	text(&pf_small, 11, 45, b, &T.dim);

	/* speeds and load */
	icon(IC_DOWN, x1 + 4, 9, 10, 1.6f, &T.dim);
	text(&pf_label, x1 + 12, 13, "DOWN", &T.dim);
	icon(IC_UP, x2 + 4, 9, 10, 1.6f, &T.dim);
	text(&pf_label, x2 + 12, 13, "UP", &T.dim);
	if (a->m.have_rate) {
		fmt_rate(b, sizeof(b), a->m.down);
		text(&pf_mono, x1, 29, b, &T.text);
		fmt_rate(b, sizeof(b), a->m.up);
		text(&pf_mono, x2, 29, b, &T.text);
	} else {
		text(&pf_mono, x1, 29, "--", &T.faint);
		text(&pf_mono, x2, 29, "--", &T.faint);
	}
	snprintf(b, sizeof(b), "%d%%", a->m.cpu);
	text(&pf_mono, text(&pf_label, x1, 44, "CPU", &T.dim) + 5, 44, b, &T.said);
	snprintf(b, sizeof(b), "%d%%", a->m.mem);
	text(&pf_mono, text(&pf_label, x2, 44, "MEM", &T.dim) + 5, 44, b, &T.said);

	/* links: in use = raised + text colour; present = said; absent = faint;
	 * a problem = its verdict colour on its own word only */
	struct { const char *label; int state; } chip[4] = {
		{ "Cable", !strcmp(st->kind, "wired") ? 2 : st->wired },
		{ "Wi-Fi", !strcmp(st->kind, "repeater") ? 2 : 0 },
		{ "Phone", !strcmp(st->kind, "tether") ? 2 : st->phone },
		{ "Home", !strcmp(st->tunnel, "home") ? 2 : st->want_on ? 3 : 0 },
	};
	if (!strcmp(st->kind, "repeater") && !strcmp(st->tunnel, "signin"))
		chip[1].state = 4;
	if (!strcmp(st->tunnel, "down"))
		chip[3].state = 5;
	for (int i = 0; i < 4; i++) {
		float x = 8 + i * 69, y = 51;
		const struct rgb *tc = &T.faint, *bc = &T.line;
		int s = chip[i].state;

		if (s == 2) {
			rbox(x, y, x + 64, y + 16, 8, 0, &T.raise);
			tc = &T.text;
			bc = &T.dim;
		} else if (s == 1 || s == 3) {
			tc = &T.said;
		} else if (s == 4) {
			tc = &T.warn;
		} else if (s == 5) {
			tc = &T.bad;
		}
		rbox(x + 0.5f, y + 0.5f, x + 63.5f, y + 15.5f, 7.5f, 1, bc);
		if (s == 2 || s >= 4)
			disc(x + 11, y + 8, 2.6f, tc);
		else
			arc(x + 11, y + 8, 2.4f, 1.1f, 0, 360, tc);
		text(&pf_small, x + 19, y + 12, chip[i].label, tc);
	}
}

static void draw_tunnel(struct app *a)
{
	const struct status *st = &a->st;
	const char *word = "Off", *rest = NULL, *note = "Traffic goes out directly";
	const struct rgb *wc = &T.said;
	char b[80];

	frame(IC_HOME);
	text(&pf_title, TX, BASE1, "Home tunnel", &T.text);
	if (!strcmp(st->tunnel, "home")) {
		word = "Connected";
		wc = &T.ok;
		note = "All traffic leaves from home";
		if (st->exitn[0]) {
			snprintf(b, sizeof(b), "via %s", st->exitn);
			rest = b;
		}
	} else if (!strcmp(st->tunnel, "down")) {
		word = "Down";
		wc = &T.bad;
		note = "No internet until it is back";
	} else if (!strcmp(st->tunnel, "paused")) {
		word = "Paused";
		wc = &T.warn;
		note = "Same addresses as home";
	} else if (!strcmp(st->tunnel, "signin")) {
		word = "Waiting";
		wc = &T.warn;
		note = "Sign in to this Wi-Fi first";
	} else if (!strcmp(st->tunnel, "direct")) {
		word = "Going direct";
		wc = &T.warn;
		note = "Home is not answering";
	} else if (!st->tunnel[0]) {
		word = "Checking...";
		wc = &T.dim;
		note = NULL;
	}
	if (!strcmp(st->ts, "NeedsLogin")) {
		word = "Signed out";
		wc = &T.warn;
		rest = NULL;
		note = "Run travel-firstboot to sign in";
	}
	verdict(TX, BASE2, word, wc, rest, TX_END);
	if (note)
		text_fit(&pf_small, TX, BASE3, note, TX_END - TX, &T.dim);
	button(IC_POWER, st->want_on);
}

static enum icon kind_icon(const char *kind)
{
	if (!strcmp(kind, "wired"))
		return IC_CABLE;
	if (!strcmp(kind, "repeater"))
		return IC_WIFI;
	if (!strcmp(kind, "tether"))
		return IC_PHONE;
	return IC_GLOBE;
}

static void draw_rates(struct app *a, int x, int base)
{
	char b[24];

	if (!a->m.have_rate)
		return;
	icon(IC_DOWN, x + 4, base - 4, 10, 1.6f, &T.dim);
	fmt_rate(b, sizeof(b), a->m.down);
	x = text(&pf_mono, x + 11, base, b, &T.said) + 10;
	icon(IC_UP, x + 4, base - 4, 10, 1.6f, &T.dim);
	fmt_rate(b, sizeof(b), a->m.up);
	text(&pf_mono, x + 11, base, b, &T.said);
}

static void draw_internet(struct app *a)
{
	const struct status *st = &a->st;
	const char *what = "No connection";
	int x;

	frame(kind_icon(st->kind));
	text_fit(&pf_title, TX, BASE1, st->uplink[0] ? st->uplink : "No internet", TX_END - TX,
		 &T.text);
	if (!strcmp(st->kind, "repeater"))
		what = "Wi-Fi repeater";
	else if (!strcmp(st->kind, "wired"))
		what = "Cable";
	else if (!strcmp(st->kind, "tether"))
		what = "Phone tether";
	if (!strcmp(st->tunnel, "signin")) {
		verdict(TX, BASE2, "Sign-in needed", &T.warn, NULL, TX_END);
		text_fit(&pf_small, TX, BASE3, "Open any web page to sign in", TX_END - TX, &T.dim);
	} else {
		x = text(&pf_small, TX, BASE2, what, &T.said);
		if (st->bars >= 0)
			bars(x + 8, BASE2 - 12, st->bars, &T.said);
		if (st->uplink[0])
			draw_rates(a, TX, BASE3);
		else
			text_fit(&pf_small, TX, BASE3, "Tap to pick a network", TX_END - TX, &T.dim);
	}
	button(IC_CHEVRON, false);
}

#define CONN_W 86
static void draw_connect(struct app *a)
{
	const struct status *st = &a->st;
	static const char *label[3] = { "Cable", "Repeater", "Phone" };
	static const enum icon ic[3] = { IC_CABLE, IC_WIFI, IC_PHONE };
	const char *state[3];
	bool inuse[3] = { !strcmp(st->kind, "wired"), !strcmp(st->kind, "repeater"),
			  !strcmp(st->kind, "tether") };

	state[0] = inuse[0] ? "IN USE" : st->wired ? "PLUGGED IN" : "NO CABLE";
	state[1] = inuse[1] ? "IN USE" : "PICK NETWORK";
	state[2] = inuse[2] ? "IN USE" : st->phone ? "READY" : "NO PHONE";
	fill(0, 0, W, H, &T.ground);
	for (int i = 0; i < 3; i++) {
		float x = 7 + i * (CONN_W + 6), y = 5;

		if (inuse[i]) {
			rbox(x, y, x + CONN_W, y + 60, 10, 0, &T.raise);
			rbox(x + 0.5f, y + 0.5f, x + CONN_W - 0.5f, y + 59.5f, 9.5f, 1, &T.dim);
		} else {
			rbox(x, y, x + CONN_W, y + 60, 10, 0, &T.panel);
			rbox(x + 0.5f, y + 0.5f, x + CONN_W - 0.5f, y + 59.5f, 9.5f, 1, &T.line);
		}
		icon(ic[i], x + CONN_W / 2.f, y + 18, 22, 2.2f, inuse[i] ? &T.text : &T.said);
		text_centered(&pf_small, x, CONN_W, y + 42, label[i], inuse[i] ? &T.text : &T.said);
		text_centered(&pf_label, x, CONN_W, y + 54, state[i], &T.dim);
	}
}

static void bands_label(char *b, size_t n, const char *bands)
{
	char tmp[24];
	size_t o = 0;

	snprintf(tmp, sizeof(tmp), "%s", bands);
	b[0] = 0;
	for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
		const char *l = !strcmp(tok, "2g") ? "2.4" : !strcmp(tok, "5g") ? "5" :
				!strcmp(tok, "6g") ? "6" : tok;

		o += snprintf(b + o, o < n ? n - o : 0, "%s%s", o ? " + " : "", l);
	}
	if (o < n)
		snprintf(b + o, n - o, " GHz");
}

static void finder(float x, float y, float px)
{
	rbox(x, y, x + 7 * px, y + 7 * px, px, 0, &T.ink);
	rbox(x + px, y + px, x + 6 * px, y + 6 * px, px * 0.5f, 0, &T.paper);
	rbox(x + 2 * px, y + 2 * px, x + 5 * px, y + 5 * px, px * 0.5f, 0, &T.ink);
}

static void draw_wifi(struct app *a, int idx)
{
	const struct ap *ap = &a->st.ap[idx];
	char b[48];
	int qx = 4, qy = 2, qs = 72, x = 86;

	fill(0, 0, W, H, &T.ground);
	watermark(IC_WIFI);
	rbox(qx, qy, qx + qs, qy + qs, 7, 0, &T.paper);
	if (a->unlocked && ap->qr_ok) {
		int px = (qs - 4) / ap->qr.size, side = px * ap->qr.size;
		int ox = qx + (qs - side) / 2, oy = qy + (qs - side) / 2;

		for (int y = 0; y < ap->qr.size; y++)
			for (int xx = 0; xx < ap->qr.size; xx++)
				if (ap->qr.m[y][xx])
					fill(ox + xx * px, oy + y * px, px, px, &T.ink);
	} else {
		/* not a code: the three corner marks and a lock, so nobody scans it */
		finder(qx + 6, qy + 6, 2);
		finder(qx + qs - 20, qy + 6, 2);
		finder(qx + 6, qy + qs - 20, 2);
		icon(IC_LOCK, qx + qs / 2.f + 6, qy + qs / 2.f + 6, 22, 2.2f, &T.ink);
	}
	bands_label(b, sizeof(b), ap->bands);
	text(&pf_label, x, 17, "WI-FI", &T.dim);
	text(&pf_mono, text(&pf_label, x, 17, "WI-FI", NULL) + 8, 17, b, &T.dim);
	/* a long name drops to the body size before it is cut */
	text_fit(text_w(&pf_title, ap->ssid) <= W - 8 - x ? &pf_title : &pf_body, x, 39, ap->ssid,
		 W - 8 - x, &T.text);
	if (a->unlocked && ap->key[0]) {
		text_fit(&pf_mono, x, 58, ap->key, W - 8 - x, &T.said);
	} else {
		for (int i = 0; i < 10; i++)
			disc(x + 3 + i * 9, 54, 2.6f, &T.said);
		text(&pf_small, x + 98, 58, "tap", &T.faint);
	}
}

static void draw_block(struct app *a, bool ads)
{
	const struct status *st = &a->st;
	int on = ads ? st->adblock : st->banip;
	long n = ads ? st->adblock_n : st->banip_n;
	char b[48], c[32];

	frame(ads ? IC_SHIELD : IC_WALL);
	text_fit(&pf_title, TX, BASE1, ads ? "Ad blocking" : "Threat blocking", TX_END - TX + 4, &T.text);
	if (!on) {
		verdict(TX, BASE2, "Off", &T.said, NULL, TX_END);
	} else if (ads && !strcmp(st->adblock_status, "processing")) {
		verdict(TX, BASE2, "Loading lists...", &T.dim, NULL, TX_END);
	} else if (n > 0) {
		fmt_count(c, sizeof(c), n);
		int x = text(&pf_mono, TX, BASE2, c, &T.text);
		text(&pf_small, x + 5, BASE2, ads ? "names" : "addresses", &T.dim);
	} else {
		verdict(TX, BASE2, "Not running", &T.warn, ads ? NULL : "waits for internet", TX_END);
	}
	if (st->lists_at > 0) {
		time_t t = a->fake_now ? a->fake_now : time(NULL);

		fmt_age(c, sizeof(c), (long)(t - st->lists_at));
		snprintf(b, sizeof(b), "Lists updated %s", c);
		text_fit(&pf_small, TX, BASE3, b, TX_END - TX, &T.dim);
	}
	button(IC_POWER, on == 1);
}

static void draw_devices(struct app *a)
{
	const struct status *st = &a->st;
	int n = atoi(st->clients);
	char b[48];

	frame(IC_DEVICES);
	if (n)
		snprintf(b, sizeof(b), "%d device%s", n, n == 1 ? "" : "s");
	else
		snprintf(b, sizeof(b), "No devices");
	text(&pf_title, TX, BASE1, b, &T.text);
	if (!n) {
		text_fit(&pf_small, TX, BASE2, "Nothing on the private Wi-Fi", W - 10 - TX, &T.dim);
	} else if (a->unlocked) {
		char names[200];

		snprintf(names, sizeof(names), "%s", st->names);
		for (char *p = names; *p; p++)
			if (*p == ',')
				*p = ' ';
		/* two lines of names, word-wrapped at spaces */
		const char *s = names;
		for (int ln = 0; ln < 2 && *s; ln++) {
			char row[200];
			int len = 0, best = 0;

			for (const char *p = s;; p++) {
				if (*p == ' ' || !*p) {
					snprintf(row, sizeof(row), "%.*s", (int)(p - s), s);
					if (text_w(&pf_small, row) > W - 10 - TX && best)
						break;
					best = p - s;
					if (!*p)
						break;
				}
			}
			len = best ? best : (int)strlen(s);
			snprintf(row, sizeof(row), "%.*s", len, s);
			text_fit(&pf_small, TX, ln ? BASE3 : BASE2, row, W - 10 - TX, &T.said);
			s += len;
			while (*s == ' ')
				s++;
		}
	} else {
		text(&pf_small, TX, BASE2, "Names hidden", &T.said);
		text(&pf_small, TX, BASE3, "Tap and enter the PIN to show", &T.dim);
	}
}

static void draw_system(struct app *a)
{
	const struct status *st = &a->st;
	char b[64], up[24];
	int x;

	frame(IC_CHIP);
	text(&pf_title, TX, BASE1, "System", &T.text);
	snprintf(b, sizeof(b), "%d%%", a->m.cpu);
	x = text(&pf_mono, text(&pf_label, TX, BASE2, "CPU", &T.dim) + 4, BASE2, b, &T.said) + 10;
	snprintf(b, sizeof(b), "%d%%", a->m.mem);
	x = text(&pf_mono, text(&pf_label, x, BASE2, "MEM", &T.dim) + 4, BASE2, b, &T.said) + 10;
	snprintf(b, sizeof(b), "%d", st->temp);
	x = text(&pf_mono, x, BASE2, b, &T.said);
	arc(x + 3, BASE2 - 8, 1.8f, 1.1f, 0, 360, &T.said);
	text(&pf_mono, x + 6, BASE2, "C", &T.said);

	fmt_uptime(up, sizeof(up));
	x = text(&pf_label, TX, BASE3, "UP", &T.dim);
	x = text(&pf_mono, x + 4, BASE3, up, &T.said) + 10;
	if (st->slot[0]) {
		snprintf(b, sizeof(b), "%c", st->slot[0] - 'a' + 'A');
		x = text(&pf_label, x, BASE3, "SLOT", &T.dim);
		text(&pf_mono, x + 4, BASE3, b, &T.said);
	}
}

/* travel-2026.12.07-afd12e3 -> 12.07-afd12e3 */
static const char *short_tag(const char *t)
{
	if (!strncmp(t, "travel-", 7) && strlen(t) > 12)
		return t + 12;
	return t;
}

static bool upgrade_ready(const struct status *st)
{
	return !strcmp(st->uphase, "available") || !strcmp(st->uphase, "verified");
}

static void draw_firmware(struct app *a)
{
	const struct status *st = &a->st;
	const char *ph = st->uphase;
	int x;

	frame(IC_UP);
	text(&pf_title, TX, BASE1, "Firmware", &T.text);
	x = text(&pf_label, TX, BASE2, "ON", &T.dim);
	x = text_fit(&pf_mono, x + 4, BASE2, short_tag(st->tag), TX_END - x - 4, &T.said);
	if (upgrade_ready(st))
		verdict(TX, BASE3, "Upgrade", &T.warn, short_tag(st->upto), TX_END);
	else if (!strcmp(ph, "downloading"))
		verdict(TX, BASE3, "Fetching", &T.dim, short_tag(st->upto), TX_END);
	else if (!strcmp(ph, "installing"))
		verdict(TX, BASE3, "Installing", &T.warn, "restarts soon", TX_END);
	else if (!strcmp(ph, "current"))
		verdict(TX, BASE3, "Up to date", &T.ok, NULL, TX_END);
	else if (!strcmp(ph, "other"))
		verdict(TX, BASE3, "No upgrade yet", &T.said, NULL, TX_END);
	else if (!strcmp(ph, "error"))
		verdict(TX, BASE3, "Check failed", &T.bad, NULL, TX_END);
	else
		verdict(TX, BASE3, "Not checked", &T.dim, "tap to check", TX_END);
	button(upgrade_ready(st) ? IC_DOWN : IC_RESTART, false);
}

static void draw_card(struct app *a, int i)
{
	const struct cardref *c = &a->cards[i];

	switch (c->k) {
	case K_OVERVIEW: draw_overview(a); break;
	case K_TUNNEL: draw_tunnel(a); break;
	case K_INTERNET: draw_internet(a); break;
	case K_CONNECT: draw_connect(a); break;
	case K_WIFI: draw_wifi(a, c->arg); break;
	case K_ADBLOCK: draw_block(a, true); break;
	case K_BANIP: draw_block(a, false); break;
	case K_DEVICES: draw_devices(a); break;
	case K_SYSTEM: draw_system(a); break;
	case K_FIRMWARE: draw_firmware(a); break;
	}
}

/* page dots (or a notice in their place) and the lock state */
static void draw_dots(struct app *a, int64_t now)
{
	int pitch = 8, cur_w = 12, total = (a->ncards - 1) * pitch + cur_w;
	int x = (W - total) / 2, y = 71;

	if (notice_on(a, now)) {
		fill(0, 49, W, H - 49, &T.ground);
		rbox(4, 58, W - 4, H + 8, 8, 0, &T.raise);
		rbox(4.5f, 58.5f, W - 4.5f, H + 8, 7.5f, 1, &T.line);
		text_centered(&pf_small, 0, W, 72, a->msg, a->msg_col ? a->msg_col : &T.text);
		return;
	}
	if (a->cards[a->card].k == K_OVERVIEW)
		y = 72;
	for (int i = 0; i < a->ncards; i++) {
		if (i == a->card) {
			rbox(x, y - 2, x + cur_w, y + 2, 2, 0, &T.text);
			x += cur_w + pitch - 4;
		} else {
			disc(x + 2, y, 1.8f, &T.line);
			x += pitch;
		}
	}
	if (a->pin[0] && a->cards[a->card].k != K_OVERVIEW &&
	    a->cards[a->card].k != K_CONNECT)
		icon(a->unlocked ? IC_UNLOCK : IC_LOCK, W - 12, y - 1, 10, 1.4f, &T.faint);
}

/* --- other screens ------------------------------------------------------ */

#define PAD_W 47
#define PAD_H 38
#define SIDE_X (5 * PAD_W)		/* right-hand column of PIN / uplink screens */
#define ROW_H 37
#define ROWS 2

static void key(int x, int y, int w, int h, bool raised)
{
	rbox(x, y, x + w, y + h, 7, 0, raised ? &T.raise : &T.panel);
	rbox(x + 0.5f, y + 0.5f, x + w - 0.5f, y + h - 0.5f, 6.5f, 1, raised ? &T.dim : &T.line);
}

static void draw_pin(struct app *a)
{
	static const char digits[] = "1234567890";
	int n = strlen(a->entry), want = strlen(a->pin);

	for (int i = 0; i < 10; i++) {
		char l[2] = { digits[i], 0 };
		int x = (i % 5) * PAD_W + 2, y = (i / 5) * PAD_H + 2;

		key(x, y, PAD_W - 4, PAD_H - 4, false);
		text_centered(&pf_big, x, PAD_W - 4, y + 26, l, &T.text);
	}
	/* right column: progress dots on top, back below */
	for (int i = 0; i < want; i++) {
		float cx = SIDE_X + 10 + (i % 4) * 10, cy = 13 + (i / 4) * 11;

		if (i < n)
			disc(cx, cy, 3.3f, &T.text);
		else
			arc(cx, cy, 3, 1.1f, 0, 360, &T.line);
	}
	key(SIDE_X + 1, PAD_H + 2, W - SIDE_X - 4, PAD_H - 4, false);
	text_centered(&pf_small, SIDE_X + 1, W - SIDE_X - 4, PAD_H + 24, "Back", &T.said);
}

static void draw_uplink(struct app *a, int64_t now)
{
	int pages = (a->nnet + ROWS - 1) / ROWS;
	bool busy = notice_on(a, now) || a->scan_pid > 0;

	if (notice_on(a, now)) {
		/* two lines, split at the newline */
		const char *nl = strchr(a->msg, '\n');
		char l1[64];

		snprintf(l1, sizeof(l1), "%.*s", nl ? (int)(nl - a->msg) : 63, a->msg);
		text_centered(&pf_body, 0, SIDE_X, nl ? 32 : 43, l1, &T.text);
		if (nl)
			text_centered(&pf_small, 0, SIDE_X, 54, nl + 1, &T.dim);
	} else if (a->scan_pid > 0) {
		text_centered(&pf_body, 0, SIDE_X, 43, "Looking for networks...", &T.dim);
	} else if (!a->nnet) {
		text_centered(&pf_body, 0, SIDE_X, 43, "No networks found", &T.dim);
	}
	for (int i = 0; i < ROWS && !busy; i++) {
		int j = a->page * ROWS + i;
		const struct net *n = j < a->nnet ? &a->nets[j] : NULL;
		const struct rgb *fc = &T.dim;
		const char *flag = "";
		bool inuse;
		int y = 2 + i * ROW_H, fw;

		if (!n)
			break;
		inuse = !strcmp(n->flag, "inuse");
		if (inuse) {
			fc = &T.text;
			flag = "in use";
		} else if (!strcmp(n->flag, "saved")) {
			fc = &T.said;
			flag = "saved";
		} else if (!strcmp(n->flag, "open")) {
			fc = &T.said;
			flag = "open";
		}
		key(2, y, SIDE_X - 6, ROW_H - 4, inuse);
		bars(11, y + 9, n->bars, inuse ? &T.text : &T.said);
		if (!strcmp(n->flag, "locked")) {
			icon(IC_LOCK, SIDE_X - 18, y + 16, 12, 1.5f, &T.faint);
			fw = 12;
		} else {
			fw = text_w(&pf_small, flag);
			text(&pf_small, SIDE_X - 12 - fw, y + 21, flag, fc);
		}
		text_fit(&pf_body, 42, y + 22, n->ssid, SIDE_X - 12 - fw - 8 - 42,
			 inuse ? &T.text : &T.said);
	}
	key(SIDE_X, 2, W - SIDE_X - 3, ROW_H - 4, false);
	text_centered(&pf_small, SIDE_X, W - SIDE_X - 3, 22, pages > 1 ? "More" : "Rescan", &T.said);
	key(SIDE_X, 2 + ROW_H, W - SIDE_X - 3, ROW_H - 4, false);
	text_centered(&pf_small, SIDE_X, W - SIDE_X - 3, ROW_H + 22, "Back", &T.said);
}

#define SHEET_W 64
static void draw_sheet(struct app *a, int64_t now)
{
	static const char *label[4] = { "Dimmer", "Brighter", "Lock", "Restart" };
	static const enum icon ic[4] = { IC_DIMMER, IC_BRIGHTER, IC_LOCK, IC_RESTART };

	for (int i = 0; i < 4; i++) {
		int x = 6 + i * (SHEET_W + 6);

		key(x, 4, SHEET_W, 56, false);
		icon(ic[i], x + SHEET_W / 2.f, 22, 22, 2.2f, &T.said);
		text_centered(&pf_small, x, SHEET_W, 50, label[i], &T.said);
	}
	if (notice_on(a, now)) {
		text_centered(&pf_small, 0, W, 73, a->msg, a->msg_col ? a->msg_col : &T.text);
	} else {
		/* brightness meter */
		for (int i = 1; i <= 11; i++)
			rbox(W / 2.f - 55 + (i - 1) * 10, 67, W / 2.f - 55 + (i - 1) * 10 + 7, 70, 1.5f, 0,
			     i <= a->brightness ? &T.said : &T.line);
	}
}

static void draw_confirm(struct app *a)
{
	bool up = a->confirm == A_UPGRADE;
	char b[64];

	if (up)
		snprintf(b, sizeof(b), "Upgrade to %.40s?", short_tag(a->st.upto));
	text_centered(&pf_body, 0, W, 24, up ? b : "Restart the router?", &T.text);
	key(8, 36, 128, 34, false);
	text_centered(&pf_small, 8, 128, 57, "Cancel", &T.said);
	key(148, 36, 128, 34, true);
	text_centered(&pf_small, 148, 128, 57, up ? "Upgrade" : "Restart", &T.text);
}

static void draw_busy(struct app *a, int64_t now)
{
	int w = text_w(&pf_body, a->busy_msg), x = (W - w) / 2;

	text(&pf_body, x, 36, a->busy_msg, &T.text);
	for (int i = 0; i < 3; i++) {
		bool lit = (now / 250) % 3 == i;

		disc(W / 2.f - 12 + i * 12, 54, 3, lit ? &T.text : &T.line);
	}
}

static float ease_out(float t) { t = 1 - t; return 1 - t * t * t; }

static int anim_offset(struct app *a, int64_t now)
{
	float t = (now - a->anim_t0) / (float)ANIM_MS;

	if (t >= 1)
		return a->anim_to;
	return a->anim_from + (int)((a->anim_to - a->anim_from) * ease_out(t));
}

static void draw(struct app *a, int64_t now)
{
	cv = canvas;
	fill(0, 0, W, H, &T.ground);
	switch (a->screen) {
	case S_CARDS: {
		int off = a->animating ? anim_offset(a, now) : a->dragging ? a->drag : 0;

		if (!off) {
			draw_card(a, a->card);
		} else {
			int other = (a->card + (off < 0 ? 1 : -1) + a->ncards) % a->ncards;

			cv = buf_a;
			draw_card(a, a->card);
			cv = buf_b;
			draw_card(a, other);
			cv = canvas;
			for (int y = 0; y < H; y++)
				for (int x = 0; x < W; x++) {
					int s = x - off;

					if (s >= 0 && s < W)
						memcpy(canvas[y][x], buf_a[y][s], 3);
					else
						memcpy(canvas[y][x], buf_b[y][off < 0 ? s - W : s + W], 3);
				}
		}
		if (off)
			fill(0, 64, W, 12, &T.ground);
		draw_dots(a, now);
		break;
	}
	case S_PIN: draw_pin(a); break;
	case S_UPLINK: draw_uplink(a, now); break;
	case S_SHEET: draw_sheet(a, now); break;
	case S_CONFIRM: draw_confirm(a); break;
	case S_BUSY: draw_busy(a, now); break;
	}
}

/* --- splash: boot, shutdown, firmware update ---------------------------- */

static void draw_logo(const struct logo *l, int x, int y)
{
	for (int j = 0; j < l->h; j++)
		for (int i = 0; i < l->w; i++) {
			const uint8_t *p = l->rgba + 4 * (j * l->w + i);
			struct rgb c = { p[0], p[1], p[2] };

			put(x + i, y + j, &c, p[3]);
			put(x + i, y + j, &T.text, l->ink[j * l->w + i]);
		}
}

static void draw_splash(const char *what)
{
	const char *msg = !strcmp(what, "stop") ? "Restarting" :
			  !strcmp(what, "upgrade") ? "Updating firmware, keep the power on" : "Starting";
	int gap = 18, total = logo_openwrt.w + gap + 1 + gap + logo_integratn.w;
	int x = (W - total) / 2;

	cv = canvas;
	fill(0, 0, W, H, &T.ground);
	draw_logo(&logo_openwrt, x, 29 - logo_openwrt.h / 2);
	x += logo_openwrt.w + gap;
	fill(x, 13, 1, 32, &T.line);
	x += 1 + gap;
	draw_logo(&logo_integratn, x, 29 - logo_integratn.h / 2);
	text_centered(&pf_small, 0, W, 68, msg, &T.dim);
}

/* --- actions ------------------------------------------------------------ */

static void lock(struct app *a)
{
	a->unlocked = false;
	a->entry[0] = 0;
	a->pending = A_NONE;
	wipe_keys(a);
	if (a->screen != S_BUSY && a->screen != S_CARDS)
		a->screen = S_CARDS;
}

static void start_scan(struct app *a)
{
	a->nnet = 0;
	a->page = 0;
	if (a->scan_pid <= 0)
		a->scan_pid = spawn(UPLINK_HELPER " scan");
}

static void set_brightness(int level);

static void run(struct app *a, enum act act, int64_t now)
{
	bool on;

	switch (act) {
	case A_NONE:
	case A_REVEAL:
		break;
	case A_TUNNEL:
		on = a->st.want_on;
		snprintf(a->busy_msg, sizeof(a->busy_msg), on ? "Turning the tunnel off" : "Connecting home");
		a->busy_pid = spawn(on ? TUNNEL_CMD " off" : TUNNEL_CMD " on");
		a->screen = S_BUSY;
		break;
	case A_SCAN:
		a->msg_until = 0;
		start_scan(a);
		a->screen = S_UPLINK;
		break;
	case A_ADBLOCK:
		on = a->st.adblock == 1;
		spawn_bg(on ? "uci set adblock.global.adb_enabled=0 && uci commit adblock && /etc/init.d/adblock restart"
			 : "uci set adblock.global.adb_enabled=1 && uci commit adblock && /etc/init.d/adblock restart");
		a->st.adblock = !on;
		notice(a, on ? "Ad blocking off" : "Ad blocking on, loading lists", NULL, now, 3000);
		break;
	case A_BANIP:
		on = a->st.banip == 1;
		spawn_bg(on ? "uci set banip.global.ban_enabled=0 && uci commit banip && /etc/init.d/banip restart"
			 : "uci set banip.global.ban_enabled=1 && uci commit banip && /etc/init.d/banip restart");
		a->st.banip = !on;
		notice(a, on ? "Threat blocking off" : "Threat blocking on, loading lists", NULL, now, 3000);
		break;
	case A_RESTART:
	case A_UPGRADE:
		a->confirm = act;
		a->screen = S_CONFIRM;
		break;
	}
}

/* do it now if unlocked, else ask for the PIN first */
static void need_pin(struct app *a, enum act act, int64_t now)
{
	char b[48];

	if (a->unlocked) {
		run(a, act, now);
		return;
	}
	if (now < a->locked_until) {
		snprintf(b, sizeof(b), "Too many tries: wait %d s",
			 (int)((a->locked_until - now) / 1000) + 1);
		notice(a, b, &T.bad, now, 2500);
		return;
	}
	load_pin(a);
	if (!a->pin[0]) {
		notice(a, "No PIN set: run travel-firstboot", &T.warn, now, 3500);
		return;
	}
	a->entry[0] = 0;
	a->pending = act;
	a->screen = S_PIN;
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
		enum act act = a->pending;

		a->tries = 0;
		a->lockout_s = 0;
		a->entry[0] = 0;
		a->unlocked = true;
		a->pending = A_NONE;
		a->screen = S_CARDS;
		load_keys(a, true);
		run(a, act, now);
		return;
	}
	a->entry[0] = 0;
	if (++a->tries >= MAX_TRIES) {
		a->tries = 0;
		a->lockout_s = a->lockout_s ? a->lockout_s * 2 : LOCKOUT_MIN_S;
		if (a->lockout_s > LOCKOUT_MAX_S)
			a->lockout_s = LOCKOUT_MAX_S;
		a->locked_until = now + a->lockout_s * 1000LL;
		a->screen = S_CARDS;
		a->pending = A_NONE;
		notice(a, "Wrong PIN too often: locked", &T.bad, now, 3000);
	}
}

static void tap_card(struct app *a, int x, int y, int64_t now)
{
	const struct cardref *c = &a->cards[a->card];
	bool on_button = x >= BTN_CX - BTN_R - 8;

	(void)y;
	switch (c->k) {
	case K_OVERVIEW:
		break;
	case K_TUNNEL:
		if (on_button)
			need_pin(a, A_TUNNEL, now);
		break;
	case K_INTERNET:
		need_pin(a, A_SCAN, now);
		break;
	case K_CONNECT: {
		int i = (x - 7) / (CONN_W + 6);

		if (i == 1)
			need_pin(a, A_SCAN, now);
		else if (i == 0)
			notice(a, a->st.wired ? "A cable always wins over Wi-Fi" :
				  "Plug a cable into the WAN port", NULL, now, 3000);
		else
			notice(a, a->st.phone ? "Unplug the cable to use the phone" :
				  "Plug in a phone, turn on USB tethering", NULL, now, 3500);
		break;
	}
	case K_WIFI:
		if (!a->unlocked)
			need_pin(a, A_REVEAL, now);
		break;
	case K_ADBLOCK:
		if (on_button)
			need_pin(a, A_ADBLOCK, now);
		break;
	case K_BANIP:
		if (on_button)
			need_pin(a, A_BANIP, now);
		break;
	case K_DEVICES:
		if (!a->unlocked && atoi(a->st.clients) > 0)
			need_pin(a, A_REVEAL, now);
		break;
	case K_SYSTEM:
		break;
	case K_FIRMWARE:
		if (upgrade_ready(&a->st)) {
			need_pin(a, A_UPGRADE, now);
		} else if (!strcmp(a->st.uphase, "downloading") || !strcmp(a->st.uphase, "installing")) {
			break;
		} else {
			/* a check changes nothing, so no PIN */
			spawn_bg(UPDATE_CMD " check >/dev/null 2>&1");
			notice(a, "Checking for an upgrade", NULL, now, 2500);
			a->next_status = now + 4000;
		}
		break;
	}
}

static void save_brightness(int level)
{
	char cmd[96];

	snprintf(cmd, sizeof(cmd), "uci set slate-panel.main.brightness=%d && uci commit slate-panel", level);
	spawn_bg(cmd);
}

static void tap(struct app *a, int x, int y, int64_t now)
{
	switch (a->screen) {
	case S_CARDS:
		tap_card(a, x, y, now);
		break;
	case S_PIN:
		if (x < SIDE_X) {
			int i = (y / PAD_H) * 5 + x / PAD_W;

			if (i >= 0 && i < 10)
				pin_digit(a, "1234567890"[i], now);
		} else if (y >= PAD_H) {
			a->pending = A_NONE;
			a->entry[0] = 0;
			a->screen = S_CARDS;
		}
		break;
	case S_UPLINK:
		if (x >= SIDE_X) {
			if (y >= ROW_H) {
				a->screen = S_CARDS;
			} else if (a->nnet > ROWS) {
				a->page = (a->page + 1) % ((a->nnet + ROWS - 1) / ROWS);
			} else {
				start_scan(a);
			}
		} else if (a->scan_pid <= 0 && !notice_on(a, now)) {
			int i = a->page * ROWS + y / ROW_H;
			char cmd[96];

			if (i >= a->nnet)
				break;
			if (!strcmp(a->nets[i].flag, "locked")) {
				notice(a, "This one needs a password\nOn your phone: http://192.168.111.1",
				       NULL, now, 3500);
				break;
			}
			/* by line number: the SSID itself never reaches a shell */
			snprintf(cmd, sizeof(cmd), UPLINK_HELPER " join %d", a->nets[i].line);
			snprintf(a->busy_msg, sizeof(a->busy_msg), "Joining %.20s", a->nets[i].ssid);
			a->busy_pid = spawn(cmd);
			a->screen = S_BUSY;
		}
		break;
	case S_SHEET: {
		int i = (x - 6) / (SHEET_W + 6);
		char b[32];

		if (y > 62)
			break;
		if (i <= 1) {
			a->brightness += i ? 1 : -1;
			if (a->brightness < 1)
				a->brightness = 1;
			if (a->brightness > 11)
				a->brightness = 11;
			set_brightness(a->brightness);
			save_brightness(a->brightness);
			snprintf(b, sizeof(b), "Brightness %d of 11", a->brightness);
			notice(a, b, NULL, now, 1500);
		} else if (i == 2) {
			lock(a);
			a->screen = S_CARDS;
			a->card = 0;
			a->dimmed = true;
			set_brightness(0);
		} else {
			need_pin(a, A_RESTART, now);
		}
		break;
	}
	case S_CONFIRM:
		if (y >= 30 && x >= 140 && a->confirm == A_UPGRADE) {
			/* the same steps as the Travel page: signature, checksum and
			 * "contains this build" are checked before anything is written */
			spawn_bg("(" UPDATE_CMD " fetch && sleep 2 && " UPDATE_CMD " install) >/dev/null 2>&1");
			snprintf(a->st.uphase, sizeof(a->st.uphase), "downloading");
			notice(a, "Downloading. The router restarts by itself", NULL, now, 4000);
			a->screen = S_CARDS;
		} else if (y >= 30 && x >= 140) {
			snprintf(a->busy_msg, sizeof(a->busy_msg), "Restarting");
			a->busy_pid = spawn("sleep 1; reboot");
			a->screen = S_BUSY;
		} else if (y >= 30) {
			a->screen = S_CARDS;
		}
		break;
	case S_BUSY:
		break;
	}
}

/* a finished horizontal or vertical swipe */
static void swipe(struct app *a, int dx, int dy, int64_t now)
{
	if (abs(dx) >= abs(dy)) {
		if (a->screen == S_CARDS) {
			a->animating = true;
			a->anim_t0 = now;
			a->anim_from = dx;
			if (abs(dx) >= SWIPE_PX) {
				a->anim_dir = dx < 0 ? 1 : -1;
				a->anim_to = dx < 0 ? -W : W;
			} else {
				a->anim_dir = 0;
				a->anim_to = 0;
			}
		} else if (a->screen == S_UPLINK || a->screen == S_SHEET || a->screen == S_PIN ||
			   a->screen == S_CONFIRM) {
			/* any sideways swipe on a sub-screen goes back to the cards */
			if (a->screen == S_PIN) {
				a->pending = A_NONE;
				a->entry[0] = 0;
			}
			a->screen = S_CARDS;
		}
		return;
	}
	if (dy > 0 && a->screen == S_CARDS)
		a->screen = S_SHEET;
	else if (dy < 0 && a->screen == S_SHEET)
		a->screen = S_CARDS;
}

/* --- touch ------------------------------------------------------------ */

struct touch {
	int fd, x, y, x0, y0;
	bool down, frame_down, frame_up;
	int64_t next_scan;
	char path[64];
};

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

enum { T_PRESS = 1, T_RELEASE = 2, T_MOVE = 4 };

/* Reads what the controller sent. Press and release are decided at each
 * SYN_REPORT so the first position of a touch is known, whatever order the
 * driver puts ABS and BTN_TOUCH in.
 */
static int touch_poll(struct touch *t, int64_t now)
{
	struct input_event ev[32];
	int out = 0;
	ssize_t r;

	if (t->fd < 0) {
		char path[64];

		if (now < t->next_scan)
			return 0;
		t->next_scan = now + 2000;
		if (t->path[0])
			snprintf(path, sizeof(path), "%s", t->path);
		else if (!touch_find(path, sizeof(path)))
			return 0;
		t->fd = open(path, O_RDONLY | O_NONBLOCK);
		return 0;
	}
	while ((r = read(t->fd, ev, sizeof(ev))) > 0)
		for (int i = 0; i < (int)(r / sizeof(ev[0])); i++) {
			const struct input_event *e = &ev[i];

			if (e->type == EV_ABS && e->code == ABS_X) {
				t->x = e->value;
				out |= T_MOVE;
			} else if (e->type == EV_ABS && e->code == ABS_Y) {
				t->y = e->value;
				out |= T_MOVE;
			} else if (e->type == EV_KEY && e->code == BTN_TOUCH) {
				if (e->value)
					t->frame_down = true;
				else
					t->frame_up = true;
			} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
				if (t->frame_down && !t->down) {
					t->down = true;
					t->x0 = t->x;
					t->y0 = t->y;
					out |= T_PRESS;
				}
				if (t->frame_up && t->down) {
					t->down = false;
					out |= T_RELEASE;
				}
				t->frame_down = t->frame_up = false;
			}
		}
	if (r < 0 && errno != EAGAIN) {
		close(t->fd);
		t->fd = -1;
		t->down = false;
	}
	return out;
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
		fb->mem = NULL;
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

/* --- side switch -------------------------------------------------------- */

/* /etc/rc.button/BTN_0 writes position=, msg=, touch= to SWITCH_FILE */
static void check_switch(struct app *a, int64_t now)
{
	struct stat sb;
	FILE *f;
	char ln[96], msg[64] = "";
	bool first = !a->switch_mtime;

	if (stat(SWITCH_FILE, &sb) || sb.st_mtime == a->switch_mtime)
		return;
	a->switch_mtime = sb.st_mtime;
	if (!(f = fopen(SWITCH_FILE, "r")))
		return;
	a->touch_off = false;
	while (fgets(ln, sizeof(ln), f)) {
		ln[strcspn(ln, "\r\n")] = 0;
		if (!strncmp(ln, "msg=", 4))
			snprintf(msg, sizeof(msg), "%.63s", ln + 4);
		else if (!strcmp(ln, "touch=0"))
			a->touch_off = true;
	}
	fclose(f);
	if (first || !msg[0])
		return;
	/* show what the switch did, on the card it concerns */
	if (a->dimmed) {
		a->dimmed = false;
		set_brightness(a->brightness);
	}
	a->last_touch = now;
	a->screen = S_CARDS;
	if (strstr(msg, "unnel"))
		a->card = card_index(a, K_TUNNEL);
	else if (strstr(msg, "Ad "))
		a->card = card_index(a, K_ADBLOCK);
	notice(a, msg, NULL, now, 3000);
}

/* is sysupgrade (or its stage2) running? */
static bool upgrading(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	bool found = false;

	if (!d)
		return false;
	while (!found && (e = readdir(d))) {
		char p[64], cmd[256] = "";
		FILE *f;
		size_t n;

		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		snprintf(p, sizeof(p), "/proc/%.20s/cmdline", e->d_name);
		if (!(f = fopen(p, "r")))
			continue;
		n = fread(cmd, 1, sizeof(cmd) - 1, f);
		fclose(f);
		for (size_t i = 0; i < n; i++)
			if (!cmd[i])
				cmd[i] = ' ';
		cmd[n] = 0;
		found = strstr(cmd, "sysupgrade") || strstr(cmd, "upgrade/stage2");
	}
	closedir(d);
	return found;
}

/* --- render test --------------------------------------------------------- */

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
	static struct app a;
	static const struct net demo[] = {
		{ 1, 4, "inuse", "Marriott_Guest" }, { 2, 3, "saved", "James iPhone" },
		{ 3, 3, "open", "Lobby Free WiFi" }, { 4, 1, "locked", "CONF-ROOM-5G" },
	};
	struct status *st = &a.st;
	char name[64];

	a.fake_now = 1796922000;	/* a fixed afternoon */
	a.brightness = 5;
	snprintf(a.pin, sizeof(a.pin), "482915");
	snprintf(st->uplink, sizeof(st->uplink), "Marriott_Guest");
	snprintf(st->clients, sizeof(st->clients), "3");
	snprintf(st->tunnel, sizeof(st->tunnel), "home");
	snprintf(st->kind, sizeof(st->kind), "repeater");
	snprintf(st->ts, sizeof(st->ts), "Running");
	snprintf(st->exitn, sizeof(st->exitn), "home-exit");
	snprintf(st->adblock_status, sizeof(st->adblock_status), "enabled");
	snprintf(st->slot, sizeof(st->slot), "b");
	snprintf(st->tag, sizeof(st->tag), "travel-2026.12.08-365ba3d");
	snprintf(st->uphase, sizeof(st->uphase), "available");
	snprintf(st->upto, sizeof(st->upto), "travel-2026.12.08-b299863");
	snprintf(st->names, sizeof(st->names), "MacBook-Pro,iPhone,Kindle");
	st->bars = 3;
	st->want_on = true;
	st->wired = false;
	st->phone = true;
	st->clock = true;
	st->adblock = 1;
	st->adblock_n = 615002;
	st->banip = 1;
	st->banip_n = 226717;
	st->lists_at = a.fake_now - 3 * 3600;
	st->temp = 51;
	st->nap = 1;
	snprintf(st->ap[0].ssid, sizeof(st->ap[0].ssid), "TravelAndChill");
	snprintf(st->ap[0].bands, sizeof(st->ap[0].bands), "2g,5g");
	a.m = (struct metrics){ .cpu = 12, .mem = 41, .down = 2.43e6, .up = 3.1e5, .have_rate = true };
	build_cards(&a);

	for (int i = 0; i < a.ncards; i++) {
		a.card = i;
		draw(&a, 0);
		snprintf(name, sizeof(name), "card%d-%d", i, a.cards[i].k);
		write_ppm(prefix, name);
	}
	/* unlocked versions of the cards that hide things */
	a.unlocked = true;
	snprintf(st->ap[0].key, sizeof(st->ap[0].key), "example-passphrase-123");
	st->ap[0].qr_ok = qr_encode(&st->ap[0].qr, "WIFI:T:WPA;S:TravelAndChill;P:example-passphrase-123;;", -1) == 0;
	a.card = card_index(&a, K_WIFI);
	draw(&a, 0); write_ppm(prefix, "wifi-unlocked");
	a.card = card_index(&a, K_DEVICES);
	draw(&a, 0); write_ppm(prefix, "devices-unlocked");
	a.unlocked = false;
	{
		static const char *ph[] = { "current", "other", "downloading", "error", "" };

		a.card = card_index(&a, K_FIRMWARE);
		for (unsigned k = 0; k < sizeof(ph) / sizeof(*ph); k++) {
			snprintf(st->uphase, sizeof(st->uphase), "%s", ph[k]);
			draw(&a, 0);
			snprintf(name, sizeof(name), "firmware-%s", ph[k][0] ? ph[k] : "unchecked");
			write_ppm(prefix, name);
		}
		snprintf(st->uphase, sizeof(st->uphase), "available");
	}
	/* a long SSID */
	snprintf(st->ap[0].ssid, sizeof(st->ap[0].ssid), "BandwidthAndChill");
	a.card = card_index(&a, K_WIFI);
	draw(&a, 0); write_ppm(prefix, "wifi-long");
	snprintf(st->ap[0].ssid, sizeof(st->ap[0].ssid), "TravelAndChill");

	/* tunnel states */
	static const char *states[] = { "off", "down", "paused", "signin", "direct" };
	a.card = card_index(&a, K_TUNNEL);
	for (unsigned i = 0; i < sizeof(states) / sizeof(*states); i++) {
		snprintf(st->tunnel, sizeof(st->tunnel), "%s", states[i]);
		st->want_on = strcmp(states[i], "off");
		draw(&a, 0);
		snprintf(name, sizeof(name), "tunnel-%s", states[i]);
		write_ppm(prefix, name);
	}
	a.card = card_index(&a, K_INTERNET);
	draw(&a, 0); write_ppm(prefix, "internet-signin");
	a.card = card_index(&a, K_OVERVIEW);
	draw(&a, 0); write_ppm(prefix, "overview-signin");
	snprintf(st->tunnel, sizeof(st->tunnel), "home");
	st->want_on = true;

	/* wired, no tunnel, clock not set yet */
	snprintf(st->kind, sizeof(st->kind), "wired");
	snprintf(st->uplink, sizeof(st->uplink), "Wired");
	st->bars = -1;
	st->wired = true;
	st->clock = false;
	draw(&a, 0); write_ppm(prefix, "overview-wired");
	a.card = card_index(&a, K_CONNECT);
	draw(&a, 0); write_ppm(prefix, "connect-wired");
	st->clock = true;
	snprintf(st->kind, sizeof(st->kind), "repeater");
	snprintf(st->uplink, sizeof(st->uplink), "Marriott_Guest");
	st->bars = 3;
	st->wired = false;

	/* mid-swipe and a notice */
	a.card = card_index(&a, K_TUNNEL);
	a.dragging = true;
	for (int i = 0; i <= 8; i++) {
		a.drag = -W * i / 8;
		draw(&a, 0);
		snprintf(name, sizeof(name), "swipe%d", i);
		write_ppm(prefix, name);
	}
	a.dragging = false;
	notice(&a, "Side switch: tunnel on", NULL, 0, 1000);
	draw(&a, 0); write_ppm(prefix, "notice");
	a.msg_until = 0;

	a.screen = S_PIN;
	snprintf(a.entry, sizeof(a.entry), "48");
	draw(&a, 0); write_ppm(prefix, "pin");
	a.screen = S_UPLINK;
	memcpy(a.nets, demo, sizeof(demo));
	a.nnet = 4;
	draw(&a, 0); write_ppm(prefix, "uplink");
	a.screen = S_SHEET;
	draw(&a, 0); write_ppm(prefix, "sheet");
	a.screen = S_CONFIRM;
	draw(&a, 0); write_ppm(prefix, "confirm");
	a.confirm = A_UPGRADE;
	draw(&a, 0); write_ppm(prefix, "confirm-upgrade");
	a.confirm = A_NONE;
	a.screen = S_BUSY;
	snprintf(a.busy_msg, sizeof(a.busy_msg), "Connecting home");
	draw(&a, 0); write_ppm(prefix, "busy");
	draw_splash("boot"); write_ppm(prefix, "splash-boot");
	draw_splash("upgrade"); write_ppm(prefix, "splash-upgrade");
	return 0;
}

int main(int argc, char **argv)
{
	const char *fbpath = "/dev/fb0", *test = NULL, *splash = NULL;
	static struct app a = { .brightness = 5, .timeout_s = 60, .st.bars = -1,
				.st.adblock = -1, .st.banip = -1 };
	struct touch t = { .fd = -1 };
	struct fbdev fb = { 0 };
	int rotation = 0, opt;
	bool print_qr = false, ignore = false;

	while ((opt = getopt(argc, argv, "f:r:b:i:t:s:qlS:")) != -1) {
		switch (opt) {
		case 'f': fbpath = optarg; break;
		case 'r': rotation = atoi(optarg); break;
		case 'b': a.brightness = atoi(optarg); break;
		case 's': a.timeout_s = atoi(optarg); break;
		case 'i': snprintf(t.path, sizeof(t.path), "%s", optarg); break;
		case 't': test = optarg; break;
		case 'q': print_qr = true; break;
		case 'l': theme_light(); break;
		case 'S': splash = optarg; break;
		default:
			fprintf(stderr, "usage: slate-panel [-f fb] [-r rot] [-b brightness] [-s screen-off-seconds] [-l] [-i evdev] [-t prefix] [-q] [-S boot|stop|upgrade]\n");
			return 2;
		}
	}
	if (test)
		return render_test(test);
	if (print_qr) {
		/* the Wi-Fi join code as rows of 0/1, for the web page */
		struct ap *ap = &a.st.ap[0];

		load_keys(&a, false);
		for (int y = 0; a.st.nap && ap->qr_ok && y < ap->qr.size; y++) {
			for (int x = 0; x < ap->qr.size; x++)
				putchar(ap->qr.m[y][x] ? '1' : '0');
			putchar('\n');
		}
		return a.st.nap && ap->qr_ok ? 0 : 1;
	}
	if (splash) {
		if (fb_open(&fb, fbpath, rotation))
			return 1;
		draw_splash(splash);
		fb_blit(&fb);
		set_brightness(a.brightness);
		return 0;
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
	load_pin(&a);
	build_cards(&a);

	while (!stop) {
		int64_t now = now_ms();
		struct pollfd pfd = { .fd = t.fd, .events = POLLIN };
		int st, ev;

		if (a.status_pid > 0 && waitpid(a.status_pid, &st, WNOHANG) == a.status_pid) {
			a.status_pid = 0;
			read_status(&a);
			build_cards(&a);
			if (a.unlocked && !a.keys)
				load_keys(&a, true);
			/* something changed that the owner should see (sign-in needed,
			 * tunnel down, back online): light the screen for one timeout */
			if (strcmp(a.seen_tunnel, a.st.tunnel)) {
				if (a.seen_tunnel[0] && a.dimmed) {
					a.dimmed = false;
					a.last_touch = now;
					set_brightness(a.brightness);
					a.screen = S_CARDS;
					a.card = card_index(&a, K_TUNNEL);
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
			a.screen = S_CARDS;
		}
		sample(&a, now);
		check_switch(&a, now);

		ev = touch_poll(&t, now);
		if (a.touch_off) {
			if (ev & T_RELEASE)
				notice(&a, "Touch is off: side switch", NULL, now, 2000);
			ev = 0;
		}
		if (ev & T_PRESS) {
			a.last_touch = now;
			ignore = a.dimmed || a.animating;
			if (a.dimmed) {
				/* the first touch only wakes the screen */
				a.dimmed = false;
				set_brightness(a.brightness);
			}
			a.dragging = false;
		}
		if (t.down && !ignore) {
			int dx = t.x - t.x0, dy = t.y - t.y0;

			a.last_touch = now;
			if (a.screen == S_CARDS && (a.dragging || (abs(dx) > 10 && abs(dx) > abs(dy)))) {
				a.dragging = true;
				a.drag = dx;
			}
		}
		if (ev & T_RELEASE) {
			int dx = t.x - t.x0, dy = t.y - t.y0;

			if (!ignore) {
				if (a.dragging)
					swipe(&a, dx, 0, now);
				else if (abs(dy) >= 22 && abs(dy) > abs(dx))
					swipe(&a, 0, dy, now);
				else if (abs(dx) >= SWIPE_PX)
					swipe(&a, dx, 0, now);
				else if (abs(dx) <= TAP_PX && abs(dy) <= TAP_PX)
					tap(&a, t.x0, t.y0, now);
			}
			a.dragging = false;
			ignore = false;
		}
		if (a.animating && now - a.anim_t0 >= ANIM_MS) {
			a.animating = false;
			a.card = (a.card + a.anim_dir + a.ncards) % a.ncards;
		}

		if (a.unlocked && now - a.last_touch > AUTOLOCK_MS)
			lock(&a);
		if (a.screen != S_CARDS && a.screen != S_BUSY && now - a.last_touch > AUTOLOCK_MS)
			a.screen = S_CARDS;
		if (a.timeout_s > 0 && !a.dimmed && a.screen != S_BUSY &&
		    now - a.last_touch > a.timeout_s * 1000LL) {
			/* screen off; back to the overview for the next look */
			a.dimmed = true;
			lock(&a);
			a.screen = S_CARDS;
			a.card = 0;
			set_brightness(0);
		}

		draw(&a, now);
		fb_blit(&fb);
		poll(&pfd, t.fd >= 0 ? 1 : 0, t.down || a.animating ? 16 : 200);
	}
	if (upgrading()) {
		/* sysupgrade is stopping everything: leave a note on the screen */
		draw_splash("upgrade");
		fb_blit(&fb);
	} else {
		memset(fb.mem, 0, fb.size);
	}
	return 0;
}
