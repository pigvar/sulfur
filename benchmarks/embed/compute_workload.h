#ifndef SULFUR_BENCHMARKS_COMPUTE_WORKLOAD_H
#define SULFUR_BENCHMARKS_COMPUTE_WORKLOAD_H

#ifdef __wasm__
#define COMPUTE_EXPORT(name) __attribute__((export_name(#name)))
#else
#define COMPUTE_EXPORT(name)
#endif

// Each workload returns a checksum, so the script can be compared with the native build.
COMPUTE_EXPORT(go_playouts) int go_playouts(int games);
COMPUTE_EXPORT(matrix_multiply) int matrix_multiply(int rounds);
COMPUTE_EXPORT(hash_bytes) int hash_bytes(int rounds);
COMPUTE_EXPORT(recursive_calls) int recursive_calls(int depth);

#endif
