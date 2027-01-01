/* raise.h against made-up handling: cc -O2 -Wall raise-test.c -lm && ./a.out */
#include <stdio.h>
#include <stdlib.h>
#include "raise.h"
static int bad;
static uint64_t t;
static float noise(float s) { return s * ((float)rand() / (float)RAND_MAX * 2 - 1); }

/* turn from pitch p0 to p1 (degrees: 0 flat face up, 90 upright, -90 upside down) and roll likewise in `ms`; the wakes */
static int go(struct raise *r, int hz, float p0, float p1, float x0, float x1, int ms, float shake)
{
	int woke = 0;
	const int n = ms * hz / 1000;
	for (int i = 1; i <= n; i++) {
		const float s = (float)i / n, k = s * s * (3 - 2 * s), p = (p0 + (p1 - p0) * k) / 57.3f, x = (x0 + (x1 - x0) * k) / 57.3f;
		const float a[3] = { sinf(x) + noise(shake), sinf(p) * cosf(x) + noise(shake), cosf(p) * cosf(x) + noise(shake) };
		const float rate = fabsf(p1 - p0) / 57.3f / (ms / 1000.0f) * 6 * s * (1 - s) + fabsf(noise(shake * 2));
		t += 1000 / hz;
		woke += raise_step(r, a, rate, t);
	}
	return woke;
}
static void want(const char *what, int hz, int got, int exp)
{
	if (got != exp) { bad++; printf("FAIL %d Hz: %s: %d wakes, not %d\n", hz, what, got, exp); }
}

int main(void)
{
	static const int rates[] = { 20, 50, 100 };
	for (int q = 0; q < 3; q++) for (int rep = 0; rep < 50; rep++) {
		const int hz = rates[q];
		struct raise r = { 0 };
		t = 100000 + rep;
		raise_display(&r, true, t);
		want("on the table", hz, go(&r, hz, 0, 0, 0, 0, 5000, 0.02f), 0);
		want("picked up from the table", hz, go(&r, hz, 0, 45, 0, 5, 600, 0.03f) + go(&r, hz, 45, 45, 5, 5, 800, 0.03f), 1);
		want("held on", hz, go(&r, hz, 45, 50, 5, 5, 4000, 0.03f), 0);
		raise_display(&r, false, t);
		want("used, display on", hz, go(&r, hz, 45, 10, 0, 0, 500, 0.03f) + go(&r, hz, 10, 50, 0, 0, 500, 0.03f), 0);
		raise_display(&r, true, t);
		want("locked in the hand", hz, go(&r, hz, 50, 40, 0, 5, 3000, 0.04f), 0);
		want("put down", hz, go(&r, hz, 40, 0, 5, 0, 700, 0.03f) + go(&r, hz, 0, 0, 0, 0, 2000, 0.01f), 0);
		want("table bumped", hz, go(&r, hz, 0, 0, 0, 0, 1000, 0.25f), 0);
		want("from the side of the leg", hz, go(&r, hz, -80, -80, 0, 0, 2000, 0.05f) + go(&r, hz, -80, 55, 0, 0, 700, 0.05f) +
		     go(&r, hz, 55, 55, 0, 0, 800, 0.04f), 1);
		raise_display(&r, false, t);
		raise_display(&r, true, t + 1);
		want("lowered", hz, go(&r, hz, 55, -80, 0, 0, 700, 0.05f), 0);
		want("tilted slowly", hz, go(&r, hz, 10, 10, 0, 0, 1500, 0.02f) + go(&r, hz, 10, 45, 0, 0, 9000, 0.02f), 0);
		want("a small raise, soon still", hz, go(&r, hz, 8, 8, 0, 0, 1500, 0.02f) + go(&r, hz, 8, 42, 0, 5, 450, 0.04f) + go(&r, hz, 42, 42, 5, 5, 400, 0.05f) +
		     go(&r, hz, 42, 8, 5, 0, 600, 0.03f), 1);
		want("only a nudge", hz, go(&r, hz, 15, 15, 0, 0, 1500, 0.02f) + go(&r, hz, 15, 36, 0, 0, 500, 0.03f) + go(&r, hz, 36, 36, 0, 0, 1000, 0.03f), 0);
		want("a look past it", hz, go(&r, hz, 0, 0, 0, 0, 1500, 0.02f) + go(&r, hz, 0, 50, 0, 0, 500, 0.03f) + go(&r, hz, 50, -40, 0, 0, 500, 0.03f), 0);
		for (int k = 0; k < 6; k++)
			want("walking, in the hand", hz, go(&r, hz, -60, 35, 0, 10, 550, 0.15f) + go(&r, hz, 35, -60, 10, 0, 550, 0.15f), 0);
		want("onto its side", hz, go(&r, hz, 0, 0, 0, 0, 1500, 0.02f) + go(&r, hz, 0, 20, 0, 70, 600, 0.03f) + go(&r, hz, 20, 20, 70, 70, 800, 0.03f), 0);
		r.covered = true;
		want("in a pocket", hz, go(&r, hz, 0, 0, 0, 0, 1500, 0.02f) + go(&r, hz, 0, 50, 0, 0, 600, 0.1f) + go(&r, hz, 50, 50, 0, 0, 900, 0.1f), 0);
		r.covered = false;
		r.dark = true;
		want("in a dark bag", hz, go(&r, hz, 0, 0, 0, 0, 1500, 0.02f) + go(&r, hz, 0, 50, 0, 0, 600, 0.03f) + go(&r, hz, 50, 50, 0, 0, 900, 0.02f), 0);
		want("still dark", hz, go(&r, hz, 50, -60, 0, 0, 600, 0.03f) + go(&r, hz, -60, -60, 0, 0, 900, 0.03f), 0);
		r.dark = false;
		want("taken out of it", hz, go(&r, hz, -60, 50, 0, 0, 700, 0.05f) + go(&r, hz, 50, 50, 0, 0, 900, 0.03f), 1);
	}
	uint8_t o[RAISE_REPORT];
	uint64_t m = 0x1122334455667788ull, b;
	if (raise_report(o, m) != 26 || o[0] != 6 || o[1] != 1 || (memcpy(&b, o + 10, 8), b != m)) { bad++; printf("FAIL report\n"); }
	printf(bad ? "raise: %d failed\n" : "raise: all passed\n", bad);
	return bad != 0;
}
