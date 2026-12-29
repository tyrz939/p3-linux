/*
 * p3sysbench: Bare-metal hardware characterization suite for
 * Pentium III-S (Tualatin) / ASUS TUSL2-C (Intel 815EP + ICH2) /
 * NVIDIA GeForce2 MX (NV11) / IDE-SATA SSD / PCI bus.
 *
 * Strictly zero SSE2 (MMX + SSE1 only).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#if defined(__i386__) || defined(__x86_64__)
#include <cpuid.h>
#include <xmmintrin.h>
#ifdef __MMX__
#include <mmintrin.h>
#endif
#endif

#include "nv11drm_uapi.h"

/* ------------------------------------------------------------------ timing */

static double g_cpu_ghz = 1.47;

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t rdtsc_now(void) {
#if defined(__i386__) || defined(__x86_64__)
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
#else
    return now_ns();
#endif
}

static inline uint64_t rdtsc_serial(void) {
#if defined(__i386__)
    uint32_t lo, hi;
    __asm__ __volatile__(
        "xorl %%eax, %%eax\n\t"
        "cpuid\n\t"
        "rdtsc\n\t"
        : "=a"(lo), "=d"(hi)
        :
        : "%ebx", "%ecx");
    return ((uint64_t)hi << 32) | lo;
#else
    return rdtsc_now();
#endif
}

static inline void compiler_barrier(void) {
    __asm__ __volatile__("" ::: "memory");
}

static volatile uint32_t g_sink_u32;
static volatile float g_sink_f32;
static volatile double g_sink_f64;

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void *alloc_aligned(size_t align, size_t size) {
    void *p = NULL;
    if (posix_memalign(&p, align, size) != 0) {
        fprintf(stderr, "posix_memalign(%zu, %zu) failed\n", align, size);
        exit(1);
    }
    return p;
}

/* ----------------------------------------------------------- 1. CPU / OS */

static void bench_cpu_basics(void) {
    printf("========================================================================\n");
    printf("1. CPU CORE, CLOCK, SYSCALL & TIMER OVERHEAD\n");
    printf("========================================================================\n");

#if defined(__i386__)
    unsigned int eax, ebx, ecx, edx;
    __cpuid(0, eax, ebx, ecx, edx);
    char vendor[13];
    memcpy(vendor + 0, &ebx, 4);
    memcpy(vendor + 4, &edx, 4);
    memcpy(vendor + 8, &ecx, 4);
    vendor[12] = 0;
    unsigned int max_leaf = eax;
    __cpuid(1, eax, ebx, ecx, edx);
    unsigned int stepping = eax & 0xf;
    unsigned int model = (eax >> 4) & 0xf;
    unsigned int family = (eax >> 8) & 0xf;
    printf("CPUID vendor: %s  max_leaf=%u  family=%u model=%u stepping=%u (sig 0x%08x)\n",
           vendor, max_leaf, family, model, stepping, eax);
    printf("CPUID features edx=0x%08x (FPU=%d TSC=%d CMOV=%d MTRR=%d MMX=%d FXSR=%d SSE=%d SSE2=%d)\n",
           edx, !!(edx & (1u << 0)), !!(edx & (1u << 4)), !!(edx & (1u << 15)),
           !!(edx & (1u << 12)), !!(edx & (1u << 23)), !!(edx & (1u << 24)),
           !!(edx & (1u << 25)), !!(edx & (1u << 26)));
#endif

    /* Calibrate TSC over 250 ms */
    uint64_t t0 = now_ns();
    uint64_t c0 = rdtsc_now();
    struct timespec slp = {0, 250000000};
    nanosleep(&slp, NULL);
    uint64_t c1 = rdtsc_now();
    uint64_t t1 = now_ns();
    g_cpu_ghz = (double)(c1 - c0) / (double)(t1 - t0);
    printf("Calibrated TSC: %.3f MHz (%.6f GHz)\n", g_cpu_ghz * 1000.0, g_cpu_ghz);

    /* rdtsc latency */
    const int N = 200000;
    uint64_t s = rdtsc_serial();
    uint64_t acc = 0;
    for (int i = 0; i < N; i++) acc += rdtsc_now();
    uint64_t e = rdtsc_serial();
    g_sink_u32 = (uint32_t)acc;
    printf("rdtsc back-to-back:        %6.1f cycles  (%6.1f ns)\n",
           (double)(e - s) / N, (double)(e - s) / N / g_cpu_ghz);

    /* clock_gettime(CLOCK_MONOTONIC) */
    s = rdtsc_serial();
    uint64_t ns_acc = 0;
    for (int i = 0; i < N; i++) ns_acc += now_ns();
    e = rdtsc_serial();
    g_sink_u32 = (uint32_t)ns_acc;
    printf("clock_gettime(MONOTONIC):  %6.1f cycles  (%6.1f ns)\n",
           (double)(e - s) / N, (double)(e - s) / N / g_cpu_ghz);

    /* getpid syscall (bypass glibc/musl caching via raw syscall if needed; musl doesn't cache) */
    s = rdtsc_serial();
    uint32_t pid_acc = 0;
    for (int i = 0; i < N; i++) pid_acc += (uint32_t)getpid();
    e = rdtsc_serial();
    g_sink_u32 = pid_acc;
    printf("getpid() syscall:          %6.1f cycles  (%6.1f ns)\n",
           (double)(e - s) / N, (double)(e - s) / N / g_cpu_ghz);
    printf("\n");
}

/* ----------------------------------------------------- 2. Cache & Latency */

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static double chase_latency_cycles(size_t bytes, int within_page_only, int steps) {
    const size_t stride = 32; /* Tualatin cache line size = 32 B */
    size_t count = bytes / stride;
    if (count < 16) count = 16;

    uint32_t *buf = alloc_aligned(4096, count * stride);
    uint32_t *perm = malloc(count * sizeof(uint32_t));
    if (!perm) exit(1);

    uint32_t rng = 0x12345678u ^ (uint32_t)bytes;
    if (within_page_only) {
        /* Permute cache lines within each 4KB page (128 lines/page), link pages sequentially
           with random intra-page jumps so we measure pure cache latency without dTLB thrashing. */
        size_t lines_per_page = 4096 / stride;
        size_t pages = (count + lines_per_page - 1) / lines_per_page;
        uint32_t *page_order = malloc(pages * sizeof(uint32_t));
        for (size_t p = 0; p < pages; p++) page_order[p] = (uint32_t)p;
        for (size_t p = pages - 1; p > 0; p--) {
            size_t j = xorshift32(&rng) % (p + 1);
            uint32_t t = page_order[p]; page_order[p] = page_order[j]; page_order[j] = t;
        }
        size_t out = 0;
        for (size_t pi = 0; pi < pages; pi++) {
            size_t base = page_order[pi] * lines_per_page;
            size_t n = (base + lines_per_page <= count) ? lines_per_page : (count - base);
            uint32_t tmp[128];
            for (size_t i = 0; i < n; i++) tmp[i] = (uint32_t)(base + i);
            for (size_t i = n - 1; i > 0; i--) {
                size_t j = xorshift32(&rng) % (i + 1);
                uint32_t t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t;
            }
            for (size_t i = 0; i < n; i++) perm[out++] = tmp[i];
        }
        free(page_order);
    } else {
        /* Global Sattolo / Fisher-Yates random cycle across ALL pages (exposes dTLB!) */
        for (size_t i = 0; i < count; i++) perm[i] = (uint32_t)i;
        for (size_t i = count - 1; i > 0; i--) {
            size_t j = xorshift32(&rng) % (i + 1);
            uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
        }
    }

    for (size_t i = 0; i < count; i++) {
        uint32_t cur = perm[i];
        uint32_t nxt = perm[(i + 1) % count];
        buf[cur * (stride / 4)] = nxt * (uint32_t)(stride / 4);
    }
    free(perm);

    /* Warmup */
    uint32_t idx = 0;
    for (int i = 0; i < (int)(count * 2) && i < 200000; i++) idx = buf[idx];

    /* Unrolled 8x pointer chase */
    int outer = steps / 8;
    uint64_t c0 = rdtsc_serial();
    for (int i = 0; i < outer; i++) {
        idx = buf[idx]; idx = buf[idx]; idx = buf[idx]; idx = buf[idx];
        idx = buf[idx]; idx = buf[idx]; idx = buf[idx]; idx = buf[idx];
    }
    uint64_t c1 = rdtsc_serial();
    g_sink_u32 = idx;
    free(buf);
    return (double)(c1 - c0) / (double)(outer * 8);
}

