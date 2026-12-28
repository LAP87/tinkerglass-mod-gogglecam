/* jpeg_encode.c — see jpeg_encode.h.  MIT licensed. */
#include "jpeg_encode.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>
#ifdef GC_JPEG_DLOPEN
#include <dlfcn.h>

/* Checked against the N3's stock libjpeg.so: jpeg_CreateCompress wants this
 * size, jpeg_write_scanlines reads image_height and next_scanline here. */
_Static_assert(sizeof(struct jpeg_compress_struct) == 0x208,
               "vendored libjpeg 6b ABI must match stock /system/lib64/libjpeg.so");
_Static_assert(offsetof(struct jpeg_compress_struct, image_height) == 0x34,
               "AOSP libjpeg 6b: image_height offset");
_Static_assert(offsetof(struct jpeg_compress_struct, next_scanline) == 0x130,
               "AOSP libjpeg 6b: next_scanline offset");
#endif

struct gc_jpeg_encoder {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    struct jpeg_destination_mgr dest;
    jmp_buf jb;
    uint8_t *out;
    size_t cap;
    uint8_t *row;
    size_t row_cap;
    char last_error[JMSG_LENGTH_MAX];
    struct {
        struct jpeg_error_mgr *(*std_error)(struct jpeg_error_mgr *);
        void (*create)(j_compress_ptr, int, size_t);
        void (*destroy)(j_compress_ptr);
        void (*set_defaults)(j_compress_ptr);
        void (*set_quality)(j_compress_ptr, int, boolean);
        void (*start)(j_compress_ptr, boolean);
        JDIMENSION (*write_scanlines)(j_compress_ptr, JSAMPARRAY, JDIMENSION);
        void (*finish)(j_compress_ptr);
    } api;
};

