/*
 * The microphone's PCM ring between adspd (writes what the ADSP captures) and SweetCodec (the audio plug-in in audiomxd:
 * reads it as the device "Codec"). A file mapped MAP_SHARED by both, as sweetpcm.h's for the speaker: adspd creates it
 * (mode 0666). 16-bit mono at 48 kHz. wpos counts frames, only adspd moves it. want is the plug-in's: the time of its last
 * read (CLOCK_UPTIME_RAW, ns), 0 when it stops; adspd runs the microphone only while it is recent.
 * MIT, as userland/.
 */
#ifndef SWEETMIC_H
#define SWEETMIC_H

#include <stdint.h>

#define SWEETMIC_PATH	"/var/local/mic.ring"
#define SWEETMIC_MAGIC	0x43494d53u	/* "SMIC" */
#define SWEETMIC_RATE	48000u
#define SWEETMIC_FRAMES	16384u		/* 341 ms */

struct sweetmic {
	uint32_t magic, rate, frames, channels;
	volatile uint64_t wpos;		/* adspd */
	volatile uint64_t want;		/* SweetCodec */
	uint32_t reserved[8];
	int16_t data[SWEETMIC_FRAMES];
};

#define SWEETMIC_SIZE	sizeof(struct sweetmic)

#endif