static void bench_cache_latency(void) {
    printf("========================================================================\n");
    printf("2. CACHE & MEMORY LATENCY LADDER (32B line pointer-chase, 4KB -> 32MB)\n");
    printf("========================================================================\n");
    printf("  Size        Pure-Cache (cyc / ns)     Global-Rand+dTLB (cyc / ns)   dTLB delta\n");
    printf("  ----------  ------------------------  ----------------------------  ----------\n");
    const size_t sizes[] = {
        4*1024, 8*1024, 12*1024, 16*1024, 24*1024, 32*1024,
        64*1024, 128*1024, 256*1024, 384*1024, 480*1024, 512*1024,
        768*1024, 1024*1024, 2*1024*1024, 4*1024*1024, 16*1024*1024, 32*1024*1024
    };
    for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
        size_t sz = sizes[i];
        int steps = (sz <= 512*1024) ? 2000000 : (sz <= 4*1024*1024 ? 500000 : 200000);
        double c_pure = chase_latency_cycles(sz, 1, steps);
        double c_glob = chase_latency_cycles(sz, 0, steps);
        if (sz < 1024*1024)
            printf("  %6zu KB   %6.2f cyc (%6.2f ns)   %6.2f cyc (%6.2f ns)         %+6.2f cyc\n",
                   sz/1024, c_pure, c_pure/g_cpu_ghz, c_glob, c_glob/g_cpu_ghz, c_glob - c_pure);
        else
            printf("  %6zu MB   %6.2f cyc (%6.2f ns)   %6.2f cyc (%6.2f ns)         %+6.2f cyc\n",
                   sz/(1024*1024), c_pure, c_pure/g_cpu_ghz, c_glob, c_glob/g_cpu_ghz, c_glob - c_pure);
    }
    printf("\n");
}

/* ----------------------------------------------------- 3. Copy & Bandwidth */

static void copy_scalar(void *dst, const void *src, size_t bytes) {
    uint32_t *d = dst;
    const uint32_t *s = src;
    size_t n = bytes / 4;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

#if defined(__i386__) && defined(__MMX__)
static void copy_mmx_movq(void *dst, const void *src, size_t bytes) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    size_t n = bytes / 32;
    for (size_t i = 0; i < n; i++) {
        __asm__ __volatile__(
            "movq 0(%1), %%mm0\n\t"
            "movq 8(%1), %%mm1\n\t"
            "movq 16(%1), %%mm2\n\t"
            "movq 24(%1), %%mm3\n\t"
            "movq %%mm0, 0(%0)\n\t"
            "movq %%mm1, 8(%0)\n\t"
            "movq %%mm2, 16(%0)\n\t"
            "movq %%mm3, 24(%0)\n\t"
            :
            : "r"(d), "r"(s)
            : "memory");
        d += 32; s += 32;
    }
    __asm__ __volatile__("emms" ::: "memory");
}

static void copy_mmx_movntq(void *dst, const void *src, size_t bytes) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    size_t n = bytes / 32;
    for (size_t i = 0; i < n; i++) {
        __asm__ __volatile__(
            "prefetchnta 128(%1)\n\t"
            "movq 0(%1), %%mm0\n\t"
            "movq 8(%1), %%mm1\n\t"
            "movq 16(%1), %%mm2\n\t"
            "movq 24(%1), %%mm3\n\t"
            "movntq %%mm0, 0(%0)\n\t"
            "movntq %%mm1, 8(%0)\n\t"
            "movntq %%mm2, 16(%0)\n\t"
            "movntq %%mm3, 24(%0)\n\t"
            :
            : "r"(d), "r"(s)
            : "memory");
        d += 32; s += 32;
    }
    __asm__ __volatile__("sfence\n\temms" ::: "memory");
}
#endif

#if defined(__SSE__)
static void copy_sse_movaps(void *dst, const void *src, size_t bytes) {
    float *d = dst;
    const float *s = src;
    size_t n = bytes / 64;
    for (size_t i = 0; i < n; i++) {
        __m128 a = _mm_load_ps(s + 0);
        __m128 b = _mm_load_ps(s + 4);
        __m128 c = _mm_load_ps(s + 8);
        __m128 e = _mm_load_ps(s + 12);
        _mm_store_ps(d + 0, a);
        _mm_store_ps(d + 4, b);
        _mm_store_ps(d + 8, c);
        _mm_store_ps(d + 12, e);
        d += 16; s += 16;
    }
}

static void copy_sse_movntps(void *dst, const void *src, size_t bytes) {
    float *d = dst;
    const float *s = src;
    size_t n = bytes / 64;
    for (size_t i = 0; i < n; i++) {
        _mm_prefetch((const char *)(s + 64), _MM_HINT_NTA);
        _mm_prefetch((const char *)(s + 72), _MM_HINT_NTA);
        __m128 a = _mm_load_ps(s + 0);
        __m128 b = _mm_load_ps(s + 4);
        __m128 c = _mm_load_ps(s + 8);
        __m128 e = _mm_load_ps(s + 12);
        _mm_stream_ps(d + 0, a);
        _mm_stream_ps(d + 4, b);
        _mm_stream_ps(d + 8, c);
        _mm_stream_ps(d + 12, e);
        d += 16; s += 16;
    }
    _mm_sfence();
}

static float read_sse(const void *src, size_t bytes, int use_prefetch) {
    const float *s = src;
    size_t n = bytes / 64;
    __m128 acc0 = _mm_setzero_ps(), acc1 = _mm_setzero_ps();
    if (use_prefetch) {
        for (size_t i = 0; i < n; i++) {
            _mm_prefetch((const char *)(s + 64), _MM_HINT_NTA);
            _mm_prefetch((const char *)(s + 72), _MM_HINT_NTA);
            acc0 = _mm_add_ps(acc0, _mm_load_ps(s + 0));
            acc1 = _mm_add_ps(acc1, _mm_load_ps(s + 4));
            acc0 = _mm_add_ps(acc0, _mm_load_ps(s + 8));
            acc1 = _mm_add_ps(acc1, _mm_load_ps(s + 12));
            s += 16;
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            acc0 = _mm_add_ps(acc0, _mm_load_ps(s + 0));
            acc1 = _mm_add_ps(acc1, _mm_load_ps(s + 4));
            acc0 = _mm_add_ps(acc0, _mm_load_ps(s + 8));
            acc1 = _mm_add_ps(acc1, _mm_load_ps(s + 12));
            s += 16;
        }
    }
    acc0 = _mm_add_ps(acc0, acc1);
    float out[4];
    _mm_storeu_ps(out, acc0);
    return out[0] + out[1] + out[2] + out[3];
}

static void write_sse(void *dst, size_t bytes, int nt) {
    float *d = dst;
    size_t n = bytes / 64;
    __m128 v = _mm_set1_ps(1.25f);
    if (nt) {
        for (size_t i = 0; i < n; i++) {
            _mm_stream_ps(d + 0, v);
            _mm_stream_ps(d + 4, v);
            _mm_stream_ps(d + 8, v);
            _mm_stream_ps(d + 12, v);
            d += 16;
        }
        _mm_sfence();
    } else {
        for (size_t i = 0; i < n; i++) {
            _mm_store_ps(d + 0, v);
            _mm_store_ps(d + 4, v);
            _mm_store_ps(d + 8, v);
            _mm_store_ps(d + 12, v);
            d += 16;
        }
        compiler_barrier();
    }
}
#endif

