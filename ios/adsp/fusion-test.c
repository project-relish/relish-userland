/* fusion.h against made-up motion: cc -O2 -Wall -fsanitize=address,undefined fusion-test.c -lm && ./a.out */
#include <stdio.h>
#include <stdlib.h>
#include "fusion.h"

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static float noise(float s) { return s * ((float)rand() / (float)RAND_MAX * 2 - 1); }

/* world here: x north, y west, z up; field 20 uT north, 45 down */
static const float field[3] = { 20, 0, -45 }, hard[3] = { -88, 66, -41 }, gbias[3] = { 0.02f, -0.015f, 0.01f };

static void feed(struct fusion *f, const float q[4], const float w[3], float dt)
{
	float R[3][3], a[3], g[3], m[3];
	fus_mat(q, R);
	for (int i = 0; i < 3; i++) {
		a[i] = R[2][i] * FUS_G + noise(0.05f);
		g[i] = w[i] + gbias[i] + noise(0.002f);
		m[i] = R[0][i] * field[0] + R[1][i] * field[1] + R[2][i] * field[2] + hard[i] + noise(0.4f);
	}
	fus_accel(f, a);
	fus_mag(f, m);
	fus_gyro(f, g, dt);
}

static void step(float q[4], const float w[3], float dt)
{
	fus_turn(q, w, dt);
}

static float tilt_err(const float a[4], const float b[4])
{
	float A[3][3], B[3][3];
	fus_mat(a, A);
	fus_mat(b, B);
	return acosf(fminf(1, fus_dot(A[2], B[2]))) * 57.3f;
}

static float hdiff(float a, float b) { float d = fmodf(a - b + 540, 360) - 180; return fabsf(d); }

/* flat, top edge at compass heading h */
static void flat(float h, float q[4])
{
	/* device y starts at west, heading 270 */
	const float a = -(h - 270) / 57.29578f;
	q[0] = q[1] = 0;
	q[2] = sinf(a / 2);
	q[3] = cosf(a / 2);
}

/* no tumbling: a heading from a flat turn (kind 0) and from a wrist wave of `amp` degrees (kind 1) */
static void ordinary(int hz, int kind, float amp)
{
	const float dt = 1.0f / hz, zero[3] = { 0 };
	struct fusion f;
	float q[4], worst = 0;
	fus_init(&f);
	flat(30, q);
	for (int i = 0; i < 3 * hz; i++)
		feed(&f, q, zero, dt);
	for (int i = 0; i < 12 * hz; i++) {
		const float t = i * dt, k = amp / 57.3f;
		const float turn[3] = { 0.1f * sinf(3 * t), 0.1f * cosf(2 * t), -0.55f };
		const float wave[3] = { k * 2 * cosf(2 * t), k * 1.7f * cosf(1.7f * t + 0.5f), k * 1.1f * cosf(1.1f * t) };
		const float *w = kind ? wave : turn;
		step(q, w, dt);
		feed(&f, q, w, dt);
	}
	CHECK(f.level >= 1 && f.have_q9, "%d Hz kind %d amp %.0f: no offset (%u points)", hz, kind, amp, f.npts);
	for (int h = 0; h < 360; h += 45) {
		struct fusion n = f;
		flat((float)h, q);
		n.have_q = n.have_q9 = false;	/* put down there, not turned there */
		for (int i = 0; i < hz; i++)
			feed(&n, q, zero, dt);
		worst = fmaxf(worst, hdiff(fus_heading(&n), (float)h));
	}
	printf("%3d Hz %s %2.0f: level %d, %u points, field %.0f, worst heading error %.1f\n", hz, kind ? "wave" : "turn", amp, f.level,
	       f.npts, f.magr, worst);
	CHECK(worst < 25, "heading off by %.1f", worst);
}

/* what the Home Screen's parallax gets: steady on the table and in the hand, right after a moment, and no delay in a turn */
static float shake(const float a[4], float last[4])
{
	const float c[4] = { -last[0], -last[1], -last[2], last[3] };
	float d[4];
	fus_qmul(c, a, d);
	memcpy(last, a, 4 * sizeof(float));
	return 2 * asinf(fminf(1, sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]))) * 57.3f;
}

static void steady(int hz)
{
	const float dt = 1.0f / hz, zero[3] = { 0 };
	struct fusion f;
	float q[4], lq[4], lo[4], raw[2] = { 0 }, out[2] = { 0 }, lag = 0;
	fus_init(&f);
	flat(30, q);
	for (int i = 0; i < 6 * hz; i++)
		feed(&f, q, zero, dt);
	memcpy(lq, f.q6, sizeof(lq));
	memcpy(lo, f.out, sizeof(lo));
	for (int k = 0; k < 2; k++)
		for (int i = 0; i < 10 * hz; i++) {
			const float t = i * dt, w[3] = { k * 0.12f * sinf(50 * t), k * 0.12f * cosf(43 * t), 0 };
			step(q, w, dt);
			feed(&f, q, w, dt);
			raw[k] += shake(f.q6, lq) / 10;
			out[k] += shake(f.out, lo) / 10;
		}
	for (int i = 0; i < hz; i++) {			/* a game's turn, 60 degrees a second */
		const float w[3] = { 1.05f, 0, 0 };
		step(q, w, dt);
		feed(&f, q, w, dt);
		lag = fmaxf(lag, tilt_err(f.out, f.q6));
	}
	for (int i = 0; i < 4 * hz; i++)
		feed(&f, q, zero, dt);
	printf("%3d Hz movement in degrees a second: table %.2f -> %.2f, hand %.2f -> %.2f; behind in a turn %.2f, 4 s after it %.2f\n", hz, raw[0], out[0], raw[1],
	       out[1], lag, tilt_err(f.out, f.q6));
	CHECK(out[0] < raw[0] / 3 && out[1] < raw[1] / 3, "not steady");
	CHECK(lag < 0.3f && tilt_err(f.out, f.q6) < 0.1f, "behind");
}

