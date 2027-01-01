/*
 * fusion.h (2026-12-24): device motion from the raw accelerometer, gyro and magnetometer, and the two reports CoreMotion 27.2
 * reads it from. On the iPhone this port identifies as, Apple's sensor coprocessor does this, not iOS: CLSensorFusionServiceSPU
 * and CLCompass7 take finished reports from the HID services at page FF0C, usage 5 (six axes: Level, games, parallax) and
 * usage 4 (nine axes: Compass, heading). Layouts and field names were read from CoreMotion's own code (populateDeviceMotion,
 * CLCompass7::onDeviceMotionServiceIohidEvent and their log formats). Pure C, no I/O: tested by fusion-test.c.
 *
 * Input, SLPI units and signs: accel m/s^2 (face up at rest z = +9.8), gyro rad/s, mag microtesla; x right, y up, z out of the
 * screen. Quaternions are x y z w, device to world. World six axes: z up, any heading. Nine axes: z up, x magnetic north, y west.
 * MIT.
 */
#ifndef SWEET_FUSION_H
#define SWEET_FUSION_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define FUS_G		9.80665f
#define FUS_MAGN	48

struct fusion {
	float q6[4], q9[4];
	float out[4];			/* q6 as iOS gets it: steady in the hand (fus_steady) */
	float bias[3];			/* gyro, rad/s */
	float up[3], acc[3];		/* unit "up" and the acceleration in g, device axes, SLPI sign */
	float w[3];			/* last rate without the bias */
	float mag[3], magb[3], magr;	/* raw field, hard-iron offset, field strength */
	int level;			/* the offset: 0 none, 1 the DSP's or an old one, 2 fitted in this run */
	bool have_acc, have_q, have_q9, have_mag, have_bias, new_fit;
	float still;			/* seconds without movement */
	float still_w[3];
	float pts[FUS_MAGN][3];		/* raw field in different directions, for the fit */
	unsigned npts, off, soft_fits;
};

static inline float fus_dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static inline float fus_len(const float a[3]) { return sqrtf(fus_dot(a, a)); }

static inline void fus_qmul(const float a[4], const float b[4], float o[4])
{
	const float r[4] = {
		a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
		a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
		a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
		a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2] };
	const float n = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
	for (int i = 0; i < 4; i++)
		o[i] = n > 0 ? r[i] / n : i == 3;
}

/* rows of the rotation matrix, device to world */
static inline void fus_mat(const float q[4], float m[3][3])
{
	const float x = q[0], y = q[1], z = q[2], w = q[3];
	m[0][0] = 1 - 2 * (y * y + z * z); m[0][1] = 2 * (x * y - w * z); m[0][2] = 2 * (x * z + w * y);
	m[1][0] = 2 * (x * y + w * z); m[1][1] = 1 - 2 * (x * x + z * z); m[1][2] = 2 * (y * z - w * x);
	m[2][0] = 2 * (x * z - w * y); m[2][1] = 2 * (y * z + w * x); m[2][2] = 1 - 2 * (x * x + y * y);
}

/* the shortest rotation that takes the device's `up` to world z */
static inline void fus_tilt(const float up[3], float q[4])
{
	if (up[2] < -0.9999f) {			/* face down: half a turn about y */
		q[0] = 0; q[1] = 1; q[2] = 0; q[3] = 0;
		return;
	}
	const float t[4] = { up[1], -up[0], 0, 1 + up[2] };
	const float one[4] = { 0, 0, 0, 1 };
	fus_qmul(t, one, q);
}

static inline void fus_init(struct fusion *f)
{
	memset(f, 0, sizeof(*f));
	f->q6[3] = f->q9[3] = f->out[3] = 1;
}

static inline void fus_mag_offset(struct fusion *f, const float b[3], int level)
{
	if (level < f->level)
		return;
	memcpy(f->magb, b, sizeof(f->magb));
	f->level = level;
	f->off = 0;
	f->have_q9 = false;			/* north moved: take it again instead of drifting there */
}

static inline void fus_accel(struct fusion *f, const float a[3])
{
	const float n = fus_len(a);
	if (!(n > 0.1f * FUS_G) || !(n < 16 * FUS_G)) {
		f->have_acc = false;		/* falling (or no number): nothing says where down is */
		if (n < 16 * FUS_G)
			for (int i = 0; i < 3; i++)
				f->acc[i] = a[i] / FUS_G;
		return;
	}
	for (int i = 0; i < 3; i++) {
		f->up[i] = a[i] / n;
		f->acc[i] = a[i] / FUS_G;
	}
	f->have_acc = true;
}