static void bench_bandwidth_tier(const char *label, size_t bytes, int iters) {
    void *a = alloc_aligned(4096, bytes);
    void *b = alloc_aligned(4096, bytes);
    void *c = alloc_aligned(4096, bytes);
    memset(a, 0x3f, bytes);
    memset(b, 0x40, bytes);
    memset(c, 0x41, bytes);
    float *fa = a, *fb = b, *fc = c;
    for (size_t i = 0; i < bytes / 4; i++) { fa[i] = 1.0f; fb[i] = 2.0f; fc[i] = 0.5f; }

    printf("--- %s (%zu KB, %d iters) ---\n", label, bytes / 1024, iters);
    double total_mb = (double)bytes * (double)iters / (1024.0 * 1024.0);
    uint64_t t0, t1;

    /* Read SSE */
#ifdef __SSE__
    t0 = now_ns();
    float sum = 0;
    for (int i = 0; i < iters; i++) sum += read_sse(b, bytes, 0);
    t1 = now_ns();
    g_sink_f32 = sum;
    printf("  Read  SSE1 movaps:               %8.1f MB/s\n", total_mb / ((t1 - t0) * 1e-9));

    t0 = now_ns();
    sum = 0;
    for (int i = 0; i < iters; i++) sum += read_sse(b, bytes, 1);
    t1 = now_ns();
    g_sink_f32 = sum;
    printf("  Read  SSE1 + prefetchnta:        %8.1f MB/s\n", total_mb / ((t1 - t0) * 1e-9));

    t0 = now_ns();
    for (int i = 0; i < iters; i++) write_sse(a, bytes, 0);
    t1 = now_ns();
    printf("  Write SSE1 movaps (WB):          %8.1f MB/s\n", total_mb / ((t1 - t0) * 1e-9));

    t0 = now_ns();
    for (int i = 0; i < iters; i++) write_sse(a, bytes, 1);
    t1 = now_ns();
    printf("  Write SSE1 movntps (NT):         %8.1f MB/s\n", total_mb / ((t1 - t0) * 1e-9));
#endif

    /* Copies: report payload MB/s (1x) and bus traffic (2x = R+W) */
    t0 = now_ns();
    for (int i = 0; i < iters; i++) { memcpy(a, b, bytes); compiler_barrier(); }
    t1 = now_ns();
    double mbps = total_mb / ((t1 - t0) * 1e-9);
    printf("  Copy  musl memcpy:               %8.1f MB/s  (R+W: %7.1f MB/s)\n", mbps, mbps * 2.0);

    t0 = now_ns();
    for (int i = 0; i < iters; i++) { copy_scalar(a, b, bytes); compiler_barrier(); }
    t1 = now_ns();
    mbps = total_mb / ((t1 - t0) * 1e-9);
    printf("  Copy  scalar u32:                %8.1f MB/s  (R+W: %7.1f MB/s)\n", mbps, mbps * 2.0);

#if defined(__i386__) && defined(__MMX__)
    t0 = now_ns();
    for (int i = 0; i < iters; i++) { copy_mmx_movq(a, b, bytes); compiler_barrier(); }
    t1 = now_ns();
    mbps = total_mb / ((t1 - t0) * 1e-9);
    printf("  Copy  MMX movq:                  %8.1f MB/s  (R+W: %7.1f MB/s)\n", mbps, mbps * 2.0);

    t0 = now_ns();
    for (int i = 0; i < iters; i++) { copy_mmx_movntq(a, b, bytes); compiler_barrier(); }
    t1 = now_ns();
    mbps = total_mb / ((t1 - t0) * 1e-9);
    printf("  Copy  MMX prefetchnta+movntq:    %8.1f MB/s  (R+W: %7.1f MB/s)\n", mbps, mbps * 2.0);
#endif

#ifdef __SSE__
    t0 = now_ns();
    for (int i = 0; i < iters; i++) { copy_sse_movaps(a, b, bytes); compiler_barrier(); }
    t1 = now_ns();
    mbps = total_mb / ((t1 - t0) * 1e-9);
    printf("  Copy  SSE1 movaps:               %8.1f MB/s  (R+W: %7.1f MB/s)\n", mbps, mbps * 2.0);

    t0 = now_ns();
    for (int i = 0; i < iters; i++) { copy_sse_movntps(a, b, bytes); compiler_barrier(); }
    t1 = now_ns();
    mbps = total_mb / ((t1 - t0) * 1e-9);
    printf("  Copy  SSE1 prefetchnta+movntps:  %8.1f MB/s  (R+W: %7.1f MB/s)\n", mbps, mbps * 2.0);

    /* STREAM Triad: a[i] = b[i] + s * c[i] (3 arrays = 3x bytes traffic) */
    size_t nf = bytes / 4;
    __m128 sv = _mm_set1_ps(1.37f);
    t0 = now_ns();
    for (int it = 0; it < iters; it++) {
        for (size_t i = 0; i < nf; i += 4) {
            __m128 r = _mm_add_ps(_mm_load_ps(fb + i), _mm_mul_ps(sv, _mm_load_ps(fc + i)));
            _mm_store_ps(fa + i, r);
        }
        compiler_barrier();
    }
    t1 = now_ns();
    printf("  STREAM Triad SSE1 (WB, 3x):      %8.1f MB/s\n", (3.0 * total_mb) / ((t1 - t0) * 1e-9));

    t0 = now_ns();
    for (int it = 0; it < iters; it++) {
        for (size_t i = 0; i < nf; i += 4) {
            __m128 r = _mm_add_ps(_mm_load_ps(fb + i), _mm_mul_ps(sv, _mm_load_ps(fc + i)));
            _mm_stream_ps(fa + i, r);
        }
        _mm_sfence();
        compiler_barrier();
    }
    t1 = now_ns();
    printf("  STREAM Triad SSE1 (NT, 3x):      %8.1f MB/s\n", (3.0 * total_mb) / ((t1 - t0) * 1e-9));
#endif

    free(a); free(b); free(c);
}

static void bench_bandwidth_and_prefetcher(void) {
    printf("========================================================================\n");
    printf("3. BANDWIDTH MATRIX & TUALATIN HARDWARE PREFETCHER (DPL) STRIDE STUDY\n");
    printf("========================================================================\n");
    bench_bandwidth_tier("L1d resident", 8 * 1024, 20000);
    bench_bandwidth_tier("L2  resident", 128 * 1024, 1500);
    bench_bandwidth_tier("PC140 SDRAM ", 16 * 1024 * 1024, 12);

    /* Stride study on 16 MB SDRAM: forward vs backward */
    const size_t sz = 16 * 1024 * 1024;
    uint32_t *arr = alloc_aligned(4096, sz);
    memset(arr, 1, sz);
    size_t n = sz / 4;
    printf("--- Tualatin DPL Prefetcher Stride Study (16 MB SDRAM, u32 reads) ---\n");
    printf("  Stride (B)   Forward MB/s (eff)   Forward cyc/load   Backward MB/s (eff)   Backward cyc/load\n");
    const size_t strides[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 1024};
    for (size_t si = 0; si < sizeof(strides)/sizeof(strides[0]); si++) {
        size_t st = strides[si]; /* in u32s */
        size_t loads_per_pass = n / st;
        int passes = (int)(4000000 / loads_per_pass);
        if (passes < 4) passes = 4;
        if (passes > 200) passes = 200;

        uint32_t acc = 0;
        uint64_t c0 = rdtsc_serial();
        for (int p = 0; p < passes; p++) {
            for (size_t i = 0; i < n; i += st) acc += arr[i];
        }
        uint64_t c1 = rdtsc_serial();
        g_sink_u32 = acc;
        double cyc_fwd = (double)(c1 - c0) / ((double)passes * loads_per_pass);
        /* Effective cache-line bytes fetched per load: min(st*4, 32) vs raw 4B */
        double line_bytes = (st * 4 >= 32) ? 32.0 : (double)(st * 4);
        double mb_fwd = (line_bytes * (double)passes * loads_per_pass / (1024.0 * 1024.0)) /
                        ((double)(c1 - c0) / (g_cpu_ghz * 1e9));

        acc = 0;
        c0 = rdtsc_serial();
        for (int p = 0; p < passes; p++) {
            for (size_t i = (n - 1) & ~(st - 1); ; i -= st) {
                acc += arr[i];
                if (i < st) break;
            }
        }
        c1 = rdtsc_serial();
        g_sink_u32 = acc;
        double cyc_bwd = (double)(c1 - c0) / ((double)passes * loads_per_pass);
        double mb_bwd = (line_bytes * (double)passes * loads_per_pass / (1024.0 * 1024.0)) /
                        ((double)(c1 - c0) / (g_cpu_ghz * 1e9));

        printf("  %6zu B     %8.1f MB/s        %6.2f cyc         %8.1f MB/s         %6.2f cyc\n",
               st * 4, mb_fwd, cyc_fwd, mb_bwd, cyc_bwd);
    }
    free(arr);
    printf("\n");
}

/* ------------------------------------------- 4. CPU Execution, SIMD, Traps */

static inline float fast_sin_cycles(float p) {
    p -= floorf(p);
    float x = (p < 0.25f) ? p : (p < 0.75f ? 0.5f - p : p - 1.0f);
    x *= 6.28318530718f;
    float x2 = x * x;
    return x * (1.0f + x2 * (-0.16666667f + x2 * (0.008333333f + x2 * (-0.0001984127f))));
}

