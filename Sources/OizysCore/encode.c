#include "oizys_encode.h"

#include <arm_neon.h>

#include "oizys_profile.h"

#include <dispatch/dispatch.h>

#include <string.h>

void oizys_damage_init(OizysDamageMap *map, uint32_t width, uint32_t height) {
    memset(map, 0, sizeof(*map));
    map->width = width;
    map->height = height;
    map->cols = (width + OIZYS_STRIP_W - 1) / OIZYS_STRIP_W;
    map->rows = (height + OIZYS_STRIP_H - 1) / OIZYS_STRIP_H;
    /* The dock's framebuffer is undefined until the first full frame lands. */
    map->keyframe_owed = 1;
}

OizysStrip oizys_damage_geom(const OizysDamageMap *map, uint32_t col, uint32_t row) {
    OizysStrip s;
    s.col = col;
    s.row = row;
    s.x = col * OIZYS_STRIP_W;
    s.y = row * OIZYS_STRIP_H;
    s.w = OIZYS_STRIP_W;
    s.h = OIZYS_STRIP_H;
    if (s.x + s.w > map->width) {
        s.w = map->width - s.x;
    }
    if (s.y + s.h > map->height) {
        s.h = map->height - s.y;
    }
    return s;
}

/* Local change detector only. Use the ARM AES round instructions as a 16-byte
 * permutation. No keys, session state or wire bytes are involved. Four independent
 * chains let the CPU read the next cache line while the previous one mixes. */
static inline uint8x16_t mix_pixels(uint8x16_t state, uint8x16_t pixels) {
    return vaesmcq_u8(vaeseq_u8(state, pixels));
}

static uint64_t hash_strip(const uint8_t *bgra, size_t stride, OizysStrip s) {
    /* Distinct, non-repeating seeds (hex digits of pi) break symmetry on flat fills. */
    uint8x16_t a = vreinterpretq_u8_u64((uint64x2_t){0x243f6a8885a308d3ull, 0x13198a2e03707344ull});
    uint8x16_t b = vreinterpretq_u8_u64((uint64x2_t){0xa4093822299f31d0ull, 0x082efa98ec4e6c89ull});
    uint8x16_t c = vreinterpretq_u8_u64((uint64x2_t){0x452821e638d01377ull, 0xbe5466cf34e90c6cull});
    uint8x16_t d = vreinterpretq_u8_u64((uint64x2_t){0xc0ac29b7c97c50ddull, 0x3f84d5b5b5470917ull});
    for (uint32_t y = 0; y < s.h; ++y) {
        const uint8_t *row = bgra + (size_t)(s.y + y) * stride + (size_t)s.x * 4;
        if (s.w == OIZYS_STRIP_W) {
            for (unsigned i = 0; i < OIZYS_STRIP_W * 4; i += 64) {
                a = mix_pixels(a, vld1q_u8(row + i));
                b = mix_pixels(b, vld1q_u8(row + i + 16));
                c = mix_pixels(c, vld1q_u8(row + i + 32));
                d = mix_pixels(d, vld1q_u8(row + i + 48));
            }
        } else {
            /* Never include row padding, even on a partial right edge. */
            size_t bytes = (size_t)s.w * 4, offset = 0;
            for (; offset + 16 <= bytes; offset += 16) {
                a = mix_pixels(a, vld1q_u8(row + offset));
            }
            if (offset < bytes) {
                uint8_t tail[16] = {0};
                memcpy(tail, row + offset, bytes - offset);
                a = mix_pixels(a, vld1q_u8(tail));
            }
        }
    }
    /* Fold in order, then diffuse even the last input across the returned 64 bits. */
    a = mix_pixels(a, vdupq_n_u8(5));
    a = mix_pixels(a, b);
    a = mix_pixels(a, c);
    a = mix_pixels(a, d);
    a = mix_pixels(a, vdupq_n_u8(6));
    a = mix_pixels(a, vdupq_n_u8(7));
    return vgetq_lane_u64(vreinterpretq_u64_u8(a), 0);
}

int oizys_damage_update(OizysDamageMap *map, const uint8_t *bgra, size_t stride, OizysStrip *out,
                        int max_out) {
    int n = 0;
    for (uint32_t row = 0; row < map->rows; row++) {
        for (uint32_t col = 0; col < map->cols; col++) {
            OizysStrip s = oizys_damage_geom(map, col, row);
            uint32_t idx = row * map->cols + col;
            uint64_t h = hash_strip(bgra, stride, s);
            if (map->hashes[idx] != h) {
                map->hashes[idx] = h;
                if (n < max_out) {
                    out[n] = s;
                }
                n++;
            }
        }
    }
    return n;
}

