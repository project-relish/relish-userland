package main

/*
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <unistd.h>

// launchd gives an unlisted daemon a small memory limit; the engine needs about 150 MB.
// 6 = MEMORYSTATUS_CMD_SET_JETSAM_TASK_LIMIT, in MB.
static int raise_limit(uint32_t mb) {
	int (*control)(uint32_t, int32_t, uint32_t, void *, size_t) =
	    (int (*)(uint32_t, int32_t, uint32_t, void *, size_t))dlsym(RTLD_DEFAULT, "memorystatus_control");
	if (!control)
		return ENOSYS;
	return control(6, getpid(), mb, NULL, 0) == 0 ? 0 : errno;
}
*/
import "C"

import "fmt"

func raiseMemoryLimit(mb int) string {
	if e := C.raise_limit(C.uint32_t(mb)); e != 0 {
		return fmt.Sprintf("memory limit NOT raised (errno %d)", int(e))
	}
	return fmt.Sprintf("memory limit %d MB", mb)
}