static void bench_execution_and_traps(void) {
    printf("========================================================================\n");
    printf("4. EXECUTION UNITS, x87 vs SSE1 vs MMX, BRANCHES, ALIGNMENT & DENORMALS\n");
    printf("========================================================================\n");
    const int N = 2000000;
    uint64_t c0, c1;

#if defined(__i386__) && defined(__SSE__)
    /* SSE1 scalar latency vs throughput */
    {
        float a = 1.0001f, b = 1.0002f, c = 1.0003f, d = 1.0004f;
        float k = 0.999999f;
        c0 = rdtsc_serial();
        for (int i = 0; i < N; i++) {
            __asm__ __volatile__("addss %1, %0" : "+x"(a) : "x"(k));
        }
        c1 = rdtsc_serial();
        g_sink_f32 = a;
        printf("  SSE1 addss latency:              %6.2f cyc/op\n", (double)(c1 - c0) / N);

        c0 = rdtsc_serial();
        for (int i = 0; i < N; i++) {
            __asm__ __volatile__("mulss %1, %0" : "+x"(a) : "x"(k));
        }
        c1 = rdtsc_serial();
        g_sink_f32 = a;
        printf("  SSE1 mulss latency:              %6.2f cyc/op\n", (double)(c1 - c0) / N);

        c0 = rdtsc_serial();
        for (int i = 0; i < N / 4; i++) {
            __asm__ __volatile__(
                "mulss %4, %0\n\tmulss %4, %1\n\tmulss %4, %2\n\tmulss %4, %3\n\t"
                : "+x"(a), "+x"(b), "+x"(c), "+x"(d) : "x"(k));
        }
        c1 = rdtsc_serial();
        g_sink_f32 = a + b + c + d;
        printf("  SSE1 mulss throughput (4-way):   %6.2f cyc/op\n", (double)(c1 - c0) / N);

        c0 = rdtsc_serial();
        for (int i = 0; i < N / 10; i++) {
            __asm__ __volatile__("divss %1, %0" : "+x"(a) : "x"(k));
        }
        c1 = rdtsc_serial();
        g_sink_f32 = a;
        printf("  SSE1 divss latency:              %6.2f cyc/op\n", (double)(c1 - c0) / (N / 10));

        a = 1.5f;
        c0 = rdtsc_serial();
        for (int i = 0; i < N / 10; i++) {
            __asm__ __volatile__("sqrtss %0, %0" : "+x"(a));
        }
        c1 = rdtsc_serial();
        g_sink_f32 = a;
        printf("  SSE1 sqrtss latency:             %6.2f cyc/op\n", (double)(c1 - c0) / (N / 10));

        a = 1.5f;
        c0 = rdtsc_serial();
        for (int i = 0; i < N; i++) {
            __asm__ __volatile__("rsqrtss %0, %0" : "+x"(a));
        }
        c1 = rdtsc_serial();
        g_sink_f32 = a;
        printf("  SSE1 rsqrtss latency:            %6.2f cyc/op\n", (double)(c1 - c0) / N);

        /* SSE1 4-wide packed */
        __m128 va = _mm_set1_ps(1.0001f), vb = _mm_set1_ps(1.0002f), vk = _mm_set1_ps(0.99999f);
        c0 = rdtsc_serial();
        for (int i = 0; i < N; i++) {
            va = _mm_add_ps(va, vk);
            vb = _mm_mul_ps(vb, vk);
        }
        c1 = rdtsc_serial();
        float o[4]; _mm_storeu_ps(o, _mm_add_ps(va, vb)); g_sink_f32 = o[0];
        printf("  SSE1 addps+mulps (8 floats):     %6.2f cyc/pair (%.2f FLOP/cyc)\n",
               (double)(c1 - c0) / N, 8.0 / ((double)(c1 - c0) / N));

        va = _mm_set1_ps(1.5f);
        c0 = rdtsc_serial();
        for (int i = 0; i < N / 10; i++) va = _mm_div_ps(va, vk);
        c1 = rdtsc_serial();
        _mm_storeu_ps(o, va); g_sink_f32 = o[0];
        printf("  SSE1 divps (4 floats):           %6.2f cyc/vec  (%.2f cyc/float)\n",
               (double)(c1 - c0) / (N / 10), (double)(c1 - c0) / (N / 10) / 4.0);

        va = _mm_set1_ps(1.5f);
        c0 = rdtsc_serial();
        for (int i = 0; i < N / 10; i++) va = _mm_sqrt_ps(va);
        c1 = rdtsc_serial();
        _mm_storeu_ps(o, va); g_sink_f32 = o[0];
        printf("  SSE1 sqrtps (4 floats):          %6.2f cyc/vec  (%.2f cyc/float)\n",
               (double)(c1 - c0) / (N / 10), (double)(c1 - c0) / (N / 10) / 4.0);

        va = _mm_set1_ps(1.5f);
        c0 = rdtsc_serial();
        for (int i = 0; i < N / 2; i++) va = _mm_rsqrt_ps(va);
        c1 = rdtsc_serial();
        _mm_storeu_ps(o, va); g_sink_f32 = o[0];
        printf("  SSE1 rsqrtps (4 floats):         %6.2f cyc/vec  (%.2f cyc/float)\n",
               (double)(c1 - c0) / (N / 2), (double)(c1 - c0) / (N / 2) / 4.0);
    }

    /* x87 comparison */
    {
        double xd = 1.0001, xk = 0.999999;
        c0 = rdtsc_serial();
        for (int i = 0; i < N; i++) {
            __asm__ __volatile__("fldl %0; fmull %1; fstpl %0" : "+m"(xd) : "m"(xk));
        }
        c1 = rdtsc_serial();
        g_sink_f64 = xd;
        printf("  x87  fmul (mem roundtrip):       %6.2f cyc/op\n", (double)(c1 - c0) / N);

        int cnt = N;
        c0 = rdtsc_serial();
        __asm__ __volatile__(
            "fldl %0\n\t"
            "fldl %2\n\t"
            "1:\n\t"
            "fmul %%st(0), %%st(1)\n\t"
            "decl %1\n\t"
            "jnz 1b\n\t"
            "fstp %%st(0)\n\t"
            "fstpl %0\n\t"
            : "+m"(xd), "+r"(cnt) : "m"(xk) : "cc", "st", "st(1)");
        c1 = rdtsc_serial();
        g_sink_f64 = xd;
        printf("  x87  fmul (reg-reg latency):     %6.2f cyc/op\n", (double)(c1 - c0) / N);

        xd = 1.234;
        cnt = N / 20;
        c0 = rdtsc_serial();
        __asm__ __volatile__(
            "fldl %0\n\t"
            "1:\n\t"
            "fsin\n\t"
            "decl %1\n\t"
            "jnz 1b\n\t"
            "fstpl %0\n\t"
            : "+m"(xd), "+r"(cnt) : : "cc", "st");
        c1 = rdtsc_serial();
        g_sink_f64 = xd;
        printf("  x87  fsin latency:               %6.2f cyc/op\n", (double)(c1 - c0) / (N / 20));
    }

    /* MMX & emms cost */
#ifdef __MMX__
    {
        int cnt = N;
        c0 = rdtsc_serial();
        __asm__ __volatile__(
            "pxor %%mm0, %%mm0\n\t"
            "pxor %%mm1, %%mm1\n\t"
            "1:\n\t"
            "pmaddwd %%mm1, %%mm0\n\t"
            "paddw %%mm1, %%mm0\n\t"
            "decl %0\n\t"
            "jnz 1b\n\t"
            "emms\n\t"
            : "+r"(cnt) : : "cc", "mm0", "mm1");
        c1 = rdtsc_serial();
        printf("  MMX  pmaddwd+paddw pair:         %6.2f cyc/pair\n", (double)(c1 - c0) / N);

        c0 = rdtsc_serial();
        for (int i = 0; i < N / 10; i++) {
            __asm__ __volatile__("emms" ::: "memory");
        }
        c1 = rdtsc_serial();
        printf("  MMX  emms cost:                  %6.2f cyc/op\n", (double)(c1 - c0) / (N / 10));
    }
#endif
#endif

    /* Transcendentals: musl libm vs fast poly */
    {
        float x = 0.37f, acc = 0;
        const int TN = 400000;
        c0 = rdtsc_serial();
        for (int i = 0; i < TN; i++) { acc += sinf(x); x += 0.001f; }
        c1 = rdtsc_serial(); g_sink_f32 = acc;
        printf("  libm sinf():                     %6.2f cyc/op\n", (double)(c1 - c0) / TN);

        x = 0.37f; acc = 0;
        c0 = rdtsc_serial();
        for (int i = 0; i < TN; i++) { acc += fast_sin_cycles(x); x += 0.001f; }
        c1 = rdtsc_serial(); g_sink_f32 = acc;
        printf("  fast poly sin_cycles():          %6.2f cyc/op\n", (double)(c1 - c0) / TN);

        x = 0.37f; acc = 0;
        c0 = rdtsc_serial();
        for (int i = 0; i < TN; i++) { acc += tanf(x); x = (x > 1.2f) ? 0.1f : x + 0.001f; }
        c1 = rdtsc_serial(); g_sink_f32 = acc;
        printf("  libm tanf():                     %6.2f cyc/op\n", (double)(c1 - c0) / TN);

        x = 0.37f; acc = 0;
        c0 = rdtsc_serial();
        for (int i = 0; i < TN; i++) { acc += expf(x); x = (x > 2.0f) ? -2.0f : x + 0.001f; }
        c1 = rdtsc_serial(); g_sink_f32 = acc;
        printf("  libm expf():                     %6.2f cyc/op\n", (double)(c1 - c0) / TN);

        x = 1.37f; acc = 0;
        c0 = rdtsc_serial();
        for (int i = 0; i < TN; i++) { acc += powf(x, 1.7f); x = (x > 3.0f) ? 0.5f : x + 0.001f; }
        c1 = rdtsc_serial(); g_sink_f32 = acc;
        printf("  libm powf():                     %6.2f cyc/op\n", (double)(c1 - c0) / TN);
    }

    /* Integer division & Branch mispredict penalty */
    {
        uint32_t v = 123456789u, d = 73u;
        c0 = rdtsc_serial();
        for (int i = 0; i < N / 10; i++) { v = (v / d) + 987654321u; d = (d & 63u) + 7u; }
        c1 = rdtsc_serial(); g_sink_u32 = v;
        printf("  u32  division (div):             %6.2f cyc/op\n", (double)(c1 - c0) / (N / 10));

        const int BN = 1000000;
        uint8_t *bits = malloc(BN);
        uint32_t rng = 0xdeadbeef;
        for (int i = 0; i < BN; i++) bits[i] = (uint8_t)(xorshift32(&rng) & 1);
        uint32_t sum = 0;

        /* Predictable (all 1s) */
        memset(bits, 1, BN);
        c0 = rdtsc_serial();
        for (int i = 0; i < BN; i++) {
            if (bits[i]) sum += (uint32_t)i * 3u + 1u;
            else sum ^= (uint32_t)i;
            compiler_barrier();
        }
        c1 = rdtsc_serial(); g_sink_u32 = sum;
        double cyc_pred = (double)(c1 - c0) / BN;

        /* 50% random unpredictable */
        rng = 0xdeadbeef;
        for (int i = 0; i < BN; i++) bits[i] = (uint8_t)(xorshift32(&rng) & 1);
        sum = 0;
        c0 = rdtsc_serial();
        for (int i = 0; i < BN; i++) {
            if (bits[i]) sum += (uint32_t)i * 3u + 1u;
            else sum ^= (uint32_t)i;
            compiler_barrier();
        }
        c1 = rdtsc_serial(); g_sink_u32 = sum;
        double cyc_rand = (double)(c1 - c0) / BN;
        printf("  Branch predictable vs 50%% rand:  %6.2f vs %6.2f cyc (mispredict penalty ~%.1f cyc!)\n",
               cyc_pred, cyc_rand, (cyc_rand - cyc_pred) * 2.0);
        free(bits);
    }

    /* Alignment & cache-line split penalty (SSE1) */
#ifdef __SSE__
    {
        uint8_t *mem = alloc_aligned(4096, 4096);
        memset(mem, 0, 4096);
        for (int i = 0; i < 1024; i++) ((float *)mem)[i] = 1.0f;
        __m128 acc = _mm_setzero_ps();
        const int AN = 2000000;

        c0 = rdtsc_serial();
        for (int i = 0; i < AN; i++) {
            const float *p = (const float *)(mem + ((i & 63) * 32) + 0);
            __m128 v;
            __asm__ __volatile__("movaps (%1), %0" : "=x"(v) : "r"(p) : "memory");
            acc = _mm_add_ps(acc, v);
        }
        c1 = rdtsc_serial();
        float o[4]; _mm_storeu_ps(o, acc); g_sink_f32 = o[0];
        double c_al = (double)(c1 - c0) / AN;

        c0 = rdtsc_serial();
        for (int i = 0; i < AN; i++) {
            const float *p = (const float *)(mem + ((i & 63) * 32) + 4);
            __m128 v;
            __asm__ __volatile__("movups (%1), %0" : "=x"(v) : "r"(p) : "memory");
            acc = _mm_add_ps(acc, v);
        }
        c1 = rdtsc_serial();
        _mm_storeu_ps(o, acc); g_sink_f32 = o[0];
        double c_u4 = (double)(c1 - c0) / AN;

        c0 = rdtsc_serial();
        for (int i = 0; i < AN; i++) {
            const float *p = (const float *)(mem + ((i & 63) * 32) + 28);
            __m128 v;
            __asm__ __volatile__("movups (%1), %0" : "=x"(v) : "r"(p) : "memory");
            acc = _mm_add_ps(acc, v);
        }
        c1 = rdtsc_serial();
        _mm_storeu_ps(o, acc); g_sink_f32 = o[0];
        double c_split = (double)(c1 - c0) / AN;

        printf("  SSE1 load aligned(0) / unaligned(+4) / 32B-split(+28): %.2f / %.2f / %.2f cyc\n",
               c_al, c_u4, c_split);
        free(mem);
    }

    /* DENORMAL FLOATING-POINT TRAP (HUGE FOR AUDIO DSP!) */
    {
        const int DN = 400000;
        volatile float denorm = 1e-40f; /* subnormal float */
        volatile float normal = 1.0f;
        float k = 0.99f;

        /* SSE1 normal */
        unsigned int mxcsr_orig = _mm_getcsr();
        _mm_setcsr(mxcsr_orig & ~0x8000u); /* FTZ off */
        float v = normal;
        c0 = rdtsc_serial();
        for (int i = 0; i < DN; i++) {
            __asm__ __volatile__("mulss %1, %0" : "+x"(v) : "x"(k));
            v = normal;
        }
        c1 = rdtsc_serial(); g_sink_f32 = v;
        double c_norm = (double)(c1 - c0) / DN;

        /* SSE1 denormal FTZ OFF */
        v = denorm;
        c0 = rdtsc_serial();
        for (int i = 0; i < DN; i++) {
            v = denorm;
            __asm__ __volatile__("mulss %1, %0" : "+x"(v) : "x"(k));
        }
        c1 = rdtsc_serial(); g_sink_f32 = v;
        double c_den_off = (double)(c1 - c0) / DN;

        /* SSE1 denormal FTZ ON (MXCSR bit 15 = 0x8000; note P3 has FTZ, NO DAZ!) */
        _mm_setcsr(mxcsr_orig | 0x8000u);
        v = denorm;
        c0 = rdtsc_serial();
        for (int i = 0; i < DN; i++) {
            v = denorm;
            __asm__ __volatile__("mulss %1, %0" : "+x"(v) : "x"(k));
        }
        c1 = rdtsc_serial(); g_sink_f32 = v;
        double c_den_ftz = (double)(c1 - c0) / DN;

        /* SSE1 decay-to-zero loop (IIR tail) FTZ OFF vs FTZ ON */
        _mm_setcsr(mxcsr_orig & ~0x8000u);
        v = 1e-30f;
        c0 = rdtsc_serial();
        for (int i = 0; i < DN; i++) {
            __asm__ __volatile__("mulss %1, %0" : "+x"(v) : "x"(k));
        }
        c1 = rdtsc_serial(); g_sink_f32 = v;
        double c_iir_off = (double)(c1 - c0) / DN;

        _mm_setcsr(mxcsr_orig | 0x8000u);
        v = 1e-30f;
        c0 = rdtsc_serial();
        for (int i = 0; i < DN; i++) {
            __asm__ __volatile__("mulss %1, %0" : "+x"(v) : "x"(k));
        }
        c1 = rdtsc_serial(); g_sink_f32 = v;
        double c_iir_ftz = (double)(c1 - c0) / DN;

        _mm_setcsr(mxcsr_orig);
        printf("  DENORMAL TRAP SSE1 mulss:  normal=%.1f  subnormal-input(FTZ=0)=%.1f  subnormal-input(FTZ=1)=%.1f cyc\n",
               c_norm, c_den_off, c_den_ftz);
        printf("  DENORMAL IIR tail (v*=0.99 from 1e-30): FTZ=0 -> %.1f cyc/op  vs  FTZ=1 -> %.1f cyc/op (%.1fx speedup!)\n",
               c_iir_off, c_iir_ftz, c_iir_off / (c_iir_ftz > 0.1 ? c_iir_ftz : 0.1));
    }
#endif
    printf("\n");
}

