/* machosign: ad hoc code signatures for iOS programs, made on the phone. See machosign.c. MIT. */
#ifndef MACHOSIGN_H
#define MACHOSIGN_H
#include <stddef.h>
#include <stdint.h>

struct macho_info {
	uint32_t filetype;		/* MH_EXECUTE 2, MH_DYLIB 6, MH_BUNDLE 8 */
	uint32_t platform;		/* 2 iOS, 7 its simulator, 6 Mac Catalyst; 0 not said */
	uint32_t minos;			/* 0x001b0200 for 27.2 */
	int encrypted;			/* FairPlay: only Apple's own system opens it */
	uint64_t offset, size;		/* the arm64 part of the file */
};

/* 0 no Mach-O; 1 one with arm64 code, *i filled; -1 one that has none (arm64e alone, 32 bit); -2 damaged. LEN may be less than the file: the headers
 * are enough; *need then says up to where the file is wanted when LEN does not reach them (-3) */
int macho_look(const uint8_t *d, uint64_t len, uint64_t file, struct macho_info *i, uint64_t *need);

/* the XML entitlements of the signature it has (into the file's own bytes), or NULL */
const uint8_t *macho_entitlements(const uint8_t *d, uint64_t len, size_t *n);

/* D: a thin arm64 Mach-O. A new, signed copy in *out (free it). XML may be NULL (libraries). INFO and RES: Info.plist and CodeResources, or NULL.
 * NULL, or why not */
const char *macho_sign(const uint8_t *d, uint64_t len, const char *ident, const char *xml, size_t xmln, const uint8_t *info, size_t infon,
    const uint8_t *res, size_t resn, uint8_t **out, uint64_t *outn);

/* entitlements as DER, from the XML; NULL when it cannot be read */
uint8_t *entitlements_der(const char *xml, size_t n, size_t *dern);
#endif
