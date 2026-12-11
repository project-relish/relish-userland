/*
 * aonsense-stub (2026-12-07): stands in for aonsensed (always-on sensing), which this phone has no hardware for.
 *   aonsense-stub MACHSERVICE...   run by launchd as com.apple.aonsensed's job (tools/trim-daemons.sh rewrites it)
 *
 * Why: the real aonsensed exits at once here, and with its job removed its service does not exist at all. locationd's
 * AONSense client (AONSense.dylib ALXPCClient) answers every invalidation of its connection by making a new one and
 * sending again (invalidationHandler -> ALFResultsRequesterData.sendRequest -> _connection -> bootstrap look-up), a
 * loop that kept a locationd thread at ~40-95 % of a core while it held the queue every other locationd thread waits
 * for (dispatch_sync), so locationd answered nobody and Maps hung in its first dispatch_once (outputs/maps-freeze.txt,
 * outputs/locationd-hang.txt). This listens on the job's Mach services, accepts every connection and never answers
 * or closes it: the connection stays valid, so the client's invalidation loop never starts. Logs one line per
 * connection to stderr (launchd: /var/local/aonsense-stub.log). MIT, as userland/.
 */
#include <dispatch/dispatch.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection;
xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t q, uint64_t flags);
void xpc_connection_set_event_handler(xpc_connection_t c, void (^handler)(xpc_object_t));
void xpc_connection_resume(xpc_connection_t c);
xpc_type_t xpc_get_type(xpc_object_t o);
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ull << 0)

static unsigned long peers;

int
main(int argc, char **argv)
{
	setvbuf(stderr, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		const char *name = argv[i];
		xpc_connection_t listener = xpc_connection_create_mach_service(name, dispatch_get_main_queue(),
		    XPC_CONNECTION_MACH_SERVICE_LISTENER);
		if (listener == NULL) {
			fprintf(stderr, "aonsense-stub: %s: no listener\n", name);
			continue;
		}
		xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
			if (xpc_get_type(peer) != &_xpc_type_connection) {
				return;
			}
			if (++peers <= 20) {
				fprintf(stderr, "aonsense-stub: %s: connection %lu accepted (kept open, never answered)\n",
				    name, peers);
			}
			xpc_connection_set_event_handler(peer, ^(xpc_object_t message) { (void)message; });
			xpc_connection_resume(peer);
		});
		xpc_connection_resume(listener);
		fprintf(stderr, "aonsense-stub: listening on %s\n", name);
	}
	dispatch_main();
}