/* ------------------------------------------- 5. Real Game & Audio Kernels */

static void bench_dev_kernels(void) {
    printf("========================================================================\n");
    printf("5. REAL GAME & AUDIO KERNELS (SCALAR vs SSE1 vs MMX)\n");
    printf("========================================================================\n");

    /* 5A. 4x4 Mat4 x Vec4 vertex transform (16384 verts in L2) */
    const int NV = 16384;
    float *vin = alloc_aligned(64, NV * 4 * sizeof(float));
    float *vout = alloc_aligned(64, NV * 4 * sizeof(float));
    float m[16] __attribute__((aligned(16))) = {
        0.9f, 0.1f, -0.2f, 0.0f,
        -0.1f, 0.95f, 0.15f, 0.0f,
        0.2f, -0.15f, 0.92f, 0.0f,
        1.5f, -2.3f, 4.1f, 1.0f
    };
    for (int i = 0; i < NV * 4; i++) vin[i] = (float)(i & 255) * 0.01f;

    const int ITERS = 200;
    uint64_t t0 = now_ns();
    for (int it = 0; it < ITERS; it++) {
        for (int i = 0; i < NV; i++) {
            float x = vin[4*i+0], y = vin[4*i+1], z = vin[4*i+2], w = vin[4*i+3];
            vout[4*i+0] = m[0]*x + m[4]*y + m[8]*z  + m[12]*w;
            vout[4*i+1] = m[1]*x + m[5]*y + m[9]*z  + m[13]*w;
            vout[4*i+2] = m[2]*x + m[6]*y + m[10]*z + m[14]*w;
            vout[4*i+3] = m[3]*x + m[7]*y + m[11]*z + m[15]*w;
        }
        compiler_barrier();
    }
    uint64_t t1 = now_ns();
    g_sink_f32 = vout[NV*4-1];
    double mv_scalar = ((double)NV * ITERS / 1e6) / ((t1 - t0) * 1e-9);

#ifdef __SSE__
    __m128 c0 = _mm_load_ps(m + 0), c1 = _mm_load_ps(m + 4),
           c2 = _mm_load_ps(m + 8), c3 = _mm_load_ps(m + 12);
    t0 = now_ns();
    for (int it = 0; it < ITERS; it++) {
        for (int i = 0; i < NV; i++) {
            __m128 v = _mm_load_ps(vin + 4*i);
            __m128 r = _mm_mul_ps(_mm_shuffle_ps(v, v, 0x00), c0);
            r = _mm_add_ps(r, _mm_mul_ps(_mm_shuffle_ps(v, v, 0x55), c1));
            r = _mm_add_ps(r, _mm_mul_ps(_mm_shuffle_ps(v, v, 0xaa), c2));
            r = _mm_add_ps(r, _mm_mul_ps(_mm_shuffle_ps(v, v, 0xff), c3));
            _mm_store_ps(vout + 4*i, r);
        }
        compiler_barrier();
    }
    t1 = now_ns();
    g_sink_f32 = vout[NV*4-1];
    double mv_sse = ((double)NV * ITERS / 1e6) / ((t1 - t0) * 1e-9);
    printf("  Mat4xVec4 (16K verts):    scalar = %6.2f Mv/s   SSE1 = %6.2f Mv/s (%.2fx)\n",
           mv_scalar, mv_sse, mv_sse / mv_scalar);

    /* 5B. Normalize 3D vectors (SoA 4-wide rsqrtps+NR vs scalar 1/sqrtf) */
    float *vx = alloc_aligned(64, NV * 4), *vy = alloc_aligned(64, NV * 4), *vz = alloc_aligned(64, NV * 4);
    float *ox = alloc_aligned(64, NV * 4), *oy = alloc_aligned(64, NV * 4), *oz = alloc_aligned(64, NV * 4);
    for (int i = 0; i < NV; i++) { vx[i] = 1.0f + (i & 31); vy[i] = 2.0f + (i & 15); vz[i] = 3.0f; }

    t0 = now_ns();
    for (int it = 0; it < ITERS; it++) {
        for (int i = 0; i < NV; i++) {
            float x = vx[i], y = vy[i], z = vz[i];
            float inv = 1.0f / sqrtf(x*x + y*y + z*z);
            ox[i] = x * inv; oy[i] = y * inv; oz[i] = z * inv;
        }
        compiler_barrier();
    }
    t1 = now_ns(); g_sink_f32 = ox[NV-1];
    double n_sc = ((double)NV * ITERS / 1e6) / ((t1 - t0) * 1e-9);

    __m128 half = _mm_set1_ps(0.5f), three = _mm_set1_ps(3.0f);
    t0 = now_ns();
    for (int it = 0; it < ITERS; it++) {
        for (int i = 0; i < NV; i += 4) {
            __m128 x = _mm_load_ps(vx + i), y = _mm_load_ps(vy + i), z = _mm_load_ps(vz + i);
            __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, x), _mm_mul_ps(y, y)), _mm_mul_ps(z, z));
            __m128 r = _mm_rsqrt_ps(d2);
            /* 1 Newton-Raphson step -> ~23-bit precision */
            r = _mm_mul_ps(_mm_mul_ps(half, r), _mm_sub_ps(three, _mm_mul_ps(_mm_mul_ps(d2, r), r)));
            _mm_store_ps(ox + i, _mm_mul_ps(x, r));
            _mm_store_ps(oy + i, _mm_mul_ps(y, r));
            _mm_store_ps(oz + i, _mm_mul_ps(z, r));
        }
        compiler_barrier();
    }
    t1 = now_ns(); g_sink_f32 = ox[NV-1];
    double n_sse = ((double)NV * ITERS / 1e6) / ((t1 - t0) * 1e-9);
    printf("  Vec3 normalize (SoA):     scalar = %6.2f Mv/s   SSE1 rsqrt+NR = %6.2f Mv/s (%.2fx)\n",
           n_sc, n_sse, n_sse / n_sc);
    free(vx); free(vy); free(vz); free(ox); free(oy); free(oz);

    /* 5C. Audio 16-tap FIR: scalar float vs SSE1 4-wide vs MMX pmaddwd (16-bit) */
    const int NS = 48000;
    float *ain = alloc_aligned(64, (NS + 32) * sizeof(float));
    float *aout = alloc_aligned(64, NS * sizeof(float));
    float taps[16] __attribute__((aligned(16)));
    int16_t *ain16 = alloc_aligned(64, (NS + 32) * sizeof(int16_t));
    int16_t *aout16 = alloc_aligned(64, NS * sizeof(int16_t));
    int16_t taps16[16] __attribute__((aligned(16)));
    for (int i = 0; i < NS + 32; i++) { ain[i] = sinf(i * 0.05f); ain16[i] = (int16_t)(ain[i] * 16000.0f); }
    for (int i = 0; i < 16; i++) { taps[i] = 1.0f / 16.0f; taps16[i] = 2048; }

    const int AITERS = 40;
    t0 = now_ns();
    for (int it = 0; it < AITERS; it++) {
        for (int i = 0; i < NS; i++) {
            float s = 0;
            for (int k = 0; k < 16; k++) s += ain[i + k] * taps[k];
            aout[i] = s;
        }
        compiler_barrier();
    }
    t1 = now_ns(); g_sink_f32 = aout[NS-1];
    double fir_sc = ((double)NS * AITERS / 1e6) / ((t1 - t0) * 1e-9);

    t0 = now_ns();
    for (int it = 0; it < AITERS; it++) {
        for (int i = 0; i < NS; i += 4) {
            __m128 acc = _mm_setzero_ps();
            for (int k = 0; k < 16; k++) {
                acc = _mm_add_ps(acc, _mm_mul_ps(_mm_loadu_ps(ain + i + k), _mm_set1_ps(taps[k])));
            }
            _mm_store_ps(aout + i, acc);
        }
        compiler_barrier();
    }
    t1 = now_ns(); g_sink_f32 = aout[NS-1];
    double fir_sse = ((double)NS * AITERS / 1e6) / ((t1 - t0) * 1e-9);

    double fir_mmx = 0.0;