/* least squares sphere |m|^2 = 2 m.c + k through the points; false when they do not surround the centre */
static inline bool fus_fit(const float p[][3], unsigned n, float c[3], float *radius, float *rms)
{
	double A[4][5] = { { 0 } }, o[3] = { 0 };
	for (unsigned k = 0; k < n; k++)
		for (int i = 0; i < 3; i++)
			o[i] += p[k][i] / n;
	for (unsigned k = 0; k < n; k++) {
		const double v[4] = { 2 * (p[k][0] - o[0]), 2 * (p[k][1] - o[1]), 2 * (p[k][2] - o[2]), 1 };
		const double r = (v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / 4;
		for (int i = 0; i < 4; i++) {
			for (int j = 0; j < 4; j++)
				A[i][j] += v[i] * v[j];
			A[i][4] += v[i] * r;
		}
	}
	for (int i = 0; i < 4; i++) {
		int b = i;
		for (int j = i + 1; j < 4; j++)
			if (fabs(A[j][i]) > fabs(A[b][i]))
				b = j;
		if (fabs(A[b][i]) < 1e-6)
			return false;
		for (int j = 0; j < 5; j++) {
			const double t = A[i][j]; A[i][j] = A[b][j]; A[b][j] = t;
		}
		for (int k = 0; k < 4; k++)
			if (k != i) {
				const double m = A[k][i] / A[i][i];
				for (int j = i; j < 5; j++)
					A[k][j] -= m * A[i][j];
			}
	}
	double x[4], e = 0;
	for (int i = 0; i < 4; i++)
		x[i] = A[i][4] / A[i][i];
	const double r2 = x[3] + x[0] * x[0] + x[1] * x[1] + x[2] * x[2];
	if (!(r2 > 0))
		return false;
	const double r = sqrt(r2);
	float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
	for (int i = 0; i < 3; i++)
		c[i] = (float)(x[i] + o[i]);
	for (unsigned k = 0; k < n; k++) {
		const float d[3] = { p[k][0] - c[0], p[k][1] - c[1], p[k][2] - c[2] };
		const double t = fus_len(d) - r;
		e += t * t;
		for (int i = 0; i < 3; i++) {
			lo[i] = fminf(lo[i], d[i]);
			hi[i] = fmaxf(hi[i], d[i]);
		}
	}
	*radius = (float)r;
	*rms = (float)sqrt(e / n);
	for (int i = 0; i < 3; i++)
		if (hi[i] < 0.35 * r || lo[i] > -0.35 * r)	/* seen from both sides on every axis */
			return false;
	return r > 15 && r < 90 && *rms < 0.12 * r;
}

/*
 * 2026-12-24: a usable offset from an ordinary turn of the wrist, long before the phone was seen from every side (the first run
 * on the phone never got there: no heading at all). Same sphere, but with what is known beforehand: the earth's field is
 * 25-65 uT and the offset not kilometres away. Least squares with those two as weak terms, from six starting points beside the
 * middle of the readings (a flat turn leaves two centres, above and below; which one hardly matters to the heading).
 */
static inline double fus_soft_run(const float p[][3], unsigned n, const double m[3], double x[4])
{
	double cost = 1e30, lam = 1e-3;
	for (int it = 0; it < 40; it++) {
		double H[4][5] = { { 0 } }, y[4], c = 0;
		for (int pass = 0; pass < 1; pass++) {
			for (unsigned k = 0; k < n; k++) {
				const double d[3] = { p[k][0] - x[0], p[k][1] - x[1], p[k][2] - x[2] };
				const double l = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) + 1e-9, e = (l - x[3]) / 2;
				const double J[4] = { -d[0] / l / 2, -d[1] / l / 2, -d[2] / l / 2, -0.5 };
				c += e * e;
				for (int i = 0; i < 4; i++) {
					for (int j = 0; j < 4; j++)
						H[i][j] += J[i] * J[j];
					H[i][4] -= J[i] * e;
				}
			}
			for (int i = 0; i < 3; i++) {
				const double e = (x[i] - m[i]) / 100;
				c += e * e;
				H[i][i] += 1e-4;
				H[i][4] -= e / 100;
			}
			const double e = (x[3] - 48) / 8;
			c += e * e;
			H[3][3] += 1.0 / 64;
			H[3][4] -= e / 8;
		}
		if (fabs(cost - c) < 1e-6 * (1 + c))
			return c;
		cost = c;
		for (int i = 0; i < 4; i++)
			H[i][i] *= 1 + lam;
		for (int i = 0; i < 4; i++) {		/* symmetric and positive: no pivoting needed */
			for (int k = i + 1; k < 4; k++) {
				const double f = H[k][i] / H[i][i];
				for (int j = i; j < 5; j++)
					H[k][j] -= f * H[i][j];
			}
		}
		for (int i = 3; i >= 0; i--) {
			y[i] = H[i][4];
			for (int j = i + 1; j < 4; j++)
				y[i] -= H[i][j] * y[j];
			y[i] /= H[i][i];
			if (!(fabs(y[i]) < 1e4))
				return 1e30;
		}
		for (int i = 0; i < 4; i++)
			x[i] += y[i];
	}
	return cost;
}

