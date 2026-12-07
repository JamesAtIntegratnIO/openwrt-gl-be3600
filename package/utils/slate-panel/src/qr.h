// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Minimal QR encoder: byte mode, error correction level L, versions 1-5
 * (one Reed-Solomon block, up to 106 bytes). Enough for a WIFI: join string.
 */
#ifndef SLATE_PANEL_QR_H
#define SLATE_PANEL_QR_H

#include <stdint.h>
#include <string.h>

#define QR_MAX_SIZE 37	/* version 5 */

struct qr {
	int size;
	int mask;
	uint8_t m[QR_MAX_SIZE][QR_MAX_SIZE];	/* 1 = dark */
	uint8_t fn[QR_MAX_SIZE][QR_MAX_SIZE];	/* 1 = function module */
};

static const int qr_total_cw[] = { 0, 26, 44, 70, 100, 134 };
static const int qr_ec_cw[] = { 0, 7, 10, 15, 20, 26 };

static uint8_t qr_gf_mul(uint8_t a, uint8_t b)
{
	uint8_t r = 0;

	while (b) {
		if (b & 1)
			r ^= a;
		a = (a << 1) ^ ((a & 0x80) ? 0x1D : 0);
		b >>= 1;
	}
	return r;
}

static void qr_rs(const uint8_t *data, int nd, uint8_t *ec, int ne)
{
	uint8_t gen[32] = { 0 };
	uint8_t root = 1;

	if (ne < 1 || ne > 30)
		return;
	gen[ne - 1] = 1;
	for (int i = 0; i < ne; i++) {
		for (int j = 0; j < ne; j++) {
			gen[j] = qr_gf_mul(gen[j], root);
			if (j + 1 < ne)
				gen[j] ^= gen[j + 1];
		}
		root = qr_gf_mul(root, 2);
	}
	memset(ec, 0, ne);
	for (int i = 0; i < nd; i++) {
		uint8_t f = data[i] ^ ec[0];

		memmove(ec, ec + 1, ne - 1);
		ec[ne - 1] = 0;
		for (int j = 0; j < ne; j++)
			ec[j] ^= qr_gf_mul(gen[j], f);
	}
}

static void qr_set(struct qr *q, int x, int y, int dark)
{
	if (x < 0 || y < 0 || x >= q->size || y >= q->size)
		return;
	q->m[y][x] = dark;
	q->fn[y][x] = 1;
}

static void qr_finder(struct qr *q, int cx, int cy)
{
	for (int dy = -4; dy <= 4; dy++)
		for (int dx = -4; dx <= 4; dx++) {
			int d = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ?
				(dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);

			qr_set(q, cx + dx, cy + dy, d != 2 && d != 4);
		}
}

static void qr_format(struct qr *q, int mask)
{
	int data = (1 << 3) | mask;	/* level L = 01 */
	int rem = data, bits;

	for (int i = 0; i < 10; i++)
		rem = (rem << 1) ^ ((rem >> 9) * 0x537);
	bits = ((data << 10) | rem) ^ 0x5412;

	for (int i = 0; i <= 5; i++)
		qr_set(q, 8, i, (bits >> i) & 1);
	qr_set(q, 8, 7, (bits >> 6) & 1);
	qr_set(q, 8, 8, (bits >> 7) & 1);
	qr_set(q, 7, 8, (bits >> 8) & 1);
	for (int i = 9; i < 15; i++)
		qr_set(q, 14 - i, 8, (bits >> i) & 1);
	for (int i = 0; i < 8; i++)
		qr_set(q, q->size - 1 - i, 8, (bits >> i) & 1);
	for (int i = 8; i < 15; i++)
		qr_set(q, 8, q->size - 15 + i, (bits >> i) & 1);
	qr_set(q, 8, q->size - 8, 1);
}

static int qr_mask_bit(int mask, int x, int y)
{
	switch (mask) {
	case 0: return (x + y) % 2 == 0;
	case 1: return y % 2 == 0;
	case 2: return x % 3 == 0;
	case 3: return (x + y) % 3 == 0;
	case 4: return (x / 3 + y / 2) % 2 == 0;
	case 5: return x * y % 2 + x * y % 3 == 0;
	case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
	default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
	}
}

static void qr_apply_mask(struct qr *q, int mask)
{
	for (int y = 0; y < q->size; y++)
		for (int x = 0; x < q->size; x++)
			if (!q->fn[y][x] && qr_mask_bit(mask, x, y))
				q->m[y][x] ^= 1;
}

