/* Northstar Web Browser — HTML canvas 2D, Path2D, ImageBitmap, DOMMatrix (QuickJS).
 * Cairo-backed: gradients, shadows, compositing, ImageData, OffscreenCanvas, PNG toBlob.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "quickjs_compat.h"
#include "js_internal.h"
#include "webgl.h"

#include <math.h>
#include <string.h>

#include <gio/gio.h>
#include "ns_pango.h"

#include "css.h"
#include "net.h"
#include "paint.h"
#include "texture.h"
#include "image.h"

typedef struct ns_path2d {
    cairo_surface_t *rs;
    cairo_t         *cr;
} ns_path2d;

typedef struct ns_image_bitmap {
    cairo_surface_t *surf;
    int w, h;
    gboolean origin_clean;
} ns_image_bitmap;

typedef void (*ns_ctx_drawfn)(cairo_t *cr, void *ud);

typedef struct ns_draw_rect_ud {
    double x, y, w, h, lw;
    JSContext *ctx;
    JSValueConst this_val;
    ns_canvas_state *st;
} ns_draw_rect_ud;

typedef struct ns_draw_path_ud {
    JSContext *ctx;
    JSValueConst this_val;
    ns_canvas_state *st;
    double lw;
    cairo_path_t *snapshot;
    cairo_fill_rule_t fill_rule;
} ns_draw_path_ud;

static cairo_surface_t *ns_ctx_drawimage_source(JSContext *ctx,
                                                JSValueConst src, int *out_w,
                                                int *out_h,
                                                gboolean *origin_clean);
static JSValue ns_dommatrix_make(JSContext *ctx, double a, double b, double c,
                                 double d, double e, double f,
                                 gboolean readonly);
static JSValue ns_offscreen_convertToBlob(JSContext *ctx, JSValueConst this_val,
                                          int argc, JSValueConst *argv);

static JSClassID ns_path2d_class_id;

static void
ns_path2d_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    ns_path2d *p = JS_GetOpaque(val, ns_path2d_class_id);
    if (!p) return;
    if (p->cr) cairo_destroy(p->cr);
    if (p->rs) cairo_surface_destroy(p->rs);
    g_free(p);
}

static JSClassDef ns_path2d_class = {
    "Path2D",
    .finalizer = ns_path2d_finalizer,
};

static JSClassID ns_image_bitmap_class_id;

static void
ns_image_bitmap_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    ns_image_bitmap *b = JS_GetOpaque(val, ns_image_bitmap_class_id);
    if (!b) return;
    if (b->surf) cairo_surface_destroy(b->surf);
    g_free(b);
}

static JSClassDef ns_image_bitmap_class = {
    "ImageBitmap",
    .finalizer = ns_image_bitmap_finalizer,
};

static void
ns_canvas_state_free(gpointer data)
{
    ns_canvas_state *st = data;
    if (!st) return;
    if (st->fill_pattern)   cairo_pattern_destroy(st->fill_pattern);
    if (st->stroke_pattern) cairo_pattern_destroy(st->stroke_pattern);
    if (st->cr)   cairo_destroy(st->cr);
    if (st->surf) cairo_surface_destroy(st->surf);
    g_free(st->font);
    g_free(st);
}

/* Destroys a cairo context now, or defers it while canvas calls are in flight. */
static void
ns_canvas_retire(ns_js *js, cairo_t *cr)
{
    if (!js || js->canvas_calls == 0) {
        cairo_destroy(cr);
        return;
    }
    if (!js->canvas_retired)
        js->canvas_retired =
            g_ptr_array_new_with_free_func((GDestroyNotify)cairo_destroy);
    g_ptr_array_add(js->canvas_retired, cr);
}

/* Reallocates the backing surface at w x h and resets 2D context state to spec defaults. */
static void
ns_canvas_state_reset(ns_js *js, ns_canvas_state *st, int w, int h)
{
    if (st->fill_pattern)   { cairo_pattern_destroy(st->fill_pattern);   st->fill_pattern = NULL; }
    if (st->stroke_pattern) { cairo_pattern_destroy(st->stroke_pattern); st->stroke_pattern = NULL; }
    if (st->cr)   ns_canvas_retire(js, st->cr);
    if (st->surf) cairo_surface_destroy(st->surf);
    g_free(st->font);
    st->w = w;
    st->h = h;
    st->surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    st->cr   = cairo_create(st->surf);
    st->fill_r = st->fill_g = st->fill_b = 0; st->fill_a = 1;
    st->stroke_r = st->stroke_g = st->stroke_b = 0; st->stroke_a = 1;
    st->line_width = 1;
    st->font = g_strdup("10px sans-serif");
    st->shadow_r = st->shadow_g = st->shadow_b = st->shadow_a = 0;
    st->shadow_blur = st->shadow_ox = st->shadow_oy = 0;
    st->origin_clean = TRUE;
}

JSValue
ns_throw_security_error(JSContext *ctx, const char *message)
{
    return ns_throw_dom_exception(ctx, "SecurityError", 18, message);
}

gboolean
ns_image_bitmap_is(JSValueConst v)
{
    return JS_GetOpaque(v, ns_image_bitmap_class_id) != NULL;
}

/* ImageBitmap.close(): releases the bitmap surface and zeroes its dimensions. */
static JSValue
ns_image_bitmap_close(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_image_bitmap *b = JS_GetOpaque(this_val, ns_image_bitmap_class_id);
    if (b && b->surf) {
        cairo_surface_destroy(b->surf);
        b->surf = NULL;
        b->w = b->h = 0;
        /* A closed bitmap reports a size of 0 x 0. */
        JS_SetPropertyStr(ctx, this_val, "width", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, this_val, "height", JS_NewInt32(ctx, 0));
    }
    return JS_UNDEFINED;
}

/* Wraps a surface (takes ownership) in an ImageBitmap object; returns null if empty. */
static JSValue
ns_image_bitmap_make(JSContext *ctx, cairo_surface_t *surf, int w, int h,
                     gboolean origin_clean)
{
    if (!surf || w <= 0 || h <= 0) {
        if (surf) cairo_surface_destroy(surf);
        return JS_NULL;
    }
    ns_image_bitmap *b = g_new0(ns_image_bitmap, 1);
    b->surf = surf;
    b->w = w;
    b->h = h;
    b->origin_clean = origin_clean;
    JSValue obj = JS_NewObjectClass(ctx, ns_image_bitmap_class_id);
    JS_SetOpaque(obj, b);
    JS_SetPropertyStr(ctx, obj, "width",  JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, obj, "height", JS_NewInt32(ctx, h));
    ns_bind_fn(ctx, obj, "close", ns_image_bitmap_close, 0);
    return obj;
}

/* Converts ImageData RGBA bytes to a new premultiplied ARGB32 surface; NULL on bad input. */
static cairo_surface_t *
ns_image_bitmap_from_imagedata(JSContext *ctx, JSValueConst src,
                               int *out_w, int *out_h)
{
    JSValue wv = JS_GetPropertyStr(ctx, src, "width");
    JSValue hv = JS_GetPropertyStr(ctx, src, "height");
    JSValue dv = JS_GetPropertyStr(ctx, src, "data");
    int iw = 0, ih = 0;
    JS_ToInt32(ctx, &iw, wv); JS_ToInt32(ctx, &ih, hv);
    JS_FreeValue(ctx, wv); JS_FreeValue(ctx, hv);
    if (iw <= 0 || ih <= 0 || iw > 32767 || ih > 32767) {
        JS_FreeValue(ctx, dv); return NULL;
    }
    size_t byte_offset = 0, byte_len = 0, bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, dv, &byte_offset, &byte_len, &bpe);
    if (JS_IsException(ab)) { JS_FreeValue(ctx, dv); return NULL; }
    size_t ab_len = 0;
    uint8_t *base = JS_GetArrayBuffer(ctx, &ab_len, ab);
    if (!base || byte_offset + byte_len > ab_len ||
        byte_len < (size_t)iw * (size_t)ih * 4u) {
        JS_FreeValue(ctx, ab); JS_FreeValue(ctx, dv); return NULL;
    }
    const uint8_t *rgba = base + byte_offset;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        JS_FreeValue(ctx, ab); JS_FreeValue(ctx, dv); return NULL;
    }
    uint8_t *dst = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < ih; y++) {
        const uint8_t *s = rgba + (size_t)y * (size_t)iw * 4u;
        uint8_t *d = dst + (size_t)y * (size_t)stride;
        for (int x = 0; x < iw; x++) {
            uint8_t r = s[0], g = s[1], b = s[2], a = s[3];
            uint8_t pr, pg, pb;
            if (a == 0)        { pr = 0; pg = 0; pb = 0; }
            else if (a == 255) { pr = r; pg = g; pb = b; }
            else {
                pr = (uint8_t)((r * a + 127) / 255);
                pg = (uint8_t)((g * a + 127) / 255);
                pb = (uint8_t)((b * a + 127) / 255);
            }
            d[0] = pb; d[1] = pg; d[2] = pr; d[3] = a;
            s += 4; d += 4;
        }
    }
    cairo_surface_mark_dirty(surf);
    JS_FreeValue(ctx, ab); JS_FreeValue(ctx, dv);
    *out_w = iw;
    *out_h = ih;
    return surf;
}

/* Copies the rw x rh region at (sx, sy) of src into a new surface; caller owns result. */
static cairo_surface_t *
ns_image_bitmap_crop(cairo_surface_t *src, int sx, int sy, int rw, int rh)
{
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, rw, rh);
    if (cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(out);
        return NULL;
    }
    cairo_t *cr = cairo_create(out);
    cairo_set_source_surface(cr, src, -sx, -sy);
    cairo_paint(cr);
    cairo_destroy(cr);
    return out;
}

/* Copies a Blob's internal _b byte array into a new buffer (max 256 MiB); caller frees. */
static guint8 *
ns_blob_byte_array(JSContext *ctx, JSValueConst src, gsize *out_len)
{
    *out_len = 0;
    JSValue b = JS_GetPropertyStr(ctx, src, "_b");
    if (!JS_IsObject(b)) { JS_FreeValue(ctx, b); return NULL; }
    JSValue lv = JS_GetPropertyStr(ctx, b, "length");
    uint32_t len = 0;
    JS_ToUint32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    if (len == 0 || len > 256u * 1024u * 1024u) { JS_FreeValue(ctx, b); return NULL; }
    guint8 *out = g_try_malloc(len);
    if (!out) { JS_FreeValue(ctx, b); return NULL; }
    for (uint32_t i = 0; i < len; i++) {
        JSValue v = JS_GetPropertyUint32(ctx, b, i);
        int32_t bv = 0;
        JS_ToInt32(ctx, &bv, v);
        JS_FreeValue(ctx, v);
        out[i] = (guint8)(bv & 0xff);
    }
    JS_FreeValue(ctx, b);
    *out_len = len;
    return out;
}

/* Decodes a Blob's encoded image bytes into a new ARGB32 surface; NULL on failure. */
static cairo_surface_t *
ns_image_bitmap_from_blob(JSContext *ctx, JSValueConst src, int *out_w, int *out_h)
{
    gsize len = 0;
    guint8 *bytes = ns_blob_byte_array(ctx, src, &len);
    if (!bytes) return NULL;
    int w = 0, h = 0;
    gsize stride = 0, buf_len = 0;
    ns_texture_format fmt;
    guint8 *pix = ns_image_decode_bytes_to_pixels(bytes, len, &w, &h,
                                                  &stride, &buf_len, &fmt);
    g_free(bytes);
    if (!pix || w <= 0 || h <= 0 || w > 32767 || h > 32767) {
        g_free(pix);
        return NULL;
    }
    if (stride < (gsize)w * 4u || (gsize)h > buf_len / stride) {
        g_free(pix);
        return NULL;
    }
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        g_free(pix);
        return NULL;
    }
    uint8_t *dst = cairo_image_surface_get_data(surf);
    int dst_stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < h; y++)
        memcpy(dst + (size_t)y * (size_t)dst_stride,
               pix + (size_t)y * stride, (size_t)w * 4u);
    cairo_surface_mark_dirty(surf);
    g_free(pix);
    *out_w = w;
    *out_h = h;
    return surf;
}

/* Rejects the promise with an InvalidStateError DOMException and frees both resolvers. */
static void
ns_reject_image_decode(JSContext *ctx, JSValue resolvers[2])
{
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, g, "DOMException");
    JSValue args[2] = {
        JS_NewString(ctx, "The source image could not be decoded."),
        JS_NewString(ctx, "InvalidStateError"),
    };
    JSValue exc = JS_CallConstructor(ctx, ctor, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    if (JS_IsException(exc) || !JS_IsObject(exc)) {
        if (JS_IsException(exc)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, exc);
        exc = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, exc, "name",
                          JS_NewString(ctx, "InvalidStateError"));
    }
    JS_Call(ctx, resolvers[1], JS_UNDEFINED, 1, &exc);
    JS_FreeValue(ctx, exc);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, g);
    JS_FreeValue(ctx, resolvers[0]);
    JS_FreeValue(ctx, resolvers[1]);
}

/* Throws a DOMException with the given name, falling back to a plain Error. */
static JSValue
ns_canvas_throw_dom(JSContext *ctx, const char *name, const char *msg)
{
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, g, "DOMException");
    JS_FreeValue(ctx, g);
    JSValue args[2] = { JS_NewString(ctx, msg), JS_NewString(ctx, name) };
    JSValue exc = JS_CallConstructor(ctx, ctor, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, ctor);
    if (JS_IsException(exc) || !JS_IsObject(exc)) {
        if (JS_IsException(exc)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, exc);
        exc = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, exc, "name", JS_NewString(ctx, name));
        JS_SetPropertyStr(ctx, exc, "message", JS_NewString(ctx, msg));
    }
    return JS_Throw(ctx, exc);
}

/* createImageBitmap(): builds a bitmap from ImageData, Blob or drawable source, with crop. */
JSValue
ns_window_create_image_bitmap(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val;
    JSValue resolvers[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolvers);
    if (JS_IsException(promise)) return promise;
    if (argc < 1 || !JS_IsObject(argv[0])) {
        ns_js_promise_reject(ctx, resolvers, "createImageBitmap: source required");
        return promise;
    }
    int sw = 0, sh = 0;
    gboolean origin_clean = TRUE;
    cairo_surface_t *surf = NULL;
    JSValue dv = JS_GetPropertyStr(ctx, argv[0], "data");
    gboolean is_imagedata = JS_IsObject(dv);
    JS_FreeValue(ctx, dv);
    gboolean is_blob = FALSE;
    if (!is_imagedata) {
        JSValue bv = JS_GetPropertyStr(ctx, argv[0], "_b");
        is_blob = JS_IsObject(bv);
        JS_FreeValue(ctx, bv);
    }
    if (is_imagedata)
        surf = ns_image_bitmap_from_imagedata(ctx, argv[0], &sw, &sh);
    else if (is_blob)
        surf = ns_image_bitmap_from_blob(ctx, argv[0], &sw, &sh);
    else
        surf = ns_ctx_drawimage_source(ctx, argv[0], &sw, &sh, &origin_clean);
    if (!surf) {
        ns_reject_image_decode(ctx, resolvers);
        return promise;
    }
    int crop = 0;
    int sx = 0, sy = 0, rw = sw, rh = sh;
    if (argc >= 5) {
        JS_ToInt32(ctx, &sx, argv[1]);
        JS_ToInt32(ctx, &sy, argv[2]);
        JS_ToInt32(ctx, &rw, argv[3]);
        JS_ToInt32(ctx, &rh, argv[4]);
        crop = 1;
    }
    if (crop && (rw <= 0 || rh <= 0 || rw > 32767 || rh > 32767)) {
        cairo_surface_destroy(surf);
        ns_js_promise_reject(ctx, resolvers, "createImageBitmap: invalid crop size");
        return promise;
    }
    if (crop) {
        cairo_surface_t *out = ns_image_bitmap_crop(surf, sx, sy, rw, rh);
        cairo_surface_destroy(surf);
        if (!out) {
            ns_js_promise_reject(ctx, resolvers, "createImageBitmap: crop failed");
            return promise;
        }
        surf = out;
        sw = rw; sh = rh;
    }
    JSValue bm = ns_image_bitmap_make(ctx, surf, sw, sh, origin_clean);
    JS_Call(ctx, resolvers[0], JS_UNDEFINED, 1, &bm);
    JS_FreeValue(ctx, bm);
    JS_FreeValue(ctx, resolvers[0]);
    JS_FreeValue(ctx, resolvers[1]);
    return promise;
}

/* Snapshots the OffscreenCanvas surface into a new ImageBitmap, keeping origin-clean. */
static JSValue
ns_offscreen_transferToImageBitmap(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_js *js = js_from_ctx(ctx);
    const ns_node *el = ns_unwrap_element(this_val);
    if (!js || !el) return JS_NULL;
    cairo_surface_t *src = ns_js_canvas_surface(js, el);
    if (!src) return JS_NULL;
    int w = cairo_image_surface_get_width(src);
    int h = cairo_image_surface_get_height(src);
    if (w <= 0 || h <= 0) return JS_NULL;
    cairo_surface_t *copy = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(copy) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(copy);
        return JS_NULL;
    }
    cairo_t *cr = cairo_create(copy);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);
    ns_canvas_state *st = g_hash_table_lookup(js->canvas_states, el);
    return ns_image_bitmap_make(ctx, copy, w, h, !st || st->origin_clean);
}

/* Reads 2D matrix components a..f from an object, defaulting to the identity. */
static void
ns_dommatrix_read(JSContext *ctx, JSValueConst v, double *a, double *b,
                  double *c, double *d, double *e, double *f)
{
    *a = 1; *b = 0; *c = 0; *d = 1; *e = 0; *f = 0;
    if (!JS_IsObject(v)) return;
    JSValue t;
    t = JS_GetPropertyStr(ctx, v, "a"); if (!JS_IsUndefined(t) && !JS_IsNull(t)) JS_ToFloat64(ctx, a, t); JS_FreeValue(ctx, t);
    t = JS_GetPropertyStr(ctx, v, "b"); if (!JS_IsUndefined(t) && !JS_IsNull(t)) JS_ToFloat64(ctx, b, t); JS_FreeValue(ctx, t);
    t = JS_GetPropertyStr(ctx, v, "c"); if (!JS_IsUndefined(t) && !JS_IsNull(t)) JS_ToFloat64(ctx, c, t); JS_FreeValue(ctx, t);
    t = JS_GetPropertyStr(ctx, v, "d"); if (!JS_IsUndefined(t) && !JS_IsNull(t)) JS_ToFloat64(ctx, d, t); JS_FreeValue(ctx, t);
    t = JS_GetPropertyStr(ctx, v, "e"); if (!JS_IsUndefined(t) && !JS_IsNull(t)) JS_ToFloat64(ctx, e, t); JS_FreeValue(ctx, t);
    t = JS_GetPropertyStr(ctx, v, "f"); if (!JS_IsUndefined(t) && !JS_IsNull(t)) JS_ToFloat64(ctx, f, t); JS_FreeValue(ctx, t);
}

/* Stores a..f, the m11..m42 aliases, is2D and isIdentity on a DOMMatrix object. */
static void
ns_dommatrix_write(JSContext *ctx, JSValueConst obj, double a, double b,
                   double c, double d, double e, double f)
{
    JS_SetPropertyStr(ctx, obj, "a",   JS_NewFloat64(ctx, a));
    JS_SetPropertyStr(ctx, obj, "b",   JS_NewFloat64(ctx, b));
    JS_SetPropertyStr(ctx, obj, "c",   JS_NewFloat64(ctx, c));
    JS_SetPropertyStr(ctx, obj, "d",   JS_NewFloat64(ctx, d));
    JS_SetPropertyStr(ctx, obj, "e",   JS_NewFloat64(ctx, e));
    JS_SetPropertyStr(ctx, obj, "f",   JS_NewFloat64(ctx, f));
    JS_SetPropertyStr(ctx, obj, "m11", JS_NewFloat64(ctx, a));
    JS_SetPropertyStr(ctx, obj, "m12", JS_NewFloat64(ctx, b));
    JS_SetPropertyStr(ctx, obj, "m21", JS_NewFloat64(ctx, c));
    JS_SetPropertyStr(ctx, obj, "m22", JS_NewFloat64(ctx, d));
    JS_SetPropertyStr(ctx, obj, "m41", JS_NewFloat64(ctx, e));
    JS_SetPropertyStr(ctx, obj, "m42", JS_NewFloat64(ctx, f));
    JS_SetPropertyStr(ctx, obj, "is2D", JS_TRUE);
    JS_SetPropertyStr(ctx, obj, "isIdentity",
        (a == 1 && b == 0 && c == 0 && d == 1 && e == 0 && f == 0)
        ? JS_TRUE : JS_FALSE);
}

/* DOMMatrix.multiply(): returns a new matrix this x other (post-multiplication). */
static JSValue
ns_dommatrix_multiply(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    double a1, b1, c1, d1, e1, f1, a2, b2, c2, d2, e2, f2;
    ns_dommatrix_read(ctx, this_val, &a1, &b1, &c1, &d1, &e1, &f1);
    if (argc < 1) {
        return ns_dommatrix_make(ctx, a1, b1, c1, d1, e1, f1, FALSE);
    }
    ns_dommatrix_read(ctx, argv[0], &a2, &b2, &c2, &d2, &e2, &f2);
    double a = a1 * a2 + c1 * b2;
    double b = b1 * a2 + d1 * b2;
    double c = a1 * c2 + c1 * d2;
    double d = b1 * c2 + d1 * d2;
    double e = a1 * e2 + c1 * f2 + e1;
    double f = b1 * e2 + d1 * f2 + f1;
    return ns_dommatrix_make(ctx, a, b, c, d, e, f, FALSE);
}

/* DOMMatrix.multiplySelf(): post-multiplies this by other in place and returns this. */
static JSValue
ns_dommatrix_multiplySelf(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    double a1, b1, c1, d1, e1, f1, a2, b2, c2, d2, e2, f2;
    ns_dommatrix_read(ctx, this_val, &a1, &b1, &c1, &d1, &e1, &f1);
    if (argc < 1) return JS_DupValue(ctx, this_val);
    ns_dommatrix_read(ctx, argv[0], &a2, &b2, &c2, &d2, &e2, &f2);
    ns_dommatrix_write(ctx, this_val,
        a1 * a2 + c1 * b2, b1 * a2 + d1 * b2,
        a1 * c2 + c1 * d2, b1 * c2 + d1 * d2,
        a1 * e2 + c1 * f2 + e1, b1 * e2 + d1 * f2 + f1);
    return JS_DupValue(ctx, this_val);
}

