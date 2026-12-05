/*
 * hakuX native core — Jay's Magic Patcher's patches (.JMP, magic_patch.c): a text
 * file of patch records for an Xbox executable, as the Xbox Magic Patches
 * collection shares them. A record finds bytes and replaces them (the first
 * place they are), writes bytes at a file offset, or appends bytes to the
 * file; the header names the game (version=<title ID> ...) and may list the
 * CRC-32s of the executables it was made for ({302E6C4F}). From xbased's
 * native/app/mod_jmp.h (https://github.com/crazyriddler/xbased, GPLv3+).
 */
#ifndef NATIVE_CORE_MAGIC_PATCH_H
#define NATIVE_CORE_MAGIC_PATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct JmpInfo {
    uint32_t title_id;          /* version='s, 0 when it names none */
    char notes[256];            /* notes= (its <br>s as spaces, its <b>s out) */
    char author[96];
} JmpInfo;

/* The patch at path for default.xbe (x, len bytes; title_id its
 * certificate's): -1 when it isn't for this executable (why: another game,
 * another build by its CRC-32s, a record whose bytes aren't there, an
 * append record), else how many records it applies, its lines written to
 * out (NULL: only checked) as the run manifest's "patch" (on) or "patchoff"
 * lines of the mod id (mods.h). Every record goes in, in order, or none. */
int nc_jmp_lines(const char *path, const uint8_t *x, uint32_t len, uint32_t title_id, FILE *out, const char *id,
                 bool on, JmpInfo *info, char *why, size_t wn);

/* A file name ending in .jmp (any case). */
bool nc_jmp_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif
