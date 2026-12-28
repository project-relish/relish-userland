// Asks relish-signd (main.go has the protocol) over its socket. Project Relish, MIT.
#pragma once
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef SIGND_SOCKET
#define SIGND_SOCKET "/var/run/relish-signd.sock"
#endif

static int signd_all(int fd, void *buf, size_t n, int out)
{
	for (size_t done = 0; done < n;) {
		ssize_t r = out ? write(fd, (char *)buf + done, n - done) : read(fd, (char *)buf + done, n - done);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		done += (size_t)r;
	}
	return 0;
}

// what: 'S' or 'H'. Returns the signature (malloc'd, *out_len bytes), or NULL with the reason in err.
static uint8_t *signd_ask(char what, const char *name, const void *data, uint32_t len, uint32_t *out_len, char *err, size_t errsize)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	struct timeval tv = { .tv_sec = 45 };	// the first one may wait for the setup with Apple
	uint8_t head[6] = { (uint8_t)what, (uint8_t)strnlen(name, 255) }, reply[5], *body = NULL;
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);

	*out_len = 0;
	if (fd < 0) {
		snprintf(err, errsize, "socket: errno %d", errno);
		return NULL;
	}
	strcpy(a.sun_path, SIGND_SOCKET);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){1}, sizeof(int));
#endif
	for (int i = 0; i < 4; i++)
		head[2 + i] = (uint8_t)(len >> (8 * i));
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) || signd_all(fd, head, 6, 1) || signd_all(fd, (void *)name, head[1], 1) ||
	    signd_all(fd, (void *)data, len, 1) || signd_all(fd, reply, 5, 0)) {
		snprintf(err, errsize, "relish-signd does not answer: errno %d", errno);
		close(fd);
		return NULL;
	}
	uint32_t n = reply[1] | reply[2] << 8 | reply[3] << 16 | (uint32_t)reply[4] << 24;
	if (n > 1 << 20 || !(body = malloc(n + 1)) || signd_all(fd, body, n, 0)) {
		snprintf(err, errsize, "relish-signd's answer was cut off");
		free(body);
		close(fd);
		return NULL;
	}
	close(fd);
	body[n] = 0;
	if (reply[0]) {
		snprintf(err, errsize, "%s", (char *)body);
		free(body);
		return NULL;
	}
	*out_len = n;
	return body;
}
