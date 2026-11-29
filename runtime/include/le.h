/* le.h: little-endian loads and stores on byte buffers, and bytes as hexadecimal text, for
 * the files that read and write the disk image, its overlay and the EXE (M2 review M5: one
 * copy instead of four). Standalone: the C library only, no other runtime header. */
#ifndef CARNEVIL_LE_H
#define CARNEVIL_LE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

static inline uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | (uint32_t)p[1] << 8);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* hex_of: the n bytes at d as 2n lowercase hexadecimal digits and a NUL, into out (2n + 1
 * bytes). */
static inline void hex_of(const uint8_t *d, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++)
        snprintf(out + 2 * i, 3, "%02x", d[i]);
    if (!n)
        out[0] = '\0';
}

#endif
