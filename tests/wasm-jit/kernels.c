// Freestanding C for the compiled tier's suite (tests/wasm-jit/kernels.wast):
// function pointers, switch dispatch, doubles, 64-bit math. Rebuilt with
//   clang --target=wasm32 -O2 -nostdlib -Wl,--no-entry -Wl,--export-dynamic -o kernels.wasm kernels.c
//   python3 tools/wasm-binary-wast.py kernels.wasm kernels.wast hash=40=i32=0xab086e10 sorting=20=i32=0xa0277b7 matrix=40=i32=0x396d bytecode=300000=i64=0x3e813f195bfde3de
// The expected values are V8's (Node 26) for the same binary.
typedef unsigned int u32;
typedef unsigned long long u64;

static u32 rotr(u32 x, int n) { return (x >> n) | (x << (32 - n)); }

// A SHA-256-shaped compression loop over a buffer.
static u32 buffer[4096];
__attribute__((export_name("hash"))) u32 hash(int rounds)
{
    u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    for (int i = 0; i < 4096; ++i)
        buffer[i] = (u32)i * 2654435761u;
    for (int r = 0; r < rounds; ++r) {
        for (int block = 0; block < 4096; block += 16) {
            u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
            for (int t = 0; t < 16; ++t) {
                u32 s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                u32 ch = (e & f) ^ (~e & g);
                u32 t1 = k + s1 + ch + buffer[block + t] + 0x428a2f98u * (u32)t;
                u32 s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                u32 maj = (a & b) ^ (a & c) ^ (b & c);
                k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + s0 + maj;
            }
            h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
        }
    }
    return h[0] ^ h[3] ^ h[7];
}

// Sorting through a comparator (call_indirect).
static int keys[20000];
typedef int (*compare_fn)(int const*, int const*);
static int ascending(int const* a, int const* b) { return *a < *b ? -1 : *a > *b; }
static int descending(int const* a, int const* b) { return *b < *a ? -1 : *b > *a; }
static void sort(int* v, int n, compare_fn cmp)
{
    while (n > 1) {
        int pivot = v[n / 2], i = 0, j = n - 1;
        while (i <= j) {
            while (cmp(&v[i], &pivot) < 0) ++i;
            while (cmp(&v[j], &pivot) > 0) --j;
            if (i <= j) { int t = v[i]; v[i] = v[j]; v[j] = t; ++i; --j; }
        }
        if (j + 1 < n - i) { sort(v, j + 1, cmp); v += i; n -= i; }
        else { sort(v + i, n - i, cmp); n = j + 1; }
    }
}
static compare_fn volatile order[2] = { ascending, descending };
__attribute__((export_name("sorting"))) int sorting(int rounds)
{
    u32 seed = 12345;
    int check = 0;
    for (int r = 0; r < rounds; ++r) {
        for (int i = 0; i < 20000; ++i) { seed = seed * 1103515245u + 12345u; keys[i] = (int)(seed >> 8); }
        sort(keys, 20000, order[r & 1]);
        check += keys[0] ^ keys[19999] ^ keys[10000];
    }
    return check;
}

// Doubles: a matrix product.
static double ma[96 * 96], mb[96 * 96], mc[96 * 96];
__attribute__((export_name("matrix"))) int matrix(int rounds)
{
    for (int i = 0; i < 96 * 96; ++i) { ma[i] = (i % 17) * 0.25; mb[i] = (i % 13) * 0.5 - 1.0; }
    double sum = 0;
    for (int r = 0; r < rounds; ++r) {
        for (int i = 0; i < 96; ++i)
            for (int j = 0; j < 96; ++j) {
                double s = 0;
                for (int k = 0; k < 96; ++k) s += ma[i * 96 + k] * mb[k * 96 + j];
                mc[i * 96 + j] = s;
            }
        sum += mc[r % (96 * 96)];
    }
    return (int)sum;
}

// A bytecode loop (switch = br_table), 64-bit accumulators.
static unsigned char program[] = { 1, 2, 3, 4, 1, 5, 2, 6, 3, 7, 0 };
__attribute__((export_name("bytecode"))) u64 bytecode(int rounds)
{
    u64 acc = 1, x = 7;
    for (int r = 0; r < rounds; ++r) {
        for (int pc = 0;; ++pc) {
            switch (program[pc]) {
            case 0: goto done;
            case 1: acc = acc * 6364136223846793005ull + x; break;
            case 2: x ^= acc >> 17; break;
            case 3: acc += x / ((x & 15) + 1); break;
            case 4: x = (x << 3) | (x >> 61); break;
            case 5: acc ^= x % 1000003; break;
            case 6: x += (u64)(int)(acc & 0xffff) - 32768; break;
            case 7: acc = (acc >> 1) ^ (-(acc & 1) & 0xd800000000000000ull); break;
            }
        }
    done:;
    }
    return acc ^ x;
}
