/* rotate.h — quarter turns and letterboxed scaling of ARGB frames.  MIT licensed. */
#ifndef GC_ROTATE_H
#define GC_ROTATE_H
#include <stddef.h>
#include <stdint.h>

/* w x h pixels turned clockwise by `turns` quarters.  dst has no padding; it is h x w after an odd number. */
static inline void gc_rotate(const uint32_t *src, int w, int h, int stride, int turns, uint32_t *dst)
{
    turns &= 3;
    const int dw = turns & 1 ? h : w, dh = turns & 1 ? w : h;
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            int sx = x, sy = y;
            if (turns == 1) { sx = y; sy = h - 1 - x; }
            else if (turns == 2) { sx = w - 1 - x; sy = h - 1 - y; }
            else if (turns == 3) { sx = w - 1 - y; sy = x; }
            *dst++ = src[(size_t)sy * stride + sx];
        }
}

/* The whole of src as large as fits in width x height, in the middle, on black. */
static inline void gc_fit(const uint32_t *src, int w, int h, uint32_t *dst, int width, int height, int stride)
{
    int dw = width, dh = height;
    if ((int64_t)w * height > (int64_t)h * width) dh = (int)((int64_t)h * width / w);
    else dw = (int)((int64_t)w * height / h);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    const int x0 = (width - dw) / 2, y0 = (height - dh) / 2;
    for (int y = 0; y < height; y++) {
        uint32_t *row = dst + (size_t)y * stride;
        for (int x = 0; x < width; x++) row[x] = 0xff000000u;
        if (y < y0 || y >= y0 + dh) continue;
        const uint32_t *in = src + (size_t)((int64_t)(y - y0) * h / dh) * w;
        for (int x = 0; x < dw; x++) row[x0 + x] = in[(int64_t)x * w / dw];
    }
}
#endif