/* Returns a new matrix translated by (tx, ty) in the matrix's local coordinate space. */
static JSValue
ns_dommatrix_translate(JSContext *ctx, JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    double tx = argc >= 1 ? ns_arg_d(ctx, argv[0]) : 0;
    double ty = argc >= 2 ? ns_arg_d(ctx, argv[1]) : 0;
    return ns_dommatrix_make(ctx, a, b, c, d, e + a * tx + c * ty,
                             f + b * tx + d * ty, FALSE);
}

/* Returns a new matrix scaled by (sx, sy); sy defaults to sx. */
static JSValue
ns_dommatrix_scale(JSContext *ctx, JSValueConst this_val,
                   int argc, JSValueConst *argv)
{
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    double sx = argc >= 1 ? ns_arg_d(ctx, argv[0]) : 1;
    double sy = argc >= 2 ? ns_arg_d(ctx, argv[1]) : sx;
    return ns_dommatrix_make(ctx, a * sx, b * sx, c * sy, d * sy, e, f, FALSE);
}

/* Returns a new matrix rotated by the given angle in degrees. */
static JSValue
ns_dommatrix_rotate(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    double deg = argc >= 1 ? ns_arg_d(ctx, argv[0]) : 0;
    double r = deg * G_PI / 180.0;
    double cs = cos(r), sn = sin(r);
    double na = a * cs + c * sn;
    double nb = b * cs + d * sn;
    double nc = -a * sn + c * cs;
    double nd = -b * sn + d * cs;
    return ns_dommatrix_make(ctx, na, nb, nc, nd, e, f, FALSE);
}

/* Returns a new inverted matrix, or an all-NaN matrix when singular. */
static JSValue
ns_dommatrix_inverse(JSContext *ctx, JSValueConst this_val,
                     int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    double det = a * d - b * c;
    if (det == 0) {
        JSValue nan = JS_NewFloat64(ctx, NAN);
        JSValue m = ns_dommatrix_make(ctx, NAN, NAN, NAN, NAN, NAN, NAN, FALSE);
        JS_FreeValue(ctx, nan);
        return m;
    }
    double inv = 1.0 / det;
    return ns_dommatrix_make(ctx,
        d * inv, -b * inv, -c * inv, a * inv,
        (c * f - d * e) * inv, (b * e - a * f) * inv, FALSE);
}

/* Inverts the matrix in place (all NaN when singular) and returns this. */
static JSValue
ns_dommatrix_invertSelf(JSContext *ctx, JSValueConst this_val,
                        int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    double det = a * d - b * c;
    if (det == 0) {
        ns_dommatrix_write(ctx, this_val, NAN, NAN, NAN, NAN, NAN, NAN);
    } else {
        double inv = 1.0 / det;
        ns_dommatrix_write(ctx, this_val,
            d * inv, -b * inv, -c * inv, a * inv,
            (c * f - d * e) * inv, (b * e - a * f) * inv);
    }
    return JS_DupValue(ctx, this_val);
}

static void
ns_obj_double(JSContext *ctx, JSValueConst obj, const char *key, double *out)
{
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) JS_ToFloat64(ctx, out, v);
    JS_FreeValue(ctx, v);
}

/* Applies the 2D affine matrix to a DOMPoint-like {x,y,z,w}; z and w pass through. */
static JSValue
ns_dommatrix_transformPoint(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    double px = 0, py = 0, pz = 0, pw = 1;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        ns_obj_double(ctx, argv[0], "x", &px);
        ns_obj_double(ctx, argv[0], "y", &py);
        ns_obj_double(ctx, argv[0], "z", &pz);
        ns_obj_double(ctx, argv[0], "w", &pw);
    }
    JSValue out = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, out, "x", JS_NewFloat64(ctx, a * px + c * py + e * pw));
    JS_SetPropertyStr(ctx, out, "y", JS_NewFloat64(ctx, b * px + d * py + f * pw));
    JS_SetPropertyStr(ctx, out, "z", JS_NewFloat64(ctx, pz));
    JS_SetPropertyStr(ctx, out, "w", JS_NewFloat64(ctx, pw));
    return out;
}

static JSValue
ns_dommatrix_toString(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    double a, b, c, d, e, f;
    ns_dommatrix_read(ctx, this_val, &a, &b, &c, &d, &e, &f);
    char buf[256];
    g_snprintf(buf, sizeof buf, "matrix(%g, %g, %g, %g, %g, %g)",
               a, b, c, d, e, f);
    return JS_NewString(ctx, buf);
}

/* Creates a plain-object 2D DOMMatrix with methods; readonly omits the *Self mutators. */
static JSValue
ns_dommatrix_make(JSContext *ctx, double a, double b, double c, double d,
                  double e, double f, gboolean readonly)
{
    JSValue obj = JS_NewObject(ctx);
    ns_dommatrix_write(ctx, obj, a, b, c, d, e, f);
    ns_bind_fn(ctx, obj, "translatePoint",   ns_dommatrix_transformPoint, 1);
    ns_bind_fn(ctx, obj, "transformPoint",   ns_dommatrix_transformPoint, 1);
    ns_bind_fn(ctx, obj, "multiply",         ns_dommatrix_multiply,       1);
    ns_bind_fn(ctx, obj, "translate",        ns_dommatrix_translate,      3);
    ns_bind_fn(ctx, obj, "scale",            ns_dommatrix_scale,          6);
    ns_bind_fn(ctx, obj, "rotate",           ns_dommatrix_rotate,         3);
    ns_bind_fn(ctx, obj, "inverse",          ns_dommatrix_inverse,        0);
    ns_bind_fn(ctx, obj, "toString",         ns_dommatrix_toString,       0);
    if (!readonly) {
        ns_bind_fn(ctx, obj, "multiplySelf",  ns_dommatrix_multiplySelf,  1);
        ns_bind_fn(ctx, obj, "invertSelf",    ns_dommatrix_invertSelf,    0);
    }
    return obj;
}

/* Builds a DOMMatrix from a 6-element array or a matrix-like object, else identity. */
static JSValue
ns_dommatrix_ctor_impl(JSContext *ctx, int argc, JSValueConst *argv,
                       gboolean readonly)
{
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    if (argc >= 1 && JS_IsArray(argv[0])) {
        uint32_t n = ns_js_array_length(ctx, argv[0]);
        if (n == 6) {
            double v[6];
            for (uint32_t i = 0; i < 6; i++) {
                JSValue e2 = JS_GetPropertyUint32(ctx, argv[0], i);
                JS_ToFloat64(ctx, &v[i], e2);
                JS_FreeValue(ctx, e2);
            }
            a = v[0]; b = v[1]; c = v[2]; d = v[3]; e = v[4]; f = v[5];
        }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        ns_dommatrix_read(ctx, argv[0], &a, &b, &c, &d, &e, &f);
    }
    return ns_dommatrix_make(ctx, a, b, c, d, e, f, readonly);
}

JSValue
ns_window_dommatrix_ctor(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    (void)this_val;
    return ns_dommatrix_ctor_impl(ctx, argc, argv, FALSE);
}

JSValue
ns_window_dommatrix_readonly_ctor(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)this_val;
    return ns_dommatrix_ctor_impl(ctx, argc, argv, TRUE);
}

/* OffscreenCanvas(w, h): backs it with an orphan canvas element plus transfer/blob methods. */
JSValue
ns_window_offscreen_canvas_ctor(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    if (!js_from_ctx(ctx)) return JS_NULL;
    ns_node *el = ns_node_new_element(g_strdup("canvas"));
    int w = 300, h = 150;
    if (argc >= 1) JS_ToInt32(ctx, &w, argv[0]);
    if (argc >= 2) JS_ToInt32(ctx, &h, argv[1]);
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    char buf[16];
    g_snprintf(buf, sizeof buf, "%d", w);
    ns_element_set_attr(el, "width", buf);
    g_snprintf(buf, sizeof buf, "%d", h);
    ns_element_set_attr(el, "height", buf);
    g_hash_table_add(js_from_ctx(ctx)->orphan_nodes, el);
    JSValue obj = ns_make_element(ctx, el);
    ns_bind_fn(ctx, obj, "transferToImageBitmap",
               ns_offscreen_transferToImageBitmap, 0);
    ns_bind_fn(ctx, obj, "convertToBlob",
               ns_offscreen_convertToBlob, 1);
    return obj;
}

/* Parses a canvas width/height attribute (1..8192), falling back to defv when invalid. */
static int
ns_canvas_dim_from_attr(const ns_node *el, const char *name, int defv)
{
    const char *v = ns_element_get_attr(el, name);
    if (!v || !*v) return defv;
    int n = ns_parse_int(v, defv, 0, 8192);
    if (n < 1) return defv;
    return n;
}

static gboolean
ns_canvas_parse_color(const char *s, double *r, double *g, double *b, double *a)
{
    guint8 cr, cg, cb, ca;
    if (!ns_css_parse_color(s, &cr, &cg, &cb, &ca)) return FALSE;
    *r = cr / 255.0;
    *g = cg / 255.0;
    *b = cb / 255.0;
    *a = ca / 255.0;
    return TRUE;
}

/* Returns the element's canvas state, creating it or resetting it when its size changed. */
ns_canvas_state *
ns_canvas_state_for(ns_js *js, const ns_node *el)
{
    if (!js || !el) return NULL;
    if (!js->canvas_states)
        js->canvas_states = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                                  NULL, ns_canvas_state_free);
    ns_canvas_state *st = g_hash_table_lookup(js->canvas_states, el);
    int w = ns_canvas_dim_from_attr(el, "width",  300);
    int h = ns_canvas_dim_from_attr(el, "height", 150);
    if (st && (st->w != w || st->h != h)) {
        ns_canvas_state_reset(js, st, w, h);
    } else if (!st) {
        st = g_new0(ns_canvas_state, 1);
        ns_canvas_state_reset(js, st, w, h);
        g_hash_table_insert(js->canvas_states, (gpointer)el, st);
    }
    return st;
}

cairo_surface_t *
ns_js_canvas_surface(ns_js *js, const ns_node *n)
{
    if (!n) return NULL;
    cairo_surface_t *gl = ns_webgl_canvas_surface(n);
    if (gl) return gl;
    if (!js || !js->canvas_states) return NULL;
    ns_canvas_state *st = g_hash_table_lookup(js->canvas_states, n);
    return st ? st->surf : NULL;
}

/* Resolves a 2D context object's backing canvas state via its _node element. */
static ns_canvas_state *
ns_ctx_state(JSContext *ctx, JSValueConst this_val)
{
    if (!js_from_ctx(ctx)) return NULL;
    JSValue node_v = JS_GetPropertyStr(ctx, this_val, "_node");
    const ns_node *n = ns_unwrap_element(node_v);
    JS_FreeValue(ctx, node_v);
    return ns_canvas_state_for(js_from_ctx(ctx), n);
}

/* Schedules a repaint of the canvas element backing a 2D context object. */
static void
ns_ctx_request_repaint(JSContext *ctx, JSValueConst this_val)
{
    JSValue node_v = JS_GetPropertyStr(ctx, this_val, "_node");
    const ns_node *n = ns_unwrap_element(node_v);
    JS_FreeValue(ctx, node_v);
    ns_js_request_repaint_node(js_from_ctx(ctx), n);
}

typedef struct { double pos, r, g, b, a; } ns_conic_stop;

static int
ns_conic_stop_cmp(const void *pa, const void *pb)
{
    double da = ((const ns_conic_stop *)pa)->pos;
    double db = ((const ns_conic_stop *)pb)->pos;
    return da < db ? -1 : da > db ? 1 : 0;
}

/* Linearly interpolates the color at t across sorted conic gradient stops, clamping at ends. */
static void
ns_conic_color_at(const ns_conic_stop *stops, guint n, double t,
                  double *r, double *g, double *b, double *a)
{
    if (n == 0) { *r = *g = *b = 0; *a = 0; return; }
    if (t <= stops[0].pos) {
        *r = stops[0].r; *g = stops[0].g; *b = stops[0].b; *a = stops[0].a;
        return;
    }
    if (t >= stops[n - 1].pos) {
        *r = stops[n - 1].r; *g = stops[n - 1].g;
        *b = stops[n - 1].b; *a = stops[n - 1].a;
        return;
    }
    for (guint i = 1; i < n; i++) {
        if (t <= stops[i].pos) {
            double span = stops[i].pos - stops[i - 1].pos;
            double f = span > 0 ? (t - stops[i - 1].pos) / span : 0;
            *r = stops[i - 1].r + (stops[i].r - stops[i - 1].r) * f;
            *g = stops[i - 1].g + (stops[i].g - stops[i - 1].g) * f;
            *b = stops[i - 1].b + (stops[i].b - stops[i - 1].b) * f;
            *a = stops[i - 1].a + (stops[i].a - stops[i - 1].a) * f;
            return;
        }
    }
}

/* Approximates a conic gradient as a 256-sector cairo mesh pattern around (cx, cy). */
static cairo_pattern_t *
ns_ctx_build_conic_pattern(JSContext *ctx, JSValueConst obj)
{
    double cx = 0, cy = 0, angle = 0;
    JSValue v;
    v = JS_GetPropertyStr(ctx, obj, "_x0"); JS_ToFloat64(ctx, &cx, v); JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, obj, "_y0"); JS_ToFloat64(ctx, &cy, v); JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, obj, "_angle"); JS_ToFloat64(ctx, &angle, v); JS_FreeValue(ctx, v);

    GArray *sa = g_array_new(FALSE, FALSE, sizeof(ns_conic_stop));
    JSValue stops = JS_GetPropertyStr(ctx, obj, "_stops");
    if (JS_IsArray(stops)) {
        JSValue lenv = JS_GetPropertyStr(ctx, stops, "length");
        uint32_t n = 0; JS_ToUint32(ctx, &n, lenv); JS_FreeValue(ctx, lenv);
        for (uint32_t i = 0; i < n; i++) {
            JSValue s = JS_GetPropertyUint32(ctx, stops, i);
            if (JS_IsObject(s)) {
                ns_conic_stop cs = { 0, 0, 0, 0, 1 };
                JSValue f;
                f = JS_GetPropertyStr(ctx, s, "pos"); JS_ToFloat64(ctx, &cs.pos, f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "r");   JS_ToFloat64(ctx, &cs.r,   f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "g");   JS_ToFloat64(ctx, &cs.g,   f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "b");   JS_ToFloat64(ctx, &cs.b,   f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "a");   JS_ToFloat64(ctx, &cs.a,   f); JS_FreeValue(ctx, f);
                g_array_append_val(sa, cs);
            }
            JS_FreeValue(ctx, s);
        }
    }
    JS_FreeValue(ctx, stops);
    if (sa->len == 0) { g_array_free(sa, TRUE); return NULL; }
    g_array_sort(sa, ns_conic_stop_cmp);
    const ns_conic_stop *cs = &g_array_index(sa, ns_conic_stop, 0);

    cairo_pattern_t *pat = cairo_pattern_create_mesh();
    const int sectors = 256;
    const double radius = 1e5;
    for (int i = 0; i < sectors; i++) {
        double t0 = (double)i / sectors;
        double t1 = (double)(i + 1) / sectors;
        double a0 = angle + t0 * 2.0 * G_PI;
        double a1 = angle + t1 * 2.0 * G_PI;
        double r0, g0, b0, al0, r1, g1, b1, al1;
        ns_conic_color_at(cs, sa->len, t0, &r0, &g0, &b0, &al0);
        ns_conic_color_at(cs, sa->len, t1, &r1, &g1, &b1, &al1);
        cairo_mesh_pattern_begin_patch(pat);
        cairo_mesh_pattern_move_to(pat, cx, cy);
        cairo_mesh_pattern_line_to(pat, cx + radius * cos(a0), cy + radius * sin(a0));
        cairo_mesh_pattern_line_to(pat, cx + radius * cos(a1), cy + radius * sin(a1));
        cairo_mesh_pattern_line_to(pat, cx, cy);
        cairo_mesh_pattern_set_corner_color_rgba(pat, 0, r0, g0, b0, al0);
        cairo_mesh_pattern_set_corner_color_rgba(pat, 1, r0, g0, b0, al0);
        cairo_mesh_pattern_set_corner_color_rgba(pat, 2, r1, g1, b1, al1);
        cairo_mesh_pattern_set_corner_color_rgba(pat, 3, r1, g1, b1, al1);
        cairo_mesh_pattern_end_patch(pat);
    }
    g_array_free(sa, TRUE);
    return pat;
}

/* Builds a cairo pattern from a JS gradient/pattern object; clears origin_clean if tainted. */
static cairo_pattern_t *
ns_ctx_build_pattern(JSContext *ctx, JSValueConst obj, gboolean *origin_clean)
{
    *origin_clean = TRUE;
    if (!JS_IsObject(obj)) return NULL;
    JSValue t = JS_GetPropertyStr(ctx, obj, "_type");
    if (!JS_IsString(t)) { JS_FreeValue(ctx, t); return NULL; }
    const char *type = JS_ToCString(ctx, t);
    JS_FreeValue(ctx, t);
    if (!type) return NULL;
    cairo_pattern_t *pat = NULL;
    if (strcmp(type, "linear") == 0) {
        double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        JSValue v;
        v = JS_GetPropertyStr(ctx, obj, "_x0"); JS_ToFloat64(ctx, &x0, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_y0"); JS_ToFloat64(ctx, &y0, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_x1"); JS_ToFloat64(ctx, &x1, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_y1"); JS_ToFloat64(ctx, &y1, v); JS_FreeValue(ctx, v);
        pat = cairo_pattern_create_linear(x0, y0, x1, y1);
    } else if (strcmp(type, "pattern") == 0) {
        JS_FreeCString(ctx, type);
        JSValue node_v = JS_GetPropertyStr(ctx, obj, "_node");
        int iw = 0, ih = 0;
        cairo_surface_t *img =
            ns_ctx_drawimage_source(ctx, node_v, &iw, &ih, origin_clean);
        JS_FreeValue(ctx, node_v);
        if (!img) return NULL;
        pat = cairo_pattern_create_for_surface(img);
        cairo_surface_destroy(img);
        cairo_extend_t ext = CAIRO_EXTEND_REPEAT;
        JSValue rep_v = JS_GetPropertyStr(ctx, obj, "_rep");
        if (JS_IsString(rep_v)) {
            const char *r = JS_ToCString(ctx, rep_v);
            if (r) {
                if      (!strcmp(r, "repeat-x"))  ext = CAIRO_EXTEND_REPEAT;
                else if (!strcmp(r, "repeat-y"))  ext = CAIRO_EXTEND_REPEAT;
                else if (!strcmp(r, "no-repeat")) ext = CAIRO_EXTEND_NONE;
                else                              ext = CAIRO_EXTEND_REPEAT;
                JS_FreeCString(ctx, r);
            }
        }
        JS_FreeValue(ctx, rep_v);
        cairo_pattern_set_extend(pat, ext);
        JSValue m = JS_GetPropertyStr(ctx, obj, "_matrix");
        if (JS_IsArray(m)) {
            double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
            JSValue vv;
            vv = JS_GetPropertyUint32(ctx, m, 0); JS_ToFloat64(ctx, &a, vv); JS_FreeValue(ctx, vv);
            vv = JS_GetPropertyUint32(ctx, m, 1); JS_ToFloat64(ctx, &b, vv); JS_FreeValue(ctx, vv);
            vv = JS_GetPropertyUint32(ctx, m, 2); JS_ToFloat64(ctx, &c, vv); JS_FreeValue(ctx, vv);
            vv = JS_GetPropertyUint32(ctx, m, 3); JS_ToFloat64(ctx, &d, vv); JS_FreeValue(ctx, vv);
            vv = JS_GetPropertyUint32(ctx, m, 4); JS_ToFloat64(ctx, &e, vv); JS_FreeValue(ctx, vv);
            vv = JS_GetPropertyUint32(ctx, m, 5); JS_ToFloat64(ctx, &f, vv); JS_FreeValue(ctx, vv);
            cairo_matrix_t cm;
            cairo_matrix_init(&cm, a, b, c, d, e, f);
            cairo_matrix_t inv = cm;
            if (cairo_matrix_invert(&inv) == CAIRO_STATUS_SUCCESS)
                cairo_pattern_set_matrix(pat, &inv);
        }
        JS_FreeValue(ctx, m);
        return pat;
    } else if (strcmp(type, "radial") == 0) {
        double x0 = 0, y0 = 0, r0 = 0, x1 = 0, y1 = 0, r1 = 0;
        JSValue v;
        v = JS_GetPropertyStr(ctx, obj, "_x0"); JS_ToFloat64(ctx, &x0, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_y0"); JS_ToFloat64(ctx, &y0, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_r0"); JS_ToFloat64(ctx, &r0, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_x1"); JS_ToFloat64(ctx, &x1, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_y1"); JS_ToFloat64(ctx, &y1, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, obj, "_r1"); JS_ToFloat64(ctx, &r1, v); JS_FreeValue(ctx, v);
        pat = cairo_pattern_create_radial(x0, y0, r0, x1, y1, r1);
    } else if (strcmp(type, "conic") == 0) {
        JS_FreeCString(ctx, type);
        return ns_ctx_build_conic_pattern(ctx, obj);
    }
    JS_FreeCString(ctx, type);
    if (!pat) return NULL;
    JSValue stops = JS_GetPropertyStr(ctx, obj, "_stops");
    if (JS_IsArray(stops)) {
        JSValue lenv = JS_GetPropertyStr(ctx, stops, "length");
        uint32_t n = 0; JS_ToUint32(ctx, &n, lenv); JS_FreeValue(ctx, lenv);
        for (uint32_t i = 0; i < n; i++) {
            JSValue s = JS_GetPropertyUint32(ctx, stops, i);
            if (JS_IsObject(s)) {
                double pos = 0, r = 0, g = 0, b = 0, a = 1;
                JSValue f;
                f = JS_GetPropertyStr(ctx, s, "pos"); JS_ToFloat64(ctx, &pos, f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "r");   JS_ToFloat64(ctx, &r,   f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "g");   JS_ToFloat64(ctx, &g,   f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "b");   JS_ToFloat64(ctx, &b,   f); JS_FreeValue(ctx, f);
                f = JS_GetPropertyStr(ctx, s, "a");   JS_ToFloat64(ctx, &a,   f); JS_FreeValue(ctx, f);
                cairo_pattern_add_color_stop_rgba(pat, pos, r, g, b, a);
            }
            JS_FreeValue(ctx, s);
        }
    }
    JS_FreeValue(ctx, stops);
    return pat;
}

/* Returns the context's globalAlpha clamped to [0, 1]. */
static double
ns_ctx_global_alpha(JSContext *ctx, JSValueConst this_val)
{
    JSValue v = JS_GetPropertyStr(ctx, this_val, "globalAlpha");
    double ga = 1.0;
    JS_ToFloat64(ctx, &ga, v);
    JS_FreeValue(ctx, v);
    if (ga < 0) ga = 0;
    if (ga > 1) ga = 1;
    return ga;
}

/* Maps a globalCompositeOperation keyword to a cairo operator; unknown values give OVER. */
static cairo_operator_t
ns_ctx_parse_composite(const char *s)
{
    if (!s)                                    return CAIRO_OPERATOR_OVER;
    if (!strcmp(s, "source-over"))             return CAIRO_OPERATOR_OVER;
    if (!strcmp(s, "source-in"))               return CAIRO_OPERATOR_IN;
    if (!strcmp(s, "source-out"))              return CAIRO_OPERATOR_OUT;
    if (!strcmp(s, "source-atop"))             return CAIRO_OPERATOR_ATOP;
    if (!strcmp(s, "destination-over"))        return CAIRO_OPERATOR_DEST_OVER;
    if (!strcmp(s, "destination-in"))          return CAIRO_OPERATOR_DEST_IN;
    if (!strcmp(s, "destination-out"))         return CAIRO_OPERATOR_DEST_OUT;
    if (!strcmp(s, "destination-atop"))        return CAIRO_OPERATOR_DEST_ATOP;
    if (!strcmp(s, "lighter"))                 return CAIRO_OPERATOR_ADD;
    if (!strcmp(s, "copy"))                    return CAIRO_OPERATOR_SOURCE;
    if (!strcmp(s, "xor"))                     return CAIRO_OPERATOR_XOR;
    if (!strcmp(s, "multiply"))                return CAIRO_OPERATOR_MULTIPLY;
    if (!strcmp(s, "screen"))                  return CAIRO_OPERATOR_SCREEN;
    if (!strcmp(s, "overlay"))                 return CAIRO_OPERATOR_OVERLAY;
    if (!strcmp(s, "darken"))                  return CAIRO_OPERATOR_DARKEN;
    if (!strcmp(s, "lighten"))                 return CAIRO_OPERATOR_LIGHTEN;
    if (!strcmp(s, "color-dodge"))             return CAIRO_OPERATOR_COLOR_DODGE;
    if (!strcmp(s, "color-burn"))              return CAIRO_OPERATOR_COLOR_BURN;
    if (!strcmp(s, "hard-light"))              return CAIRO_OPERATOR_HARD_LIGHT;
    if (!strcmp(s, "soft-light"))              return CAIRO_OPERATOR_SOFT_LIGHT;
    if (!strcmp(s, "difference"))              return CAIRO_OPERATOR_DIFFERENCE;
    if (!strcmp(s, "exclusion"))               return CAIRO_OPERATOR_EXCLUSION;
    if (!strcmp(s, "hue"))                     return CAIRO_OPERATOR_HSL_HUE;
    if (!strcmp(s, "saturation"))              return CAIRO_OPERATOR_HSL_SATURATION;
    if (!strcmp(s, "color"))                   return CAIRO_OPERATOR_HSL_COLOR;
    if (!strcmp(s, "luminosity"))              return CAIRO_OPERATOR_HSL_LUMINOSITY;
    return CAIRO_OPERATOR_OVER;
}

/* Sets the cairo operator from the context's current globalCompositeOperation. */
static void
ns_ctx_apply_composite(JSContext *ctx, JSValueConst this_val, cairo_t *cr)
{
    JSValue v = JS_GetPropertyStr(ctx, this_val, "globalCompositeOperation");
    cairo_operator_t op = CAIRO_OPERATOR_OVER;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) { op = ns_ctx_parse_composite(s); JS_FreeCString(ctx, s); }
    }
    JS_FreeValue(ctx, v);
    cairo_set_operator(cr, op);
}

/* Returns imageSmoothingEnabled, treating undefined or null as true. */
static gboolean
ns_ctx_image_smoothing(JSContext *ctx, JSValueConst this_val)
{
    JSValue v = JS_GetPropertyStr(ctx, this_val, "imageSmoothingEnabled");
    gboolean on = TRUE;
    if (!JS_IsUndefined(v) && !JS_IsNull(v))
        on = JS_ToBool(ctx, v) ? TRUE : FALSE;
    JS_FreeValue(ctx, v);
    return on;
}

/* Copies JS-side 2D context properties (styles, line, font, shadow, dash) into native state. */
static void
ns_ctx_sync_styles(JSContext *ctx, JSValueConst this_val, ns_canvas_state *st)
{
    JSValue v;
    if (st->fill_pattern) { cairo_pattern_destroy(st->fill_pattern); st->fill_pattern = NULL; }
    if (st->stroke_pattern) { cairo_pattern_destroy(st->stroke_pattern); st->stroke_pattern = NULL; }
    v = JS_GetPropertyStr(ctx, this_val, "fillStyle");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            double r, g, b, a;
            if (ns_canvas_parse_color(s, &r, &g, &b, &a)) {
                st->fill_r = r; st->fill_g = g; st->fill_b = b; st->fill_a = a;
            }
            JS_FreeCString(ctx, s);
        }
    } else if (JS_IsObject(v)) {
        gboolean clean = TRUE;
        st->fill_pattern = ns_ctx_build_pattern(ctx, v, &clean);
        if (!clean) st->origin_clean = FALSE;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "strokeStyle");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            double r, g, b, a;
            if (ns_canvas_parse_color(s, &r, &g, &b, &a)) {
                st->stroke_r = r; st->stroke_g = g; st->stroke_b = b; st->stroke_a = a;
            }
            JS_FreeCString(ctx, s);
        }
    } else if (JS_IsObject(v)) {
        gboolean clean = TRUE;
        st->stroke_pattern = ns_ctx_build_pattern(ctx, v, &clean);
        if (!clean) st->origin_clean = FALSE;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "lineWidth");
    double lw;
    if (JS_ToFloat64(ctx, &lw, v) == 0 && lw > 0) st->line_width = lw;
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "font");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) { g_free(st->font); st->font = g_strdup(s); JS_FreeCString(ctx, s); }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "lineCap");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            if      (strcmp(s, "round")  == 0) cairo_set_line_cap(st->cr, CAIRO_LINE_CAP_ROUND);
            else if (strcmp(s, "square") == 0) cairo_set_line_cap(st->cr, CAIRO_LINE_CAP_SQUARE);
            else                                cairo_set_line_cap(st->cr, CAIRO_LINE_CAP_BUTT);
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "lineJoin");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            if      (strcmp(s, "round") == 0) cairo_set_line_join(st->cr, CAIRO_LINE_JOIN_ROUND);
            else if (strcmp(s, "bevel") == 0) cairo_set_line_join(st->cr, CAIRO_LINE_JOIN_BEVEL);
            else                              cairo_set_line_join(st->cr, CAIRO_LINE_JOIN_MITER);
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "miterLimit");
    double ml;
    if (JS_ToFloat64(ctx, &ml, v) == 0 && ml > 0) cairo_set_miter_limit(st->cr, ml);
    JS_FreeValue(ctx, v);
    st->shadow_r = st->shadow_g = st->shadow_b = 0;
    st->shadow_a = 0;
    st->shadow_blur = st->shadow_ox = st->shadow_oy = 0;
    v = JS_GetPropertyStr(ctx, this_val, "shadowColor");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            double r, g, b, a;
            if (ns_canvas_parse_color(s, &r, &g, &b, &a)) {
                st->shadow_r = r; st->shadow_g = g;
                st->shadow_b = b; st->shadow_a = a;
            }
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "shadowBlur");
    double sb = 0;
    if (JS_ToFloat64(ctx, &sb, v) == 0 && sb >= 0) st->shadow_blur = sb;
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "shadowOffsetX");
    double sox = 0;
    if (JS_ToFloat64(ctx, &sox, v) == 0) st->shadow_ox = sox;
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "shadowOffsetY");
    double soy = 0;
    if (JS_ToFloat64(ctx, &soy, v) == 0) st->shadow_oy = soy;
    JS_FreeValue(ctx, v);
    double dash_offset = 0;
    v = JS_GetPropertyStr(ctx, this_val, "lineDashOffset");
    JS_ToFloat64(ctx, &dash_offset, v);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, this_val, "_dashes");
    if (JS_IsArray(v)) {
        uint32_t n = ns_js_array_length(ctx, v);
        if (n == 0) {
            cairo_set_dash(st->cr, NULL, 0, 0);
        } else {
            if (n > 64) n = 64;
            double dashes[64];
            double dash_sum = 0;
            for (uint32_t i = 0; i < n; i++) {
                JSValue e = JS_GetPropertyUint32(ctx, v, i);
                double d = 0; JS_ToFloat64(ctx, &d, e); JS_FreeValue(ctx, e);
                if (!isfinite(d) || d < 0) d = 0;
                dashes[i] = d;
                dash_sum += d;
            }
            if (!isfinite(dash_offset)) dash_offset = 0;
            if (dash_sum > 0 && isfinite(dash_sum))
                cairo_set_dash(st->cr, dashes, (int)n, dash_offset);
            else
                cairo_set_dash(st->cr, NULL, 0, 0);
        }
    } else {
        cairo_set_dash(st->cr, NULL, 0, 0);
    }
    JS_FreeValue(ctx, v);
}

/* True when the shadow color is visible and an offset or blur is set. */
static gboolean
ns_ctx_has_shadow(const ns_canvas_state *st)
{
    if (!st || st->shadow_a <= 0) return FALSE;
    return st->shadow_ox != 0 || st->shadow_oy != 0 || st->shadow_blur > 0;
}

/* Separable box blur of an ARGB32 buffer in place, radius capped at 64. */
static void
ns_box_blur_argb(uint8_t *data, int w, int h, int stride, int radius)
{
    if (radius <= 0 || w <= 0 || h <= 0) return;
    if (radius > 64) radius = 64;
    int span = radius * 2 + 1;
    uint8_t *tmp = g_try_malloc((size_t)w * (size_t)h * 4u);
    if (!tmp) return;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sa = 0, sr = 0, sg = 0, sb = 0, n = 0;
            for (int k = -radius; k <= radius; k++) {
                int xx = x + k;
                if (xx < 0 || xx >= w) continue;
                const uint8_t *p = data + y * stride + xx * 4;
                sb += p[0]; sg += p[1]; sr += p[2]; sa += p[3];
                n++;
            }
            uint8_t *q = tmp + (y * w + x) * 4;
            q[0] = (uint8_t)(sb / (n ? n : 1));
            q[1] = (uint8_t)(sg / (n ? n : 1));
            q[2] = (uint8_t)(sr / (n ? n : 1));
            q[3] = (uint8_t)(sa / (n ? n : 1));
        }
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sa = 0, sr = 0, sg = 0, sb = 0, n = 0;
            for (int k = -radius; k <= radius; k++) {
                int yy = y + k;
                if (yy < 0 || yy >= h) continue;
                const uint8_t *p = tmp + (yy * w + x) * 4;
                sb += p[0]; sg += p[1]; sr += p[2]; sa += p[3];
                n++;
            }
            uint8_t *q = data + y * stride + x * 4;
            q[0] = (uint8_t)(sb / (n ? n : 1));
            q[1] = (uint8_t)(sg / (n ? n : 1));
            q[2] = (uint8_t)(sr / (n ? n : 1));
            q[3] = (uint8_t)(sa / (n ? n : 1));
        }
    }
    g_free(tmp);
    (void)span;
}

/* Runs draw, first compositing a blurred, tinted offscreen copy as the canvas shadow. */
static void
ns_ctx_with_shadow(ns_canvas_state *st, ns_ctx_drawfn draw, void *ud)
{
    if (!ns_ctx_has_shadow(st)) {
        draw(st->cr, ud);
        return;
    }
    int w = st->w, h = st->h;
    if (w <= 0 || h <= 0) { draw(st->cr, ud); return; }
    cairo_surface_t *off = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(off) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(off);
        draw(st->cr, ud);
        return;
    }
    cairo_t *ocr = cairo_create(off);
    cairo_matrix_t m;
    cairo_get_matrix(st->cr, &m);
    cairo_set_matrix(ocr, &m);
    draw(ocr, ud);
    cairo_destroy(ocr);
    cairo_surface_flush(off);
    uint8_t *data = cairo_image_surface_get_data(off);
    int stride = cairo_image_surface_get_stride(off);
    int sw = cairo_image_surface_get_width(off);
    int sh = cairo_image_surface_get_height(off);
    if (data) {
        for (int y = 0; y < sh; y++) {
            uint8_t *row = data + y * stride;
            for (int x = 0; x < sw; x++) {
                uint8_t a = row[x * 4 + 3];
                uint8_t na = (uint8_t)(a * st->shadow_a);
                row[x * 4 + 0] = (uint8_t)(st->shadow_b * na);
                row[x * 4 + 1] = (uint8_t)(st->shadow_g * na);
                row[x * 4 + 2] = (uint8_t)(st->shadow_r * na);
                row[x * 4 + 3] = na;
            }
        }
        double half_blur = st->shadow_blur * 0.5 + 0.5;
        int radius = half_blur < 64 ? (int)half_blur : 64;
        if (radius > 0)
            ns_box_blur_argb(data, sw, sh, stride, radius);
        cairo_surface_mark_dirty(off);
    }
    cairo_save(st->cr);
    cairo_identity_matrix(st->cr);
    cairo_set_source_surface(st->cr, off, st->shadow_ox, st->shadow_oy);
    cairo_paint(st->cr);
    cairo_restore(st->cr);
    cairo_surface_destroy(off);
    draw(st->cr, ud);
}

/* Sets the cairo source to the fill pattern or fill color scaled by globalAlpha. */
static void
ns_ctx_set_fill_source(JSContext *ctx, JSValueConst this_val, ns_canvas_state *st)
{
    double ga = ns_ctx_global_alpha(ctx, this_val);
    if (st->fill_pattern) cairo_set_source(st->cr, st->fill_pattern);
    else cairo_set_source_rgba(st->cr, st->fill_r, st->fill_g, st->fill_b,
                               st->fill_a * ga);
}

/* Sets the cairo source to the stroke pattern or stroke color scaled by globalAlpha. */
static void
ns_ctx_set_stroke_source(JSContext *ctx, JSValueConst this_val, ns_canvas_state *st)
{
    double ga = ns_ctx_global_alpha(ctx, this_val);
    if (st->stroke_pattern) cairo_set_source(st->cr, st->stroke_pattern);
    else cairo_set_source_rgba(st->cr, st->stroke_r, st->stroke_g, st->stroke_b,
                               st->stroke_a * ga);
}

/* Shadow-aware draw callback filling a rect; offscreen passes use the plain fill color. */
static void
ns_draw_fillrect(cairo_t *cr, void *vud)
{
    ns_draw_rect_ud *u = vud;
    if (cr == u->st->cr) ns_ctx_set_fill_source(u->ctx, u->this_val, u->st);
    else {
        double ga = ns_ctx_global_alpha(u->ctx, u->this_val);
        cairo_set_source_rgba(cr, u->st->fill_r, u->st->fill_g,
                              u->st->fill_b, u->st->fill_a * ga);
    }
    ns_ctx_apply_composite(u->ctx, u->this_val, cr);
    cairo_rectangle(cr, u->x, u->y, u->w, u->h);
    cairo_fill(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
}

/* Shadow-aware draw callback stroking a rect; offscreen passes use the plain stroke color. */
static void
ns_draw_strokerect(cairo_t *cr, void *vud)
{
    ns_draw_rect_ud *u = vud;
    if (cr == u->st->cr) ns_ctx_set_stroke_source(u->ctx, u->this_val, u->st);
    else {
        double ga = ns_ctx_global_alpha(u->ctx, u->this_val);
        cairo_set_source_rgba(cr, u->st->stroke_r, u->st->stroke_g,
                              u->st->stroke_b, u->st->stroke_a * ga);
    }
    ns_ctx_apply_composite(u->ctx, u->this_val, cr);
    cairo_set_line_width(cr, u->lw);
    cairo_rectangle(cr, u->x, u->y, u->w, u->h);
    cairo_stroke(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
}

/* CanvasRenderingContext2D.fillRect() with shadow and composite operation applied. */
static JSValue
ns_ctx_fillRect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    ns_ctx_sync_styles(ctx, this_val, st);
    ns_draw_rect_ud u = {
        .x = ns_arg_d(ctx, argv[0]), .y = ns_arg_d(ctx, argv[1]),
        .w = ns_arg_d(ctx, argv[2]), .h = ns_arg_d(ctx, argv[3]),
        .lw = st->line_width, .ctx = ctx, .this_val = this_val, .st = st,
    };
    ns_ctx_with_shadow(st, ns_draw_fillrect, &u);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

/* CanvasRenderingContext2D.strokeRect() with shadow and composite operation applied. */
static JSValue
ns_ctx_strokeRect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    ns_ctx_sync_styles(ctx, this_val, st);
    ns_draw_rect_ud u = {
        .x = ns_arg_d(ctx, argv[0]), .y = ns_arg_d(ctx, argv[1]),
        .w = ns_arg_d(ctx, argv[2]), .h = ns_arg_d(ctx, argv[3]),
        .lw = st->line_width, .ctx = ctx, .this_val = this_val, .st = st,
    };
    ns_ctx_with_shadow(st, ns_draw_strokerect, &u);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

/* clearRect(): clears the rectangle to transparent black under the current transform. */
static JSValue
ns_ctx_clearRect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_save(st->cr);
    cairo_set_operator(st->cr, CAIRO_OPERATOR_CLEAR);
    cairo_rectangle(st->cr,
        ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]),
        ns_arg_d(ctx, argv[2]), ns_arg_d(ctx, argv[3]));
    cairo_fill(st->cr);
    cairo_restore(st->cr);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

/* Cairo keeps path points in 24.8 fixed point, so a point beyond about
 * 2^23 device pixels wraps around, and filling such a path can crash in
 * Cairo's rasterizer. The distance between two points has to fit too, or
 * the edges between them come out wrong, so page coordinates are held
 * within 2^21 in device space, which covers the current transform as
 * well. A point already in range reaches Cairo unchanged. */
#define NS_CANVAS_COORD_MAX 2097152.0

static void
ns_canvas_bound_point(cairo_t *cr, double *x, double *y)
{
    double dx = *x, dy = *y;
    cairo_user_to_device(cr, &dx, &dy);
    if (!(fabs(dx) > NS_CANVAS_COORD_MAX) && !(fabs(dy) > NS_CANVAS_COORD_MAX))
        return;
    dx = CLAMP(dx, -NS_CANVAS_COORD_MAX, NS_CANVAS_COORD_MAX);
    dy = CLAMP(dy, -NS_CANVAS_COORD_MAX, NS_CANVAS_COORD_MAX);
    cairo_device_to_user(cr, &dx, &dy);
    *x = dx;
    *y = dy;
}

static void
ns_canvas_move_to(cairo_t *cr, double x, double y)
{
    ns_canvas_bound_point(cr, &x, &y);
    cairo_move_to(cr, x, y);
}

static void
ns_canvas_line_to(cairo_t *cr, double x, double y)
{
    ns_canvas_bound_point(cr, &x, &y);
    cairo_line_to(cr, x, y);
}

static void
ns_canvas_curve_to(cairo_t *cr, double x1, double y1,
                   double x2, double y2, double x3, double y3)
{
    ns_canvas_bound_point(cr, &x1, &y1);
    ns_canvas_bound_point(cr, &x2, &y2);
    ns_canvas_bound_point(cr, &x3, &y3);
    cairo_curve_to(cr, x1, y1, x2, y2, x3, y3);
}

/* cairo_append_path() with the same bound: a Path2D's points are in range
 * for the Path2D itself but can land far outside under another transform. */
static void
ns_canvas_append_path(cairo_t *cr, const cairo_path_t *path)
{
    if (path->status != CAIRO_STATUS_SUCCESS) return;
    for (int i = 0; i < path->num_data; i += path->data[i].header.length) {
        const cairo_path_data_t *d = &path->data[i];
        switch (d->header.type) {
        case CAIRO_PATH_MOVE_TO:
            ns_canvas_move_to(cr, d[1].point.x, d[1].point.y);
            break;
        case CAIRO_PATH_LINE_TO:
            ns_canvas_line_to(cr, d[1].point.x, d[1].point.y);
            break;
        case CAIRO_PATH_CURVE_TO:
            ns_canvas_curve_to(cr, d[1].point.x, d[1].point.y,
                               d[2].point.x, d[2].point.y,
                               d[3].point.x, d[3].point.y);
            break;
        case CAIRO_PATH_CLOSE_PATH:
            cairo_close_path(cr);
            break;
        }
    }
}

static JSValue
ns_ctx_beginPath(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) cairo_new_path(st->cr);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_closePath(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) cairo_close_path(st->cr);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_moveTo(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 2) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) ns_canvas_move_to(st->cr, ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]));
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_lineTo(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 2) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) ns_canvas_line_to(st->cr, ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]));
    return JS_UNDEFINED;
}

/* arc(): appends a circular arc; throws IndexSizeError for a negative radius. */
static JSValue
ns_ctx_arc(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 5) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    double x = ns_arg_d(ctx, argv[0]);
    double y = ns_arg_d(ctx, argv[1]);
    double r = ns_arg_d(ctx, argv[2]);
    double a0 = ns_arg_d(ctx, argv[3]);
    double a1 = ns_arg_d(ctx, argv[4]);
    if (r < 0)
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                   "arc radius must not be negative");
    gboolean ccw = argc >= 6 && JS_ToBool(ctx, argv[5]);
    if (ccw) cairo_arc_negative(st->cr, x, y, r, a0, a1);
    else     cairo_arc(st->cr, x, y, r, a0, a1);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_rect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st)
        cairo_rectangle(st->cr,
            ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]),
            ns_arg_d(ctx, argv[2]), ns_arg_d(ctx, argv[3]));
    return JS_UNDEFINED;
}

static gboolean
ns_value_is_path2d(JSValueConst v)
{
    if (!JS_IsObject(v)) return FALSE;
    return JS_GetOpaque(v, ns_path2d_class_id) != NULL;
}

/* Replaces target's current path with a copy of the Path2D's recorded path. */
static void
ns_replay_path2d(cairo_t *target, JSValueConst path_v)
{
    ns_path2d *p = JS_GetOpaque(path_v, ns_path2d_class_id);
    if (!p) return;
    cairo_path_t *cp = cairo_copy_path(p->cr);
    cairo_new_path(target);
    ns_canvas_append_path(target, cp);
    cairo_path_destroy(cp);
}

static cairo_fill_rule_t
ns_parse_fill_rule(const char *s)
{
    if (s && !strcmp(s, "evenodd")) return CAIRO_FILL_RULE_EVEN_ODD;
    return CAIRO_FILL_RULE_WINDING;
}

/* Parses the (path?, fillRule?) overload; swaps in a Path2D and returns the saved path. */
static cairo_path_t *
ns_ctx_prepare_path_and_rule(JSContext *ctx, cairo_t *cr,
                             int argc, JSValueConst *argv)
{
    JSValueConst path_v = JS_UNDEFINED;
    const char *rule_s = NULL;
    if (argc >= 1 && ns_value_is_path2d(argv[0])) {
        path_v = argv[0];
        if (argc >= 2 && JS_IsString(argv[1]))
            rule_s = JS_ToCString(ctx, argv[1]);
    } else if (argc >= 1 && JS_IsString(argv[0])) {
        rule_s = JS_ToCString(ctx, argv[0]);
    }
    cairo_path_t *saved = NULL;
    if (!JS_IsUndefined(path_v)) {
        saved = cairo_copy_path(cr);
        ns_replay_path2d(cr, path_v);
    }
    cairo_set_fill_rule(cr, ns_parse_fill_rule(rule_s));
    if (rule_s) JS_FreeCString(ctx, rule_s);
    return saved;
}

/* Restores a path saved by ns_ctx_prepare_path_and_rule and frees it. */
static void
ns_ctx_restore_path(cairo_t *cr, cairo_path_t *saved)
{
    if (!saved) return;
    cairo_new_path(cr);
    cairo_append_path(cr, saved);
    cairo_path_destroy(saved);
}

/* Shadow-aware callback filling the current path, or the snapshot when offscreen. */
static void
ns_draw_fillpath(cairo_t *cr, void *vud)
{
    ns_draw_path_ud *u = vud;
    if (cr != u->st->cr) {
        cairo_new_path(cr);
        if (u->snapshot) ns_canvas_append_path(cr, u->snapshot);
        cairo_set_source_rgba(cr, u->st->fill_r, u->st->fill_g,
                              u->st->fill_b, u->st->fill_a *
                              ns_ctx_global_alpha(u->ctx, u->this_val));
    } else {
        ns_ctx_set_fill_source(u->ctx, u->this_val, u->st);
    }
    cairo_set_fill_rule(cr, u->fill_rule);
    ns_ctx_apply_composite(u->ctx, u->this_val, cr);
    cairo_fill_preserve(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
}

/* Shadow-aware callback stroking the current path, or the snapshot when offscreen. */
static void
ns_draw_strokepath(cairo_t *cr, void *vud)
{
    ns_draw_path_ud *u = vud;
    if (cr != u->st->cr) {
        cairo_new_path(cr);
        if (u->snapshot) ns_canvas_append_path(cr, u->snapshot);
        cairo_set_source_rgba(cr, u->st->stroke_r, u->st->stroke_g,
                              u->st->stroke_b, u->st->stroke_a *
                              ns_ctx_global_alpha(u->ctx, u->this_val));
    } else {
        ns_ctx_set_stroke_source(u->ctx, u->this_val, u->st);
    }
    ns_ctx_apply_composite(u->ctx, u->this_val, cr);
    cairo_set_line_width(cr, u->lw);
    cairo_stroke_preserve(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
}

/* fill([path], [fillRule]): fills with shadow, keeping the context's own current path. */
static JSValue
ns_ctx_fill(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    ns_ctx_sync_styles(ctx, this_val, st);
    cairo_path_t *saved = ns_ctx_prepare_path_and_rule(ctx, st->cr, argc, argv);
    cairo_path_t *snap = ns_ctx_has_shadow(st) ? cairo_copy_path(st->cr) : NULL;
    ns_draw_path_ud u = {
        .ctx = ctx, .this_val = this_val, .st = st,
        .lw = st->line_width, .snapshot = snap,
        .fill_rule = cairo_get_fill_rule(st->cr),
    };
    ns_ctx_with_shadow(st, ns_draw_fillpath, &u);
    if (snap) cairo_path_destroy(snap);
    ns_ctx_restore_path(st->cr, saved);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

/* stroke([path]): strokes with shadow, keeping the context's own current path. */
static JSValue
ns_ctx_stroke(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    ns_ctx_sync_styles(ctx, this_val, st);
    cairo_path_t *saved = NULL;
    if (argc >= 1 && ns_value_is_path2d(argv[0])) {
        saved = cairo_copy_path(st->cr);
        ns_replay_path2d(st->cr, argv[0]);
    }
    cairo_path_t *snap = ns_ctx_has_shadow(st) ? cairo_copy_path(st->cr) : NULL;
    ns_draw_path_ud u = {
        .ctx = ctx, .this_val = this_val, .st = st,
        .lw = st->line_width, .snapshot = snap,
        .fill_rule = cairo_get_fill_rule(st->cr),
    };
    ns_ctx_with_shadow(st, ns_draw_strokepath, &u);
    if (snap) cairo_path_destroy(snap);
    ns_ctx_restore_path(st->cr, saved);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

static const char *const ns_ctx_attr_names[] = {
    "fillStyle", "strokeStyle", "font", "textAlign", "textBaseline",
    "direction", "globalAlpha", "globalCompositeOperation",
    "shadowColor", "shadowBlur", "shadowOffsetX", "shadowOffsetY",
    "imageSmoothingEnabled", "imageSmoothingQuality",
    "lineWidth", "lineCap", "lineJoin", "miterLimit", "lineDashOffset",
    "filter", "letterSpacing", "wordSpacing",
    "fontKerning", "fontStretch", "fontVariantCaps", "textRendering",
};

static const char *ns_ctx_savable_props[] = {
    "_dashes",
};

/* save(): pushes cairo state and a snapshot of JS-side context attributes. */
static JSValue
ns_ctx_save(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_save(st->cr);
    JSValue stack = JS_GetPropertyStr(ctx, this_val, "_stateStack");
    if (!JS_IsArray(stack)) {
        JS_FreeValue(ctx, stack);
        stack = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, this_val, "_stateStack", JS_DupValue(ctx, stack));
    }
    JSValue snap = JS_NewObject(ctx);
    for (gsize i = 0; i < G_N_ELEMENTS(ns_ctx_attr_names); i++) {
        JSValue v = JS_GetPropertyStr(ctx, this_val, ns_ctx_attr_names[i]);
        JS_SetPropertyStr(ctx, snap, ns_ctx_attr_names[i], v);
    }
    for (gsize i = 0; i < G_N_ELEMENTS(ns_ctx_savable_props); i++) {
        JSValue v = JS_GetPropertyStr(ctx, this_val, ns_ctx_savable_props[i]);
        JS_SetPropertyStr(ctx, snap, ns_ctx_savable_props[i], v);
    }
    uint32_t n = ns_js_array_length(ctx, stack);
    JS_SetPropertyUint32(ctx, stack, n, snap);
    JS_FreeValue(ctx, stack);
    return JS_UNDEFINED;
}

/* restore(): pops the attribute snapshot and cairo state; no-op on an empty stack. */
static JSValue
ns_ctx_restore(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    JSValue stack = JS_GetPropertyStr(ctx, this_val, "_stateStack");
    if (!JS_IsArray(stack)) { JS_FreeValue(ctx, stack); return JS_UNDEFINED; }
    uint32_t n = ns_js_array_length(ctx, stack);
    if (n == 0) { JS_FreeValue(ctx, stack); return JS_UNDEFINED; }
    JSValue snap = JS_GetPropertyUint32(ctx, stack, n - 1);
    for (gsize i = 0; i < G_N_ELEMENTS(ns_ctx_attr_names); i++) {
        JSValue v = JS_GetPropertyStr(ctx, snap, ns_ctx_attr_names[i]);
        JS_SetPropertyStr(ctx, this_val, ns_ctx_attr_names[i], v);
    }
    for (gsize i = 0; i < G_N_ELEMENTS(ns_ctx_savable_props); i++) {
        JSValue v = JS_GetPropertyStr(ctx, snap, ns_ctx_savable_props[i]);
        JS_SetPropertyStr(ctx, this_val, ns_ctx_savable_props[i], v);
    }
    JS_FreeValue(ctx, snap);
    JSAtom len_atom = JS_NewAtom(ctx, "length");
    JS_SetProperty(ctx, stack, len_atom, JS_NewUint32(ctx, n - 1));
    JS_FreeAtom(ctx, len_atom);
    JS_FreeValue(ctx, stack);
    cairo_restore(st->cr);
    return JS_UNDEFINED;
}

/* Scale that stands in for a zero one: small enough that nothing drawn
 * through it reaches a pixel, but invertible, as cairo requires. */
#define NS_CANVAS_DEGENERATE_SCALE 1e-9

/* Sets cr's matrix to m.  Cairo puts a context into a permanent error state
 * (every later draw a no-op) when given a non-invertible matrix, whereas a
 * canvas transform such as scale(0, 0) is legal and only makes draws
 * invisible until the transform is reset, so a singular matrix is nudged
 * to a tiny invertible one. */
static void
ns_canvas_set_matrix(cairo_t *cr, cairo_matrix_t *m)
{
    double det = m->xx * m->yy - m->xy * m->yx;
    if (!isfinite(det) || det == 0) {
        m->xx += NS_CANVAS_DEGENERATE_SCALE;
        m->yy += NS_CANVAS_DEGENERATE_SCALE;
        det = m->xx * m->yy - m->xy * m->yx;
        if (!isfinite(det) || det == 0)
            cairo_matrix_init(m, NS_CANVAS_DEGENERATE_SCALE, 0, 0,
                              NS_CANVAS_DEGENERATE_SCALE, m->x0, m->y0);
    }
    cairo_set_matrix(cr, m);
}

/* Multiplies cr's matrix by m (m applied first), keeping it invertible. */
static void
ns_canvas_apply_matrix(cairo_t *cr, const cairo_matrix_t *m)
{
    cairo_matrix_t cur, out;
    cairo_get_matrix(cr, &cur);
    cairo_matrix_multiply(&out, m, &cur);
    ns_canvas_set_matrix(cr, &out);
}

/* Reads n numeric arguments into v; FALSE if any is NaN or infinite, for
 * which the canvas methods are specified to do nothing. */
static gboolean
ns_canvas_finite_args(JSContext *ctx, int n, JSValueConst *argv, double *v)
{
    for (int i = 0; i < n; i++) {
        v[i] = ns_arg_d(ctx, argv[i]);
        if (!isfinite(v[i])) return FALSE;
    }
    return TRUE;
}

static JSValue
ns_ctx_translate(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    double v[2];
    if (argc < 2 || !ns_canvas_finite_args(ctx, 2, argv, v)) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) cairo_translate(st->cr, v[0], v[1]);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_scale(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    double v[2];
    if (argc < 2 || !ns_canvas_finite_args(ctx, 2, argv, v)) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_matrix_t m;
    cairo_matrix_init_scale(&m, v[0], v[1]);
    ns_canvas_apply_matrix(st->cr, &m);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_rotate(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    double v[1];
    if (argc < 1 || !ns_canvas_finite_args(ctx, 1, argv, v)) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) cairo_rotate(st->cr, v[0]);
    return JS_UNDEFINED;
}

/* Parses a CSS font shorthand into a Pango description; px/pt size, rest as family/style. */
static NsPangoFontDescription *
ns_canvas_font_desc(const char *css_font)
{
    const char *src = css_font && *css_font ? css_font : "10px sans-serif";
    double size_px = 10.0;
    const char *p = src;
    GString *rest = g_string_new(NULL);
    gboolean found_size = FALSE;
    while (*p) {
        while (*p && g_ascii_isspace(*p)) p++;
        const char *start = p;
        while (*p && !g_ascii_isspace(*p)) p++;
        gsize len = (gsize)(p - start);
        if (len == 0) continue;
        if (!found_size && len >= 3 && g_ascii_isdigit(start[0])) {
            char *endp = NULL;
            double v = g_ascii_strtod(start, &endp);
            if (endp && endp > start) {
                gsize used = (gsize)(endp - start);
                if (used + 2 <= len &&
                    (g_ascii_strncasecmp(endp, "px", 2) == 0 ||
                     g_ascii_strncasecmp(endp, "pt", 2) == 0)) {
                    if (g_ascii_strncasecmp(endp, "pt", 2) == 0)
                        v = v * 96.0 / 72.0;
                    size_px = v;
                    found_size = TRUE;
                    continue;
                }
                if (used == len) {
                    size_px = v;
                    found_size = TRUE;
                    continue;
                }
            }
        }
        if (rest->len) g_string_append_c(rest, ' ');
        g_string_append_len(rest, start, len);
    }
    NsPangoFontDescription *desc = ns_pango_font_description_from_string(
        rest->len ? rest->str : "sans-serif");
    g_string_free(rest, TRUE);
    if (size_px <= 0) size_px = 10;
    ns_pango_font_description_set_absolute_size(
        desc, ns_paint_pango_font_size(size_px));
    return desc;
}

static gboolean
ns_ctx_direction_is_rtl(JSContext *ctx, JSValueConst this_val)
{
    JSValue v = JS_GetPropertyStr(ctx, this_val, "direction");
    gboolean rtl = FALSE;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) { rtl = strcmp(s, "rtl") == 0; JS_FreeCString(ctx, s); }
    }
    JS_FreeValue(ctx, v);
    return rtl;
}

/* Lays out text and fills or strokes it per textAlign/textBaseline/direction and maxWidth. */
static void
ns_ctx_paint_text(JSContext *ctx, JSValueConst this_val,
                  ns_canvas_state *st, const char *text,
                  double x, double y, double max_width,
                  gboolean stroke)
{
    NsPangoLayout *layout = ns_pango_cairo_create_layout(st->cr);
    NsPangoFontDescription *desc = ns_canvas_font_desc(st->font);
    ns_pango_layout_set_font_description(layout, desc);
    ns_pango_layout_set_text(layout, text, -1);
    NsPangoRectangle ink, logical;
    ns_pango_layout_get_extents(layout, &ink, &logical);
    double baseline_offset =
        (double)ns_pango_layout_get_baseline(layout) / NS_PANGO_SCALE;
    JSValue baseline_v = JS_GetPropertyStr(ctx, this_val, "textBaseline");
    double dy = 0;
    if (JS_IsString(baseline_v)) {
        const char *bs = JS_ToCString(ctx, baseline_v);
        if (bs) {
            if      (!strcmp(bs, "top"))         dy = 0;
            else if (!strcmp(bs, "hanging"))     dy = -baseline_offset * 0.2;
            else if (!strcmp(bs, "middle"))      dy = -baseline_offset * 0.5;
            else if (!strcmp(bs, "ideographic")) dy = -(double)(logical.y + logical.height) / NS_PANGO_SCALE;
            else                                  dy = -baseline_offset;
            JS_FreeCString(ctx, bs);
        }
    } else {
        dy = -baseline_offset;
    }
    JS_FreeValue(ctx, baseline_v);
    gboolean rtl = ns_ctx_direction_is_rtl(ctx, this_val);
    JSValue align_v = JS_GetPropertyStr(ctx, this_val, "textAlign");
    double dx = 0;
    double tw = (double)logical.width / NS_PANGO_SCALE;
    const char *align = "start";
    char align_buf[16];
    if (JS_IsString(align_v)) {
        const char *as = JS_ToCString(ctx, align_v);
        if (as) {
            g_strlcpy(align_buf, as, sizeof align_buf);
            align = align_buf;
            JS_FreeCString(ctx, as);
        }
    }
    JS_FreeValue(ctx, align_v);
    if      (!strcmp(align, "center"))                       dx = -tw / 2;
    else if (!strcmp(align, "right"))                        dx = -tw;
    else if (!strcmp(align, "left"))                         dx = 0;
    else if (!strcmp(align, "end")   && !rtl)                dx = -tw;
    else if (!strcmp(align, "end")   &&  rtl)                dx = 0;
    else if (!strcmp(align, "start") &&  rtl)                dx = -tw;
    double xscale = 1.0;
    if (max_width > 0 && tw > max_width) xscale = max_width / tw;
    cairo_save(st->cr);
    ns_ctx_apply_composite(ctx, this_val, st->cr);
    cairo_translate(st->cr, x + dx * xscale, y + dy);
    if (xscale < 1.0) cairo_scale(st->cr, xscale, 1.0);
    if (stroke) {
        ns_ctx_set_stroke_source(ctx, this_val, st);
        cairo_set_line_width(st->cr, st->line_width);
        cairo_move_to(st->cr, 0, 0);
        ns_pango_cairo_layout_path(st->cr, layout);
        cairo_stroke(st->cr);
    } else {
        ns_ctx_set_fill_source(ctx, this_val, st);
        cairo_move_to(st->cr, 0, 0);
        ns_pango_cairo_show_layout(st->cr, layout);
    }
    cairo_restore(st->cr);
    ns_pango_font_description_free(desc);
    g_object_unref(layout);
}

/* Shared fillText/strokeText body: syncs styles, paints text and requests repaint. */
static JSValue
ns_ctx_draw_text(JSContext *ctx, JSValueConst this_val, int argc,
                 JSValueConst *argv, gboolean stroke)
{
    if (argc < 3) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    ns_ctx_sync_styles(ctx, this_val, st);
    const char *text = JS_ToCString(ctx, argv[0]);
    if (!text) return JS_UNDEFINED;
    double x = ns_arg_d(ctx, argv[1]);
    double y = ns_arg_d(ctx, argv[2]);
    double mw = argc >= 4 ? ns_arg_d(ctx, argv[3]) : 0;
    ns_ctx_paint_text(ctx, this_val, st, text, x, y, mw, stroke);
    JS_FreeCString(ctx, text);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_fillText(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    return ns_ctx_draw_text(ctx, this_val, argc, argv, FALSE);
}

/* measureText(): returns a TextMetrics-like object from the Pango layout and font metrics. */
static JSValue
ns_ctx_measureText(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    JSValue obj = JS_NewObject(ctx);
    double width = 0, ascent = 0, descent = 0;
    double font_ascent = 0, font_descent = 0;
    ns_canvas_state *st = argc >= 1 ? ns_ctx_state(ctx, this_val) : NULL;
    const char *text = argc >= 1 ? JS_ToCString(ctx, argv[0]) : NULL;
    if (text && st) {
        ns_ctx_sync_styles(ctx, this_val, st);
        NsPangoLayout *layout = ns_pango_cairo_create_layout(st->cr);
        NsPangoFontDescription *desc = ns_canvas_font_desc(st->font);
        ns_pango_layout_set_font_description(layout, desc);
        ns_pango_layout_set_text(layout, text, -1);
        NsPangoRectangle ink, logical;
        ns_pango_layout_get_extents(layout, &ink, &logical);
        double baseline_y = (double)ns_pango_layout_get_baseline(layout);
        width = (double)logical.width / NS_PANGO_SCALE;
        ascent  = (baseline_y - (double)ink.y) / NS_PANGO_SCALE;
        descent = ((double)(ink.y + ink.height) - baseline_y) / NS_PANGO_SCALE;
        if (ascent < 0) ascent = 0;
        if (descent < 0) descent = 0;
        NsPangoContext *pctx = ns_pango_layout_get_context(layout);
        NsPangoFontMetrics *fm = ns_pango_context_get_metrics(pctx, desc, NULL);
        if (fm) {
            font_ascent  = (double)ns_pango_font_metrics_get_ascent(fm)  / NS_PANGO_SCALE;
            font_descent = (double)ns_pango_font_metrics_get_descent(fm) / NS_PANGO_SCALE;
            ns_pango_font_metrics_unref(fm);
        }
        ns_pango_font_description_free(desc);
        g_object_unref(layout);
    }
    if (text) JS_FreeCString(ctx, text);
    JS_SetPropertyStr(ctx, obj, "width", JS_NewFloat64(ctx, width));
    JS_SetPropertyStr(ctx, obj, "actualBoundingBoxLeft",    JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, obj, "actualBoundingBoxRight",   JS_NewFloat64(ctx, width));
    JS_SetPropertyStr(ctx, obj, "actualBoundingBoxAscent",  JS_NewFloat64(ctx, ascent));
    JS_SetPropertyStr(ctx, obj, "actualBoundingBoxDescent", JS_NewFloat64(ctx, descent));
    JS_SetPropertyStr(ctx, obj, "fontBoundingBoxAscent",    JS_NewFloat64(ctx, font_ascent));
    JS_SetPropertyStr(ctx, obj, "fontBoundingBoxDescent",   JS_NewFloat64(ctx, font_descent));
    JS_SetPropertyStr(ctx, obj, "emHeightAscent",           JS_NewFloat64(ctx, font_ascent));
    JS_SetPropertyStr(ctx, obj, "emHeightDescent",          JS_NewFloat64(ctx, font_descent));
    JS_SetPropertyStr(ctx, obj, "hangingBaseline",          JS_NewFloat64(ctx, font_ascent * 0.8));
    JS_SetPropertyStr(ctx, obj, "alphabeticBaseline",       JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, obj, "ideographicBaseline",      JS_NewFloat64(ctx, -font_descent));
    return obj;
}

/* quadraticCurveTo() by converting the quadratic Bezier to an equivalent cubic. */
static JSValue
ns_ctx_quadraticCurveTo(JSContext *ctx, JSValueConst this_val,
                        int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    double cpx = ns_arg_d(ctx, argv[0]), cpy = ns_arg_d(ctx, argv[1]);
    double x   = ns_arg_d(ctx, argv[2]), y   = ns_arg_d(ctx, argv[3]);
    double x0, y0;
    if (!cairo_has_current_point(st->cr))
        ns_canvas_move_to(st->cr, cpx, cpy);
    cairo_get_current_point(st->cr, &x0, &y0);
    ns_canvas_curve_to(st->cr,
                       x0 + 2.0 / 3.0 * (cpx - x0), y0 + 2.0 / 3.0 * (cpy - y0),
                       x  + 2.0 / 3.0 * (cpx - x),  y  + 2.0 / 3.0 * (cpy - y),
                       x, y);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_bezierCurveTo(JSContext *ctx, JSValueConst this_val,
                     int argc, JSValueConst *argv)
{
    if (argc < 6) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) ns_canvas_curve_to(st->cr,
        ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]),
        ns_arg_d(ctx, argv[2]), ns_arg_d(ctx, argv[3]),
        ns_arg_d(ctx, argv[4]), ns_arg_d(ctx, argv[5]));
    return JS_UNDEFINED;
}

