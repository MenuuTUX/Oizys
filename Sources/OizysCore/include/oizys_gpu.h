#pragma once
#include <IOSurface/IOSurfaceRef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Runs fingerprinting, damage accounting, the codec and record framing as one Metal pass
 * per frame. The C encoder is the definition of the format and the fallback; this must
 * produce the same bytes. Not thread-safe: the capture worker owns it. */

/* Send every strip, whatever the ledger says. */
#define OIZYS_GPU_KEYFRAME 1u
/* Colour settings moved: re-encode strips whose pixels did not. */
#define OIZYS_GPU_RECODE 2u

typedef struct {
    uint32_t changed;      /* strips whose pixels moved */
    uint32_t owed;         /* strips in this frame */
    uint32_t repeats_left; /* largest debt still outstanding after this frame */
    uint32_t length;       /* bytes of framed records, before the trailer */
    uint8_t *bytes;        /* valid until the head's next call; has room for a 96-byte trailer */
} OizysGpuFrame;

/* NULL when Metal is unavailable. */
void *oizys_gpu_create(void);
void oizys_gpu_destroy(void *gpu);
/* `surface` is 1920x1080 BGRA, or NULL to repay debt from the strips already encoded.
 * `mark` flags the strips to fingerprint. `lut` is three 256-entry R, G, B tables or NULL.
 * Returns 0, or -1 when the GPU failed or did not answer in time, after which the encoder
 * must not be used again. */
int oizys_gpu_encode(void *gpu, uint8_t head, IOSurfaceRef surface, const uint8_t *mark,
                     uint32_t flags, const uint8_t (*lut)[256], OizysGpuFrame *out);

#ifdef __cplusplus
}
#endif
