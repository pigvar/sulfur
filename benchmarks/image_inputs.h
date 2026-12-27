#ifndef SULFUR_BENCHMARKS_IMAGE_INPUTS_H
#define SULFUR_BENCHMARKS_IMAGE_INPUTS_H

#include <stddef.h>
#include <stdint.h>

typedef struct image_input {
    const char *name, *extension;
    uint8_t *(*encode)(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size);
} image_input;

extern const image_input image_inputs[];
extern const size_t image_input_count;

uint8_t *image_input_art(uint32_t width, uint32_t height);

#endif