static int qr_penalty(const struct qr *q)
{
	int n = q->size, p = 0, dark = 0, k;

	for (int pass = 0; pass < 2; pass++)
		for (int a = 0; a < n; a++) {
			int run = 0, prev = -1;
			unsigned hist = 0;

			for (int b = 0; b < n; b++) {
				int v = pass ? q->m[b][a] : q->m[a][b];

				if (v == prev) {
					run++;
					if (run == 5)
						p += 3;
					else if (run > 5)
						p++;
				} else {
					run = 1;
					prev = v;
				}
				hist = ((hist << 1) | v) & 0x7FF;
				if (b >= 10 && (hist == 0x05D || hist == 0x5D0))
					p += 40;
			}
		}
	for (int y = 0; y < n - 1; y++)
		for (int x = 0; x < n - 1; x++) {
			int v = q->m[y][x];

			if (v == q->m[y][x + 1] && v == q->m[y + 1][x] && v == q->m[y + 1][x + 1])
				p += 3;
		}
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++)
			dark += q->m[y][x];
	k = (dark * 20 - n * n * 10);
	if (k < 0)
		k = -k;
	p += (k / (n * n)) * 10;
	return p;
}

/* returns 0, or -1 if the text is too long. force_mask < 0 picks the best */
static int qr_encode(struct qr *q, const char *text, int force_mask)
{
	static const int cap[] = { 0, 17, 32, 53, 78, 106 };
	int len = strlen(text), ver, nd, ne, pos = 0, bitlen, best = 0, bestp = -1;
	uint8_t cw[134] = { 0 };
	int i, x, y, up;

	for (ver = 1; ver <= 5 && cap[ver] < len; ver++)
		;
	if (ver > 5)
		return -1;
	ne = qr_ec_cw[ver];
	nd = qr_total_cw[ver] - ne;

#define QR_PUT(val, nbits) do { \
	for (int _b = (nbits) - 1; _b >= 0; _b--, pos++) \
		if (((val) >> _b) & 1) \
			cw[pos >> 3] |= 0x80 >> (pos & 7); \
} while (0)
	QR_PUT(4, 4);
	QR_PUT(len, 8);
	for (i = 0; i < len; i++)
		QR_PUT((uint8_t)text[i], 8);
	QR_PUT(0, (nd * 8 - pos) < 4 ? (nd * 8 - pos) : 4);
#undef QR_PUT
	i = (pos + 7) / 8;
	for (int pad = 0; i < nd; i++, pad ^= 1)
		cw[i] = pad ? 0x11 : 0xEC;
	qr_rs(cw, nd, cw + nd, ne);
	bitlen = qr_total_cw[ver] * 8;

	memset(q, 0, sizeof(*q));
	q->size = 17 + 4 * ver;
	qr_finder(q, 3, 3);
	qr_finder(q, q->size - 4, 3);
	qr_finder(q, 3, q->size - 4);
	for (i = 8; i < q->size - 8; i++) {
		qr_set(q, i, 6, i % 2 == 0);
		qr_set(q, 6, i, i % 2 == 0);
	}
	if (ver >= 2) {
		int c = q->size - 7;

		for (int dy = -2; dy <= 2; dy++)
			for (int dx = -2; dx <= 2; dx++)
				qr_set(q, c + dx, c + dy,
				       (dx == -2 || dx == 2 || dy == -2 || dy == 2) ||
				       (dx == 0 && dy == 0));
	}
	qr_format(q, 0);	/* reserves the format areas */

	i = 0;
	up = 1;
	for (x = q->size - 1; x >= 1; x -= 2) {
		if (x == 6)
			x = 5;
		for (int n = 0; n < q->size; n++) {
			y = up ? q->size - 1 - n : n;
			for (int c = 0; c < 2; c++) {
				int xx = x - c;

				if (q->fn[y][xx])
					continue;
				if (i < bitlen)
					q->m[y][xx] = (cw[i >> 3] >> (7 - (i & 7))) & 1;
				i++;
			}
		}
		up = !up;
	}

	for (int mk = 0; mk < 8; mk++) {
		int p;

		if (force_mask >= 0 && mk != force_mask)
			continue;
		qr_apply_mask(q, mk);
		qr_format(q, mk);
		p = qr_penalty(q);
		if (bestp < 0 || p < bestp) {
			bestp = p;
			best = mk;
		}
		qr_apply_mask(q, mk);
	}
	qr_apply_mask(q, best);
	qr_format(q, best);
	q->mask = best;
	return 0;
}

#endif
