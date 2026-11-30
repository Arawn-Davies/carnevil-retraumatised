/* dither_filter.h: a display-only filter that smooths away the Voodoo 1's ordered dither
 * (dither_filter.c). No SDL, no game state: it maps one 0x00RRGGBB frame to another. */
#ifndef CARNEVIL_DITHER_FILTER_H
#define CARNEVIL_DITHER_FILTER_H

#include <stdint.h>

/* Filter `src` (width x height, 0x00RRGGBB, rows packed) into `dst` (same size, not `src`). */
void dither_filter(const uint32_t *src, uint32_t *dst, int width, int height);

#endif