void oizys_rgb_to_ycc(int r, int g, int b, int *y, int *cb, int *cr) {
    *cb = 64 * (r - g);
    *cr = 64 * (b - g);
    *y = 64 * g + 64 * (((r - g) + (b - g)) >> 2);
}

static void charge_macro_tile(OizysDamageMap *map, uint32_t col, uint32_t row) {
    map->repeats_left = OIZYS_DAMAGE_REPEATS;
    uint32_t first_col = col - col % OIZYS_MACRO_STRIPS;
    uint32_t first_row = row - row % OIZYS_MACRO_STRIPS;
    for (uint32_t r = first_row; r < first_row + OIZYS_MACRO_STRIPS && r < map->rows; r++) {
        for (uint32_t c = first_col; c < first_col + OIZYS_MACRO_STRIPS && c < map->cols; c++) {
            map->debt[r * map->cols + c] = OIZYS_DAMAGE_REPEATS;
        }
    }
}

int oizys_damage_owed(const OizysDamageMap *map, OizysStrip *out, int max_out) {
    if (!map->keyframe_owed && !map->repeats_left) return 0;
    int n = 0;
    for (uint32_t row = 0; row < map->rows; row++) {
        for (uint32_t col = 0; col < map->cols; col++) {
            if (!map->keyframe_owed && !map->debt[row * map->cols + col]) {
                continue;
            }
            if (n < max_out) {
                out[n] = oizys_damage_geom(map, col, row);
            }
            n++;
        }
    }
    return n;
}

/*
 * Charge every macro tile whose fingerprint moved, then report what is owed. Shared by
 * both plan entry points; it reads `pending` and touches no pixels.
 *
 * Split from fingerprinting because the two have different sharing. Fingerprinting writes
 * one slot per strip and spreads across cores freely; charging writes a 4x4 neighbourhood
 * of debt counters that neighbouring strips overlap, so it stays on one thread. This pass
 * costs almost nothing next to the first.
 */
static int settle_plan(OizysDamageMap *map, OizysStrip *out, int max_out, int *presentations) {
    uint32_t cols = map->cols;
    map->changed = 0;
    for (uint32_t row = 0; row < map->rows; row++) {
        for (uint32_t col = 0; col < cols; col++) {
            uint32_t index = row * cols + col;
            if (map->pending[index] == map->hashes[index]) continue;
            map->changed++;
            /* All members of a macro tile are charged together, once per plan. */
            if (!map->keyframe_owed && map->debt[index] != OIZYS_DAMAGE_REPEATS) {
                charge_macro_tile(map, col, row);
            }
        }
    }
    /* A keyframe has to reach every dock buffer at once: it clears the ledger on its own
       strength, so one that comes up short leaves stale pixels nothing will repair. The
       trailer phase cycles over three slots and a presentation advances it by one, so it
       takes the same count a delta is charged. Upstream presents a keyframe
       OIZYS_DOCK_BUFFERS times; at that count the third slot kept the black training
       frame and the panels alternated between the desktop and it. A delta goes once and
       its repeats ride on later frames. */
    *presentations = map->keyframe_owed ? OIZYS_DAMAGE_REPEATS : 1;
    return oizys_damage_owed(map, out, max_out);
}

int oizys_damage_plan(OizysDamageMap *map, const uint8_t *bgra, size_t stride, OizysStrip *out,
                      int max_out, int *presentations) {
    OIZYS_PROFILE_BEGIN(plan, OIZYS_ZONE_DAMAGE_PLAN);
    OIZYS_PROFILE_BEGIN(hash, OIZYS_ZONE_DAMAGE_HASH);
    uint32_t cols = map->cols;
    dispatch_apply(map->rows, DISPATCH_APPLY_AUTO, ^(size_t row) {
      for (uint32_t col = 0; col < cols; col++) {
          map->pending[row * cols + col] =
              hash_strip(bgra, stride, oizys_damage_geom(map, col, (uint32_t)row));
      }
    });
    OIZYS_PROFILE_END(hash, OIZYS_ZONE_DAMAGE_HASH);
    map->sweep++;
    int owed = settle_plan(map, out, max_out, presentations);
    OIZYS_PROFILE_END(plan, OIZYS_ZONE_DAMAGE_PLAN);
    return owed;
}

