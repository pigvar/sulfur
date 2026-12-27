#include "benchmarks/embed/compute_workload.h"

enum {
    BOARD_SIDE = 19,
    BOARD_STRIDE = BOARD_SIDE + 2,
    BOARD_CELLS = BOARD_STRIDE * BOARD_STRIDE,
    MOVES_PER_GAME = 300,
    MATRIX_SIDE = 48,
    HASHED_BYTES = 4096,
};

enum {EMPTY, BLACK, WHITE, EDGE};

static const int neighbors[] = {-1, 1, -BOARD_STRIDE, BOARD_STRIDE};
static unsigned char board[BOARD_CELLS];
static unsigned visited[BOARD_CELLS], visit;
static int group[BOARD_CELLS];

static unsigned next_random(unsigned *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

// Collects the group at a point and returns its size, or zero when it has a liberty.
static int surrounded_group(int start)
{
    const unsigned char color = board[start];
    int count = 1;
    ++visit;
    visited[start] = visit;
    group[0] = start;
    for (int i = 0; i < count; ++i) {
        for (int n = 0; n < 4; ++n) {
            const int point = group[i] + neighbors[n];
            if (board[point] == EMPTY) return 0;
            if (board[point] == color && visited[point] != visit) {
                visited[point] = visit;
                group[count++] = point;
            }
        }
    }
    return count;
}

static int play(int point, unsigned char color)
{
    const unsigned char opponent = color == BLACK ? WHITE : BLACK;
    int captured = 0;
    board[point] = color;
    for (int n = 0; n < 4; ++n) {
        if (board[point + neighbors[n]] != opponent) continue;
        const int count = surrounded_group(point + neighbors[n]);
        for (int i = 0; i < count; ++i) board[group[i]] = EMPTY;
        captured += count;
    }
    if (captured == 0 && surrounded_group(point) != 0) board[point] = EMPTY;
    return captured;
}

int go_playouts(int games)
{
    unsigned random = 2463534242U, checksum = 0;
    for (int game = 0; game < games; ++game) {
        for (int y = 0; y < BOARD_STRIDE; ++y) {
            for (int x = 0; x < BOARD_STRIDE; ++x) {
                const int inside = x > 0 && y > 0 && x <= BOARD_SIDE && y <= BOARD_SIDE;
                board[y * BOARD_STRIDE + x] = inside ? EMPTY : EDGE;
            }
        }
        for (int move = 0; move < MOVES_PER_GAME; ++move) {
            const unsigned choice = next_random(&random) % (BOARD_SIDE * BOARD_SIDE);
            const int point = (int)((choice / BOARD_SIDE + 1) * BOARD_STRIDE + choice % BOARD_SIDE + 1);
            if (board[point] == EMPTY) checksum += (unsigned)play(point, move % 2 == 0 ? BLACK : WHITE);
        }
        for (int i = 0; i < BOARD_CELLS; ++i) checksum = checksum * 31U + board[i];
    }
    return (int)checksum;
}

int matrix_multiply(int rounds)
{
    static float left[MATRIX_SIDE][MATRIX_SIDE], right[MATRIX_SIDE][MATRIX_SIDE], product[MATRIX_SIDE][MATRIX_SIDE];
    for (int y = 0; y < MATRIX_SIDE; ++y) {
        for (int x = 0; x < MATRIX_SIDE; ++x) {
            left[y][x] = (float)((y * 7 + x * 3) % 11) * 0.25f;
            right[y][x] = (float)((y * 5 + x * 13) % 17) * 0.125f;
        }
    }
    float trace = 0;
    for (int round = 0; round < rounds; ++round) {
        for (int y = 0; y < MATRIX_SIDE; ++y) {
            for (int x = 0; x < MATRIX_SIDE; ++x) {
                float sum = 0;
                for (int i = 0; i < MATRIX_SIDE; ++i) sum += left[y][i] * right[i][x];
                product[y][x] = sum;
            }
        }
        trace = 0;
        for (int i = 0; i < MATRIX_SIDE; ++i) trace += product[i][i];
        left[round % MATRIX_SIDE][0] = trace / 4096.0f;
    }
    return (int)trace;
}

int hash_bytes(int rounds)
{
    static unsigned char bytes[HASHED_BYTES];
    unsigned long long hash = 14695981039346656037ULL;
    for (int i = 0; i < HASHED_BYTES; ++i) bytes[i] = (unsigned char)(i * 37 + 11);
    for (int round = 0; round < rounds; ++round) {
        for (int i = 0; i < HASHED_BYTES; ++i) {
            hash = (hash ^ bytes[i]) * 1099511628211ULL;
        }
        bytes[round % HASHED_BYTES] ^= (unsigned char)hash;
    }
    return (int)(hash ^ hash >> 32);
}

int recursive_calls(int depth)
{
    return depth < 2 ? depth : recursive_calls(depth - 1) + recursive_calls(depth - 2);
}
