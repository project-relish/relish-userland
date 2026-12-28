/* gl2air FILE.glir...: each captured OpenGL ES shader (gltest -r) as AIR, FILE.bc and FILE.ll beside it. Project Relish, MIT. */
#include "gl_air.h"
int main(int argc, char **argv)
{
	int bad = 0;
	for (int i = 1; i < argc; i++) {
		FILE *f = fopen(argv[i], "rb"); if (!f) { perror(argv[i]); bad++; continue; }
		static char in[1 << 20]; size_t n = fread(in, 1, sizeof(in), f), size = 0; fclose(f);
		char why[200] = "", name[1024], *text = NULL; int stem = (int)strlen(argv[i]) - 5;
		void *out = gl_air(in, n, &size, &text, why, sizeof(why));
		if (!out) printf("%s: %s%s\n", argv[i], why, text ? ", saved as text" : "");
		if (!out && !text) { bad++; continue; }
		snprintf(name, sizeof(name), "%.*s.bc", stem, argv[i]); if (out && (f = fopen(name, "wb"))) { fwrite(out, 1, size, f); fclose(f); }
		snprintf(name, sizeof(name), "%.*s.ll", stem, argv[i]); if (text && (f = fopen(name, "w"))) { fputs(text, f); fclose(f); }
		free(out); free(text);
	}
	printf("%d of %d converted\n", argc - 1 - bad, argc - 1);
	return bad != 0;
}
