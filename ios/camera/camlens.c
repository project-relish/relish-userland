/*
 * camlens: a look at one of the phone's sensors through /dev/hakios-camera, with no iOS in the way (camera-lens-test.sh).
 *   camlens SENSOR OUT.bmp     1 main, 2 front, 3 ultra-wide, 4 telephoto
 * Sets the exposure by the picture's own light, moves the focus motor over its way and back to the sharpest place, and writes the
 * picture a quarter of the size each way, colours balanced to grey, as the sensor gives it (not turned).
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "hakios.camera.h"

static int fd;
static uint8_t *buf;
static size_t bytes;
static struct hakios_camera_frame h;

static int
frame(int n)            /* the nth from now */
{
	for (int bad = 0; n > 0; ) {
		ssize_t r = read(fd, buf, bytes);
		if (r == (ssize_t)bytes) {
			n--;
		} else if (++bad > 4) {
			return -1;
		}
	}
	memcpy(&h, buf, sizeof(h));
	return 0;
}

static unsigned
px(unsigned x, unsigned y)
{
	const uint8_t *l = buf + h.header_bytes + (size_t)y * h.stride, *g = l + x / 4 * 5;
	return (unsigned)g[x & 3] << 2 | (g[4] >> (2 * (x & 3)) & 3);
}

static int
command(uint32_t what, uint32_t a, uint32_t b)
{
	struct hakios_camera_command c = { .command = what, .a = a, .b = b };
	return write(fd, &c, sizeof(c)) == (ssize_t)sizeof(c) ? 0 : -1;
}

/* the four places of a cell over the middle, above black */
static void
cells(double m[4])
{
	unsigned n = 0;
	m[0] = m[1] = m[2] = m[3] = 0;
	for (unsigned y = h.height / 8 & ~1u; y < h.height * 7 / 8; y += 34) {
		for (unsigned x = h.width / 8 & ~3u; x < h.width * 7 / 8; x += 36, n++) {
			for (int i = 0; i < 4; i++) {
				m[i] += (double)px(x + (i & 1), y + (i >> 1)) - h.black;
			}
		}
	}
	for (int i = 0; i < 4; i++) {
		m[i] = m[i] / n;
	}
}

static double
sharpness(void)
{
	double d = 0, s = 0;
	for (unsigned y = h.height * 3 / 8 & ~1u; y < h.height * 5 / 8; y += 4) {
		for (unsigned x = h.width * 3 / 8 & ~3u; x < h.width * 5 / 8; x += 4) {
			double a = px(x + 1, y), b = px(x + 5, y), c = px(x + 1, y + 4);
			d += (a - b) * (a - b) + (a - c) * (a - c);
			s += a;
		}
	}
	return s > 0 ? 1e6 * d / (s * s) : 0;
}

static void
bmp(const char *path)
{
	unsigned w = h.width / 4 & ~3u, t = h.height / 4;
	double m[4], gain[3];
	/* red's place in the cell (0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR), blue's is across from it */
	int r = (int)(h.bayer & 3), b = 3 - r;
	uint8_t head[54] = { 'B', 'M' }, *line = malloc(w * 3);
	uint32_t v[] = { 54 + w * 3 * t, 0, 54, 40, w, (uint32_t)-(int)t, 1 | 24 << 16 };
	FILE *f = fopen(path, "wb");

	if (f == NULL || line == NULL) {
		printf("%s: %s\n", path, strerror(errno));
		return;
	}
	cells(m);
	double g = (m[0] + m[1] + m[2] + m[3] - m[r] - m[b]) / 2;
	g = g < 1 ? 1 : g;
	gain[0] = m[r] > 1 ? g / m[r] : 1;
	gain[1] = 1;
	gain[2] = m[b] > 1 ? g / m[b] : 1;
	memcpy(head + 2, v, sizeof(v));
	fwrite(head, 1, sizeof(head), f);
	for (unsigned y = 0; y < t; y++) {
		for (unsigned x = 0; x < w; x++) {
			double c[4] = { 0 };
			for (unsigned k = 0; k < 4; k++) {
				for (int i = 0; i < 4; i++) {
					c[i] += px(x * 4 + (k & 1) * 2 + (i & 1), y * 4 + (k >> 1) * 2 + (i >> 1)) / 4.0;
				}
			}
			double rgb[3] = { c[r], (c[0] + c[1] + c[2] + c[3] - c[r] - c[b]) / 2, c[b] };
			for (int i = 0; i < 3; i++) {
				double p = (rgb[i] - h.black) * gain[i] / 900;
				p = p < 0 ? 0 : p > 1 ? 1 : p;
				line[x * 3 + 2 - i] = (uint8_t)(255 * pow(p, 1 / 2.2));
			}
		}
		fwrite(line, 3, w, f);
	}
	fclose(f);
	free(line);
}

