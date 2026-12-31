/*
 * SDATA (encrypted data files) for cellFsSdataOpen: refused, for the same reason as in libs/filesystem/edat.c. The game
 * has none, so this port carries no console keys.
 */
#ifndef SDATA_DECRYPT_H
#define SDATA_DECRYPT_H

#include <stddef.h>
#include <stdint.h>

/* The decrypted contents of the file in data, for the caller to free. NULL: they cannot be had. */
static inline uint8_t* sdata_decrypt(const uint8_t* data, size_t size, size_t* out_size)
{
    (void)data;
    (void)size;
    if (out_size) *out_size = 0;
    return NULL;
}

#endif