static inline bool fus_soft(const float p[][3], unsigned n, float c[3], float *radius)
{
	double m[3] = { 0 }, best = 1e30;
	float ext = 0;
	for (unsigned k = 0; k < n; k++) {
		const float d[3] = { p[k][0] - p[0][0], p[k][1] - p[0][1], p[k][2] - p[0][2] };
		ext = fmaxf(ext, fus_len(d));
		for (int i = 0; i < 3; i++)
			m[i] += p[k][i] / (double)n;
	}
	if (n < 4 || ext < 30)
		return false;
	for (int s = 0; s < 6; s++) {
		double x[4] = { m[0], m[1], m[2], 48 };
		x[s / 2] += s & 1 ? 35 : -35;
		const double e = fus_soft_run(p, n, m, x);
		if (e < best && x[3] > 15 && x[3] < 90) {
			best = e;
			for (int i = 0; i < 3; i++)
				c[i] = (float)x[i];
			*radius = (float)x[3];
		}
	}
	return best < 1e29 && sqrt(best / n) * 2 < 0.2 * *radius;
}

static inline void fus_mag(struct fusion *f, const float m[3])
{
	if (!(fus_len(m) < 4000))
		return;
	memcpy(f->mag, m, sizeof(f->mag));
	f->have_mag = true;
	/* an offset that no longer fits (a magnetic case, a car): after 10 s of wrong strength, start over */
	if (f->level == 2) {
		const float d[3] = { m[0] - f->magb[0], m[1] - f->magb[1], m[2] - f->magb[2] };
		if (fabsf(fus_len(d) - f->magr) > 0.35f * f->magr) {
			if (++f->off > 250) {
				f->level = 1;
				f->npts = f->off = 0;
			}
		} else {
			f->off = 0;
		}
	}
	for (unsigned i = 0; i < f->npts; i++) {
		const float d[3] = { m[0] - f->pts[i][0], m[1] - f->pts[i][1], m[2] - f->pts[i][2] };
		if (fus_len(d) < 9)
			return;			/* nothing new */
	}
	if (f->npts == FUS_MAGN) {
		memmove(f->pts[0], f->pts[1], sizeof(f->pts[0]) * (FUS_MAGN - 1));
		f->npts--;
	}
	memcpy(f->pts[f->npts++], m, sizeof(f->pts[0]));
	float c[3], r, rms;
	if (f->npts >= 12 && fus_fit((const float (*)[3])f->pts, f->npts, c, &r, &rms)) {
		const float d[3] = { c[0] - f->magb[0], c[1] - f->magb[1], c[2] - f->magb[2] };
		const bool moved = f->level != 2 || fus_len(d) > 4;
		f->magr = r;
		if (moved) {
			fus_mag_offset(f, c, 2);
			f->new_fit = true;
		}
	} else if (f->level < 2 && fus_soft((const float (*)[3])f->pts, f->npts, c, &r)) {
		const float d[3] = { c[0] - f->magb[0], c[1] - f->magb[1], c[2] - f->magb[2] };
		f->magr = r;
		if (f->level == 0 || fus_len(d) > 4) {
			fus_mag_offset(f, c, 1);
			f->soft_fits++;
		}
	}
}

/* turn the attitude by rate w (device axes) for dt */
static inline void fus_turn(float q[4], const float w[3], float dt)
{
	const float a = fus_len(w) * dt / 2, k = a > 1e-6f ? sinf(a) / a * dt / 2 : dt / 2;
	const float r[4] = { w[0] * k, w[1] * k, w[2] * k, cosf(a) };
	fus_qmul(q, r, q);
}

/* one gyro sample, dt seconds after the one before: both attitudes */
/*
 * 2027-01-01: the Home Screen's icons and the wallpaper follow the attitude (parallax) and shook with the sensors' noise and the hand's tremor. What iOS gets
 * now leaves out up to FUS_PLAY degrees of it while the phone hardly turns and makes that up slowly, so that Level is right after a second or two; the
 * faster the phone turns, the less is left out, from about 30 degrees a second nothing: games feel no delay.
 */
#define FUS_PLAY	0.5f
static inline void fus_steady(struct fusion *f, float dt)
{
	const float c[4] = { -f->out[0], -f->out[1], -f->out[2], f->out[3] };
	float d[4];
	fus_qmul(c, f->q6, d);
	const float s = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	const float sign = d[3] < 0 ? -2.0f : 2.0f, angle = 2 * atan2f(s, fabsf(d[3]));
	if (!(angle < 0.35f)) {			/* a jump, or the start */
		memcpy(f->out, f->q6, sizeof(f->out));
		return;
	}
	if (angle < 1e-6f)
		return;
	const float play = FUS_PLAY / 57.29578f * fmaxf(0, fminf(1, 1 - (fus_len(f->w) - 0.05f) / 0.45f));
	const float over = fmaxf(0, angle - play), part = (over + (angle - over) * fminf(1, dt / 1.2f)) / angle;
	const float turn[3] = { sign * d[0] * part, sign * d[1] * part, sign * d[2] * part };
	fus_turn(f->out, turn, 1);
}

static inline void fus_gyro(struct fusion *f, const float g[3], float dt)
{
	if (!(dt > 0) || dt > 0.5f)
		dt = 0;				/* a gap: keep the attitude, let gravity pull it back */
	if (!(fus_len(g) < 100) || !(f->have_acc || f->have_q))
		return;
	if (!f->have_q) {
		fus_tilt(f->up, f->q6);
		f->have_q = true;
	}
	/* at rest the gyro reads its own bias */
	float d[3] = { g[0] - f->still_w[0], g[1] - f->still_w[1], g[2] - f->still_w[2] };
	const float an = fus_len(f->acc);
	if (fus_len(d) < 0.02f && fus_len(g) < 0.12f && fabsf(an - 1) < 0.05f) {
		f->still += dt;
		if (f->still > 1) {
			const float k = f->have_bias ? fminf(1, dt / 2) : 1;
			for (int i = 0; i < 3; i++)
				f->bias[i] += k * (f->still_w[i] - f->bias[i]);
			f->have_bias = true;
		}
	} else {
		f->still = 0;
	}
	for (int i = 0; i < 3; i++) {
		f->still_w[i] += (f->still > 0 ? fminf(1, dt / 0.5f) : 1) * d[i];
		f->w[i] = g[i] - f->bias[i];
	}
	/* gravity corrects the tilt, only while the phone is not being pushed about */
	const float kp = f->have_acc && fabsf(an - 1) < 0.15f ? 1.0f : 0;
	for (int which = 0; which < 2; which++) {
		float *q = which ? f->q9 : f->q6, R[3][3], e[3];
		if (which && !f->have_q9)
			continue;
		fus_turn(q, f->w, dt);
		/* the accelerometer's sample belongs to the attitude after the turn */
		fus_mat(q, R);
		const float *v = R[2], *a = f->up;
		e[0] = kp * (a[1] * v[2] - a[2] * v[1]);
		e[1] = kp * (a[2] * v[0] - a[0] * v[2]);
		e[2] = kp * (a[0] * v[1] - a[1] * v[0]);
		fus_turn(q, e, dt);
	}
	fus_steady(f, dt);
	if (!f->have_mag || f->level == 0)
		return;
	if (!f->have_q9)
		memcpy(f->q9, f->q6, sizeof(f->q9));
	float R[3][3];
	fus_mat(f->q9, R);
	const float m[3] = { f->mag[0] - f->magb[0], f->mag[1] - f->magb[1], f->mag[2] - f->magb[2] };
	const float n = fus_dot(R[0], m), w = fus_dot(R[1], m), h = sqrtf(n * n + w * w);
	if (h < 5)
		return;				/* no horizontal field to speak of */
	const float turn = -atan2f(w, n) * (f->have_q9 ? fminf(1, dt / 1.5f) : 1);
	const float z[4] = { 0, 0, sinf(turn / 2), cosf(turn / 2) };
	fus_qmul(z, f->q9, f->q9);
	f->have_q9 = true;
}