/* arcTo(): line to the tangent point plus an arc of radius r tangent to both lines. */
static JSValue
ns_ctx_arcTo(JSContext *ctx, JSValueConst this_val,
             int argc, JSValueConst *argv)
{
    if (argc < 5) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    double x1 = ns_arg_d(ctx, argv[0]), y1 = ns_arg_d(ctx, argv[1]);
    double x2 = ns_arg_d(ctx, argv[2]), y2 = ns_arg_d(ctx, argv[3]);
    double r  = ns_arg_d(ctx, argv[4]);
    if (r < 0)
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                   "arcTo radius must not be negative");
    double x0, y0;
    if (!cairo_has_current_point(st->cr))
        ns_canvas_move_to(st->cr, x1, y1);
    cairo_get_current_point(st->cr, &x0, &y0);
    double a1x = x0 - x1, a1y = y0 - y1;
    double a2x = x2 - x1, a2y = y2 - y1;
    double l1 = hypot(a1x, a1y), l2 = hypot(a2x, a2y);
    if (l1 == 0 || l2 == 0 || r == 0) { ns_canvas_line_to(st->cr, x1, y1); return JS_UNDEFINED; }
    double u1x = a1x / l1, u1y = a1y / l1;
    double u2x = a2x / l2, u2y = a2y / l2;
    double cos_t = u1x * u2x + u1y * u2y;
    if (cos_t >= 1.0 || cos_t <= -1.0) {
        ns_canvas_line_to(st->cr, x1, y1);
        return JS_UNDEFINED;
    }
    double tan_half = sqrt((1 - cos_t) / (1 + cos_t));
    double dist = r / tan_half;
    double t1x = x1 + u1x * dist, t1y = y1 + u1y * dist;
    double t2x = x1 + u2x * dist, t2y = y1 + u2y * dist;
    double bisx = (u1x + u2x), bisy = (u1y + u2y);
    double blen = hypot(bisx, bisy);
    if (blen == 0) { ns_canvas_line_to(st->cr, t1x, t1y); return JS_UNDEFINED; }
    bisx /= blen; bisy /= blen;
    double cdist = sqrt(r * r + dist * dist);
    double cx = x1 + bisx * cdist, cy = y1 + bisy * cdist;
    double ang1 = atan2(t1y - cy, t1x - cx);
    double ang2 = atan2(t2y - cy, t2x - cx);
    double cross = u1x * u2y - u1y * u2x;
    ns_canvas_line_to(st->cr, t1x, t1y);
    if (cross < 0) cairo_arc_negative(st->cr, cx, cy, r, ang1, ang2);
    else           cairo_arc(st->cr, cx, cy, r, ang1, ang2);
    return JS_UNDEFINED;
}

/* ellipse(): rotated, scaled unit arc; throws IndexSizeError on negative radii. */
static JSValue
ns_ctx_ellipse(JSContext *ctx, JSValueConst this_val,
               int argc, JSValueConst *argv)
{
    if (argc < 7) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    double v[7];
    if (!ns_canvas_finite_args(ctx, 7, argv, v)) return JS_UNDEFINED;
    double x = v[0], y = v[1], rx = v[2], ry = v[3], rot = v[4];
    double a0 = v[5], a1 = v[6];
    if (rx < 0 || ry < 0)
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                   "ellipse radius must not be negative");
    gboolean ccw = argc >= 8 && JS_ToBool(ctx, argv[7]);
    cairo_save(st->cr);
    cairo_translate(st->cr, x, y);
    cairo_rotate(st->cr, rot);
    /* A zero radius is legal; cairo rejects a zero scale. */
    cairo_scale(st->cr, rx > 0 ? rx : NS_CANVAS_DEGENERATE_SCALE,
                ry > 0 ? ry : NS_CANVAS_DEGENERATE_SCALE);
    if (ccw) cairo_arc_negative(st->cr, 0, 0, 1.0, a0, a1);
    else     cairo_arc(st->cr, 0, 0, 1.0, a0, a1);
    cairo_restore(st->cr);
    return JS_UNDEFINED;
}

/* clip([path], [fillRule]): intersects the clip with the path, keeping the current path. */
static JSValue
ns_ctx_clip(JSContext *ctx, JSValueConst this_val,
            int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_path_t *saved = ns_ctx_prepare_path_and_rule(ctx, st->cr, argc, argv);
    cairo_clip_preserve(st->cr);
    ns_ctx_restore_path(st->cr, saved);
    return JS_UNDEFINED;
}

/* Reads a..f from a DOMMatrix-like object into a cairo matrix; FALSE if not an object. */
static gboolean
ns_matrix_from_obj(JSContext *ctx, JSValueConst v, cairo_matrix_t *m)
{
    if (!JS_IsObject(v)) return FALSE;
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    JSValue tmp;
    tmp = JS_GetPropertyStr(ctx, v, "a"); JS_ToFloat64(ctx, &a, tmp); JS_FreeValue(ctx, tmp);
    tmp = JS_GetPropertyStr(ctx, v, "b"); JS_ToFloat64(ctx, &b, tmp); JS_FreeValue(ctx, tmp);
    tmp = JS_GetPropertyStr(ctx, v, "c"); JS_ToFloat64(ctx, &c, tmp); JS_FreeValue(ctx, tmp);
    tmp = JS_GetPropertyStr(ctx, v, "d"); JS_ToFloat64(ctx, &d, tmp); JS_FreeValue(ctx, tmp);
    tmp = JS_GetPropertyStr(ctx, v, "e"); JS_ToFloat64(ctx, &e, tmp); JS_FreeValue(ctx, tmp);
    tmp = JS_GetPropertyStr(ctx, v, "f"); JS_ToFloat64(ctx, &f, tmp); JS_FreeValue(ctx, tmp);
    cairo_matrix_init(m, a, b, c, d, e, f);
    return TRUE;
}

/* setTransform(): resets to identity, a DOMMatrix-like object, or six components. */
static JSValue
ns_ctx_setTransform(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_matrix_t m;
    if (argc == 0) {
        cairo_identity_matrix(st->cr);
        return JS_UNDEFINED;
    }
    if (argc == 1) {
        if (!ns_matrix_from_obj(ctx, argv[0], &m)) return JS_UNDEFINED;
        if (!isfinite(m.xx) || !isfinite(m.yx) || !isfinite(m.xy) ||
            !isfinite(m.yy) || !isfinite(m.x0) || !isfinite(m.y0))
            return JS_UNDEFINED;
        ns_canvas_set_matrix(st->cr, &m);
        return JS_UNDEFINED;
    }
    double v[6];
    if (argc < 6 || !ns_canvas_finite_args(ctx, 6, argv, v)) return JS_UNDEFINED;
    cairo_matrix_init(&m, v[0], v[1], v[2], v[3], v[4], v[5]);
    ns_canvas_set_matrix(st->cr, &m);
    return JS_UNDEFINED;
}

/* transform(a..f): multiplies the current transform by the given matrix. */
static JSValue
ns_ctx_transform(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    double v[6];
    if (argc < 6 || !ns_canvas_finite_args(ctx, 6, argv, v)) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_matrix_t m;
    cairo_matrix_init(&m, v[0], v[1], v[2], v[3], v[4], v[5]);
    ns_canvas_apply_matrix(st->cr, &m);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_resetTransform(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st) cairo_identity_matrix(st->cr);
    return JS_UNDEFINED;
}

/* setLineDash(): stores sanitized segments in _dashes, doubling odd-length lists. */
static JSValue
ns_ctx_setLineDash(JSContext *ctx, JSValueConst this_val,
                   int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    JSValue stored = JS_NewArray(ctx);
    if (argc >= 1 && JS_IsArray(argv[0])) {
        uint32_t n = ns_js_array_length(ctx, argv[0]);
        /* Only the first 64 entries are ever applied; bounding n also
         * keeps the doubled-up index below from wrapping. */
        if (n > 64) n = 64;
        uint32_t out = 0;
        gboolean dup = (n % 2 == 1);
        for (uint32_t pass = 0; pass < (dup ? 2u : 1u); pass++) {
            for (uint32_t i = 0; i < n; i++) {
                JSValue e = JS_GetPropertyUint32(ctx, argv[0], i);
                double d = 0;
                JS_ToFloat64(ctx, &d, e);
                JS_FreeValue(ctx, e);
                if (!isfinite(d) || d < 0) d = 0;
                JS_SetPropertyUint32(ctx, stored, out++, JS_NewFloat64(ctx, d));
            }
        }
    }
    JS_SetPropertyStr(ctx, this_val, "_dashes", stored);
    return JS_UNDEFINED;
}

/* getLineDash(): returns a fresh copy of the stored _dashes array. */
static JSValue
ns_ctx_getLineDash(JSContext *ctx, JSValueConst this_val,
                   int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue cur = JS_GetPropertyStr(ctx, this_val, "_dashes");
    if (!JS_IsArray(cur)) {
        JS_FreeValue(ctx, cur);
        return JS_NewArray(ctx);
    }
    uint32_t n = ns_js_array_length(ctx, cur);
    JSValue out = JS_NewArray(ctx);
    for (uint32_t i = 0; i < n; i++) {
        JSValue e = JS_GetPropertyUint32(ctx, cur, i);
        JS_SetPropertyUint32(ctx, out, i, e);
    }
    JS_FreeValue(ctx, cur);
    return out;
}

/* addColorStop(): validates offset and color, then appends the stop to _stops. */
static JSValue
ns_ctx_gradient_addColorStop(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    if (argc < 2) return JS_UNDEFINED;
    double pos = ns_arg_d(ctx, argv[0]);
    if (!(pos >= 0.0 && pos <= 1.0))
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
            "addColorStop offset must be in the range [0, 1]");
    const char *col = JS_ToCString(ctx, argv[1]);
    if (!col)
        return ns_canvas_throw_dom(ctx, "SyntaxError",
            "addColorStop color could not be parsed");
    double r, g, b, a;
    gboolean ok = ns_canvas_parse_color(col, &r, &g, &b, &a);
    JS_FreeCString(ctx, col);
    if (!ok)
        return ns_canvas_throw_dom(ctx, "SyntaxError",
            "addColorStop color could not be parsed");
    JSValue stops = JS_GetPropertyStr(ctx, this_val, "_stops");
    if (!JS_IsArray(stops)) {
        JS_FreeValue(ctx, stops);
        stops = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, this_val, "_stops", JS_DupValue(ctx, stops));
    }
    JSValue lenv = JS_GetPropertyStr(ctx, stops, "length");
    uint32_t n = 0; JS_ToUint32(ctx, &n, lenv); JS_FreeValue(ctx, lenv);
    JSValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "pos", JS_NewFloat64(ctx, pos));
    JS_SetPropertyStr(ctx, entry, "r",   JS_NewFloat64(ctx, r));
    JS_SetPropertyStr(ctx, entry, "g",   JS_NewFloat64(ctx, g));
    JS_SetPropertyStr(ctx, entry, "b",   JS_NewFloat64(ctx, b));
    JS_SetPropertyStr(ctx, entry, "a",   JS_NewFloat64(ctx, a));
    JS_SetPropertyUint32(ctx, stops, n, entry);
    JS_FreeValue(ctx, stops);
    return JS_UNDEFINED;
}

/* Resolves an image source (ImageBitmap, canvas, img) to a surface reference; caller unrefs. */
static cairo_surface_t *
ns_ctx_drawimage_source(JSContext *ctx, JSValueConst src, int *out_w, int *out_h,
                        gboolean *origin_clean)
{
    *origin_clean = TRUE;
    if (!JS_IsObject(src)) return NULL;
    ns_image_bitmap *bm = JS_GetOpaque(src, ns_image_bitmap_class_id);
    if (bm && bm->surf) {
        *out_w = bm->w;
        *out_h = bm->h;
        *origin_clean = bm->origin_clean;
        return cairo_surface_reference(bm->surf);
    }
    const ns_node *n = ns_unwrap_element(src);
    if (!n) {
        JSValue nv = JS_GetPropertyStr(ctx, src, "_node");
        n = ns_unwrap_element(nv);
        JS_FreeValue(ctx, nv);
    }
    if (!n || !n->name) return NULL;
    ns_js *js = js_from_ctx(ctx);
    if (!js) return NULL;
    if (ns_node_is_tag(n, NS_TAG_CANVAS)) {
        /* A WebGL canvas: its drawing buffer, which is always origin-clean
         * (texture uploads from tainted sources are refused). */
        cairo_surface_t *gl = ns_webgl_canvas_surface(n);
        if (gl) {
            *out_w = cairo_image_surface_get_width(gl);
            *out_h = cairo_image_surface_get_height(gl);
            return cairo_surface_reference(gl);
        }
        if (js->canvas_states) {
            ns_canvas_state *st = g_hash_table_lookup(js->canvas_states, n);
            if (st && st->surf) {
                *out_w = st->w;
                *out_h = st->h;
                *origin_clean = st->origin_clean;
                return cairo_surface_reference(st->surf);
            }
        }
        return NULL;
    }
    ns_texture *tex = NULL;
    const ns_image *source = NULL;
    if (js->layout_root) {
        const ns_box *b = ns_box_find_by_dom(js->layout_root, n);
        if (b && b->media) {
            if (ns_node_is_tag(n, NS_TAG_IMG) && b->media->image) {
                const ns_image *im = (const ns_image *)b->media->image;
                if (im->texture) { tex = im->texture; source = im; }
            }
        }
    }
    if (!tex && ns_node_is_tag(n, NS_TAG_VIDEO)) {
        const ns_image *im = ns_media_video_image(js, n);
        if (im && im->texture) { tex = im->texture; source = im; }
    }
    ns_image *im_cache = NULL;
    if (!tex && ns_node_is_tag(n, NS_TAG_IMG)) {
        const ns_image *im = ns_js_image_for_node(js, n);
        if (im && im->texture) {
            tex = im->texture;
            source = im;
            if (!ns_image_is_animation(im)) im_cache = (ns_image *)im;
        }
    }
    if (!tex) return NULL;
    *origin_clean = ns_js_image_origin_clean(js, n, source,
        ns_element_get_attr(n, "crossorigin") != NULL);
    if (im_cache && im_cache->render_surface) {
        cairo_surface_t *cached = im_cache->render_surface;
        *out_w = cairo_image_surface_get_width(cached);
        *out_h = cairo_image_surface_get_height(cached);
        return cairo_surface_reference(cached);
    }
    int iw = ns_texture_get_width(tex);
    int ih = ns_texture_get_height(tex);
    if (iw <= 0 || ih <= 0) return NULL;
    cairo_surface_t *surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    guchar *dst = cairo_image_surface_get_data(surf);
    int dst_stride = cairo_image_surface_get_stride(surf);
    ns_texture_download(tex, dst, (gsize)dst_stride);
    cairo_surface_mark_dirty(surf);
    *out_w = iw;
    *out_h = ih;
    if (im_cache)
        im_cache->render_surface = cairo_surface_reference(surf);
    return surf;
}

/* drawImage() 3/5/9-argument forms; clips to the source rect and taints on cross-origin. */
static JSValue
ns_ctx_drawImage(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx,
            "Failed to execute 'drawImage' on 'CanvasRenderingContext2D': "
            "argument 1 is not a valid image source.");
    if (argc < 3) return JS_UNDEFINED;
    int sw_total = 0, sh_total = 0;
    gboolean origin_clean = TRUE;
    cairo_surface_t *src = ns_ctx_drawimage_source(ctx, argv[0],
                                                   &sw_total, &sh_total,
                                                   &origin_clean);
    if (!src || sw_total <= 0 || sh_total <= 0) {
        if (src) cairo_surface_destroy(src);
        return JS_UNDEFINED;
    }
    double sx, sy, sw, sh, dx, dy, dw, dh;
    if (argc >= 9) {
        sx = ns_arg_d(ctx, argv[1]);
        sy = ns_arg_d(ctx, argv[2]);
        sw = ns_arg_d(ctx, argv[3]);
        sh = ns_arg_d(ctx, argv[4]);
        dx = ns_arg_d(ctx, argv[5]);
        dy = ns_arg_d(ctx, argv[6]);
        dw = ns_arg_d(ctx, argv[7]);
        dh = ns_arg_d(ctx, argv[8]);
    } else if (argc >= 5) {
        sx = 0; sy = 0; sw = sw_total; sh = sh_total;
        dx = ns_arg_d(ctx, argv[1]);
        dy = ns_arg_d(ctx, argv[2]);
        dw = ns_arg_d(ctx, argv[3]);
        dh = ns_arg_d(ctx, argv[4]);
    } else {
        sx = 0; sy = 0; sw = sw_total; sh = sh_total;
        dx = ns_arg_d(ctx, argv[1]);
        dy = ns_arg_d(ctx, argv[2]);
        dw = sw_total; dh = sh_total;
    }
    /* A negative width or height names the rectangle by its other corner. */
    if (sw < 0) { sx += sw; sw = -sw; }
    if (sh < 0) { sy += sh; sh = -sh; }
    if (dw < 0) { dx += dw; dw = -dw; }
    if (dh < 0) { dy += dh; dh = -dh; }
    if (!isfinite(sx) || !isfinite(sy) || !isfinite(sw) || !isfinite(sh) ||
        !isfinite(dx) || !isfinite(dy) || !isfinite(dw) || !isfinite(dh) ||
        sw == 0 || sh == 0 || dw == 0 || dh == 0) {
        cairo_surface_destroy(src);
        return JS_UNDEFINED;
    }
    double ga = ns_ctx_global_alpha(ctx, this_val);
    gboolean smooth = ns_ctx_image_smoothing(ctx, this_val);
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) {
        cairo_surface_destroy(src);
        return JS_UNDEFINED;
    }
    cairo_save(st->cr);
    ns_ctx_apply_composite(ctx, this_val, st->cr);
    cairo_translate(st->cr, dx, dy);
    cairo_scale(st->cr, dw / sw, dh / sh);
    cairo_translate(st->cr, -sx, -sy);
    cairo_rectangle(st->cr, sx, sy, sw, sh);
    cairo_clip(st->cr);
    cairo_set_source_surface(st->cr, src, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(st->cr),
                             smooth ? CAIRO_FILTER_BILINEAR
                                    : CAIRO_FILTER_NEAREST);
    if (ga < 1.0 - 1e-6) cairo_paint_with_alpha(st->cr, ga);
    else                  cairo_paint(st->cr);
    cairo_restore(st->cr);
    cairo_surface_destroy(src);
    if (!origin_clean) st->origin_clean = FALSE;
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

/* createPattern(): returns a pattern descriptor object, or null if the image is unusable. */
static JSValue
ns_ctx_createPattern(JSContext *ctx, JSValueConst this_val,
                     int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_NULL;
    int iw = 0, ih = 0;
    gboolean origin_clean = TRUE;
    cairo_surface_t *probe = ns_ctx_drawimage_source(ctx, argv[0], &iw, &ih,
                                                     &origin_clean);
    if (!probe) return JS_NULL;
    cairo_surface_destroy(probe);
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "_type", JS_NewString(ctx, "pattern"));
    JS_SetPropertyStr(ctx, obj, "_node", JS_DupValue(ctx, argv[0]));
    const char *rep = "repeat";
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *r = JS_ToCString(ctx, argv[1]);
        if (r) {
            if (*r) rep = r;
            JS_SetPropertyStr(ctx, obj, "_rep", JS_NewString(ctx, rep));
            JS_FreeCString(ctx, r);
        } else {
            JS_SetPropertyStr(ctx, obj, "_rep", JS_NewString(ctx, "repeat"));
        }
    } else {
        JS_SetPropertyStr(ctx, obj, "_rep", JS_NewString(ctx, "repeat"));
    }
    return obj;
}

/* createLinearGradient(): returns a gradient descriptor object with addColorStop. */
static JSValue
ns_ctx_createLinearGradient(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 4) return JS_NULL;
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "_type", JS_NewString(ctx, "linear"));
    JS_SetPropertyStr(ctx, obj, "_x0", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[0])));
    JS_SetPropertyStr(ctx, obj, "_y0", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[1])));
    JS_SetPropertyStr(ctx, obj, "_x1", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[2])));
    JS_SetPropertyStr(ctx, obj, "_y1", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[3])));
    JS_SetPropertyStr(ctx, obj, "_stops", JS_NewArray(ctx));
    ns_bind_fn(ctx, obj, "addColorStop", ns_ctx_gradient_addColorStop, 2);
    return obj;
}

/* createRadialGradient(): returns a gradient descriptor; IndexSizeError on negative radii. */
static JSValue
ns_ctx_createRadialGradient(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 6) return JS_NULL;
    double r0 = ns_arg_d(ctx, argv[2]);
    double r1 = ns_arg_d(ctx, argv[5]);
    if (r0 < 0.0 || r1 < 0.0)
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
            "createRadialGradient radius must not be negative");
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "_type", JS_NewString(ctx, "radial"));
    JS_SetPropertyStr(ctx, obj, "_x0", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[0])));
    JS_SetPropertyStr(ctx, obj, "_y0", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[1])));
    JS_SetPropertyStr(ctx, obj, "_r0", JS_NewFloat64(ctx, r0));
    JS_SetPropertyStr(ctx, obj, "_x1", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[3])));
    JS_SetPropertyStr(ctx, obj, "_y1", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[4])));
    JS_SetPropertyStr(ctx, obj, "_r1", JS_NewFloat64(ctx, r1));
    JS_SetPropertyStr(ctx, obj, "_stops", JS_NewArray(ctx));
    ns_bind_fn(ctx, obj, "addColorStop", ns_ctx_gradient_addColorStop, 2);
    return obj;
}

/* createConicGradient(angle, x, y): returns a conic gradient descriptor object. */
static JSValue
ns_ctx_createConicGradient(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 3) return JS_NULL;
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "_type", JS_NewString(ctx, "conic"));
    JS_SetPropertyStr(ctx, obj, "_angle", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[0])));
    JS_SetPropertyStr(ctx, obj, "_x0", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[1])));
    JS_SetPropertyStr(ctx, obj, "_y0", JS_NewFloat64(ctx, ns_arg_d(ctx, argv[2])));
    JS_SetPropertyStr(ctx, obj, "_stops", JS_NewArray(ctx));
    ns_bind_fn(ctx, obj, "addColorStop", ns_ctx_gradient_addColorStop, 2);
    return obj;
}

/* Creates an empty object using ImageData.prototype when the constructor exists. */
static JSValue
ns_image_data_new_object(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "ImageData");
    JSValue proto = JS_IsObject(ctor) ? JS_GetPropertyStr(ctx, ctor, "prototype")
                                      : JS_UNDEFINED;
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, global);
    JSValue obj = JS_IsObject(proto) ? JS_NewObjectProto(ctx, proto)
                                     : JS_NewObject(ctx);
    JS_FreeValue(ctx, proto);
    return obj;
}

/* Builds an ImageData object around data (consumed) with width, height and colorSpace. */
static JSValue
ns_image_data_wrap(JSContext *ctx, int w, int h, JSValue data)
{
    JSValue obj = ns_image_data_new_object(ctx);
    if (JS_IsException(obj)) {
        JS_FreeValue(ctx, data);
        return obj;
    }
    JS_SetPropertyStr(ctx, obj, "width",  JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, obj, "height", JS_NewInt32(ctx, h));
    JS_SetPropertyStr(ctx, obj, "data",   data);
    JS_SetPropertyStr(ctx, obj, "colorSpace", JS_NewString(ctx, "srgb"));
    return obj;
}

/* Creates ImageData of w x h backed by a Uint8ClampedArray copy of rgba, or zeros. */
static JSValue
ns_image_data_make(JSContext *ctx, int w, int h, const uint8_t *rgba)
{
    if (w <= 0 || h <= 0) return JS_NULL;
    if (w > 32767 || h > 32767) return JS_ThrowRangeError(ctx, "ImageData too large");
    size_t n = (size_t)w * (size_t)h * 4u;
    JSValue ab;
    if (rgba) {
        ab = JS_NewArrayBufferCopy(ctx, rgba, n);
    } else {
        uint8_t *zeros = g_try_malloc0(n);
        if (!zeros) return JS_ThrowRangeError(ctx, "ImageData allocation failed");
        ab = JS_NewArrayBufferCopy(ctx, zeros, n);
        g_free(zeros);
    }
    if (JS_IsException(ab)) return ab;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue u8c = JS_GetPropertyStr(ctx, global, "Uint8ClampedArray");
    JS_FreeValue(ctx, global);
    JSValueConst args[1] = { ab };
    JSValue data = JS_CallConstructor(ctx, u8c, 1, args);
    JS_FreeValue(ctx, u8c);
    JS_FreeValue(ctx, ab);
    if (JS_IsException(data)) return data;
    return ns_image_data_wrap(ctx, w, h, data);
}

/* ImageData(w, h) or ImageData(Uint8ClampedArray, w[, h]) with spec size validation. */
static JSValue
ns_image_data_ctor(JSContext *ctx, JSValueConst new_target,
                   int argc, JSValueConst *argv)
{
    (void)new_target;
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "ImageData needs at least 2 arguments");
    if (!JS_IsObject(argv[0])) {
        uint32_t w = 0, h = 0;
        if (JS_ToUint32(ctx, &w, argv[0]) || JS_ToUint32(ctx, &h, argv[1]))
            return JS_EXCEPTION;
        if (w == 0 || h == 0)
            return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                       "ImageData width and height must be nonzero");
        if (w > 32767 || h > 32767)
            return JS_ThrowRangeError(ctx, "ImageData too large");
        return ns_image_data_make(ctx, (int)w, (int)h, NULL);
    }

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue u8c = JS_GetPropertyStr(ctx, global, "Uint8ClampedArray");
    JS_FreeValue(ctx, global);
    int is_u8c = JS_IsInstanceOf(ctx, argv[0], u8c);
    JS_FreeValue(ctx, u8c);
    if (is_u8c < 0)
        return JS_EXCEPTION;
    if (!is_u8c)
        return JS_ThrowTypeError(ctx, "ImageData data must be a Uint8ClampedArray");

    size_t byte_offset = 0, byte_len = 0, bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, argv[0], &byte_offset, &byte_len, &bpe);
    if (JS_IsException(ab))
        return ab;
    JS_FreeValue(ctx, ab);
    uint32_t w = 0;
    if (JS_ToUint32(ctx, &w, argv[1]))
        return JS_EXCEPTION;
    if (byte_len == 0 || byte_len % 4 != 0)
        return ns_canvas_throw_dom(ctx, "InvalidStateError",
                                   "ImageData data length must be a nonzero multiple of 4");
    if (w == 0 || (byte_len / 4) % w != 0)
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                   "ImageData data length is not a multiple of the width");
    size_t h = (byte_len / 4) / w;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        uint32_t want_h = 0;
        if (JS_ToUint32(ctx, &want_h, argv[2]))
            return JS_EXCEPTION;
        if (want_h != h)
            return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                       "ImageData height does not match the data length");
    }
    if (w > 32767 || h > 32767)
        return JS_ThrowRangeError(ctx, "ImageData too large");
    return ns_image_data_wrap(ctx, (int)w, (int)h, JS_DupValue(ctx, argv[0]));
}

/* Defines the global ImageData constructor with a toStringTag-bearing prototype. */
void
ns_image_data_install(JSContext *ctx, JSValueConst global)
{
    JSValue ctor = JS_NewCFunction2(ctx, ns_image_data_ctor, "ImageData", 2,
                                    JS_CFUNC_constructor_or_func, 0);
    JSValue proto = JS_NewObject(ctx);
    JS_SetConstructor(ctx, ctor, proto);
    JSValue sym = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue tst = JS_GetPropertyStr(ctx, sym, "toStringTag");
    JSAtom tag = JS_ValueToAtom(ctx, tst);
    if (tag != JS_ATOM_NULL) {
        JS_DefinePropertyValue(ctx, proto, tag, JS_NewString(ctx, "ImageData"),
                               JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, tag);
    }
    JS_FreeValue(ctx, tst);
    JS_FreeValue(ctx, sym);
    JS_FreeValue(ctx, proto);
    JS_DefinePropertyValueStr(ctx, (JSValue)global, "ImageData", ctor,
                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
}

/* createImageData(w, h) or (imagedata): new zeroed ImageData using absolute dimensions. */
static JSValue
ns_ctx_createImageData(JSContext *ctx, JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1) return JS_NULL;
    int w = 0, h = 0;
    if (JS_IsObject(argv[0]) && !JS_IsNumber(argv[0])) {
        JSValue wv = JS_GetPropertyStr(ctx, argv[0], "width");
        JSValue hv = JS_GetPropertyStr(ctx, argv[0], "height");
        JS_ToInt32(ctx, &w, wv); JS_ToInt32(ctx, &h, hv);
        JS_FreeValue(ctx, wv); JS_FreeValue(ctx, hv);
    } else if (argc >= 2) {
        JS_ToInt32(ctx, &w, argv[0]);
        JS_ToInt32(ctx, &h, argv[1]);
    } else {
        return JS_NULL;
    }
    int64_t aw = w < 0 ? -(int64_t)w : (int64_t)w;
    int64_t ah = h < 0 ? -(int64_t)h : (int64_t)h;
    if (aw == 0 || ah == 0) return JS_NULL;
    if (aw > 32767 || ah > 32767) return JS_ThrowRangeError(ctx, "ImageData too large");
    return ns_image_data_make(ctx, (int)aw, (int)ah, NULL);
}

/* getImageData(): un-premultiplied RGBA copy of a region; SecurityError if canvas tainted. */
static JSValue
ns_ctx_getImageData(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_NULL;
    int sx = 0, sy = 0, sw = 0, sh = 0;
    JS_ToInt32(ctx, &sx, argv[0]);
    JS_ToInt32(ctx, &sy, argv[1]);
    JS_ToInt32(ctx, &sw, argv[2]);
    JS_ToInt32(ctx, &sh, argv[3]);
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (st && !st->origin_clean)
        return ns_throw_security_error(ctx,
            "The canvas has been tainted by cross-origin data.");
    int64_t ox = sx, oy = sy, rw = sw, rh = sh;
    if (rw < 0) { ox += rw; rw = -rw; }
    if (rh < 0) { oy += rh; rh = -rh; }
    if (rw == 0 || rh == 0) {
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue u8c = JS_GetPropertyStr(ctx, global, "Uint8ClampedArray");
        JS_FreeValue(ctx, global);
        JSValueConst zargs[1] = { JS_NewInt32(ctx, 0) };
        JSValue data = JS_CallConstructor(ctx, u8c, 1, zargs);
        JS_FreeValue(ctx, u8c);
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "width",  JS_NewInt32(ctx, sw));
        JS_SetPropertyStr(ctx, obj, "height", JS_NewInt32(ctx, sh));
        JS_SetPropertyStr(ctx, obj, "data",   data);
        return obj;
    }
    if (rw > 32767 || rh > 32767 ||
        (uint64_t)rw * (uint64_t)rh > (uint64_t)G_MAXSIZE / 4u)
        return JS_ThrowRangeError(ctx, "getImageData region too large");
    int dw = (int)rw, dh = (int)rh;
    uint8_t *out = g_try_malloc0((size_t)dw * (size_t)dh * 4u);
    if (!out) return JS_ThrowRangeError(ctx, "getImageData allocation failed");
    cairo_surface_t *surf = (st && st->surf) ? st->surf : NULL;
    const uint8_t *cd = NULL;
    int cw = 0, ch = 0, cs = 0;
    if (surf) {
        cw = cairo_image_surface_get_width(surf);
        ch = cairo_image_surface_get_height(surf);
        cs = cairo_image_surface_get_stride(surf);
        cairo_surface_flush(surf);
        cd = cairo_image_surface_get_data(surf);
    }
    if (cd)
    for (int y = 0; y < dh; y++) {
        int64_t srcy = oy + y;
        for (int x = 0; x < dw; x++) {
            int64_t srcx = ox + x;
            uint8_t *dst = out + ((size_t)y * (size_t)dw + (size_t)x) * 4u;
            if (srcx < 0 || srcy < 0 || srcx >= cw || srcy >= ch) continue;
            const uint8_t *p = cd + (size_t)srcy * (size_t)cs + (size_t)srcx * 4u;
            uint8_t b = p[0], g = p[1], r = p[2], a = p[3];
            if (a == 0) {
                dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 0;
            } else if (a == 255) {
                dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = 255;
            } else {
                dst[0] = (uint8_t)((r * 255 + a / 2) / a);
                dst[1] = (uint8_t)((g * 255 + a / 2) / a);
                dst[2] = (uint8_t)((b * 255 + a / 2) / a);
                dst[3] = a;
            }
        }
    }
    JSValue result = ns_image_data_make(ctx, dw, dh, out);
    g_free(out);
    return result;
}

/* putImageData() with optional dirty rect; premultiplies pixels, ignoring the transform. */
static JSValue
ns_ctx_putImageData(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    if (argc < 3 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    JSValue wv = JS_GetPropertyStr(ctx, argv[0], "width");
    JSValue hv = JS_GetPropertyStr(ctx, argv[0], "height");
    JSValue dv = JS_GetPropertyStr(ctx, argv[0], "data");
    int iw = 0, ih = 0;
    JS_ToInt32(ctx, &iw, wv); JS_ToInt32(ctx, &ih, hv);
    JS_FreeValue(ctx, wv); JS_FreeValue(ctx, hv);
    if (iw <= 0 || ih <= 0) { JS_FreeValue(ctx, dv); return JS_UNDEFINED; }
    if (iw > 32767 || ih > 32767) { JS_FreeValue(ctx, dv); return JS_UNDEFINED; }
    int dx = 0, dy = 0;
    JS_ToInt32(ctx, &dx, argv[1]);
    JS_ToInt32(ctx, &dy, argv[2]);
    int64_t rx = 0, ry = 0, rw = iw, rh = ih;
    if (argc >= 7) {
        int arx = 0, ary = 0, arw = 0, arh = 0;
        JS_ToInt32(ctx, &arx, argv[3]);
        JS_ToInt32(ctx, &ary, argv[4]);
        JS_ToInt32(ctx, &arw, argv[5]);
        JS_ToInt32(ctx, &arh, argv[6]);
        rx = arx; ry = ary; rw = arw; rh = arh;
    }
    if (rw < 0) { rx += rw; rw = -rw; }
    if (rh < 0) { ry += rh; rh = -rh; }
    if (rx < 0)        { rw += rx; rx = 0; }
    if (ry < 0)        { rh += ry; ry = 0; }
    if (rx + rw > iw)  { rw = iw - rx; }
    if (ry + rh > ih)  { rh = ih - ry; }
    if (rw <= 0 || rh <= 0) { JS_FreeValue(ctx, dv); return JS_UNDEFINED; }
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st || !st->surf) { JS_FreeValue(ctx, dv); return JS_UNDEFINED; }
    int cw = cairo_image_surface_get_width(st->surf);
    int ch = cairo_image_surface_get_height(st->surf);
    int cs = cairo_image_surface_get_stride(st->surf);
    cairo_surface_flush(st->surf);
    uint8_t *cd = cairo_image_surface_get_data(st->surf);
    if (!cd) { JS_FreeValue(ctx, dv); return JS_UNDEFINED; }
    size_t byte_offset = 0, byte_len = 0, bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, dv, &byte_offset, &byte_len, &bpe);
    if (JS_IsException(ab)) { JS_FreeValue(ctx, dv); return JS_UNDEFINED; }
    size_t ab_len = 0;
    uint8_t *src = JS_GetArrayBuffer(ctx, &ab_len, ab);
    if (!src || byte_len < (size_t)iw * (size_t)ih * 4u ||
        byte_offset + byte_len > ab_len) {
        JS_FreeValue(ctx, ab); JS_FreeValue(ctx, dv);
        return JS_UNDEFINED;
    }
    src += byte_offset;
    for (int y = 0; y < rh; y++) {
        int64_t dst_y = (int64_t)dy + y;
        if (dst_y < 0 || dst_y >= ch) continue;
        for (int x = 0; x < rw; x++) {
            int64_t dst_x = (int64_t)dx + x;
            if (dst_x < 0 || dst_x >= cw) continue;
            const uint8_t *s = src + ((size_t)(ry + y) * (size_t)iw +
                                      (size_t)(rx + x)) * 4u;
            uint8_t r = s[0], g = s[1], b = s[2], a = s[3];
            uint8_t pr, pg, pb;
            if (a == 0)        { pr = 0; pg = 0; pb = 0; }
            else if (a == 255) { pr = r; pg = g; pb = b; }
            else {
                pr = (uint8_t)((r * a + 127) / 255);
                pg = (uint8_t)((g * a + 127) / 255);
                pb = (uint8_t)((b * a + 127) / 255);
            }
            uint8_t *p = cd + (size_t)dst_y * (size_t)cs +
                              (size_t)dst_x * 4u;
            p[0] = pb; p[1] = pg; p[2] = pr; p[3] = a;
        }
    }
    cairo_surface_mark_dirty(st->surf);
    JS_FreeValue(ctx, ab);
    JS_FreeValue(ctx, dv);
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_strokeText(JSContext *ctx, JSValueConst this_val,
                  int argc, JSValueConst *argv)
{
    return ns_ctx_draw_text(ctx, this_val, argc, argv, TRUE);
}

/* Adds a closed rounded-rect subpath, clamping radii to half the shorter side. */
static void
ns_round_rect_subpath(cairo_t *cr, double x, double y, double w, double h,
                      double rtl, double rtr, double rbr, double rbl)
{
    double aw = fabs(w), ah = fabs(h);
    double max_r = (aw < ah ? aw : ah) / 2.0;
    if (rtl > max_r) rtl = max_r;
    if (rtr > max_r) rtr = max_r;
    if (rbr > max_r) rbr = max_r;
    if (rbl > max_r) rbl = max_r;
    double x2 = x + w, y2 = y + h;
    if (w < 0) { double t = x; x = x2; x2 = t; }
    if (h < 0) { double t = y; y = y2; y2 = t; }
    cairo_new_sub_path(cr);
    cairo_arc(cr, x  + rtl, y  + rtl, rtl, G_PI,        1.5 * G_PI);
    cairo_arc(cr, x2 - rtr, y  + rtr, rtr, 1.5 * G_PI,  0);
    cairo_arc(cr, x2 - rbr, y2 - rbr, rbr, 0,           0.5 * G_PI);
    cairo_arc(cr, x  + rbl, y2 - rbl, rbl, 0.5 * G_PI,  G_PI);
    cairo_close_path(cr);
}

/* Expands a roundRect radii number or 1-4 element list into corners; FALSE if any negative. */
static gboolean
ns_extract_radii(JSContext *ctx, JSValueConst v,
                 double *rtl, double *rtr, double *rbr, double *rbl)
{
    *rtl = *rtr = *rbr = *rbl = 0;
    if (JS_IsArray(v)) {
        uint32_t n = ns_js_array_length(ctx, v);
        double r[4] = { 0, 0, 0, 0 };
        for (uint32_t i = 0; i < n && i < 4; i++) {
            JSValue e = JS_GetPropertyUint32(ctx, v, i);
            JS_ToFloat64(ctx, &r[i], e);
            JS_FreeValue(ctx, e);
        }
        if (n == 1) { *rtl = *rtr = *rbr = *rbl = r[0]; }
        else if (n == 2) { *rtl = *rbr = r[0]; *rtr = *rbl = r[1]; }
        else if (n == 3) { *rtl = r[0]; *rtr = *rbl = r[1]; *rbr = r[2]; }
        else { *rtl = r[0]; *rtr = r[1]; *rbr = r[2]; *rbl = r[3]; }
    } else {
        double r = 0;
        JS_ToFloat64(ctx, &r, v);
        *rtl = *rtr = *rbr = *rbl = r;
    }
    return !(*rtl < 0 || *rtr < 0 || *rbr < 0 || *rbl < 0);
}

/* roundRect(): adds a rounded-rect subpath; RangeError on negative radii. */
static JSValue
ns_ctx_roundRect(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    if (argc < 4) return JS_UNDEFINED;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    double x = ns_arg_d(ctx, argv[0]);
    double y = ns_arg_d(ctx, argv[1]);
    double w = ns_arg_d(ctx, argv[2]);
    double h = ns_arg_d(ctx, argv[3]);
    double rtl = 0, rtr = 0, rbr = 0, rbl = 0;
    if (argc >= 5 && !ns_extract_radii(ctx, argv[4], &rtl, &rtr, &rbr, &rbl))
        return JS_ThrowRangeError(ctx, "roundRect radius must be non-negative");
    ns_round_rect_subpath(st->cr, x, y, w, h, rtl, rtr, rbr, rbl);
    return JS_UNDEFINED;
}

/* reset(): clears the bitmap and restores every context attribute to its default. */
static JSValue
ns_ctx_reset(JSContext *ctx, JSValueConst this_val,
             int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st) return JS_UNDEFINED;
    cairo_save(st->cr);
    cairo_identity_matrix(st->cr);
    cairo_set_operator(st->cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(st->cr);
    cairo_restore(st->cr);
    cairo_identity_matrix(st->cr);
    cairo_new_path(st->cr);
    cairo_reset_clip(st->cr);
    cairo_set_dash(st->cr, NULL, 0, 0);
    cairo_set_line_width(st->cr, 1);
    cairo_set_line_cap(st->cr, CAIRO_LINE_CAP_BUTT);
    cairo_set_line_join(st->cr, CAIRO_LINE_JOIN_MITER);
    cairo_set_miter_limit(st->cr, 10);
    JS_SetPropertyStr(ctx, this_val, "fillStyle", JS_NewString(ctx, "#000"));
    JS_SetPropertyStr(ctx, this_val, "strokeStyle", JS_NewString(ctx, "#000"));
    JS_SetPropertyStr(ctx, this_val, "lineWidth", JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, this_val, "lineCap", JS_NewString(ctx, "butt"));
    JS_SetPropertyStr(ctx, this_val, "lineJoin", JS_NewString(ctx, "miter"));
    JS_SetPropertyStr(ctx, this_val, "miterLimit", JS_NewFloat64(ctx, 10));
    JS_SetPropertyStr(ctx, this_val, "globalAlpha", JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, this_val, "globalCompositeOperation",
                      JS_NewString(ctx, "source-over"));
    JS_SetPropertyStr(ctx, this_val, "shadowColor",
                      JS_NewString(ctx, "rgba(0,0,0,0)"));
    JS_SetPropertyStr(ctx, this_val, "shadowBlur", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, this_val, "shadowOffsetX", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, this_val, "shadowOffsetY", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, this_val, "lineDashOffset", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, this_val, "font", JS_NewString(ctx, "10px sans-serif"));
    JS_SetPropertyStr(ctx, this_val, "textAlign", JS_NewString(ctx, "start"));
    JS_SetPropertyStr(ctx, this_val, "textBaseline", JS_NewString(ctx, "alphabetic"));
    JS_SetPropertyStr(ctx, this_val, "direction", JS_NewString(ctx, "ltr"));
    JS_SetPropertyStr(ctx, this_val, "imageSmoothingEnabled", JS_TRUE);
    JS_SetPropertyStr(ctx, this_val, "_dashes", JS_NewArray(ctx));
    g_free(st->font);
    st->font = g_strdup("10px sans-serif");
    st->fill_r = st->fill_g = st->fill_b = 0; st->fill_a = 1;
    st->stroke_r = st->stroke_g = st->stroke_b = 0; st->stroke_a = 1;
    st->line_width = 1;
    if (st->fill_pattern)   { cairo_pattern_destroy(st->fill_pattern);   st->fill_pattern = NULL; }
    if (st->stroke_pattern) { cairo_pattern_destroy(st->stroke_pattern); st->stroke_pattern = NULL; }
    st->shadow_r = st->shadow_g = st->shadow_b = 0;
    st->shadow_a = 0; st->shadow_blur = 0;
    st->shadow_ox = st->shadow_oy = 0;
    ns_ctx_request_repaint(ctx, this_val);
    return JS_UNDEFINED;
}

/* getTransform(): returns the current cairo matrix as a new DOMMatrix. */
static JSValue
ns_ctx_getTransform(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    cairo_matrix_t m = { 1, 0, 0, 1, 0, 0 };
    if (st) cairo_get_matrix(st->cr, &m);
    return ns_dommatrix_make(ctx, m.xx, m.yx, m.xy, m.yy, m.x0, m.y0, FALSE);
}

/* isPointInPath([path], x, y, [fillRule]) via cairo_in_fill, preserving the current path. */
static JSValue
ns_ctx_isPointInPath(JSContext *ctx, JSValueConst this_val,
                     int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st || argc < 2) return JS_FALSE;
    int i = 0;
    cairo_path_t *saved = NULL;
    if (ns_value_is_path2d(argv[0])) {
        if (argc < 3) return JS_FALSE;
        saved = cairo_copy_path(st->cr);
        ns_replay_path2d(st->cr, argv[0]);
        i = 1;
    }
    double x = ns_arg_d(ctx, argv[i]);
    double y = ns_arg_d(ctx, argv[i + 1]);
    const char *rule_s = NULL;
    if (argc > i + 2 && JS_IsString(argv[i + 2]))
        rule_s = JS_ToCString(ctx, argv[i + 2]);
    cairo_fill_rule_t prev_rule = cairo_get_fill_rule(st->cr);
    cairo_set_fill_rule(st->cr, ns_parse_fill_rule(rule_s));
    if (rule_s) JS_FreeCString(ctx, rule_s);
    cairo_bool_t in = cairo_in_fill(st->cr, x, y);
    cairo_set_fill_rule(st->cr, prev_rule);
    ns_ctx_restore_path(st->cr, saved);
    return in ? JS_TRUE : JS_FALSE;
}

/* isPointInStroke([path], x, y) via cairo_in_stroke with the current line width. */
static JSValue
ns_ctx_isPointInStroke(JSContext *ctx, JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    ns_canvas_state *st = ns_ctx_state(ctx, this_val);
    if (!st || argc < 2) return JS_FALSE;
    ns_ctx_sync_styles(ctx, this_val, st);
    int i = 0;
    cairo_path_t *saved = NULL;
    if (ns_value_is_path2d(argv[0])) {
        if (argc < 3) return JS_FALSE;
        saved = cairo_copy_path(st->cr);
        ns_replay_path2d(st->cr, argv[0]);
        i = 1;
    }
    double x = ns_arg_d(ctx, argv[i]);
    double y = ns_arg_d(ctx, argv[i + 1]);
    cairo_set_line_width(st->cr, st->line_width);
    cairo_bool_t in = cairo_in_stroke(st->cr, x, y);
    ns_ctx_restore_path(st->cr, saved);
    return in ? JS_TRUE : JS_FALSE;
}

/* Fetches the Path2D's recording context into out; throws TypeError if not a Path2D. */
static JSValue
ns_path2d_get_cr(JSContext *ctx, JSValueConst this_val, cairo_t **out)
{
    ns_path2d *p = JS_GetOpaque(this_val, ns_path2d_class_id);
    if (!p) return JS_ThrowTypeError(ctx, "Path2D expected");
    *out = p->cr;
    return JS_UNDEFINED;
}

static JSValue
ns_path2d_moveTo(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 2) return JS_UNDEFINED;
    ns_canvas_move_to(cr, ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]));
    return JS_UNDEFINED;
}

/* Path2D.lineTo(), implicitly moving to the point when there is no current point. */
static JSValue
ns_path2d_lineTo(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 2) return JS_UNDEFINED;
    if (!cairo_has_current_point(cr))
        ns_canvas_move_to(cr, ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]));
    ns_canvas_line_to(cr, ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]));
    return JS_UNDEFINED;
}

static JSValue
ns_path2d_closePath(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    cairo_close_path(cr);
    return JS_UNDEFINED;
}

static JSValue
ns_path2d_bezierCurveTo(JSContext *ctx, JSValueConst this_val,
                        int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 6) return JS_UNDEFINED;
    ns_canvas_curve_to(cr,
        ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]),
        ns_arg_d(ctx, argv[2]), ns_arg_d(ctx, argv[3]),
        ns_arg_d(ctx, argv[4]), ns_arg_d(ctx, argv[5]));
    return JS_UNDEFINED;
}

/* Path2D.quadraticCurveTo() by converting the quadratic Bezier to a cubic. */
static JSValue
ns_path2d_quadraticCurveTo(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 4) return JS_UNDEFINED;
    double cpx = ns_arg_d(ctx, argv[0]), cpy = ns_arg_d(ctx, argv[1]);
    double x   = ns_arg_d(ctx, argv[2]), y   = ns_arg_d(ctx, argv[3]);
    double x0, y0;
    if (!cairo_has_current_point(cr)) ns_canvas_move_to(cr, cpx, cpy);
    cairo_get_current_point(cr, &x0, &y0);
    ns_canvas_curve_to(cr,
                       x0 + 2.0 / 3.0 * (cpx - x0), y0 + 2.0 / 3.0 * (cpy - y0),
                       x  + 2.0 / 3.0 * (cpx - x),  y  + 2.0 / 3.0 * (cpy - y),
                       x, y);
    return JS_UNDEFINED;
}

static JSValue
ns_path2d_arc(JSContext *ctx, JSValueConst this_val,
              int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 5) return JS_UNDEFINED;
    double x = ns_arg_d(ctx, argv[0]);
    double y = ns_arg_d(ctx, argv[1]);
    double r = ns_arg_d(ctx, argv[2]);
    double a0 = ns_arg_d(ctx, argv[3]);
    double a1 = ns_arg_d(ctx, argv[4]);
    gboolean ccw = argc >= 6 && JS_ToBool(ctx, argv[5]);
    if (ccw) cairo_arc_negative(cr, x, y, r, a0, a1);
    else     cairo_arc(cr, x, y, r, a0, a1);
    return JS_UNDEFINED;
}

/* Path2D.arcTo(): tangent line plus an arc of radius r fitted between the two lines. */
static JSValue
ns_path2d_arcTo(JSContext *ctx, JSValueConst this_val,
                int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 5) return JS_UNDEFINED;
    double x1 = ns_arg_d(ctx, argv[0]), y1 = ns_arg_d(ctx, argv[1]);
    double x2 = ns_arg_d(ctx, argv[2]), y2 = ns_arg_d(ctx, argv[3]);
    double r  = ns_arg_d(ctx, argv[4]);
    if (!cairo_has_current_point(cr)) ns_canvas_move_to(cr, x1, y1);
    double x0, y0;
    cairo_get_current_point(cr, &x0, &y0);
    double a1x = x0 - x1, a1y = y0 - y1;
    double a2x = x2 - x1, a2y = y2 - y1;
    double l1 = hypot(a1x, a1y), l2 = hypot(a2x, a2y);
    if (l1 == 0 || l2 == 0 || r == 0) { ns_canvas_line_to(cr, x1, y1); return JS_UNDEFINED; }
    double u1x = a1x / l1, u1y = a1y / l1;
    double u2x = a2x / l2, u2y = a2y / l2;
    double cos_t = u1x * u2x + u1y * u2y;
    if (cos_t >= 1.0 || cos_t <= -1.0) { ns_canvas_line_to(cr, x1, y1); return JS_UNDEFINED; }
    double tan_half = sqrt((1 - cos_t) / (1 + cos_t));
    double dist = r / tan_half;
    double t1x = x1 + u1x * dist, t1y = y1 + u1y * dist;
    double t2x = x1 + u2x * dist, t2y = y1 + u2y * dist;
    double bisx = (u1x + u2x), bisy = (u1y + u2y);
    double blen = hypot(bisx, bisy);
    if (blen == 0) { ns_canvas_line_to(cr, t1x, t1y); return JS_UNDEFINED; }
    bisx /= blen; bisy /= blen;
    double cdist = sqrt(r * r + dist * dist);
    double cx = x1 + bisx * cdist, cy = y1 + bisy * cdist;
    double ang1 = atan2(t1y - cy, t1x - cx);
    double ang2 = atan2(t2y - cy, t2x - cx);
    double cross = u1x * u2y - u1y * u2x;
    ns_canvas_line_to(cr, t1x, t1y);
    if (cross < 0) cairo_arc_negative(cr, cx, cy, r, ang1, ang2);
    else           cairo_arc(cr, cx, cy, r, ang1, ang2);
    (void)t2x; (void)t2y;
    return JS_UNDEFINED;
}

/* Path2D.ellipse(): appends a rotated, scaled unit-circle arc. */
static JSValue
ns_path2d_ellipse(JSContext *ctx, JSValueConst this_val,
                  int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    double v[7];
    if (argc < 7 || !ns_canvas_finite_args(ctx, 7, argv, v)) return JS_UNDEFINED;
    double x = v[0], y = v[1], rx = v[2], ry = v[3], rot = v[4];
    double a0 = v[5], a1 = v[6];
    if (rx < 0 || ry < 0)
        return ns_canvas_throw_dom(ctx, "IndexSizeError",
                                   "ellipse radius must not be negative");
    gboolean ccw = argc >= 8 && JS_ToBool(ctx, argv[7]);
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_rotate(cr, rot);
    cairo_scale(cr, rx > 0 ? rx : NS_CANVAS_DEGENERATE_SCALE,
                ry > 0 ? ry : NS_CANVAS_DEGENERATE_SCALE);
    if (ccw) cairo_arc_negative(cr, 0, 0, 1.0, a0, a1);
    else     cairo_arc(cr, 0, 0, 1.0, a0, a1);
    cairo_restore(cr);
    return JS_UNDEFINED;
}

static JSValue
ns_path2d_rect(JSContext *ctx, JSValueConst this_val,
               int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 4) return JS_UNDEFINED;
    cairo_rectangle(cr,
        ns_arg_d(ctx, argv[0]), ns_arg_d(ctx, argv[1]),
        ns_arg_d(ctx, argv[2]), ns_arg_d(ctx, argv[3]));
    return JS_UNDEFINED;
}

/* Path2D.roundRect(); RangeError on negative radii. */
static JSValue
ns_path2d_roundRect(JSContext *ctx, JSValueConst this_val,
                    int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 4) return JS_UNDEFINED;
    double x = ns_arg_d(ctx, argv[0]);
    double y = ns_arg_d(ctx, argv[1]);
    double w = ns_arg_d(ctx, argv[2]);
    double h = ns_arg_d(ctx, argv[3]);
    double rtl = 0, rtr = 0, rbr = 0, rbl = 0;
    if (argc >= 5 && !ns_extract_radii(ctx, argv[4], &rtl, &rtr, &rbr, &rbl))
        return JS_ThrowRangeError(ctx, "roundRect radius must be non-negative");
    ns_round_rect_subpath(cr, x, y, w, h, rtl, rtr, rbr, rbl);
    return JS_UNDEFINED;
}

/* Path2D.addPath(path, [matrix]): appends another path, optionally transformed. */
static JSValue
ns_path2d_addPath(JSContext *ctx, JSValueConst this_val,
                  int argc, JSValueConst *argv)
{
    cairo_t *cr = NULL;
    JSValue err = ns_path2d_get_cr(ctx, this_val, &cr);
    if (JS_IsException(err)) return err;
    if (argc < 1 || !ns_value_is_path2d(argv[0])) return JS_UNDEFINED;
    ns_path2d *src = JS_GetOpaque(argv[0], ns_path2d_class_id);
    if (!src) return JS_UNDEFINED;
    cairo_path_t *cp = cairo_copy_path(src->cr);
    cairo_save(cr);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1], "a"); JS_ToFloat64(ctx, &a, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "b"); JS_ToFloat64(ctx, &b, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "c"); JS_ToFloat64(ctx, &c, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "d"); JS_ToFloat64(ctx, &d, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "e"); JS_ToFloat64(ctx, &e, v); JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "f"); JS_ToFloat64(ctx, &f, v); JS_FreeValue(ctx, v);
        cairo_matrix_t m;
        cairo_matrix_init(&m, a, b, c, d, e, f);
        cairo_transform(cr, &m);
    }
    ns_canvas_append_path(cr, cp);
    cairo_path_destroy(cp);
    cairo_restore(cr);
    return JS_UNDEFINED;
}

static void
ns_path2d_attach_methods(JSContext *ctx, JSValueConst obj)
{
    ns_bind_fn(ctx, obj, "moveTo",          ns_path2d_moveTo,          2);
    ns_bind_fn(ctx, obj, "lineTo",          ns_path2d_lineTo,          2);
    ns_bind_fn(ctx, obj, "closePath",       ns_path2d_closePath,       0);
    ns_bind_fn(ctx, obj, "bezierCurveTo",   ns_path2d_bezierCurveTo,   6);
    ns_bind_fn(ctx, obj, "quadraticCurveTo",ns_path2d_quadraticCurveTo,4);
    ns_bind_fn(ctx, obj, "arc",             ns_path2d_arc,             6);
    ns_bind_fn(ctx, obj, "arcTo",           ns_path2d_arcTo,           5);
    ns_bind_fn(ctx, obj, "ellipse",         ns_path2d_ellipse,         8);
    ns_bind_fn(ctx, obj, "rect",            ns_path2d_rect,            4);
    ns_bind_fn(ctx, obj, "roundRect",       ns_path2d_roundRect,       5);
    ns_bind_fn(ctx, obj, "addPath",         ns_path2d_addPath,         2);
}

/* Skips whitespace and commas in SVG path data. */
static const char *
ns_svg_skip_ws(const char *p)
{
    while (*p && (g_ascii_isspace(*p) || *p == ',')) p++;
    return p;
}

/* Reads the next number from SVG path data, advancing *pp; FALSE if none. */
static gboolean
ns_svg_read_number(const char **pp, double *out)
{
    const char *p = ns_svg_skip_ws(*pp);
    char *end = NULL;
    double v = g_ascii_strtod(p, &end);
    if (end == p) return FALSE;
    *out = v;
    *pp = end;
    return TRUE;
}

/* Appends an SVG elliptical arc using the SVG 1.1 endpoint-to-center conversion (F.6.5). */
static void
ns_path2d_arc_svg(cairo_t *cr, double x1, double y1,
                  double rx, double ry, double phi_deg,
                  gboolean large_arc, gboolean sweep,
                  double x2, double y2)
{
    if (rx == 0 || ry == 0) { ns_canvas_line_to(cr, x2, y2); return; }
    rx = fabs(rx); ry = fabs(ry);
    double phi = phi_deg * G_PI / 180.0;
    double cos_phi = cos(phi), sin_phi = sin(phi);
    double dx = (x1 - x2) / 2.0, dy = (y1 - y2) / 2.0;
    double x1p =  cos_phi * dx + sin_phi * dy;
    double y1p = -sin_phi * dx + cos_phi * dy;
    double rx2 = rx * rx, ry2 = ry * ry;
    double x1p2 = x1p * x1p, y1p2 = y1p * y1p;
    double radii_check = x1p2 / rx2 + y1p2 / ry2;
    if (radii_check > 1) {
        double s = sqrt(radii_check);
        rx *= s; ry *= s; rx2 = rx * rx; ry2 = ry * ry;
    }
    double sign = (large_arc == sweep) ? -1.0 : 1.0;
    double denom = rx2 * y1p2 + ry2 * x1p2;
    double frac = (rx2 * ry2 - denom) / denom;
    if (frac < 0) frac = 0;
    double factor = sign * sqrt(frac);
    double cxp = factor * (rx * y1p) / ry;
    double cyp = factor * -(ry * x1p) / rx;
    double cx = cos_phi * cxp - sin_phi * cyp + (x1 + x2) / 2.0;
    double cy = sin_phi * cxp + cos_phi * cyp + (y1 + y2) / 2.0;
    double a1 = atan2((y1p - cyp) / ry, (x1p - cxp) / rx);
    double a2 = atan2((-y1p - cyp) / ry, (-x1p - cxp) / rx);
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, phi);
    cairo_scale(cr, rx, ry);
    if (sweep) {
        if (a2 < a1) a2 += 2 * G_PI;
        cairo_arc(cr, 0, 0, 1.0, a1, a2);
    } else {
        if (a2 > a1) a2 -= 2 * G_PI;
        cairo_arc_negative(cr, 0, 0, 1.0, a1, a2);
    }
    cairo_restore(cr);
}

/* Parses SVG path data (MLHVZCSQTA, abs/rel) into cairo path ops; stops at bad input. */
static void
ns_path2d_parse_svg(cairo_t *cr, const char *d)
{
    if (!d) return;
    const char *p = d;
    double cx = 0, cy = 0;
    double sx = 0, sy = 0;
    double last_cx = 0, last_cy = 0;
    double last_qx = 0, last_qy = 0;
    char prev_cmd = 0;
    char cmd = 0;
    while (*p) {
        p = ns_svg_skip_ws(p);
        if (!*p) break;
        if (g_ascii_isalpha(*p)) {
            cmd = *p++;
        } else if (cmd == 0) {
            break;
        } else if (cmd == 'M') {
            cmd = 'L';
        } else if (cmd == 'm') {
            cmd = 'l';
        } else if (cmd == 'Z' || cmd == 'z') {
            break;
        }
        double x, y, x1, y1, x2, y2, rx, ry, rot, large, sweep;
        gboolean rel = g_ascii_islower(cmd);
        switch (cmd) {
        case 'M': case 'm':
            if (!ns_svg_read_number(&p, &x) || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x += cx; y += cy; }
            ns_canvas_move_to(cr, x, y);
            cx = x; cy = y; sx = x; sy = y;
            break;
        case 'L': case 'l':
            if (!ns_svg_read_number(&p, &x) || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x += cx; y += cy; }
            ns_canvas_line_to(cr, x, y);
            cx = x; cy = y;
            break;
        case 'H': case 'h':
            if (!ns_svg_read_number(&p, &x)) return;
            if (rel) x += cx;
            ns_canvas_line_to(cr, x, cy);
            cx = x;
            break;
        case 'V': case 'v':
            if (!ns_svg_read_number(&p, &y)) return;
            if (rel) y += cy;
            ns_canvas_line_to(cr, cx, y);
            cy = y;
            break;
        case 'Z': case 'z':
            cairo_close_path(cr);
            cx = sx; cy = sy;
            break;
        case 'C': case 'c':
            if (!ns_svg_read_number(&p, &x1) || !ns_svg_read_number(&p, &y1) ||
                !ns_svg_read_number(&p, &x2) || !ns_svg_read_number(&p, &y2) ||
                !ns_svg_read_number(&p, &x)  || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy; }
            ns_canvas_curve_to(cr, x1, y1, x2, y2, x, y);
            last_cx = x2; last_cy = y2;
            cx = x; cy = y;
            break;
        case 'S': case 's':
            if (!ns_svg_read_number(&p, &x2) || !ns_svg_read_number(&p, &y2) ||
                !ns_svg_read_number(&p, &x)  || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
            if (prev_cmd == 'C' || prev_cmd == 'c' ||
                prev_cmd == 'S' || prev_cmd == 's') {
                x1 = 2 * cx - last_cx; y1 = 2 * cy - last_cy;
            } else { x1 = cx; y1 = cy; }
            ns_canvas_curve_to(cr, x1, y1, x2, y2, x, y);
            last_cx = x2; last_cy = y2;
            cx = x; cy = y;
            break;
        case 'Q': case 'q':
            if (!ns_svg_read_number(&p, &x1) || !ns_svg_read_number(&p, &y1) ||
                !ns_svg_read_number(&p, &x)  || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x1 += cx; y1 += cy; x += cx; y += cy; }
            ns_canvas_curve_to(cr,
                cx + 2.0 / 3.0 * (x1 - cx), cy + 2.0 / 3.0 * (y1 - cy),
                x  + 2.0 / 3.0 * (x1 - x),  y  + 2.0 / 3.0 * (y1 - y),
                x, y);
            last_qx = x1; last_qy = y1;
            cx = x; cy = y;
            break;
        case 'T': case 't':
            if (!ns_svg_read_number(&p, &x)  || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x += cx; y += cy; }
            if (prev_cmd == 'Q' || prev_cmd == 'q' ||
                prev_cmd == 'T' || prev_cmd == 't') {
                x1 = 2 * cx - last_qx; y1 = 2 * cy - last_qy;
            } else { x1 = cx; y1 = cy; }
            ns_canvas_curve_to(cr,
                cx + 2.0 / 3.0 * (x1 - cx), cy + 2.0 / 3.0 * (y1 - cy),
                x  + 2.0 / 3.0 * (x1 - x),  y  + 2.0 / 3.0 * (y1 - y),
                x, y);
            last_qx = x1; last_qy = y1;
            cx = x; cy = y;
            break;
        case 'A': case 'a':
            if (!ns_svg_read_number(&p, &rx)    || !ns_svg_read_number(&p, &ry) ||
                !ns_svg_read_number(&p, &rot)   ||
                !ns_svg_read_number(&p, &large) || !ns_svg_read_number(&p, &sweep) ||
                !ns_svg_read_number(&p, &x)     || !ns_svg_read_number(&p, &y)) return;
            if (rel) { x += cx; y += cy; }
            ns_path2d_arc_svg(cr, cx, cy, rx, ry, rot,
                              large != 0, sweep != 0, x, y);
            cx = x; cy = y;
            break;
        default:
            return;
        }
        prev_cmd = cmd;
    }
}

/* Path2D([path | svgPathData]): new path on a recording surface, copied or parsed. */
JSValue
ns_path2d_ctor(JSContext *ctx, JSValueConst this_val,
               int argc, JSValueConst *argv)
{
    (void)this_val;
    ns_path2d *p = g_new0(ns_path2d, 1);
    p->rs = cairo_recording_surface_create(CAIRO_CONTENT_COLOR_ALPHA, NULL);
    p->cr = cairo_create(p->rs);
    JSValue obj = JS_NewObjectClass(ctx, ns_path2d_class_id);
    JS_SetOpaque(obj, p);
    ns_path2d_attach_methods(ctx, obj);
    if (argc >= 1 && ns_value_is_path2d(argv[0])) {
        ns_path2d *src = JS_GetOpaque(argv[0], ns_path2d_class_id);
        if (src) {
            cairo_path_t *cp = cairo_copy_path(src->cr);
            cairo_append_path(p->cr, cp);
            cairo_path_destroy(cp);
        }
    } else if (argc >= 1 && JS_IsString(argv[0])) {
        const char *d = JS_ToCString(ctx, argv[0]);
        if (d) { ns_path2d_parse_svg(p->cr, d); JS_FreeCString(ctx, d); }
    }
    return obj;
}

/* getContextAttributes(): returns stored _attrs or default 2D attributes. */
static JSValue
ns_ctx_get_attrs(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue saved = JS_GetPropertyStr(ctx, this_val, "_attrs");
    if (JS_IsObject(saved)) return saved;
    JS_FreeValue(ctx, saved);
    JSValue out = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, out, "alpha", JS_TRUE);
    JS_SetPropertyStr(ctx, out, "colorSpace", JS_NewString(ctx, "srgb"));
    JS_SetPropertyStr(ctx, out, "desynchronized", JS_FALSE);
    JS_SetPropertyStr(ctx, out, "willReadFrequently", JS_FALSE);
    return out;
}

static JSValue
ns_ctx_is_context_lost(JSContext *ctx, JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_FALSE;
}

static JSValue
ns_ctx_draw_focus_if_needed(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}

/* Serializes a canvas colour as the spec does (#rrggbb, or rgba() when not opaque);
 * undefined when the value does not parse, so the setter keeps the old colour. */
static JSValue
ns_ctx_serialize_color(JSContext *ctx, JSValueConst value)
{
    const char *s = JS_ToCString(ctx, value);
    if (!s) return JS_EXCEPTION;
    guint8 r, g, b, a;
    gboolean ok = ns_css_parse_color(s, &r, &g, &b, &a);
    JS_FreeCString(ctx, s);
    if (!ok) return JS_UNDEFINED;
    char out[64];
    if (a == 255) {
        g_snprintf(out, sizeof out, "#%02x%02x%02x", r, g, b);
    } else {
        /* Two decimals when they round-trip to the same 8-bit alpha, else three. */
        double alpha = round(a / 255.0 * 100) / 100;
        if ((int)lround(alpha * 255) != a) alpha = round(a / 255.0 * 1000) / 1000;
        char abuf[G_ASCII_DTOSTR_BUF_SIZE];
        g_ascii_formatd(abuf, sizeof abuf, "%g", alpha);
        g_snprintf(out, sizeof out, "rgba(%d, %d, %d, %s)", r, g, b, abuf);
    }
    return JS_NewString(ctx, out);
}

