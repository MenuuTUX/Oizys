/* The Metal encoder against the C one. Both get the same surfaces and dirty rectangles in
 * the same order, and every frame's records have to come out byte for byte the same: the
 * ledger, the codec, record splitting, padding and headers. Pass "bench" to time it. */
#include "oizys_dl3.h"
#include "oizys_encode.h"
#include "oizys_gpu.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#define W 1920
#define H 1080
enum { NOISE, EXTREME, TEXT, GRADIENT, FLAT, DESKTOP, KINDS };
static const char *NAMES[] = {"noise", "extreme", "text", "gradient", "flat", "desktop"};
static uint32_t seed = 0x9e3779b9u;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

static IOSurfaceRef make_surface(void) {
    int w = W, h = H, bpe = 4;
    uint32_t format = 'BGRA';
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat};
    const void *values[] = {CFNumberCreate(0, kCFNumberIntType, &w), CFNumberCreate(0, kCFNumberIntType, &h),
                            CFNumberCreate(0, kCFNumberIntType, &bpe), CFNumberCreate(0, kCFNumberIntType, &format)};
    CFDictionaryRef properties = CFDictionaryCreate(0, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    for (int i = 0; i < 4; i++) CFRelease(values[i]);
    return surface;
}

static void paint(uint8_t *p, size_t stride, int kind, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) {
    uint32_t tone = rnd();
    for (uint32_t y = y0; y < y0 + h; y++) {
        uint32_t *row = (uint32_t *)(void *)(p + y * stride);
        for (uint32_t x = x0; x < x0 + w; x++) {
            uint32_t v = 0;
            switch (kind) {
            case NOISE: v = rnd(); break;
            /* Every channel at a rail: the largest coefficients the codebook can meet. */
            case EXTREME: { uint32_t r = rnd(); v = (r & 1 ? 0xff : 0) | (r & 2 ? 0xff00 : 0) | (r & 4 ? 0xff0000 : 0); break; }
            case TEXT: v = ((y + tone) % 13 < 9 && ((x * 7 + y * 13 + tone) & 15) > 6) ? 0x111111 : 0xffffff; break;
            case GRADIENT: v = ((x + tone) / 8 & 255) | ((y / 5 & 255) << 8) | (((x + y) / 12 & 255) << 16); break;
            case FLAT: v = tone; break;
            case DESKTOP: v = (x % 640 < 420 && y % 270 < 200) ? (((x ^ y) & 7) < 2 ? 0x202020 : 0xf6f6f6) : 0x603018 + ((x * 90 / W) << 16); break;
            }
            row[x] = v | 0xff000000u;
        }
    }
}

static double now_ms(void) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}
static double cpu_ms(void) {
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3;
}

/* `seen` holds each strip as it was last fingerprinted. The driver repeats cached strips, so
 * a change nobody has reported yet must not reach the wire early in either encoder. */
typedef struct { OizysDamageMap map; uint8_t seen[W * H * 4]; } Reference;
static uint8_t expected[24 * 1024 * 1024];
static uint32_t largest;

/* What driver.c does with the C encoder, with `seen` standing in for its strip cache. */
static int step(void *gpu, uint8_t head, Reference *ref, IOSurfaceRef surface, const uint8_t *pixels,
                size_t stride, const OizysDirtyRect *rects, int count, uint32_t flags,
                const uint8_t (*lut)[256], const char *what) {
    static OizysStrip owed[OIZYS_MAX_STRIPS];
    uint8_t mark[OIZYS_MAX_STRIPS];
    int presentations, n;
    if (flags & OIZYS_GPU_RECODE) ref->map.keyframe_owed = 1;
    if (ref->map.keyframe_owed) flags |= OIZYS_GPU_KEYFRAME;
    OizysDamageMap marker = ref->map;
    oizys_damage_mark(&marker, rects, count, mark);
    for (uint32_t i = 0; surface && i < OIZYS_MAX_STRIPS; i++) {
        OizysStrip strip = oizys_damage_geom(&ref->map, i % ref->map.cols, i / ref->map.cols);
        for (uint32_t y = strip.y; mark[i] && y < strip.y + strip.h; y++)
            memcpy(ref->seen + (y * W + strip.x) * 4, pixels + y * stride + strip.x * 4, strip.w * 4);
    }
    if (surface) n = oizys_damage_plan_dirty(&ref->map, pixels, stride, rects, count, owed, OIZYS_MAX_STRIPS, &presentations);
    else { ref->map.changed = 0; n = oizys_damage_owed(&ref->map, owed, OIZYS_MAX_STRIPS); }
    if (surface && marker.sweep != ref->map.sweep) { printf("%s: sweep diverged\n", what); return 1; }
    size_t length = n ? oizys_video_encode_bgra_frame(expected, sizeof(expected), head, 0, ref->seen, W * 4, W, H, owed, n) : 0;
    if (n && !length) { printf("%s: the C encoder rejected the frame\n", what); return 1; }
    if (n) length -= 96;
    OizysGpuFrame frame;
    if (oizys_gpu_encode(gpu, head, surface, mark, flags, lut, &frame)) { printf("%s: GPU failed\n", what); return 1; }
    if (n) oizys_damage_presented(&ref->map); else if (surface) memcpy(ref->map.hashes, ref->map.pending, sizeof(ref->map.hashes));
    for (size_t at = 0; at + 16 < length;) {
        uint16_t size; memcpy(&size, expected + at + 2, 2);
        if (size + 4u > largest) largest = size + 4u;
        at += size + 4u;
    }
    if (frame.owed != (uint32_t)n || frame.changed != ref->map.changed || frame.length != length ||
        frame.repeats_left != ref->map.repeats_left) {
        printf("%s: owed %u/%d changed %u/%u length %u/%zu repeats %u/%u (GPU/C)\n", what, frame.owed, n,
               frame.changed, ref->map.changed, frame.length, length, frame.repeats_left, ref->map.repeats_left);
        return 1;
    }
    if (length && memcmp(frame.bytes, expected, length)) {
        size_t at = 0; while (frame.bytes[at] == expected[at]) at++;
        printf("%s: first differing byte %zu of %zu: %02x, C says %02x\n", what, at, length, frame.bytes[at], expected[at]);
        return 1;
    }
    return 0;
}

