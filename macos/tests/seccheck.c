/* seccheck: the call securityd makes for every client, SecCodeCheckValidityWithErrors without an error pointer; says whether it comes back with its stack right.
 *   xcrun -sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -framework Security -framework CoreFoundation -o seccheck seccheck.c */
#include <Security/Security.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
	SecCodeRef me = NULL; SecStaticCodeRef st = NULL; unsigned long a, b; long r;
	setvbuf(stdout, NULL, _IONBF, 0); alarm(20);
	SecCodeCopySelf(0, &me); SecCodeCopyStaticCode(me, 0, &st);
	__asm__ volatile("mov %0, sp" : "=r"(a)); r = SecCodeCheckValidityWithErrors(me, 0, NULL, NULL); __asm__ volatile("mov %0, sp" : "=r"(b));
	printf("SecCodeCheckValidityWithErrors: %ld, stack off by %ld\n", r, (long)(b - a));
	__asm__ volatile("mov %0, sp" : "=r"(a)); r = SecStaticCodeCheckValidityWithErrors(st, 0, NULL, NULL); __asm__ volatile("mov %0, sp" : "=r"(b));
	printf("SecStaticCodeCheckValidityWithErrors: %ld, stack off by %ld\n", r, (long)(b - a));
	return 0;
}