/* Strips `rect` covers, clamped to the map. Returns 0 if the rect leaves the surface, in
   which case the caller must not trust the rect list at all. */
static int mark_rect(const OizysDamageMap *map, OizysDirtyRect rect, uint8_t *mark) {
    if (rect.w == 0 || rect.h == 0) {
        return 1; /* an empty rect marks nothing and impeaches nothing */
    }
    if (rect.x >= map->width || rect.y >= map->height || rect.w > map->width - rect.x ||
        rect.h > map->height - rect.y) {
        return 0;
    }
    uint32_t first_col = rect.x / OIZYS_STRIP_W;
    uint32_t first_row = rect.y / OIZYS_STRIP_H;
    uint32_t last_col = (rect.x + rect.w - 1) / OIZYS_STRIP_W;
    uint32_t last_row = (rect.y + rect.h - 1) / OIZYS_STRIP_H;
    for (uint32_t row = first_row; row <= last_row && row < map->rows; row++) {
        for (uint32_t col = first_col; col <= last_col && col < map->cols; col++) {
            mark[row * map->cols + col] = 1;
        }
    }
    return 1;
}

int oizys_damage_mark(OizysDamageMap *map, const OizysDirtyRect *rects, int rect_count,
                      uint8_t *mark) {
    /* A keyframe has no previous fingerprint to carry forward, and an absent rect list is
       no information at all. Both mean read everything. */
    int full = map->keyframe_owed || !rects || rect_count <= 0;
    memset(mark, 0, OIZYS_MAX_STRIPS);
    for (int i = 0; !full && i < rect_count; i++) {
        full = !mark_rect(map, rects[i], mark);
    }
    if (full) {
        memset(mark, 1, OIZYS_MAX_STRIPS);
    } else {
        /* This frame's share of the verification sweep. See OIZYS_DAMAGE_SWEEP. */
        for (uint32_t row = map->sweep % OIZYS_DAMAGE_SWEEP; row < map->rows;
             row += OIZYS_DAMAGE_SWEEP) {
            memset(&mark[row * map->cols], 1, map->cols);
        }
    }
    map->sweep++;
    return full;
}

int oizys_damage_plan_dirty(OizysDamageMap *map, const uint8_t *bgra, size_t stride,
                            const OizysDirtyRect *rects, int rect_count, OizysStrip *out,
                            int max_out, int *presentations) {
    uint8_t mark[OIZYS_MAX_STRIPS];
    if (oizys_damage_mark(map, rects, rect_count, mark)) {
        map->sweep--; /* the full pass counts itself */
        return oizys_damage_plan(map, bgra, stride, out, max_out, presentations);
    }

    OIZYS_PROFILE_BEGIN(plan, OIZYS_ZONE_DAMAGE_PLAN);
    OIZYS_PROFILE_BEGIN(hash, OIZYS_ZONE_DAMAGE_HASH);
    uint32_t cols = map->cols;
    const uint8_t *marked = mark; /* a block cannot capture an array by value */
    dispatch_apply(map->rows, DISPATCH_APPLY_AUTO, ^(size_t row) {
      for (uint32_t col = 0; col < cols; col++) {
          uint32_t index = (uint32_t)row * cols + col;
          map->pending[index] =
              marked[index] ? hash_strip(bgra, stride, oizys_damage_geom(map, col, (uint32_t)row))
                            : map->hashes[index];
      }
    });
    OIZYS_PROFILE_END(hash, OIZYS_ZONE_DAMAGE_HASH);
    int owed = settle_plan(map, out, max_out, presentations);
    OIZYS_PROFILE_END(plan, OIZYS_ZONE_DAMAGE_PLAN);
    return owed;
}

void oizys_damage_presented(OizysDamageMap *map) {
    if (map->keyframe_owed) {
        memset(map->debt, 0, sizeof(map->debt));
        map->keyframe_owed = 0;
        map->repeats_left = 0;
    } else if (map->repeats_left) {
        map->repeats_left--;
        for (uint32_t index = 0; index < map->rows * map->cols; index++) {
            if (map->debt[index]) {
                map->debt[index]--;
            }
        }
    }
    memcpy(map->hashes, map->pending, sizeof(map->hashes));
}
