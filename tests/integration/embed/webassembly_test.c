#define _GNU_SOURCE

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <sulfur/embed/webassembly.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

#include "tests/support/posix.h"

enum {PAGE_BYTES = 65536, NO_MAXIMUM = 0};

typedef struct memory_module {
    unsigned char bytes[64];
    size_t size;
} memory_module;

// Imports test.signal and exports spin(), which calls it and then loops forever, and
// count(i32) -> i32, which counts up to its argument.
static const unsigned char loops[] = {0, 'a', 's', 'm', 1, 0, 0, 0,
    1, 9, 2, 0x60, 0, 0, 0x60, 1, 0x7f, 1, 0x7f,
    2, 15, 1, 4, 't', 'e', 's', 't', 6, 's', 'i', 'g', 'n', 'a', 'l', 0, 0,
    3, 3, 2, 0, 1,
    7, 16, 2, 4, 's', 'p', 'i', 'n', 0, 1, 5, 'c', 'o', 'u', 'n', 't', 0, 2,
    10, 33, 2,
    9, 0, 0x10, 0, 0x03, 0x40, 0x0c, 0, 0x0b, 0x0b,
    21, 1, 1, 0x7f, 0x03, 0x40, 0x20, 1, 0x41, 1, 0x6a, 0x22, 1, 0x20, 0, 0x49, 0x0d, 0, 0x0b, 0x20, 1, 0x0b};

static void append(memory_module *module, const void *bytes, size_t size)
{
    assert_true(size <= sizeof(module->bytes) - module->size);
    memcpy(module->bytes + module->size, bytes, size);
    module->size += size;
}

// Exports run(i32) -> i32, which returns memory.grow of its argument or the argument itself.
static memory_module make_module(unsigned char minimum, unsigned char maximum, bool grows)
{
    static const unsigned char header[] = {0, 'a', 's', 'm', 1, 0, 0, 0,
        1, 6, 1, 0x60, 1, 0x7f, 1, 0x7f, 3, 2, 1, 0};
    static const unsigned char export[] = {7, 7, 1, 3, 'r', 'u', 'n', 0, 0};
    static const unsigned char grow[] = {10, 8, 1, 6, 0, 0x20, 0, 0x40, 0, 0x0b};
    static const unsigned char identity[] = {10, 6, 1, 4, 0, 0x20, 0, 0x0b};
    const unsigned char unbounded[] = {5, 3, 1, 0, minimum};
    const unsigned char bounded[] = {5, 4, 1, 1, minimum, maximum};
    memory_module module = {0};
    append(&module, header, sizeof(header));
    if (maximum == NO_MAXIMUM) append(&module, unbounded, sizeof(unbounded));
    else append(&module, bounded, sizeof(bounded));
    append(&module, export, sizeof(export));
    if (grows) append(&module, grow, sizeof(grow));
    else append(&module, identity, sizeof(identity));
    return module;
}

static sulfur_embed_context *create_context(uint32_t memory_pages)
{
    const sulfur_embed_webassembly_configuration wasm = {.memory_pages = memory_pages};
    const sulfur_embed_configuration config = {.adapter_config = &wasm, .memory_limit_bytes = 64U << 20};
    sulfur_embed_context *context = NULL;
    assert_int_equal(sulfur_embed_context_create(sulfur_embed_webassembly_adapter(), &config, &context, NULL),
        SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_embed_context_initialize(context), SULFUR_STATUS_SUCCESS);
    return context;
}

// WAMR logs to stdout, so everything written there while loading is captured.
static sulfur_status load_module(sulfur_embed_context *context, const memory_module *module, char *output, size_t capacity)
{
    const sulfur_embed_request request = {.operation = SULFUR_EMBED_LOAD_ARTIFACT,
        .as.artifact = {module->bytes, module->size}};
    FILE *capture = tmpfile();
    assert_non_null(capture);
    assert_int_equal(fflush(stdout), 0);
    const int saved = dup(fileno(stdout));
    assert_true(saved >= 0);
    assert_true(dup2(fileno(capture), fileno(stdout)) >= 0);
    const sulfur_status status = sulfur_embed_execute(context, &request, NULL);
    const int flushed = fflush(stdout);
    const int restored = dup2(saved, fileno(stdout));
    close(saved);
    assert_int_equal(flushed, 0);
    assert_true(restored >= 0);
    rewind(capture);
    output[fread(output, 1, capacity - 1, capture)] = '\0';
    assert_int_equal(fclose(capture), 0);
    return status;
}

static void load_quietly(sulfur_embed_context *context, const memory_module *module)
{
    char output[512];
    assert_int_equal(load_module(context, module, output, sizeof(output)), SULFUR_STATUS_SUCCESS);
    assert_string_equal(output, "");
}

static int64_t run(sulfur_embed_context *context, int64_t number)
{
    const sulfur_embed_value argument = {.kind = SULFUR_EMBED_I64, .as.i64 = number};
    const sulfur_embed_request call = {.operation = SULFUR_EMBED_CALL, .as.call = {.name = "run",
        .arguments = &argument, .count = 1}};
    sulfur_embed_value result = {0};
    assert_int_equal(sulfur_embed_execute(context, &call, &result), SULFUR_STATUS_SUCCESS);
    assert_int_equal(result.kind, SULFUR_EMBED_I64);
    const int64_t returned = result.as.i64;
    sulfur_embed_value_release(&result);
    return returned;
}

