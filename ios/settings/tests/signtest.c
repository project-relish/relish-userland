/* signtest IN OUT IDENT [ENTS.plist]: machosign from the command line, for machosign-test.py. MIT. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../machosign.h"
static uint8_t *rd(const char *p, size_t *n) { FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(1); } fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); rewind(f);
	uint8_t *b = malloc(*n + 1); if (fread(b, 1, *n, f) != *n) exit(1); fclose(f); return b; }
int main(int c, char **v)
{
	size_t n, xn = 0; if (c < 4) return 2;
	uint8_t *d = rd(v[1], &n), *x = c > 4 ? rd(v[4], &xn) : NULL, *o; uint64_t on;
	struct macho_info i; const int k = macho_look(d, n, n, &i, NULL);
	printf("look %d type %u platform %u minos %x encrypted %d offset %llu size %llu\n", k, i.filetype, i.platform, i.minos, i.encrypted,
	    (unsigned long long)i.offset, (unsigned long long)i.size);
	if (k != 1) return 1;
	const char *e = macho_sign(d + i.offset, i.size, v[3], (char *)x, xn, NULL, 0, NULL, 0, &o, &on);
	if (e) { printf("not signed: %s\n", e); return 1; }
	size_t en; const uint8_t *ep = macho_entitlements(o, on, &en);
	if (x && (!ep || en != xn || memcmp(ep, x, xn))) { printf("entitlements do not come back\n"); return 1; }
	FILE *f = fopen(v[2], "wb"); fwrite(o, 1, on, f); fclose(f); printf("signed, %llu bytes\n", (unsigned long long)on);
	free(o); free(d); free(x); return 0;
}
