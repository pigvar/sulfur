#include <sulfur/embed/webassembly.h>

#include "benchmarks/embed/compute_workload.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum {SAMPLES = 15, PROGRAM_CAPACITY = 65536};

typedef struct workload {
    const char *name;
    int (*native)(int);
    int argument;
} workload;

static double now_ms(void)
{
    struct timespec time = {0};
    (void)timespec_get(&time, TIME_UTC);
    return (double)time.tv_sec * 1e3 + (double)time.tv_nsec / 1e6;
}

static int compare(const void *first, const void *second)
{
    const double left = *(const double *)first, right = *(const double *)second;
    return (left > right) - (left < right);
}

static double median(double samples[static SAMPLES])
{
    qsort(samples, SAMPLES, sizeof(*samples), compare);
    return samples[SAMPLES / 2];
}

static sulfur_status measure(sulfur_embed_context *context, const workload *work)
{
    double script[SAMPLES], native[SAMPLES];
    const sulfur_embed_value argument = {.kind = SULFUR_EMBED_I64, .as.i64 = work->argument};
    const sulfur_embed_request call = {.operation = SULFUR_EMBED_CALL,
        .as.call = {.name = work->name, .arguments = &argument, .count = 1}};
    for (unsigned i = 0; i < SAMPLES; ++i) {
        double start = now_ms();
        const int expected = work->native(work->argument);
        native[i] = now_ms() - start;
        sulfur_embed_value result = {0};
        start = now_ms();
        const sulfur_status status = sulfur_embed_execute(context, &call, &result);
        script[i] = now_ms() - start;
        const bool matches = result.kind == SULFUR_EMBED_I64 && result.as.i64 == expected;
        sulfur_embed_value_release(&result);
        if (status != SULFUR_STATUS_SUCCESS) return status;
        if (!matches) {
            fprintf(stderr, "%s returned a different result from the native build\n", work->name);
            return SULFUR_STATUS_INVALID_PROGRAM;
        }
    }
    const double script_ms = median(script), native_ms = median(native);
    printf("%-16s %10.3f %10.3f %8.1f\n", work->name, script_ms, native_ms, script_ms / native_ms);
    return SULFUR_STATUS_SUCCESS;
}

int main(int argc, char **argv)
{
    static unsigned char program[PROGRAM_CAPACITY];
    static const workload workloads[] = {
        {"go_playouts", go_playouts, 50},
        {"matrix_multiply", matrix_multiply, 10},
        {"hash_bytes", hash_bytes, 200},
        {"recursive_calls", recursive_calls, 25},
    };
    FILE *file = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if (file == NULL) {
        fputs("Usage: webassembly compute_workload.wasm\n", stderr);
        return 2;
    }
    const size_t size = fread(program, 1, sizeof(program), file);
    fclose(file);
    const sulfur_embed_webassembly_configuration wasm = {.instruction_limit = INT32_MAX};
    const sulfur_embed_configuration config = {.adapter_config = &wasm};
    sulfur_embed_context *context = NULL;
    sulfur_status status = sulfur_embed_context_create(sulfur_embed_webassembly_adapter(), &config, &context, NULL);
    if (status == SULFUR_STATUS_SUCCESS) status = sulfur_embed_context_initialize(context);
    const sulfur_embed_request load = {.operation = SULFUR_EMBED_LOAD_ARTIFACT, .as.artifact = {program, size}};
    const double start = now_ms();
    if (status == SULFUR_STATUS_SUCCESS) status = sulfur_embed_execute(context, &load, NULL);
    if (status == SULFUR_STATUS_SUCCESS) {
        printf("load %.3f ms, median of %d calls\n", now_ms() - start, SAMPLES);
        printf("%-16s %10s %10s %8s\n", "workload", "script ms", "native ms", "ratio");
    }
    for (size_t i = 0; i < sizeof(workloads) / sizeof(*workloads) && status == SULFUR_STATUS_SUCCESS; ++i) {
        status = measure(context, &workloads[i]);
    }
    if (status != SULFUR_STATUS_SUCCESS) {
        const sulfur_embed_diagnostic *diagnostic = context != NULL ? sulfur_embed_last_diagnostic(context) : NULL;
        fprintf(stderr, "WebAssembly benchmark failed (%d): %s\n", status, diagnostic != NULL ? diagnostic->message : "");
    }
    const sulfur_status destroyed = context != NULL ? sulfur_embed_context_destroy(context) : SULFUR_STATUS_SUCCESS;
    return status == SULFUR_STATUS_SUCCESS && destroyed == SULFUR_STATUS_SUCCESS ? 0 : 1;
}