#if defined(__i386__) && defined(__MMX__)
    t0 = now_ns();
    for (int it = 0; it < AITERS; it++) {
        for (int i = 0; i < NS; i++) {
            const int16_t *p = ain16 + i;
            int32_t res;
            __asm__ __volatile__(
                "movq 0(%1), %%mm0\n\t"
                "pmaddwd 0(%2), %%mm0\n\t"
                "movq 8(%1), %%mm1\n\t"
                "pmaddwd 8(%2), %%mm1\n\t"
                "paddd %%mm1, %%mm0\n\t"
                "movq 16(%1), %%mm2\n\t"
                "pmaddwd 16(%2), %%mm2\n\t"
                "paddd %%mm2, %%mm0\n\t"
                "movq 24(%1), %%mm3\n\t"
                "pmaddwd 24(%2), %%mm3\n\t"
                "paddd %%mm3, %%mm0\n\t"
                "movq %%mm0, %%mm1\n\t"
                "psrlq $32, %%mm1\n\t"
                "paddd %%mm1, %%mm0\n\t"
                "movd %%mm0, %0\n\t"
                : "=r"(res) : "r"(p), "r"(taps16));
            aout16[i] = (int16_t)(res >> 15);
        }
        __asm__ __volatile__("emms" ::: "memory");
        compiler_barrier();
    }
    t1 = now_ns(); g_sink_u32 = (uint32_t)aout16[NS-1];
    fir_mmx = ((double)NS * AITERS / 1e6) / ((t1 - t0) * 1e-9);
#endif
    printf("  Audio 16-tap FIR:         scalar = %6.2f Ms/s   SSE1 = %6.2f Ms/s (%.2fx)   MMX pmaddwd = %6.2f Ms/s (%.2fx)\n",
           fir_sc, fir_sse, fir_sse / fir_sc, fir_mmx, fir_mmx / fir_sc);

    free(ain); free(aout); free(ain16); free(aout16);
#endif
    free(vin); free(vout);
    printf("\n");
}

/* ------------------------------------------- 6. AGP 4x & VRAM Bus (nv11drm) */

