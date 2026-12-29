/* logcap.h: a daemon that writes from two threads while its log is cut. cc -fsanitize=thread logcap-test.c && ./a.out LOG >> LOG 2>&1 */
#define LOG_CAP_EVERY 1
#include <string.h>
#include "../../wland/logcap.h"
static void after(void) { printf("again\n"); }
static void *w(void *a) { for (int i = 0; i < 160000; i++) { printf("%c %06d a line as our daemons write them, of some length, so that eight megabytes come together\n", *(char *)a, i); if (i % 200 == 0) usleep(4000); } return NULL; }
int main(void) { setvbuf(stdout, NULL, _IOLBF, 0); log_cap_after = after; log_cap(); pthread_t t[2]; pthread_create(&t[0], 0, w, "a"); pthread_create(&t[1], 0, w, "b"); pthread_join(t[0], 0); pthread_join(t[1], 0); sleep(2); printf("end\n"); return 0; }
