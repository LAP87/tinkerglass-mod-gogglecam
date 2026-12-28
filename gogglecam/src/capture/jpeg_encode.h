/*
 * jpeg_encode.h — ARGB8888 to JPEG, for cameras that deliver uncompressed
 * frames.
 *
 * Uses the same libjpeg as mjpeg_decode.h: the system one on the host, the
 * stock /system/lib64/libjpeg.so through dlopen() on the device
 * (GC_JPEG_DLOPEN).
 *
 * MIT licensed.
 */
#ifndef GC_JPEG_ENCODE_H
#define GC_JPEG_ENCODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gc_jpeg_encoder gc_jpeg_encoder_t;

gc_jpeg_encoder_t *gc_jpeg_encoder_new(char *err, size_t errlen);
void gc_jpeg_encoder_free(gc_jpeg_encoder_t *e);

/*
 * Encode w x h pixels of 0xAARRGGBB (stride_px words per row, alpha ignored).
 * Returns 0; *jpg then belongs to the encoder and is valid until its next
 * call.
 */
int gc_jpeg_encoder_encode(gc_jpeg_encoder_t *e, const uint32_t *argb,
                           int w, int h, int stride_px, int quality,
                           const uint8_t **jpg, size_t *len);

/* Human-readable reason for the last failed encode (empty string if none). */
const char *gc_jpeg_encoder_last_error(const gc_jpeg_encoder_t *e);

#ifdef __cplusplus
}
#endif

#endif /* GC_JPEG_ENCODE_H */
