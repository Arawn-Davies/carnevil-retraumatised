/* dither_filter.h: a display-only filter that smooths away the Voodoo 1's ordered dither
 * (dither_filter.c). No SDL, no game state: it maps one 0x00RRGGBB frame to another. */
#ifndef CARNEVIL_DITHER_FILTER_H
#define CARNEVIL_DITHER_FILTER_H

#include <stdint.h>

/* The rule's constants, shared with the GPU backend's smooth backdrop (gpu/shaders.c): a 3 x 3
 * weighted mean, 1 2 1 / 2 4 2 / 1 2 1, of the neighbours within DITHER_FILTER_THRESH levels of
 * the centre, per channel, in the 8-bit values one dither step (8 levels) apart. */
#define DITHER_FILTER_THRESH 12

/* Filter `src` (width x height, 0x00RRGGBB, rows packed) into `dst` (same size, not `src`). */
void dither_filter(const uint32_t *src, uint32_t *dst, int width, int height);

#endif
