#include "benchmarks/image_inputs.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <webp/encode.h>

typedef struct buffer {
    uint8_t *bytes;
    size_t size, capacity;
} buffer;

typedef struct token {
    uint16_t symbol;
    uint8_t table, extra_bits;
    uint32_t extra;
} token;

typedef struct token_list {
    token *items;
    size_t count, capacity;
} token_list;

typedef struct code_table {
    uint8_t *lengths;
    uint16_t *codes;
    unsigned count;
} code_table;

typedef struct bit_writer {
    buffer *out;
    uint64_t bits;
    unsigned count;
} bit_writer;

static void *allocate(void *previous, size_t size)
{
    void *memory = realloc(previous, size);
    if (memory == NULL) {
        fputs("image benchmark: out of memory\n", stderr);
        exit(1);
    }
    return memory;
}

static uint8_t *append(buffer *out, const void *bytes, size_t size)
{
    if (size > out->capacity - out->size) {
        out->capacity = (out->capacity + size) * 2U;
        out->bytes = allocate(out->bytes, out->capacity);
    }
    uint8_t *start = out->bytes + out->size;
    if (bytes != NULL) {
        memcpy(start, bytes, size);
    } else {
        memset(start, 0, size);
    }
    out->size += size;
    return start;
}

static void append_byte(buffer *out, unsigned value)
{
    append(out, &(const uint8_t){(uint8_t)value}, 1U);
}

static void append_big(buffer *out, uint32_t value, unsigned bytes)
{
    while (bytes-- > 0U) append_byte(out, value >> (8U * bytes));
}

static void append_little(buffer *out, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0U; i < bytes; ++i) append_byte(out, (unsigned)(value >> (8U * i)));
}

static void add_token(token_list *list, unsigned table, unsigned symbol, uint32_t extra, unsigned extra_bits)
{
    if (list->count == list->capacity) {
        list->capacity = list->capacity * 2U + 4096U;
        list->items = allocate(list->items, list->capacity * sizeof(*list->items));
    }
    list->items[list->count++] = (token){(uint16_t)symbol, (uint8_t)table, (uint8_t)extra_bits, extra};
}

static void put_bits(bit_writer *writer, uint32_t value, unsigned count)
{
    writer->bits |= (uint64_t)value << writer->count;
    writer->count += count;
    while (writer->count >= 8U) {
        append_byte(writer->out, writer->bits & 255U);
        writer->bits >>= 8U;
        writer->count -= 8U;
    }
}

static void finish_bits(bit_writer *writer)
{
    if (writer->count != 0U) put_bits(writer, 0U, 8U - writer->count);
}

static unsigned reverse_bits(unsigned value, unsigned count)
{
    unsigned reversed = 0U;
    for (unsigned i = 0U; i < count; ++i) reversed |= ((value >> i) & 1U) << (count - 1U - i);
    return reversed;
}

/* JPEG codes are not reversed, and their last symbol must take the longest, all-ones code. */
static code_table build_codes(const uint32_t *histogram, unsigned count, unsigned maximum_bits, bool reversed)
{
    code_table table = {.lengths = allocate(NULL, count), .codes = allocate(NULL, count * sizeof(uint16_t)), .count = count};
    uint64_t *weights = allocate(NULL, 2U * count * sizeof(*weights));
    unsigned *parents = allocate(NULL, 2U * count * sizeof(*parents));
    unsigned *active = allocate(NULL, count * sizeof(*active));
    for (unsigned shift = 0U;; ++shift) {
        unsigned live = 0U, nodes = count, longest = 0U;
        for (unsigned i = 0U; i < count; ++i) {
            weights[i] = histogram[i] == 0U ? 0U : (histogram[i] >> shift) + 1U;
            if (weights[i] != 0U) active[live++] = i;
        }
        const unsigned symbols = live;
        while (live > 1U) {
            unsigned first = 0U, second = 1U;
            if (weights[active[1]] <= weights[active[0]]) {
                first = 1U;
                second = 0U;
            }
            for (unsigned i = 2U; i < live; ++i) {
                if (weights[active[i]] <= weights[active[first]]) {
                    second = first;
                    first = i;
                } else if (weights[active[i]] <= weights[active[second]]) {
                    second = i;
                }
            }
            weights[nodes] = weights[active[first]] + weights[active[second]];
            parents[active[first]] = parents[active[second]] = nodes;
            active[first] = nodes++;
            active[second] = active[--live];
        }
        for (unsigned i = 0U; i < count; ++i) {
            unsigned length = symbols == 1U && weights[i] != 0U;
            for (unsigned node = i; weights[i] != 0U && symbols > 1U && node != nodes - 1U; node = parents[node]) ++length;
            table.lengths[i] = (uint8_t)length;
            longest = length > longest ? length : longest;
        }
        if (longest <= maximum_bits) {
            for (unsigned i = 0U; i < count && !reversed; ++i) {
                if (table.lengths[i] == longest) {
                    table.lengths[i] = table.lengths[count - 1U];
                    table.lengths[count - 1U] = (uint8_t)longest;
                    break;
                }
            }
            break;
        }
    }
    unsigned code = 0U;
    for (unsigned length = 1U; length <= maximum_bits; ++length, code <<= 1U) {
        for (unsigned i = 0U; i < count; ++i) {
            if (table.lengths[i] == length) {
                table.codes[i] = (uint16_t)(reversed ? reverse_bits(code, length) : code);
                ++code;
            }
        }
    }
    free(weights);
    free(parents);
    free(active);
    return table;
}

static void free_codes(code_table *table)
{
    free(table->lengths);
    free(table->codes);
}

static void put_symbol(bit_writer *writer, const code_table *table, unsigned symbol)
{
    put_bits(writer, table->codes[symbol], table->lengths[symbol]);
}

static uint32_t mix(uint32_t value)
{
    value = (value ^ (value >> 15U)) * 0x2c1b3c6dU;
    value = (value ^ (value >> 12U)) * 0x297a2d39U;
    return value ^ (value >> 15U);
}