static void bench_nv11_buses(void) {
    printf("========================================================================\n");
    printf("6. AGP 4x & VRAM BUS DEEP-DIVE (via /dev/dri/card0 nv11drm)\n");
    printf("========================================================================\n");

    int fd = open("/dev/dri/card0", O_RDWR);
    if (fd < 0) {
        printf("  (skipped: /dev/dri/card0 not openable: %s)\n\n", strerror(errno));
        return;
    }

    struct drm_nv11_get_param gp = { .param = NV11_PARAM_AGP_SIZE };
    if (ioctl(fd, DRM_IOCTL_NV11_GET_PARAM, &gp) != 0) {
        printf("  (skipped: not nv11drm: %s)\n\n", strerror(errno));
        close(fd);
        return;
    }
    uint64_t agp_sz = gp.value;
    gp.param = NV11_PARAM_VRAM_SIZE; ioctl(fd, DRM_IOCTL_NV11_GET_PARAM, &gp);
    uint64_t vram_sz = gp.value;
    printf("  nv11drm opened: VRAM=%llu MiB, AGP=%llu MiB\n",
           (unsigned long long)(vram_sz >> 20), (unsigned long long)(agp_sz >> 20));

    /* ioctl round-trip latency */
    {
        const int IN = 50000;
        uint64_t c0 = rdtsc_serial();
        for (int i = 0; i < IN; i++) {
            gp.param = NV11_PARAM_CHIPSET;
            ioctl(fd, DRM_IOCTL_NV11_GET_PARAM, &gp);
        }
        uint64_t c1 = rdtsc_serial();
        printf("  nv11drm GET_PARAM ioctl:  %6.1f cycles (%6.1f ns)\n",
               (double)(c1 - c0) / IN, (double)(c1 - c0) / IN / g_cpu_ghz);
    }

    const size_t BUF_SZ = 8 * 1024 * 1024;
    void *sys = alloc_aligned(4096, BUF_SZ);
    memset(sys, 0x5a, BUF_SZ);

    struct drm_nv11_gem_new agp_bo = { .size = BUF_SZ, .domain = NV11_DOMAIN_AGP };
    struct drm_nv11_gem_new vram_bo = { .size = BUF_SZ, .domain = NV11_DOMAIN_VRAM_LOW };
    if (ioctl(fd, DRM_IOCTL_NV11_GEM_NEW, &agp_bo) != 0 ||
        ioctl(fd, DRM_IOCTL_NV11_GEM_NEW, &vram_bo) != 0) {
        printf("  GEM_NEW failed: %s\n\n", strerror(errno));
        free(sys); close(fd); return;
    }

    void *agp_map = mmap(NULL, BUF_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)agp_bo.map_offset);
    void *vram_map = mmap(NULL, BUF_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)vram_bo.map_offset);
    if (agp_map == MAP_FAILED || vram_map == MAP_FAILED) {
        printf("  mmap failed: %s\n\n", strerror(errno));
        free(sys); close(fd); return;
    }

    const size_t tsizes[] = { 4*1024, 64*1024, 1024*1024, 8*1024*1024 };
    const char *domains[2] = { "CPU -> AGP  WC", "CPU -> VRAM WC" };
    void *maps[2] = { agp_map, vram_map };

    for (int d = 0; d < 2; d++) {
        printf("--- %s write bandwidth (MB/s) ---\n", domains[d]);
        printf("  Size       memcpy      scalar      MMX movq    MMX movntq  SSE movaps  SSE movntps\n");
        for (size_t si = 0; si < 4; si++) {
            size_t sz = tsizes[si];
            int iters = (sz <= 4*1024) ? 2000 : (sz <= 64*1024 ? 400 : (sz <= 1024*1024 ? 32 : 6));
            double mb = (double)sz * iters / (1024.0 * 1024.0);
            uint64_t t0, t1;
            double r_mc, r_sc, r_mq = 0, r_mntq = 0, r_aps = 0, r_ntps = 0;

            t0 = now_ns();
            for (int i = 0; i < iters; i++) { memcpy(maps[d], sys, sz); compiler_barrier(); }
            t1 = now_ns(); r_mc = mb / ((t1 - t0) * 1e-9);

            t0 = now_ns();
            for (int i = 0; i < iters; i++) { copy_scalar(maps[d], sys, sz); compiler_barrier(); }
            t1 = now_ns(); r_sc = mb / ((t1 - t0) * 1e-9);

#if defined(__i386__) && defined(__MMX__)
            t0 = now_ns();
            for (int i = 0; i < iters; i++) { copy_mmx_movq(maps[d], sys, sz); compiler_barrier(); }
            t1 = now_ns(); r_mq = mb / ((t1 - t0) * 1e-9);

            t0 = now_ns();
            for (int i = 0; i < iters; i++) { copy_mmx_movntq(maps[d], sys, sz); compiler_barrier(); }
            t1 = now_ns(); r_mntq = mb / ((t1 - t0) * 1e-9);
#endif
#ifdef __SSE__
            t0 = now_ns();
            for (int i = 0; i < iters; i++) { copy_sse_movaps(maps[d], sys, sz); compiler_barrier(); }
            t1 = now_ns(); r_aps = mb / ((t1 - t0) * 1e-9);

            t0 = now_ns();
            for (int i = 0; i < iters; i++) { copy_sse_movntps(maps[d], sys, sz); compiler_barrier(); }
            t1 = now_ns(); r_ntps = mb / ((t1 - t0) * 1e-9);
#endif
            printf("  %6zu KB  %8.1f    %8.1f    %8.1f    %8.1f    %8.1f    %8.1f\n",
                   sz / 1024, r_mc, r_sc, r_mq, r_mntq, r_aps, r_ntps);
        }
    }

    /* WC readback speed (why you NEVER read WC!) */
    {
        size_t rsz = 256 * 1024;
        uint64_t t0 = now_ns();
        memcpy(sys, agp_map, rsz);
        uint64_t t1 = now_ns();
        double agp_rd = (rsz / (1024.0 * 1024.0)) / ((t1 - t0) * 1e-9);

        t0 = now_ns();
        memcpy(sys, vram_map, rsz);
        t1 = now_ns();
        double vram_rd = (rsz / (1024.0 * 1024.0)) / ((t1 - t0) * 1e-9);
        printf("  CPU <- AGP  WC read (256KB):  %6.1f MB/s\n", agp_rd);
        printf("  CPU <- VRAM WC read (256KB):  %6.1f MB/s\n", vram_rd);
    }

    munmap(agp_map, BUF_SZ);
    munmap(vram_map, BUF_SZ);
    struct drm_gem_close cl = { .handle = agp_bo.handle };
    ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
    cl.handle = vram_bo.handle;
    ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
    free(sys);
    close(fd);
    printf("\n");
}

/* ------------------------------------------- 7. Storage (ICH2 IDE-SATA) */

