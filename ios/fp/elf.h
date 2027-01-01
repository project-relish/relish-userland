/*
 * Android's arm64 libraries in a process of ours: map one, join it to our functions, run it. For vendor drivers that the phone's owner has on his own
 * phone; none comes with Project Relish. Project Relish, MIT.
 */
#ifndef RELISH_ELF_H
#define RELISH_ELF_H
#include <stddef.h>
#include <stdint.h>
struct elf;
typedef void *(*elf_lookup)(const char *name);			/* a function or variable the library wants, NULL: we have none */
struct elf *elf_open(const char *path, elf_lookup look);	/* NULL: elf_error() */
void *elf_sym(struct elf *e, const char *name);
void *elf_find(const char *name);				/* in any library that is loaded */
const char *elf_where(const void *pc, char *buf, size_t n);	/* library+offset, for a crash's addresses */
const char *elf_error(void);
extern int elf_partly;		/* 1: what nobody has is no error until it is called (a library of which only a part is used) */
#endif