static double noise(double x, double y, uint32_t seed)
{
    const uint32_t column = (uint32_t)x, row = (uint32_t)y;
    double u = x - column, v = y - row, corners[4];
    for (uint32_t i = 0U; i < 4U; ++i) {
        corners[i] = mix(mix(column + (i & 1U) + seed) + row + (i >> 1U)) / 4294967295.0;
    }
    u = u * u * (3.0 - 2.0 * u);
    v = v * v * (3.0 - 2.0 * v);
    const double top = corners[0] + (corners[1] - corners[0]) * u, bottom = corners[2] + (corners[3] - corners[2]) * u;
    return top + (bottom - top) * v;
}

/* A painted landscape: smooth sky, textured hills and flat, hard-edged shapes. */
uint8_t *image_input_art(uint32_t width, uint32_t height)
{
    static const uint8_t palette[6][3] = {{214, 73, 62}, {244, 196, 72}, {68, 142, 196}, {238, 236, 224}, {92, 60, 128}, {52, 156, 104}};
    uint8_t *rgba = allocate(NULL, (size_t)width * height * 4U);
    for (uint32_t y = 0U; y < height; ++y) {
        for (uint32_t x = 0U; x < width; ++x) {
            const double v = (double)y / height;
            const double clouds = noise(x / 160.0, y / 60.0, 1U) * .7 + noise(x / 40.0, y / 20.0, 2U) * .3;
            double color[3] = {90.0 + 100.0 * v + 40.0 * clouds, 140.0 + 70.0 * v + 30.0 * clouds, 215.0 + 20.0 * v};
            const double ridge = .45 + .25 * noise(x / 220.0, 0.0, 3U);
            if (v > ridge) {
                const double grain = noise(x / 14.0, y / 9.0, 4U) * .6 + noise(x / 3.0, y / 3.0, 5U) * .4;
                const double shade = .55 + .6 * grain - .35 * (v - ridge);
                color[0] = 80.0 * shade;
                color[1] = 135.0 * shade;
                color[2] = 62.0 * shade;
                for (unsigned c = 0U; c < 3U; ++c) color[c] += mix(y * width + x + c * 0x10000000U) % 7U;
            }
            const uint32_t cell = mix((x / 128U) * 7919U + y / 128U + 11U);
            const double dx = (double)(x % 128U) - 64.0, dy = (double)(y % 128U) - 64.0;
            const double radius = 18.0 + (cell >> 8U) % 34U;
            uint32_t alpha = 255U;
            if (cell % 3U == 0U && ((cell & 64U) != 0U ? dx * dx + dy * dy < radius * radius : fabs(dx) < radius && fabs(dy) < radius)) {
                for (unsigned c = 0U; c < 3U; ++c) color[c] = palette[(cell >> 4U) % 6U][c];
                alpha = (cell & 128U) != 0U ? 176U : 255U;
            }
            uint8_t *pixel = rgba + 4U * ((size_t)y * width + x);
            for (unsigned c = 0U; c < 3U; ++c) pixel[c] = (uint8_t)fmin(255.0, fmax(0.0, color[c]));
            pixel[3] = (uint8_t)alpha;
        }
    }
    return rgba;
}

static void write_deflate_block(bit_writer *writer, const token_list *tokens, bool final)
{
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t histograms[2][286] = {{0}}, length_histogram[19] = {0};
    for (size_t i = 0U; i < tokens->count; ++i) ++histograms[tokens->items[i].table][tokens->items[i].symbol];
    ++histograms[0][256];
    ++histograms[1][0];
    ++histograms[1][1];
    code_table codes[2] = {build_codes(histograms[0], 286U, 15U, true), build_codes(histograms[1], 30U, 15U, true)};
    for (unsigned t = 0U; t < 2U; ++t) {
        for (unsigned i = 0U; i < codes[t].count; ++i) ++length_histogram[codes[t].lengths[i]];
    }
    code_table lengths = build_codes(length_histogram, 19U, 7U, true);
    put_bits(writer, final, 1U);
    put_bits(writer, 2U, 2U);
    put_bits(writer, 286U - 257U, 5U);
    put_bits(writer, 30U - 1U, 5U);
    put_bits(writer, 19U - 4U, 4U);
    for (unsigned i = 0U; i < 19U; ++i) put_bits(writer, lengths.lengths[order[i]], 3U);
    for (unsigned t = 0U; t < 2U; ++t) {
        for (unsigned i = 0U; i < codes[t].count; ++i) put_symbol(writer, &lengths, codes[t].lengths[i]);
    }
    for (size_t i = 0U; i < tokens->count; ++i) {
        const token *item = &tokens->items[i];
        put_symbol(writer, &codes[item->table], item->symbol);
        put_bits(writer, item->extra, item->extra_bits);
    }
    put_symbol(writer, &codes[0], 256U);
    free_codes(&codes[0]);
    free_codes(&codes[1]);
    free_codes(&lengths);
}

static void add_match(token_list *tokens, unsigned length, unsigned distance)
{
    if (length == 258U) {
        add_token(tokens, 0U, 285U, 0U, 0U);
    } else {
        unsigned bits = 0U, value = length - 3U;
        while ((value >> bits) >= 8U) ++bits;
        const unsigned symbol = value < 8U ? value : 4U * bits + (value >> bits);
        add_token(tokens, 0U, 257U + symbol, value & ((1U << bits) - 1U), bits);
    }
    unsigned bits = 0U;
    const unsigned value = distance - 1U;
    while ((value >> bits) >= 4U) ++bits;
    add_token(tokens, 1U, value < 4U ? value : 2U * bits + (value >> bits), value & ((1U << bits) - 1U), bits);
}