static void test_fixed_memory_loads_quietly(void **unused)
{
    (void)unused;
    const unsigned char maximums[] = {NO_MAXIMUM, 2, 100};
    for (size_t i = 0; i < sizeof(maximums); ++i) {
        const memory_module module = make_module(2, maximums[i], false);
        // A limit of two pages equals the initial memory; 512 pages is well above it.
        const uint32_t limits[] = {2, 512};
        for (size_t j = 0; j < sizeof(limits) / sizeof(*limits); ++j) {
            sulfur_embed_context *context = create_context(limits[j]);
            load_quietly(context, &module);
            assert_int_equal(run(context, 7), 7);
            char byte = 1;
            assert_int_equal(sulfur_embed_webassembly_read_memory(context, 2 * PAGE_BYTES - 1, &byte, 1),
                SULFUR_STATUS_SUCCESS);
            assert_int_equal(byte, 0);
            assert_int_equal(sulfur_embed_webassembly_read_memory(context, 2 * PAGE_BYTES, &byte, 1),
                SULFUR_STATUS_INVALID_RANGE);
            assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
        }
    }
}

static void test_growth_stops_at_limit(void **unused)
{
    (void)unused;
    const unsigned char maximums[] = {NO_MAXIMUM, 4, 100};
    for (size_t i = 0; i < sizeof(maximums); ++i) {
        const memory_module module = make_module(2, maximums[i], true);
        sulfur_embed_context *context = create_context(4);
        load_quietly(context, &module);
        assert_int_equal(run(context, 3), -1);
        assert_int_equal(run(context, 2), 2);
        assert_int_equal(run(context, 1), -1);
        assert_int_equal(run(context, 0), 4);
        assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
    }
}

static void test_growth_stops_at_module_maximum(void **unused)
{
    (void)unused;
    const memory_module module = make_module(2, 3, true);
    sulfur_embed_context *context = create_context(512);
    load_quietly(context, &module);
    assert_int_equal(run(context, 1), 2);
    assert_int_equal(run(context, 1), -1);
    assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
}

static void test_initial_memory_above_limit_is_rejected(void **unused)
{
    (void)unused;
    for (unsigned grows = 0; grows < 2; ++grows) {
        const memory_module module = make_module(3, NO_MAXIMUM, grows != 0);
        sulfur_embed_context *context = create_context(2);
        char output[512];
        assert_int_equal(load_module(context, &module, output, sizeof(output)), SULFUR_STATUS_INVALID_PROGRAM);
        assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
    }
}

static int interrupt_context(void *context)
{
    return sulfur_embed_interrupt(context);
}

// Interrupts the script from another thread when user is set.
static sulfur_status signal_host(sulfur_embed_context *context, void *object, const sulfur_embed_value *arguments,
    size_t count, sulfur_embed_value *result, sulfur_embed_diagnostic *diagnostic, void *user)
{
    (void)object;
    (void)arguments;
    (void)count;
    (void)result;
    (void)diagnostic;
    thrd_t worker;
    int interrupted = SULFUR_STATUS_INVALID_PROGRAM;
    if (user == NULL) return SULFUR_STATUS_SUCCESS;
    if (thrd_create(&worker, interrupt_context, context) != thrd_success || thrd_join(worker, &interrupted) != thrd_success) {
        return SULFUR_STATUS_INITIALIZATION_FAILED;
    }
    return (sulfur_status)interrupted;
}

static sulfur_embed_context *load_loops(uint32_t instruction_limit, void *interrupts)
{
    const sulfur_embed_webassembly_configuration wasm = {.instruction_limit = instruction_limit};
    const sulfur_embed_configuration config = {.adapter_config = &wasm};
    sulfur_embed_context *context = NULL;
    assert_int_equal(sulfur_embed_context_create(sulfur_embed_webassembly_adapter(), &config, &context, NULL),
        SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_embed_context_initialize(context), SULFUR_STATUS_SUCCESS);
    const sulfur_embed_binding binding = {.kind = SULFUR_EMBED_BIND_FUNCTION, .name = "signal", .space = "test",
        .as.function = {.call = signal_host, .user = interrupts}};
    assert_int_equal(sulfur_embed_webassembly_register_import(context, &binding, "()"), SULFUR_STATUS_SUCCESS);
    const sulfur_embed_request load = {.operation = SULFUR_EMBED_LOAD_ARTIFACT, .as.artifact = {loops, sizeof(loops)}};
    assert_int_equal(sulfur_embed_execute(context, &load, NULL), SULFUR_STATUS_SUCCESS);
    return context;
}