static void bench_storage(const char *dir) {
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "ERROR: storage benchmark requires an existing directory (--dir DIR), got '%s'\n", dir);
        return;
    }

    char path[512];
    int created_fd = -1;
    uint32_t rng_name = (uint32_t)getpid() ^ (uint32_t)now_ns();
    for (int attempt = 0; attempt < 32; attempt++) {
        snprintf(path, sizeof(path), "%s/.p3sysbench-%u-%08x.tmp",
                 dir, (unsigned)getpid(), xorshift32(&rng_name));
        created_fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_DIRECT, 0600);
        if (created_fd >= 0) break;
        if (errno != EEXIST) {
            printf("  open(%s, O_CREAT|O_EXCL|O_DIRECT) failed: %s\n\n", path, strerror(errno));
            return;
        }
    }
    if (created_fd < 0) {
        printf("  failed to create unique scratch file in %s\n\n", dir);
        return;
    }
    close(created_fd);

    printf("========================================================================\n");
    printf("7. STORAGE & ICH2 IDE-TO-SATA BUS (%s)\n", path);
    printf("========================================================================\n");

    const size_t FILE_SZ = 64 * 1024 * 1024;
    void *buf = alloc_aligned(4096, 1024 * 1024);
    memset(buf, 0xa5, 1024 * 1024);

    /* Sequential O_DIRECT write & read at varying block sizes */
    const size_t bsizes[] = { 4*1024, 64*1024, 256*1024, 1024*1024 };
    printf("--- O_DIRECT Sequential Throughput & CPU Overhead (64 MiB file) ---\n");
    printf("  Block     Write MiB/s (CPU%%)     Read MiB/s (CPU%%)\n");
    int seq_ok = 1;
    for (size_t bi = 0; bi < 4; bi++) {
        size_t bs = bsizes[bi];
        size_t total = (bs == 4*1024) ? (8 * 1024 * 1024) : FILE_SZ;
        int fd = open(path, O_RDWR | O_TRUNC | O_NOFOLLOW | O_DIRECT);
        if (fd < 0) { printf("  open(%s, O_DIRECT) failed: %s\n", path, strerror(errno)); seq_ok = 0; break; }

        struct rusage ru0, ru1;
        getrusage(RUSAGE_SELF, &ru0);
        uint64_t t0 = now_ns();
        size_t written = 0;
        for (size_t off = 0; off < total; off += bs) {
            ssize_t w = write(fd, buf, bs);
            if (w != (ssize_t)bs) { fprintf(stderr, "  short write (%zd/%zu): %s\n", w, bs, strerror(errno)); seq_ok = 0; break; }
            written += (size_t)w;
        }
        if (fsync(fd) != 0) { fprintf(stderr, "  fsync failed: %s\n", strerror(errno)); seq_ok = 0; }
        uint64_t t1 = now_ns();
        getrusage(RUSAGE_SELF, &ru1);
        double dt_w = (t1 - t0) * 1e-9;
        double cpu_w = ((ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) +
                        (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                        ((ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) +
                         (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec)) * 1e-6);
        double w_mbps = (written / (1024.0 * 1024.0)) / dt_w;

        lseek(fd, 0, SEEK_SET);
        getrusage(RUSAGE_SELF, &ru0);
        t0 = now_ns();
        size_t read_tot = 0;
        for (size_t off = 0; off < written; off += bs) {
            ssize_t r = read(fd, buf, bs);
            if (r != (ssize_t)bs) { fprintf(stderr, "  short read (%zd/%zu): %s\n", r, bs, strerror(errno)); seq_ok = 0; break; }
            read_tot += (size_t)r;
        }
        t1 = now_ns();
        getrusage(RUSAGE_SELF, &ru1);
        double dt_r = (t1 - t0) * 1e-9;
        double cpu_r = ((ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) +
                        (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                        ((ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) +
                         (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec)) * 1e-6);
        double r_mbps = (read_tot / (1024.0 * 1024.0)) / dt_r;

        printf("  %4zu KiB  %7.2f MiB/s (%4.1f%%)   %7.2f MiB/s (%4.1f%%)\n",
               bs / 1024, w_mbps, 100.0 * cpu_w / dt_w, r_mbps, 100.0 * cpu_r / dt_r);
        close(fd);
    }

    /* Random 4 KB O_DIRECT read IOPS & latency percentiles */
    if (seq_ok) {
        int fd = open(path, O_RDWR | O_NOFOLLOW | O_DIRECT);
        if (fd >= 0) {
            const int OPS = 4000;
            uint64_t *lats = malloc(OPS * sizeof(uint64_t));
            uint32_t rng = 0x55aa33cc;
            size_t blocks = FILE_SZ / 4096;
            int done = 0;
            uint64_t t0 = now_ns();
            for (int i = 0; i < OPS; i++) {
                off_t off = (off_t)(xorshift32(&rng) % blocks) * 4096;
                uint64_t a = now_ns();
                ssize_t r = pread(fd, buf, 4096, off);
                uint64_t b = now_ns();
                if (r != 4096) break;
                lats[done++] = b - a;
            }
            uint64_t t1 = now_ns();
            if (done > 0) {
                qsort(lats, (size_t)done, sizeof(uint64_t), cmp_u64);
                double iops = done / ((t1 - t0) * 1e-9);
                printf("  Random 4KiB O_DIRECT read:  %7.0f IOPS (%5.1f MiB/s)  p50=%5.1f us  p95=%5.1f us  p99=%5.1f us\n",
                       iops, iops * 4.0 / 1024.0,
                       lats[done/2] * 1e-3, lats[(done*95)/100] * 1e-3, lats[(done*99)/100] * 1e-3);
            }

            const int WOPS = 1500;
            done = 0;
            t0 = now_ns();
            for (int i = 0; i < WOPS; i++) {
                off_t off = (off_t)(xorshift32(&rng) % blocks) * 4096;
                uint64_t a = now_ns();
                ssize_t r = pwrite(fd, buf, 4096, off);
                uint64_t b = now_ns();
                if (r != 4096) break;
                lats[done++] = b - a;
            }
            t1 = now_ns();
            if (done > 0) {
                qsort(lats, (size_t)done, sizeof(uint64_t), cmp_u64);
                double iops = done / ((t1 - t0) * 1e-9);
                printf("  Random 4KiB O_DIRECT write: %7.0f IOPS (%5.1f MiB/s)  p50=%5.1f us  p95=%5.1f us  p99=%5.1f us\n",
                       iops, iops * 4.0 / 1024.0,
                       lats[done/2] * 1e-3, lats[(done*95)/100] * 1e-3, lats[(done*99)/100] * 1e-3);
            }

            const int SOPS = 300;
            done = 0;
            t0 = now_ns();
            for (int i = 0; i < SOPS; i++) {
                off_t off = (off_t)(xorshift32(&rng) % blocks) * 4096;
                uint64_t a = now_ns();
                ssize_t r = pwrite(fd, buf, 4096, off);
                int fs = fdatasync(fd);
                uint64_t b = now_ns();
                if (r != 4096 || fs != 0) break;
                lats[done++] = b - a;
            }
            t1 = now_ns();
            if (done > 0) {
                qsort(lats, (size_t)done, sizeof(uint64_t), cmp_u64);
                double iops = done / ((t1 - t0) * 1e-9);
                printf("  Random 4KiB write+fdatasync:%7.0f IOPS (%5.1f MiB/s)  p50=%5.1f us  p95=%5.1f us  p99=%5.1f us\n",
                       iops, iops * 4.0 / 1024.0,
                       lats[done/2] * 1e-3, lats[(done*95)/100] * 1e-3, lats[(done*99)/100] * 1e-3);
            }
            free(lats);
            close(fd);
        }
    }

    /* Page-cache cached sequential read */
    if (seq_ok) {
        int fd = open(path, O_RDONLY | O_NOFOLLOW);
        if (fd >= 0) {
            while (read(fd, buf, 1024 * 1024) > 0) {}
            lseek(fd, 0, SEEK_SET);
            uint64_t t0 = now_ns();
            size_t tot = 0;
            ssize_t r;
            while ((r = read(fd, buf, 1024 * 1024)) > 0) tot += (size_t)r;
            uint64_t t1 = now_ns();
            printf("  Page-cache seq read (64MiB):%7.1f MiB/s\n",
                   (tot / (1024.0 * 1024.0)) / ((t1 - t0) * 1e-9));
            close(fd);
        }
    }

    unlink(path);
    free(buf);
    printf("\n");
}

/* ------------------------------------------- 8. Scheduler & Timer Jitter */

static void bench_timer_mode(const char *label, long slack_ns, int use_fifo) {
    struct sched_param orig_sp;
    int orig_pol = sched_getscheduler(0);
    sched_getparam(0, &orig_sp);

    if (slack_ns > 0 && prctl(PR_SET_TIMERSLACK, slack_ns, 0, 0, 0) != 0) {
        printf("  %-30s  (PR_SET_TIMERSLACK failed: %s)\n", label, strerror(errno));
    }
    int fifo_active = 0;
    if (use_fifo) {
        struct sched_param sp = { .sched_priority = 80 };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) == 0) {
            fifo_active = 1;
        } else {
            printf("  %-30s  (skipped: SCHED_FIFO requires CAP_SYS_NICE: %s)\n", label, strerror(errno));
            return;
        }
    }

    const int N = 400;
    uint64_t lats[400];
    struct timespec req = {0, 100000}; /* 100 us */
    for (int i = 0; i < N; i++) {
        uint64_t a = now_ns();
        nanosleep(&req, NULL);
        uint64_t b = now_ns();
        lats[i] = b - a;
    }
    qsort(lats, N, sizeof(uint64_t), cmp_u64);
    printf("  nanosleep(100us) %-24s  p50=%6.1f us  p95=%6.1f us  p99=%6.1f us  max=%6.1f us\n",
           label, lats[N/2]*1e-3, lats[(N*95)/100]*1e-3, lats[(N*99)/100]*1e-3, lats[N-1]*1e-3);

    /* timerfd 1ms periodic jitter (500 ticks) */
    int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (tfd >= 0) {
        struct itimerspec its = { .it_interval = {0, 1000000}, .it_value = {0, 1000000} };
        timerfd_settime(tfd, 0, &its, NULL);
        uint64_t prev = now_ns();
        for (int i = 0; i < N; i++) {
            uint64_t exp;
            if (read(tfd, &exp, sizeof(exp)) != sizeof(exp)) break;
            uint64_t cur = now_ns();
            int64_t err = (int64_t)(cur - prev) - 1000000LL;
            lats[i] = (uint64_t)(err < 0 ? -err : err);
            prev = cur;
        }
        close(tfd);
        qsort(lats, N, sizeof(uint64_t), cmp_u64);
        printf("  timerfd(1ms)     %-24s  p50=%6.1f us  p95=%6.1f us  p99=%6.1f us  max=%6.1f us\n",
               label, lats[N/2]*1e-3, lats[(N*95)/100]*1e-3, lats[(N*99)/100]*1e-3, lats[N-1]*1e-3);
    }

    if (fifo_active) sched_setscheduler(0, orig_pol, &orig_sp);
}

static void bench_scheduler(void) {
    printf("========================================================================\n");
    printf("8. LINUX SCHEDULER, TIMERSLACK & REAL-TIME AUDIO/FRAME PACING JITTER\n");
    printf("========================================================================\n");
    bench_timer_mode("default (slack 50us)", 50000, 0);
    bench_timer_mode("PR_SET_TIMERSLACK=1", 1, 0);
    bench_timer_mode("SCHED_FIFO + slack=1", 1, 1);
    printf("\n");
}

static int run_tcp_bench(int is_src, int port, size_t mb_to_send) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(srv, 1) != 0) {
        perror("bind/listen"); close(srv); return 1;
    }
    int c = accept(srv, NULL, NULL);
    close(srv);
    if (c < 0) return 1;
    void *buf = alloc_aligned(4096, 256 * 1024);
    memset(buf, 0x55, 256 * 1024);
    struct rusage ru0, ru1;
    getrusage(RUSAGE_SELF, &ru0);
    uint64_t t0 = now_ns();
    uint64_t tot = 0;
    if (is_src) {
        uint64_t target = (uint64_t)mb_to_send * 1024ULL * 1024ULL;
        while (tot < target) {
            size_t chunk = (target - tot > 256 * 1024) ? 256 * 1024 : (size_t)(target - tot);
            ssize_t r = send(c, buf, chunk, 0);
            if (r <= 0) break;
            tot += (uint64_t)r;
        }
    } else {
        for (;;) {
            ssize_t r = recv(c, buf, 256 * 1024, 0);
            if (r <= 0) break;
            tot += (uint64_t)r;
        }
    }
    uint64_t t1 = now_ns();
    getrusage(RUSAGE_SELF, &ru1);
    double dt = (t1 - t0) * 1e-9;
    double cpu = ((ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) +
                  (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                  ((ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) +
                   (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec)) * 1e-6);
    double mbps = (tot / (1024.0 * 1024.0)) / dt;
    printf("TCP %s: %.1f MiB in %.3fs -> %.2f MB/s (%.1f Mbps)  P3-proc-CPU=%.1f%%\n",
           is_src ? "TX (P3->Host)" : "RX (Host->P3)",
           tot / (1024.0 * 1024.0), dt, mbps, mbps * 8.388608, 100.0 * cpu / dt);
    close(c);
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--net-sink") == 0)
        return run_tcp_bench(0, atoi(argv[2]), 0);
    if (argc >= 3 && strcmp(argv[1], "--net-src") == 0)
        return run_tcp_bench(1, atoi(argv[2]), (argc >= 4) ? (size_t)atoi(argv[3]) : 256);

    const char *disk_dir = "/tmp";
    if (argc >= 3 && strcmp(argv[1], "--dir") == 0) {
        disk_dir = argv[2];
    } else if (argc > 1) {
        fprintf(stderr, "Usage: %s [--dir DIR] | --net-sink PORT | --net-src PORT [MiB]\n", argv[0]);
        return 2;
    }
    printf("p3sysbench — Pentium III-S / TUSL2-C / 815EP / NV11 / ICH2 Hardware Suite\n\n");
    bench_cpu_basics();
    bench_cache_latency();
    bench_bandwidth_and_prefetcher();
    bench_execution_and_traps();
    bench_dev_kernels();
    bench_nv11_buses();
    bench_storage(disk_dir);
    bench_scheduler();
    printf("DONE.\n");
    return 0;
}