static void write_zlib(buffer *out, const uint8_t *data, size_t size)
{
    enum { HASH_BITS = 15, WINDOW = 32768, CHAIN = 24, BLOCK = 40000 };
    int64_t *heads = allocate(NULL, sizeof(*heads) << HASH_BITS), *previous = allocate(NULL, WINDOW * sizeof(*previous));
    for (size_t i = 0U; i < (size_t)1U << HASH_BITS; ++i) heads[i] = -1;
    append_byte(out, 0x78U);
    append_byte(out, 0x9cU);
    bit_writer writer = {.out = out};
    token_list tokens = {0};
    for (size_t position = 0U; position < size;) {
        size_t best = 0U, distance = 0U, step = 1U;
        const size_t limit = size - position < 258U ? size - position : 258U;
        if (limit >= 4U) {
            uint32_t key;
            memcpy(&key, data + position, 4U);
            int64_t candidate = heads[(key * 0x9e3779b1U) >> (32U - HASH_BITS)];
            for (unsigned i = 0U; i < CHAIN && candidate >= 0 && position - (size_t)candidate <= WINDOW; ++i) {
                const uint8_t *match = data + candidate;
                size_t length = 0U;
                while (length < limit && match[length] == data[position + length]) ++length;
                if (length > best) {
                    best = length;
                    distance = position - (size_t)candidate;
                }
                const int64_t next = previous[candidate % WINDOW];
                if (next >= candidate) break;
                candidate = next;
            }
        }
        if (best >= 4U) {
            add_match(&tokens, (unsigned)best, (unsigned)distance);
            step = best;
        } else {
            add_token(&tokens, 0U, data[position], 0U, 0U);
        }
        for (; step > 0U; --step, ++position) {
            if (size - position < 4U) continue;
            uint32_t key;
            memcpy(&key, data + position, 4U);
            int64_t *head = &heads[(key * 0x9e3779b1U) >> (32U - HASH_BITS)];
            previous[position % WINDOW] = *head;
            *head = (int64_t)position;
        }
        if (tokens.count >= BLOCK || position == size) {
            write_deflate_block(&writer, &tokens, position == size);
            tokens.count = 0U;
        }
    }
    finish_bits(&writer);
    uint32_t a = 1U, b = 0U;
    for (size_t i = 0U; i < size; ++i) {
        a = (a + data[i]) % 65521U;
        b = (b + a) % 65521U;
    }
    append_big(out, b << 16U | a, 4U);
    free(tokens.items);
    free(heads);
    free(previous);
}

static void png_chunk(buffer *out, const char *type, const void *data, size_t size)
{
    append_big(out, (uint32_t)size, 4U);
    const size_t start = out->size;
    append(out, type, 4U);
    if (size != 0U) append(out, data, size);
    uint32_t crc = UINT32_MAX;
    for (size_t i = start; i < out->size; ++i) {
        crc ^= out->bytes[i];
        for (unsigned bit = 0U; bit < 8U; ++bit) crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xedb88320U : 0U);
    }
    append_big(out, ~crc, 4U);
}

static int predict(unsigned filter, int left, int above, int diagonal)
{
    const int estimate = left + above - diagonal;
    const int a = abs(estimate - left), b = abs(estimate - above), c = abs(estimate - diagonal);
    switch (filter) {
    case 1U: return left;
    case 2U: return above;
    case 3U: return (left + above) / 2;
    case 4U: return a <= b && a <= c ? left : b <= c ? above : diagonal;
    default: return 0;
    }
}

static uint8_t *encode_png(const uint8_t *rgba, uint32_t width, uint32_t height, unsigned channels, bool color, size_t *size)
{
    const size_t row = (size_t)width * channels;
    uint8_t *raw = allocate(NULL, (row + 1U) * height);
    uint8_t *lines[2] = {calloc(row, 1U), allocate(NULL, row)}, *candidate = allocate(NULL, row);
    if (lines[0] == NULL) exit(1);
    for (uint32_t y = 0U; y < height; ++y) {
        uint8_t *current = lines[1];
        for (size_t x = 0U; x < width; ++x) memcpy(current + x * channels, rgba + 4U * ((size_t)y * width + x), channels);
        uint64_t best = UINT64_MAX;
        for (unsigned filter = 0U; filter < 5U; ++filter) {
            uint64_t cost = 0U;
            for (size_t x = 0U; x < row; ++x) {
                const int left = x >= channels ? current[x - channels] : 0, diagonal = x >= channels ? lines[0][x - channels] : 0;
                candidate[x] = (uint8_t)(current[x] - predict(filter, left, lines[0][x], diagonal));
                cost += (uint64_t)abs((int8_t)candidate[x]);
            }
            if (cost < best) {
                best = cost;
                raw[y * (row + 1U)] = (uint8_t)filter;
                memcpy(raw + y * (row + 1U) + 1U, candidate, row);
            }
        }
        lines[1] = lines[0];
        lines[0] = current;
    }
    buffer out = {0}, header = {0}, data = {0};
    append(&out, (const uint8_t[]){137, 80, 78, 71, 13, 10, 26, 10}, 8U);
    append_big(&header, width, 4U);
    append_big(&header, height, 4U);
    append(&header, (const uint8_t[]){8, channels == 4U ? 6 : 2, 0, 0, 0}, 5U);
    png_chunk(&out, "IHDR", header.bytes, header.size);
    if (color) {
        static const uint32_t chromaticities[] = {31270, 32900, 64000, 33000, 21000, 71000, 15000, 6000};
        header.size = 0U;
        append_big(&header, 45455U, 4U);
        png_chunk(&out, "gAMA", header.bytes, header.size);
        header.size = 0U;
        for (unsigned i = 0U; i < 8U; ++i) append_big(&header, chromaticities[i], 4U);
        png_chunk(&out, "cHRM", header.bytes, header.size);
    }
    write_zlib(&data, raw, (row + 1U) * height);
    for (size_t offset = 0U; offset < data.size; offset += 65536U) {
        png_chunk(&out, "IDAT", data.bytes + offset, data.size - offset < 65536U ? data.size - offset : 65536U);
    }
    png_chunk(&out, "IEND", NULL, 0U);
    free(raw);
    free(lines[0]);
    free(lines[1]);
    free(candidate);
    free(header.bytes);
    free(data.bytes);
    *size = out.size;
    return out.bytes;
}

static uint8_t *encode_png_rgb(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_png(rgba, width, height, 3U, false, size);
}

static uint8_t *encode_png_rgba(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_png(rgba, width, height, 4U, false, size);
}

static uint8_t *encode_png_color(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_png(rgba, width, height, 3U, true, size);
}