static sulfur_status count_to(sulfur_embed_context *context, int64_t number)
{
    const sulfur_embed_value argument = {.kind = SULFUR_EMBED_I64, .as.i64 = number};
    const sulfur_embed_request call = {.operation = SULFUR_EMBED_CALL, .as.call = {.name = "count",
        .arguments = &argument, .count = 1}};
    sulfur_embed_value result = {0};
    const sulfur_status status = sulfur_embed_execute(context, &call, &result);
    if (status == SULFUR_STATUS_SUCCESS) assert_int_equal(result.as.i64, number);
    sulfur_embed_value_release(&result);
    return status;
}

static const sulfur_embed_request spin = {.operation = SULFUR_EMBED_CALL, .as.call = {.name = "spin"}};

static void test_instruction_limit_applies_to_each_call(void **unused)
{
    (void)unused;
    sulfur_embed_context *context = load_loops(5000, NULL);
    for (unsigned i = 0; i < 20; ++i) {
        assert_int_equal(count_to(context, 500), SULFUR_STATUS_SUCCESS);
    }
    assert_int_equal(count_to(context, 5000), SULFUR_STATUS_INVALID_PROGRAM);
    assert_non_null(strstr(sulfur_embed_last_diagnostic(context)->message, "instruction limit exceeded"));
    assert_int_equal(sulfur_embed_execute(context, &spin, NULL), SULFUR_STATUS_INVALID_PROGRAM);
    assert_non_null(strstr(sulfur_embed_last_diagnostic(context)->message, "instruction limit exceeded"));
    assert_int_equal(count_to(context, 500), SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
}

static void test_interrupt_during_host_call_stops_script(void **unused)
{
    (void)unused;
    bool interrupts = true;
    sulfur_embed_context *context = load_loops(INT32_MAX, &interrupts);
    assert_int_equal(sulfur_embed_execute(context, &spin, NULL), SULFUR_STATUS_INVALID_PROGRAM);
    assert_int_equal(sulfur_embed_last_diagnostic(context)->kind, SULFUR_EMBED_ERROR_INTERRUPTED);
    assert_int_equal(count_to(context, 500), SULFUR_STATUS_SUCCESS);
    assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
}

static unsigned char *put_size(unsigned char *cursor, size_t size)
{
    for (unsigned i = 0; i < 5; ++i) {
        *cursor++ = (unsigned char)((size >> (7 * i) & 127U) | (i < 4 ? 128U : 0U));
    }
    return cursor;
}

static void test_loaded_code_counts_toward_memory_limit(void **unused)
{
    (void)unused;
    enum {ADDITIONS = 100000};
    static const unsigned char header[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 6, 1, 0x60, 1, 0x7f, 1, 0x7f, 3, 2, 1, 0,
        7, 7, 1, 3, 'r', 'u', 'n', 0, 0, 10};
    const size_t body = 4 + 3 * (size_t)ADDITIONS;
    unsigned char *bytes = malloc(sizeof(header) + 11 + body);
    assert_non_null(bytes);
    memcpy(bytes, header, sizeof(header));
    unsigned char *cursor = put_size(bytes + sizeof(header), 1 + 5 + body);
    *cursor++ = 1;
    cursor = put_size(cursor, body);
    *cursor++ = 0;
    *cursor++ = 0x20;
    *cursor++ = 0;
    for (unsigned i = 0; i < ADDITIONS; ++i) {
        *cursor++ = 0x41;
        *cursor++ = 1;
        *cursor++ = 0x6a;
    }
    *cursor++ = 0x0b;
    // The module is about 300 KB, and the interpreter's own form of its code is larger than 1 MB.
    const struct {size_t memory; sulfur_status loaded;} cases[] = {
        {1U << 20, SULFUR_STATUS_INVALID_PROGRAM}, {4U << 20, SULFUR_STATUS_SUCCESS}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        const sulfur_embed_configuration config = {.memory_limit_bytes = cases[i].memory};
        sulfur_embed_context *context = NULL;
        assert_int_equal(sulfur_embed_context_create(sulfur_embed_webassembly_adapter(), &config, &context, NULL),
            SULFUR_STATUS_SUCCESS);
        assert_int_equal(sulfur_embed_context_initialize(context), SULFUR_STATUS_SUCCESS);
        const sulfur_embed_request load = {.operation = SULFUR_EMBED_LOAD_ARTIFACT,
            .as.artifact = {bytes, (size_t)(cursor - bytes)}};
        assert_int_equal(sulfur_embed_execute(context, &load, NULL), cases[i].loaded);
        if (cases[i].loaded == SULFUR_STATUS_SUCCESS) assert_int_equal(run(context, 7), ADDITIONS + 7);
        assert_int_equal(sulfur_embed_context_destroy(context), SULFUR_STATUS_SUCCESS);
    }
    free(bytes);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_fixed_memory_loads_quietly),
        cmocka_unit_test(test_growth_stops_at_limit),
        cmocka_unit_test(test_growth_stops_at_module_maximum),
        cmocka_unit_test(test_initial_memory_above_limit_is_rejected),
        cmocka_unit_test(test_instruction_limit_applies_to_each_call),
        cmocka_unit_test(test_interrupt_during_host_call_stops_script),
        cmocka_unit_test(test_loaded_code_counts_toward_memory_limit),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
