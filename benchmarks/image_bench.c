#define _POSIX_C_SOURCE 200809L

#include "benchmarks/image_inputs.h"
#include "platform/platform_internal.h"
#include <sulfur/format/image.h>

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { MAXIMUM_REPEATS = 101 };

static uint64_t now(void)
{
    struct timespec t;
    if (sulfur_monotonic_time(&t) != 0) return 0U;
    return UINT64_C(1000000000) * (uint64_t)t.tv_sec + (uint64_t)t.tv_nsec;
}

static int compare(const void *a, const void *b)
{
    const uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
    return (left > right) - (left < right);
}

static uint64_t hash_bytes(uint64_t hash, const void *bytes, size_t size)
{
    const uint8_t *data = bytes;
    for (size_t i = 0U; i < size; ++i) {
        hash = (hash ^ data[i]) * UINT64_C(0x100000001b3);
    }
    return hash;
}

static uint64_t hash_image(const sulfur_image *image)
{
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (uint32_t level = 0U; level < sulfur_image_mip_level_count(image); ++level) {
        sulfur_image_information info;
        const void *bytes;
        if (sulfur_image_get_mip_level(image, level, &info, &bytes) != SULFUR_STATUS_SUCCESS) return 0U;
        hash = hash_bytes(hash, bytes, info.byte_count);
    }
    return hash;
}

static bool measure(const char *name, const uint8_t *bytes, size_t size, unsigned repeats)
{
    uint64_t durations[MAXIMUM_REPEATS], hash = 0U;
    sulfur_image_information info = {0};
    for (unsigned i = 0U; i <= repeats; ++i) {
        sulfur_image *image;
        const uint64_t start = now();
        const sulfur_status status = sulfur_image_decode_memory_with_limits(bytes, size, NULL, &image);
        const uint64_t elapsed = now() - start;
        if (status != SULFUR_STATUS_SUCCESS) {
            fprintf(stderr, "%s: decoding failed: %d\n", name, status);
            return false;
        }
        if (i == 0U) {
            hash = hash_image(image);
            (void)sulfur_image_get_information(image, &info);
        } else {
            durations[i - 1U] = elapsed;
        }
        sulfur_image_destroy(image);
    }
    qsort(durations, repeats, sizeof(*durations), compare);
    const double median = (double)durations[repeats / 2U];
    printf("%-22s %5" PRIu32 " x %-5" PRIu32 " %9.1f KiB %9.3f ms %8.1f MP/s  %016" PRIx64 "\n", name, info.width, info.height,
        (double)size / 1024.0, median * 1e-6, (double)info.width * info.height * 1e3 / median, hash);
    fflush(stdout);
    return true;
}

static bool measure_file(const char *path, unsigned repeats)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        fprintf(stderr, "%s: cannot open\n", path);
        return false;
    }
    uint8_t *bytes = NULL;
    size_t size = 0U, capacity = 0U, count = 0U;
    do {
        size += count;
        if (size == capacity) {
            capacity = capacity == 0U ? 65536U : capacity * 2U;
            uint8_t *grown = realloc(bytes, capacity);
            if (grown == NULL) {
                fclose(file);
                free(bytes);
                return false;
            }
            bytes = grown;
        }
        count = fread(bytes + size, 1U, capacity - size, file);
    } while (count != 0U);
    const bool read = ferror(file) == 0;
    fclose(file);
    const char *name = path;
    for (const char *c = path; *c != '\0'; ++c) {
        if (*c == '/' || *c == '\\') name = c + 1;
    }
    const bool measured = read && measure(name, bytes, size, repeats);
    free(bytes);
    return measured;
}

int main(int argc, char **argv)
{
    unsigned repeats = 9U;
    const char *only = NULL, *directory = NULL;
    int argument = 1;
    for (; argument + 1 < argc && strncmp(argv[argument], "--", 2U) == 0; argument += 2) {
        if (strcmp(argv[argument], "--repeat") == 0) {
            repeats = (unsigned)strtoul(argv[argument + 1], NULL, 10);
        } else if (strcmp(argv[argument], "--only") == 0) {
            only = argv[argument + 1];
        } else if (strcmp(argv[argument], "--save") == 0) {
            directory = argv[argument + 1];
        } else {
            break;
        }
    }
    if (repeats == 0U || repeats > MAXIMUM_REPEATS || (argument < argc && strncmp(argv[argument], "--", 2U) == 0)) {
        fprintf(stderr, "Usage: %s [--repeat 1-%d] [--only NAME] [--save DIRECTORY] [FILE...]\n", argv[0], MAXIMUM_REPEATS);
        return 1;
    }
    printf("%-22s %-13s %13s %12s %13s  %s\n", "image", "size", "encoded", "median", "speed", "pixel hash");
    bool succeeded = true;
    if (argument < argc) {
        for (; argument < argc; ++argument) {
            succeeded = measure_file(argv[argument], repeats) && succeeded;
        }
        return succeeded ? 0 : 1;
    }
    const uint32_t sizes[][2] = {{1024U, 1024U}, {1920U, 1080U}};
    for (size_t i = 0U; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        const uint32_t width = sizes[i][0], height = sizes[i][1];
        uint8_t *art = image_input_art(width, height);
        for (size_t j = 0U; j < image_input_count; ++j) {
            const image_input *input = &image_inputs[j];
            if (only != NULL && strstr(input->name, only) == NULL) continue;
            size_t size;
            uint8_t *bytes = input->encode(art, width, height, &size);
            if (directory != NULL) {
                char path[1024];
                snprintf(path, sizeof(path), "%s/%s-%" PRIu32 "x%" PRIu32 ".%s", directory, input->name, width, height, input->extension);
                FILE *file = fopen(path, "wb");
                const bool written = file != NULL && fwrite(bytes, 1U, size, file) == size;
                if (file == NULL || fclose(file) != 0 || !written) {
                    fprintf(stderr, "%s: cannot write\n", path);
                    succeeded = false;
                }
            }
            succeeded = measure(input->name, bytes, size, repeats) && succeeded;
            free(bytes);
        }
        free(art);
    }
    return succeeded ? 0 : 1;
}