static const uint8_t jpeg_order[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

typedef struct jpeg_plane {
    size_t blocks_x, blocks_y;
    unsigned factor;
    uint8_t quantization[64];
    int16_t *coefficients;
} jpeg_plane;

static void jpeg_transform(jpeg_plane *plane, const float *samples, size_t stride, size_t rows)
{
    float basis[8][8];
    for (unsigned k = 0U; k < 8U; ++k) {
        for (unsigned x = 0U; x < 8U; ++x) {
            basis[k][x] = (float)((k == 0U ? sqrt(.125) : .5) * cos((2.0 * x + 1.0) * k * 3.14159265358979323846 / 16.0));
        }
    }
    for (size_t block = 0U; block < plane->blocks_x * plane->blocks_y; ++block) {
        const size_t left = block % plane->blocks_x * 8U, top = block / plane->blocks_x * 8U;
        float rows_out[8][8] = {{0}};
        for (size_t y = 0U; y < 8U; ++y) {
            for (size_t x = 0U; x < 8U; ++x) {
                const size_t sx = left + x < stride ? left + x : stride - 1U, sy = top + y < rows ? top + y : rows - 1U;
                for (unsigned k = 0U; k < 8U; ++k) rows_out[y][k] += (samples[sy * stride + sx] - 128.f) * basis[k][x];
            }
        }
        for (unsigned i = 0U; i < 64U; ++i) {
            const unsigned index = jpeg_order[i];
            float value = 0.f;
            for (unsigned y = 0U; y < 8U; ++y) value += rows_out[y][index % 8U] * basis[index / 8U][y];
            const long level = lroundf(value / plane->quantization[i]);
            plane->coefficients[block * 64U + i] = (int16_t)(level > 1000 ? 1000 : level < -1000 ? -1000 : level);
        }
    }
}

static void jpeg_level(token_list *tokens, unsigned table, unsigned run, int value)
{
    unsigned bits = 0U;
    for (unsigned magnitude = (unsigned)abs(value); magnitude != 0U; magnitude >>= 1U) ++bits;
    add_token(tokens, table, run << 4U | bits, (uint32_t)(value < 0 ? value + (1 << bits) - 1 : value), bits);
}

static void jpeg_block(token_list *tokens, const int16_t *block, unsigned start, unsigned end, int *predictor)
{
    if (start == 0U) {
        jpeg_level(tokens, 0U, 0U, block[0] - *predictor);
        *predictor = block[0];
        start = 1U;
    }
    unsigned run = 0U;
    for (unsigned i = start; i <= end; ++i) {
        if (block[i] == 0) {
            ++run;
            continue;
        }
        for (; run > 15U; run -= 16U) add_token(tokens, 1U, 0xf0U, 0U, 0U);
        jpeg_level(tokens, 1U, run, block[i]);
        run = 0U;
    }
    if (end != 0U && run != 0U) add_token(tokens, 1U, 0U, 0U, 0U);
}

static void jpeg_segment(buffer *out, unsigned marker, const buffer *payload)
{
    append_byte(out, 0xffU);
    append_byte(out, marker);
    append_big(out, (uint32_t)payload->size + 2U, 2U);
    append(out, payload->bytes, payload->size);
}

static void jpeg_scan(buffer *out, const jpeg_plane *planes, unsigned first, unsigned count, unsigned start, unsigned end)
{
    token_list tokens = {0};
    int predictors[3] = {0};
    const unsigned units = count > 1U ? planes[0].factor : 1U;
    const size_t columns = planes[first].blocks_x / (count > 1U ? units : 1U), rows = planes[first].blocks_y / (count > 1U ? units : 1U);
    for (size_t unit = 0U; unit < columns * rows; ++unit) {
        for (unsigned p = first; p < first + count; ++p) {
            const unsigned factor = count > 1U ? planes[p].factor : 1U;
            for (unsigned i = 0U; i < factor * factor; ++i) {
                const size_t x = unit % columns * factor + i % factor, y = unit / columns * factor + i / factor;
                jpeg_block(&tokens, planes[p].coefficients + 64U * (y * planes[p].blocks_x + x), start, end, &predictors[p]);
            }
        }
    }
    uint32_t histograms[2][257] = {{0}};
    for (size_t i = 0U; i < tokens.count; ++i) histograms[tokens.items[i].table][tokens.items[i].symbol] += 2U;
    code_table codes[2];
    buffer payload = {0};
    for (unsigned t = 0U; t < 2U; ++t) {
        histograms[t][256] = 1U;
        codes[t] = build_codes(histograms[t], 257U, 16U, false);
        if (t == 0U ? start != 0U : end == 0U) continue;
        payload.size = 0U;
        append_byte(&payload, t << 4U);
        for (unsigned length = 1U; length <= 16U; ++length) {
            unsigned symbols = 0U;
            for (unsigned i = 0U; i < 256U; ++i) symbols += codes[t].lengths[i] == length;
            append_byte(&payload, symbols);
        }
        for (unsigned length = 1U; length <= 16U; ++length) {
            for (unsigned i = 0U; i < 256U; ++i) {
                if (codes[t].lengths[i] == length) append_byte(&payload, i);
            }
        }
        jpeg_segment(out, 0xc4U, &payload);
    }
    payload.size = 0U;
    append_byte(&payload, count);
    for (unsigned p = first; p < first + count; ++p) append_big(&payload, (p + 1U) << 8U, 2U);
    append(&payload, (const uint8_t[]){(uint8_t)start, (uint8_t)end, 0}, 3U);
    jpeg_segment(out, 0xdaU, &payload);
    uint64_t bits = 0U;
    unsigned available = 0U;
    for (size_t i = 0U; i <= tokens.count; ++i) {
        if (i < tokens.count) {
            const token *item = &tokens.items[i];
            const unsigned length = codes[item->table].lengths[item->symbol];
            bits = ((bits << length | codes[item->table].codes[item->symbol]) << item->extra_bits) | item->extra;
            available += length + item->extra_bits;
        } else {
            const unsigned padding = (8U - available % 8U) % 8U;
            bits = bits << padding | ((1U << padding) - 1U);
            available += padding;
        }
        for (; available >= 8U; available -= 8U) {
            const unsigned byte = (unsigned)(bits >> (available - 8U)) & 255U;
            append_byte(out, byte);
            if (byte == 255U) append_byte(out, 0U);
        }
    }
    free(tokens.items);
    free(payload.bytes);
    free_codes(&codes[0]);
    free_codes(&codes[1]);
}

static uint8_t *encode_jpeg(const uint8_t *rgba, uint32_t width, uint32_t height, unsigned factor, bool progressive, size_t *size)
{
    buffer out = {0}, payload = {0};
    append(&out, (const uint8_t[]){0xff, 0xd8}, 2U);
    jpeg_plane planes[3];
    float *samples = allocate(NULL, (size_t)width * height * sizeof(*samples));
    for (unsigned p = 0U; p < 3U; ++p) {
        static const double weights[3][3] = {{.299, .587, .114}, {-.168736, -.331264, .5}, {.5, -.418688, -.081312}};
        const unsigned step = p == 0U ? 1U : factor;
        const size_t columns = (width + step - 1U) / step, rows = (height + step - 1U) / step;
        const size_t unit = p == 0U ? 8U * factor : 8U;
        jpeg_plane *plane = &planes[p];
        plane->factor = p == 0U ? factor : 1U;
        plane->blocks_x = (columns + unit - 1U) / unit * plane->factor;
        plane->blocks_y = (rows + unit - 1U) / unit * plane->factor;
        plane->coefficients = allocate(NULL, plane->blocks_x * plane->blocks_y * 64U * sizeof(int16_t));
        for (unsigned i = 0U; i < 64U; ++i) {
            const unsigned index = jpeg_order[i];
            plane->quantization[i] = (uint8_t)(3U + (index % 8U + index / 8U) * (p == 0U ? 1U : 2U));
        }
        for (size_t y = 0U; y < rows; ++y) {
            for (size_t x = 0U; x < columns; ++x) {
                double sum = 0.0;
                for (unsigned i = 0U; i < step * step; ++i) {
                    const size_t sx = x * step + i % step, sy = y * step + i / step;
                    const uint8_t *pixel = rgba + 4U * ((sy < height ? sy : height - 1U) * width + (sx < width ? sx : width - 1U));
                    sum += weights[p][0] * pixel[0] + weights[p][1] * pixel[1] + weights[p][2] * pixel[2];
                }
                samples[y * columns + x] = (float)(sum / (step * step) + (p == 0U ? 0.0 : 128.0));
            }
        }
        jpeg_transform(plane, samples, columns, rows);
        if (p < 2U) {
            append_byte(&payload, p);
            append(&payload, plane->quantization, 64U);
        }
    }
    jpeg_segment(&out, 0xdbU, &payload);
    payload.size = 0U;
    append_byte(&payload, 8U);
    append_big(&payload, height, 2U);
    append_big(&payload, width, 2U);
    append_byte(&payload, 3U);
    for (unsigned p = 0U; p < 3U; ++p) {
        append(&payload, (const uint8_t[]){(uint8_t)(p + 1U), (uint8_t)(planes[p].factor * 17U), p != 0U}, 3U);
    }
    jpeg_segment(&out, progressive ? 0xc2U : 0xc0U, &payload);
    if (progressive) {
        /* Single-component scans cover the component's own blocks, without padding to the sampling unit. */
        planes[0].blocks_x = (width + 7U) / 8U;
        planes[0].blocks_y = (height + 7U) / 8U;
        for (unsigned p = 0U; p < 3U; ++p) {
            jpeg_scan(&out, planes, p, 1U, 0U, 0U);
            jpeg_scan(&out, planes, p, 1U, 1U, 5U);
            jpeg_scan(&out, planes, p, 1U, 6U, 63U);
        }
    } else {
        jpeg_scan(&out, planes, 0U, 3U, 0U, 63U);
    }
    append(&out, (const uint8_t[]){0xff, 0xd9}, 2U);
    for (unsigned p = 0U; p < 3U; ++p) free(planes[p].coefficients);
    free(samples);
    free(payload.bytes);
    *size = out.size;
    return out.bytes;
}

static uint8_t *encode_jpeg_420(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_jpeg(rgba, width, height, 2U, false, size);
}

static uint8_t *encode_jpeg_444(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_jpeg(rgba, width, height, 1U, false, size);
}

static uint8_t *encode_jpeg_progressive(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_jpeg(rgba, width, height, 1U, true, size);
}

static uint8_t *encode_webp(const uint8_t *rgba, uint32_t width, uint32_t height, bool lossless, bool alpha, size_t *size)
{
    WebPConfig config;
    WebPPicture picture;
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    bool encoded = WebPConfigPreset(&config, WEBP_PRESET_DRAWING, 85.f) && WebPPictureInit(&picture);
    if (encoded) {
        config.lossless = lossless;
        config.method = 2;
        picture.use_argb = lossless;
        picture.width = (int)width;
        picture.height = (int)height;
        picture.writer = WebPMemoryWrite;
        picture.custom_ptr = &writer;
        encoded = (alpha ? WebPPictureImportRGBA(&picture, rgba, (int)width * 4) : WebPPictureImportRGBX(&picture, rgba, (int)width * 4)) &&
            WebPEncode(&config, &picture);
        WebPPictureFree(&picture);
    }
    if (!encoded) {
        fputs("image benchmark: WebP encoding failed\n", stderr);
        exit(1);
    }
    uint8_t *bytes = allocate(NULL, writer.size);
    memcpy(bytes, writer.mem, writer.size);
    *size = writer.size;
    WebPMemoryWriterClear(&writer);
    return bytes;
}

static uint8_t *encode_webp_lossy(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_webp(rgba, width, height, false, false, size);
}

static uint8_t *encode_webp_alpha(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_webp(rgba, width, height, false, true, size);
}

static uint8_t *encode_webp_lossless(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_webp(rgba, width, height, true, true, size);
}

static uint8_t *finish_ktx2(uint32_t width, uint32_t height, uint32_t format, unsigned model, unsigned scheme, unsigned block_bytes,
    const buffer *global, const buffer *level, size_t decoded, size_t *size)
{
    buffer out = {0};
    append(&out, (const uint8_t[]){171, 75, 84, 88, 32, 50, 48, 187, 13, 10, 26, 10}, 12U);
    const unsigned samples = format != 0U ? 4U : 1U, descriptor = 24U + 16U * samples;
    const size_t globals = global != NULL ? global->size : 0U, start = 104U + 4U + descriptor,
        global_offset = globals != 0U ? (start + 7U) / 8U * 8U : start;
    const uint32_t fields[] = {format, 1U, width, height, 0U, 0U, 1U, 1U, scheme, 104U, 4U + descriptor, 0U, 0U};
    for (unsigned i = 0U; i < 13U; ++i) append_little(&out, fields[i], 4U);
    append_little(&out, globals != 0U ? global_offset : 0U, 8U);
    append_little(&out, globals, 8U);
    const size_t level_offset = scheme != 0U ? global_offset + globals : (global_offset + 15U) / 16U * 16U;
    append_little(&out, level_offset, 8U);
    append_little(&out, level->size, 8U);
    append_little(&out, decoded, 8U);
    append_little(&out, 4U + descriptor, 4U);
    append_little(&out, 0U, 4U);
    append_little(&out, 2U, 2U);
    append_little(&out, descriptor, 2U);
    const uint8_t edge = format != 0U ? 0U : 3U;
    append(&out, (const uint8_t[]){(uint8_t)model, 1, 2, 0, edge, edge, 0, 0, (uint8_t)block_bytes, 0, 0, 0, 0, 0, 0, 0}, 16U);
    for (unsigned i = 0U; i < samples; ++i) {
        const uint8_t channel = format == 0U ? 0U : i == 3U ? 15U : (uint8_t)i;
        append(&out, (const uint8_t[]){(uint8_t)(8U * i), 0, format != 0U ? 7 : (uint8_t)(8U * block_bytes - 1U),
            (uint8_t)(channel | (i == 3U ? 16U : 0U))}, 4U);
        append_little(&out, 0U, 8U);
        append_little(&out, format != 0U ? 255U : UINT32_MAX, 4U);
    }
    append(&out, NULL, global_offset - out.size);
    if (globals != 0U) append(&out, global->bytes, globals);
    append(&out, NULL, level_offset - out.size);
    append(&out, level->bytes, level->size);
    *size = out.size;
    return out.bytes;
}

static uint8_t *encode_ktx2_zlib(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    buffer level = {0};
    const size_t bytes = (size_t)width * height * 4U;
    write_zlib(&level, rgba, bytes);
    uint8_t *encoded = finish_ktx2(width, height, 43U, 1U, 3U, 4U, NULL, &level, bytes, size);
    free(level.bytes);
    return encoded;
}

static void block_pixels(const uint8_t *rgba, uint32_t width, uint32_t height, size_t x, size_t y, uint8_t pixels[16][3])
{
    for (unsigned i = 0U; i < 16U; ++i) {
        const size_t column = x + i % 4U, row = y + i / 4U;
        memcpy(pixels[i], rgba + 4U * ((row < height ? row : height - 1U) * width + (column < width ? column : width - 1U)), 3U);
    }
}

static uint8_t *encode_ktx2_uastc(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    buffer level = {0};
    for (size_t y = 0U; y < height; y += 4U) {
        for (size_t x = 0U; x < width; x += 4U) {
            uint8_t pixels[16][3];
            block_pixels(rgba, width, height, x, y, pixels);
            int low[3] = {255, 255, 255}, high[3] = {0}, span = 0;
            for (unsigned i = 0U; i < 48U; ++i) {
                const int value = pixels[i / 3U][i % 3U];
                low[i % 3U] = value < low[i % 3U] ? value : low[i % 3U];
                high[i % 3U] = value > high[i % 3U] ? value : high[i % 3U];
            }
            for (unsigned c = 0U; c < 3U; ++c) span += (high[c] - low[c]) * (high[c] - low[c]);
            bit_writer writer = {.out = &level};
            if (span == 0) {
                put_bits(&writer, 0x17U, 5U);
                for (unsigned c = 0U; c < 3U; ++c) put_bits(&writer, (uint32_t)low[c], 8U);
                put_bits(&writer, 255U, 8U);
                for (unsigned i = 37U; i < 128U; ++i) put_bits(&writer, 0U, 1U);
                continue;
            }
            unsigned weights[16];
            for (unsigned i = 0U; i < 16U; ++i) {
                int projection = 0;
                for (unsigned c = 0U; c < 3U; ++c) projection += (pixels[i][c] - low[c]) * (high[c] - low[c]);
                weights[i] = (unsigned)((projection * 7 + span / 2) / span);
            }
            const unsigned flip = weights[0] > 3U ? 7U : 0U;
            put_bits(&writer, 0x0bU, 5U);
            put_bits(&writer, 0x2a50U, 15U);
            for (unsigned c = 0U; c < 3U; ++c) {
                put_bits(&writer, (uint32_t)(flip != 0U ? high[c] : low[c]), 8U);
                put_bits(&writer, (uint32_t)(flip != 0U ? low[c] : high[c]), 8U);
            }
            for (unsigned i = 0U; i < 16U; ++i) put_bits(&writer, weights[i] ^ flip, i == 0U ? 2U : 3U);
            for (unsigned i = 115U; i < 128U; ++i) put_bits(&writer, 0U, 1U);
        }
    }
    uint8_t *encoded = finish_ktx2(width, height, 0U, 166U, 0U, 16U, NULL, &level, level.size, size);
    free(level.bytes);
    return encoded;
}

static void put_table(bit_writer *writer, const code_table *table)
{
    static const uint8_t order[21] = {17, 18, 19, 20, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15, 16};
    uint32_t histogram[21] = {0};
    for (unsigned i = 0U; i < table->count; ++i) ++histogram[table->lengths[i]];
    code_table lengths = build_codes(histogram, 21U, 7U, true);
    put_bits(writer, table->count, 14U);
    put_bits(writer, 21U, 5U);
    for (unsigned i = 0U; i < 21U; ++i) put_bits(writer, lengths.lengths[order[i]], 3U);
    for (unsigned i = 0U; i < table->count; ++i) put_symbol(writer, &lengths, table->lengths[i]);
    free_codes(&lengths);
}

static void put_coded(bit_writer *writer, const token_list *tokens, const unsigned sizes[4], buffer *tables, bool history)
{
    code_table codes[4];
    bit_writer table_writer = {.out = tables};
    for (unsigned t = 0U; t < 4U; ++t) {
        uint32_t *histogram = calloc(sizes[t], sizeof(*histogram));
        if (histogram == NULL) exit(1);
        /* Two used symbols keep every table complete. */
        histogram[0] = histogram[1] = 1U;
        for (size_t i = 0U; i < tokens->count; ++i) {
            if (tokens->items[i].table == t) ++histogram[tokens->items[i].symbol];
        }
        codes[t] = build_codes(histogram, sizes[t], 16U, true);
        put_table(history ? &table_writer : writer, &codes[t]);
        free(histogram);
    }
    if (history) {
        put_bits(&table_writer, 64U, 13U);
        finish_bits(&table_writer);
    } else {
        put_bits(writer, 0U, 1U);
    }
    for (size_t i = 0U; i < tokens->count; ++i) put_symbol(writer, &codes[tokens->items[i].table], tokens->items[i].symbol);
    finish_bits(writer);
    for (unsigned t = 0U; t < 4U; ++t) free_codes(&codes[t]);
}

static unsigned find_selector(uint32_t *selectors, unsigned *count, uint32_t pattern)
{
    enum { MAXIMUM = 2048 };
    unsigned nearest = 0U, best = 33U;
    for (unsigned i = 0U; i < *count && best != 0U; ++i) {
        unsigned distance = 0U;
        for (uint32_t difference = selectors[i] ^ pattern; difference != 0U; difference &= difference - 1U) ++distance;
        if (distance < best) {
            best = distance;
            nearest = i;
        }
    }
    if (best > 2U && *count < MAXIMUM) {
        selectors[*count] = pattern;
        return (*count)++;
    }
    return nearest;
}

static uint8_t *encode_ktx2_etc1s(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    static const int modifiers[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
    enum { COLORS = 32 * 32 * 32 * 8 };
    const size_t columns = (width + 3U) / 4U, rows = (height + 3U) / 4U, count = columns * rows;
    uint32_t *endpoints = allocate(NULL, count * sizeof(*endpoints)), *selectors = allocate(NULL, 2048U * sizeof(*selectors));
    uint16_t *chosen = allocate(NULL, count * sizeof(*chosen));
    uint16_t *indices = calloc(COLORS, sizeof(*indices));
    if (indices == NULL) exit(1);
    unsigned selector_count = 0U;
    for (size_t i = 0U; i < count; ++i) {
        uint8_t pixels[16][3];
        block_pixels(rgba, width, height, i % columns * 4U, i / columns * 4U, pixels);
        int sums[16], total = 0, spread = 0, color[3] = {0};
        for (unsigned j = 0U; j < 16U; ++j) {
            sums[j] = pixels[j][0] + pixels[j][1] + pixels[j][2];
            total += sums[j];
            for (unsigned c = 0U; c < 3U; ++c) color[c] += pixels[j][c];
        }
        for (unsigned j = 0U; j < 16U; ++j) spread = abs(sums[j] * 16 - total) > spread ? abs(sums[j] * 16 - total) : spread;
        spread /= 48;
        unsigned table = 0U;
        while (table < 7U && modifiers[table][1] < spread) ++table;
        uint32_t pattern = 0U, endpoint = 0U;
        for (unsigned j = 0U; j < 16U; ++j) {
            const int delta = (sums[j] * 16 - total) / 48, middle = (modifiers[table][0] + modifiers[table][1]) / 2;
            pattern |= (delta < -middle ? 0U : delta < 0 ? 1U : delta < middle ? 2U : 3U) << (2U * j);
        }
        for (unsigned c = 0U; c < 3U; ++c) endpoint = endpoint << 5U | ((unsigned)(color[c] * 31 + 2040) / 4080U & 30U);
        endpoints[i] = endpoint << 3U | table;
        indices[endpoints[i]] = 1U;
        chosen[i] = (uint16_t)find_selector(selectors, &selector_count, pattern);
    }
    unsigned endpoint_count = 0U;
    token_list codebook = {0}, blocks = {0};
    unsigned previous[4] = {16U, 16U, 16U, 0U};
    for (unsigned i = 0U; i < COLORS; ++i) {
        if (indices[i] == 0U) continue;
        indices[i] = (uint16_t)endpoint_count++;
        const unsigned values[4] = {i >> 13U, (i >> 8U) & 31U, (i >> 3U) & 31U, i & 7U};
        add_token(&codebook, 3U, (values[3] - previous[3]) & 7U, 0U, 0U);
        for (unsigned c = 0U; c < 3U; ++c) {
            add_token(&codebook, previous[c] < 10U ? 0U : previous[c] < 22U ? 1U : 2U, (values[c] - previous[c]) & 31U, 0U, 0U);
        }
        memcpy(previous, values, sizeof(previous));
    }
    unsigned prior = 0U;
    for (size_t y = 0U; y < rows; ++y) {
        for (size_t x = 0U; x < columns; ++x) {
            unsigned prediction = 3U;
            if (x % 2U == 0U && y % 2U == 0U) {
                unsigned predictors = 0U;
                for (unsigned i = 0U; i < 4U; ++i) {
                    const size_t column = x + i % 2U, row = y + i / 2U, block = row * columns + column;
                    unsigned value = 3U;
                    if (column < columns && row < rows) {
                        value = column > 0U && endpoints[block] == endpoints[block - 1U] ? 0U :
                            row > 0U && endpoints[block] == endpoints[block - columns] ? 1U : 3U;
                    }
                    predictors |= value << (2U * i);
                }
                add_token(&blocks, 0U, predictors, 0U, 0U);
            }
            const size_t block = y * columns + x;
            const unsigned endpoint = indices[endpoints[block]];
            prediction = x > 0U && endpoints[block] == endpoints[block - 1U] ? 0U :
                y > 0U && endpoints[block] == endpoints[block - columns] ? 1U : 3U;
            if (prediction == 3U) add_token(&blocks, 1U, (endpoint + endpoint_count - prior) % endpoint_count, 0U, 0U);
            prior = endpoint;
            add_token(&blocks, 2U, chosen[block], 0U, 0U);
        }
    }
    buffer global = {0}, level = {0}, palette = {0}, patterns = {0}, tables = {0};
    bit_writer writer = {.out = &palette};
    put_coded(&writer, &codebook, (const unsigned[4]){32U, 32U, 32U, 8U}, NULL, false);
    writer = (bit_writer){.out = &patterns};
    put_bits(&writer, 4U, 3U);
    for (unsigned i = 0U; i < selector_count; ++i) {
        for (unsigned row = 0U; row < 4U; ++row) put_bits(&writer, (selectors[i] >> (8U * row)) & 255U, 8U);
    }
    finish_bits(&writer);
    writer = (bit_writer){.out = &level};
    put_coded(&writer, &blocks, (const unsigned[4]){257U, endpoint_count, selector_count + 65U, 64U}, &tables, true);
    append_little(&global, endpoint_count, 2U);
    append_little(&global, selector_count, 2U);
    append_little(&global, palette.size, 4U);
    append_little(&global, patterns.size, 4U);
    append_little(&global, tables.size, 4U);
    append(&global, NULL, 8U);
    append_little(&global, 0U, 4U);
    append_little(&global, level.size, 4U);
    append(&global, NULL, 8U);
    append(&global, palette.bytes, palette.size);
    append(&global, patterns.bytes, patterns.size);
    append(&global, tables.bytes, tables.size);
    uint8_t *encoded = finish_ktx2(width, height, 0U, 163U, 1U, 8U, &global, &level, 0U, size);
    free(global.bytes);
    free(level.bytes);
    free(palette.bytes);
    free(patterns.bytes);
    free(tables.bytes);
    free(codebook.items);
    free(blocks.items);
    free(endpoints);
    free(selectors);
    free(chosen);
    free(indices);
    return encoded;
}

static uint8_t *encode_bmp(const uint8_t *rgba, uint32_t width, uint32_t height, unsigned channels, size_t *size)
{
    buffer out = {0};
    const size_t row = ((size_t)width * channels + 3U) / 4U * 4U;
    append(&out, "BM", 2U);
    append_little(&out, 54U + row * height, 4U);
    append_little(&out, 0U, 4U);
    append_little(&out, 54U, 4U);
    append_little(&out, 40U, 4U);
    append_little(&out, width, 4U);
    append_little(&out, height, 4U);
    append_little(&out, 1U, 2U);
    append_little(&out, 8U * channels, 2U);
    append(&out, NULL, 24U);
    uint8_t *pixels = append(&out, NULL, row * height);
    for (size_t y = 0U; y < height; ++y) {
        for (size_t x = 0U; x < width; ++x) {
            const uint8_t *source = rgba + 4U * (y * width + x);
            uint8_t *target = pixels + (height - 1U - y) * row + x * channels;
            for (unsigned c = 0U; c < channels; ++c) target[c] = source[c < 3U ? 2U - c : 3U];
        }
    }
    *size = out.size;
    return out.bytes;
}

static uint8_t *encode_bmp_24(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_bmp(rgba, width, height, 3U, size);
}

static uint8_t *encode_bmp_32(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_bmp(rgba, width, height, 4U, size);
}

static uint8_t *encode_pnm(const uint8_t *rgba, uint32_t width, uint32_t height, unsigned channels, size_t *size)
{
    buffer out = {0};
    char header[64];
    append(&out, header, (size_t)snprintf(header, sizeof(header), "P%d\n%u %u\n255\n", channels == 3U ? 6 : 5, width, height));
    uint8_t *pixels = append(&out, NULL, (size_t)width * height * channels);
    for (size_t i = 0U; i < (size_t)width * height; ++i) memcpy(pixels + i * channels, rgba + 4U * i, channels);
    *size = out.size;
    return out.bytes;
}

static uint8_t *encode_ppm(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_pnm(rgba, width, height, 3U, size);
}

static uint8_t *encode_pgm(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    return encode_pnm(rgba, width, height, 1U, size);
}

static uint8_t *encode_hdr(const uint8_t *rgba, uint32_t width, uint32_t height, size_t *size)
{
    buffer out = {0};
    char header[96];
    append(&out, header, (size_t)snprintf(header, sizeof(header), "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %u +X %u\n", height, width));
    uint8_t *row = allocate(NULL, (size_t)width * 4U);
    for (size_t y = 0U; y < height; ++y) {
        for (size_t x = 0U; x < width; ++x) {
            float color[3], maximum = 0.f;
            for (unsigned c = 0U; c < 3U; ++c) {
                color[c] = powf(rgba[4U * (y * width + x) + c] / 255.f, 2.2f) * 4.f;
                maximum = fmaxf(maximum, color[c]);
            }
            int exponent;
            const float scale = maximum < 1e-32f ? 0.f : frexpf(maximum, &exponent) * 256.f / maximum;
            for (unsigned c = 0U; c < 3U; ++c) row[c * width + x] = (uint8_t)(color[c] * scale);
            row[3U * width + x] = (uint8_t)(maximum < 1e-32f ? 0 : exponent + 128);
        }
        append(&out, (const uint8_t[]){2, 2, (uint8_t)(width >> 8U), (uint8_t)width}, 4U);
        for (unsigned c = 0U; c < 4U; ++c) {
            const uint8_t *channel = row + c * width;
            for (uint32_t x = 0U; x < width;) {
                uint32_t run = 1U, literal = 0U;
                while (x + run < width && run < 127U && channel[x + run] == channel[x]) ++run;
                if (run >= 4U) {
                    append(&out, (const uint8_t[]){(uint8_t)(128U + run), channel[x]}, 2U);
                    x += run;
                    continue;
                }
                while (x + literal < width && literal < 128U && (x + literal + 3U >= width || channel[x + literal] != channel[x + literal + 1U] ||
                    channel[x + literal] != channel[x + literal + 2U] || channel[x + literal] != channel[x + literal + 3U])) ++literal;
                append_byte(&out, literal);
                append(&out, channel + x, literal);
                x += literal;
            }
        }
    }
    free(row);
    *size = out.size;
    return out.bytes;
}

const image_input image_inputs[] = {
    {"png-rgb", "png", encode_png_rgb},
    {"png-rgba", "png", encode_png_rgba},
    {"png-rgb-chromaticity", "png", encode_png_color},
    {"jpeg-420", "jpg", encode_jpeg_420},
    {"jpeg-444", "jpg", encode_jpeg_444},
    {"jpeg-444-progressive", "jpg", encode_jpeg_progressive},
    {"webp-lossy", "webp", encode_webp_lossy},
    {"webp-lossy-alpha", "webp", encode_webp_alpha},
    {"webp-lossless", "webp", encode_webp_lossless},
    {"ktx2-rgba-zlib", "ktx2", encode_ktx2_zlib},
    {"ktx2-uastc", "ktx2", encode_ktx2_uastc},
    {"ktx2-etc1s", "ktx2", encode_ktx2_etc1s},
    {"bmp-24", "bmp", encode_bmp_24},
    {"bmp-32", "bmp", encode_bmp_32},
    {"ppm", "ppm", encode_ppm},
    {"pgm", "pgm", encode_pgm},
    {"hdr", "hdr", encode_hdr},
};

const size_t image_input_count = sizeof(image_inputs) / sizeof(*image_inputs);
