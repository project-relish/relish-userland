/*
 * audio-stop-fix.c (relish122, macOS only; part of HakiosAudio.driver)
 * macOS 27.2 runs a speaker's driver in a process of its own and hands it the sound over an event link. When a sound ends, that process's
 * -[Core_Audio_Driver stop_synchronous_messenger:client_id:reply:] stops the receiver of the other way, semaphores, which was never made: a null
 * pointer, and the process dies; the speaker goes from the list and comes back. Apple's own drivers do not run in this process. The driver is loaded
 * into it, so it puts the missing step in front of that method: the event link's receiver is stopped as the semaphores' one would be (caulk has the
 * same call for both), and the empty place gets a receiver that was never started, for which caulk's stop returns at once.
 * What it reads is checked first; anything that does not look as in 27.2 is left to macOS as it was.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint64_t obj, count, unused; } shared;		/* a C++ shared_ptr as a method returns it: over x8, hence the third word */
typedef void (*stop_method)(id, SEL, uint32_t, uint32_t, void *);
typedef void (*caulk_stop)(void *, double);

#define R_EVENTLINK 16		/* IO_Receiver: shared_ptr<eventlink_receiver>, shared_ptr<semaphore_receiver> */
#define R_SEMAPHORE 32

static stop_method apples;
static caulk_stop eventlink_stop;
static uint64_t never_started[64];

static bool peek(uint64_t at, void *to, size_t n)
{
	vm_size_t got = 0;
	return at && vm_read_overwrite(mach_task_self(), (vm_address_t)at, n, (vm_address_t)to, &got) == KERN_SUCCESS && got == n;
}

static shared get(id self, const char *what)
{
	SEL s = sel_registerName(what);
	shared r = { 0, 0, 0 };
	if (class_respondsToSelector(object_getClass(self), s))
		r = ((shared (*)(id, SEL))objc_msgSend)(self, s);		/* its count stays one up: both live as long as the driver */
	return r;
}

static void stop_first(id self, SEL cmd, uint32_t device, uint32_t client, void *reply)
{
	const shared lock = get(self, "io_receiver_lock"), map = get(self, "io_receivers");
	const char *how = "no receiver found";
	uint32_t word;
	if (peek(lock.obj, &word, sizeof(word))) {
		os_unfair_lock_lock((os_unfair_lock_t)lock.obj);
		uint64_t node = 0;
		(void)peek(map.obj + 16, &node, sizeof(node));			/* unordered_map: the first of its entries */
		for (int i = 0; node && i < 256; i++) {
			struct { uint64_t next, hash; uint32_t device, client; uint64_t receiver; } e;
			if (!peek(node, &e, sizeof(e)))
				break;
			node = e.next;
			if (e.device != device || e.client != client)
				continue;
			uint64_t p[4];						/* event link, its count, semaphores, their count */
			if (!peek(e.receiver + R_EVENTLINK, p, sizeof(p)))
				how = "not as expected";
			else if (p[2])
				how = "semaphores: macOS's own way";
			else {
				uint64_t first;
				if (p[0] && peek(p[0], &first, sizeof(first)))
					eventlink_stop((void *)p[0], 5.0);
				*(uint64_t *)(e.receiver + R_SEMAPHORE) = (uint64_t)never_started;
				how = "event link stopped";
			}
			break;
		}
		os_unfair_lock_unlock((os_unfair_lock_t)lock.obj);
	}
	static bool said;
	if (!said) {
		said = true;
		os_log(OS_LOG_DEFAULT, "hakios: audio: end of a sound: %{public}s", how);
	}
	apples(self, cmd, device, client, reply);
}

/* CoreAudio has a class of the same name, and that is the one objc_getClass gives (12-30: the fix sat there and was never called). The process's own: */
static Class drivers_own(void)
{
	__block Class found = Nil;
	if (_dyld_get_image_header(0)->filetype == MH_EXECUTE)
		objc_enumerateClasses(_dyld_get_image_header(0), "Core_Audio_Driver", NULL, Nil, ^(Class c, BOOL *stop) {	/* the names that begin so */
			if (strcmp(class_getName(c), "Core_Audio_Driver") == 0)
				found = c, *stop = YES;
		});
	return found;
}

__attribute__((constructor)) static void stop_fix(void)
{
	Method m = NULL;
	Class c = drivers_own();
	eventlink_stop = (caulk_stop)dlsym(RTLD_DEFAULT, "_ZN5caulk3ipc21synchronous_messenger18eventlink_receiver4stopEd");
	if (c)
		m = class_getInstanceMethod(c, sel_registerName("stop_synchronous_messenger:client_id:reply:"));
	if (m && eventlink_stop) {
		apples = (stop_method)method_getImplementation(m);
		method_setImplementation(m, (IMP)stop_first);
	}
	os_log(OS_LOG_DEFAULT, "hakios: audio: the end of a sound: %{public}s", m && eventlink_stop ? "ours first" :
	    !c ? "not in the driver process" : !m ? "no such method" : "no caulk stop");
}