static int bench(void *gpu, IOSurfaceRef surface, uint8_t *pixels, size_t stride) {
    uint8_t mark[OIZYS_MAX_STRIPS]; memset(mark, 1, sizeof(mark));
    for (int kind = 0; kind < KINDS; kind++) {
        OizysGpuFrame frame; double wall = 0, cpu = 0;
        for (int i = 0; i < 62; i++) {
            paint(pixels, stride, kind, 0, 0, W, H);
            double t = now_ms(), c = cpu_ms();
            if (oizys_gpu_encode(gpu, 0, surface, mark, OIZYS_GPU_KEYFRAME | OIZYS_GPU_RECODE, NULL, &frame)) return 1;
            if (i > 1) { wall += now_ms() - t; cpu += cpu_ms() - c; }
        }
        printf("%-9s full frame: %6.2f ms wall, %5.3f ms CPU, %u bytes\n", NAMES[kind], wall / 60, cpu / 60, frame.length);
    }
    return 0;
}

int main(int argc, char **argv) {
    void *gpu = oizys_gpu_create();
    if (!gpu) { puts("no usable Metal device"); return 77; }
    IOSurfaceRef surface = make_surface();
    IOSurfaceLock(surface, 0, NULL);
    uint8_t *pixels = IOSurfaceGetBaseAddress(surface);
    size_t stride = IOSurfaceGetBytesPerRow(surface);
    if (argc > 1 && !strcmp(argv[1], "bench")) return bench(gpu, surface, pixels, stride);
    int rounds = argc > 1 ? atoi(argv[1]) : 60;
    static Reference refs[2];
    static uint8_t table[3][256];
    char what[96];
    for (uint8_t head = 0; head < 2; head++) {
        Reference *ref = &refs[head];
        oizys_damage_init(&ref->map, W, H);
        const uint8_t (*lut)[256] = NULL;
        for (int kind = 0; kind < KINDS; kind++) {
            paint(pixels, stride, kind, 0, 0, W, H);
            snprintf(what, sizeof(what), "head %u full %s", head, NAMES[kind]);
            if (step(gpu, head, ref, surface, pixels, stride, NULL, 0, 0, lut, what)) return 1;
        }
        for (int i = 0; i < rounds; i++) {
            OizysDirtyRect rects[4];
            int count = (int)(rnd() % 4), kind = (int)(rnd() % KINDS);
            for (int r = 0; r < count; r++) {
                rects[r].x = rnd() % W; rects[r].y = rnd() % H;
                rects[r].w = 1 + rnd() % (rnd() % 3 ? 90 : W); rects[r].h = 1 + rnd() % (rnd() % 3 ? 40 : H);
                if (rects[r].w > W - rects[r].x) rects[r].w = W - rects[r].x;
                if (rects[r].h > H - rects[r].y) rects[r].h = H - rects[r].y;
                paint(pixels, stride, kind, rects[r].x, rects[r].y, rects[r].w, rects[r].h);
            }
            /* One pixel, one channel, one step: the smallest change there is, sometimes
               reported and sometimes left for the sweep to find. */
            if (i % 5 == 0) pixels[(rnd() % H) * stride + (rnd() % W) * 4 + rnd() % 3] ^= 1;
            uint32_t flags = 0;
            if (i % 17 == 9) ref->map.keyframe_owed = 1;
            if (i % 13 == 7) {
                for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++)
                    table[c][v] = (uint8_t)(v * (100 + rnd() % 156) / 255);
                oizys_video_set_channel_lut(i % 26 == 7 ? table : NULL);
                lut = oizys_video_active_lut();
                flags = OIZYS_GPU_RECODE;
            }
            int replay = i % 7 == 3 && !flags;
            snprintf(what, sizeof(what), "head %u round %d %s, %d rects%s", head, i, NAMES[kind], count, replay ? ", replay" : "");
            if (step(gpu, head, ref, replay ? NULL : surface, pixels, stride, rects, count, flags, lut, what)) return 1;
        }
        oizys_video_set_channel_lut(NULL);
    }
    /* Both ledgers were live at once; nothing may leak from one head into the other. */
    printf("%d frames identical; largest record %u bytes\n", 2 * (KINDS + rounds), largest);
    oizys_gpu_destroy(gpu);
    return 0;
}