int main(void)
{
	steady(20);
	steady(50);
	steady(100);
	for (int hz = 25; hz <= 100; hz *= 2) {
		ordinary(hz, 0, 0);
		ordinary(hz, 1, 60);
		ordinary(hz, 1, 40);
		ordinary(hz, 1, 25);
	}
	const float zero[3] = { 0 };
	for (int hz = 25; hz <= 100; hz *= 2) {
		const float dt = 1.0f / hz;
		struct fusion f;
		fus_init(&f);
		float q[4];
		flat(120, q);
		for (int i = 0; i < 4 * hz; i++)
			feed(&f, q, zero, dt);
		CHECK(f.have_bias && fabsf(f.bias[0] - gbias[0]) < 0.003f && fabsf(f.bias[1] - gbias[1]) < 0.003f, "bias %f %f", f.bias[0], f.bias[1]);
		CHECK(tilt_err(f.q6, q) < 1, "flat tilt %f", tilt_err(f.q6, q));
		CHECK(!f.have_q9, "nine axes without an offset");
		/* wave it about in a figure eight for 20 s */
		for (int i = 0; i < 20 * hz; i++) {
			const float t = i * dt, w[3] = { 3 * sinf(1.3f * t), 2.5f * cosf(0.9f * t), 2 * sinf(0.7f * t + 1) };
			step(q, w, dt);
			feed(&f, q, w, dt);
			CHECK(i < hz || tilt_err(f.q6, q) < 6, "%d Hz moving tilt %f at %f", hz, tilt_err(f.q6, q), t);
			if (bad > 5)
				return 1;
		}
		CHECK(f.level == 2, "no fit");
		float d[3] = { f.magb[0] - hard[0], f.magb[1] - hard[1], f.magb[2] - hard[2] };
		CHECK(fus_len(d) < 3, "offset off by %f", fus_len(d));
		for (int h = 0; h < 360; h += 45) {
			flat((float)h, q);
			struct fusion n = f;
			n.have_q = n.have_q9 = false;
			for (int i = 0; i < 3 * hz; i++)
				feed(&n, q, zero, dt);
			CHECK(hdiff(fus_heading(&n), (float)h) < 6, "flat heading %d read %f", h, fus_heading(&n));
			/* pitch it up in steps to upright: the heading stays */
			for (int p = 0; p < 90; p += 5) {
				const float w[3] = { 5 / 57.29578f / (0.2f), 0, 0 };
				for (int i = 0; i < (int)(0.2f * hz); i++) {
					step(q, w, dt);
					feed(&n, q, w, dt);
				}
			}
			for (int i = 0; i < 2 * hz; i++)
				feed(&n, q, zero, dt);
			float R[3][3];
			fus_mat(q, R);
			CHECK(R[2][1] > 0.98f, "not upright %f", R[2][1]);
			CHECK(hdiff(fus_heading(&n), (float)h) < 8, "upright heading %d read %f", h, fus_heading(&n));
			uint8_t r9[FUS_REPORT9], r6[FUS_REPORT6];
			float v[4];
			uint64_t id;
			CHECK(fus_report9(&n, r9) == 108 && r9[0] == 2 && r9[1] == 2, "report 9");
			memcpy(v, r9 + 56, 12);
			CHECK(fus_len(v) < 0.05f, "user acceleration at rest %f", fus_len(v));
			memcpy(&id, r9 + 4, 8);
			CHECK(id == 0, "client id");
			CHECK(fus_report6(&n, r6) == 60 && r6[0] == 3, "report 6");
			memcpy(v, r6 + 12, 16);
			/* CoreMotion's own gravity from the quaternion: -(third row): upright = (0, -1, 0) */
			const float gy = -2 * (v[1] * v[2] + v[0] * v[3]);
			CHECK(gy < -0.98f, "gravity y %f", gy);
		}
		/* a push along x to the right: user acceleration +x */
		float a[3] = { 3, 0, FUS_G };
		fus_accel(&f, a);
		flat(0, f.q6);
		float ua[3];
		fus_user(&f, f.q6, ua);
		CHECK(ua[0] < -0.2f && fabsf(ua[2]) < 0.01f, "push %f %f", ua[0], ua[2]);
		/* rubbish in, no NaN out */
		const float nan3[3] = { NAN, 0, 0 }, inf3[3] = { INFINITY, 1, 1 };
		fus_accel(&f, nan3); fus_gyro(&f, nan3, dt); fus_mag(&f, nan3); fus_accel(&f, inf3); fus_gyro(&f, inf3, dt); fus_mag(&f, inf3);
		fus_gyro(&f, zero, NAN); fus_gyro(&f, zero, 100);
		CHECK(f.q6[3] == f.q6[3] && f.q9[0] == f.q9[0] && f.acc[0] == f.acc[0], "NaN");
	}
	printf(bad ? "%d failed\n" : "all passed\n", bad);
	return bad != 0;
}