/* Gets or sets a context attribute in a hidden "\xff"-prefixed backing property. */
static JSValue
ns_ctx_attr_slot(JSContext *ctx, JSValueConst this_val, int magic,
                 JSValueConst *set)
{
    if (magic < 0 || magic >= (int)G_N_ELEMENTS(ns_ctx_attr_names))
        return JS_UNDEFINED;
    char key[64];
    g_snprintf(key, sizeof key, "\xff%s", ns_ctx_attr_names[magic]);
    if (!set) return JS_GetPropertyStr(ctx, this_val, key);
    const char *name = ns_ctx_attr_names[magic];
    gboolean is_color = strcmp(name, "shadowColor") == 0;
    gboolean is_style = !is_color && (strcmp(name, "fillStyle") == 0 ||
                                      strcmp(name, "strokeStyle") == 0);
    if ((is_color || is_style) && !(is_style && JS_IsObject(*set))) {
        JSValue color = ns_ctx_serialize_color(ctx, *set);
        if (JS_IsException(color)) return color;
        if (!JS_IsUndefined(color)) JS_SetPropertyStr(ctx, this_val, key, color);
        return JS_UNDEFINED;
    }
    JS_SetPropertyStr(ctx, this_val, key, JS_DupValue(ctx, *set));
    return JS_UNDEFINED;
}

static JSValue
ns_ctx_attr_get(JSContext *ctx, JSValueConst this_val, int argc,
                JSValueConst *argv, int magic)
{
    (void)argc; (void)argv;
    return ns_ctx_attr_slot(ctx, this_val, magic, NULL);
}

static JSValue
ns_ctx_attr_set(JSContext *ctx, JSValueConst this_val, int argc,
                JSValueConst *argv, int magic)
{
    if (argc < 1) return JS_UNDEFINED;
    return ns_ctx_attr_slot(ctx, this_val, magic, &argv[0]);
}

typedef struct {
    const char  *name;
    JSCFunction *fn;
    int          length;
} ns_ctx_method_def;

static const ns_ctx_method_def ns_ctx_methods[] = {
    { "fillRect", ns_ctx_fillRect, 4 },
    { "strokeRect", ns_ctx_strokeRect, 4 },
    { "clearRect", ns_ctx_clearRect, 4 },
    { "beginPath", ns_ctx_beginPath, 0 },
    { "closePath", ns_ctx_closePath, 0 },
    { "moveTo", ns_ctx_moveTo, 2 },
    { "lineTo", ns_ctx_lineTo, 2 },
    { "arc", ns_ctx_arc, 6 },
    { "rect", ns_ctx_rect, 4 },
    { "roundRect", ns_ctx_roundRect, 5 },
    { "fill", ns_ctx_fill, 2 },
    { "stroke", ns_ctx_stroke, 1 },
    { "save", ns_ctx_save, 0 },
    { "restore", ns_ctx_restore, 0 },
    { "reset", ns_ctx_reset, 0 },
    { "translate", ns_ctx_translate, 2 },
    { "scale", ns_ctx_scale, 2 },
    { "rotate", ns_ctx_rotate, 1 },
    { "fillText", ns_ctx_fillText, 4 },
    { "strokeText", ns_ctx_strokeText, 4 },
    { "measureText", ns_ctx_measureText, 1 },
    { "clip", ns_ctx_clip, 2 },
    { "isPointInPath", ns_ctx_isPointInPath, 4 },
    { "isPointInStroke", ns_ctx_isPointInStroke, 3 },
    { "drawImage", ns_ctx_drawImage, 9 },
    { "arcTo", ns_ctx_arcTo, 5 },
    { "quadraticCurveTo", ns_ctx_quadraticCurveTo, 4 },
    { "bezierCurveTo", ns_ctx_bezierCurveTo, 6 },
    { "ellipse", ns_ctx_ellipse, 8 },
    { "setTransform", ns_ctx_setTransform, 6 },
    { "transform", ns_ctx_transform, 6 },
    { "resetTransform", ns_ctx_resetTransform, 0 },
    { "getTransform", ns_ctx_getTransform, 0 },
    { "setLineDash", ns_ctx_setLineDash, 1 },
    { "getLineDash", ns_ctx_getLineDash, 0 },
    { "createLinearGradient", ns_ctx_createLinearGradient, 4 },
    { "createRadialGradient", ns_ctx_createRadialGradient, 6 },
    { "createConicGradient", ns_ctx_createConicGradient, 3 },
    { "createPattern", ns_ctx_createPattern, 2 },
    { "createImageData", ns_ctx_createImageData, 2 },
    { "getImageData", ns_ctx_getImageData, 4 },
    { "putImageData", ns_ctx_putImageData, 7 },
    { "getContextAttributes", ns_ctx_get_attrs, 0 },
    { "isContextLost", ns_ctx_is_context_lost, 0 },
    { "drawFocusIfNeeded", ns_ctx_draw_focus_if_needed, 2 },
};

/* Prototype method trampoline; counts in-flight calls and drops retired contexts at zero. */
static JSValue
ns_ctx_method(JSContext *ctx, JSValueConst this_val, int argc,
              JSValueConst *argv, int magic)
{
    ns_js *js = js_from_ctx(ctx);
    if (js) js->canvas_calls++;
    JSValue ret = ns_ctx_methods[magic].fn(ctx, this_val, argc, argv);
    if (js && --js->canvas_calls == 0 && js->canvas_retired)
        g_ptr_array_set_size(js->canvas_retired, 0);
    return ret;
}

/* Returns the CanvasRenderingContext2D prototype, installing accessors and methods once. */
static JSValue
ns_ctx_prototype(JSContext *ctx)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "CanvasRenderingContext2D");
    JSValue proto = JS_IsObject(ctor)
        ? JS_GetPropertyStr(ctx, ctor, "prototype") : JS_UNDEFINED;
    JS_FreeValue(ctx, ctor);
    gboolean fresh = !JS_IsObject(proto);
    if (fresh) {
        JS_FreeValue(ctx, proto);
        proto = JS_NewObject(ctx);
    }
    JSValue probe = JS_GetPropertyStr(ctx, proto, "fillRect");
    gboolean ready = JS_IsFunction(ctx, probe);
    JS_FreeValue(ctx, probe);
    if (ready) {
        JS_FreeValue(ctx, global);
        return proto;
    }

    for (gsize i = 0; i < G_N_ELEMENTS(ns_ctx_attr_names); i++) {
        JSAtom atom = JS_NewAtom(ctx, ns_ctx_attr_names[i]);
        JS_DefinePropertyGetSet(ctx, proto, atom,
            JS_NewCFunctionMagic(ctx, ns_ctx_attr_get, ns_ctx_attr_names[i],
                                 0, JS_CFUNC_generic_magic, (int)i),
            JS_NewCFunctionMagic(ctx, ns_ctx_attr_set, ns_ctx_attr_names[i],
                                 1, JS_CFUNC_generic_magic, (int)i),
            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, atom);
    }
    for (gsize i = 0; i < G_N_ELEMENTS(ns_ctx_methods); i++)
        JS_SetPropertyStr(ctx, proto, ns_ctx_methods[i].name,
            JS_NewCFunctionMagic(ctx, ns_ctx_method, ns_ctx_methods[i].name,
                                 ns_ctx_methods[i].length,
                                 JS_CFUNC_generic_magic, (int)i));
    if (fresh)
        ns_make_interface_object(ctx, global, "CanvasRenderingContext2D", proto);
    JS_FreeValue(ctx, global);
    return proto;
}

/* canvas.getContext("2d", attrs): creates a 2D context object; null for other types. */
JSValue
ns_element_getContext(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    const ns_node *el = ns_unwrap_element(this_val);
    if (!el || !js_from_ctx(ctx)) return JS_NULL;
    int webgl_version = 0;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *t = JS_ToCString(ctx, argv[0]);
        gboolean is_2d = !t || strcmp(t, "2d") == 0;
        if (t && (strcmp(t, "webgl") == 0 ||
                  strcmp(t, "experimental-webgl") == 0))
            webgl_version = 1;
#ifndef NS_HAVE_CGL
        /* Apple's OpenGL stops at 4.1 and cannot compile GLSL ES 3.00. */
        else if (t && strcmp(t, "webgl2") == 0)
            webgl_version = 2;
#endif
        if (t) JS_FreeCString(ctx, t);
        if (!is_2d && !webgl_version) return JS_NULL;
    }
    ns_js *cjs = js_from_ctx(ctx);
    /* A canvas has one context type for life: the first getContext() wins. */
    JSValue kind_v = JS_GetPropertyStr(ctx, this_val, "__nd_context_kind");
    int kind = 0;
    JS_ToInt32(ctx, &kind, kind_v);
    JS_FreeValue(ctx, kind_v);
    if (webgl_version) {
        if (kind == 1 || cjs->worker_host) return JS_NULL;
        JSValue gl = ns_webgl_get_context(ctx, cjs, this_val, el, webgl_version,
                                          argc >= 2 ? argv[1] : JS_UNDEFINED);
        if (JS_IsObject(gl)) {
            JS_DefinePropertyValueStr(ctx, this_val, "__nd_context_kind",
                                      JS_NewInt32(ctx, 2), 0);
            /* The context object must live as long as its canvas does. */
            JS_DefinePropertyValueStr(ctx, this_val, "__nd_context",
                                      JS_DupValue(ctx, gl), 0);
        }
        return gl;
    }
    if (kind == 2) return JS_NULL;
    ns_canvas_state *st = ns_canvas_state_for(cjs, el);
    if (!st) return JS_NULL;
    JS_DefinePropertyValueStr(ctx, this_val, "__nd_context_kind",
                              JS_NewInt32(ctx, 1), 0);
    JSValue attrs = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, attrs, "alpha", JS_TRUE);
    JS_SetPropertyStr(ctx, attrs, "colorSpace", JS_NewString(ctx, "srgb"));
    JS_SetPropertyStr(ctx, attrs, "desynchronized", JS_FALSE);
    JS_SetPropertyStr(ctx, attrs, "willReadFrequently", JS_FALSE);
    gboolean opaque = FALSE;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue av = JS_GetPropertyStr(ctx, argv[1], "alpha");
        if (!JS_IsUndefined(av)) {
            gboolean alpha = JS_ToBool(ctx, av) ? TRUE : FALSE;
            opaque = !alpha;
            JS_SetPropertyStr(ctx, attrs, "alpha", alpha ? JS_TRUE : JS_FALSE);
        }
        JS_FreeValue(ctx, av);
        JSValue wv = JS_GetPropertyStr(ctx, argv[1], "willReadFrequently");
        if (JS_ToBool(ctx, wv))
            JS_SetPropertyStr(ctx, attrs, "willReadFrequently", JS_TRUE);
        JS_FreeValue(ctx, wv);
        JSValue cv = JS_GetPropertyStr(ctx, argv[1], "colorSpace");
        if (JS_IsString(cv))
            JS_SetPropertyStr(ctx, attrs, "colorSpace", JS_DupValue(ctx, cv));
        JS_FreeValue(ctx, cv);
    }
    if (opaque && st->surf) {
        cairo_t *cr = cairo_create(st->surf);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_set_source_rgba(cr, 0, 0, 0, 1);
        cairo_paint(cr);
        cairo_destroy(cr);
    }
    JSValue proto = ns_ctx_prototype(ctx);
    JSValue obj = JS_IsObject(proto) ? JS_NewObjectProto(ctx, proto)
                                     : JS_NewObject(ctx);
    JS_FreeValue(ctx, proto);
    JS_SetPropertyStr(ctx, obj, "_node", JS_DupValue(ctx, this_val));
    JS_SetPropertyStr(ctx, obj, "_attrs", attrs);
    JS_SetPropertyStr(ctx, obj, "canvas", JS_DupValue(ctx, this_val));
    JS_SetPropertyStr(ctx, obj, "fillStyle",   JS_NewString(ctx, "#000"));
    JS_SetPropertyStr(ctx, obj, "strokeStyle", JS_NewString(ctx, "#000"));
    JS_SetPropertyStr(ctx, obj, "lineWidth",   JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, obj, "font",        JS_NewString(ctx, st->font ? st->font : "10px sans-serif"));
    JS_SetPropertyStr(ctx, obj, "textBaseline", JS_NewString(ctx, "alphabetic"));
    JS_SetPropertyStr(ctx, obj, "globalAlpha",  JS_NewFloat64(ctx, 1));
    JS_SetPropertyStr(ctx, obj, "globalCompositeOperation",
                      JS_NewString(ctx, "source-over"));
    JS_SetPropertyStr(ctx, obj, "imageSmoothingEnabled", JS_TRUE);
    JS_SetPropertyStr(ctx, obj, "imageSmoothingQuality",
                      JS_NewString(ctx, "low"));
    JS_SetPropertyStr(ctx, obj, "shadowColor",
                      JS_NewString(ctx, "rgba(0,0,0,0)"));
    JS_SetPropertyStr(ctx, obj, "shadowBlur", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, obj, "shadowOffsetX", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, obj, "shadowOffsetY", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, obj, "lineDashOffset", JS_NewFloat64(ctx, 0));
    JS_SetPropertyStr(ctx, obj, "textAlign", JS_NewString(ctx, "start"));
    JS_SetPropertyStr(ctx, obj, "direction", JS_NewString(ctx, "ltr"));
    JS_SetPropertyStr(ctx, obj, "filter", JS_NewString(ctx, "none"));
    JS_SetPropertyStr(ctx, obj, "_dashes", JS_NewArray(ctx));
    return obj;
}

/* cairo PNG stream callback appending bytes to a GByteArray closure. */
cairo_status_t
ns_canvas_png_write(void *closure, const unsigned char *data, unsigned int length)
{
    g_byte_array_append((GByteArray *)closure, data, length);
    return CAIRO_STATUS_SUCCESS;
}

/* Encodes a surface as PNG and wraps it in a Blob-like object; null on failure. */
JSValue
ns_canvas_blob_from_surface(JSContext *ctx, cairo_surface_t *surface)
{
    if (!surface) return JS_NULL;
    GByteArray *buf = g_byte_array_new();
    cairo_status_t status = cairo_surface_write_to_png_stream(
        surface, ns_canvas_png_write, buf);
    if (status != CAIRO_STATUS_SUCCESS) {
        g_byte_array_free(buf, TRUE);
        return JS_NULL;
    }
    JSValue ab = JS_NewArrayBufferCopy(ctx, buf->data, buf->len);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue u8c = JS_GetPropertyStr(ctx, global, "Uint8Array");
    JS_FreeValue(ctx, global);
    JSValueConst args[1] = { ab };
    JSValue bytes = JS_CallConstructor(ctx, u8c, 1, args);
    JS_FreeValue(ctx, u8c);
    JS_FreeValue(ctx, ab);
    JSValue blob = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, blob, "_b", bytes);
    JS_SetPropertyStr(ctx, blob, "size", JS_NewInt64(ctx, buf->len));
    JS_SetPropertyStr(ctx, blob, "type", JS_NewString(ctx, "image/png"));
    g_byte_array_free(buf, TRUE);
    return blob;
}

/* OffscreenCanvas.convertToBlob(): promise of a PNG Blob; rejects when tainted. */
static JSValue
ns_offscreen_convertToBlob(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue resolvers[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolvers);
    if (JS_IsException(promise)) return promise;
    const ns_node *el = ns_unwrap_element(this_val);
    JSValue blob = JS_NULL;
    if (el && js_from_ctx(ctx)) {
        ns_canvas_state *st = ns_canvas_state_for(js_from_ctx(ctx), el);
        if (st && !st->origin_clean) {
            ns_throw_security_error(ctx, "Tainted canvases may not be exported.");
            JSValue exc = JS_GetException(ctx);
            JS_Call(ctx, resolvers[1], JS_UNDEFINED, 1, &exc);
            JS_FreeValue(ctx, exc);
            JS_FreeValue(ctx, resolvers[0]);
            JS_FreeValue(ctx, resolvers[1]);
            return promise;
        }
        if (st) blob = ns_canvas_blob_from_surface(ctx, st->surf);
    }
    JS_Call(ctx, resolvers[0], JS_UNDEFINED, 1, &blob);
    JS_FreeValue(ctx, blob);
    JS_FreeValue(ctx, resolvers[0]);
    JS_FreeValue(ctx, resolvers[1]);
    return promise;
}

void ns_canvas_register_image_bitmap_class(JSRuntime *rt)
{
    ns_new_class_id(&ns_image_bitmap_class_id);
    JS_NewClass(rt, ns_image_bitmap_class_id, &ns_image_bitmap_class);
}

/* Exposes the ImageBitmap interface in a realm: a prototype with close()
 * for the bitmaps createImageBitmap() returns, and the global interface
 * object, so `ImageBitmap` exists and `bitmap instanceof ImageBitmap`. */
void ns_canvas_install_image_bitmap(JSContext *ctx, JSValueConst global)
{
    JSValue proto = JS_NewObject(ctx);
    ns_bind_fn(ctx, proto, "close", ns_image_bitmap_close, 0);
    ns_make_interface_object(ctx, global, "ImageBitmap", proto);
    JS_SetClassProto(ctx, ns_image_bitmap_class_id, proto);
}

void ns_canvas_register_path2d_class(JSRuntime *rt)
{
    ns_new_class_id(&ns_path2d_class_id);
    JS_NewClass(rt, ns_path2d_class_id, &ns_path2d_class);
}


/* drawImage-style source for other files: NULL with *threw set (and a
 * SecurityError pending) when the source is not origin-clean. */
cairo_surface_t *
ns_js_drawimage_source_surface(JSContext *ctx, JSValueConst src,
                               int *out_w, int *out_h, gboolean *threw)
{
    *out_w = 0;
    *out_h = 0;
    *threw = FALSE;
    gboolean origin_clean = TRUE;
    cairo_surface_t *surf = ns_ctx_drawimage_source(ctx, src, out_w, out_h,
                                                    &origin_clean);
    if (!surf || origin_clean) return surf;
    cairo_surface_destroy(surf);
    *out_w = 0;
    *out_h = 0;
    *threw = TRUE;
    ns_canvas_throw_dom(ctx, "SecurityError",
                        "The image source is not origin-clean.");
    return NULL;
}

/* A platform object whose fields live in a state object script cannot
 * reach: WebGLActiveInfo and WebGLShaderPrecisionFormat. */
static JSClassID ns_hidden_class_id;

typedef struct ns_hidden {
    int     kind;
    JSValue state;
} ns_hidden;

static void
ns_hidden_finalizer(JSRuntime *rt, JSValue val)
{
    ns_hidden *h = JS_GetOpaque(val, ns_hidden_class_id);
    if (!h) return;
    JS_FreeValueRT(rt, h->state);
    g_free(h);
}

static void
ns_hidden_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    ns_hidden *h = JS_GetOpaque(val, ns_hidden_class_id);
    if (h) JS_MarkValue(rt, h->state, mark_func);
}

static JSClassDef ns_hidden_class = {
    "CanvasObject",
    .finalizer = ns_hidden_finalizer,
    .gc_mark = ns_hidden_gc_mark,
};

JSValue
ns_hidden_new(JSContext *realm, int kind, JSValueConst proto)
{
    JSRuntime *rt = JS_GetRuntime(realm);
    ns_new_class_id(&ns_hidden_class_id);
    if (!JS_IsRegisteredClass(rt, ns_hidden_class_id))
        JS_NewClass(rt, ns_hidden_class_id, &ns_hidden_class);
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(realm, proto, ns_hidden_class_id)
        : JS_NewObjectClass(realm, ns_hidden_class_id);
    if (JS_IsException(obj)) return obj;
    ns_hidden *h = g_new0(ns_hidden, 1);
    h->kind = kind;
    h->state = JS_NewObjectProto(realm, JS_NULL);
    JS_SetOpaque(obj, h);
    return obj;
}

gboolean
ns_hidden_is(JSValueConst v, int kind)
{
    ns_hidden *h = ns_hidden_class_id
        ? JS_GetOpaque(v, ns_hidden_class_id) : NULL;
    return h && h->kind == kind;
}

JSValue
ns_hget(JSContext *ctx, JSValueConst obj, const char *name)
{
    ns_hidden *h = ns_hidden_class_id
        ? JS_GetOpaque(obj, ns_hidden_class_id) : NULL;
    return h ? JS_GetPropertyStr(ctx, h->state, name) : JS_UNDEFINED;
}

void
ns_hset(JSContext *ctx, JSValueConst obj, const char *name, JSValue val)
{
    ns_hidden *h = ns_hidden_class_id
        ? JS_GetOpaque(obj, ns_hidden_class_id) : NULL;
    if (h) JS_SetPropertyStr(ctx, h->state, name, val);
    else JS_FreeValue(ctx, val);
}

/* The realm a canvas's context objects are made in: the calling one. */
JSContext *
ns_canvas_realm(JSContext *ctx, const ns_node *el)
{
    (void)el;
    return ctx;
}

/* The realm's current prototype for an interface, undefined if it has none. */
JSValue
ns_api_proto(JSContext *realm, const char *iface)
{
    JSValue global = JS_GetGlobalObject(realm);
    JSValue ctor = JS_GetPropertyStr(realm, global, iface);
    JS_FreeValue(realm, global);
    JSValue proto = JS_IsObject(ctor) ? JS_GetPropertyStr(realm, ctor, "prototype")
                                      : JS_UNDEFINED;
    JS_FreeValue(realm, ctor);
    return proto;
}

/* Defines global[name] = ctor with a fresh prototype (inheriting parent's,
 * when named) and returns that prototype; takes ownership of ctor. */
JSValue
ns_api_interface(JSContext *ctx, JSValueConst global, const char *name,
                 JSValue ctor, const char *parent)
{
    JSValue parent_ctor = parent ? JS_GetPropertyStr(ctx, global, parent) : JS_UNDEFINED;
    JSValue parent_proto = JS_IsObject(parent_ctor)
        ? JS_GetPropertyStr(ctx, parent_ctor, "prototype") : JS_UNDEFINED;
    JSValue proto = JS_IsObject(parent_proto) ? JS_NewObjectProto(ctx, parent_proto)
                                              : JS_NewObject(ctx);
    JS_SetConstructor(ctx, ctor, proto);
    JSValue sym = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue tag_sym = JS_GetPropertyStr(ctx, sym, "toStringTag");
    JSAtom tag_atom = JS_ValueToAtom(ctx, tag_sym);
    if (tag_atom != JS_ATOM_NULL) {
        JS_DefinePropertyValue(ctx, proto, tag_atom, JS_NewString(ctx, name),
                               JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, tag_atom);
    }
    JS_FreeValue(ctx, tag_sym);
    JS_FreeValue(ctx, sym);
    if (JS_IsObject(parent_ctor)) JS_SetPrototype(ctx, ctor, parent_ctor);
    JS_DefinePropertyValueStr(ctx, global, name, ctor,
                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    JS_FreeValue(ctx, parent_proto);
    JS_FreeValue(ctx, parent_ctor);
    return proto;
}