/* degrees clockwise from magnetic north: where the top edge points, or, the more upright the phone, the camera */
static inline float fus_heading(const struct fusion *f)
{
	float R[3][3];
	fus_mat(f->q9, R);
	const float s = fmaxf(0, R[2][1]);
	const float north = R[0][1] - s * R[0][2], west = R[1][1] - s * R[1][2];
	float h = atan2f(-west, north) * 57.2957795f;
	return h < 0 ? h + 360 : h >= 360 ? h - 360 : h;
}

/* CMDeviceMotionReport status bits, named by CoreMotion's log line */
#define FUS_ST_GRAVITY		(1u << 2)
#define FUS_ST_YAW		(1u << 3)
#define FUS_ST_BIAS		(1u << 4)
#define FUS_ST_INIT		(1u << 8)
#define FUS_ST_GYROCAL		(1u << 9)
#define FUS_ST_COMPASSCAL	(1u << 10)
#define FUS_ST_NORTH		(1u << 13)

static inline void fus_put(uint8_t *p, const float *v, unsigned n) { memcpy(p, v, 4 * n); }

static inline uint16_t fus_status(const struct fusion *f)
{
	return (uint16_t)(FUS_ST_INIT | FUS_ST_GRAVITY | (f->have_bias ? FUS_ST_GYROCAL | FUS_ST_BIAS : 0));
}

static inline void fus_user(const struct fusion *f, const float q[4], float ua[3])
{
	float R[3][3];
	fus_mat(q, R);
	for (int i = 0; i < 3; i++)
		ua[i] = R[2][i] - f->acc[i];	/* Apple's sign: at rest accel = gravity = (0, 0, -1) face up */
}

#define FUS_REPORT6	60
#define FUS_REPORT9	108

/* 0 type 3, 2 status, 4 client id, 12 quaternion, 28 rotation rate rad/s, 40 user acceleration g, 52 two scale defaults */
static inline unsigned fus_report6(const struct fusion *f, uint8_t o[FUS_REPORT6])
{
	const uint16_t st = fus_status(f);
	const float tail[2] = { 1.0f, 0.04f };
	float ua[3];
	if (!f->have_q)
		return 0;
	fus_user(f, f->q6, ua);
	memset(o, 0, FUS_REPORT6);
	o[0] = 3;
	memcpy(o + 1, &st, 2);			/* unaligned: the six-axis report has its status at 1 */
	fus_put(o + 12, f->out, 4);
	fus_put(o + 28, f->w, 3);
	fus_put(o + 40, ua, 3);
	fus_put(o + 52, tail, 2);
	return FUS_REPORT6;
}

/* 0 type 2, 1 level, 2 status, 4 client id, 16 raw field, 28 quaternion, 44 rotation rate, 56 user acceleration, 68 heading,
 * 72 its accuracy (degrees), 76 the field's offset, 88 the offset's variance, 100 two scale defaults */
static inline unsigned fus_report9(const struct fusion *f, uint8_t o[FUS_REPORT9])
{
	const uint16_t st = (uint16_t)(fus_status(f) | FUS_ST_YAW | FUS_ST_NORTH | (f->level == 2 ? FUS_ST_COMPASSCAL : 0));
	const float tail[2] = { 1.0f, 0.04f };
	const float head[2] = { fus_heading(f), f->level == 2 ? 10.0f : 25.0f };
	const float v = f->level == 2 ? 1.0f : 9.0f, var[3] = { v, v, v };
	float ua[3];
	if (!f->have_q9)
		return 0;
	fus_user(f, f->q9, ua);
	memset(o, 0, FUS_REPORT9);
	o[0] = 2;
	o[1] = (uint8_t)f->level;
	memcpy(o + 2, &st, 2);
	fus_put(o + 16, f->mag, 3);
	fus_put(o + 28, f->q9, 4);
	fus_put(o + 44, f->w, 3);
	fus_put(o + 56, ua, 3);
	fus_put(o + 68, head, 2);
	fus_put(o + 76, f->magb, 3);
	fus_put(o + 88, var, 3);
	fus_put(o + 100, tail, 2);
	return FUS_REPORT9;
}
#endif