int
main(int argc, char **argv)
{
	static const char *const names[] = { "", "main", "front", "ultra-wide", "telephoto" };
	uint32_t sensor = argc > 2 ? (uint32_t)atoi(argv[1]) : 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (sensor < 1 || sensor > 4) {
		return 2;
	}
	const char *name = names[sensor];
	if ((fd = open(HAKIOS_CAMERA_DEVICE, O_RDWR)) < 0) {
		printf("%s: %s\n", HAKIOS_CAMERA_DEVICE, strerror(errno));
		return 1;
	}
	if (command(HAKIOS_CAMERA_SENSOR, sensor, ~0u) != 0) {
		printf("%s: the kernel does not have it (%s): an older boot image?\n", name, strerror(errno));
		return 1;
	}
	if (read(fd, &h, sizeof(h)) != (ssize_t)sizeof(h) || h.sensor != sensor) {
		printf("%s: no header (another program has the camera?)\n", name);
		return 1;
	}
	bytes = h.header_bytes + (size_t)h.stride * h.height;
	buf = malloc(bytes);
	if (buf == NULL || frame(1) != 0) {
		printf("%s: NO FRAMES (%s)\n", name, strerror(errno));
		return 1;
	}
	uint64_t first = h.sequence;
	double m[4], level = 0;
	for (int i = 0; i < 14; i++) {
		if (frame(3) != 0) {
			printf("%s: the frames stopped after %llu\n", name, (unsigned long long)h.sequence);
			return 1;
		}
		cells(m);
		level = (m[0] + m[1] + m[2] + m[3]) / 4;
		double by = 180 / (level < 2 ? 2 : level);
		if (by > 0.85 && by < 1.18) {
			break;
		}
		by = by > 8 ? 8 : by < 0.1 ? 0.1 : by;
		double all = (double)h.exposure_lines * h.gain / h.gain_unity * by, most = h.frame_lines_min - h.margin;
		double lines = all < most ? (all < 2 ? 2 : all) : most, gain = all / lines;
		gain = gain < 1 ? 1 : gain * h.gain_unity > h.gain_max ? (double)h.gain_max / h.gain_unity : gain;
		if (command(HAKIOS_CAMERA_EXPOSURE, (uint32_t)lines, (uint32_t)(gain * h.gain_unity)) != 0) {
			printf("%s: the exposure was not taken\n", name);
			break;
		}
	}
	printf("%s: %ux%u, %llu frames, %.1f a second; exposure %.1f ms, gain %.1fx; light %.0f, the cell's places %.0f %.0f / %.0f %.0f\n",
	    name, h.width, h.height, (unsigned long long)(h.sequence - first + 1), 1e9 / ((double)h.frame_lines * h.line_ns),
	    h.exposure_lines * (double)h.line_ns / 1e6, (double)h.gain / h.gain_unity, level, m[0], m[1], m[2], m[3]);
	if (h.focus == HAKIOS_CAMERA_NO_FOCUS) {
		printf("%s: no focus motor\n", name);
	} else {
		double best = -1;
		uint32_t at = h.focus;
		printf("%s: sharpness by the lens's place:", name);
		for (uint32_t p = 60; p <= 1000; p += 94) {
			command(HAKIOS_CAMERA_FOCUS, p, 0);
			if (frame(p == 60 ? 5 : 3) != 0) {
				break;
			}
			double s = sharpness();
			printf(" %u:%.1f", p, s);
			if (s > best) {
				best = s;
				at = p;
			}
		}
		printf("\n");
		for (uint32_t p = 900; p > at; p = p > 120 ? p - 120 : 0) {     /* (not thrown back in one go) */
			command(HAKIOS_CAMERA_FOCUS, p, 0);
			usleep(20000);
		}
		command(HAKIOS_CAMERA_FOCUS, at, 0);
	}
	if (frame(6) == 0) {
		bmp(argv[2]);
	}
	close(fd);
	return 0;
}
