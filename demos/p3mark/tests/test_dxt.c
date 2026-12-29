/* SPDX-License-Identifier: MIT */
/* The texture encoder against a decoder of its own. */
#include <stdio.h>
#include <stdlib.h>

#include "../src/p3mark.h"

static int failures, checks;

#define CHECK(cond, ...)								\
	do {										\
		checks++;								\
		if (!(cond)) {								\
			failures++;							\
			printf("  FAIL %s:%d: ", __func__, __LINE__);			\
			printf(__VA_ARGS__);						\
			putchar('\n');							\
		}									\
	} while (0)

/* A colour block as the format defines it, straight from its bytes. */
static void decode(const uint8_t in[8], int out[16][3])
{
	const uint32_t e[2] = { in[0] | (uint32_t)in[1] << 8, in[2] | (uint32_t)in[3] << 8 };
	int pal[4][3];

	for (int k = 0; k < 2; k++) {
		const int r = (int)(e[k] >> 11), g = (int)(e[k] >> 5 & 63), b = (int)(e[k] & 31);

		pal[k][0] = r << 3 | r >> 2;
		pal[k][1] = g << 2 | g >> 4;
		pal[k][2] = b << 3 | b >> 2;
	}
	for (int c = 0; c < 3; c++) {
		if (e[0] > e[1]) {
			pal[2][c] = (2 * pal[0][c] + pal[1][c]) / 3;
			pal[3][c] = (pal[0][c] + 2 * pal[1][c]) / 3;
		} else {
			pal[2][c] = (pal[0][c] + pal[1][c]) / 2;
			pal[3][c] = 0;
		}
	}
	for (int i = 0; i < 16; i++)
		for (int c = 0; c < 3; c++)
			out[i][c] = pal[in[4 + i / 4] >> i % 4 * 2 & 3][c];
}

/* Largest difference of any channel of any texel, for a block encoded both ways. */
static int worst(const uint32_t px[16])
{
	int most = 0;

	for (int alpha = 0; alpha < 2; alpha++) {
		uint8_t packed[16];
		int got[16][3];

		pm_dxt_encode(px, 4, 4, alpha, packed);
		decode(&packed[alpha ? 8 : 0], got);
		for (int i = 0; i < 16; i++) {
			for (int c = 0; c < 3; c++) {
				const int d = abs(got[i][c] - (int)(px[i] >> (16 - 8 * c) & 255));

				most = d > most ? d : most;
			}
		}
	}
	return most;
}

/* Blocks of two colours need nothing but the end points: 5 bits per channel are 4 off at most. */
static void test_two_colours(void)
{
	static const uint32_t pair[][2] = {
		{ 0xfff00000, 0xff00e800 },	/* orthogonal to grey: used to become flat mud */
		{ 0xffff0000, 0xff00ff00 }, { 0xffff0000, 0xff0000ff }, { 0xff00ff00, 0xff0000ff },
		{ 0xffff00ff, 0xff00ff00 }, { 0xff00ffff, 0xffff0000 }, { 0xffffff00, 0xff0000ff },
		{ 0xff000000, 0xffffffff }, { 0xff808080, 0xff808080 },
	};
	uint32_t px[16], seed = 1;

	for (size_t k = 0; k < PM_COUNT(pair) + 20000; k++) {
		uint32_t two[2];

		for (int i = 0; i < 2; i++) {
			seed = seed * 1664525 + 1013904223;
			two[i] = k < PM_COUNT(pair) ? pair[k][i] : 0xff000000 | seed >> 8;
		}
		for (int layout = 0; layout < 3; layout++) {	/* checks, halves, one odd texel */
			for (int i = 0; i < 16; i++)
				px[i] = two[layout == 0 ? (i ^ i >> 2) & 1 : layout == 1 ? i >> 3 : i == 5];
			CHECK(worst(px) <= 5, "#%06x and #%06x, layout %d: off by %d", two[0] & 0xffffff,
			      two[1] & 0xffffff, layout, worst(px));
		}
	}
}

/* One channel varies most, but the block's axis lies in the plane of the other two. */
static void test_hidden_axis(void)
{
	uint32_t px[16];

	for (int i = 0; i < 16; i++) {
		const uint32_t gb = i & 1 ? 230 : 26, r = i & 2 ? 236 : 20;

		px[i] = 0xff000000 | r << 16 | gb << 8 | gb;
	}
	CHECK(worst(px) < 150, "off by %d", worst(px));
}

int main(void)
{
	test_two_colours();
	test_hidden_axis();
	printf("dxt: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