static int load_api(gc_jpeg_encoder_t *e, char *err, size_t errlen)
{
#ifdef GC_JPEG_DLOPEN
    void *h = dlopen("libjpeg.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        if (err && errlen)
            snprintf(err, errlen, "dlopen libjpeg.so: %s", dlerror());
        return -1;
    }
#define GC_LOAD(field, name)                                                   \
    do {                                                                       \
        *(void **)(&e->api.field) = dlsym(h, #name);                           \
        if (!e->api.field) {                                                   \
            if (err && errlen)                                                 \
                snprintf(err, errlen, "libjpeg missing %s", #name);            \
            return -1;                                                         \
        }                                                                      \
    } while (0)
#else
    (void)err;
    (void)errlen;
#define GC_LOAD(field, name) e->api.field = name
#endif
    GC_LOAD(std_error, jpeg_std_error);
    GC_LOAD(create, jpeg_CreateCompress);
    GC_LOAD(destroy, jpeg_destroy_compress);
    GC_LOAD(set_defaults, jpeg_set_defaults);
    GC_LOAD(set_quality, jpeg_set_quality);
    GC_LOAD(start, jpeg_start_compress);
    GC_LOAD(write_scanlines, jpeg_write_scanlines);
    GC_LOAD(finish, jpeg_finish_compress);
#undef GC_LOAD
    return 0;
}

static void on_message(j_common_ptr cinfo)
{
    (void)cinfo;
}

static void on_error(j_common_ptr cinfo)
{
    gc_jpeg_encoder_t *e = (gc_jpeg_encoder_t *)cinfo->client_data;
    (*cinfo->err->format_message)(cinfo, e->last_error);
    longjmp(e->jb, 1);
}

static void dest_init(j_compress_ptr cinfo)
{
    gc_jpeg_encoder_t *e = (gc_jpeg_encoder_t *)cinfo->client_data;
    e->dest.next_output_byte = e->out;
    e->dest.free_in_buffer = e->cap;
}

static boolean dest_grow(j_compress_ptr cinfo)
{
    gc_jpeg_encoder_t *e = (gc_jpeg_encoder_t *)cinfo->client_data;
    size_t used = e->cap;
    uint8_t *n = (uint8_t *)realloc(e->out, used * 2);
    if (!n) {
        snprintf(e->last_error, sizeof e->last_error, "out of memory");
        longjmp(e->jb, 1);
    }
    e->out = n;
    e->cap = used * 2;
    e->dest.next_output_byte = n + used;
    e->dest.free_in_buffer = used;
    return TRUE;
}

static void dest_term(j_compress_ptr cinfo)
{
    (void)cinfo;
}

gc_jpeg_encoder_t *gc_jpeg_encoder_new(char *err, size_t errlen)
{
    gc_jpeg_encoder_t *e = (gc_jpeg_encoder_t *)calloc(1, sizeof *e);
    if (e) {
        e->cap = 64 * 1024;
        e->out = (uint8_t *)malloc(e->cap);
    }
    if (!e || !e->out) {
        if (err && errlen)
            snprintf(err, errlen, "out of memory");
        free(e);
        return NULL;
    }
    if (load_api(e, err, errlen) != 0) {
        gc_jpeg_encoder_free(e);
        return NULL;
    }
    return e;
}

void gc_jpeg_encoder_free(gc_jpeg_encoder_t *e)
{
    if (!e)
        return;
    free(e->out);
    free(e->row);
    free(e);
}

const char *gc_jpeg_encoder_last_error(const gc_jpeg_encoder_t *e)
{
    return e ? e->last_error : "no encoder";
}

int gc_jpeg_encoder_encode(gc_jpeg_encoder_t *e, const uint32_t *argb,
                           int w, int h, int stride_px, int quality,
                           const uint8_t **jpg, size_t *len)
{
    if (!e || !argb || !jpg || !len || w < 1 || h < 1 || w > 8192 ||
        h > 8192 || stride_px < w)
        return -1;
    e->last_error[0] = 0;
    if (e->row_cap < (size_t)w * 3u) {
        uint8_t *n = (uint8_t *)realloc(e->row, (size_t)w * 3u);
        if (!n) {
            snprintf(e->last_error, sizeof e->last_error, "out of memory");
            return -1;
        }
        e->row = n;
        e->row_cap = (size_t)w * 3u;
    }

    /* zeroed, so that destroy is safe also when create fails */
    memset(&e->cinfo, 0, sizeof e->cinfo);
    e->cinfo.err = e->api.std_error(&e->jerr);
    e->jerr.error_exit = on_error;
    e->jerr.output_message = on_message;
    e->cinfo.client_data = e;
    if (setjmp(e->jb) != 0) {
        e->api.destroy(&e->cinfo);
        return -1;
    }
    e->api.create(&e->cinfo, JPEG_LIB_VERSION, sizeof e->cinfo);
    e->cinfo.client_data = e;
    e->dest.init_destination = dest_init;
    e->dest.empty_output_buffer = dest_grow;
    e->dest.term_destination = dest_term;
    e->cinfo.dest = &e->dest;
    e->cinfo.image_width = (JDIMENSION)w;
    e->cinfo.image_height = (JDIMENSION)h;
    e->cinfo.input_components = 3;
    e->cinfo.in_color_space = JCS_RGB;
    e->api.set_defaults(&e->cinfo);
    e->api.set_quality(&e->cinfo, quality, TRUE);
    e->api.start(&e->cinfo, TRUE);
    for (int y = 0; y < h; y++) {
        const uint32_t *in = argb + (size_t)y * (size_t)stride_px;
        JSAMPROW row = e->row;
        for (int x = 0; x < w; x++) {
            row[x * 3] = (JSAMPLE)(in[x] >> 16);
            row[x * 3 + 1] = (JSAMPLE)(in[x] >> 8);
            row[x * 3 + 2] = (JSAMPLE)in[x];
        }
        (void)e->api.write_scanlines(&e->cinfo, &row, 1);
    }
    e->api.finish(&e->cinfo);
    *jpg = e->out;
    *len = e->cap - e->dest.free_in_buffer;
    e->api.destroy(&e->cinfo);
    return 0;
}
