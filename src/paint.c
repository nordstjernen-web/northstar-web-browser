/* Northstar Web Browser — Cairo painter for the layout box tree.
 * Backgrounds, borders, text via ns-pango, stacking, transforms, list markers and media controls.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "paint.h"

static int g_dbg_paint_x = -2, g_dbg_paint_y = -2;

#include <math.h>
#include "ns_pango.h"
#include <stdlib.h>
#include <string.h>

#include "anim.h"
#include "css.h"
#include "dom.h"
#include "spellcheck.h"
#include "font.h"
#include "image.h"
#include "mathml.h"
#include "selection.h"
#include "svg.h"
#include "video.h"

typedef struct rgba {
    double r, g, b, a;
} rgba;

static gboolean       g_caret_visible = TRUE;
static int            g_paint_no_cull;
static int            g_paint_filter_depth;
static GPtrArray     *g_paint_deferred_list;

static int            g_paint_defer_depth;
static const ns_box  *g_paint_flush_box;
static GHashTable    *g_paint_hoisted;
static gboolean       g_paint_any_negative_z = TRUE;
static ns_js         *g_paint_js;
static ns_anim       *g_paint_anim;
static GArray        *g_paint_video_layers;
static gboolean       g_search_case_sensitive;
static const ns_box  *g_search_active_box;

/* An open drop-down list (a <select>'s options or <datalist> suggestions)
 * seen during the walk: the inline box that draws it, the transform it was
 * drawn under and the list's rectangle in that box's user space.  The list
 * is a popup above all page content, so paint_open_dropdowns draws it again
 * once the page is done, where no later positioned box can cover it. */
typedef struct {
    const ns_box  *box;
    cairo_matrix_t ctm;
    double         x, y, w, h;
} paint_dropdown;
static cairo_t       *g_paint_root_cr;
static GArray        *g_paint_dropdowns;
static gboolean       g_paint_dropdown_pass;

void
ns_paint_set_caret_visible(gboolean visible)
{
    g_caret_visible = visible;
}

static cairo_surface_t *texture_surface_cached(ns_texture *tex,
                                               const char *filter_kw);

/* The slot of a base direction among the cached contexts: one for text
 * that takes its direction from its own characters, one each for boxes
 * with dir or direction set. */
int
ns_paint_base_dir_slot(NsPangoDirection dir)
{
    return dir == NS_PANGO_DIRECTION_RTL ? 2
         : dir == NS_PANGO_DIRECTION_LTR ? 1 : 0;
}

/* Creates a layout on the cached context of a base direction, with
 * grayscale antialiasing font options. A context's direction is set once
 * and never changed: changing it would relayout every layout made on it,
 * in the direction of whichever box came last. */
static NsPangoLayout *
paint_create_layout_dir(NsPangoDirection dir)
{
    static NsPangoContext *contexts[3];
    int slot = ns_paint_base_dir_slot(dir);
    NsPangoContext *cached_ctx = contexts[slot];
    if (!cached_ctx) {
        NsPangoFontMap *fm = ns_pango_cairo_font_map_get_default();
        cached_ctx = ns_pango_font_map_create_context(fm);
        if (slot) ns_pango_context_set_base_dir(cached_ctx, dir);
        contexts[slot] = cached_ctx;
        cairo_font_options_t *fo = cairo_font_options_create();
        const cairo_font_options_t *base =
            ns_pango_cairo_context_get_font_options(cached_ctx);
        if (base) cairo_font_options_merge(fo, base);
        cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
        cairo_font_options_set_subpixel_order(fo, CAIRO_SUBPIXEL_ORDER_DEFAULT);
        ns_pango_cairo_context_set_font_options(cached_ctx, fo);
        cairo_font_options_destroy(fo);
    }
    return ns_pango_layout_new(cached_ctx);
}

static NsPangoLayout *
paint_create_layout(void)
{
    return paint_create_layout_dir(NS_PANGO_DIRECTION_NEUTRAL);
}

/* Maps a CSS numeric font-weight onto the nearest Pango weight bucket. */
static NsPangoWeight
ns_paint_pango_weight(int weight)
{
    if (weight <= 100) return NS_PANGO_WEIGHT_THIN;
    if (weight <= 200) return NS_PANGO_WEIGHT_ULTRALIGHT;
    if (weight <= 300) return NS_PANGO_WEIGHT_LIGHT;
    if (weight <= 400) return NS_PANGO_WEIGHT_NORMAL;
    if (weight <= 500) return NS_PANGO_WEIGHT_MEDIUM;
    if (weight <= 600) return NS_PANGO_WEIGHT_SEMIBOLD;
    if (weight <= 700) return NS_PANGO_WEIGHT_BOLD;
    if (weight <= 800) return NS_PANGO_WEIGHT_ULTRABOLD;
    if (weight <= 900) return NS_PANGO_WEIGHT_HEAVY;
    return (NsPangoWeight)weight;
}

int
ns_paint_pango_font_size(double size_px)
{
    if (!(size_px > 0)) return 0;
    if (size_px > 65535) size_px = 65535;
    return (int)(size_px * NS_PANGO_SCALE);
}

/* Maps a font-stretch rank 0..8 (clamped) to the Pango stretch enum. */
static NsPangoStretch
ns_paint_pango_stretch(int rank)
{
    static const NsPangoStretch map[] = {
        NS_PANGO_STRETCH_ULTRA_CONDENSED,
        NS_PANGO_STRETCH_EXTRA_CONDENSED,
        NS_PANGO_STRETCH_CONDENSED,
        NS_PANGO_STRETCH_SEMI_CONDENSED,
        NS_PANGO_STRETCH_NORMAL,
        NS_PANGO_STRETCH_SEMI_EXPANDED,
        NS_PANGO_STRETCH_EXPANDED,
        NS_PANGO_STRETCH_EXTRA_EXPANDED,
        NS_PANGO_STRETCH_ULTRA_EXPANDED,
    };
    if (rank < 0) rank = 0;
    if (rank > 8) rank = 8;
    return map[rank];
}

void
ns_paint_set_search(gboolean case_sensitive, const ns_box *active)
{
    g_search_case_sensitive = case_sensitive;
    g_search_active_box = active;
}

void
ns_paint_set_js(ns_js *js)
{
    g_paint_js = js;
}

void
ns_paint_set_video_layers(GArray *out)
{
    g_paint_video_layers = out;
}

void
ns_paint_set_anim(ns_anim *anim)
{
    g_paint_anim = anim;
}

static rgba
rgba_of(const ns_css_value *v, double dr, double dg, double db, double da)
{
    rgba c = { dr, dg, db, da };
    if (!v || v->kind != NS_CSS_V_COLOR) return c;
    c.r = v->u.color.r / 255.0;
    c.g = v->u.color.g / 255.0;
    c.b = v->u.color.b / 255.0;
    c.a = v->u.color.a / 255.0;
    return c;
}

/* Box color from a running animation if any, else from the CSS value or default. */
static rgba
rgba_anim(const ns_box *b, ns_css_anim_target which,
          const ns_css_value *v, double dr, double dg, double db, double da)
{
    if (b && b->dom && g_paint_anim) {
        guint8 c[4];
        if (ns_anim_get_color(g_paint_anim, b->dom, which, c)) {
            rgba r = { c[0] / 255.0, c[1] / 255.0, c[2] / 255.0, c[3] / 255.0 };
            return r;
        }
    }
    return rgba_of(v, dr, dg, db, da);
}

static inline void
set_source_rgba(cairo_t *cr, rgba c)
{
    cairo_set_source_rgba(cr, c.r, c.g, c.b, c.a);
}

#define length_or ns_css_length_or

#define keyword_is ns_css_keyword_is

/* Resolves a length in background units to px; em/rem assume 16px, % uses basis. */
static double
bg_size_px(double v, ns_css_unit unit, double basis)
{
    switch (unit) {
    case NS_CSS_UNIT_PERCENT: return v * basis / 100.0;
    case NS_CSS_UNIT_EM:
    case NS_CSS_UNIT_REM:     return v * 16.0;
    case NS_CSS_UNIT_VW:      return v * ns_css_viewport_w() / 100.0;
    case NS_CSS_UNIT_VH:      return v * ns_css_viewport_h() / 100.0;
    case NS_CSS_UNIT_VMIN: {
        double m = MIN(ns_css_viewport_w(), ns_css_viewport_h());
        return v * m / 100.0;
    }
    case NS_CSS_UNIT_VMAX: {
        double m = MAX(ns_css_viewport_w(), ns_css_viewport_h());
        return v * m / 100.0;
    }
    case NS_CSS_UNIT_NUMBER:
    case NS_CSS_UNIT_PX:
    default:                  return v;
    }
}

enum { NS_CORNER_TL, NS_CORNER_TR, NS_CORNER_BR, NS_CORNER_BL };

typedef struct corner_radii {
    double x[4];
    double y[4];
} corner_radii;

/* Resolves one axis of a border-radius value to px; FALSE if unset or unsupported. */
static gboolean
corner_radius_axis(const ns_css_value *v, gboolean vertical, double basis,
                   double *out)
{
    if (!v) return FALSE;
    if (v->kind == NS_CSS_V_SIZE) {
        double n = vertical ? v->u.size.h : v->u.size.w;
        ns_css_unit u = vertical ? v->u.size.h_unit : v->u.size.w_unit;
        *out = MAX(0.0, bg_size_px(n, u, basis));
        return TRUE;
    }
    if (v->kind != NS_CSS_V_LENGTH && v->kind != NS_CSS_V_CALC) return FALSE;
    *out = MAX(0.0, ns_css_dimension_px(v, 16.0, basis));
    return TRUE;
}

/* Resolves all four corner radii from longhands, falling back to border-radius. */
static corner_radii
style_border_radii(const ns_style *s, double w, double h)
{
    corner_radii c = {{0, 0, 0, 0}, {0, 0, 0, 0}};
    if (!s) return c;
    static const ns_css_prop corner_props[4] = {
        NS_CSS_BORDER_TOP_LEFT_RADIUS,
        NS_CSS_BORDER_TOP_RIGHT_RADIUS,
        NS_CSS_BORDER_BOTTOM_RIGHT_RADIUS,
        NS_CSS_BORDER_BOTTOM_LEFT_RADIUS,
    };
    const ns_css_value *base = s->values[NS_CSS_BORDER_RADIUS];
    for (int i = 0; i < 4; i++) {
        const ns_css_value *v = s->values[corner_props[i]];
        if (!v) v = base;
        if (!corner_radius_axis(v, FALSE, w, &c.x[i])) c.x[i] = 0;
        if (!corner_radius_axis(v, TRUE, h, &c.y[i])) c.y[i] = 0;
    }
    return c;
}

static corner_radii
box_border_radii(const ns_box *b, double w, double h)
{
    return style_border_radii(b ? b->style : NULL, w, h);
}

static gboolean
corner_radii_zero(corner_radii c)
{
    for (int i = 0; i < 4; i++)
        if (c.x[i] > 0 && c.y[i] > 0) return FALSE;
    return TRUE;
}

/* Scales all radii down uniformly so adjacent radii fit the box (overlapping-curves rule). */
static void
corner_radii_fit(corner_radii *c, double w, double h)
{
    double scale = 1.0;
    const double sums[4][2] = {
        { c->x[NS_CORNER_TL] + c->x[NS_CORNER_TR], w },
        { c->x[NS_CORNER_BL] + c->x[NS_CORNER_BR], w },
        { c->y[NS_CORNER_TL] + c->y[NS_CORNER_BL], h },
        { c->y[NS_CORNER_TR] + c->y[NS_CORNER_BR], h },
    };
    for (int i = 0; i < 4; i++)
        if (sums[i][0] > 0 && sums[i][1] / sums[i][0] < scale)
            scale = sums[i][1] / sums[i][0];
    if (scale >= 1.0) return;
    for (int i = 0; i < 4; i++) {
        c->x[i] *= scale;
        c->y[i] *= scale;
    }
}

/* Inner radii left after edges of the given widths are taken off a rounded box. */
static corner_radii
corner_radii_shrink(corner_radii c, double top, double right, double bottom,
                    double left)
{
    for (int i = 0; i < 4; i++) {
        gboolean at_left = i == NS_CORNER_TL || i == NS_CORNER_BL;
        gboolean at_top = i == NS_CORNER_TL || i == NS_CORNER_TR;
        c.x[i] = MAX(0, c.x[i] - (at_left ? left : right));
        c.y[i] = MAX(0, c.y[i] - (at_top ? top : bottom));
    }
    return c;
}

static void
corner_arc(cairo_t *cr, double cx, double cy, double rx, double ry,
           double from, double to)
{
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_scale(cr, rx, ry);
    cairo_arc(cr, 0, 0, 1.0, from, to);
    cairo_restore(cr);
}

/* Appends a rounded-rectangle path, fitting radii and degenerating to a plain rect. */
static void
rounded_rect_path(cairo_t *cr, double x, double y, double w, double h,
                  corner_radii c)
{
    for (int i = 0; i < 4; i++) {
        if (c.x[i] <= 0 || c.y[i] <= 0) c.x[i] = c.y[i] = 0;
    }
    corner_radii_fit(&c, w, h);
    if (corner_radii_zero(c)) { cairo_rectangle(cr, x, y, w, h); return; }
    cairo_new_sub_path(cr);
    if (c.x[NS_CORNER_TR] > 0)
        corner_arc(cr, x + w - c.x[NS_CORNER_TR], y + c.y[NS_CORNER_TR],
                   c.x[NS_CORNER_TR], c.y[NS_CORNER_TR], -G_PI_2, 0);
    else
        cairo_move_to(cr, x + w, y);
    if (c.x[NS_CORNER_BR] > 0)
        corner_arc(cr, x + w - c.x[NS_CORNER_BR], y + h - c.y[NS_CORNER_BR],
                   c.x[NS_CORNER_BR], c.y[NS_CORNER_BR], 0, G_PI_2);
    else
        cairo_line_to(cr, x + w, y + h);
    if (c.x[NS_CORNER_BL] > 0)
        corner_arc(cr, x + c.x[NS_CORNER_BL], y + h - c.y[NS_CORNER_BL],
                   c.x[NS_CORNER_BL], c.y[NS_CORNER_BL], G_PI_2, G_PI);
    else
        cairo_line_to(cr, x, y + h);
    if (c.x[NS_CORNER_TL] > 0)
        corner_arc(cr, x + c.x[NS_CORNER_TL], y + c.y[NS_CORNER_TL],
                   c.x[NS_CORNER_TL], c.y[NS_CORNER_TL], G_PI, 1.5 * G_PI);
    else
        cairo_line_to(cr, x, y);
    cairo_close_path(cr);
}

/* Radii of a box-shadow shape grown by spread: square corners stay square,
 * and a radius below the spread grows by less, as CSS Backgrounds asks. */
static corner_radii
shadow_spread_radii(corner_radii c, double spread)
{
    for (int i = 0; i < 4; i++) {
        double *axis[2] = { &c.x[i], &c.y[i] };
        for (int k = 0; k < 2; k++) {
            double r = *axis[k];
            if (r <= 0) continue;
            double grow = spread;
            if (spread > 0 && r < spread) {
                double left = 1.0 - r / spread;
                grow *= 1.0 - left * left * left;
            }
            *axis[k] = MAX(r + grow, 0);
        }
    }
    return c;
}

/* Fills a shadow's rounded rect everywhere except under the box casting it. */
static void
fill_outer_shadow(cairo_t *cr, double ox, double oy, double ow, double oh,
                  corner_radii shadow_radii,
                  double ix, double iy, double iw, double ih, corner_radii radii)
{
    if (ow <= 0 || oh <= 0) return;
    double x0 = MIN(ox, ix), y0 = MIN(oy, iy);
    double x1 = MAX(ox + ow, ix + iw), y1 = MAX(oy + oh, iy + ih);
    cairo_save(cr);
    cairo_rectangle(cr, x0 - 1, y0 - 1, x1 - x0 + 2, y1 - y0 + 2);
    rounded_rect_path(cr, ix, iy, iw, ih, radii);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_clip(cr);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    rounded_rect_path(cr, ox, oy, ow, oh, shadow_radii);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void box_blur_argb(guchar *data, int stride, int w, int h, int radius);

#define NS_SHADOW_CACHE_MAX_BYTES ((gsize)32 << 20)

typedef struct shadow_key {
    double sw, sh;
    double radius;
    double radii_x[4], radii_y[4];
    double r, g, b, a;
} shadow_key;

static GHashTable *g_shadow_cache;
static gsize g_shadow_cache_bytes;

static guint
shadow_key_hash(gconstpointer v)
{
    const guchar *p = v;
    guint h = 2166136261u;
    for (gsize i = 0; i < sizeof(shadow_key); i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static gboolean
shadow_key_equal(gconstpointer a, gconstpointer b)
{
    return memcmp(a, b, sizeof(shadow_key)) == 0;
}

/* Renders a triple box-blurred shadow shape, cached by geometry and color; caller unrefs. */
static cairo_surface_t *
blurred_shadow_surface(double sw, double sh_h, corner_radii radii, int radius,
                       int pad, int surf_w, int surf_h,
                       double br, double bg, double bb, double ba)
{
    shadow_key key;
    memset(&key, 0, sizeof key);
    key.sw = sw;
    key.sh = sh_h;
    key.radius = radius;
    memcpy(key.radii_x, radii.x, sizeof key.radii_x);
    memcpy(key.radii_y, radii.y, sizeof key.radii_y);
    key.r = br;
    key.g = bg;
    key.b = bb;
    key.a = ba;
    if (!g_shadow_cache)
        g_shadow_cache = g_hash_table_new_full(
            shadow_key_hash, shadow_key_equal, g_free,
            (GDestroyNotify)cairo_surface_destroy);
    cairo_surface_t *hit = g_hash_table_lookup(g_shadow_cache, &key);
    if (hit) return cairo_surface_reference(hit);

    cairo_surface_t *surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, surf_w, surf_h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_t *scr = cairo_create(surf);
    rounded_rect_path(scr, pad, pad, sw, sh_h, radii);
    cairo_set_source_rgba(scr, br, bg, bb, ba);
    cairo_fill(scr);
    cairo_destroy(scr);
    cairo_surface_flush(surf);
    guchar *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    box_blur_argb(data, stride, surf_w, surf_h, radius);
    box_blur_argb(data, stride, surf_w, surf_h, radius);
    box_blur_argb(data, stride, surf_w, surf_h, radius);
    cairo_surface_mark_dirty(surf);

    gsize bytes = (gsize)stride * (gsize)surf_h;
    if (bytes <= NS_SHADOW_CACHE_MAX_BYTES / 4) {
        if (g_shadow_cache_bytes + bytes > NS_SHADOW_CACHE_MAX_BYTES) {
            g_hash_table_remove_all(g_shadow_cache);
            g_shadow_cache_bytes = 0;
        }
        g_hash_table_insert(g_shadow_cache, g_memdup2(&key, sizeof key),
                            cairo_surface_reference(surf));
        g_shadow_cache_bytes += bytes;
    }
    return surf;
}

/* Rebuilds a full-size shadow from one blurred without its repeated
 * columns and rows: column keep_x of the small surface stands for cut_x + 1
 * identical columns of the full one, and row keep_y for cut_y + 1 rows. */
static cairo_surface_t *
shadow_surface_expand(cairo_surface_t *small, int full_w, int full_h,
                      int keep_x, int cut_x, int keep_y, int cut_y)
{
    int small_w = cairo_image_surface_get_width(small);
    int small_h = cairo_image_surface_get_height(small);
    if (small_w != full_w - cut_x || small_h != full_h - cut_y ||
        keep_x < 0 || keep_x >= small_w || keep_y < 0 || keep_y >= small_h)
        return NULL;
    cairo_surface_t *full =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, full_w, full_h);
    if (cairo_surface_status(full) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(full);
        return NULL;
    }
    cairo_surface_flush(small);
    const guchar *src = cairo_image_surface_get_data(small);
    int src_stride = cairo_image_surface_get_stride(small);
    guchar *dst = cairo_image_surface_get_data(full);
    int dst_stride = cairo_image_surface_get_stride(full);
    int left = keep_x + 1;
    int right = small_w - left;
    const guchar *repeated_row = NULL;
    for (int y = 0; y < full_h; y++) {
        guchar *d = dst + (gsize)y * dst_stride;
        gboolean in_cut = y > keep_y && y <= keep_y + cut_y;
        if (in_cut && repeated_row) {
            memcpy(d, repeated_row, (gsize)full_w * 4);
            continue;
        }
        int sy = y <= keep_y ? y : y - cut_y;
        const guchar *r = src + (gsize)sy * src_stride;
        memcpy(d, r, (gsize)left * 4);
        const guchar *px = r + (gsize)keep_x * 4;
        guchar *mid = d + (gsize)left * 4;
        for (int x = 0; x < cut_x; x++) memcpy(mid + (gsize)x * 4, px, 4);
        memcpy(d + (gsize)(left + cut_x) * 4, r + (gsize)left * 4,
               (gsize)right * 4);
        if (y == keep_y) repeated_row = d;
    }
    cairo_surface_mark_dirty(full);
    return full;
}

/* Renders a box blurred by a shadow's blur radius; *out_pad is the margin
 * around it. NULL when it is too large (*out_pad left alone) or when it
 * lies outside the clip of cr. */
static cairo_surface_t *
blurred_box_surface(cairo_t *cr, double sx, double sy, double sw, double sh_h,
                    corner_radii radii, double blur,
                    double br, double bg, double bb, double ba, int *out_pad)
{
    int radius = (int)(blur * 0.5 + 0.5);
    if (radius < 1) radius = 1;
    if (radius > 256) radius = 256;
    int pad = radius * 3 + 2;
    int isw = (int)ceil(sw), ish = (int)ceil(sh_h);
    if (isw < 1) isw = 1;
    if (ish < 1) ish = 1;
    int surf_w = isw + pad * 2, surf_h = ish + pad * 2;
    if (surf_w > 8192 || surf_h > 8192) return NULL;
    *out_pad = pad;
    double cx0, cy0, cx1, cy1;
    cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
    if (sx - pad >= cx1 || sy - pad >= cy1 ||
        sx - pad + surf_w <= cx0 || sy - pad + surf_h <= cy0)
        return NULL;
    /* Away from its corners a blurred box is the same in every column, and
     * in every row: the three box blurs reach 3 * radius from an edge and
     * no further.  So blur a box with the repeated columns and rows taken
     * out, which is small whatever the size of the real one and is the
     * same for every box with these corners, blur and color, and put the
     * repeats back by copying.  The pixels are those of blurring the full
     * box; a list that grows by a row no longer re-blurs its whole shadow
     * on every paint. */
    double max_rx = 0, max_ry = 0;
    for (int i = 0; i < 4; i++) {
        if (radii.x[i] > max_rx) max_rx = radii.x[i];
        if (radii.y[i] > max_ry) max_ry = radii.y[i];
    }
    int keep_x = pad + (int)ceil(max_rx) + radius * 3;
    int keep_y = pad + (int)ceil(max_ry) + radius * 3;
    int cut_x = (pad + (int)floor(sw) - (int)ceil(max_rx) - radius * 3) -
                keep_x - 1;
    int cut_y = (pad + (int)floor(sh_h) - (int)ceil(max_ry) - radius * 3) -
                keep_y - 1;
    if (cut_x < 8) cut_x = 0;
    if (cut_y < 8) cut_y = 0;
    cairo_surface_t *surf = blurred_shadow_surface(sw - cut_x, sh_h - cut_y,
                                                   radii, radius, pad,
                                                   surf_w - cut_x,
                                                   surf_h - cut_y,
                                                   br, bg, bb, ba);
    if (!surf) return NULL;
    if (cut_x > 0 || cut_y > 0) {
        cairo_surface_t *full =
            shadow_surface_expand(surf, surf_w, surf_h, keep_x, cut_x,
                                  keep_y, cut_y);
        cairo_surface_destroy(surf);
        surf = full;
        if (!surf) return NULL;
    }

    return surf;
}

/* Paints a blurred outer box-shadow, clipped to exclude the box's own border area. */
static void
paint_blurred_box_shadow(cairo_t *cr, double sx, double sy, double sw, double sh_h,
                         corner_radii radii, double blur,
                         double br, double bg, double bb, double ba,
                         double clip_x, double clip_y, double clip_w, double clip_h,
                         corner_radii clip_radii)
{
    if (sw <= 0 || sh_h <= 0) return;
    int pad = 0;
    cairo_surface_t *surf = blurred_box_surface(cr, sx, sy, sw, sh_h, radii,
                                                blur, br, bg, bb, ba, &pad);
    if (!surf) return;
    int surf_w = cairo_image_surface_get_width(surf);
    int surf_h = cairo_image_surface_get_height(surf);

    cairo_save(cr);
    cairo_new_path(cr);
    cairo_rectangle(cr, sx - pad, sy - pad, surf_w, surf_h);
    rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, clip_radii);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_clip(cr);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    cairo_set_source_surface(cr, surf, sx - pad, sy - pad);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surf);
}

/* Paints one inset box-shadow: the color fills the padding box except for a
 * hole of its shape, moved by the offset, shrunk by spread and blurred. */
static void
paint_inset_box_shadow(cairo_t *cr, const ns_css_shadow *sh,
                       double x, double y, double w, double h,
                       corner_radii radii)
{
    if (w <= 0 || h <= 0) return;
    double hx = x + sh->x + sh->spread, hy = y + sh->y + sh->spread;
    double hw = w - sh->spread * 2, hh = h - sh->spread * 2;
    gboolean hole = hw > 0 && hh > 0;
    corner_radii hole_radii = shadow_spread_radii(radii, -sh->spread);
    cairo_save(cr);
    rounded_rect_path(cr, x, y, w, h, radii);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, sh->r / 255.0, sh->g / 255.0, sh->b / 255.0,
                          sh->a / 255.0);
    if (!hole) {
        cairo_paint(cr);
    } else if (sh->blur <= 0) {
        cairo_rectangle(cr, MIN(x, hx) - 1, MIN(y, hy) - 1,
                        MAX(x + w, hx + hw) - MIN(x, hx) + 2,
                        MAX(y + h, hy + hh) - MIN(y, hy) + 2);
        rounded_rect_path(cr, hx, hy, hw, hh, hole_radii);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_fill(cr);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    } else {
        int pad = 0;
        cairo_surface_t *surf = blurred_box_surface(cr, hx, hy, hw, hh,
                                                    hole_radii, sh->blur,
                                                    0, 0, 0, 1, &pad);
        if (surf) {
            cairo_push_group(cr);
            cairo_paint(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_DEST_OUT);
            cairo_set_source_surface(cr, surf, hx - pad, hy - pad);
            cairo_paint(cr);
            cairo_pop_group_to_source(cr);
            cairo_paint(cr);
            cairo_surface_destroy(surf);
        } else if (pad > 0) {
            cairo_paint(cr);
        }
    }
    cairo_restore(cr);
}

static gboolean
style_side_visible(const ns_style *s, ns_css_prop wp, ns_css_prop sp)
{
    if (!s) return FALSE;
    double w = length_or(s->values[wp], 0);
    if (w <= 0) return FALSE;
    const ns_css_value *st = s->values[sp];
    return !keyword_is(st, "none") && !keyword_is(st, "hidden");
}

/* TRUE if all four borders are visible, solid and equal width and color; returns them. */
static gboolean
style_uniform_solid_border(const ns_style *s, double *out_w, rgba *out_color)
{
    if (!s) return FALSE;
    const ns_css_prop widths[4] = {
        NS_CSS_BORDER_TOP_WIDTH,
        NS_CSS_BORDER_RIGHT_WIDTH,
        NS_CSS_BORDER_BOTTOM_WIDTH,
        NS_CSS_BORDER_LEFT_WIDTH,
    };
    const ns_css_prop styles[4] = {
        NS_CSS_BORDER_TOP_STYLE,
        NS_CSS_BORDER_RIGHT_STYLE,
        NS_CSS_BORDER_BOTTOM_STYLE,
        NS_CSS_BORDER_LEFT_STYLE,
    };
    const ns_css_prop colors[4] = {
        NS_CSS_BORDER_TOP_COLOR,
        NS_CSS_BORDER_RIGHT_COLOR,
        NS_CSS_BORDER_BOTTOM_COLOR,
        NS_CSS_BORDER_LEFT_COLOR,
    };
    double bw = 0;
    rgba bc = {0};
    for (int i = 0; i < 4; i++) {
        if (!style_side_visible(s, widths[i], styles[i])) return FALSE;
        const ns_css_value *st = s->values[styles[i]];
        if (st && st->kind == NS_CSS_V_KEYWORD && st->u.keyword &&
            strcmp(st->u.keyword, "solid") != 0)
            return FALSE;
        double w = length_or(s->values[widths[i]], 0);
        rgba c = rgba_of(s->values[colors[i]] ? s->values[colors[i]]
                                              : s->values[NS_CSS_COLOR], 0, 0, 0, 1);
        if (i == 0) {
            bw = w;
            bc = c;
        } else {
            if (fabs(w - bw) > 0.01) return FALSE;
            if (fabs(c.r - bc.r) > 0.001 ||
                fabs(c.g - bc.g) > 0.001 ||
                fabs(c.b - bc.b) > 0.001 ||
                fabs(c.a - bc.a) > 0.001)
                return FALSE;
        }
    }
    if (out_w) *out_w = bw;
    if (out_color) *out_color = bc;
    return bw > 0;
}

/* Resolves an inline control's CSS min-width plus chrome extra; 0 when unset. */
static double
inline_control_css_min_width(const ns_inline_attr *r, const ns_box *b)
{
    if (!r || !r->style) return 0;
    double fs = length_or(r->style->values[NS_CSS_FONT_SIZE], 16);
    double mn = ns_css_dimension_px(r->style->values[NS_CSS_MIN_WIDTH], fs,
                                    b ? b->content_width : 0);
    if (mn > 0) mn += ns_control_css_extra_w(r->dom, r->style);
    return mn;
}

/* Paints outer box-shadows for an inline box, approximating blur with stepped rings. */
static void
paint_inline_box_shadow(cairo_t *cr, const ns_style *s, double x, double y,
                        double w, double h, corner_radii radii)
{
    if (!s || !s->values[NS_CSS_BOX_SHADOW] ||
        s->values[NS_CSS_BOX_SHADOW]->kind != NS_CSS_V_SHADOW)
        return;
    const ns_css_shadow_list *sl = &s->values[NS_CSS_BOX_SHADOW]->u.shadow;
    for (int si = sl->n - 1; si >= 0; si--) {
        const ns_css_shadow *sh = &sl->s[si];
        if (sh->inset) continue;
        double sx = x + sh->x - sh->spread;
        double sy = y + sh->y - sh->spread;
        double sw = w + sh->spread * 2;
        double sh_h = h + sh->spread * 2;
        int blur = (int)sh->blur;
        if (blur > 0) {
            int steps = blur > 12 ? 12 : blur;
            if (steps < 1) steps = 1;
            for (int i = steps; i >= 1; i--) {
                double t = (double)i / steps;
                double pad = sh->blur * t;
                double alpha = (sh->a / 255.0) * (1.0 - t) * 0.7;
                cairo_set_source_rgba(cr,
                    sh->r / 255.0, sh->g / 255.0, sh->b / 255.0, alpha);
                fill_outer_shadow(cr, sx - pad, sy - pad,
                                  sw + pad * 2, sh_h + pad * 2,
                                  shadow_spread_radii(radii, sh->spread + pad),
                                  x, y, w, h, radii);
            }
        } else {
            cairo_set_source_rgba(cr,
                sh->r / 255.0, sh->g / 255.0, sh->b / 255.0,
                sh->a / 255.0);
            fill_outer_shadow(cr, sx, sy, sw, sh_h,
                              shadow_spread_radii(radii, sh->spread),
                              x, y, w, h, radii);
        }
    }
}

/* TRUE if image-rendering requests nearest-neighbour scaling (pixelated/crisp-edges). */
static gboolean
style_pixelated(const ns_style *s)
{
    const ns_css_value *ir = s ? s->values[NS_CSS_IMAGE_RENDERING] : NULL;
    return ir && ir->kind == NS_CSS_V_KEYWORD && ir->u.keyword &&
           (strcmp(ir->u.keyword, "pixelated") == 0 ||
            strcmp(ir->u.keyword, "crisp-edges") == 0);
}

/* Offset of a background layer along one axis from its position value:
 * percentages and calc() percentages resolve against free_space (the
 * positioning area minus the tile). */
static double
bg_position_offset(const ns_css_value *p, double free_space)
{
    if (p && p->kind == NS_CSS_V_LENGTH) {
        if (p->u.length.unit == NS_CSS_UNIT_PERCENT)
            return free_space * (p->u.length.v / 100.0);
        return p->u.length.v;
    }
    if (p && p->kind == NS_CSS_V_CALC)
        return free_space * (p->u.calc.pct / 100.0) + p->u.calc.px;
    return 0;
}

/* Paints a background image honoring repeat, size (cover/contain) and position, clipped. */
static void
paint_bg_image_core(cairo_t *cr, ns_image *img,
                    const ns_css_value *rep_v, const ns_css_value *sz,
                    const ns_css_value *px, const ns_css_value *py,
                    gboolean pixelated,
                    double x, double y, double w, double h,
                    double clip_x, double clip_y, double clip_w, double clip_h,
                    corner_radii radii)
{
    if (!img || !img->loaded || !img->texture) return;
    int iw = ns_texture_get_width(img->texture);
    int ih = ns_texture_get_height(img->texture);
    if (iw <= 0 || ih <= 0) return;
    gboolean tile_x = TRUE, tile_y = TRUE;
    const char *repeat = (rep_v && rep_v->kind == NS_CSS_V_KEYWORD)
                         ? rep_v->u.keyword : NULL;
    if (repeat) {
        if (strcmp(repeat, "no-repeat") == 0) { tile_x = tile_y = FALSE; }
        else if (strcmp(repeat, "repeat-x") == 0) { tile_y = FALSE; }
        else if (strcmp(repeat, "repeat-y") == 0) { tile_x = FALSE; }
    }
    double draw_w = iw, draw_h = ih;
    if (sz && sz->kind == NS_CSS_V_KEYWORD && sz->u.keyword) {
        if (strcmp(sz->u.keyword, "cover") == 0) {
            double sx = w / (double)iw;
            double sy = h / (double)ih;
            double sc = sx > sy ? sx : sy;
            draw_w = iw * sc;
            draw_h = ih * sc;
        } else if (strcmp(sz->u.keyword, "contain") == 0) {
            double sx = w / (double)iw;
            double sy = h / (double)ih;
            double sc = sx < sy ? sx : sy;
            draw_w = iw * sc;
            draw_h = ih * sc;
        }
    } else if (sz && sz->kind == NS_CSS_V_LENGTH) {
        draw_w = bg_size_px(sz->u.length.v, sz->u.length.unit, w);
        draw_h = draw_w * ((double)ih / (double)iw);
    } else if (sz && sz->kind == NS_CSS_V_SIZE) {
        gboolean wa = sz->u.size.w_auto;
        gboolean ha = sz->u.size.h_auto;
        if (!wa) draw_w = bg_size_px(sz->u.size.w, sz->u.size.w_unit, w);
        if (!ha) draw_h = bg_size_px(sz->u.size.h, sz->u.size.h_unit, h);
        if (wa && !ha) draw_w = draw_h * ((double)iw / (double)ih);
        else if (!wa && ha) draw_h = draw_w * ((double)ih / (double)iw);
        else if (wa && ha) { draw_w = iw; draw_h = ih; }
    }
    if (draw_w < 1) draw_w = 1;
    if (draw_h < 1) draw_h = 1;
    double off_x = bg_position_offset(px, w - draw_w);
    double off_y = bg_position_offset(py, h - draw_h);
    cairo_surface_t *surf = texture_surface_cached(img->texture, NULL);
    if (!surf) return;
    cairo_save(cr);
    rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, radii);
    cairo_clip(cr);
    cairo_pattern_t *pat = cairo_pattern_create_for_surface(surf);
    cairo_pattern_set_extend(pat,
        (tile_x || tile_y) ? CAIRO_EXTEND_REPEAT : CAIRO_EXTEND_NONE);
    if (pixelated)
        cairo_pattern_set_filter(pat, CAIRO_FILTER_NEAREST);
    cairo_matrix_t m;
    cairo_matrix_init_identity(&m);
    cairo_matrix_scale(&m, (double)iw / draw_w, (double)ih / draw_h);
    cairo_matrix_translate(&m, -(x + off_x), -(y + off_y));
    cairo_pattern_set_matrix(pat, &m);
    cairo_set_source(cr, pat);
    if (tile_x && tile_y) {
        cairo_paint(cr);
    } else if (!tile_x && !tile_y) {
        cairo_rectangle(cr, x + off_x, y + off_y, draw_w, draw_h);
        cairo_fill(cr);
    } else if (tile_x) {
        cairo_rectangle(cr, x, y + off_y, w, draw_h);
        cairo_fill(cr);
    } else {
        cairo_rectangle(cr, x + off_x, y, draw_w, h);
        cairo_fill(cr);
    }
    cairo_pattern_destroy(pat);
    cairo_restore(cr);
}

/* Interpolates the conic-gradient color at an angle fraction, handling repeating stops. */
static void
conic_color_at(const ns_css_gradient *gr, double frac,
               double *r, double *g, double *b, double *a)
{
    double pos = frac - gr->from_deg / 360.0;
    pos -= floor(pos);
    if (!(pos >= 0.0 && pos < 1.0)) pos = 0.0;
    if (gr->repeating) {
        double first = gr->stops[0].pos;
        double cper = gr->stops[gr->n_stops - 1].pos - first;
        if (cper > 0)
            pos = first + (pos - first) - floor((pos - first) / cper) * cper;
    }
    int lo = 0;
    while (lo + 1 < gr->n_stops && gr->stops[lo + 1].pos < pos) lo++;
    int hi = lo + 1;
    if (hi >= gr->n_stops) hi = gr->n_stops - 1;
    double t = 0.0;
    if (gr->stops[hi].pos > gr->stops[lo].pos)
        t = (pos - gr->stops[lo].pos) /
            (gr->stops[hi].pos - gr->stops[lo].pos);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    /* Premultiplied interpolation, as CSS Images 4 requires. */
    const ns_css_gradient_stop *s0 = &gr->stops[lo], *s1 = &gr->stops[hi];
    double a0 = s0->a / 255.0, a1 = s1->a / 255.0;
    double am = a0 * (1 - t) + a1 * t;
    *a = am;
    if (am <= 0) {
        *r = *g = *b = 0;
        return;
    }
    *r = (s0->r * a0 * (1 - t) + s1->r * a1 * t) / (255.0 * am);
    *g = (s0->g * a0 * (1 - t) + s1->g * a1 * t) / (255.0 * am);
    *b = (s0->b * a0 * (1 - t) + s1->b * a1 * t) / (255.0 * am);
}

/* The window [*start, *start + *period] of the gradient line that one
 * repetition of a repeating gradient spans: from its first stop to its
 * last, not from 0 (CSS Images 3, repeating gradients).  frac is shifted so
 * the stops are relative to *start.  A start before 0 is moved forward by
 * whole periods (the same pattern), since a radial pattern cannot start at
 * a negative radius.  Non-repeating gradients span [0, 1]. */
static void
paint_gradient_repeat_window(const ns_css_gradient *gr, double *frac,
                             double *start, double *period)
{
    *start = 0;
    *period = 1.0;
    if (!gr->repeating || gr->n_stops <= 0) return;
    double first = frac[0], last = frac[gr->n_stops - 1];
    if (!(last - first > 0)) return;
    *start = first;
    *period = last - first;
    if (*start < 0)
        *start += ceil(-*start / *period) * *period;
    for (int i = 0; i < gr->n_stops; i++) frac[i] -= first;
}

/* Adds gr's color stops to a cairo pattern so that the result matches
 * premultiplied-alpha interpolation (CSS Images 4). Cairo interpolates
 * stops unpremultiplied, which turns "transparent -> white" grey halfway.
 * Each segment is emitted on its own: a fully transparent end takes the
 * other end's color, which makes both interpolations identical, and a
 * segment between two different non-zero alphas is subdivided. */
static void
paint_gradient_add_stops(cairo_pattern_t *pat, const ns_css_gradient *gr,
                         const double *frac, double period)
{
    enum { SUBDIV = 8 };
    if (gr->n_stops == 1) {
        const ns_css_gradient_stop *st = &gr->stops[0];
        cairo_pattern_add_color_stop_rgba(pat, frac[0] / period,
            st->r / 255.0, st->g / 255.0, st->b / 255.0, st->a / 255.0);
        return;
    }
    for (int i = 0; i + 1 < gr->n_stops; i++) {
        const ns_css_gradient_stop *s0 = &gr->stops[i], *s1 = &gr->stops[i + 1];
        double o0 = frac[i] / period, o1 = frac[i + 1] / period;
        double r0 = s0->r / 255.0, g0 = s0->g / 255.0, b0 = s0->b / 255.0;
        double r1 = s1->r / 255.0, g1 = s1->g / 255.0, b1 = s1->b / 255.0;
        double a0 = s0->a / 255.0, a1 = s1->a / 255.0;
        if (s0->a == 0 && s1->a != 0) { r0 = r1; g0 = g1; b0 = b1; }
        if (s1->a == 0 && s0->a != 0) { r1 = r0; g1 = g0; b1 = b0; }
        cairo_pattern_add_color_stop_rgba(pat, o0, r0, g0, b0, a0);
        if (s0->a != s1->a && s0->a != 0 && s1->a != 0 && o1 > o0) {
            for (int k = 1; k < SUBDIV; k++) {
                double t = (double)k / SUBDIV;
                double am = a0 * (1 - t) + a1 * t;
                cairo_pattern_add_color_stop_rgba(pat, o0 + (o1 - o0) * t,
                    (r0 * a0 * (1 - t) + r1 * a1 * t) / am,
                    (g0 * a0 * (1 - t) + g1 * a1 * t) / am,
                    (b0 * a0 * (1 - t) + b1 * a1 * t) / am, am);
            }
        }
        cairo_pattern_add_color_stop_rgba(pat, o1, r1, g1, b1, a1);
    }
}

/* Paints a linear, radial or conic gradient; conic is built from mesh-pattern wedges. */
static void
paint_bg_gradient_core(cairo_t *cr, const ns_css_gradient *gr,
                       double border_x, double border_y,
                       double border_w, double border_h,
                       double clip_x, double clip_y,
                       double clip_w, double clip_h,
                       corner_radii radii)
{
    double cx = border_x + gr->center_x * border_w + gr->center_x_px;
    double cy = border_y + gr->center_y * border_h + gr->center_y_px;
    if (gr->conic && gr->n_stops > 0) {
        enum { CONIC_BASE = 24, CONIC_CAP = 512 };
        double bnd[CONIC_CAP];
        int nb = 0;
        for (int k = 0; k <= CONIC_BASE; k++)
            bnd[nb++] = k / (double)CONIC_BASE;
        double off = gr->from_deg / 360.0;
        double cper = gr->stops[gr->n_stops - 1].pos - gr->stops[0].pos;
        gboolean repeats = gr->repeating && cper > 1e-3;
        for (int s = 0; s < gr->n_stops; s++) {
            double stop = gr->stops[s].pos;
            if (repeats) stop -= floor(stop / cper) * cper;
            do {
                if (nb >= CONIC_CAP) break;
                double rel_pos = stop + off;
                bnd[nb++] = rel_pos - floor(rel_pos);
                stop += cper;
            } while (repeats && stop < 1.0);
        }
        for (int i = 1; i < nb; i++) {
            double key = bnd[i];
            int j = i - 1;
            while (j >= 0 && bnd[j] > key) { bnd[j + 1] = bnd[j]; j--; }
            bnd[j + 1] = key;
        }
        double r_outer = sqrt(border_w * border_w + border_h * border_h) /
                         cos(G_PI / CONIC_BASE);
        cairo_save(cr);
        rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, radii);
        cairo_clip(cr);
        cairo_pattern_t *mesh = cairo_pattern_create_mesh();
        for (int i = 0; i + 1 < nb; i++) {
            double f1 = bnd[i], f2 = bnd[i + 1];
            double span = f2 - f1;
            if (span < 1e-6) continue;
            double eps = span * 1e-3;
            double a1 = f1 * 2 * G_PI - G_PI / 2;
            double a2 = f2 * 2 * G_PI - G_PI / 2;
            double r1, g1, b1, al1, r2, g2, b2, al2;
            conic_color_at(gr, f1 + eps, &r1, &g1, &b1, &al1);
            conic_color_at(gr, f2 - eps, &r2, &g2, &b2, &al2);
            cairo_mesh_pattern_begin_patch(mesh);
            cairo_mesh_pattern_move_to(mesh, cx, cy);
            cairo_mesh_pattern_line_to(mesh, cx + r_outer * cos(a1),
                                       cy + r_outer * sin(a1));
            cairo_mesh_pattern_line_to(mesh, cx + r_outer * cos(a2),
                                       cy + r_outer * sin(a2));
            cairo_mesh_pattern_line_to(mesh, cx, cy);
            cairo_mesh_pattern_set_corner_color_rgba(mesh, 0, r1, g1, b1, al1);
            cairo_mesh_pattern_set_corner_color_rgba(mesh, 1, r1, g1, b1, al1);
            cairo_mesh_pattern_set_corner_color_rgba(mesh, 2, r2, g2, b2, al2);
            cairo_mesh_pattern_set_corner_color_rgba(mesh, 3, r2, g2, b2, al2);
            cairo_mesh_pattern_end_patch(mesh);
        }
        cairo_set_source(cr, mesh);
        cairo_paint(cr);
        cairo_pattern_destroy(mesh);
        cairo_restore(cr);
    } else {
        cairo_pattern_t *pat;
        double dxh = 0, dyh = 0, r_outer = 1, r_outer_y = 1, line_len;
        if (gr->radial) {
            ns_css_gradient_radii(gr, border_w, border_h, cx - border_x,
                                  cy - border_y, &r_outer, &r_outer_y);
            line_len = r_outer;
        } else {
            double rad = ns_css_gradient_angle(gr, border_w, border_h) *
                         G_PI / 180.0;
            double dx = sin(rad), dy = -cos(rad);
            double half = (fabs(dx) * border_w + fabs(dy) * border_h) / 2.0;
            dxh = dx * half;
            dyh = dy * half;
            line_len = 2.0 * half;
        }
        if (line_len <= 0) line_len = 1;
        double frac[NS_CSS_GRADIENT_STOPS_MAX];
        for (int i = 0; i < gr->n_stops; i++)
            frac[i] = gr->stops[i].pos + gr->stops[i].pos_px / line_len;
        double start, period;
        paint_gradient_repeat_window(gr, frac, &start, &period);
        if (gr->radial) {
            pat = cairo_pattern_create_radial(0, 0, start, 0, 0,
                                              start + period);
            cairo_matrix_t m;
            cairo_matrix_init_scale(&m, 1.0 / r_outer, 1.0 / r_outer_y);
            cairo_matrix_translate(&m, -cx, -cy);
            cairo_pattern_set_matrix(pat, &m);
        } else {
            double x0 = cx - dxh, y0 = cy - dyh;
            double x1 = cx + dxh, y1 = cy + dyh;
            pat = cairo_pattern_create_linear(
                x0 + (x1 - x0) * start, y0 + (y1 - y0) * start,
                x0 + (x1 - x0) * (start + period),
                y0 + (y1 - y0) * (start + period));
        }
        paint_gradient_add_stops(pat, gr, frac, period);
        if (gr->repeating)
            cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
        cairo_save(cr);
        rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, radii);
        cairo_clip(cr);
        cairo_set_source(cr, pat);
        cairo_paint(cr);
        cairo_pattern_destroy(pat);
        cairo_restore(cr);
    }
}

/* Paints a gradient background layer honoring background-size, -position
 * and -repeat. A gradient has no intrinsic size, so an auto dimension
 * (and cover/contain) takes the positioning area's. One tile is painted
 * clipped to itself; repeated tiles come from a rendered pattern. */
static void
paint_bg_gradient_layer(cairo_t *cr, const ns_css_gradient *gr,
                        const ns_css_value *rep_v, const ns_css_value *sz,
                        const ns_css_value *px, const ns_css_value *py,
                        double x, double y, double w, double h,
                        double clip_x, double clip_y,
                        double clip_w, double clip_h, corner_radii radii)
{
    double tw = w, th = h;
    if (sz && sz->kind == NS_CSS_V_LENGTH) {
        tw = bg_size_px(sz->u.length.v, sz->u.length.unit, w);
    } else if (sz && sz->kind == NS_CSS_V_SIZE) {
        if (!sz->u.size.w_auto)
            tw = bg_size_px(sz->u.size.w, sz->u.size.w_unit, w);
        if (!sz->u.size.h_auto)
            th = bg_size_px(sz->u.size.h, sz->u.size.h_unit, h);
    }
    if (!(tw > 0) || !(th > 0)) return;
    double ox = bg_position_offset(px, w - tw);
    double oy = bg_position_offset(py, h - th);
    if (fabs(tw - w) < 0.01 && fabs(th - h) < 0.01 &&
        fabs(ox) < 0.01 && fabs(oy) < 0.01) {
        paint_bg_gradient_core(cr, gr, x, y, w, h,
                               clip_x, clip_y, clip_w, clip_h, radii);
        return;
    }
    gboolean tile_x = TRUE, tile_y = TRUE;
    const char *repeat = (rep_v && rep_v->kind == NS_CSS_V_KEYWORD)
                         ? rep_v->u.keyword : NULL;
    if (repeat) {
        if (strcmp(repeat, "no-repeat") == 0) { tile_x = tile_y = FALSE; }
        else if (strcmp(repeat, "repeat-x") == 0) { tile_y = FALSE; }
        else if (strcmp(repeat, "repeat-y") == 0) { tile_x = FALSE; }
    }
    double tx = x + ox, ty = y + oy;
    if (!tile_x && !tile_y) {
        cairo_save(cr);
        cairo_rectangle(cr, tx, ty, tw, th);
        cairo_clip(cr);
        paint_bg_gradient_core(cr, gr, tx, ty, tw, th,
                               clip_x, clip_y, clip_w, clip_h, radii);
        cairo_restore(cr);
        return;
    }
    double sx = 1, sy = 1;
    cairo_surface_get_device_scale(cairo_get_target(cr), &sx, &sy);
    int pw = (int)ceil(tw * sx), ph = (int)ceil(th * sy);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > 4096) pw = 4096;
    if (ph > 4096) ph = 4096;
    cairo_surface_t *tile = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                       pw, ph);
    if (cairo_surface_status(tile) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(tile);
        return;
    }
    cairo_t *tc = cairo_create(tile);
    cairo_scale(tc, pw / tw, ph / th);
    corner_radii none;
    memset(&none, 0, sizeof none);
    paint_bg_gradient_core(tc, gr, 0, 0, tw, th, 0, 0, tw, th, none);
    cairo_destroy(tc);
    cairo_save(cr);
    rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, radii);
    cairo_clip(cr);
    cairo_pattern_t *pat = cairo_pattern_create_for_surface(tile);
    cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
    cairo_matrix_t m;
    cairo_matrix_init_scale(&m, pw / tw, ph / th);
    cairo_matrix_translate(&m, -tx, -ty);
    cairo_pattern_set_matrix(pat, &m);
    cairo_set_source(cr, pat);
    if (tile_x && tile_y)
        cairo_paint(cr);
    else if (tile_x) {
        cairo_rectangle(cr, clip_x, ty, clip_w, th);
        cairo_fill(cr);
    } else {
        cairo_rectangle(cr, tx, clip_y, tw, clip_h);
        cairo_fill(cr);
    }
    cairo_pattern_destroy(pat);
    cairo_surface_destroy(tile);
    cairo_restore(cr);
}

/* Paints an inline box's background-image over its full rect. */
static void
paint_inline_background_image(cairo_t *cr, const ns_inline_attr *r,
                              const ns_style *s, double x, double y,
                              double w, double h, corner_radii radii)
{
    ns_image *img = r && r->bg_image ? r->bg_image : NULL;
    if (!img) return;
    paint_bg_image_core(cr, img,
        s ? s->values[NS_CSS_BACKGROUND_REPEAT] : NULL,
        s ? s->values[NS_CSS_BACKGROUND_SIZE] : NULL,
        s ? s->values[NS_CSS_BACKGROUND_POSITION_X] : NULL,
        s ? s->values[NS_CSS_BACKGROUND_POSITION_Y] : NULL,
        style_pixelated(s),
        x, y, w, h, x, y, w, h, radii);
}

/* Paints shadow, background and borders for an inline box (e.g. a styled span). */
static void
paint_inline_css_chrome(cairo_t *cr, const ns_inline_attr *r, double x, double y,
                        double w, double h)
{
    const ns_style *s = r ? r->style : NULL;
    if (!ns_style_has_box_paint(s) || w <= 0 || h <= 0) return;
    corner_radii radii = style_border_radii(s, w, h);
    cairo_save(cr);
    paint_inline_box_shadow(cr, s, x, y, w, h, radii);
    rgba bg = rgba_of(s->values[NS_CSS_BACKGROUND_COLOR], 0, 0, 0, 0);
    if (bg.a > 0) {
        set_source_rgba(cr, bg);
        rounded_rect_path(cr, x, y, w, h, radii);
        cairo_fill(cr);
    }
    paint_inline_background_image(cr, r, s, x, y, w, h, radii);
    double uniform_bw = 0;
    rgba uniform_color = {0};
    if (!corner_radii_zero(radii) &&
        style_uniform_solid_border(s, &uniform_bw, &uniform_color)) {
        set_source_rgba(cr, uniform_color);
        cairo_set_line_width(cr, uniform_bw);
        rounded_rect_path(cr, x + uniform_bw / 2.0, y + uniform_bw / 2.0,
                          w - uniform_bw, h - uniform_bw, radii);
        cairo_stroke(cr);
        cairo_restore(cr);
        return;
    }
    const struct {
        ns_css_prop width;
        ns_css_prop style;
        ns_css_prop color;
        double x1, y1, x2, y2;
    } sides[4] = {
        { NS_CSS_BORDER_TOP_WIDTH, NS_CSS_BORDER_TOP_STYLE,
          NS_CSS_BORDER_TOP_COLOR, x, y, x + w, y },
        { NS_CSS_BORDER_RIGHT_WIDTH, NS_CSS_BORDER_RIGHT_STYLE,
          NS_CSS_BORDER_RIGHT_COLOR, x + w, y, x + w, y + h },
        { NS_CSS_BORDER_BOTTOM_WIDTH, NS_CSS_BORDER_BOTTOM_STYLE,
          NS_CSS_BORDER_BOTTOM_COLOR, x, y + h, x + w, y + h },
        { NS_CSS_BORDER_LEFT_WIDTH, NS_CSS_BORDER_LEFT_STYLE,
          NS_CSS_BORDER_LEFT_COLOR, x, y, x, y + h },
    };
    for (int i = 0; i < 4; i++) {
        double bw = length_or(s->values[sides[i].width], 0);
        if (bw <= 0 || !style_side_visible(s, sides[i].width, sides[i].style))
            continue;
        rgba c = rgba_of(s->values[sides[i].color] ? s->values[sides[i].color]
                                                   : s->values[NS_CSS_COLOR], 0, 0, 0, 1);
        set_source_rgba(cr, c);
        cairo_set_line_width(cr, bw);
        cairo_move_to(cr, sides[i].x1, sides[i].y1);
        cairo_line_to(cr, sides[i].x2, sides[i].y2);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

static gboolean g_paint_have_viewport;
static double g_paint_vp_x0, g_paint_vp_y0;
static gboolean g_paint_have_device_vp;
static double g_paint_device_vp[4];

void
ns_paint_set_device_viewport(double x0, double y0, double x1, double y1)
{
    g_paint_device_vp[0] = x0;
    g_paint_device_vp[1] = y0;
    g_paint_device_vp[2] = x1;
    g_paint_device_vp[3] = y1;
    g_paint_have_device_vp = TRUE;
}

void
ns_paint_clear_device_viewport(void)
{
    g_paint_have_device_vp = FALSE;
}

/* Viewport bounds in user space from the device viewport, else the clip extents. */
static void
paint_viewport_user_extents(cairo_t *cr, double *x0, double *y0,
                            double *x1, double *y1)
{
    if (!g_paint_have_device_vp) {
        cairo_clip_extents(cr, x0, y0, x1, y1);
        return;
    }
    double xs[4] = { g_paint_device_vp[0], g_paint_device_vp[2],
                     g_paint_device_vp[0], g_paint_device_vp[2] };
    double ys[4] = { g_paint_device_vp[1], g_paint_device_vp[1],
                     g_paint_device_vp[3], g_paint_device_vp[3] };
    for (int i = 0; i < 4; i++)
        cairo_device_to_user(cr, &xs[i], &ys[i]);
    *x0 = *x1 = xs[0];
    *y0 = *y1 = ys[0];
    for (int i = 1; i < 4; i++) {
        *x0 = MIN(*x0, xs[i]);
        *x1 = MAX(*x1, xs[i]);
        *y0 = MIN(*y0, ys[i]);
        *y1 = MAX(*y1, ys[i]);
    }
}

static const char *
bg_layer_keyword(const ns_style *s, ns_css_prop prop, int li)
{
    const ns_css_value *v = s ? ns_css_value_layer(s->values[prop], li) : NULL;
    return v && v->kind == NS_CSS_V_KEYWORD ? v->u.keyword : NULL;
}

/* Computes the background-clip rect (border/padding/content box) for a layer. */
static void
bg_layer_clip_area(const ns_box *b, int li,
                   double bx, double by, double bw, double bh,
                   double *x, double *y, double *w, double *h)
{
    const char *k = bg_layer_keyword(b->style, NS_CSS_BACKGROUND_CLIP, li);
    *x = bx; *y = by; *w = bw; *h = bh;
    if (k && strcmp(k, "padding-box") == 0) {
        *x += b->border.left; *y += b->border.top;
        *w -= b->border.left + b->border.right;
        *h -= b->border.top + b->border.bottom;
    } else if (k && strcmp(k, "content-box") == 0) {
        *x += b->border.left + b->padding.left;
        *y += b->border.top + b->padding.top;
        *w -= b->border.left + b->border.right + b->padding.left + b->padding.right;
        *h -= b->border.top + b->border.bottom + b->padding.top + b->padding.bottom;
    }
    if (*w < 0) *w = 0;
    if (*h < 0) *h = 0;
}

/* Computes the background positioning area for a layer; fixed uses the viewport. */
static void
bg_layer_origin_area(const ns_box *b, int li,
                     double bx, double by, double bw, double bh,
                     double *x, double *y, double *w, double *h)
{
    const char *att = bg_layer_keyword(b->style, NS_CSS_BACKGROUND_ATTACHMENT, li);
    if (att && strcmp(att, "fixed") == 0) {
        *x = g_paint_have_viewport ? g_paint_vp_x0 : 0;
        *y = g_paint_have_viewport ? g_paint_vp_y0 : 0;
        *w = MAX(ns_css_viewport_w(), 1);
        *h = MAX(ns_css_viewport_h(), 1);
        return;
    }
    const char *k = bg_layer_keyword(b->style, NS_CSS_BACKGROUND_ORIGIN, li);
    *x = bx + b->border.left;
    *y = by + b->border.top;
    *w = bw - b->border.left - b->border.right;
    *h = bh - b->border.top - b->border.bottom;
    if (k && strcmp(k, "border-box") == 0) {
        *x = bx; *y = by; *w = bw; *h = bh;
    } else if (k && strcmp(k, "content-box") == 0) {
        *x += b->padding.left;
        *y += b->padding.top;
        *w -= b->padding.left + b->padding.right;
        *h -= b->padding.top + b->padding.bottom;
    }
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}

/* Parses a 1-4 value border-image-width/outset list into px per side (top, right, ...). */
static void
border_image_quad(const char *text, double font_px, double box_w, double box_h,
                  const double border_px[4], const double slice_px[4],
                  double out[4])
{
    char **tokens = g_strsplit(text ? text : "", " ", 6);
    char *vals[4] = { NULL };
    int n = 0;
    for (char **t = tokens; *t && n < 4; t++) {
        if (!**t || g_ascii_strcasecmp(*t, "fill") == 0) continue;
        vals[n++] = *t;
    }
    const char *q[4] = {
        n >= 1 ? vals[0] : "1",
        n >= 2 ? vals[1] : (n >= 1 ? vals[0] : "1"),
        n >= 3 ? vals[2] : (n >= 1 ? vals[0] : "1"),
        n >= 4 ? vals[3] : (n >= 2 ? vals[1] : (n >= 1 ? vals[0] : "1")),
    };
    for (int i = 0; i < 4; i++) {
        double basis = (i == 0 || i == 2) ? box_h : box_w;
        double num = 0;
        char *end = NULL;
        if (g_ascii_strcasecmp(q[i], "auto") == 0) {
            out[i] = slice_px ? slice_px[i] : border_px[i];
            continue;
        }
        num = g_ascii_strtod(q[i], &end);
        if (!end || end == q[i]) { out[i] = border_px[i]; continue; }
        if (*end == '%') out[i] = num * basis / 100.0;
        else if (g_ascii_strcasecmp(end, "px") == 0) out[i] = num;
        else if (g_ascii_strcasecmp(end, "em") == 0 ||
                 g_ascii_strcasecmp(end, "rem") == 0) out[i] = num * font_px;
        else if (!*end) out[i] = num * border_px[i];
        else out[i] = border_px[i];
        if (out[i] < 0) out[i] = 0;
    }
    g_strfreev(tokens);
}

/* Parses border-image-slice into px against the image size; reports the fill keyword. */
static void
border_image_slices(const char *text, double iw, double ih, double out[4],
                    gboolean *fill)
{
    *fill = text && strstr(text, "fill") != NULL;
    char **tokens = g_strsplit(text ? text : "", " ", 6);
    char *vals[4] = { NULL };
    int n = 0;
    for (char **t = tokens; *t && n < 4; t++) {
        if (!**t || g_ascii_strcasecmp(*t, "fill") == 0) continue;
        vals[n++] = *t;
    }
    const char *q[4] = {
        n >= 1 ? vals[0] : "100%",
        n >= 2 ? vals[1] : (n >= 1 ? vals[0] : "100%"),
        n >= 3 ? vals[2] : (n >= 1 ? vals[0] : "100%"),
        n >= 4 ? vals[3] : (n >= 2 ? vals[1] : (n >= 1 ? vals[0] : "100%")),
    };
    for (int i = 0; i < 4; i++) {
        double basis = (i == 0 || i == 2) ? ih : iw;
        char *end = NULL;
        double num = g_ascii_strtod(q[i], &end);
        if (!end || end == q[i]) num = basis;
        else if (*end == '%') num = num * basis / 100.0;
        out[i] = CLAMP(num, 0, basis);
    }
    if (out[0] + out[2] > ih) { out[0] = ih * out[0] / (out[0] + out[2]); out[2] = ih - out[0]; }
    if (out[3] + out[1] > iw) { out[3] = iw * out[3] / (out[3] + out[1]); out[1] = iw - out[3]; }
    g_strfreev(tokens);
}

/* Draws one nine-slice piece into its destination with stretch/repeat/round
 * tiling. The tile scales apply on an axis that is not stretched. */
static void
border_image_draw_piece(cairo_t *cr, cairo_surface_t *surf,
                        double sx, double sy, double sw, double sh,
                        double dx, double dy, double dw, double dh,
                        const char *repeat_x, const char *repeat_y,
                        double tile_scale_x, double tile_scale_y)
{
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    double scale_x = dw / sw, scale_y = dh / sh;
    gboolean tile_x = repeat_x && strcmp(repeat_x, "stretch") != 0;
    gboolean tile_y = repeat_y && strcmp(repeat_y, "stretch") != 0;
    if (tile_x) {
        scale_x = tile_scale_x;
        if (strcmp(repeat_x, "round") == 0) {
            double count = MAX(1, floor(dw / (sw * scale_x) + 0.5));
            scale_x = dw / (sw * count);
        }
    }
    if (tile_y) {
        scale_y = tile_scale_y;
        if (strcmp(repeat_y, "round") == 0) {
            double count = MAX(1, floor(dh / (sh * scale_y) + 0.5));
            scale_y = dh / (sh * count);
        }
    }
    cairo_save(cr);
    cairo_rectangle(cr, dx, dy, dw, dh);
    cairo_clip(cr);
    cairo_pattern_t *pat = cairo_pattern_create_for_surface(surf);
    cairo_pattern_set_extend(pat, (tile_x || tile_y) ? CAIRO_EXTEND_REPEAT
                                                     : CAIRO_EXTEND_PAD);
    cairo_matrix_t m;
    double off_x = tile_x ? (dw - sw * scale_x) / 2.0 : 0;
    double off_y = tile_y ? (dh - sh * scale_y) / 2.0 : 0;
    if (tile_x && strcmp(repeat_x, "round") == 0) off_x = 0;
    if (tile_y && strcmp(repeat_y, "round") == 0) off_y = 0;
    if (tile_x || tile_y) {
        cairo_surface_t *piece = cairo_surface_create_similar_image(
            surf, CAIRO_FORMAT_ARGB32, MAX(1, (int)ceil(sw)), MAX(1, (int)ceil(sh)));
        cairo_t *pc = cairo_create(piece);
        cairo_set_source_surface(pc, surf, -sx, -sy);
        cairo_paint(pc);
        cairo_destroy(pc);
        cairo_pattern_destroy(pat);
        pat = cairo_pattern_create_for_surface(piece);
        cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
        cairo_matrix_init_scale(&m, 1.0 / scale_x, 1.0 / scale_y);
        cairo_matrix_translate(&m, -(dx + off_x), -(dy + off_y));
        cairo_pattern_set_matrix(pat, &m);
        cairo_set_source(cr, pat);
        cairo_paint(cr);
        cairo_pattern_destroy(pat);
        cairo_surface_destroy(piece);
    } else {
        cairo_matrix_init_scale(&m, 1.0 / scale_x, 1.0 / scale_y);
        cairo_matrix_translate(&m, -dx, -dy);
        cairo_matrix_translate(&m, sx * scale_x, sy * scale_y);
        cairo_pattern_set_matrix(pat, &m);
        cairo_set_source(cr, pat);
        cairo_paint(cr);
        cairo_pattern_destroy(pat);
    }
    cairo_restore(cr);
}

/* How much a border edge scales its slice, and failing that the opposite
 * edge; 1 when neither has both a slice and a width. */
static double
border_image_edge_scale(double width, double slice,
                        double opposite_width, double opposite_slice)
{
    if (width > 0 && slice > 0) return width / slice;
    if (opposite_width > 0 && opposite_slice > 0)
        return opposite_width / opposite_slice;
    return 1;
}

/* Paints border-image (url or gradient source) as nine slices; FALSE if not applicable. */
static gboolean
paint_border_image(cairo_t *cr, const ns_box *b,
                   double bx, double by, double bw, double bh)
{
    const ns_style *s = b->style;
    const ns_css_value *src = s ? s->values[NS_CSS_BORDER_IMAGE_SOURCE] : NULL;
    if (!src || (src->kind != NS_CSS_V_GRADIENT && src->kind != NS_CSS_V_URL))
        return FALSE;
    const ns_css_value *fs = s->values[NS_CSS_FONT_SIZE];
    double font_px = fs && fs->kind == NS_CSS_V_LENGTH ? fs->u.length.v : 16;
    double border_px[4] = { b->border.top, b->border.right,
                            b->border.bottom, b->border.left };
    const ns_css_value *ov = s->values[NS_CSS_BORDER_IMAGE_OUTSET];
    double outset[4] = { 0, 0, 0, 0 };
    if (ov && ov->kind == NS_CSS_V_KEYWORD)
        border_image_quad(ov->u.keyword, font_px, bw, bh, border_px, NULL,
                          outset);
    else
        for (int i = 0; i < 4; i++) outset[i] = 0;
    double ax = bx - outset[3], ay = by - outset[0];
    double aw = bw + outset[3] + outset[1], ah = bh + outset[0] + outset[2];
    if (aw <= 0 || ah <= 0) return FALSE;
    cairo_surface_t *surf = NULL;
    gboolean own = FALSE;
    double iw, ih;
    if (src->kind == NS_CSS_V_URL) {
        ns_image *img = b->media ? b->media->border_image : NULL;
        if (!img || !img->loaded || !img->texture) return FALSE;
        surf = texture_surface_cached(img->texture, NULL);
        if (!surf) return FALSE;
        iw = ns_texture_get_width(img->texture);
        ih = ns_texture_get_height(img->texture);
    } else {
        iw = ceil(aw);
        ih = ceil(ah);
        /* The gradient is rendered at most 4096 px a side, like the other
         * scratch surfaces: a huge box (or border-image-outset) would
         * otherwise allocate gigabytes on every repaint.  The device scale
         * keeps the surface's logical size iw x ih for the slicing below. */
        double k = MIN(1.0, 4096.0 / MAX(iw, ih));
        surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                          MAX(1, (int)ceil(iw * k)),
                                          MAX(1, (int)ceil(ih * k)));
        cairo_surface_set_device_scale(surf, k, k);
        cairo_t *gc = cairo_create(surf);
        corner_radii none;
        memset(&none, 0, sizeof none);
        paint_bg_gradient_core(gc, &src->u.gradient, 0, 0, iw, ih,
                               0, 0, iw, ih, none);
        cairo_destroy(gc);
        own = TRUE;
    }
    if (iw <= 0 || ih <= 0) {
        if (own) cairo_surface_destroy(surf);
        return FALSE;
    }
    const ns_css_value *sv = s->values[NS_CSS_BORDER_IMAGE_SLICE];
    double slice[4];
    gboolean fill = FALSE;
    border_image_slices(sv && sv->kind == NS_CSS_V_KEYWORD ? sv->u.keyword : "100%",
                        iw, ih, slice, &fill);
    const ns_css_value *wv = s->values[NS_CSS_BORDER_IMAGE_WIDTH];
    double width[4];
    border_image_quad(wv && wv->kind == NS_CSS_V_KEYWORD ? wv->u.keyword : "1",
                      font_px, aw, ah, border_px, slice, width);
    double wsum = width[3] + width[1], hsum = width[0] + width[2];
    if (wsum > aw && wsum > 0) { width[3] *= aw / wsum; width[1] *= aw / wsum; }
    if (hsum > ah && hsum > 0) { width[0] *= ah / hsum; width[2] *= ah / hsum; }
    const ns_css_value *rv = s->values[NS_CSS_BORDER_IMAGE_REPEAT];
    char **rep = g_strsplit(rv && rv->kind == NS_CSS_V_KEYWORD ? rv->u.keyword
                                                                : "stretch", " ", 3);
    const char *rep_x = rep[0] && *rep[0] ? rep[0] : "stretch";
    const char *rep_y = rep[0] && rep[1] && *rep[1] ? rep[1] : rep_x;
    double st = slice[0], sr = slice[1], sb = slice[2], sl = slice[3];
    double wt = width[0], wr = width[1], wb = width[2], wl = width[3];
    double mid_sw = iw - sl - sr, mid_sh = ih - st - sb;
    double mid_dw = aw - wl - wr, mid_dh = ah - wt - wb;
    double scale_t = border_image_edge_scale(wt, st, wb, sb);
    double scale_b = border_image_edge_scale(wb, sb, wt, st);
    double scale_l = border_image_edge_scale(wl, sl, wr, sr);
    double scale_r = border_image_edge_scale(wr, sr, wl, sl);
    cairo_save(cr);
    border_image_draw_piece(cr, surf, 0, 0, sl, st, ax, ay, wl, wt, "stretch", "stretch", 1, 1);
    border_image_draw_piece(cr, surf, iw - sr, 0, sr, st, ax + aw - wr, ay, wr, wt, "stretch", "stretch", 1, 1);
    border_image_draw_piece(cr, surf, 0, ih - sb, sl, sb, ax, ay + ah - wb, wl, wb, "stretch", "stretch", 1, 1);
    border_image_draw_piece(cr, surf, iw - sr, ih - sb, sr, sb, ax + aw - wr, ay + ah - wb, wr, wb, "stretch", "stretch", 1, 1);
    border_image_draw_piece(cr, surf, sl, 0, mid_sw, st, ax + wl, ay, mid_dw, wt, rep_x, "stretch",
                            scale_t, 1);
    border_image_draw_piece(cr, surf, sl, ih - sb, mid_sw, sb, ax + wl, ay + ah - wb, mid_dw, wb, rep_x, "stretch",
                            scale_b, 1);
    border_image_draw_piece(cr, surf, 0, st, sl, mid_sh, ax, ay + wt, wl, mid_dh, "stretch", rep_y,
                            1, scale_l);
    border_image_draw_piece(cr, surf, iw - sr, st, sr, mid_sh, ax + aw - wr, ay + wt, wr, mid_dh, "stretch", rep_y,
                            1, scale_r);
    if (fill)
        border_image_draw_piece(cr, surf, sl, st, mid_sw, mid_sh, ax + wl, ay + wt, mid_dw, mid_dh, rep_x, rep_y,
                                scale_t, scale_l);
    cairo_restore(cr);
    g_strfreev(rep);
    if (own) cairo_surface_destroy(surf);
    return TRUE;
}

/* Draws the bar of a <progress> or <meter> that is a block box, inside (x, y, w, h). */
static void
paint_block_gauge(cairo_t *cr, const ns_box *b, double x, double y, double w,
                  double h, corner_radii radii)
{
    const ns_node *n = b->kind == NS_BOX_BLOCK ? b->dom : NULL;
    if (!n || n->kind != NS_NODE_ELEMENT || !n->name || w <= 0 || h <= 0) return;
    gboolean is_progress = strcmp(n->name, "progress") == 0;
    if (!is_progress && strcmp(n->name, "meter") != 0) return;
    const ns_style *s = b->style;
    gboolean native = !(s && keyword_is(s->values[NS_CSS_APPEARANCE], "none"));
    const ns_css_value *ac = s ? s->values[NS_CSS_ACCENT_COLOR] : NULL;
    rgba fill = rgba_of(ac && ac->kind == NS_CSS_V_COLOR ? ac : NULL,
                        0.13, 0.36, 0.80, 1);
    double frac;
    if (is_progress) {
        frac = ns_progress_state_for(n).frac;
        const ns_css_value *value_bg = s && s->progress_value
            ? s->progress_value->values[NS_CSS_BACKGROUND_COLOR] : NULL;
        if (value_bg && value_bg->kind == NS_CSS_V_COLOR)
            fill = rgba_of(value_bg, fill.r, fill.g, fill.b, fill.a);
    } else {
        ns_meter_state st = ns_meter_state_for(n);
        guint8 rgb[3];
        ns_meter_quality_rgb(st.quality, rgb);
        frac = st.frac;
        fill = (rgba){ rgb[0] / 255.0, rgb[1] / 255.0, rgb[2] / 255.0, 1 };
    }
    if (frac > 1) frac = 1;
    if (native)
        for (int i = 0; i < 4; i++) radii.x[i] = radii.y[i] = h / 2.0;
    cairo_save(cr);
    rounded_rect_path(cr, x, y, w, h, radii);
    if (native) {
        cairo_set_source_rgb(cr, 0.88, 0.88, 0.90);
        cairo_fill_preserve(cr);
    }
    cairo_clip(cr);
    set_source_rgba(cr, fill);
    if (frac >= 0)
        cairo_rectangle(cr, x, y, w * frac, h);
    else if (native)
        cairo_rectangle(cr, x + w * 0.325, y, w * 0.35, h);
    cairo_fill(cr);
    cairo_restore(cr);
}

/* Strokes the outline around a border box at its outline-offset. */
static void
paint_outline(cairo_t *cr, const ns_style *s, double border_x, double border_y,
              double border_w, double border_h)
{
    double ow = length_or(s->values[NS_CSS_OUTLINE_WIDTH], 0);
    const ns_css_value *ostyle = s->values[NS_CSS_OUTLINE_STYLE];
    gboolean ostyle_drawable = ostyle && ostyle->kind == NS_CSS_V_KEYWORD &&
        ostyle->u.keyword && strcmp(ostyle->u.keyword, "none") != 0 &&
        strcmp(ostyle->u.keyword, "hidden") != 0;
    if (ow > 0 && ostyle_drawable) {
        double off = length_or(s->values[NS_CSS_OUTLINE_OFFSET], 0);
        rgba oc = rgba_of(s->values[NS_CSS_OUTLINE_COLOR], 0, 0, 0, 1);
        cairo_save(cr);
        set_source_rgba(cr, oc);
        cairo_set_line_width(cr, ow);
        if (strcmp(ostyle->u.keyword, "dashed") == 0) {
            double dashes[] = { ow * 3, ow * 2 };
            cairo_set_dash(cr, dashes, 2, 0);
        } else if (strcmp(ostyle->u.keyword, "dotted") == 0) {
            double dashes[] = { ow, ow };
            cairo_set_dash(cr, dashes, 2, 0);
        }
        cairo_rectangle(cr,
            border_x - off - ow / 2.0,
            border_y - off - ow / 2.0,
            border_w + (off + ow / 2.0) * 2,
            border_h + (off + ow / 2.0) * 2);
        cairo_stroke(cr);
        cairo_restore(cr);
    }
}

/* Paints a block's decorations: shadows, background layers, mask, borders and outline. */
static void
paint_block(cairo_t *cr, const ns_box *b)
{
    double border_x = b->x + b->margin.left;
    double border_y = b->y + b->margin.top;
    double border_w = ns_box_border_width(b);
    double border_h = ns_box_border_height(b);
    double legend_inset = 0;
    double gap_x0 = 0, gap_x1 = 0, gap_y0 = 0, gap_y1 = 0;
    gboolean legend_gap = ns_box_fieldset_legend_gap(b, &legend_inset,
                                                     &gap_x0, &gap_x1,
                                                     &gap_y0, &gap_y1);
    if (legend_gap) {
        border_y += legend_inset;
        border_h -= legend_inset;
    }

    if (border_w <= 0 || border_h <= 0) return;

    const ns_style *s = b->style;
    corner_radii radii = box_border_radii(b, border_w, border_h);

    const ns_css_value *bg_head = s ? s->values[NS_CSS_BACKGROUND_IMAGE] : NULL;
    int n_bg_layers = ns_css_value_layer_count(bg_head);
    int last_bg_layer = n_bg_layers > 0 ? n_bg_layers - 1 : 0;
    double clip_x, clip_y, clip_w, clip_h;
    bg_layer_clip_area(b, last_bg_layer, border_x, border_y, border_w, border_h,
                       &clip_x, &clip_y, &clip_w, &clip_h);

    if (s && s->values[NS_CSS_BOX_SHADOW] &&
        s->values[NS_CSS_BOX_SHADOW]->kind == NS_CSS_V_SHADOW) {
        const ns_css_shadow_list *sl = &s->values[NS_CSS_BOX_SHADOW]->u.shadow;
        for (int si = sl->n - 1; si >= 0; si--) {
            const ns_css_shadow *sh = &sl->s[si];
            if (sh->inset) continue;
            double sx = border_x + sh->x - sh->spread;
            double sy = border_y + sh->y - sh->spread;
            double sw = border_w + sh->spread * 2;
            double sh_h = border_h + sh->spread * 2;
            corner_radii shadow_radii = shadow_spread_radii(radii, sh->spread);
            cairo_save(cr);
            if (sh->blur > 0) {
                paint_blurred_box_shadow(cr, sx, sy, sw, sh_h, shadow_radii,
                    sh->blur,
                    sh->r / 255.0, sh->g / 255.0, sh->b / 255.0, sh->a / 255.0,
                    border_x, border_y, border_w, border_h, radii);
            } else {
                cairo_set_source_rgba(cr,
                    sh->r / 255.0, sh->g / 255.0, sh->b / 255.0,
                    sh->a / 255.0);
                fill_outer_shadow(cr, sx, sy, sw, sh_h, shadow_radii,
                                  border_x, border_y, border_w, border_h,
                                  radii);
            }
            cairo_restore(cr);
        }
    }

    gboolean has_mask = s && s->values[NS_CSS_MASK_IMAGE] &&
                        s->values[NS_CSS_MASK_IMAGE]->kind == NS_CSS_V_URL;
    rgba bg = rgba_anim(b, NS_CSS_ANIM_TARGET_BG_COLOR,
                        s ? s->values[NS_CSS_BACKGROUND_COLOR] : NULL,
                        0, 0, 0, 0);
    if (bg.a > 0 && !has_mask) {
        set_source_rgba(cr, bg);
        rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, radii);
        cairo_fill(cr);
    }

    if (bg.a > 0 && has_mask && b->media && b->media->bg_image) {
        ns_image *mimg = b->media->bg_image;
        int iw = mimg->loaded && mimg->texture
                 ? ns_texture_get_width(mimg->texture) : 0;
        int ih = mimg->loaded && mimg->texture
                 ? ns_texture_get_height(mimg->texture) : 0;
        if (iw > 0 && ih > 0 && clip_w > 0 && clip_h > 0) {
            double sc = MIN(clip_w / iw, clip_h / ih);
            double draw_w = iw * sc, draw_h = ih * sc;
            double off_x = (clip_w - draw_w) / 2.0;
            double off_y = (clip_h - draw_h) / 2.0;
            cairo_surface_t *surf = texture_surface_cached(mimg->texture, NULL);
            if (surf) {
                cairo_save(cr);
                rounded_rect_path(cr, clip_x, clip_y, clip_w, clip_h, radii);
                cairo_clip(cr);
                set_source_rgba(cr, bg);
                cairo_pattern_t *mp = cairo_pattern_create_for_surface(surf);
                cairo_matrix_t mm;
                cairo_matrix_init_identity(&mm);
                cairo_matrix_scale(&mm, (double)iw / draw_w,
                                   (double)ih / draw_h);
                cairo_matrix_translate(&mm, -(clip_x + off_x),
                                       -(clip_y + off_y));
                cairo_pattern_set_matrix(mp, &mm);
                cairo_mask(cr, mp);
                cairo_pattern_destroy(mp);
                cairo_restore(cr);
            }
        }
    }

    for (int li = n_bg_layers - 1; li >= 0; li--) {
        const ns_css_value *lv = ns_css_value_layer(bg_head, li);
        double lclip_x, lclip_y, lclip_w, lclip_h;
        double lpos_x, lpos_y, lpos_w, lpos_h;
        bg_layer_clip_area(b, li, border_x, border_y, border_w, border_h,
                           &lclip_x, &lclip_y, &lclip_w, &lclip_h);
        bg_layer_origin_area(b, li, border_x, border_y, border_w, border_h,
                             &lpos_x, &lpos_y, &lpos_w, &lpos_h);
        if (lv->kind == NS_CSS_V_GRADIENT) {
            paint_bg_gradient_layer(cr, &lv->u.gradient,
                ns_css_value_layer(s->values[NS_CSS_BACKGROUND_REPEAT], li),
                ns_css_value_layer(s->values[NS_CSS_BACKGROUND_SIZE], li),
                ns_css_value_layer(s->values[NS_CSS_BACKGROUND_POSITION_X], li),
                ns_css_value_layer(s->values[NS_CSS_BACKGROUND_POSITION_Y], li),
                lpos_x, lpos_y, lpos_w, lpos_h,
                lclip_x, lclip_y, lclip_w, lclip_h, radii);
            continue;
        }
        if (lv->kind != NS_CSS_V_URL) continue;
        ns_image *img = NULL;
        if (b->media && b->media->bg_layer_images &&
            li < (int)b->media->bg_layer_images->len)
            img = g_ptr_array_index(b->media->bg_layer_images, li);
        else if (b->media)
            img = b->media->bg_image;
        if (!img) continue;
        paint_bg_image_core(cr, img,
            ns_css_value_layer(s->values[NS_CSS_BACKGROUND_REPEAT], li),
            ns_css_value_layer(s->values[NS_CSS_BACKGROUND_SIZE], li),
            ns_css_value_layer(s->values[NS_CSS_BACKGROUND_POSITION_X], li),
            ns_css_value_layer(s->values[NS_CSS_BACKGROUND_POSITION_Y], li),
            style_pixelated(s),
            lpos_x, lpos_y, lpos_w, lpos_h,
            lclip_x, lclip_y, lclip_w, lclip_h, radii);
    }

    paint_block_gauge(cr, b,
        border_x + b->border.left, border_y + b->border.top,
        border_w - b->border.left - b->border.right,
        border_h - b->border.top - b->border.bottom, radii);

    if (s && s->values[NS_CSS_BOX_SHADOW] &&
        s->values[NS_CSS_BOX_SHADOW]->kind == NS_CSS_V_SHADOW) {
        const ns_css_shadow_list *sl = &s->values[NS_CSS_BOX_SHADOW]->u.shadow;
        for (int si = sl->n - 1; si >= 0; si--) {
            const ns_css_shadow *sh = &sl->s[si];
            if (!sh->inset) continue;
            paint_inset_box_shadow(cr, sh,
                border_x + b->border.left, border_y + b->border.top,
                border_w - b->border.left - b->border.right,
                border_h - b->border.top - b->border.bottom,
                corner_radii_shrink(radii, b->border.top, b->border.right,
                                    b->border.bottom, b->border.left));
        }
    }

    if (legend_gap) {
        double cx0, cy0, cx1, cy1;
        cairo_save(cr);
        cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_rectangle(cr, cx0, cy0, cx1 - cx0, cy1 - cy0);
        cairo_rectangle(cr, gap_x0, gap_y0, gap_x1 - gap_x0, gap_y1 - gap_y0);
        cairo_clip(cr);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    }
    if (s && paint_border_image(cr, b, border_x, border_y, border_w, border_h)) {
        if (legend_gap) cairo_restore(cr);
        paint_outline(cr, s, border_x, border_y, border_w, border_h);
        return;
    }
    if (s) {
        double uniform_bw = 0;
        rgba uniform_color = {0};
        gboolean drew_uniform = FALSE;
        if (!corner_radii_zero(radii) &&
            style_uniform_solid_border(s, &uniform_bw, &uniform_color)) {
            set_source_rgba(cr, uniform_color);
            cairo_set_line_width(cr, uniform_bw);
            rounded_rect_path(cr,
                              border_x + uniform_bw / 2.0,
                              border_y + uniform_bw / 2.0,
                              border_w - uniform_bw,
                              border_h - uniform_bw,
                              radii);
            cairo_stroke(cr);
            drew_uniform = TRUE;
        }
        const struct {
            double w;
            const ns_css_value *col;
            const ns_css_value *style;
            double x1, y1, x2, y2;
        } sides[4] = {
            { b->border.top,
              s->values[NS_CSS_BORDER_TOP_COLOR],
              s->values[NS_CSS_BORDER_TOP_STYLE],
              border_x, border_y + b->border.top / 2.0,
              border_x + border_w, border_y + b->border.top / 2.0 },
            { b->border.right,
              s->values[NS_CSS_BORDER_RIGHT_COLOR],
              s->values[NS_CSS_BORDER_RIGHT_STYLE],
              border_x + border_w - b->border.right / 2.0, border_y,
              border_x + border_w - b->border.right / 2.0, border_y + border_h },
            { b->border.bottom,
              s->values[NS_CSS_BORDER_BOTTOM_COLOR],
              s->values[NS_CSS_BORDER_BOTTOM_STYLE],
              border_x, border_y + border_h - b->border.bottom / 2.0,
              border_x + border_w, border_y + border_h - b->border.bottom / 2.0 },
            { b->border.left,
              s->values[NS_CSS_BORDER_LEFT_COLOR],
              s->values[NS_CSS_BORDER_LEFT_STYLE],
              border_x + b->border.left / 2.0, border_y,
              border_x + b->border.left / 2.0, border_y + border_h },
        };
        if (!drew_uniform && !corner_radii_zero(radii)) {
            double bw[4] = { b->border.top, b->border.right,
                             b->border.bottom, b->border.left };
            corner_radii inner = corner_radii_shrink(radii, bw[0], bw[1],
                                                     bw[2], bw[3]);
            double x0 = border_x, y0 = border_y;
            double x1 = border_x + border_w, y1 = border_y + border_h;
            double depth = MIN(border_w, border_h) / 2.0;
            double dx[4], dy[4];
            const double cxs[4] = { x0, x1, x1, x0 }, cys[4] = { y0, y0, y1, y1 };
            const double sx[4] = { 1, -1, -1, 1 }, sy[4] = { 1, 1, -1, -1 };
            for (int c = 0; c < 4; c++) {
                double hx = (c == NS_CORNER_TL || c == NS_CORNER_BL) ? bw[3] : bw[1];
                double vy = (c == NS_CORNER_TL || c == NS_CORNER_TR) ? bw[0] : bw[2];
                double m = MAX(MAX(hx, vy), 1e-6);
                dx[c] = cxs[c] + sx[c] * hx / m * depth;
                dy[c] = cys[c] + sy[c] * vy / m * depth;
            }
            for (int i = 0; i < 4; i++) {
                if (sides[i].w <= 0) continue;
                const ns_css_value *bs = sides[i].style;
                if (!bs || bs->kind != NS_CSS_V_KEYWORD || !bs->u.keyword ||
                    strcmp(bs->u.keyword, "none") == 0 ||
                    strcmp(bs->u.keyword, "hidden") == 0)
                    continue;
                rgba c = rgba_of(sides[i].col ? sides[i].col
                                              : s->values[NS_CSS_COLOR],
                                 0, 0, 0, 1);
                if (c.a <= 0) continue;
                int a = i, z = (i + 1) % 4;
                cairo_save(cr);
                cairo_move_to(cr, cxs[a], cys[a]);
                cairo_line_to(cr, cxs[z], cys[z]);
                cairo_line_to(cr, dx[z], dy[z]);
                cairo_line_to(cr, dx[a], dy[a]);
                cairo_close_path(cr);
                cairo_clip(cr);
                cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
                rounded_rect_path(cr, x0, y0, border_w, border_h, radii);
                rounded_rect_path(cr, x0 + bw[3], y0 + bw[0],
                                  border_w - bw[1] - bw[3],
                                  border_h - bw[0] - bw[2], inner);
                set_source_rgba(cr, c);
                cairo_fill(cr);
                cairo_restore(cr);
            }
            drew_uniform = TRUE;
        }
        for (int i = 0; !drew_uniform && i < 4; i++) {
            if (sides[i].w <= 0) continue;
            const ns_css_value *bs = sides[i].style;
            if (!bs || bs->kind != NS_CSS_V_KEYWORD || !bs->u.keyword ||
                strcmp(bs->u.keyword, "none") == 0 ||
                strcmp(bs->u.keyword, "hidden") == 0)
                continue;
            rgba c = rgba_of(sides[i].col ? sides[i].col
                                          : (s ? s->values[NS_CSS_COLOR] : NULL),
                             0, 0, 0, 1);
            set_source_rgba(cr, c);
            cairo_set_line_width(cr, sides[i].w);
            cairo_save(cr);
            if (strcmp(bs->u.keyword, "dashed") == 0) {
                double dashes[] = { sides[i].w * 3, sides[i].w * 2 };
                cairo_set_dash(cr, dashes, 2, 0);
            } else if (strcmp(bs->u.keyword, "dotted") == 0) {
                double dashes[] = { sides[i].w, sides[i].w };
                cairo_set_dash(cr, dashes, 2, 0);
            }
            double x1 = sides[i].x1, y1 = sides[i].y1;
            double x2 = sides[i].x2, y2 = sides[i].y2;
            if (sides[i].w < 1.5) {
                if (x1 == x2) { x1 = floor(x1) + 0.5; x2 = x1; }
                if (y1 == y2) { y1 = floor(y1) + 0.5; y2 = y1; }
            }
            cairo_move_to(cr, x1, y1);
            cairo_line_to(cr, x2, y2);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
        if (legend_gap) {
            cairo_restore(cr);
            legend_gap = FALSE;
        }
        paint_outline(cr, s, border_x, border_y, border_w, border_h);
    }
    if (legend_gap) cairo_restore(cr);
}

/* Returns the style of the nearest ancestor box that has one. */
static const ns_style *
inherited_style(const ns_box *b)
{
    for (const ns_box *p = b->parent; p; p = p->parent)
        if (p->style) return p->style;
    return NULL;
}

static void
attr_insert_range(NsPangoAttrList *attrs, NsPangoAttribute *a,
                  gsize start, gsize len)
{
    if (!a) return;
    a->start_index = (guint)start;
    a->end_index   = (guint)(start + len);
    ns_pango_attr_list_insert(attrs, a);
}

/* Finds needle in hay from start, honoring the search case flag; (gsize)-1 if absent. */
static gsize
find_ci_substring(const char *hay, gsize hay_len,
                  const char *needle, gsize needle_len,
                  gsize start)
{
    if (needle_len == 0 || start >= hay_len) return (gsize)-1;
    for (gsize i = start; i + needle_len <= hay_len; i++) {
        gboolean match = g_search_case_sensitive
            ? (strncmp(hay + i, needle, needle_len) == 0)
            : (g_ascii_strncasecmp(hay + i, needle, needle_len) == 0);
        if (match)
            return i;
    }
    return (gsize)-1;
}

/* Returns the first non-empty value of attr on the node or its element ancestors. */
static const char *
nearest_node_attr(const ns_node *n, const char *attr)
{
    for (const ns_node *p = n; p; p = p->parent) {
        if (p->kind != NS_NODE_ELEMENT) continue;
        const char *v = ns_element_get_attr(p, attr);
        if (v && *v) return v;
    }
    return NULL;
}

static gboolean
style_keeps_all(const ns_style *style)
{
    return style && keyword_is(style->values[NS_CSS_WORD_BREAK], "keep-all");
}

/* word-break: keep-all: removes the line breaks between letters (CJK ones
 * included) for a block with it, and for the inline elements of the box
 * whose word-break differs from the block's. */
void
ns_paint_apply_keep_all(NsPangoAttrList *attrs, const ns_box *box,
                        const ns_style *style)
{
    if (!attrs) return;
    gboolean block_keeps = style_keeps_all(style);
    if (block_keeps)
        attr_insert_range(attrs,
            ns_pango_attr_allow_breaks_new(NS_PANGO_BREAKS_KEEP_ALL),
            0, G_MAXUINT);
    for (guint i = 0; box && box->attrs && i < box->attrs->len; i++) {
        const ns_inline_attr *r = &g_array_index(box->attrs, ns_inline_attr, i);
        if (r->kind != NS_INLINE_ELEMENT || !r->style || r->len == 0) continue;
        gboolean keeps = style_keeps_all(r->style);
        if (keeps != block_keeps)
            attr_insert_range(attrs,
                ns_pango_attr_allow_breaks_new(
                    keeps ? NS_PANGO_BREAKS_KEEP_ALL : TRUE),
                r->start, r->len);
    }
}

/* Maps word-break and overflow-wrap to a Pango wrap mode; word wrap by default. */
NsPangoWrapMode
ns_paint_wrap_mode_for(const ns_style *style)
{
    if (style) {
        const ns_css_value *wb = style->values[NS_CSS_WORD_BREAK];
        if (wb && wb->kind == NS_CSS_V_KEYWORD && wb->u.keyword) {
            if (strcmp(wb->u.keyword, "break-all") == 0)
                return NS_PANGO_WRAP_CHAR;
            if (strcmp(wb->u.keyword, "keep-all") == 0)
                return NS_PANGO_WRAP_WORD;
        }
        const ns_css_value *ow = style->values[NS_CSS_OVERFLOW_WRAP];
        if (ow && ow->kind == NS_CSS_V_KEYWORD && ow->u.keyword) {
            if (strcmp(ow->u.keyword, "normal") == 0)
                return NS_PANGO_WRAP_WORD;
            if (strcmp(ow->u.keyword, "break-word") == 0 ||
                strcmp(ow->u.keyword, "anywhere") == 0)
                return NS_PANGO_WRAP_WORD_CHAR;
        }
    }
    return NS_PANGO_WRAP_WORD;
}

/* TRUE if white-space is nowrap or pre. */
static gboolean
ns_style_is_nowrap(const ns_style *style)
{
    if (!style) return FALSE;
    const ns_css_value *ws = style->values[NS_CSS_WHITE_SPACE];
    return ws && ws->kind == NS_CSS_V_KEYWORD && ws->u.keyword &&
           (strcmp(ws->u.keyword, "nowrap") == 0 ||
            strcmp(ws->u.keyword, "pre") == 0);
}

/* Approximates line-height: normal as a per-family factor of font size, rounded up. */
double
ns_paint_normal_line_height_px(const ns_style *s)
{
    double font_size = length_or(s ? s->values[NS_CSS_FONT_SIZE] : NULL, 16);
    double factor = 1.2;
    const ns_css_value *family = s ? s->values[NS_CSS_FONT_FAMILY] : NULL;
    if (family && family->kind == NS_CSS_V_KEYWORD && family->u.keyword) {
        char *resolved = ns_css_font_family_for_pango(family->u.keyword);
        if (g_ascii_strcasecmp(resolved, "Arial") == 0 ||
            g_ascii_strcasecmp(resolved, "Helvetica") == 0)
            factor = 1.1;
        else if (g_ascii_strcasecmp(resolved, "Times New Roman") == 0 ||
                 g_ascii_strcasecmp(resolved, "serif") == 0)
            factor = 1.125;
        g_free(resolved);
    }
    return ceil(font_size * factor);
}

/* Resolves line-height to px for the style; -1 when unsupported or no style. */
double
ns_paint_css_line_height_px(const ns_style *s)
{
    if (!s) return -1;
    const ns_css_value *lh = s->values[NS_CSS_LINE_HEIGHT];
    double font_size = length_or(s->values[NS_CSS_FONT_SIZE], 16);
    if (!lh || keyword_is(lh, "normal"))
        return ns_paint_normal_line_height_px(s);
    if (lh->kind != NS_CSS_V_LENGTH) return -1;
    switch (lh->u.length.unit) {
    case NS_CSS_UNIT_PX:      return lh->u.length.v;
    case NS_CSS_UNIT_NUMBER:
    case NS_CSS_UNIT_EM:      return lh->u.length.v * font_size;
    case NS_CSS_UNIT_PERCENT: return lh->u.length.v / 100.0 * font_size;
    case NS_CSS_UNIT_REM:     return lh->u.length.v * 16.0;
    case NS_CSS_UNIT_LH:      return lh->u.length.v * font_size * 1.5;
    case NS_CSS_UNIT_RLH:     return lh->u.length.v * 24.0;
    case NS_CSS_UNIT_EX:      return lh->u.length.v * font_size * 0.5;
    case NS_CSS_UNIT_REX:     return lh->u.length.v * 8.0;
    case NS_CSS_UNIT_CH:      return lh->u.length.v * font_size * 0.5;
    case NS_CSS_UNIT_RCH:     return lh->u.length.v * 8.0;
    case NS_CSS_UNIT_CAP:     return lh->u.length.v * font_size * 0.7;
    case NS_CSS_UNIT_RCAP:    return lh->u.length.v * 11.2;
    case NS_CSS_UNIT_IC:      return lh->u.length.v * font_size;
    case NS_CSS_UNIT_RIC:     return lh->u.length.v * 16.0;
    case NS_CSS_UNIT_VH:
    case NS_CSS_UNIT_SVH:
    case NS_CSS_UNIT_LVH:
    case NS_CSS_UNIT_DVH:
    case NS_CSS_UNIT_VB:
    case NS_CSS_UNIT_SVB:
    case NS_CSS_UNIT_LVB:
    case NS_CSS_UNIT_DVB:
    case NS_CSS_UNIT_CQH:
    case NS_CSS_UNIT_CQB:     return lh->u.length.v * ns_css_viewport_h() / 100.0;
    case NS_CSS_UNIT_VW:
    case NS_CSS_UNIT_SVW:
    case NS_CSS_UNIT_LVW:
    case NS_CSS_UNIT_DVW:
    case NS_CSS_UNIT_VI:
    case NS_CSS_UNIT_SVI:
    case NS_CSS_UNIT_LVI:
    case NS_CSS_UNIT_DVI:
    case NS_CSS_UNIT_CQW:
    case NS_CSS_UNIT_CQI:     return lh->u.length.v * ns_css_viewport_w() / 100.0;
    case NS_CSS_UNIT_VMIN:
    case NS_CSS_UNIT_SVMIN:
    case NS_CSS_UNIT_LVMIN:
    case NS_CSS_UNIT_DVMIN:
    case NS_CSS_UNIT_CQMIN: {
        double m = MIN(ns_css_viewport_w(), ns_css_viewport_h());
        return lh->u.length.v * m / 100.0;
    }
    case NS_CSS_UNIT_VMAX:
    case NS_CSS_UNIT_SVMAX:
    case NS_CSS_UNIT_LVMAX:
    case NS_CSS_UNIT_DVMAX:
    case NS_CSS_UNIT_CQMAX: {
        double m = MAX(ns_css_viewport_w(), ns_css_viewport_h());
        return lh->u.length.v * m / 100.0;
    }
    default:                  return -1;
    }
}

/* Sets layout line spacing so lines match the CSS line-height in px. */
void
ns_paint_apply_css_line_spacing(NsPangoLayout *layout, const ns_style *s)
{
    double lh_px = ns_paint_css_line_height_px(s);
    if (!layout || lh_px <= 0) return;
    NsPangoContext *ctx = ns_pango_layout_get_context(layout);
    const NsPangoFontDescription *fd = ns_pango_layout_get_font_description(layout);
    NsPangoFontMetrics *fm = ns_pango_context_get_metrics(ctx, fd, NULL);
    if (!fm) return;
    double natural = (ns_pango_font_metrics_get_ascent(fm) +
                      ns_pango_font_metrics_get_descent(fm)) / (double)NS_PANGO_SCALE;
    ns_pango_font_metrics_unref(fm);
    if (natural <= 0) return;
    ns_pango_layout_set_line_spacing(layout, (float)(lh_px / natural));
}

/* The base direction a box's text is laid out in: RTL or LTR from the
 * nearest dir attribute, else RTL from the direction property, else
 * NEUTRAL, where the text's own characters decide. */
NsPangoDirection
ns_paint_box_base_dir(const ns_box *b)
{
    if (!b) return NS_PANGO_DIRECTION_NEUTRAL;
    const ns_node  *dn = b->dom;
    const ns_style *st = b->style;
    for (const ns_box *p = b->parent; (!dn || !st) && p; p = p->parent) {
        if (!dn && p->dom)   dn = p->dom;
        if (!st && p->style) st = p->style;
    }
    const char *dir = dn ? nearest_node_attr(dn, "dir") : NULL;
    if (dir) {
        if (g_ascii_strcasecmp(dir, "rtl") == 0) return NS_PANGO_DIRECTION_RTL;
        if (g_ascii_strcasecmp(dir, "ltr") == 0) return NS_PANGO_DIRECTION_LTR;
    }
    if (st && keyword_is(st->values[NS_CSS_DIRECTION], "rtl"))
        return NS_PANGO_DIRECTION_RTL;
    return NS_PANGO_DIRECTION_NEUTRAL;
}

/* Applies hyphens, lang/xml:lang and dir/direction from the box or
 * ancestors to a layout. The layout must have been made for the box
 * (on the context of ns_paint_box_base_dir) for its direction to hold. */
void
ns_paint_apply_i18n(NsPangoLayout *layout, NsPangoAttrList *attrs,
                    const ns_box *b)
{
    if (!b) return;
    const ns_node  *dn = b->dom;
    const ns_style *st = b->style;
    for (const ns_box *p = b->parent; (!dn || !st) && p; p = p->parent) {
        if (!dn && p->dom)   dn = p->dom;
        if (!st && p->style) st = p->style;
    }
    if (!dn && !st) return;
    if (attrs) {
        gboolean auto_hyphens =
            st && keyword_is(st->values[NS_CSS_HYPHENS], "auto");
        NsPangoAttribute *ih = ns_pango_attr_insert_hyphens_new(auto_hyphens);
        ih->start_index = 0;
        ih->end_index   = G_MAXUINT;
        ns_pango_attr_list_insert(attrs, ih);
    }
    const char *lang = dn ? nearest_node_attr(dn, "lang") : NULL;
    if (!lang && dn) lang = nearest_node_attr(dn, "xml:lang");
    if (lang && attrs) {
        NsPangoAttribute *a = ns_pango_attr_language_new(
            ns_pango_language_from_string(lang));
        a->start_index = 0;
        a->end_index   = G_MAXUINT;
        ns_pango_attr_list_insert(attrs, a);
    }
    NsPangoDirection bd = ns_paint_box_base_dir(b);
    if (bd != NS_PANGO_DIRECTION_NEUTRAL && layout &&
        ns_pango_context_get_base_dir(ns_pango_layout_get_context(layout)) == bd)
        ns_pango_layout_set_auto_dir(layout, FALSE);
}

static void
append_font_feature(GString *out, const char *feature)
{
    if (!feature || !*feature) return;
    if (out->len > 0) g_string_append(out, ", ");
    g_string_append(out, feature);
}

/* Appends the kern OpenType feature for font-kerning none/normal/auto. */
static void
append_font_kerning_features(GString *out, const ns_css_value *v)
{
    if (!v || v->kind != NS_CSS_V_KEYWORD || !v->u.keyword) return;
    if (strcmp(v->u.keyword, "none") == 0)
        append_font_feature(out, "kern=0");
    else if (strcmp(v->u.keyword, "normal") == 0 ||
             strcmp(v->u.keyword, "auto") == 0)
        append_font_feature(out, "kern=1");
}

/* Maps one font-variant-ligatures keyword to liga/clig/dlig/hlig/calt feature toggles. */
static void
append_font_ligature_token(GString *out, const char *token)
{
    if (strcmp(token, "none") == 0) {
        append_font_feature(out, "liga=0");
        append_font_feature(out, "clig=0");
        append_font_feature(out, "dlig=0");
        append_font_feature(out, "hlig=0");
        append_font_feature(out, "calt=0");
    } else if (strcmp(token, "normal") == 0) {
        append_font_feature(out, "liga=1");
        append_font_feature(out, "clig=1");
        append_font_feature(out, "dlig=0");
        append_font_feature(out, "hlig=0");
        append_font_feature(out, "calt=1");
    } else if (strcmp(token, "common-ligatures") == 0) {
        append_font_feature(out, "liga=1");
        append_font_feature(out, "clig=1");
    } else if (strcmp(token, "no-common-ligatures") == 0) {
        append_font_feature(out, "liga=0");
        append_font_feature(out, "clig=0");
    } else if (strcmp(token, "discretionary-ligatures") == 0) {
        append_font_feature(out, "dlig=1");
    } else if (strcmp(token, "no-discretionary-ligatures") == 0) {
        append_font_feature(out, "dlig=0");
    } else if (strcmp(token, "historical-ligatures") == 0) {
        append_font_feature(out, "hlig=1");
    } else if (strcmp(token, "no-historical-ligatures") == 0) {
        append_font_feature(out, "hlig=0");
    } else if (strcmp(token, "contextual") == 0) {
        append_font_feature(out, "calt=1");
    } else if (strcmp(token, "no-contextual") == 0) {
        append_font_feature(out, "calt=0");
    }
}

/* Appends OpenType features for a whitespace-separated font-variant-ligatures value. */
static void
append_font_ligature_features(GString *out, const char *ligatures)
{
    if (!ligatures || !*ligatures) return;
    char **tokens = g_strsplit_set(ligatures, " \t\r\n\f", -1);
    for (int i = 0; tokens[i]; i++) {
        if (*tokens[i])
            append_font_ligature_token(out, tokens[i]);
    }
    g_strfreev(tokens);
}

static const char *
paint_font_feature_skip_ws(const char *p)
{
    while (*p && g_ascii_isspace((unsigned char)*p)) p++;
    return p;
}

/* Reads a quoted 4-character OpenType tag and advances the cursor; FALSE if malformed. */
static gboolean
paint_font_feature_read_tag(const char **pp, char tag[5])
{
    const char *p = paint_font_feature_skip_ws(*pp);
    if (*p != '"' && *p != '\'') return FALSE;
    char quote = *p++;
    const char *s = p;
    while (*p && *p != quote) p++;
    if (*p != quote || p - s != 4) return FALSE;
    memcpy(tag, s, 4);
    tag[4] = '\0';
    *pp = p + 1;
    return TRUE;
}

/* Reads an optional feature value (on/off or integer, default 1) after a tag. */
static gboolean
paint_font_feature_read_value(const char **pp, int *out)
{
    const char *p = paint_font_feature_skip_ws(*pp);
    *out = 1;
    if (!*p || *p == ',') {
        *pp = p;
        return TRUE;
    }
    if (g_ascii_isalpha((unsigned char)*p)) {
        const char *s = p;
        while (g_ascii_isalpha((unsigned char)*p) || *p == '-') p++;
        char *kw = g_ascii_strdown(s, (gssize)(p - s));
        if (strcmp(kw, "on") == 0) *out = 1;
        else if (strcmp(kw, "off") == 0) *out = 0;
        else {
            g_free(kw);
            return FALSE;
        }
        g_free(kw);
        *pp = paint_font_feature_skip_ws(p);
        return TRUE;
    }
    if (!g_ascii_isdigit((unsigned char)*p)) return FALSE;
    char *endp = NULL;
    gint64 v = g_ascii_strtoll(p, &endp, 10);
    if (!endp || endp == p) return FALSE;
    if (v < 0) v = 0;
    if (v > G_MAXINT) v = G_MAXINT;
    *out = (int)v;
    *pp = paint_font_feature_skip_ws(endp);
    return TRUE;
}

/* Converts CSS font-feature-settings into Pango "tag=value" features, stopping on errors. */
static void
append_font_feature_settings_features(GString *out, const char *settings)
{
    if (!settings || !*settings || strcmp(settings, "normal") == 0) return;
    const char *p = paint_font_feature_skip_ws(settings);
    while (*p) {
        char tag[5];
        int value = 1;
        if (!paint_font_feature_read_tag(&p, tag)) return;
        if (!paint_font_feature_read_value(&p, &value)) return;
        char feature[32];
        g_snprintf(feature, sizeof(feature), "%s=%d", tag, value);
        append_font_feature(out, feature);
        if (*p != ',') break;
        p = paint_font_feature_skip_ws(p + 1);
    }
}

/* Reads a numeric axis value and formats it into value; FALSE if missing or non-finite. */
static gboolean
paint_font_variation_read_value(const char **pp, char value[32])
{
    const char *p = paint_font_feature_skip_ws(*pp);
    if (!*p || *p == ',') return FALSE;
    char *endp = NULL;
    double v = g_ascii_strtod(p, &endp);
    if (!endp || endp == p || !isfinite(v)) return FALSE;
    g_ascii_formatd(value, 32, "%.8g", v);
    *pp = paint_font_feature_skip_ws(endp);
    return TRUE;
}

/* Converts font-variation-settings to a Pango variations string; NULL if invalid. */
static char *
paint_font_variations_from_css(const char *settings)
{
    if (!settings || !*settings) return NULL;
    if (strcmp(settings, "normal") == 0) return g_strdup("");
    GString *out = g_string_new(NULL);
    const char *p = paint_font_feature_skip_ws(settings);
    while (*p) {
        char tag[5];
        char value[32];
        if (!paint_font_feature_read_tag(&p, tag) ||
            !paint_font_variation_read_value(&p, value)) {
            g_string_free(out, TRUE);
            return NULL;
        }
        if (out->len > 0) g_string_append_c(out, ',');
        g_string_append_printf(out, "%s=%s", tag, value);
        if (*p != ',') break;
        p = paint_font_feature_skip_ws(p + 1);
    }
    if (out->len == 0) {
        g_string_free(out, TRUE);
        return NULL;
    }
    return g_string_free(out, FALSE);
}

/* Builds a font-features attribute from kerning, ligature and settings; NULL if empty. */
static NsPangoAttribute *
ns_paint_font_features_attr_from_values(int kerning, const char *ligatures,
                                        const char *settings)
{
    GString *s = g_string_new(NULL);
    if (kerning == 0)
        append_font_feature(s, "kern=0");
    else if (kerning > 0)
        append_font_feature(s, "kern=1");
    append_font_ligature_features(s, ligatures);
    append_font_feature_settings_features(s, settings);
    if (s->len == 0) {
        g_string_free(s, TRUE);
        return NULL;
    }
    char *features = g_string_free(s, FALSE);
    NsPangoAttribute *a = ns_pango_attr_font_features_new(features);
    g_free(features);
    return a;
}

/* Builds a font-desc attribute carrying variation axes; NULL if none parse. */
static NsPangoAttribute *
ns_paint_font_variations_attr_from_values(const char *settings)
{
    char *variations = paint_font_variations_from_css(settings);
    if (!variations) return NULL;
    NsPangoFontDescription *desc = ns_pango_font_description_new();
    ns_pango_font_description_set_variations(desc, variations);
    NsPangoAttribute *a = ns_pango_attr_font_desc_new(desc);
    ns_pango_font_description_free(desc);
    g_free(variations);
    return a;
}

/* Inserts a font-features attribute over [start,end) from the style's font properties. */
void
ns_paint_apply_font_features(NsPangoAttrList *attrs, const ns_style *s,
                             guint start, guint end)
{
    if (!attrs || !s) return;
    GString *features = g_string_new(NULL);
    append_font_kerning_features(features, s->values[NS_CSS_FONT_KERNING]);
    const ns_css_value *lig = s->values[NS_CSS_FONT_VARIANT_LIGATURES];
    if (lig && lig->kind == NS_CSS_V_KEYWORD)
        append_font_ligature_features(features, lig->u.keyword);
    const ns_css_value *settings = s->values[NS_CSS_FONT_FEATURE_SETTINGS];
    if (settings && settings->kind == NS_CSS_V_KEYWORD)
        append_font_feature_settings_features(features, settings->u.keyword);
    if (features->len == 0) {
        g_string_free(features, TRUE);
        return;
    }
    char *str = g_string_free(features, FALSE);
    NsPangoAttribute *a = ns_pango_attr_font_features_new(str);
    g_free(str);
    a->start_index = start;
    a->end_index = end;
    ns_pango_attr_list_insert(attrs, a);
}

/* Font-available oracle: installed families (cached per font map serial) or webfonts. */
static gboolean
ns_paint_font_available(const char *family)
{
    static GHashTable *avail;
    static guint cached_serial;
    if (!family || !*family) return TRUE;
    NsPangoFontMap *fm = ns_pango_cairo_font_map_get_default();
    guint serial = fm ? ns_pango_font_map_get_serial(fm) : 0;
    if (!avail || serial != cached_serial) {
        if (avail) g_hash_table_remove_all(avail);
        else avail = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        cached_serial = serial;
        if (fm) {
            NsPangoFontFamily **fams = NULL;
            int n = 0;
            ns_pango_font_map_list_families(fm, &fams, &n);
            for (int i = 0; i < n; i++) {
                const char *nm = ns_pango_font_family_get_name(fams[i]);
                if (nm) g_hash_table_add(avail, g_ascii_strdown(nm, -1));
            }
            g_free(fams);
        }
    }
    char *lo = g_ascii_strdown(family, -1);
    gboolean has = g_hash_table_contains(avail, lo);
    g_free(lo);
    if (!has) has = ns_font_family_loaded(family);
    return has;
}

typedef struct {
    char    *family;
    double   size_px;
    int      weight;
    gboolean italic;
} ns_font_metrics_key;

static guint
font_metrics_key_hash(gconstpointer v)
{
    const ns_font_metrics_key *k = v;
    return (k->family ? g_str_hash(k->family) : 0) ^
           g_double_hash(&k->size_px) ^
           (guint)(k->weight * 31 + (k->italic ? 1 : 0));
}

static gboolean
font_metrics_key_equal(gconstpointer a, gconstpointer b)
{
    const ns_font_metrics_key *ka = a, *kb = b;
    return ka->size_px == kb->size_px && ka->weight == kb->weight &&
           ka->italic == kb->italic && g_strcmp0(ka->family, kb->family) == 0;
}

static void
font_metrics_key_free(gpointer v)
{
    ns_font_metrics_key *k = v;
    g_free(k->family);
    g_free(k);
}

/* Measures ex, cap, ch and ic sizes for a font by laying out sample glyphs. */
static void
font_metrics_measure(const char *family, double size_px, int weight,
                     gboolean italic, ns_css_font_metrics *out)
{
    NsPangoLayout *l = paint_create_layout();
    if (!l) return;
    NsPangoFontDescription *fd = ns_pango_font_description_new();
    char *ns_pango_family = family ? ns_css_font_family_for_pango(family) : NULL;
    if (ns_pango_family && *ns_pango_family)
        ns_pango_font_description_set_family(fd, ns_pango_family);
    g_free(ns_pango_family);
    if (weight > 0) ns_pango_font_description_set_weight(fd, (NsPangoWeight)weight);
    if (italic) ns_pango_font_description_set_style(fd, NS_PANGO_STYLE_ITALIC);
    ns_pango_font_description_set_absolute_size(
        fd, ns_paint_pango_font_size(size_px));
    ns_pango_layout_set_font_description(l, fd);

    NsPangoRectangle ink;
    ns_pango_layout_set_text(l, "x", -1);
    ns_pango_layout_get_pixel_extents(l, &ink, NULL);
    if (ink.height > 0) out->ex_px = ink.height;

    ns_pango_layout_set_text(l, "H", -1);
    ns_pango_layout_get_pixel_extents(l, &ink, NULL);
    if (ink.height > 0) out->cap_px = ink.height;

    int w = 0;
    ns_pango_layout_set_text(l, "0", -1);
    ns_pango_layout_get_pixel_size(l, &w, NULL);
    if (w > 0) out->ch_px = w;

    w = 0;
    ns_pango_layout_set_text(l, "\xe6\xb0\xb4", -1);
    ns_pango_layout_get_pixel_size(l, &w, NULL);
    if (w > 0) out->ic_px = w;

    ns_pango_font_description_free(fd);
    g_object_unref(l);
}

/* Font-metrics oracle for CSS font-relative units, cached until the font map changes. */
static void
ns_paint_font_metrics(const char *family, double size_px, int weight,
                      gboolean italic, ns_css_font_metrics *out)
{
    static GHashTable *cache;
    static guint cached_serial;

    if (size_px <= 0) return;

    NsPangoFontMap *fm = ns_pango_cairo_font_map_get_default();
    guint serial = fm ? ns_pango_font_map_get_serial(fm) : 0;
    if (!cache) {
        cache = g_hash_table_new_full(font_metrics_key_hash,
                                      font_metrics_key_equal,
                                      font_metrics_key_free, g_free);
        cached_serial = serial;
    } else if (serial != cached_serial) {
        g_hash_table_remove_all(cache);
        cached_serial = serial;
    }

    ns_font_metrics_key probe = {
        .family = (char *)family, .size_px = size_px,
        .weight = weight, .italic = italic,
    };
    const ns_css_font_metrics *hit = g_hash_table_lookup(cache, &probe);
    if (hit) {
        *out = *hit;
        return;
    }

    ns_css_font_metrics m = {
        .ex_px  = size_px * 0.5,
        .ch_px  = size_px * 0.5,
        .cap_px = size_px * 0.7,
        .ic_px  = size_px,
    };
    font_metrics_measure(family, size_px, weight, italic, &m);

    ns_font_metrics_key *key = g_new(ns_font_metrics_key, 1);
    key->family = g_strdup(family);
    key->size_px = size_px;
    key->weight = weight;
    key->italic = italic;
    g_hash_table_insert(cache, key, g_memdup2(&m, sizeof m));

    *out = m;
}

/* Combines the font map serial and webfont generation into one change counter. */
guint64
ns_paint_font_generation(void)
{
    NsPangoFontMap *fm = ns_pango_cairo_font_map_get_default();
    guint serial = fm ? ns_pango_font_map_get_serial(fm) : 0;
    return ((guint64)serial << 32) | ns_font_generation();
}

/* Installs this module's font availability, generation and metrics callbacks into CSS. */
void
ns_paint_register_font_oracle(void)
{
    ns_css_set_font_available_cb(ns_paint_font_available);
    ns_css_set_font_generation_cb(ns_paint_font_generation);
    ns_css_set_font_metrics_cb(ns_paint_font_metrics);
}

/* Sets the layout font description from CSS font properties and installs tab-size stops. */
void
ns_paint_apply_inline_font(NsPangoLayout *layout, const ns_style *s)
{
    NsPangoFontDescription *desc = ns_pango_font_description_new();
    double font_size = length_or(s ? s->values[NS_CSS_FONT_SIZE] : NULL, 16);
    const char *family = "sans-serif";
    const ns_css_value *fam = s ? s->values[NS_CSS_FONT_FAMILY] : NULL;
    if (fam && fam->kind == NS_CSS_V_KEYWORD) family = fam->u.keyword;
    char *ns_pango_family = ns_css_font_family_for_pango(family);
    ns_pango_font_description_set_family(desc, ns_pango_family);
    g_free(ns_pango_family);
    ns_pango_font_description_set_absolute_size(
        desc, ns_paint_pango_font_size(font_size));
    const ns_css_value *fw = s ? s->values[NS_CSS_FONT_WEIGHT] : NULL;
    int font_weight = ns_css_font_weight_number(fw, -1);
    if (font_weight > 0)
        ns_pango_font_description_set_weight(desc,
                                          ns_paint_pango_weight(font_weight));
    ns_pango_font_description_set_stretch(desc,
        ns_paint_pango_stretch(ns_css_font_stretch_rank(
            s ? s->values[NS_CSS_FONT_STRETCH] : NULL)));
    if (keyword_is(s ? s->values[NS_CSS_FONT_STYLE] : NULL, "italic"))
        ns_pango_font_description_set_style(desc, NS_PANGO_STYLE_ITALIC);
    else if (keyword_is(s ? s->values[NS_CSS_FONT_STYLE] : NULL, "oblique"))
        ns_pango_font_description_set_style(desc, NS_PANGO_STYLE_OBLIQUE);
    char *variations = paint_font_variations_from_css(
        ns_style_keyword(s, NS_CSS_FONT_VARIATION_SETTINGS));
    if (variations) {
        ns_pango_font_description_set_variations(desc, variations);
        g_free(variations);
    }
    ns_pango_layout_set_font_description(layout, desc);
    ns_pango_font_description_free(desc);

    const ns_css_value *tsv = s ? s->values[NS_CSS_TAB_SIZE] : NULL;
    if (tsv && tsv->kind == NS_CSS_V_LENGTH && tsv->u.length.v > 0) {
        double tab_w;
        if (tsv->u.length.unit == NS_CSS_UNIT_NUMBER) {
            NsPangoContext *ctx = ns_pango_layout_get_context(layout);
            NsPangoLayout *probe = ns_pango_layout_new(ctx);
            ns_pango_layout_set_font_description(probe,
                ns_pango_layout_get_font_description(layout));
            ns_pango_layout_set_text(probe, " ", 1);
            int sw = 0, sh = 0;
            ns_pango_layout_get_size(probe, &sw, &sh);
            g_object_unref(probe);
            tab_w = tsv->u.length.v * (sw / (double)NS_PANGO_SCALE);
        } else {
            tab_w = tsv->u.length.v;
        }
        if (tab_w > 0) {
            int n = 32;
            NsPangoTabArray *tabs = ns_pango_tab_array_new(n, TRUE);
            for (int i = 0; i < n; i++)
                ns_pango_tab_array_set_tab(tabs, i, NS_PANGO_TAB_LEFT,
                                        (int)((i + 1) * tab_w + 0.5));
            ns_pango_layout_set_tabs(layout, tabs);
            ns_pango_tab_array_free(tabs);
        }
    }
}

/* Maps text-align (including start/end under RTL) onto layout alignment or justify. */
void
ns_paint_apply_text_align(NsPangoLayout *layout, const ns_style *s)
{
    const ns_css_value *ta = s ? s->values[NS_CSS_TEXT_ALIGN] : NULL;
    gboolean rtl = ns_pango_context_get_base_dir(
        ns_pango_layout_get_context(layout)) == NS_PANGO_DIRECTION_RTL;
    if (keyword_is(ta, "center"))
        ns_pango_layout_set_alignment(layout, NS_PANGO_ALIGN_CENTER);
    else if (keyword_is(ta, "right") ||
             (keyword_is(ta, "end") && !rtl) ||
             (keyword_is(ta, "start") && rtl) ||
             (!ta && rtl))
        ns_pango_layout_set_alignment(layout, NS_PANGO_ALIGN_RIGHT);
    else if (keyword_is(ta, "justify"))
        ns_pango_layout_set_justify(layout, TRUE);
    else
        ns_pango_layout_set_alignment(layout, NS_PANGO_ALIGN_LEFT);
}

/* Start-aligns a layout when every non-empty line overflows its width. */
void
ns_paint_start_align_overflowing_lines(NsPangoLayout *layout)
{
    int width = ns_pango_layout_get_width(layout);
    if (width <= 0 || ns_pango_layout_get_justify(layout)) return;
    gboolean rtl = ns_pango_context_get_base_dir(
        ns_pango_layout_get_context(layout)) == NS_PANGO_DIRECTION_RTL;
    NsPangoAlignment start = rtl ? NS_PANGO_ALIGN_RIGHT : NS_PANGO_ALIGN_LEFT;
    if (ns_pango_layout_get_alignment(layout) == start) return;
    gboolean any_overflow = FALSE;
    for (NsPangoLayoutIter *it = ns_pango_layout_get_iter(layout); it; ) {
        NsPangoLayoutLine *line = ns_pango_layout_iter_get_line_readonly(it);
        if (line && line->length > 0) {
            NsPangoRectangle logical;
            ns_pango_layout_line_get_extents(line, NULL, &logical);
            if (logical.width <= width) {
                ns_pango_layout_iter_free(it);
                return;
            }
            any_overflow = TRUE;
        }
        if (!ns_pango_layout_iter_next_line(it)) {
            ns_pango_layout_iter_free(it);
            it = NULL;
        }
    }
    if (any_overflow) ns_pango_layout_set_alignment(layout, start);
}

/* Gives unwrapped centered/right layouts the content width so alignment takes effect. */
static void
apply_nowrap_align_width(NsPangoLayout *layout, const ns_box *b)
{
    if (ns_pango_layout_get_width(layout) >= 0) return;
    NsPangoAlignment al = ns_pango_layout_get_alignment(layout);
    if (al == NS_PANGO_ALIGN_LEFT) return;
    int pw, ph;
    ns_pango_layout_get_pixel_size(layout, &pw, &ph);
    if (pw <= b->content_width)
        ns_pango_layout_set_width(layout, (int)(b->content_width * NS_PANGO_SCALE));
}

static void paint_walk(cairo_t *cr, const ns_box *b, const char *highlight);

/* TRUE if the inline box's attribute runs include an input field or button. */
static gboolean
inline_has_form_controls(const ns_box *b)
{
    if (!b || !b->attrs) return FALSE;
    for (guint i = 0; i < b->attrs->len; i++) {
        const ns_inline_attr *r =
            &g_array_index(b->attrs, ns_inline_attr, i);
        if (r->kind == NS_INLINE_INPUT_FIELD ||
            r->kind == NS_INLINE_INPUT_FIELD_FOCUSED ||
            r->kind == NS_INLINE_BUTTON)
            return TRUE;
    }
    return FALSE;
}

/* Computes CSS strut offset, height and baseline for a single-line inline with atomics. */
gboolean
ns_paint_inline_strut_line(const ns_box *b, const ns_style *s,
                           NsPangoLayout *layout, double *out_offset,
                           double *out_height, double *out_baseline)
{
    if (!b || !layout || !b->inline_atomics || b->inline_atomics->len == 0)
        return FALSE;
    if (inline_has_form_controls(b)) return FALSE;
    if (ns_pango_layout_get_line_count(layout) != 1) return FALSE;
    NsPangoContext *ctx = ns_pango_layout_get_context(layout);
    const NsPangoFontDescription *fd = ns_pango_layout_get_font_description(layout);
    if (!fd) fd = ns_pango_context_get_font_description(ctx);
    NsPangoFontMetrics *fm = ns_pango_context_get_metrics(ctx, fd, NULL);
    if (!fm) return FALSE;
    double asc = ns_pango_font_metrics_get_ascent(fm) / (double)NS_PANGO_SCALE;
    double desc = ns_pango_font_metrics_get_descent(fm) / (double)NS_PANGO_SCALE;
    ns_pango_font_metrics_unref(fm);
    double lh = ns_paint_css_line_height_px(s);
    double half_leading = lh > 0 ? (lh - asc - desc) / 2.0 : 0;
    double strut_asc = asc + half_leading;
    double strut_desc = desc + half_leading;
    int ph;
    ns_pango_layout_get_pixel_size(layout, NULL, &ph);
    double pango_asc = ns_pango_layout_get_baseline(layout) / (double)NS_PANGO_SCALE;
    double pango_desc = ph - pango_asc;
    double line_asc = pango_asc > asc + 0.5 ? MAX(strut_asc, pango_asc) : strut_asc;
    double line_desc = pango_desc > desc + 0.5 ? MAX(strut_desc, pango_desc)
                                               : strut_desc;
    *out_offset = line_asc - pango_asc;
    *out_height = line_asc + line_desc;
    *out_baseline = line_asc;
    return TRUE;
}

/* Vertical offset of an inline layout in its box: strut offset or centered slack. */
static double
ns_paint_inline_y_offset_for_layout(const ns_box *b, NsPangoLayout *layout)
{
    if (!b || !layout) return 0;
    double strut_offset, strut_h, strut_base;
    if (ns_paint_inline_strut_line(b, inherited_style(b), layout, &strut_offset,
                                   &strut_h, &strut_base))
        return strut_offset;
    int ph;
    ns_pango_layout_get_pixel_size(layout, NULL, &ph);
    double y_offset = (b->content_height - (double)ph) * 0.5;
    if (inline_has_form_controls(b)) y_offset = 0;
    if (y_offset < 0 &&
        ns_paint_css_line_height_px(inherited_style(b)) <= 0)
        y_offset = 0;
    return y_offset;
}

/* text-decoration-skip-ink of the decorated range, falling back to the block's;
 * auto, its initial value, when neither sets it. Underlines and overlines then
 * break around descenders and ascenders the way Chrome and Firefox draw them. */
static NsPangoSkipInk
decoration_skip_ink(const ns_style *rs, const ns_style *s)
{
    const ns_css_value *v = NULL;
    if (rs && rs->values[NS_CSS_TEXT_DECORATION_SKIP_INK])
        v = rs->values[NS_CSS_TEXT_DECORATION_SKIP_INK];
    else if (s && s->values[NS_CSS_TEXT_DECORATION_SKIP_INK])
        v = s->values[NS_CSS_TEXT_DECORATION_SKIP_INK];
    if (keyword_is(v, "none"))
        return NS_PANGO_SKIP_INK_NONE;
    if (keyword_is(v, "all"))
        return NS_PANGO_SKIP_INK_ALL;
    return NS_PANGO_SKIP_INK_AUTO;
}

/* Applies ::first-line font, color, background and decoration as attrs over a range. */
static void
apply_first_line_attrs(NsPangoAttrList *attrs, const ns_style *fl,
                       guint start, guint end)
{
    if (!fl || end <= start) return;
    guint len = end - start;
    const ns_css_value *fs = fl->values[NS_CSS_FONT_SIZE];
    if (fs && fs->kind == NS_CSS_V_LENGTH && fs->u.length.unit == NS_CSS_UNIT_PX)
        attr_insert_range(attrs,
            ns_pango_attr_size_new_absolute(
                ns_paint_pango_font_size(fs->u.length.v)),
            start, len);
    const ns_css_value *col = fl->values[NS_CSS_COLOR];
    if (col && col->kind == NS_CSS_V_COLOR) {
        attr_insert_range(attrs,
            ns_pango_attr_foreground_new((guint16)(col->u.color.r * 0x101),
                                      (guint16)(col->u.color.g * 0x101),
                                      (guint16)(col->u.color.b * 0x101)),
            start, len);
        if (col->u.color.a < 255)
            attr_insert_range(attrs,
                ns_pango_attr_foreground_alpha_new(
                    col->u.color.a ? (guint16)(col->u.color.a * 0x101) : 1),
                start, len);
    }
    const ns_css_value *bg = fl->values[NS_CSS_BACKGROUND_COLOR];
    if (bg && bg->kind == NS_CSS_V_COLOR) {
        attr_insert_range(attrs,
            ns_pango_attr_background_new((guint16)(bg->u.color.r * 0x101),
                                      (guint16)(bg->u.color.g * 0x101),
                                      (guint16)(bg->u.color.b * 0x101)),
            start, len);
        if (bg->u.color.a < 255)
            attr_insert_range(attrs,
                ns_pango_attr_background_alpha_new(
                    bg->u.color.a ? (guint16)(bg->u.color.a * 0x101) : 1),
                start, len);
    }
    int fw = ns_css_font_weight_number(fl->values[NS_CSS_FONT_WEIGHT], -1);
    if (fw > 0)
        attr_insert_range(attrs,
                          ns_pango_attr_weight_new(ns_paint_pango_weight(fw)),
                          start, len);
    if (fl->values[NS_CSS_FONT_STRETCH])
        attr_insert_range(attrs,
            ns_pango_attr_stretch_new(ns_paint_pango_stretch(
                ns_css_font_stretch_rank(fl->values[NS_CSS_FONT_STRETCH]))),
            start, len);
    if (keyword_is(fl->values[NS_CSS_FONT_STYLE], "italic") ||
        keyword_is(fl->values[NS_CSS_FONT_STYLE], "oblique"))
        attr_insert_range(attrs, ns_pango_attr_style_new(NS_PANGO_STYLE_ITALIC),
                          start, len);
    const ns_css_value *ff = fl->values[NS_CSS_FONT_FAMILY];
    if (ff && ff->kind == NS_CSS_V_KEYWORD && ff->u.keyword) {
        char *pf = ns_css_font_family_for_pango(ff->u.keyword);
        attr_insert_range(attrs, ns_pango_attr_family_new(pf), start, len);
        g_free(pf);
    }
    if (keyword_is(fl->values[NS_CSS_FONT_VARIANT], "small-caps"))
        attr_insert_range(attrs, ns_pango_attr_variant_new(NS_PANGO_VARIANT_SMALL_CAPS),
                          start, len);
    ns_paint_apply_font_features(attrs, fl, start, end);
    attr_insert_range(attrs,
        ns_paint_font_variations_attr_from_values(
            ns_style_keyword(fl, NS_CSS_FONT_VARIATION_SETTINGS)),
        start, len);
    const ns_css_value *td = fl->values[NS_CSS_TEXT_DECORATION];
    if (td && td->kind == NS_CSS_V_KEYWORD && td->u.keyword &&
        strstr(td->u.keyword, "underline") && !strstr(td->u.keyword, "none")) {
        attr_insert_range(attrs, ns_pango_attr_underline_new(NS_PANGO_UNDERLINE_SINGLE),
                          start, len);
        attr_insert_range(attrs,
            ns_pango_attr_skip_ink_new(decoration_skip_ink(fl, NULL)), start, len);
    }
}

/* Returns "dotted" or "dashed" from text-decoration-style, else NULL. */
static const char *
underline_dash_style(const ns_inline_attr *r, const ns_style *s)
{
    const ns_css_value *dv = NULL;
    if (r->style && r->style->values[NS_CSS_TEXT_DECORATION_STYLE])
        dv = r->style->values[NS_CSS_TEXT_DECORATION_STYLE];
    else if (s && s->values[NS_CSS_TEXT_DECORATION_STYLE])
        dv = s->values[NS_CSS_TEXT_DECORATION_STYLE];
    if (!dv || dv->kind != NS_CSS_V_KEYWORD || !dv->u.keyword)
        return NULL;
    if (strcmp(dv->u.keyword, "dotted") == 0 ||
        strcmp(dv->u.keyword, "dashed") == 0)
        return dv->u.keyword;
    return NULL;
}

/* Strokes dotted/dashed underline, overline and line-through runs per layout line. */
static void
paint_inline_dashed_decorations(cairo_t *cr, const ns_box *b, NsPangoLayout *layout,
                               double text_x, double y_origin,
                               const ns_style *s, rgba base)
{
    if (!b->attrs)
        return;
    gboolean any = FALSE;
    for (guint i = 0; i < b->attrs->len; i++) {
        const ns_inline_attr *r = &g_array_index(b->attrs, ns_inline_attr, i);
        if ((r->kind == NS_INLINE_UNDERLINE ||
             r->kind == NS_INLINE_STRIKETHROUGH ||
             r->kind == NS_INLINE_OVERLINE) && underline_dash_style(r, s)) {
            any = TRUE;
            break;
        }
    }
    if (!any)
        return;
    NsPangoLayoutIter *iter = ns_pango_layout_get_iter(layout);
    if (!iter)
        return;
    do {
        NsPangoLayoutLine *line = ns_pango_layout_iter_get_line_readonly(iter);
        if (!line)
            continue;
        double base_y = y_origin +
            (double)ns_pango_layout_iter_get_baseline(iter) / NS_PANGO_SCALE;
        int line_start = line->start_index;
        int line_end = line->start_index + line->length;
        for (guint i = 0; i < b->attrs->len; i++) {
            const ns_inline_attr *r =
                &g_array_index(b->attrs, ns_inline_attr, i);
            if (r->kind != NS_INLINE_UNDERLINE &&
                r->kind != NS_INLINE_STRIKETHROUGH &&
                r->kind != NS_INLINE_OVERLINE)
                continue;
            const char *kw = underline_dash_style(r, s);
            if (!kw)
                continue;
            gboolean dotted = strcmp(kw, "dotted") == 0;
            int rstart = (int)r->start, rend = (int)(r->start + r->len);
            int seg0 = rstart > line_start ? rstart : line_start;
            int seg1 = rend < line_end ? rend : line_end;
            if (seg0 >= seg1)
                continue;
            int xa = 0, xb = 0;
            ns_pango_layout_line_index_to_x(line, seg0, FALSE, &xa);
            ns_pango_layout_line_index_to_x(line, seg1, FALSE, &xb);
            double x0 = text_x + (double)(xa < xb ? xa : xb) / NS_PANGO_SCALE;
            double x1 = text_x + (double)(xa < xb ? xb : xa) / NS_PANGO_SCALE;
            double em = r->font_size_px > 0 ? r->font_size_px : 16.0;
            double thick = em / 16.0;
            if (thick < 1.0)
                thick = 1.0;
            double uy;
            if (r->kind == NS_INLINE_STRIKETHROUGH)
                uy = base_y - em * 0.28;
            else if (r->kind == NS_INLINE_OVERLINE)
                uy = base_y - em * 0.78;
            else
                uy = base_y + thick * 1.5;
            const ns_css_value *dc =
                r->style ? r->style->values[NS_CSS_TEXT_DECORATION_COLOR] : NULL;
            cairo_save(cr);
            if (dc && dc->kind == NS_CSS_V_COLOR)
                cairo_set_source_rgba(cr, dc->u.color.r / 255.0,
                                      dc->u.color.g / 255.0,
                                      dc->u.color.b / 255.0,
                                      dc->u.color.a / 255.0);
            else
                cairo_set_source_rgba(cr, base.r, base.g, base.b, base.a);
            cairo_set_line_width(cr, thick);
            double on = dotted ? thick : thick * 3.0;
            double off = dotted ? thick * 1.6 : thick * 2.5;
            double dash[2] = { on, off };
            cairo_set_dash(cr, dash, 2, 0);
            cairo_set_line_cap(cr, dotted ? CAIRO_LINE_CAP_ROUND
                                          : CAIRO_LINE_CAP_BUTT);
            cairo_move_to(cr, x0, uy);
            cairo_line_to(cr, x1, uy);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
    } while (ns_pango_layout_iter_next_line(iter));
    ns_pango_layout_iter_free(iter);
}

/* In-place separable box blur of an A8 mask with edge clamping. */
static void
ns_box_blur_a8(unsigned char *data, int w, int h, int stride, int radius)
{
    if (radius < 1 || w <= 0 || h <= 0) return;
    int win = 2 * radius + 1;
    unsigned char *tmp = g_malloc((gsize)stride * h);
    for (int y = 0; y < h; y++) {
        unsigned char *row = data + (gsize)y * stride;
        unsigned char *out = tmp + (gsize)y * stride;
        int sum = 0;
        for (int k = -radius; k <= radius; k++) {
            int xi = k < 0 ? 0 : (k >= w ? w - 1 : k);
            sum += row[xi];
        }
        for (int x = 0; x < w; x++) {
            out[x] = (unsigned char)(sum / win);
            int xo = x - radius; xo = xo < 0 ? 0 : (xo >= w ? w - 1 : xo);
            int xi = x + radius + 1; xi = xi < 0 ? 0 : (xi >= w ? w - 1 : xi);
            sum += row[xi] - row[xo];
        }
    }
    for (int x = 0; x < w; x++) {
        int sum = 0;
        for (int k = -radius; k <= radius; k++) {
            int yi = k < 0 ? 0 : (k >= h ? h - 1 : k);
            sum += tmp[(gsize)yi * stride + x];
        }
        for (int y = 0; y < h; y++) {
            data[(gsize)y * stride + x] = (unsigned char)(sum / win);
            int yo = y - radius; yo = yo < 0 ? 0 : (yo >= h ? h - 1 : yo);
            int yi = y + radius + 1; yi = yi < 0 ? 0 : (yi >= h ? h - 1 : yi);
            sum += tmp[(gsize)yi * stride + x] - tmp[(gsize)yo * stride + x];
        }
    }
    g_free(tmp);
}

/* Paints one text-shadow by blurring a downsampled A8 glyph mask; unblurred if huge. */
static void
paint_text_shadow_layer(cairo_t *cr, NsPangoLayout *layout, double x, double y,
                        const ns_css_shadow *sh)
{
    int lw = 0, lh = 0;
    ns_pango_layout_get_pixel_size(layout, &lw, &lh);
    if (lw <= 0 || lh <= 0) return;

    int blur = (int)(sh->blur + 0.5);
    if (blur < 0) blur = 0;

    double ds = blur / 3.0;
    if (ds < 1.0) ds = 1.0;
    if (ds > 4.0) ds = 4.0;
    int blur_s = (int)(blur / ds + 0.5);
    if (blur > 0 && blur_s < 1) blur_s = 1;
    int pad = blur_s * 3 + 2;
    int mw = (int)ceil(lw / ds) + 2 * pad;
    int mh = (int)ceil(lh / ds) + 2 * pad;

    if (mw > 4096 || mh > 4096) {
        cairo_save(cr);
        cairo_set_source_rgba(cr, sh->r / 255.0, sh->g / 255.0,
                              sh->b / 255.0, sh->a / 255.0);
        cairo_move_to(cr, x + sh->x, y + sh->y);
        ns_pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
        return;
    }

    cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A8, mw, mh);
    if (cairo_surface_status(mask) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(mask);
        return;
    }
    cairo_t *mcr = cairo_create(mask);
    cairo_scale(mcr, 1.0 / ds, 1.0 / ds);
    cairo_move_to(mcr, pad * ds, pad * ds);
    ns_pango_cairo_show_layout(mcr, layout);
    cairo_destroy(mcr);
    cairo_surface_flush(mask);

    if (blur > 0) {
        unsigned char *data = cairo_image_surface_get_data(mask);
        int stride = cairo_image_surface_get_stride(mask);
        ns_box_blur_a8(data, mw, mh, stride, blur_s);
        ns_box_blur_a8(data, mw, mh, stride, blur_s);
        cairo_surface_mark_dirty(mask);
    }

    double ox = x + sh->x - pad * ds;
    double oy = y + sh->y - pad * ds;
    cairo_save(cr);
    cairo_set_source_rgba(cr, sh->r / 255.0, sh->g / 255.0,
                          sh->b / 255.0, sh->a / 255.0);
    if (ds == 1.0) {
        cairo_mask_surface(cr, mask, ox, oy);
    } else {
        cairo_pattern_t *mp = cairo_pattern_create_for_surface(mask);
        cairo_matrix_t m;
        cairo_matrix_init_scale(&m, 1.0 / ds, 1.0 / ds);
        cairo_matrix_translate(&m, -ox, -oy);
        cairo_pattern_set_matrix(mp, &m);
        cairo_mask(cr, mp);
        cairo_pattern_destroy(mp);
    }
    cairo_restore(cr);
    cairo_surface_destroy(mask);
}

/* Adds red error underlines to misspelled words (2+ letters) within a byte range. */
static void
spell_underline_range(NsPangoAttrList *attrs, const char *t,
                      gsize rstart, gsize rend)
{
    const char *p = t + rstart;
    const char *end = t + rend;
    while (p < end) {
        if (!g_unichar_isalpha(g_utf8_get_char(p))) {
            p = g_utf8_next_char(p);
            continue;
        }
        const char *start = p;
        const char *q = p;
        int alpha = 0;
        while (q < end) {
            gunichar c = g_utf8_get_char(q);
            const char *nx = g_utf8_next_char(q);
            if (g_unichar_isalpha(c)) { alpha++; q = nx; continue; }
            if ((c == '\'' || c == 0x2019) && nx < end &&
                g_unichar_isalpha(g_utf8_get_char(nx))) { q = nx; continue; }
            break;
        }
        gsize bstart = (gsize)(start - t);
        gsize blen = (gsize)(q - start);
        if (alpha >= 2 && !ns_spell_word_ok(start, (gssize)blen, NULL)) {
            NsPangoAttribute *u = ns_pango_attr_underline_new(NS_PANGO_UNDERLINE_ERROR);
            u->start_index = (guint)bstart;
            u->end_index = (guint)(bstart + blen);
            ns_pango_attr_list_insert(attrs, u);
            NsPangoAttribute *col = ns_pango_attr_underline_color_new(0xffff, 0x1000, 0x1000);
            col->start_index = (guint)bstart;
            col->end_index = (guint)(bstart + blen);
            ns_pango_attr_list_insert(attrs, col);
        }
        p = q;
    }
}

/* Underlines misspellings in spellcheck runs, or whole text in a spellcheck host. */
static void
paint_spell_underlines(NsPangoAttrList *attrs, const ns_box *b)
{
    if (!attrs || !b || !b->text) return;
    if (!ns_spell_available()) return;
    gsize tlen = strlen(b->text);
    gboolean ranges_known = FALSE;
    if (b->attrs) {
        for (guint i = 0; i < b->attrs->len; i++) {
            const ns_inline_attr *a =
                &g_array_index(b->attrs, ns_inline_attr, i);
            if (a->kind == NS_INLINE_INPUT_FIELD ||
                a->kind == NS_INLINE_INPUT_FIELD_FOCUSED)
                ranges_known = TRUE;
            if (a->kind != NS_INLINE_SPELLCHECK) continue;
            gsize s = a->start, e = a->start + a->len;
            if (e > tlen) e = tlen;
            if (s < e) {
                spell_underline_range(attrs, b->text, s, e);
                ranges_known = TRUE;
            }
        }
    }
    if (ranges_known) return;
    const ns_node *owner = NULL;
    for (const ns_box *bx = b; bx && !owner; bx = bx->parent)
        owner = bx->dom;
    const ns_node *host = owner ? ns_node_spellcheck_host(owner) : NULL;
    if (host && !ns_node_is_text_input(host))
        spell_underline_range(attrs, b->text, 0, tlen);
}

/* Drops the box's cached paint layout so it is rebuilt on next paint. */
void
ns_paint_drop_box_cache(ns_box *box)
{
    if (box && box->paint_layout) {
        g_object_unref(box->paint_layout);
        box->paint_layout = NULL;
    }
}

/* Ellipsize mode for a block: a line ends at the left under direction: rtl,
 * so the text is cut there. */
int
ns_paint_ellipsize_mode(const ns_style *style)
{
    return style && keyword_is(style->values[NS_CSS_DIRECTION], "rtl")
        ? NS_PANGO_ELLIPSIZE_START : NS_PANGO_ELLIPSIZE_END;
}

/* Creates an inline box's base layout: font, wrap, indent, ellipsis, line-clamp, i18n. */
static NsPangoLayout *
paint_inline_layout_new(const ns_box *b, const ns_style *s,
                        NsPangoAttrList **attrs_out)
{
    NsPangoLayout *layout = paint_create_layout_dir(ns_paint_box_base_dir(b));
    ns_paint_apply_inline_font(layout, s);
    if (ns_style_is_nowrap(s) &&
        !keyword_is(s ? s->values[NS_CSS_TEXT_OVERFLOW] : NULL, "ellipsis"))
        ns_pango_layout_set_width(layout, -1);
    else
        ns_pango_layout_set_width(layout, (int)(b->content_width * NS_PANGO_SCALE));
    ns_pango_layout_set_wrap(layout, ns_paint_wrap_mode_for(s));
    if (!(b->inline_atomics && b->inline_atomics->len > 0))
        ns_paint_apply_css_line_spacing(layout, s);
    {
        double ti = ns_text_indent_px(s, b->content_width);
        if (ti > 0)
            ns_pango_layout_set_indent(layout, (int)(ti * NS_PANGO_SCALE));
    }
    if (keyword_is(s ? s->values[NS_CSS_TEXT_OVERFLOW] : NULL, "ellipsis"))
        ns_pango_layout_set_ellipsize(layout, ns_paint_ellipsize_mode(s));
    {
        const ns_css_value *lc = s ? s->values[NS_CSS_LINE_CLAMP] : NULL;
        if (lc && lc->kind == NS_CSS_V_LENGTH && lc->u.length.v >= 1) {
            ns_pango_layout_set_height(layout, -(int)lc->u.length.v);
            ns_pango_layout_set_ellipsize(layout, ns_paint_ellipsize_mode(s));
        }
    }
    ns_pango_layout_set_text(layout, b->text, -1);

    NsPangoAttrList *attrs = ns_pango_attr_list_new();
    ns_paint_apply_i18n(layout, attrs, b);
    ns_paint_apply_font_features(attrs, s, 0, G_MAXUINT);
    ns_paint_apply_keep_all(attrs, b, s);
    ns_inline_apply_atomic_shapes(attrs, b);
    *attrs_out = attrs;
    return layout;
}

/* Maps a font-related inline run to a new Pango attribute; NULL for other kinds. */
NsPangoAttribute *
ns_paint_inline_font_attr(const ns_inline_attr *r)
{
    switch (r->kind) {
    case NS_INLINE_BOLD:
        return ns_pango_attr_weight_new(NS_PANGO_WEIGHT_BOLD);
    case NS_INLINE_FONT_WEIGHT:
        return ns_pango_attr_weight_new(ns_paint_pango_weight(r->font_weight));
    case NS_INLINE_FONT_STRETCH:
        return ns_pango_attr_stretch_new(ns_paint_pango_stretch(r->font_stretch));
    case NS_INLINE_FONT_FEATURES:
        return ns_paint_font_features_attr_from_values(
            r->font_kerning, r->font_ligatures, r->font_features);
    case NS_INLINE_FONT_VARIATIONS:
        return ns_paint_font_variations_attr_from_values(r->font_variations);
    case NS_INLINE_ITALIC:
        return ns_pango_attr_style_new(NS_PANGO_STYLE_ITALIC);
    case NS_INLINE_MONOSPACE:
        return ns_pango_attr_family_new("monospace");
    case NS_INLINE_FONT_SIZE:
        return ns_pango_attr_size_new_absolute(
            ns_paint_pango_font_size(r->font_size_px));
    case NS_INLINE_FONT_FAMILY: {
        if (!r->family) return NULL;
        char *family = ns_css_font_family_for_pango(r->family);
        NsPangoAttribute *a = ns_pango_attr_family_new(family);
        g_free(family);
        return a;
    }
    case NS_INLINE_RISE:
        return ns_pango_attr_rise_new((int)(r->rise_px * NS_PANGO_SCALE));
    case NS_INLINE_UPRIGHT:
        return ns_pango_attr_style_new(NS_PANGO_STYLE_NORMAL);
    case NS_INLINE_SMALL_CAPS:
        return ns_pango_attr_variant_new(NS_PANGO_VARIANT_SMALL_CAPS);
    default:
        return NULL;
    }
}

/* Builds a fully attributed inline layout: runs, decorations, find highlights, first-line. */
static NsPangoLayout *
paint_inline_make_layout(const ns_box *b, const ns_style *s,
                         const char *highlight)
{
    NsPangoAttrList *attrs;
    NsPangoLayout *layout = paint_inline_layout_new(b, s, &attrs);
    double ls_px = 0, ws_px = 0;
    if (s && s->values[NS_CSS_LETTER_SPACING] &&
        s->values[NS_CSS_LETTER_SPACING]->kind == NS_CSS_V_LENGTH &&
        s->values[NS_CSS_LETTER_SPACING]->u.length.unit == NS_CSS_UNIT_PX)
        ls_px = s->values[NS_CSS_LETTER_SPACING]->u.length.v;
    if (s && s->values[NS_CSS_WORD_SPACING] &&
        s->values[NS_CSS_WORD_SPACING]->kind == NS_CSS_V_LENGTH &&
        s->values[NS_CSS_WORD_SPACING]->u.length.unit == NS_CSS_UNIT_PX)
        ws_px = s->values[NS_CSS_WORD_SPACING]->u.length.v;
    if (ls_px != 0) {
        NsPangoAttribute *ls = ns_pango_attr_letter_spacing_new(
            (int)(ls_px * NS_PANGO_SCALE));
        ls->start_index = 0;
        ls->end_index = G_MAXUINT;
        ns_pango_attr_list_insert(attrs, ls);
    }
    if (ws_px != 0) {
        NsPangoAttribute *ws = ns_pango_attr_word_spacing_new(
            (int)(ws_px * NS_PANGO_SCALE));
        ws->start_index = 0;
        ws->end_index = G_MAXUINT;
        ns_pango_attr_list_insert(attrs, ws);
    }
    if (b->attrs) {
        for (gint ii = (gint)b->attrs->len - 1; ii >= 0; ii--) {
            const ns_inline_attr *r = &g_array_index(b->attrs, ns_inline_attr, (guint)ii);
            NsPangoAttribute *a = ns_paint_inline_font_attr(r);
            switch (r->kind) {
            case NS_INLINE_UNDERLINE: {
                if (underline_dash_style(r, s))
                    break;
                NsPangoUnderline ul = NS_PANGO_UNDERLINE_SINGLE;
                if (s && s->values[NS_CSS_TEXT_DECORATION_STYLE] &&
                    s->values[NS_CSS_TEXT_DECORATION_STYLE]->kind == NS_CSS_V_KEYWORD &&
                    s->values[NS_CSS_TEXT_DECORATION_STYLE]->u.keyword) {
                    const char *kw = s->values[NS_CSS_TEXT_DECORATION_STYLE]->u.keyword;
                    if (strcmp(kw, "double") == 0) ul = NS_PANGO_UNDERLINE_DOUBLE;
                    else if (strcmp(kw, "wavy") == 0) ul = NS_PANGO_UNDERLINE_ERROR;
                }
                a = ns_pango_attr_underline_new(ul);
                attr_insert_range(attrs,
                    ns_pango_attr_skip_ink_new(decoration_skip_ink(r->style, s)),
                    r->start, r->len);
                if (s && s->values[NS_CSS_TEXT_DECORATION_COLOR] &&
                    s->values[NS_CSS_TEXT_DECORATION_COLOR]->kind == NS_CSS_V_COLOR) {
                    const ns_css_value *cv =
                        s->values[NS_CSS_TEXT_DECORATION_COLOR];
                    NsPangoAttribute *cc = ns_pango_attr_underline_color_new(
                        (guint16)(cv->u.color.r * 0x101),
                        (guint16)(cv->u.color.g * 0x101),
                        (guint16)(cv->u.color.b * 0x101));
                    attr_insert_range(attrs, cc, r->start, r->len);
                }
                break;
            }
            case NS_INLINE_OVERLINE:
                if (underline_dash_style(r, s))
                    break;
                a = ns_pango_attr_overline_new(NS_PANGO_OVERLINE_SINGLE);
                attr_insert_range(attrs,
                    ns_pango_attr_skip_ink_new(decoration_skip_ink(r->style, s)),
                    r->start, r->len);
                if (s && s->values[NS_CSS_TEXT_DECORATION_COLOR] &&
                    s->values[NS_CSS_TEXT_DECORATION_COLOR]->kind == NS_CSS_V_COLOR) {
                    const ns_css_value *cv =
                        s->values[NS_CSS_TEXT_DECORATION_COLOR];
                    NsPangoAttribute *cc = ns_pango_attr_overline_color_new(
                        (guint16)(cv->u.color.r * 0x101),
                        (guint16)(cv->u.color.g * 0x101),
                        (guint16)(cv->u.color.b * 0x101));
                    attr_insert_range(attrs, cc, r->start, r->len);
                }
                break;
            case NS_INLINE_STRIKETHROUGH:
                if (underline_dash_style(r, s))
                    break;
                a = ns_pango_attr_strikethrough_new(TRUE);
                if (s && s->values[NS_CSS_TEXT_DECORATION_COLOR] &&
                    s->values[NS_CSS_TEXT_DECORATION_COLOR]->kind == NS_CSS_V_COLOR) {
                    const ns_css_value *cv =
                        s->values[NS_CSS_TEXT_DECORATION_COLOR];
                    NsPangoAttribute *cc = ns_pango_attr_strikethrough_color_new(
                        (guint16)(cv->u.color.r * 0x101),
                        (guint16)(cv->u.color.g * 0x101),
                        (guint16)(cv->u.color.b * 0x101));
                    attr_insert_range(attrs, cc, r->start, r->len);
                }
                break;
            case NS_INLINE_INPUT_FIELD:
            case NS_INLINE_INPUT_FIELD_FOCUSED:
            case NS_INLINE_BUTTON: {
                gboolean ta = r->dom && ns_node_is_tag(r->dom, NS_TAG_TEXTAREA);
                if (!ta)
                    attr_insert_range(attrs,
                        ns_pango_attr_allow_breaks_new(FALSE),
                        r->start, r->len);
                break;
            }
            case NS_INLINE_CHECKBOX:
            case NS_INLINE_CHECKBOX_CHECKED:
            case NS_INLINE_RADIO:
            case NS_INLINE_RADIO_CHECKED:
                attr_insert_range(attrs,
                    ns_pango_attr_foreground_alpha_new(1),
                    r->start, r->len);
                break;
            case NS_INLINE_PROGRESS:
            case NS_INLINE_METER:
                break;
            case NS_INLINE_COLOR:
                a = ns_pango_attr_foreground_new(
                    (guint16)(r->r * 0x101),
                    (guint16)(r->g * 0x101),
                    (guint16)(r->b * 0x101));
                if (r->a < 255)
                    attr_insert_range(attrs,
                        ns_pango_attr_foreground_alpha_new(
                            r->a ? (guint16)(r->a * 0x101) : 1),
                        r->start, r->len);
                break;
            case NS_INLINE_BG_COLOR:
                a = ns_pango_attr_background_new(
                    (guint16)(r->r * 0x101),
                    (guint16)(r->g * 0x101),
                    (guint16)(r->b * 0x101));
                if (r->a < 255)
                    attr_insert_range(attrs,
                        ns_pango_attr_background_alpha_new(
                            r->a ? (guint16)(r->a * 0x101) : 1),
                        r->start, r->len);
                break;
            case NS_INLINE_COMPOSITION:
                a = ns_pango_attr_underline_new(NS_PANGO_UNDERLINE_SINGLE);
                break;
            case NS_INLINE_SELECTION:
                attr_insert_range(attrs,
                    ns_pango_attr_background_new(0xb400, 0xd500, 0xfe00),
                    r->start, r->len);
                attr_insert_range(attrs,
                    ns_pango_attr_foreground_new(0x0000, 0x0000, 0x0000),
                    r->start, r->len);
                break;
            default:
                break;
            }
            attr_insert_range(attrs, a, r->start, r->len);
        }
    }
    if (highlight && *highlight) {
        gsize text_len = strlen(b->text);
        gsize needle_len = strlen(highlight);
        gsize pos = 0;
        gboolean is_active = (b == g_search_active_box);
        guint16 br = 0xffff;
        guint16 bg = is_active ? 0xff00 : 0xee00;
        guint16 bb = is_active ? 0x6600 : 0xb000;
        while ((pos = find_ci_substring(b->text, text_len,
                                        highlight, needle_len, pos)) != (gsize)-1) {
            attr_insert_range(attrs,
                ns_pango_attr_background_new(br, bg, bb),
                pos, needle_len);
            pos += needle_len > 0 ? needle_len : 1;
        }
    }
    if (s && s->first_line && b->parent && b->parent->first_child == b) {
        NsPangoLayoutLine *line0 = ns_pango_layout_get_line_readonly(layout, 0);
        if (line0 && line0->length > 0)
            apply_first_line_attrs(attrs, s->first_line,
                                   (guint)line0->start_index,
                                   (guint)(line0->start_index + line0->length));
    }
    paint_spell_underlines(attrs, b);
    ns_inline_layout_set_attrs(layout, attrs, b);
    ns_pango_attr_list_unref(attrs);

    ns_paint_apply_text_align(layout, s);
    apply_nowrap_align_width(layout, b);
    const ns_css_value *ta = s ? s->values[NS_CSS_TEXT_ALIGN] : NULL;
    if (keyword_is(ta, "justify"))
        ns_pango_layout_set_justify(layout, TRUE);
    ns_paint_start_align_overflowing_lines(layout);
    return layout;
}

static GHashTable *g_paint_sel_runs;

static const ns_selection_run *
paint_selection_run(const ns_box *b)
{
    if (!g_paint_sel_runs) return NULL;
    return g_hash_table_lookup(g_paint_sel_runs, (gpointer)b);
}

typedef struct sel_rect { double x, y, w, h; } sel_rect;

/* Computes per-line selection rectangles for a run; NULL if empty, caller frees. */
static GArray *
paint_selection_rects(NsPangoLayout *layout, double ox, double oy,
                      const ns_selection_run *run)
{
    GArray *out = g_array_new(FALSE, FALSE, sizeof(sel_rect));
    NsPangoLayoutIter *iter = ns_pango_layout_get_iter(layout);
    do {
        NsPangoLayoutLine *line = ns_pango_layout_iter_get_line_readonly(iter);
        if (!line) continue;
        int line_start = line->start_index;
        int line_end   = line_start + line->length;
        int s = (int)run->start > line_start ? (int)run->start : line_start;
        int e = (int)run->end   < line_end   ? (int)run->end   : line_end;
        if (s >= e) continue;
        NsPangoRectangle ext;
        ns_pango_layout_iter_get_line_extents(iter, NULL, &ext);
        int *ranges = NULL;
        int n_ranges = 0;
        ns_pango_layout_line_get_x_ranges(line, s, e, &ranges, &n_ranges);
        for (int i = 0; i < n_ranges; i++) {
            int x0 = ranges[i * 2], x1 = ranges[i * 2 + 1];
            if (x1 < x0) { int t = x0; x0 = x1; x1 = t; }
            sel_rect r;
            r.x = ox + (double)x0 / NS_PANGO_SCALE;
            r.y = oy + (double)ext.y / NS_PANGO_SCALE;
            r.w = (double)(x1 - x0) / NS_PANGO_SCALE;
            r.h = (double)ext.height / NS_PANGO_SCALE;
            if (r.w < 1.0) r.w = 1.0;
            if (r.h < 1.0) r.h = 1.0;
            g_array_append_val(out, r);
        }
        g_free(ranges);
    } while (ns_pango_layout_iter_next_line(iter));
    ns_pango_layout_iter_free(iter);
    if (out->len == 0) {
        g_array_free(out, TRUE);
        return NULL;
    }
    return out;
}

/* PDF output: emit a cairo link tag for each hyperlink run of an inline box. */
static gboolean g_paint_pdf_links;
static char    *g_paint_pdf_base;

void
ns_paint_set_pdf_links(gboolean on, const char *base_url)
{
    g_paint_pdf_links = on;
    g_free(g_paint_pdf_base);
    g_paint_pdf_base = on && base_url ? g_strdup(base_url) : NULL;
}

/* Appends s to out with the backslash/quote escaping cairo tag attributes want. */
static void
pdf_attr_escape(GString *out, const char *s)
{
    for (; *s; s++) {
        if (*s == '\'' || *s == '\\') g_string_append_c(out, '\\');
        g_string_append_c(out, *s);
    }
}

static void
paint_pdf_link_tags(cairo_t *cr, const ns_box *b, NsPangoLayout *layout,
                    double ox, double oy)
{
    double cx0, cy0, cx1, cy1;
    cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
    for (guint i = 0; i < b->links->len; i++) {
        const ns_link_range *l = &g_array_index(b->links, ns_link_range, i);
        if (!l->href || !*l->href || l->len == 0) continue;
        ns_selection_run run = { l->start, l->start + l->len };
        GArray *rects = paint_selection_rects(layout, ox, oy, &run);
        if (!rects) continue;
        GString *attrs = g_string_new(NULL);
        if (l->href[0] == '#' && l->href[1]) {
            g_string_append(attrs, "dest='");
            pdf_attr_escape(attrs, l->href + 1);
        } else {
            char *abs = g_paint_pdf_base
                ? g_uri_resolve_relative(g_paint_pdf_base, l->href,
                                         G_URI_FLAGS_NONE, NULL)
                : NULL;
            g_string_append(attrs, "uri='");
            pdf_attr_escape(attrs, abs ? abs : l->href);
            g_free(abs);
        }
        g_string_append(attrs, "' rect=[");
        int visible = 0;
        for (guint j = 0; j < rects->len; j++) {
            const sel_rect *r = &g_array_index(rects, sel_rect, j);
                /* Every page paints the whole tree under a clip: skip off-page runs. */
            if (r->x + r->w < cx0 || r->x > cx1 ||
                r->y + r->h < cy0 || r->y > cy1)
                continue;
            /* cairo takes link rects in device space; map the user-space box. */
            double x0 = r->x, y0 = r->y, x1 = r->x + r->w, y1 = r->y + r->h;
            cairo_user_to_device(cr, &x0, &y0);
            cairo_user_to_device(cr, &x1, &y1);
            g_string_append_printf(attrs, "%s%.2f %.2f %.2f %.2f",
                                   visible++ ? " " : "", MIN(x0, x1),
                                   MIN(y0, y1), fabs(x1 - x0), fabs(y1 - y0));
        }
        g_string_append_c(attrs, ']');
        if (visible) {
            cairo_tag_begin(cr, CAIRO_TAG_LINK, attrs->str);
            cairo_tag_end(cr, CAIRO_TAG_LINK);
        }
        g_string_free(attrs, TRUE);
        g_array_free(rects, TRUE);
    }
}

/* Looks up a ::selection color property from the nearest styled ancestor. */
static gboolean
selection_pseudo_color(const ns_box *b, ns_css_prop prop, rgba *out)
{
    const ns_style *ssel = NULL;
    for (const ns_box *p = b; p && !ssel; p = p->parent)
        if (p->style) ssel = p->style->selection;
    if (!ssel) return FALSE;
    const ns_css_value *v = ssel->values[prop];
    if (!v || v->kind != NS_CSS_V_COLOR) return FALSE;
    out->r = v->u.color.r / 255.0;
    out->g = v->u.color.g / 255.0;
    out->b = v->u.color.b / 255.0;
    out->a = v->u.color.a / 255.0;
    return TRUE;
}

/* Fills the selection highlight behind a run using ::selection background or default. */
static void
paint_selection_background(cairo_t *cr, const ns_box *b, NsPangoLayout *layout,
                           double ox, double oy, const ns_selection_run *run)
{
    GArray *rects = paint_selection_rects(layout, ox, oy, run);
    if (!rects) return;
    rgba bg = { 0.20, 0.40, 0.85, 0.30 };
    selection_pseudo_color(b, NS_CSS_BACKGROUND_COLOR, &bg);
    cairo_save(cr);
    set_source_rgba(cr, bg);
    for (guint i = 0; i < rects->len; i++) {
        const sel_rect *r = &g_array_index(rects, sel_rect, i);
        cairo_rectangle(cr, r->x, r->y, r->w, r->h);
    }
    cairo_fill(cr);
    cairo_restore(cr);
    g_array_free(rects, TRUE);
}

/* Repaints selected text clipped to the selection in the ::selection color, if set. */
static void
paint_selection_foreground(cairo_t *cr, const ns_box *b, NsPangoLayout *layout,
                           double ox, double oy, const ns_selection_run *run)
{
    rgba fg;
    if (!selection_pseudo_color(b, NS_CSS_COLOR, &fg)) return;
    GArray *rects = paint_selection_rects(layout, ox, oy, run);
    if (!rects) return;
    cairo_save(cr);
    for (guint i = 0; i < rects->len; i++) {
        const sel_rect *r = &g_array_index(rects, sel_rect, i);
        cairo_rectangle(cr, r->x, r->y, r->w, r->h);
    }
    cairo_clip(cr);
    set_source_rgba(cr, fg);
    cairo_move_to(cr, ox, oy);
    ns_pango_cairo_show_layout(cr, layout);
    cairo_restore(cr);
    g_array_free(rects, TRUE);
}

/* Paints an inline text box: controls, shadows, selection, text, caret, widgets, atomics. */
static void
paint_inline(cairo_t *cr, const ns_box *b, const char *highlight)
{
    if (!b->text || !*b->text) return;
    const ns_style *s = inherited_style(b);
    rgba color = rgba_anim(b, NS_CSS_ANIM_TARGET_COLOR,
                           s ? s->values[NS_CSS_COLOR] : NULL,
                           0.07, 0.07, 0.07, 1);

    if (b->vertical_wm) {
        if (b->text_orient == 1) {
            char *stacked = ns_vertical_stack_text(b->text);
            NsPangoLayout *layout = paint_inline_make_layout(b, s, highlight);
            ns_pango_layout_set_attributes(layout, NULL);
            ns_pango_layout_set_width(layout, -1);
            ns_pango_layout_set_alignment(layout, NS_PANGO_ALIGN_CENTER);
            ns_pango_layout_set_text(layout, stacked, -1);
            g_free(stacked);
            cairo_save(cr);
            set_source_rgba(cr, color);
            cairo_move_to(cr, b->x, b->y);
            ns_pango_cairo_show_layout(cr, layout);
            cairo_restore(cr);
            g_object_unref(layout);
            return;
        }
        NsPangoLayout *layout = paint_inline_make_layout(b, s, highlight);
        ns_pango_layout_set_width(layout, -1);
        set_source_rgba(cr, color);
        NsPangoLayoutIter *it = ns_pango_layout_get_iter(layout);
        double acc = 0;
        do {
            NsPangoLayoutLine *line = ns_pango_layout_iter_get_line_readonly(it);
            NsPangoRectangle logical;
            ns_pango_layout_iter_get_line_extents(it, NULL, &logical);
            int baseline = ns_pango_layout_iter_get_baseline(it);
            double line_h = (double)logical.height / NS_PANGO_SCALE;
            double ascent = (double)(baseline - logical.y) / NS_PANGO_SCALE;
            double col_left = (b->vertical_wm == 2)
                ? b->x + acc
                : b->x + b->content_width - acc - line_h;
            cairo_save(cr);
            cairo_translate(cr, col_left + line_h, b->y);
            cairo_rotate(cr, G_PI / 2.0);
            cairo_move_to(cr, 0, ascent);
            ns_pango_cairo_show_layout_line(cr, line);
            cairo_restore(cr);
            acc += line_h;
        } while (ns_pango_layout_iter_next_line(it));
        ns_pango_layout_iter_free(it);
        g_object_unref(layout);
        return;
    }

    double text_x = b->x;
    {
        double ti = ns_text_indent_px(s, b->content_width);
        if (ti < 0) text_x += ti;
    }
    gboolean layout_cacheable = !(highlight && *highlight);
    NsPangoLayout *layout = (layout_cacheable && b->paint_layout)
        ? (NsPangoLayout *)g_object_ref(b->paint_layout)
        : paint_inline_make_layout(b, s, highlight);
    if (layout_cacheable && !b->paint_layout)
        ((ns_box *)b)->paint_layout = (NsPangoLayout *)g_object_ref(layout);
    double y_offset = ns_paint_inline_y_offset_for_layout(b, layout);
    double y_origin = b->y + y_offset;

    if (b->attrs) {
        double opt_minx = 1e9, opt_maxx = -1e9, opt_miny = 1e9, opt_maxy = -1e9;
        int opt_count = 0, opt_nsel = 0, opt_popup = 0;
        struct { double y0, y1; } opt_sel[64];
        for (guint i = 0; i < b->attrs->len; i++) {
            const ns_inline_attr *r = &g_array_index(b->attrs, ns_inline_attr, i);
            if (r->kind != NS_INLINE_INPUT_FIELD &&
                r->kind != NS_INLINE_INPUT_FIELD_FOCUSED &&
                r->kind != NS_INLINE_BUTTON)
                continue;
            NsPangoRectangle r0, r1;
            ns_pango_layout_index_to_pos(layout, (int)r->start, &r0);
            ns_pango_layout_index_to_pos(layout,
                (int)(r->len > 0 ? r->start + r->len - 1 : r->start), &r1);
            if (r->dom && ns_node_is_tag(r->dom, NS_TAG_OPTION)) {
                double rx0 = text_x + (double)r0.x / NS_PANGO_SCALE;
                double rx1 = text_x + (double)(r1.x + r1.width) / NS_PANGO_SCALE;
                double ry0 = y_origin + (double)r0.y / NS_PANGO_SCALE;
                double ry1 = y_origin + (double)(r0.y + r0.height) / NS_PANGO_SCALE;
                if (rx0 < opt_minx) opt_minx = rx0;
                if (rx1 > opt_maxx) opt_maxx = rx1;
                if (ry0 < opt_miny) opt_miny = ry0;
                if (ry1 > opt_maxy) opt_maxy = ry1;
                opt_count++;
                if (ns_option_in_dropdown(r->dom)) opt_popup++;
                if (ns_option_is_selected(r->dom) && opt_nsel < 64) {
                    opt_sel[opt_nsel].y0 = ry0;
                    opt_sel[opt_nsel].y1 = ry1;
                    opt_nsel++;
                }
                continue;
            }
            double bleed_x = r->box_w > 0 || r->box_h > 0 ? 0 : 10;
            double bleed_y = r->box_w > 0 || r->box_h > 0 ? 0 : 5;
            double x0 = text_x + (double)r0.x / NS_PANGO_SCALE - bleed_x;
            double y0 = y_origin + (double)r0.y / NS_PANGO_SCALE - bleed_y;
            double x1 = text_x + (double)(r1.x + r1.width) / NS_PANGO_SCALE + bleed_x;
            double y1 = y_origin + (double)(r0.y + r0.height) / NS_PANGO_SCALE + bleed_y;
            double css_w = ns_inline_control_width(r, b);
            if ((r->kind == NS_INLINE_INPUT_FIELD ||
                 r->kind == NS_INLINE_INPUT_FIELD_FOCUSED) && r->dom) {
                const char *type = ns_element_get_attr(r->dom, "type");
                gboolean text_like = !type || !*type ||
                    g_ascii_strcasecmp(type, "text") == 0 ||
                    g_ascii_strcasecmp(type, "search") == 0 ||
                    g_ascii_strcasecmp(type, "email") == 0 ||
                    g_ascii_strcasecmp(type, "url") == 0 ||
                    g_ascii_strcasecmp(type, "tel") == 0 ||
                    g_ascii_strcasecmp(type, "number") == 0 ||
                    g_ascii_strcasecmp(type, "password") == 0;
                if (text_like && r->box_w <= 0) {
                    const char *sz = ns_element_get_attr(r->dom, "size");
                    int n = sz ? ns_parse_int(sz, 20, 4, 80) : 20;
                    NsPangoContext *pctx = ns_pango_layout_get_context(layout);
                    const NsPangoFontDescription *fd =
                        ns_pango_layout_get_font_description(layout);
                    if (!fd) fd = ns_pango_context_get_font_description(pctx);
                    NsPangoFontMetrics *fm =
                        ns_pango_context_get_metrics(pctx, fd, NULL);
                    int aw = ns_pango_font_metrics_get_approximate_char_width(fm);
                    ns_pango_font_metrics_unref(fm);
                    double cell = (double)aw / NS_PANGO_SCALE;
                    double want_w = cell * (double)n + 20.0;
                    double cur_w = x1 - x0;
                    if (want_w > cur_w) x1 = x0 + want_w;
                }
            }
            gboolean is_textarea = r->dom && ns_node_is_tag(r->dom, NS_TAG_TEXTAREA);
            if (css_w <= 0 && r->kind == NS_INLINE_BUTTON) {
                double mnw = inline_control_css_min_width(r, b);
                if (mnw > 0 && x1 - x0 < mnw) {
                    double cx = (x0 + x1) / 2.0;
                    x0 = cx - mnw / 2.0;
                    x1 = cx + mnw / 2.0;
                }
            }
            if (css_w > 0) {
                x0 = text_x + (double)r0.x / NS_PANGO_SCALE;
                x1 = x0 + css_w;
            } else if ((r->kind == NS_INLINE_INPUT_FIELD ||
                        r->kind == NS_INLINE_INPUT_FIELD_FOCUSED) &&
                       b->content_width > 0 && b->parent &&
                       b->parent->dom == r->dom) {
                gsize tlen = b->text ? strlen(b->text) : 0;
                if (r->start <= 3 && r->start + r->len >= tlen) {
                    double fill_x1 = text_x + b->content_width;
                    if (fill_x1 > x1) x1 = fill_x1;
                }
            }
            if (r->box_h > 0) {
                if (is_textarea) {
                    y1 = y0 + r->box_h;
                    double text_bottom = y_origin +
                        (double)(r1.y + r1.height) / NS_PANGO_SCALE + 3.0;
                    if (text_bottom > y1) y1 = text_bottom;
                } else {
                    double cy = (y0 + y1) / 2.0;
                    y0 = cy - r->box_h / 2.0;
                    y1 = cy + r->box_h / 2.0;
                }
            }
            if (x1 < x0) { double t = x0; x0 = x1; x1 = t; }
            const ns_box *field_box = NULL;
            for (const ns_box *p = b; p; p = p->parent)
                if (p->dom) { field_box = p; break; }
            gboolean block_chrome = field_box &&
                                    field_box->dom == r->dom &&
                                    ns_style_has_box_paint(r->style);
            gboolean draw_native_chrome = r->native_chrome && !block_chrome;
            if (r->kind == NS_INLINE_BUTTON && r->dom &&
                ns_element_get_attr(r->dom, "class") &&
                r->box_w <= 0 && r->box_h <= 0)
                draw_native_chrome = FALSE;
            if (!draw_native_chrome && !block_chrome)
                paint_inline_css_chrome(cr, r, x0, y0, x1 - x0, y1 - y0);
            if (draw_native_chrome) {
                cairo_save(cr);
                if (r->kind == NS_INLINE_BUTTON)
                    cairo_set_source_rgb(cr, 0.902, 0.902, 0.902);
                else
                    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
                cairo_rectangle(cr, x0, y0, x1 - x0, y1 - y0);
                cairo_fill(cr);
                cairo_set_source_rgb(cr, 0.722, 0.722, 0.722);
                cairo_set_line_width(cr, 1.0);
                cairo_rectangle(cr, x0 + 0.5, y0 + 0.5,
                                x1 - x0 - 1, y1 - y0 - 1);
                cairo_stroke(cr);
                cairo_restore(cr);
            }
            if (r->kind == NS_INLINE_INPUT_FIELD_FOCUSED &&
                draw_native_chrome) {
                cairo_save(cr);
                cairo_set_source_rgb(cr, 0.13, 0.36, 0.80);
                cairo_set_line_width(cr, 2.0);
                cairo_rectangle(cr, x0 + 0.5, y0 + 0.5,
                                x1 - x0 - 1, y1 - y0 - 1);
                cairo_stroke(cr);
                cairo_restore(cr);
            }
        }
        if (opt_count > 0 && opt_maxx > opt_minx) {
            double px = opt_minx - 6.0;
            double pw = (opt_maxx - opt_minx) + 12.0;
            double py = opt_miny;
            double ph = opt_maxy - opt_miny;
            corner_radii pr = {{3, 3, 3, 3}, {3, 3, 3, 3}};
            cairo_save(cr);
            rounded_rect_path(cr, px + 0.5, py + 1.5, pw, ph, pr);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.12);
            cairo_fill(cr);
            rounded_rect_path(cr, px, py, pw, ph, pr);
            cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
            cairo_fill(cr);
            for (int k = 0; k < opt_nsel; k++) {
                cairo_rectangle(cr, px, opt_sel[k].y0, pw,
                                opt_sel[k].y1 - opt_sel[k].y0);
                cairo_set_source_rgb(cr, 0.816, 0.886, 0.988);
                cairo_fill(cr);
            }
            rounded_rect_path(cr, px + 0.5, py + 0.5, pw - 1, ph - 1, pr);
            cairo_set_source_rgb(cr, 0.70, 0.72, 0.75);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            cairo_restore(cr);
            if (opt_popup > 0 && !g_paint_dropdown_pass &&
                g_paint_dropdowns && cr == g_paint_root_cr) {
                paint_dropdown d = { .box = b, .x = px, .y = py,
                                     .w = pw, .h = ph };
                cairo_get_matrix(cr, &d.ctm);
                g_array_append_val(g_paint_dropdowns, d);
            }
        }
    }

    if (s && s->values[NS_CSS_TEXT_SHADOW] &&
        s->values[NS_CSS_TEXT_SHADOW]->kind == NS_CSS_V_SHADOW) {
        const ns_css_shadow_list *sl = &s->values[NS_CSS_TEXT_SHADOW]->u.shadow;
        for (int si = sl->n - 1; si >= 0; si--)
            paint_text_shadow_layer(cr, layout, text_x, y_origin, &sl->s[si]);
    }

    if (g_dbg_paint_x >= 0 && b->text) {
        double px0 = b->x, py0 = b->y;
        double px1 = b->x + b->content_width, py1 = b->y + b->content_height;
        cairo_user_to_device(cr, &px0, &py0);
        cairo_user_to_device(cr, &px1, &py1);
        if (g_dbg_paint_x >= px0 && g_dbg_paint_x <= px1 &&
            g_dbg_paint_y >= py0 && g_dbg_paint_y <= py1) {
            double cx0, cy0, cx1, cy1;
            cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
            g_printerr("[paint-at] TEXT \"%.30s\" rgba(%.2f,%.2f,%.2f,%.2f) "
                       "at %.0f,%.0f clip=%.0f,%.0f..%.0f,%.0f grp=%d\n",
                       b->text, color.r, color.g, color.b, color.a,
                       text_x, y_origin, cx0, cy0, cx1, cy1,
                       cairo_get_group_target(cr) != cairo_get_target(cr));
        }
    }
    const ns_selection_run *sel_run = paint_selection_run(b);
    if (sel_run)
        paint_selection_background(cr, b, layout, text_x, y_origin, sel_run);

    cairo_save(cr);
    set_source_rgba(cr, color);
    cairo_move_to(cr, text_x, y_origin);
    ns_pango_cairo_show_layout(cr, layout);
    cairo_restore(cr);

    if (g_paint_pdf_links && b->links)
        paint_pdf_link_tags(cr, b, layout, text_x, y_origin);

    if (sel_run)
        paint_selection_foreground(cr, b, layout, text_x, y_origin, sel_run);

    paint_inline_dashed_decorations(cr, b, layout, text_x, y_origin, s, color);

    if (b->attrs) {
        for (guint i = 0; i < b->attrs->len; i++) {
            const ns_inline_attr *r = &g_array_index(b->attrs, ns_inline_attr, i);
            if (r->kind != NS_INLINE_CARET) continue;
            if (!g_caret_visible) continue;
            if (b->text && r->start >= strlen(b->text)) continue;
            NsPangoRectangle pos;
            ns_pango_layout_index_to_pos(layout, (int)r->start, &pos);
            double cx = text_x + (double)pos.x / NS_PANGO_SCALE;
            double cy = y_origin + (double)pos.y / NS_PANGO_SCALE;
            double ch = (double)pos.height / NS_PANGO_SCALE;
            if (ch < 1.0) ch = 14.0;
            cairo_save(cr);
            const ns_style *cstyle = s;
            for (guint j = 0; j < b->attrs->len; j++) {
                const ns_inline_attr *f = &g_array_index(b->attrs, ns_inline_attr, j);
                if ((f->kind == NS_INLINE_INPUT_FIELD ||
                     f->kind == NS_INLINE_INPUT_FIELD_FOCUSED) && f->style &&
                    f->start <= r->start && r->start <= f->start + f->len) {
                    cstyle = f->style;
                    break;
                }
            }
            const ns_css_value *cc = cstyle ? cstyle->values[NS_CSS_CARET_COLOR] : NULL;
            const ns_css_value *tc = cstyle ? cstyle->values[NS_CSS_COLOR] : NULL;
            if (cc && cc->kind == NS_CSS_V_COLOR)
                cairo_set_source_rgb(cr, cc->u.color.r / 255.0,
                                     cc->u.color.g / 255.0, cc->u.color.b / 255.0);
            else if (tc && tc->kind == NS_CSS_V_COLOR)
                cairo_set_source_rgb(cr, tc->u.color.r / 255.0,
                                     tc->u.color.g / 255.0, tc->u.color.b / 255.0);
            else
                cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
            cairo_set_line_width(cr, 1.5);
            cairo_move_to(cr, cx + 0.5, cy);
            cairo_line_to(cr, cx + 0.5, cy + ch);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
    }

    if (b->attrs) {
        double font_size = length_or(s ? s->values[NS_CSS_FONT_SIZE] : NULL, 16);
        const ns_css_value *ac = s ? s->values[NS_CSS_ACCENT_COLOR] : NULL;
        rgba accent = rgba_of(
            (ac && ac->kind == NS_CSS_V_COLOR) ? ac : NULL,
            0.13, 0.36, 0.80, 1);
        for (guint i = 0; i < b->attrs->len; i++) {
            const ns_inline_attr *r = &g_array_index(b->attrs, ns_inline_attr, i);
            if (r->kind != NS_INLINE_CHECKBOX &&
                r->kind != NS_INLINE_CHECKBOX_CHECKED &&
                r->kind != NS_INLINE_RADIO &&
                r->kind != NS_INLINE_RADIO_CHECKED)
                continue;
            NsPangoRectangle r0, r1;
            ns_pango_layout_index_to_pos(layout, (int)r->start, &r0);
            ns_pango_layout_index_to_pos(layout,
                (int)(r->len > 0 ? r->start + r->len - 1 : r->start), &r1);
            double gx0 = text_x + (double)r0.x / NS_PANGO_SCALE;
            double gy0 = y_origin + (double)r0.y / NS_PANGO_SCALE;
            double gx1 = text_x + (double)(r1.x + r1.width) / NS_PANGO_SCALE;
            double gy1 = y_origin + (double)(r0.y + r0.height) / NS_PANGO_SCALE;
            if (gx1 < gx0) { double t = gx0; gx0 = gx1; gx1 = t; }
            double side = font_size * 0.82;
            if (r->box_w > 0 || r->box_h > 0) {
                double bw = r->box_w > 0 ? r->box_w : r->box_h;
                double bh = r->box_h > 0 ? r->box_h : r->box_w;
                side = bw < bh ? bw : bh;
            }
            double bx = gx0 + ((gx1 - gx0) - side) / 2.0;
            double by = gy0 + ((gy1 - gy0) - side) / 2.0;
            gboolean radio = (r->kind == NS_INLINE_RADIO ||
                              r->kind == NS_INLINE_RADIO_CHECKED);
            gboolean checked = (r->kind == NS_INLINE_CHECKBOX_CHECKED ||
                                r->kind == NS_INLINE_RADIO_CHECKED);
            cairo_save(cr);
            cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
            if (radio) {
                cairo_new_sub_path(cr);
                cairo_arc(cr, bx + side / 2.0, by + side / 2.0,
                          side / 2.0, 0, 2 * G_PI);
            } else {
                cairo_rectangle(cr, bx, by, side, side);
            }
            cairo_fill_preserve(cr);
            cairo_set_source_rgb(cr, 0.45, 0.45, 0.45);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
            if (checked) {
                cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, accent.a);
                if (radio) {
                    double rdot = side * 0.30;
                    cairo_new_sub_path(cr);
                    cairo_arc(cr, bx + side / 2.0, by + side / 2.0,
                              rdot, 0, 2 * G_PI);
                    cairo_fill(cr);
                } else {
                    cairo_rectangle(cr, bx, by, side, side);
                    cairo_fill(cr);
                    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
                    cairo_set_line_width(cr, side * 0.18);
                    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                    cairo_move_to(cr, bx + side * 0.20, by + side * 0.55);
                    cairo_line_to(cr, bx + side * 0.42, by + side * 0.78);
                    cairo_line_to(cr, bx + side * 0.80, by + side * 0.28);
                    cairo_stroke(cr);
                }
            }
            cairo_restore(cr);
        }
    }

    if (b->attrs) {
        const ns_css_value *ac = s ? s->values[NS_CSS_ACCENT_COLOR] : NULL;
        rgba accent = rgba_of(
            (ac && ac->kind == NS_CSS_V_COLOR) ? ac : NULL,
            0.13, 0.36, 0.80, 1);
        for (guint i = 0; i < b->attrs->len; i++) {
            const ns_inline_attr *r = &g_array_index(b->attrs, ns_inline_attr, i);
            if (r->kind != NS_INLINE_PROGRESS &&
                r->kind != NS_INLINE_METER) continue;
            NsPangoRectangle r0, r1;
            ns_pango_layout_index_to_pos(layout, (int)r->start, &r0);
            ns_pango_layout_index_to_pos(layout,
                (int)(r->len > 0 ? r->start + r->len - 1 : r->start), &r1);
            double gx0 = text_x + (double)r0.x / NS_PANGO_SCALE;
            double gy0 = y_origin + (double)r0.y / NS_PANGO_SCALE;
            double gx1 = text_x + (double)(r1.x + r1.width) / NS_PANGO_SCALE;
            double gy1 = y_origin + (double)(r0.y + r0.height) / NS_PANGO_SCALE;
            if (gx1 < gx0) { double t = gx0; gx0 = gx1; gx1 = t; }
            double pad_x = 2;
            double bx = gx0 + pad_x;
            double bw = gx1 - gx0 - pad_x * 2;
            if (bw < 4) bw = 4;
            double bh = (gy1 - gy0) * 0.55;
            if (bh < 6) bh = 6;
            double by = gy0 + ((gy1 - gy0) - bh) / 2.0;
            double radius = bh / 2.0;
            cairo_save(cr);
            cairo_new_sub_path(cr);
            cairo_arc(cr, bx + radius,      by + radius, radius,  G_PI / 2,  3 * G_PI / 2);
            cairo_arc(cr, bx + bw - radius, by + radius, radius, -G_PI / 2,      G_PI / 2);
            cairo_close_path(cr);
            cairo_set_source_rgb(cr, 0.88, 0.88, 0.90);
            cairo_fill_preserve(cr);
            cairo_clip(cr);
            double frac = r->font_size_px;
            if (frac > 1) frac = 1;
            rgba fill = accent;
            if (r->kind == NS_INLINE_METER && r->a)
                fill = (rgba){ r->r / 255.0, r->g / 255.0,
                               r->b / 255.0, r->a / 255.0 };
            cairo_set_source_rgba(cr, fill.r, fill.g, fill.b, fill.a);
            if (r->kind == NS_INLINE_PROGRESS && frac < 0) {
                double iw = bw * 0.35;
                double ix = bx + (bw - iw) / 2.0;
                cairo_rectangle(cr, ix, by, iw, bh);
            } else {
                if (frac < 0) frac = 0;
                cairo_rectangle(cr, bx, by, bw * frac, bh);
            }
            cairo_fill(cr);
            cairo_restore(cr);
        }
    }

    if (b->inline_atomics) {
        for (guint i = 0; i < b->inline_atomics->len; i++) {
            ns_inline_atomic *a =
                &g_array_index(b->inline_atomics, ns_inline_atomic, i);
            if (!a->box) continue;
            NsPangoRectangle pos;
            ns_pango_layout_index_to_pos(layout, (int)a->byte_off, &pos);
            double sx = text_x + (double)pos.x / NS_PANGO_SCALE + a->relative_x;
            double sy = y_origin + (double)pos.y / NS_PANGO_SCALE + a->relative_y;
            a->owner_offset_x = sx - b->x;
            a->owner_offset_y = sy - b->y;
            cairo_save(cr);
            cairo_translate(cr, sx - a->box->x, sy - a->box->y);
            g_paint_no_cull++;
            const ns_box *saved_flush = g_paint_flush_box;
            g_paint_flush_box = a->box;
            paint_walk(cr, a->box, highlight);
            g_paint_flush_box = saved_flush;
            g_paint_no_cull--;
            cairo_restore(cr);
        }
    }

    g_object_unref(layout);
}

/* Builds the inline layout a box is painted with, for hit-testing and geometry queries. */
static NsPangoLayout *
ns_paint_build_inline_layout(const ns_box *b)
{
    if (!b || !b->text) return NULL;
    /* The layout text is painted with, so hit-testing sees the same line
     * breaks and advances: fields that must not wrap, letter and word
     * spacing, justification. */
    return paint_inline_make_layout(b, inherited_style(b), NULL);
}

/* Recursively records each inline atomic's offset within its owning text box. */
void
ns_paint_sync_inline_atomic_offsets(ns_box *root)
{
    if (!root) return;
    if (root->inline_atomics && root->text && *root->text) {
        const ns_style *s = inherited_style(root);
        NsPangoLayout *layout = paint_inline_make_layout(root, s, NULL);
        double text_x = 0;
        double ti = ns_text_indent_px(s, root->content_width);
        if (ti < 0) text_x = ti;
        double y_offset = ns_paint_inline_y_offset_for_layout(root, layout);
        for (guint i = 0; i < root->inline_atomics->len; i++) {
            ns_inline_atomic *atomic =
                &g_array_index(root->inline_atomics, ns_inline_atomic, i);
            NsPangoRectangle pos;
            ns_pango_layout_index_to_pos(layout, (int)atomic->byte_off, &pos);
            atomic->owner_offset_x = text_x + (double)pos.x / NS_PANGO_SCALE +
                                     atomic->relative_x;
            atomic->owner_offset_y = y_offset + (double)pos.y / NS_PANGO_SCALE +
                                     atomic->relative_y;
        }
        g_object_unref(layout);
    }
    for (ns_box *child = root->first_child; child; child = child->next_sibling)
        ns_paint_sync_inline_atomic_offsets(child);
    if (root->inline_atomics)
        for (guint i = 0; i < root->inline_atomics->len; i++)
            ns_paint_sync_inline_atomic_offsets(
                g_array_index(root->inline_atomics, ns_inline_atomic, i).box);
}

/* Maps a box-relative point to a byte offset in the inline box text. */
gboolean
ns_paint_inline_xy_to_byte(const ns_box *b, double rel_x, double rel_y,
                           gsize *out_byte)
{
    if (!b || !b->text || !*b->text) return FALSE;

    NsPangoLayout *layout = ns_paint_build_inline_layout(b);
    if (!layout) return FALSE;

    int index = 0, trailing = 0;
    double y_offset = ns_paint_inline_y_offset_for_layout(b, layout);
    double layout_y = rel_y - y_offset;
    if (layout_y < 0) layout_y = 0;
    ns_pango_layout_xy_to_index(layout, (int)(rel_x * NS_PANGO_SCALE),
                             (int)(layout_y * NS_PANGO_SCALE),
                             &index, &trailing);
    if (out_byte) {
        gsize tlen = strlen(b->text);
        gsize bi = (gsize)index <= tlen ? (gsize)index : tlen;
        const char *p = g_utf8_offset_to_pointer(b->text + bi, trailing);
        gsize off = (gsize)(p - b->text);
        *out_byte = off <= tlen ? off : tlen;
    }

    g_object_unref(layout);
    return TRUE;
}

/* Finds the word boundaries around a byte offset using Pango log attrs. */
gboolean
ns_paint_inline_word_range(const ns_box *b, gsize byte,
                           gsize *out_start, gsize *out_end)
{
    if (!b || !b->text || !*b->text) return FALSE;
    gsize tlen = strlen(b->text);
    if (byte > tlen) byte = tlen;

    NsPangoLayout *layout = ns_paint_build_inline_layout(b);
    if (!layout) return FALSE;

    int n_attrs = 0;
    const NsPangoLogAttr *attrs =
        ns_pango_layout_get_log_attrs_readonly(layout, &n_attrs);
    gboolean ok = FALSE;
    if (attrs && n_attrs > 1) {
        long here = g_utf8_pointer_to_offset(b->text, b->text + byte);
        if (here < 0) here = 0;
        if (here > n_attrs - 1) here = n_attrs - 1;
        int s = (int)here, e = (int)here;
        while (s > 0 && !attrs[s].is_word_start) s--;
        while (e < n_attrs - 1 && !attrs[e].is_word_end) e++;
        if (e > s) {
            const char *sp = g_utf8_offset_to_pointer(b->text, s);
            const char *ep = g_utf8_offset_to_pointer(b->text, e);
            if (out_start) *out_start = (gsize)(sp - b->text);
            if (out_end)   *out_end   = (gsize)(ep - b->text);
            ok = TRUE;
        }
    }

    g_object_unref(layout);
    return ok;
}

/* Bounding rect of a byte range across all layout lines, relative to the box. */
gboolean
ns_paint_inline_range_extents(const ns_box *b, gsize start, gsize len,
                              double *out_x, double *out_y,
                              double *out_w, double *out_h)
{
    if (!b || !b->text || !*b->text || len == 0) return FALSE;
    gsize text_len = strlen(b->text);
    if (start >= text_len) return FALSE;
    if (start + len > text_len) len = text_len - start;

    NsPangoLayout *layout = ns_paint_build_inline_layout(b);
    if (!layout) return FALSE;
    double y_offset = ns_paint_inline_y_offset_for_layout(b, layout);
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    gboolean any = FALSE;
    NsPangoLayoutIter *it = ns_pango_layout_get_iter(layout);
    do {
        NsPangoLayoutLine *line = ns_pango_layout_iter_get_line_readonly(it);
        gsize line_start = (gsize)line->start_index;
        gsize line_end = line_start + (gsize)line->length;
        gsize lo = start > line_start ? start : line_start;
        gsize hi = start + len < line_end ? start + len : line_end;
        if (lo >= hi) continue;
        NsPangoRectangle p0, p1, lrect;
        ns_pango_layout_index_to_pos(layout, (int)lo, &p0);
        int hi_idx = (int)hi - 1;
        if (hi_idx < (int)lo) hi_idx = (int)lo;
        ns_pango_layout_index_to_pos(layout, hi_idx, &p1);
        if (p0.width < 0) { p0.x += p0.width; p0.width = -p0.width; }
        if (p1.width < 0) { p1.x += p1.width; p1.width = -p1.width; }
        ns_pango_layout_iter_get_line_extents(it, NULL, &lrect);
        double seg_x0 = (double)MIN(p0.x, p1.x) / NS_PANGO_SCALE;
        double seg_x1 = (double)MAX(p0.x + p0.width, p1.x + p1.width)
                        / NS_PANGO_SCALE;
        double seg_y0 = (double)lrect.y / NS_PANGO_SCALE;
        double seg_y1 = (double)(lrect.y + lrect.height) / NS_PANGO_SCALE;
        if (!any) {
            x0 = seg_x0; x1 = seg_x1; y0 = seg_y0; y1 = seg_y1;
            any = TRUE;
        } else {
            if (seg_x0 < x0) x0 = seg_x0;
            if (seg_x1 > x1) x1 = seg_x1;
            if (seg_y0 < y0) y0 = seg_y0;
            if (seg_y1 > y1) y1 = seg_y1;
        }
    } while (ns_pango_layout_iter_next_line(it));
    ns_pango_layout_iter_free(it);
    g_object_unref(layout);
    if (!any) return FALSE;
    if (out_x) *out_x = x0;
    if (out_y) *out_y = y0 + y_offset;
    if (out_w) *out_w = x1 - x0;
    if (out_h) *out_h = y1 - y0;
    return TRUE;
}

/* Appends the top and bottom of each painted line of a horizontal inline
 * text box to out, as pairs of doubles in layout coordinates. FALSE when the
 * box has no such lines (no text, or vertical writing). */
gboolean
ns_paint_inline_line_extents(const ns_box *b, GArray *out)
{
    if (!b || !b->text || !*b->text || b->vertical_wm || !out) return FALSE;
    NsPangoLayout *layout = b->paint_layout
        ? (NsPangoLayout *)g_object_ref(b->paint_layout)
        : ns_paint_build_inline_layout(b);
    if (!layout) return FALSE;
    /* The same layout paint_inline() would build and cache, so keep it for
     * the paint that follows. */
    if (!b->paint_layout)
        ((ns_box *)b)->paint_layout = (NsPangoLayout *)g_object_ref(layout);
    double y_origin = b->y + ns_paint_inline_y_offset_for_layout(b, layout);
    guint before = out->len;
    NsPangoLayoutIter *it = ns_pango_layout_get_iter(layout);
    do {
        NsPangoRectangle logical;
        ns_pango_layout_iter_get_line_extents(it, NULL, &logical);
        double ext[2] = {
            y_origin + (double)logical.y / NS_PANGO_SCALE,
            y_origin + (double)(logical.y + logical.height) / NS_PANGO_SCALE,
        };
        g_array_append_vals(out, ext, 2);
    } while (ns_pango_layout_iter_next_line(it));
    ns_pango_layout_iter_free(it);
    g_object_unref(layout);
    return out->len > before;
}

/* Parses a filter function amount; percentages become fractions; -1 if no number. */
static double
parse_filter_amount(const char *p, const char **out_end)
{
    while (*p && (*p == ' ' || *p == '\t')) p++;
    char *endp = NULL;
    double v = g_ascii_strtod(p, &endp);
    if (!endp || endp == p) {
        if (out_end) *out_end = p;
        return -1;
    }
    if (*endp == '%') {
        v /= 100.0;
        endp++;
    }
    if (out_end) *out_end = endp;
    return v;
}

static int
clamp_i(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* In-place separable box blur of each ARGB32 channel with edge clamping. */
static void
box_blur_argb(guchar *data, int stride, int w, int h, int radius)
{
    if (radius < 1 || w < 1 || h < 1) return;
    int win = radius * 2 + 1;
    guchar *tmp = g_malloc0((gsize)stride * h);
    for (int y = 0; y < h; y++) {
        guchar *s = data + y * stride;
        guchar *d = tmp + y * stride;
        for (int c = 0; c < 4; c++) {
            int sum = 0;
            for (int i = -radius; i <= radius; i++)
                sum += s[clamp_i(i, 0, w - 1) * 4 + c];
            for (int x = 0; x < w; x++) {
                d[x * 4 + c] = (guchar)(sum / win);
                sum += s[clamp_i(x + radius + 1, 0, w - 1) * 4 + c]
                     - s[clamp_i(x - radius, 0, w - 1) * 4 + c];
            }
        }
    }
    for (int x = 0; x < w; x++) {
        for (int c = 0; c < 4; c++) {
            int sum = 0;
            for (int i = -radius; i <= radius; i++)
                sum += tmp[clamp_i(i, 0, h - 1) * stride + x * 4 + c];
            for (int y = 0; y < h; y++) {
                data[y * stride + x * 4 + c] = (guchar)(sum / win);
                sum += tmp[clamp_i(y + radius + 1, 0, h - 1) * stride + x * 4 + c]
                     - tmp[clamp_i(y - radius, 0, h - 1) * stride + x * 4 + c];
            }
        }
    }
    g_free(tmp);
}

typedef struct image_drop_shadow {
    double x, y, blur;
    rgba color;
} image_drop_shadow;

static gboolean
filter_name_is(const char *name, gsize nlen, const char *want)
{
    gsize want_len = strlen(want);
    return nlen == want_len &&
           g_ascii_strncasecmp(name, want, want_len) == 0;
}

/* Scans one "name(...)" function in a filter list, handling nesting; NULL at end. */
static const char *
filter_function_next(const char *p, const char **name_out, gsize *name_len_out,
                     const char **body_out, const char **body_end_out)
{
    while (*p && g_ascii_isspace((unsigned char)*p)) p++;
    if (!*p) return NULL;
    const char *name = p;
    while (*p && (g_ascii_isalpha((unsigned char)*p) || *p == '-')) p++;
    gsize name_len = (gsize)(p - name);
    while (*p && g_ascii_isspace((unsigned char)*p)) p++;
    if (!name_len || *p != '(') return NULL;
    p++;
    const char *body = p;
    int depth = 1;
    while (*p) {
        if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
            if (depth == 0) {
                if (name_out) *name_out = name;
                if (name_len_out) *name_len_out = name_len;
                if (body_out) *body_out = body;
                if (body_end_out) *body_end_out = p;
                return p + 1;
            }
        }
        p++;
    }
    return NULL;
}

/* TRUE if a filter list contains a per-pixel color function or blur. */
static gboolean
filter_has_bitmap_effect(const char *filter)
{
    if (!filter) return FALSE;
    const char *p = filter;
    while (*p) {
        const char *name = NULL;
        gsize nlen = 0;
        const char *next = filter_function_next(p, &name, &nlen, NULL, NULL);
        if (!next) break;
        if (filter_name_is(name, nlen, "grayscale") ||
            filter_name_is(name, nlen, "sepia") ||
            filter_name_is(name, nlen, "invert") ||
            filter_name_is(name, nlen, "brightness") ||
            filter_name_is(name, nlen, "contrast") ||
            filter_name_is(name, nlen, "saturate") ||
            filter_name_is(name, nlen, "blur"))
            return TRUE;
        p = next;
    }
    return FALSE;
}

/* Parses a filter length to px for absolute, font-relative (as 16px) and viewport units. */
static gboolean
parse_filter_length_px(const char *s, double *out)
{
    while (*s && g_ascii_isspace((unsigned char)*s)) s++;
    char *endp = NULL;
    double v = g_ascii_strtod(s, &endp);
    if (!endp || endp == s) return FALSE;
    while (*endp && g_ascii_isspace((unsigned char)*endp)) endp++;
    if (*endp == '\0' || g_ascii_strcasecmp(endp, "px") == 0) {
        *out = v;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "em") == 0 ||
        g_ascii_strcasecmp(endp, "rem") == 0 ||
        g_ascii_strcasecmp(endp, "lh") == 0 ||
        g_ascii_strcasecmp(endp, "rlh") == 0) {
        *out = v * 16.0;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "pt") == 0) {
        *out = v * (96.0 / 72.0);
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "pc") == 0) {
        *out = v * 16.0;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "cm") == 0) {
        *out = v * (96.0 / 2.54);
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "mm") == 0) {
        *out = v * (96.0 / 25.4);
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "q") == 0) {
        *out = v * (96.0 / 101.6);
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "in") == 0) {
        *out = v * 96.0;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "vw") == 0 ||
        g_ascii_strcasecmp(endp, "dvw") == 0 ||
        g_ascii_strcasecmp(endp, "svw") == 0 ||
        g_ascii_strcasecmp(endp, "lvw") == 0) {
        *out = v * ns_css_viewport_w() / 100.0;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "vh") == 0 ||
        g_ascii_strcasecmp(endp, "dvh") == 0 ||
        g_ascii_strcasecmp(endp, "svh") == 0 ||
        g_ascii_strcasecmp(endp, "lvh") == 0) {
        *out = v * ns_css_viewport_h() / 100.0;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "vmin") == 0 ||
        g_ascii_strcasecmp(endp, "dvmin") == 0 ||
        g_ascii_strcasecmp(endp, "svmin") == 0 ||
        g_ascii_strcasecmp(endp, "lvmin") == 0) {
        *out = v * MIN(ns_css_viewport_w(), ns_css_viewport_h()) / 100.0;
        return TRUE;
    }
    if (g_ascii_strcasecmp(endp, "vmax") == 0 ||
        g_ascii_strcasecmp(endp, "dvmax") == 0 ||
        g_ascii_strcasecmp(endp, "svmax") == 0 ||
        g_ascii_strcasecmp(endp, "lvmax") == 0) {
        *out = v * MAX(ns_css_viewport_w(), ns_css_viewport_h()) / 100.0;
        return TRUE;
    }
    return FALSE;
}

/* Splits a span on top-level whitespace into new strings; returns count, caller frees. */
static int
filter_split_ws(const char *start, const char *end, char *tokens[], int max)
{
    int n = 0;
    int depth = 0;
    const char *tok = NULL;
    for (const char *p = start; p <= end; p++) {
        gboolean done = p == end;
        char c = done ? '\0' : *p;
        if (!done && !tok && !g_ascii_isspace((unsigned char)c))
            tok = p;
        if (!done && c == '(') depth++;
        else if (!done && c == ')' && depth > 0) depth--;
        if ((done || (g_ascii_isspace((unsigned char)c) && depth == 0)) && tok) {
            if (n < max)
                tokens[n++] = g_strndup(tok, (gsize)(p - tok));
            tok = NULL;
        }
    }
    return n;
}

/* Parses drop-shadow() arguments (2-3 lengths and an optional color). */
static gboolean
parse_filter_shadow_body(const char *body, const char *body_end,
                         rgba current_color, image_drop_shadow *out)
{
    char *tokens[8] = {0};
    double lengths[3] = {0};
    int n_lengths = 0;
    rgba color = current_color;
    int n = filter_split_ws(body, body_end, tokens, G_N_ELEMENTS(tokens));
    gboolean ok = TRUE;
    for (int i = 0; i < n; i++) {
        double len = 0;
        guint8 r, g, b, a;
        char *token = g_strstrip(tokens[i]);
        if (parse_filter_length_px(token, &len)) {
            if (n_lengths < 3) lengths[n_lengths++] = len;
            else ok = FALSE;
        } else if (g_ascii_strcasecmp(token, "currentcolor") == 0) {
            color = current_color;
        } else if (ns_css_parse_color(token, &r, &g, &b, &a)) {
            color.r = r / 255.0;
            color.g = g / 255.0;
            color.b = b / 255.0;
            color.a = a / 255.0;
        } else {
            ok = FALSE;
        }
    }
    for (int i = 0; i < n; i++) g_free(tokens[i]);
    if (!ok || n_lengths < 2) return FALSE;
    out->x = lengths[0];
    out->y = lengths[1];
    out->blur = n_lengths >= 3 && lengths[2] > 0 ? lengths[2] : 0;
    out->color = color;
    return TRUE;
}

/* Collects up to max drop-shadow() entries from a filter list. */
static int
parse_filter_drop_shadows(const char *filter, rgba current_color,
                          image_drop_shadow shadows[], int max)
{
    if (!filter || max <= 0) return 0;
    int n = 0;
    const char *p = filter;
    while (*p && n < max) {
        const char *name = NULL;
        const char *body = NULL;
        const char *body_end = NULL;
        gsize nlen = 0;
        const char *next =
            filter_function_next(p, &name, &nlen, &body, &body_end);
        if (!next) break;
        if (filter_name_is(name, nlen, "drop-shadow") &&
            parse_filter_shadow_body(body, body_end, current_color, &shadows[n]))
            n++;
        p = next;
    }
    return n;
}

/* Renders an image's alpha as a tinted, blurred drop-shadow surface; caller destroys. */
static cairo_surface_t *
drop_shadow_surface(cairo_surface_t *src, int cw, int ch, double ox, double oy,
                    double sx, double sy, image_drop_shadow shadow,
                    int *pad_out)
{
    if (cw <= 0 || ch <= 0 || sx <= 0 || sy <= 0) return NULL;
    if (cw > 4096) cw = 4096;
    if (ch > 4096) ch = 4096;
    int radius = shadow.blur > 0 ? (int)(shadow.blur + 0.5) : 0;
    if (radius > 512) radius = 512;
    int pad = radius * 2 + 2;
    int sw = cw + pad * 2;
    int sh = ch + pad * 2;
    cairo_surface_t *shadow_surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sw, sh);
    if (cairo_surface_status(shadow_surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(shadow_surf);
        return NULL;
    }

    cairo_t *s_cr = cairo_create(shadow_surf);
    cairo_set_operator(s_cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(s_cr);
    cairo_set_operator(s_cr, CAIRO_OPERATOR_OVER);
    cairo_rectangle(s_cr, pad, pad, cw, ch);
    cairo_clip(s_cr);
    cairo_translate(s_cr, pad + ox, pad + oy);
    cairo_scale(s_cr, sx, sy);
    cairo_set_source_surface(s_cr, src, 0, 0);
    cairo_paint(s_cr);
    cairo_destroy(s_cr);

    cairo_surface_flush(shadow_surf);
    guchar *data = cairo_image_surface_get_data(shadow_surf);
    int stride = cairo_image_surface_get_stride(shadow_surf);
    for (int y = 0; y < sh; y++) {
        guchar *row = data + y * stride;
        for (int x = 0; x < sw; x++) {
            guchar *px = row + x * 4;
            double a = px[3] / 255.0 * shadow.color.a;
            px[0] = (guchar)(shadow.color.b * a * 255.0 + 0.5);
            px[1] = (guchar)(shadow.color.g * a * 255.0 + 0.5);
            px[2] = (guchar)(shadow.color.r * a * 255.0 + 0.5);
            px[3] = (guchar)(a * 255.0 + 0.5);
        }
    }
    if (radius > 0)
        box_blur_argb(data, stride, sw, sh, radius);
    cairo_surface_mark_dirty(shadow_surf);
    if (pad_out) *pad_out = pad;
    return shadow_surf;
}

/* Paints filter drop-shadow() layers for an image box beneath its content. */
static void
paint_texture_drop_shadows(cairo_t *cr, cairo_surface_t *surf, const ns_box *b,
                           double sx, double sy, double ox, double oy,
                           const char *filter_kw)
{
    const ns_style *st = b ? b->style : NULL;
    rgba current = rgba_of(st ? st->values[NS_CSS_COLOR] : NULL, 0, 0, 0, 1);
    image_drop_shadow shadows[4];
    int n = parse_filter_drop_shadows(filter_kw, current, shadows,
                                      G_N_ELEMENTS(shadows));
    if (n <= 0) return;
    int cw = MAX(1, (int)ceil(b->content_width));
    int ch = MAX(1, (int)ceil(b->content_height));
    for (int i = 0; i < n; i++) {
        int pad = 0;
        cairo_surface_t *shadow =
            drop_shadow_surface(surf, cw, ch, ox, oy, sx, sy, shadows[i], &pad);
        if (!shadow) continue;
        cairo_save(cr);
        cairo_set_source_surface(cr, shadow,
                                 b->x + b->margin.left + b->border.left +
                                     b->padding.left + shadows[i].x - pad,
                                 b->y + b->margin.top + b->border.top +
                                     b->padding.top + shadows[i].y - pad);
        cairo_paint(cr);
        cairo_restore(cr);
        cairo_surface_destroy(shadow);
    }
}

/* Applies CSS filter color functions in order to premultiplied ARGB data; returns the max blur(). */
static double
apply_filter_color_ops(guchar *data, int stride, int w, int h,
                       const char *filter)
{
    if (!filter || !*filter) return 0;
    typedef struct { int op; double amount; } fop;
    fop ops[16];
    int n_ops = 0;
    double blur_radius = 0;
    const char *q = filter;
    while (*q && n_ops < 16) {
        int op = 0;
        const char *name = NULL;
        const char *body = NULL;
        gsize nlen = 0;
        const char *next = filter_function_next(q, &name, &nlen, &body, NULL);
        if (!next) break;
        double amt = parse_filter_amount(body, NULL);
        q = next;
        if (filter_name_is(name, nlen, "grayscale")) op = 1;
        else if (filter_name_is(name, nlen, "sepia")) op = 2;
        else if (filter_name_is(name, nlen, "invert")) op = 3;
        else if (filter_name_is(name, nlen, "brightness")) op = 4;
        else if (filter_name_is(name, nlen, "contrast")) op = 5;
        else if (filter_name_is(name, nlen, "saturate")) op = 6;
        else if (filter_name_is(name, nlen, "blur")) {
            if (amt >= 0 && amt > blur_radius) blur_radius = amt;
        }
        if (op && amt >= 0) {
            ops[n_ops].op = op;
            ops[n_ops].amount = amt;
            n_ops++;
        }
    }
    if (n_ops == 0) return blur_radius;
    for (int y = 0; y < h; y++) {
        guchar *row = data + y * stride;
        for (int x = 0; x < w; x++) {
            guchar *px = row + x * 4;
            double a = px[3] / 255.0;
            double b = px[0] / 255.0;
            double g = px[1] / 255.0;
            double r = px[2] / 255.0;
            if (a > 0.0001) { r /= a; g /= a; b /= a; }
            for (int oi = 0; oi < n_ops; oi++) {
                double t = ops[oi].amount;
                switch (ops[oi].op) {
                case 1: {
                    double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                    r = r * (1 - t) + lum * t;
                    g = g * (1 - t) + lum * t;
                    b = b * (1 - t) + lum * t;
                    break;
                }
                case 2: {
                    double sr = r * 0.393 + g * 0.769 + b * 0.189;
                    double sg = r * 0.349 + g * 0.686 + b * 0.168;
                    double sb = r * 0.272 + g * 0.534 + b * 0.131;
                    r = r * (1 - t) + sr * t;
                    g = g * (1 - t) + sg * t;
                    b = b * (1 - t) + sb * t;
                    break;
                }
                case 3: {
                    r = r * (1 - t) + (1 - r) * t;
                    g = g * (1 - t) + (1 - g) * t;
                    b = b * (1 - t) + (1 - b) * t;
                    break;
                }
                case 4: r *= t; g *= t; b *= t; break;
                case 5:
                    r = (r - 0.5) * t + 0.5;
                    g = (g - 0.5) * t + 0.5;
                    b = (b - 0.5) * t + 0.5;
                    break;
                case 6: {
                    double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                    r = lum + (r - lum) * t;
                    g = lum + (g - lum) * t;
                    b = lum + (b - lum) * t;
                    break;
                }
                }
            }
            if (r < 0) r = 0;
            if (r > 1) r = 1;
            if (g < 0) g = 0;
            if (g > 1) g = 1;
            if (b < 0) b = 0;
            if (b > 1) b = 1;
            px[0] = (guchar)(b * a * 255.0 + 0.5);
            px[1] = (guchar)(g * a * 255.0 + 0.5);
            px[2] = (guchar)(r * a * 255.0 + 0.5);
        }
    }
    return blur_radius;
}

/* Applies CSS filter color functions in order and a max blur to premultiplied ARGB data. */
static void
apply_image_filter(guchar *data, int stride, int w, int h, const char *filter)
{
    double blur_radius = apply_filter_color_ops(data, stride, w, h, filter);
    if (blur_radius > 0) {
        int r = (int)(blur_radius + 0.5);
        if (r > 512) r = 512;
        box_blur_argb(data, stride, w, h, r);
    }
}

/* Approximates a Gaussian blur of standard deviation sigma pixels with three box blurs. */
static void
gaussian_blur_argb(guchar *data, int stride, int w, int h, double sigma)
{
    if (!(sigma >= 0.5)) return;
    if (sigma > 512.0) sigma = 512.0;
    int wl = (int)floor(sqrt(4.0 * sigma * sigma + 1.0));
    if (wl % 2 == 0) wl--;
    int wu = wl + 2;
    int m = (int)lround((12.0 * sigma * sigma - 3.0 * wl * wl - 12.0 * wl - 9.0) /
                        (-4.0 * wl - 4.0));
    for (int i = 0; i < 3; i++)
        box_blur_argb(data, stride, w, h, ((i < m ? wl : wu) - 1) / 2);
}

/* Returns the largest blur() standard deviation in a filter list, in CSS px. */
static double
filter_blur_sigma_px(const char *filter)
{
    double sigma = 0;
    const char *p = filter;
    while (p && *p) {
        const char *name = NULL;
        const char *body = NULL;
        const char *body_end = NULL;
        gsize nlen = 0;
        const char *next =
            filter_function_next(p, &name, &nlen, &body, &body_end);
        if (!next) break;
        if (filter_name_is(name, nlen, "blur")) {
            char *arg = g_strndup(body, (gsize)(body_end - body));
            double px = 0;
            if (parse_filter_length_px(g_strstrip(arg), &px) && px > sigma)
                sigma = px;
            g_free(arg);
        }
        p = next;
    }
    return MIN(sigma, 512.0);
}

/* Returns the largest blur() standard deviation of a style's filter, in CSS px. */
double
ns_paint_filter_blur_px(const ns_style *style)
{
    const ns_css_value *v = style ? style->values[NS_CSS_FILTER] : NULL;
    if (!v || v->kind != NS_CSS_V_KEYWORD || !v->u.keyword) return 0;
    return filter_blur_sigma_px(v->u.keyword);
}

/* Clips to the border box's basic clip-path shape; TRUE if clipped. */
static gboolean
apply_box_clip_path(cairo_t *cr, const ns_box *b)
{
    gboolean clipped = FALSE;
    double x, y, w, h;
    ns_box_border_rect(b, &x, &y, &w, &h);
    if (isnan(x) || isnan(y) || isnan(w) || isnan(h)) return FALSE;
    const ns_style *st = b->style;
    if (!st || !st->values[NS_CSS_CLIP_PATH]) return clipped;
    if (st->values[NS_CSS_CLIP_PATH]->kind != NS_CSS_V_KEYWORD) return clipped;
    const char *cp = st->values[NS_CSS_CLIP_PATH]->u.keyword;
    if (!cp || !*cp || strcmp(cp, "none") == 0) return clipped;
    double cx = x + w / 2.0;
    double cy = y + h / 2.0;
    if (g_ascii_strncasecmp(cp, "circle", 6) == 0) {
        double r = (w < h ? w : h) / 2.0;
        const char *paren = strchr(cp, '(');
        if (paren) {
            paren++;
            while (*paren == ' ' || *paren == '\t') paren++;
            if (*paren && *paren != ')') {
                char *endp = NULL;
                double rv = g_ascii_strtod(paren, &endp);
                if (endp && endp != paren && rv > 0)
                    r = (*endp == '%') ? rv / 100.0 * hypot(w, h) / G_SQRT2 : rv;
            }
        }
        cairo_new_sub_path(cr);
        cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
        cairo_clip(cr);
        clipped = TRUE;
    } else if (g_ascii_strncasecmp(cp, "ellipse", 7) == 0) {
        cairo_save(cr);
        cairo_translate(cr, cx, cy);
        cairo_scale(cr, w / 2.0, h / 2.0);
        cairo_arc(cr, 0, 0, 1.0, 0, 2 * G_PI);
        cairo_restore(cr);
        cairo_clip(cr);
        clipped = TRUE;
    } else if (g_ascii_strncasecmp(cp, "polygon", 7) == 0) {
        const char *paren = strchr(cp, '(');
        if (!paren) return clipped;
        paren++;
        const char *end = strrchr(paren, ')');
        if (!end) return clipped;
        char *body = g_strndup(paren, (gsize)(end - paren));
        gchar **verts = g_strsplit(body, ",", -1);
        gboolean first = TRUE;
        cairo_new_sub_path(cr);
        for (int i = 0; verts[i]; i++) {
            char *coords = g_strstrip(verts[i]);
            if (!*coords) continue;
            char *endp1 = NULL;
            double xv = g_ascii_strtod(coords, &endp1);
            if (!endp1 || endp1 == coords) continue;
            gboolean xpct = (*endp1 == '%');
            if (xpct) endp1++;
            while (*endp1 == ' ' || *endp1 == '\t') endp1++;
            char *endp2 = NULL;
            double yv = g_ascii_strtod(endp1, &endp2);
            if (!endp2 || endp2 == endp1) continue;
            gboolean ypct = (*endp2 == '%');
            double px = xpct ? x + xv / 100.0 * w : x + xv;
            double py = ypct ? y + yv / 100.0 * h : y + yv;
            if (first) { cairo_move_to(cr, px, py); first = FALSE; }
            else       cairo_line_to(cr, px, py);
        }
        g_strfreev(verts);
        g_free(body);
        if (!first) {
            cairo_close_path(cr);
            cairo_clip(cr);
            clipped = TRUE;
        }
    } else if (g_ascii_strncasecmp(cp, "inset", 5) == 0) {
        const char *paren = strchr(cp, '(');
        if (paren) {
            paren++;
            double pad = 0;
            char *endp = NULL;
            double pv = g_ascii_strtod(paren, &endp);
            if (endp && endp != paren) {
                pad = (*endp == '%') ? pv / 100.0 * ((w < h ? w : h)) : pv;
                cairo_rectangle(cr, x + pad, y + pad,
                                w - 2 * pad, h - 2 * pad);
                cairo_clip(cr);
                clipped = TRUE;
            }
        }
    }
    return clipped;
}

/* Clips replaced content to the inner corner radii and the clip-path shape. */
static void
apply_box_content_clip(cairo_t *cr, const ns_box *b)
{
    double x, y, w, h;
    ns_box_border_rect(b, &x, &y, &w, &h);
    if (isnan(x) || isnan(y) || isnan(w) || isnan(h)) return;
    double top = b->border.top + b->padding.top;
    double right = b->border.right + b->padding.right;
    double bottom = b->border.bottom + b->padding.bottom;
    double left = b->border.left + b->padding.left;
    corner_radii radii = corner_radii_shrink(box_border_radii(b, w, h),
                                             top, right, bottom, left);
    if (!corner_radii_zero(radii)) {
        rounded_rect_path(cr, x + left, y + top, b->content_width,
                          b->content_height, radii);
        cairo_clip(cr);
    }
    apply_box_clip_path(cr, b);
}

typedef struct {
    cairo_surface_t *plain;
    char            *filter;
    cairo_surface_t *filtered;
} texture_surfaces;

static void
texture_surfaces_free(gpointer data)
{
    texture_surfaces *ts = data;
    if (ts->plain) cairo_surface_destroy(ts->plain);
    if (ts->filtered) cairo_surface_destroy(ts->filtered);
    g_free(ts->filter);
    g_free(ts);
}

/* Downloads a texture into a new ARGB surface, optionally applying a CSS filter. */
static cairo_surface_t *
texture_surface_create(ns_texture *tex, int iw, int ih, const char *filter_kw)
{
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                       iw, ih);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    guchar *dst = cairo_image_surface_get_data(surf);
    int dst_stride = cairo_image_surface_get_stride(surf);
    ns_texture_download(tex, dst, (gsize)dst_stride);
    if (filter_kw)
        apply_image_filter(dst, dst_stride, iw, ih, filter_kw);
    cairo_surface_mark_dirty(surf);
    return surf;
}

/* Returns the texture's cached plain or filtered surface (one filter cached); borrowed. */
static cairo_surface_t *
texture_surface_cached(ns_texture *tex, const char *filter_kw)
{
    int iw = ns_texture_get_width(tex);
    int ih = ns_texture_get_height(tex);
    if (iw <= 0 || ih <= 0) return NULL;
    texture_surfaces *ts = ns_texture_get_user_data(tex);
    if (!ts) {
        ts = g_new0(texture_surfaces, 1);
        ns_texture_set_user_data(tex, ts, texture_surfaces_free);
    }
    if (!filter_kw) {
        if (!ts->plain) ts->plain = texture_surface_create(tex, iw, ih, NULL);
        return ts->plain;
    }
    if (ts->filtered && g_strcmp0(ts->filter, filter_kw) == 0)
        return ts->filtered;
    cairo_surface_t *surf = texture_surface_create(tex, iw, ih, filter_kw);
    if (!surf) return NULL;
    if (ts->filtered) cairo_surface_destroy(ts->filtered);
    g_free(ts->filter);
    ts->filtered = surf;
    ts->filter = g_strdup(filter_kw);
    return surf;
}

/* Resolves object-position along one axis; centers by default. */
static double
object_position_offset(const ns_style *st, ns_css_prop prop,
                       double box_size, double object_size)
{
    double delta = box_size - object_size;
    const ns_css_value *v = st ? st->values[prop] : NULL;
    if (v && v->kind == NS_CSS_V_LENGTH) {
        if (v->u.length.unit == NS_CSS_UNIT_PERCENT)
            return delta * v->u.length.v / 100.0;
        return bg_size_px(v->u.length.v, v->u.length.unit, box_size);
    }
    return delta * 0.5;
}

/* Computes scale and offset for replaced content per object-fit and object-position. */
static void
object_fit_scale(const ns_box *b, int iw, int ih, double *out_sx,
                 double *out_sy, double *out_ox, double *out_oy)
{
    const ns_style *st = b->style;
    double cw = b->content_width, ch = b->content_height;
    double sx = cw / iw, sy = ch / ih;
    const char *fit = (st && st->values[NS_CSS_OBJECT_FIT] &&
                       st->values[NS_CSS_OBJECT_FIT]->kind == NS_CSS_V_KEYWORD)
                      ? st->values[NS_CSS_OBJECT_FIT]->u.keyword : NULL;
    double ox = 0, oy = 0;
    if (fit && strcmp(fit, "fill") != 0) {
        double s;
        if (strcmp(fit, "contain") == 0)         s = MIN(sx, sy);
        else if (strcmp(fit, "cover") == 0)      s = MAX(sx, sy);
        else if (strcmp(fit, "none") == 0)       s = 1.0;
        else if (strcmp(fit, "scale-down") == 0) s = MIN(1.0, MIN(sx, sy));
        else                                     s = -1;
        if (s > 0) {
            sx = sy = s;
            ox = object_position_offset(st, NS_CSS_OBJECT_POSITION_X,
                                        cw, iw * s);
            oy = object_position_offset(st, NS_CSS_OBJECT_POSITION_Y,
                                        ch, ih * s);
        }
    }
    *out_sx = sx;
    *out_sy = sy;
    *out_ox = ox;
    *out_oy = oy;
}

/* Punches a hole and records an MSE video layer rect for compositor overlay; TRUE if used. */
static gboolean
paint_video_layer(cairo_t *cr, const ns_box *b, const ns_image *img)
{
    if (!g_paint_video_layers || !img->video ||
        !ns_video_stream_is_mse(img->video))
        return FALSE;
    ns_video_layer *layer = ns_video_stream_layer(img->video);
    int iw = ns_texture_get_width(img->texture);
    int ih = ns_texture_get_height(img->texture);
    cairo_matrix_t m;
    cairo_get_matrix(cr, &m);
    const ns_style *st = b->style;
    gboolean direct = cairo_get_group_target(cr) == cairo_get_target(cr) &&
                      g_paint_filter_depth == 0 &&
                      m.xy == 0 && m.yx == 0 && m.xx > 0 && m.yy > 0 &&
                      !(st && st->values[NS_CSS_FILTER]);
    if (!direct || iw <= 0 || ih <= 0 ||
        b->content_width <= 0 || b->content_height <= 0) {
        ns_video_layer_set_composited(layer, FALSE);
        return FALSE;
    }
    double sx, sy, ox, oy;
    object_fit_scale(b, iw, ih, &sx, &sy, &ox, &oy);
    double cx = b->x + b->margin.left + b->border.left + b->padding.left;
    double cy = b->y + b->margin.top  + b->border.top  + b->padding.top;
    double x0 = cx + ox, y0 = cy + oy;
    double x1 = x0 + iw * sx, y1 = y0 + ih * sy;
    apply_box_content_clip(cr, b);
    cairo_rectangle(cr, cx, cy, b->content_width, b->content_height);
    cairo_clip(cr);
    cairo_rectangle(cr, x0, y0, x1 - x0, y1 - y0);
    cairo_clip(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_user_to_device(cr, &x0, &y0);
    cairo_user_to_device(cr, &x1, &y1);
    ns_video_layer_rect rect = {
        ns_video_layer_ref(layer), x0, y0, x1 - x0, y1 - y0,
    };
    g_array_append_val(g_paint_video_layers, rect);
    ns_video_layer_set_composited(layer, TRUE);
    return TRUE;
}

/* Paints an image texture into the content box with object-fit, filters and clipping. */
static gboolean
paint_texture(cairo_t *cr, const ns_box *b, ns_texture *tex)
{
    int iw = ns_texture_get_width(tex);
    int ih = ns_texture_get_height(tex);
    if (iw <= 0 || ih <= 0) return FALSE;
    if (b->content_width <= 0 || b->content_height <= 0) return FALSE;
    const ns_style *st = b->style;
    const char *filter_kw = NULL;
    if (st && st->values[NS_CSS_FILTER] &&
        st->values[NS_CSS_FILTER]->kind == NS_CSS_V_KEYWORD &&
        st->values[NS_CSS_FILTER]->u.keyword) {
        filter_kw = st->values[NS_CSS_FILTER]->u.keyword;
    }
    const char *surface_filter =
        filter_has_bitmap_effect(filter_kw) ? filter_kw : NULL;
    cairo_surface_t *surf = texture_surface_cached(tex, surface_filter);
    if (!surf) return FALSE;
    double cw = b->content_width, ch = b->content_height;
    double sx, sy, ox, oy;
    object_fit_scale(b, iw, ih, &sx, &sy, &ox, &oy);
    double cx = b->x + b->margin.left + b->border.left + b->padding.left;
    double cy = b->y + b->margin.top  + b->border.top  + b->padding.top;
    paint_texture_drop_shadows(cr, surf, b, sx, sy, ox, oy, filter_kw);
    apply_box_content_clip(cr, b);
    cairo_rectangle(cr, cx, cy, cw, ch);
    cairo_clip(cr);
    cairo_translate(cr, cx + ox, cy + oy);
    cairo_scale(cr, sx, sy);
    cairo_set_source_surface(cr, surf, 0, 0);
    const ns_css_value *ir = st ? st->values[NS_CSS_IMAGE_RENDERING] : NULL;
    if (ir && ir->kind == NS_CSS_V_KEYWORD && ir->u.keyword &&
        (strcmp(ir->u.keyword, "pixelated") == 0 ||
         strcmp(ir->u.keyword, "crisp-edges") == 0))
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    return TRUE;
}

/* Draws the broken-image placeholder: white box with border and red cross. */
static void
paint_failed_image(cairo_t *cr, const ns_box *b)
{
    double w = b->content_width;
    double h = b->content_height;
    if (w <= 0 || h <= 0) return;
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_rectangle(cr, b->x, b->y, w, h);
    cairo_fill_preserve(cr);
    cairo_set_source_rgb(cr, 0.78, 0.78, 0.78);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    double s = MIN(10.0, MIN(w, h) - 2.0);
    if (s < 4.0) return;
    double x = b->x + 3.0;
    double y = b->y + 3.0;
    if (x + s > b->x + w) x = b->x + MAX(0.0, w - s - 1.0);
    if (y + s > b->y + h) y = b->y + MAX(0.0, h - s - 1.0);
    cairo_set_source_rgb(cr, 0.82, 0.0, 0.0);
    cairo_set_line_width(cr, 2.0);
    cairo_move_to(cr, x, y);
    cairo_line_to(cr, x + s, y + s);
    cairo_move_to(cr, x + s, y);
    cairo_line_to(cr, x, y + s);
    cairo_stroke(cr);
}

/* Renders an inline SVG element into its content box. */
static void
paint_svg(cairo_t *cr, const ns_box *b)
{
    if (!b->dom) return;
    double w = b->content_width;
    double h = b->content_height;
    if (w <= 0 || h <= 0) return;
    double x = b->x + b->margin.left + b->border.left + b->padding.left;
    double y = b->y + b->margin.top  + b->border.top  + b->padding.top;
    cairo_save(cr);
    cairo_translate(cr, x, y);
    ns_svg_render_node(cr, b->dom, w, h, b->svg_styles, b->style);
    cairo_restore(cr);
}

/* Paints a MathML element at its content origin using the box's font size and color. */
static void
paint_math(cairo_t *cr, const ns_box *b)
{
    if (!b->dom) return;
    const ns_style *s = b->style;
    double fpx = length_or(s ? s->values[NS_CSS_FONT_SIZE] : NULL, 16);
    double r = 0, g = 0, bl = 0, a = 1;
    const ns_css_value *col = s ? s->values[NS_CSS_COLOR] : NULL;
    if (col && col->kind == NS_CSS_V_COLOR) {
        r = col->u.color.r / 255.0;
        g = col->u.color.g / 255.0;
        bl = col->u.color.b / 255.0;
        a = col->u.color.a / 255.0;
    }
    double ox = b->x + b->margin.left + b->border.left + b->padding.left;
    double oy = b->y + b->margin.top + b->border.top + b->padding.top;
    ns_math_paint(cr, b->dom, ox, oy, fpx, r, g, bl, a);
}

/* Paints an img: loaded texture, broken placeholder, or grey placeholder with alt text. */
static void
paint_image(cairo_t *cr, const ns_box *b)
{
    if (ns_node_is_tag(b->dom, NS_TAG_CANVAS)) return;
    const ns_image *img = NULL;
    if (b->dom && g_paint_js)
        img = ns_js_image_for_node(g_paint_js, b->dom);
    if (!img && b->media)
        img = b->media->image;
    cairo_save(cr);
    if (img && img->loaded && img->texture) {
        paint_texture(cr, b, img->texture);
    } else if (img && img->failed) {
        if (b->content_width > 24 || b->content_height > 24)
            paint_failed_image(cr, b);
    } else {
        if (b->content_width <= 24 && b->content_height <= 24) {
            cairo_restore(cr);
            return;
        }
        const ns_style *s = b->style;
        rgba bg = rgba_anim(b, NS_CSS_ANIM_TARGET_BG_COLOR,
                            s ? s->values[NS_CSS_BACKGROUND_COLOR] : NULL,
                            0, 0, 0, 0);
        gboolean has_bg = bg.a > 0;
        double cx = b->x + b->margin.left + b->border.left + b->padding.left;
        double cy = b->y + b->margin.top  + b->border.top  + b->padding.top;
        if (!has_bg) {
            cairo_set_source_rgb(cr, 0.92, 0.92, 0.92);
            cairo_rectangle(cr, cx, cy, b->content_width, b->content_height);
            cairo_fill_preserve(cr);
            cairo_set_source_rgb(cr, 0.6, 0.6, 0.6);
            cairo_set_line_width(cr, 1);
            cairo_stroke(cr);
        }
        const char *alt = b->dom ? ns_element_get_attr(b->dom, "alt") : NULL;
        if (alt && *alt && b->content_width > 24 && b->content_height > 16) {
            NsPangoLayout *layout = paint_create_layout();
            ns_pango_layout_set_text(layout, alt, -1);
            ns_pango_layout_set_width(layout,
                (int)((b->content_width - 8) * NS_PANGO_SCALE));
            ns_pango_layout_set_ellipsize(layout, NS_PANGO_ELLIPSIZE_END);
            int pw, ph;
            ns_pango_layout_get_pixel_size(layout, &pw, &ph);
            cairo_set_source_rgb(cr, 0.3, 0.3, 0.3);
            cairo_move_to(cr, cx + 4, cy + (b->content_height - ph) / 2);
            ns_pango_cairo_show_layout(cr, layout);
            g_object_unref(layout);
        }
    }
    cairo_restore(cr);
}

/* Formats seconds as m:ss or h:mm:ss, or "--:--" when unknown. */
static void
paint_media_time(char *buf, gsize len, double seconds)
{
    if (!(seconds >= 0.0) || isinf(seconds)) {
        g_strlcpy(buf, "--:--", len);
        return;
    }
    int t = (int)(seconds + 0.5);
    if (t >= 3600)
        g_snprintf(buf, len, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else
        g_snprintf(buf, len, "%d:%02d", t / 60, t % 60);
}

/* Media duration, falling back to the data-durationhint attribute; NAN if unknown. */
static double
paint_media_duration(const ns_box *b, const ns_media_controls_state *st)
{
    if (st->duration > 0.0 && !isinf(st->duration)) return st->duration;
    const char *hint = ns_element_get_attr(b->dom, "data-durationhint");
    if (!hint || !*hint) return NAN;
    char *end = NULL;
    double d = g_ascii_strtod(hint, &end);
    return end != hint && d > 0.0 ? d : NAN;
}

/* Draws a play triangle when paused, otherwise a pause glyph. */
static void
paint_media_play_icon(cairo_t *cr, double cx, double cy, double r,
                      gboolean paused)
{
    if (paused) {
        cairo_move_to(cr, cx - r * 0.55, cy - r * 0.75);
        cairo_line_to(cr, cx + r * 0.80, cy);
        cairo_line_to(cr, cx - r * 0.55, cy + r * 0.75);
        cairo_close_path(cr);
        cairo_fill(cr);
        return;
    }
    cairo_rectangle(cr, cx - r * 0.65, cy - r * 0.70, r * 0.45, r * 1.40);
    cairo_rectangle(cr, cx + r * 0.20, cy - r * 0.70, r * 0.45, r * 1.40);
    cairo_fill(cr);
}

/* Draws a speaker glyph with sound waves, or a cross when muted. */
static void
paint_media_mute_icon(cairo_t *cr, double cx, double cy, double r,
                      gboolean muted)
{
    cairo_move_to(cr, cx - r * 0.85, cy - r * 0.30);
    cairo_line_to(cr, cx - r * 0.45, cy - r * 0.30);
    cairo_line_to(cr, cx + r * 0.05, cy - r * 0.75);
    cairo_line_to(cr, cx + r * 0.05, cy + r * 0.75);
    cairo_line_to(cr, cx - r * 0.45, cy + r * 0.30);
    cairo_line_to(cr, cx - r * 0.85, cy + r * 0.30);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_set_line_width(cr, 1.5);
    if (muted) {
        cairo_move_to(cr, cx + r * 0.35, cy - r * 0.35);
        cairo_line_to(cr, cx + r * 0.95, cy + r * 0.35);
        cairo_move_to(cr, cx + r * 0.95, cy - r * 0.35);
        cairo_line_to(cr, cx + r * 0.35, cy + r * 0.35);
        cairo_stroke(cr);
        return;
    }
    cairo_arc(cr, cx + r * 0.05, cy, r * 0.55, -G_PI / 4, G_PI / 4);
    cairo_stroke(cr);
    cairo_arc(cr, cx + r * 0.05, cy, r * 0.90, -G_PI / 4, G_PI / 4);
    cairo_stroke(cr);
}

/* Paints native media controls: play, seek bar, time and mute, overlaid or standalone. */
static void
paint_media_controls(cairo_t *cr, const ns_box *b, gboolean overlay)
{
    if (!b->dom) return;
    double cx = b->x + b->margin.left + b->border.left + b->padding.left;
    double cy = b->y + b->margin.top + b->border.top + b->padding.top;
    ns_media_controls_rect r;
    if (!ns_media_controls_layout(b->dom, cx, cy, b->content_width,
                                  b->content_height, &r))
        return;
    ns_media_controls_state st;
    ns_media_controls_get(g_paint_js, b->dom, &st);
    double duration = paint_media_duration(b, &st);
    double fg_r = overlay ? 1.0 : 0.20, fg_g = overlay ? 1.0 : 0.23,
           fg_b = overlay ? 1.0 : 0.26;

    cairo_save(cr);
    if (overlay) {
        cairo_rectangle(cr, r.x, r.y, r.w, r.h);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.55);
        cairo_fill(cr);
    } else {
        corner_radii radii = {{4, 4, 4, 4}, {4, 4, 4, 4}};
        rounded_rect_path(cr, r.x, r.y, r.w, r.h, radii);
        cairo_set_source_rgb(cr, 0.96, 0.97, 0.98);
        cairo_fill_preserve(cr);
        cairo_set_source_rgb(cr, 0.55, 0.58, 0.62);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    }

    double mid = r.y + r.h / 2.0;
    double icon = MIN(r.h * 0.30, 9.0);
    cairo_set_source_rgb(cr, fg_r, fg_g, fg_b);
    paint_media_play_icon(cr, r.play_x + r.play_w / 2.0, mid, icon, st.paused);

    double frac = duration > 0.0 ? CLAMP(st.position / duration, 0.0, 1.0)
                                 : 0.0;
    double knob = r.seek_x0 + (r.seek_x1 - r.seek_x0) * frac;
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_source_rgba(cr, fg_r, fg_g, fg_b, 0.35);
    cairo_move_to(cr, r.seek_x0, mid);
    cairo_line_to(cr, r.seek_x1, mid);
    cairo_stroke(cr);
    cairo_set_source_rgb(cr, fg_r, fg_g, fg_b);
    if (knob > r.seek_x0) {
        cairo_move_to(cr, r.seek_x0, mid);
        cairo_line_to(cr, knob, mid);
        cairo_stroke(cr);
    }
    cairo_arc(cr, knob, mid, 5.0, 0, 2 * G_PI);
    cairo_fill(cr);

    if (r.time_w > 0.0) {
        char cur[24], total[24], text[56];
        paint_media_time(cur, sizeof cur, st.position);
        paint_media_time(total, sizeof total, duration);
        g_snprintf(text, sizeof text, "%s / %s", cur, total);
        NsPangoLayout *layout = paint_create_layout();
        NsPangoFontDescription *fd =
            ns_pango_font_description_from_string("sans 9");
        ns_pango_layout_set_font_description(layout, fd);
        ns_pango_layout_set_text(layout, text, -1);
        int tw = 0, th = 0;
        ns_pango_layout_get_pixel_size(layout, &tw, &th);
        cairo_move_to(cr, r.time_x + (r.time_w - tw) / 2.0, mid - th / 2.0);
        ns_pango_cairo_show_layout(cr, layout);
        ns_pango_font_description_free(fd);
        g_object_unref(layout);
    }

    cairo_set_source_rgba(cr, fg_r, fg_g, fg_b, st.audible ? 1.0 : 0.35);
    paint_media_mute_icon(cr, r.mute_x + r.mute_w / 2.0, mid, icon,
                          st.muted || !st.audible);
    cairo_restore(cr);
}

/* Paints a video frame (or overlay layer), a dark placeholder, and the controls. */
static void
paint_video(cairo_t *cr, const ns_box *b)
{
    const ns_image *decoded = b->media ? b->media->video : NULL;
    if (decoded && decoded->loaded && decoded->texture) {
        cairo_save(cr);
        if (!paint_video_layer(cr, b, decoded))
            paint_texture(cr, b, decoded->texture);
        cairo_restore(cr);
        paint_media_controls(cr, b, TRUE);
        return;
    }
    if (b->media && b->media->video_audio_src && !b->media->video_src) {
        paint_media_controls(cr, b, FALSE);
        return;
    }
    ns_image *bgimg = b->media ? b->media->bg_image : NULL;
    gboolean bg_painted = bgimg && bgimg->loaded && bgimg->texture;
    if (!bg_painted && b->media && b->media->bg_layer_images) {
        for (guint li = 0; li < b->media->bg_layer_images->len; li++) {
            ns_image *limg = g_ptr_array_index(b->media->bg_layer_images, li);
            if (limg && limg->loaded && limg->texture) {
                bg_painted = TRUE;
                break;
            }
        }
    }
    if (!bg_painted) {
        gboolean ambient = b->dom &&
            ns_element_get_attr(b->dom, "autoplay") &&
            ns_element_get_attr(b->dom, "muted") &&
            !ns_element_get_attr(b->dom, "controls");
        if (!ambient) {
            cairo_save(cr);
            cairo_set_source_rgb(cr, 0.10, 0.10, 0.10);
            cairo_rectangle(cr, b->x, b->y,
                            b->content_width, b->content_height);
            cairo_fill(cr);
            cairo_restore(cr);
        }
    }
    paint_media_controls(cr, b, TRUE);
}

/* Formats n as a Roman numeral for 1..3999, falling back to decimal outside that range. */
static void
roman_numeral(int n, gboolean upper, char *out, gsize sz)
{
    static const int vals[]  = {1000,900,500,400,100,90,50,40,10,9,5,4,1};
    static const char *upr[] = {"M","CM","D","CD","C","XC","L","XL","X","IX","V","IV","I"};
    static const char *lwr[] = {"m","cm","d","cd","c","xc","l","xl","x","ix","v","iv","i"};
    GString *s = g_string_new(NULL);
    if (n < 1 || n > 3999) {
        g_snprintf(out, sz, "%d", n);
        g_string_free(s, TRUE);
        return;
    }
    for (int i = 0; i < (int)(sizeof vals / sizeof vals[0]); i++) {
        while (n >= vals[i]) {
            g_string_append(s, upper ? upr[i] : lwr[i]);
            n -= vals[i];
        }
    }
    g_strlcpy(out, s->str, sz);
    g_string_free(s, TRUE);
}

/* Formats n as bijective base-26 letters (a..z, aa..) for alpha list markers. */
static void
alpha_label(int n, gboolean upper, char *out, gsize sz)
{
    if (sz == 0) return;
    if (n < 1) { g_snprintf(out, sz, "%d", n); return; }
    char buf[16];
    int p = 0;
    while (n > 0 && p < (int)sizeof buf - 1) {
        n--;
        buf[p++] = (char)((upper ? 'A' : 'a') + (n % 26));
        n /= 26;
    }
    buf[p] = '\0';
    int len = p < (int)sz - 1 ? p : (int)sz - 1;
    for (int i = 0; i < len; i++) out[i] = buf[p - 1 - i];
    out[len] = '\0';
}

/* Returns the canonical name if list-style-type is a supported ordered kind, else NULL. */
static const char *
ordered_marker_kind(const char *style_kw)
{
    static const char *const kinds[] = {
        "decimal",
        "decimal-leading-zero",
        "upper-alpha", "lower-alpha",
        "upper-latin", "lower-latin",
        "upper-roman", "lower-roman",
        "lower-greek",
    };
    if (!style_kw) return NULL;
    for (size_t i = 0; i < G_N_ELEMENTS(kinds); i++)
        if (strcmp(style_kw, kinds[i]) == 0) return kinds[i];
    return NULL;
}

/* TRUE if the item uses a numbered marker: any non-bullet style, or default under <ol>. */
static gboolean
marker_is_ordered(const ns_node *li, const char *style_kw)
{
    if (!style_kw)
        return li->parent && ns_node_is_tag(li->parent, NS_TAG_OL);
    return strcmp(style_kw, "disc") != 0 && strcmp(style_kw, "circle") != 0 &&
           strcmp(style_kw, "square") != 0 && strcmp(style_kw, "none") != 0 &&
           strncmp(style_kw, "disclosure-", 11) != 0;
}

/* Maps an <ol type> attribute (A, a, I, i) to a list-style kind; decimal otherwise. */
static const char *
ordered_kind_from_type_attr(const char *type_attr)
{
    if (!type_attr || !*type_attr) return NULL;
    switch (type_attr[0]) {
    case 'A': return "upper-alpha";
    case 'a': return "lower-alpha";
    case 'I': return "upper-roman";
    case 'i': return "lower-roman";
    default:  return "decimal";
    }
}

static void format_ordered_label(const char *kind, int n,
                                 char *out, gsize out_sz);

/* Counts <li> element children of a list. */
static int
list_item_count(const ns_node *parent)
{
    int total = 0;
    for (const ns_node *p = parent ? parent->first_child : NULL;
         p; p = p->next_sibling) {
        if (ns_node_is_tag(p, NS_TAG_LI)) total++;
    }
    return total;
}

static GHashTable *g_list_ordinals;
static GHashTable *g_list_next_ordinal;
static int         g_list_ordinal_scope;

/* Opens a (nestable) scope that caches list item ordinals during a paint pass. */
void
ns_paint_list_ordinals_begin(void)
{
    if (g_list_ordinal_scope++ > 0) return;
    g_list_ordinals = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_list_next_ordinal = g_hash_table_new(g_direct_hash, g_direct_equal);
}

/* Closes an ordinal cache scope, freeing the caches when the outermost one ends. */
void
ns_paint_list_ordinals_end(void)
{
    if (g_list_ordinal_scope == 0 || --g_list_ordinal_scope > 0) return;
    g_clear_pointer(&g_list_ordinals, g_hash_table_destroy);
    g_clear_pointer(&g_list_next_ordinal, g_hash_table_destroy);
}

/* Numbers <li> children honoring start, reversed and value; fills cache if no target. */
static int
list_item_number_children(const ns_node *parent, const ns_node *target)
{
    const char *start_attr = ns_element_get_attr(parent, "start");
    int start = start_attr
        ? ns_parse_int(start_attr, 1, -1000000, 1000000)
        : 1;
    gboolean reversed = ns_element_get_attr(parent, "reversed") != NULL;
    int current = reversed && !start_attr ? list_item_count(parent) : start;
    for (const ns_node *p = parent->first_child; p; p = p->next_sibling) {
        if (!ns_node_is_tag(p, NS_TAG_LI)) continue;
        const char *val = ns_element_get_attr(p, "value");
        int ordinal = val ? ns_parse_int(val, current, -1000000, 1000000)
                          : current;
        if (p == target) return ordinal;
        if (!target)
            g_hash_table_insert(g_list_ordinals, (gpointer)p,
                                GINT_TO_POINTER(ordinal));
        current = ordinal + (reversed ? -1 : 1);
    }
    return current;
}

/* Ordinal of an <li> from the per-pass cache, numbering its list on first use. */
static int
list_item_ordinal_cached(const ns_node *li, const ns_node *parent)
{
    gpointer next;
    if (!g_hash_table_lookup_extended(g_list_next_ordinal, parent, NULL,
                                      &next)) {
        next = GINT_TO_POINTER(list_item_number_children(parent, NULL));
        g_hash_table_insert(g_list_next_ordinal, (gpointer)parent, next);
    }
    gpointer ordinal;
    if (g_hash_table_lookup_extended(g_list_ordinals, li, NULL, &ordinal))
        return GPOINTER_TO_INT(ordinal);
    return GPOINTER_TO_INT(next);
}

/* Ordinal of an <li> within its list, using the paint-pass cache when active. */
static int
list_item_ordinal(const ns_node *li)
{
    const ns_node *parent = li ? li->parent : NULL;
    if (!parent || !parent->name) return 1;
    if (g_list_ordinals) return list_item_ordinal_cached(li, parent);
    return list_item_number_children(parent, li);
}

/* Marker counter style: explicit ordered style, else the parent <ol type>, else style_kw. */
static const char *
marker_default_kind(const ns_node *li, const char *style_kw)
{
    if (style_kw && ordered_marker_kind(style_kw)) return style_kw;
    const ns_node *parent = li ? li->parent : NULL;
    if (parent && ns_node_is_tag(parent, NS_TAG_OL))
        return ordered_kind_from_type_attr(ns_element_get_attr(parent, "type"));
    return style_kw;
}

/* Appends a CSS string body to out with escapes resolved. */
static void
marker_append_escaped_string(GString *out, const char *start, gsize len)
{
    char *raw = g_strndup(start, len);
    for (const char *r = raw; *r; )
        ns_css_append_unescaped(out, &r);
    g_free(raw);
}

/* Expands counter(list-item[, style]) for an <li>; other counters expand to "". */
static char *
marker_counter_text(const char *body, const ns_node *li, const char *style_kw)
{
    const char *p = body;
    while (*p && g_ascii_isspace(*p)) p++;
    const char *name_s = p;
    while (*p && *p != ',' && *p != ')' && !g_ascii_isspace(*p)) p++;
    if ((gsize)(p - name_s) != 9 ||
        g_ascii_strncasecmp(name_s, "list-item", 9) != 0)
        return g_strdup("");
    while (*p && g_ascii_isspace(*p)) p++;
    char *style = NULL;
    if (*p == ',') {
        p++;
        while (*p && g_ascii_isspace(*p)) p++;
        const char *style_s = p;
        while (*p && *p != ')' && !g_ascii_isspace(*p)) p++;
        if (p != style_s) style = g_ascii_strdown(style_s, p - style_s);
    }
    char buf[32];
    format_ordered_label(style ? style : marker_default_kind(li, style_kw),
                         list_item_ordinal(li), buf, sizeof buf);
    g_free(style);
    return g_strdup(buf);
}

/* Expands ::marker content strings, attr() and counter() into text; caller frees. */
static char *
marker_resolve_content_text(const char *raw, const ns_node *li,
                            const char *style_kw)
{
    gboolean has_func = strchr(raw, '(') != NULL;
    gboolean has_string = strchr(raw, '"') || strchr(raw, '\'');
    if (!has_func && !has_string) return g_strdup(raw);
    GString *out = g_string_new(NULL);
    const char *p = raw;
    while (*p) {
        while (*p && g_ascii_isspace(*p)) p++;
        if (!*p) break;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            const char *start = p;
            while (*p && *p != q) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                p++;
            }
            marker_append_escaped_string(out, start, p - start);
            if (*p == q) p++;
        } else if (g_str_has_prefix(p, "attr(")) {
            p += 5;
            while (*p && g_ascii_isspace(*p)) p++;
            const char *start = p;
            while (*p && *p != ')' && *p != ',' && !g_ascii_isspace(*p)) p++;
            if (li && p != start) {
                char *attr_name = g_strndup(start, p - start);
                const char *val = ns_attr_name_is_internal(attr_name)
                    ? NULL : ns_element_get_attr(li, attr_name);
                if (val) g_string_append(out, val);
                g_free(attr_name);
            }
            while (*p && *p != ')') p++;
            if (*p == ')') p++;
        } else if (g_str_has_prefix(p, "counter(")) {
            p += 8;
            const char *body_s = p;
            int depth = 1;
            while (*p && depth > 0) {
                if (*p == '(') depth++;
                else if (*p == ')') { depth--; if (depth == 0) break; }
                p++;
            }
            char *body = g_strndup(body_s, p - body_s);
            if (*p == ')') p++;
            char *sub = marker_counter_text(body, li, style_kw);
            if (sub) g_string_append(out, sub);
            g_free(sub);
            g_free(body);
        } else {
            const char *start = p;
            while (*p && !g_ascii_isspace(*p) && *p != '"' && *p != '\'') p++;
            g_string_append_len(out, start, p - start);
        }
    }
    return g_string_free(out, FALSE);
}

/* Text from ::marker content, or NULL; sets suppress_default for none/display:none. */
static char *
marker_custom_text(const ns_node *li, const ns_style *li_style,
                   const char *style_kw, gboolean *suppress_default)
{
    if (suppress_default) *suppress_default = FALSE;
    const ns_style *ms = li_style ? li_style->marker : NULL;
    if (!ms) return NULL;
    if (ns_display_is_none(ns_css_display_of(ms))) {
        if (suppress_default) *suppress_default = TRUE;
        return NULL;
    }
    const ns_css_value *cv = ms->values[NS_CSS_CONTENT];
    if (!cv || cv->kind != NS_CSS_V_KEYWORD || !cv->u.keyword) return NULL;
    const char *raw = cv->u.keyword;
    if (strcmp(raw, "normal") == 0) return NULL;
    if (strcmp(raw, "none") == 0) {
        if (suppress_default) *suppress_default = TRUE;
        return NULL;
    }
    if (strcmp(raw, "open-quote") == 0) return g_strdup("\xe2\x80\x9c");
    if (strcmp(raw, "close-quote") == 0) return g_strdup("\xe2\x80\x9d");
    if (strcmp(raw, "no-open-quote") == 0 ||
        strcmp(raw, "no-close-quote") == 0) {
        if (suppress_default) *suppress_default = TRUE;
        return NULL;
    }
    return marker_resolve_content_text(raw, li, style_kw);
}

/* Draws a marker label right-aligned before the edge (left-aligned after it in RTL). */
static void
paint_marker_label(cairo_t *cr, const char *label, double edge_x,
                   gboolean rtl, double baseline_y, double font_size)
{
    if (!label || !*label) return;
    cairo_set_font_size(cr, font_size);
    cairo_text_extents_t ext;
    cairo_text_extents(cr, label, &ext);
    double x = rtl ? edge_x + font_size * 0.35 - ext.x_bearing
                   : edge_x - font_size * 0.35 - ext.width - ext.x_bearing;
    cairo_move_to(cr, x, baseline_y);
    cairo_show_text(cr, label);
}

/* Formats n with lower-greek letters in bijective base 24. */
static void
greek_label(int n, char *out, gsize out_sz)
{
    static const gunichar greek[24] = {
        0x3B1, 0x3B2, 0x3B3, 0x3B4, 0x3B5, 0x3B6, 0x3B7, 0x3B8,
        0x3B9, 0x3BA, 0x3BB, 0x3BC, 0x3BD, 0x3BE, 0x3BF, 0x3C0,
        0x3C1, 0x3C3, 0x3C4, 0x3C5, 0x3C6, 0x3C7, 0x3C8, 0x3C9,
    };
    if (n < 1) { g_snprintf(out, out_sz, "%d", n); return; }
    gunichar buf[16];
    int len = 0, v = n;
    while (v > 0 && len < 16) { v--; buf[len++] = greek[v % 24]; v /= 24; }
    GString *s = g_string_new(NULL);
    for (int i = len - 1; i >= 0; i--)
        g_string_append_unichar(s, buf[i]);
    g_strlcpy(out, s->str, out_sz);
    g_string_free(s, TRUE);
}

/* Formats an ordinal in the given list-style kind (greek, alpha, roman, decimal...). */
static void
format_ordered_label(const char *kind, int n, char *out, gsize out_sz)
{
    if (kind) {
        if (strcmp(kind, "lower-greek") == 0) {
            greek_label(n, out, out_sz); return;
        }
        if (strcmp(kind, "upper-alpha") == 0 || strcmp(kind, "upper-latin") == 0) {
            alpha_label(n, TRUE, out, out_sz); return;
        }
        if (strcmp(kind, "lower-alpha") == 0 || strcmp(kind, "lower-latin") == 0) {
            alpha_label(n, FALSE, out, out_sz); return;
        }
        if (strcmp(kind, "upper-roman") == 0) {
            roman_numeral(n, TRUE, out, out_sz); return;
        }
        if (strcmp(kind, "lower-roman") == 0) {
            roman_numeral(n, FALSE, out, out_sz); return;
        }
        if (strcmp(kind, "decimal-leading-zero") == 0) {
            g_snprintf(out, out_sz, "%02d", n); return;
        }
    }
    g_snprintf(out, out_sz, "%d", n);
}

/* TRUE if the element is a list item by display (or is an <li> with no display). */
static gboolean
li_generates_marker(const ns_node *li, const ns_style *li_style)
{
    if (!li || li->kind != NS_NODE_ELEMENT || !li->name) return FALSE;
    if (!li->parent || !li->parent->name) return FALSE;
    const ns_css_value *d = li_style ? li_style->values[NS_CSS_DISPLAY] : NULL;
    if (!d || d->kind != NS_CSS_V_KEYWORD || !d->u.keyword)
        return ns_node_is_tag(li, NS_TAG_LI);
    return strstr(d->u.keyword, "list-item") != NULL;
}

/* Returns the UTF-8 triangle for disclosure-open/closed (direction-aware), else NULL. */
static const char *
disclosure_glyph(const char *style_kw, gboolean rtl)
{
    if (!style_kw || strncmp(style_kw, "disclosure-", 11) != 0) return NULL;
    if (strcmp(style_kw + 11, "open") == 0) return "\xe2\x96\xbe";
    return rtl ? "\xe2\x97\x82" : "\xe2\x96\xb8";
}

/* TRUE if list-style-position is inside. */
gboolean
ns_paint_li_is_inside(const ns_style *li_style)
{
    if (!li_style) return FALSE;
    const ns_css_value *v = li_style->values[NS_CSS_LIST_STYLE_POSITION];
    return v && v->kind == NS_CSS_V_KEYWORD && v->u.keyword &&
           strcmp(v->u.keyword, "inside") == 0;
}

/* Formats an inside marker's text (custom, ordinal with ". ", or bullet glyph). */
gboolean
ns_paint_li_marker_text(const ns_node *li, const ns_style *li_style,
                        char *out, gsize out_sz)
{
    if (!li_generates_marker(li, li_style)) return FALSE;
    if (out_sz < 8) return FALSE;
    const ns_css_value *lst = li_style
        ? li_style->values[NS_CSS_LIST_STYLE_TYPE] : NULL;
    const char *style_kw = NULL;
    if (lst && lst->kind == NS_CSS_V_KEYWORD) style_kw = lst->u.keyword;
    gboolean suppress_default = FALSE;
    char *custom = marker_custom_text(li, li_style, style_kw,
                                      &suppress_default);
    if (custom || suppress_default) {
        g_strlcpy(out, custom ? custom : "", out_sz);
        g_free(custom);
        return TRUE;
    }
    if (style_kw && strcmp(style_kw, "none") == 0) {
        out[0] = '\0';
        return TRUE;
    }
    if (marker_is_ordered(li, style_kw)) {
        int n = list_item_ordinal(li);
        const char *kind = marker_default_kind(li, style_kw);
        char buf[32];
        format_ordered_label(kind, n, buf, sizeof buf);
        g_snprintf(out, out_sz, "%s. ", buf);
        return TRUE;
    }
    const char *glyph = disclosure_glyph(style_kw,
        li_style && keyword_is(li_style->values[NS_CSS_DIRECTION], "rtl"));
    if (!glyph && style_kw && strcmp(style_kw, "square") == 0)
        glyph = "\xe2\x96\xaa";
    else if (!glyph && style_kw && strcmp(style_kw, "circle") == 0)
        glyph = "\xe2\x97\x8b";
    else if (!glyph)
        glyph = "\xe2\x80\xa2";
    g_snprintf(out, out_sz, "%s ", glyph);
    return TRUE;
}

/* Paints an outside list marker: image, custom content, ordinal, disclosure or bullet. */
static void
paint_marker(cairo_t *cr, const ns_box *b)
{
    const ns_style *s = b->style;
    if (!li_generates_marker(b->dom, s)) return;
    if (ns_paint_li_is_inside(s)) return;
    const ns_css_value *lst = s ? s->values[NS_CSS_LIST_STYLE_TYPE] : NULL;
    const char *style_kw = NULL;
    if (lst && lst->kind == NS_CSS_V_KEYWORD) style_kw = lst->u.keyword;

    gboolean suppress_default = FALSE;
    char *custom = marker_custom_text(b->dom, s, style_kw,
                                      &suppress_default);
    if (suppress_default) {
        g_free(custom);
        return;
    }
    ns_image *marker_img = NULL;
    if (!custom && b->media && b->media->marker_image &&
        s && s->values[NS_CSS_LIST_STYLE_IMAGE] &&
        s->values[NS_CSS_LIST_STYLE_IMAGE]->kind == NS_CSS_V_URL) {
        ns_image *mi = b->media->marker_image;
        if (mi->loaded && mi->texture &&
            ns_texture_get_width(mi->texture) > 0 &&
            ns_texture_get_height(mi->texture) > 0)
            marker_img = mi;
    }
    if (style_kw && strcmp(style_kw, "none") == 0 && !custom && !marker_img)
        return;

    const ns_style *ms = s ? s->marker : NULL;

    double font_size = length_or(s ? s->values[NS_CSS_FONT_SIZE] : NULL, 16);
    if (ms && ms->values[NS_CSS_FONT_SIZE])
        font_size = length_or(ms->values[NS_CSS_FONT_SIZE], font_size);
    double cy = b->y + b->margin.top + b->padding.top + font_size * 0.7;
    gboolean rtl = s && keyword_is(s->values[NS_CSS_DIRECTION], "rtl");
    double content_x = b->x + b->margin.left + b->padding.left;
    double edge_x = rtl ? content_x + b->content_width : content_x;
    double cx = rtl ? edge_x + font_size * 0.8 : edge_x - font_size * 0.8;

    if (marker_img) {
        int iw = ns_texture_get_width(marker_img->texture);
        int ih = ns_texture_get_height(marker_img->texture);
        double dw = iw, dh = ih;
        double cap = font_size;
        if (dh > cap) { dw *= cap / dh; dh = cap; }
        cairo_surface_t *surf = texture_surface_cached(marker_img->texture,
                                                       NULL);
        if (surf) {
            double dx = rtl ? edge_x + font_size * 0.35
                            : edge_x - font_size * 0.35 - dw;
            double dy = cy - dh + font_size * 0.15;
            cairo_save(cr);
            cairo_translate(cr, dx, dy);
            cairo_scale(cr, dw / iw, dh / ih);
            cairo_set_source_surface(cr, surf, 0, 0);
            cairo_paint(cr);
            cairo_restore(cr);
            return;
        }
    }
    const ns_css_value *cval = (ms && ms->values[NS_CSS_COLOR])
        ? ms->values[NS_CSS_COLOR]
        : (s ? s->values[NS_CSS_COLOR] : NULL);
    rgba color = rgba_of(cval, 0.1, 0.1, 0.1, 1);
    set_source_rgba(cr, color);

    if (custom) {
        paint_marker_label(cr, custom, edge_x, rtl, cy, font_size);
        g_free(custom);
    } else if (marker_is_ordered(b->dom, style_kw)) {
        int n = list_item_ordinal(b->dom);
        const char *kind = marker_default_kind(b->dom, style_kw);
        char buf[32];
        format_ordered_label(kind, n, buf, sizeof buf);
        char with_dot[40];
        g_snprintf(with_dot, sizeof with_dot, "%s.", buf);
        paint_marker_label(cr, with_dot, edge_x, rtl, cy, font_size);
    } else if (disclosure_glyph(style_kw, rtl)) {
        gboolean open = strcmp(style_kw, "disclosure-open") == 0;
        double sz = font_size * 0.3;
        double ty = cy - font_size * 0.32;
        double dir = rtl ? -1 : 1;
        cairo_new_path(cr);
        if (open) {
            cairo_move_to(cr, cx - sz, ty - sz * 0.5);
            cairo_line_to(cr, cx + sz, ty - sz * 0.5);
            cairo_line_to(cr, cx, ty + sz * 0.7);
        } else {
            cairo_move_to(cr, cx - dir * sz * 0.5, ty - sz);
            cairo_line_to(cr, cx - dir * sz * 0.5, ty + sz);
            cairo_line_to(cr, cx + dir * sz * 0.7, ty);
        }
        cairo_close_path(cr);
        cairo_fill(cr);
    } else if (style_kw && strcmp(style_kw, "square") == 0) {
        double sz = font_size * 0.32;
        cairo_new_path(cr);
        cairo_rectangle(cr, cx - sz/2, cy - font_size * 0.32 - sz/2, sz, sz);
        cairo_fill(cr);
    } else if (style_kw && strcmp(style_kw, "circle") == 0) {
        cairo_new_sub_path(cr);
        cairo_arc(cr, cx, cy - font_size * 0.32, font_size * 0.18, 0, 2 * G_PI);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    } else {
        cairo_new_sub_path(cr);
        cairo_arc(cr, cx, cy - font_size * 0.32, font_size * 0.18, 0, 2 * G_PI);
        cairo_fill(cr);
    }
}

/* TRUE if content-visibility is hidden: the box's whole subtree is skipped. */
static gboolean
box_content_hidden(const ns_box *b)
{
    const ns_style *s = b ? b->style : NULL;
    const ns_css_value *cv = s ? s->values[NS_CSS_CONTENT_VISIBILITY] : NULL;
    return cv && cv->kind == NS_CSS_V_KEYWORD && cv->u.keyword &&
           strcmp(cv->u.keyword, "hidden") == 0;
}

/* TRUE if the box itself is not painted: visibility is hidden or collapse,
 * or content-visibility is hidden.  A box without a style of its own (an
 * anonymous box) takes its visibility from its nearest styled ancestor. */
static gboolean
box_is_hidden(const ns_box *b)
{
    if (box_content_hidden(b)) return TRUE;
    for (; b; b = b->parent) {
        const ns_style *s = b->style;
        if (!s) continue;
        const ns_css_value *v = s->values[NS_CSS_VISIBILITY];
        return v && v->kind == NS_CSS_V_KEYWORD && v->u.keyword &&
               (strcmp(v->u.keyword, "hidden") == 0 ||
                strcmp(v->u.keyword, "collapse") == 0);
    }
    return FALSE;
}

/* Whether some descendant is painted although this box is not: visibility
 * is inherited, and a descendant may set it back to visible (CSS 2 11.2). */
static gboolean
box_has_visible_descendant(const ns_box *b, int depth)
{
    if (depth >= 512) return TRUE;
    for (const ns_box *c = b->first_child; c; c = c->next_sibling) {
        if (box_content_hidden(c)) continue;
        if (!box_is_hidden(c) || box_has_visible_descendant(c, depth + 1))
            return TRUE;
    }
    for (guint i = 0; b->inline_atomics && i < b->inline_atomics->len; i++) {
        const ns_box *ab = g_array_index(b->inline_atomics,
                                         ns_inline_atomic, i).box;
        if (!ab || box_content_hidden(ab)) continue;
        if (!box_is_hidden(ab) || box_has_visible_descendant(ab, depth + 1))
            return TRUE;
    }
    return FALSE;
}

/* TRUE if neither the box nor anything below it is painted. */
static gboolean
box_hides_subtree(const ns_box *b)
{
    if (box_content_hidden(b)) return TRUE;
    return box_is_hidden(b) && !box_has_visible_descendant(b, 0);
}

/* Effective opacity from a running animation or the style, clamped to 0..1. */
static double
box_opacity(const ns_box *b)
{
    if (b && g_paint_anim) {
        double anim_o;
        if (ns_anim_get_opacity(g_paint_anim, b->dom, &anim_o)) {
            if (anim_o < 0) anim_o = 0;
            if (anim_o > 1) anim_o = 1;
            return anim_o;
        }
    }
    const ns_style *s = b ? b->style : NULL;
    if (!s) return 1.0;
    const ns_css_value *v = s->values[NS_CSS_OPACITY];
    if (!v) return 1.0;
    if (v->kind == NS_CSS_V_LENGTH) {
        double o = v->u.length.v;
        if (o < 0) o = 0;
        if (o > 1) o = 1;
        return o;
    }
    return 1.0;
}

/* TRUE if position is relative, absolute, fixed or sticky. */
static gboolean
box_is_positioned(const ns_box *b)
{
    const ns_style *s = b ? b->style : NULL;
    if (!s) return FALSE;
    const ns_css_value *v = s->values[NS_CSS_POSITION];
    if (!v || v->kind != NS_CSS_V_KEYWORD || !v->u.keyword) return FALSE;
    const char *kw = v->u.keyword;
    return strcmp(kw, "relative") == 0 || strcmp(kw, "absolute") == 0 ||
           strcmp(kw, "fixed") == 0    || strcmp(kw, "sticky") == 0;
}

/* TRUE if the legacy clip rect on an absolute/fixed box has zero area. */
static gboolean
box_clip_hides(const ns_box *b)
{
    const ns_style *s = b ? b->style : NULL;
    if (!s) return FALSE;
    const ns_css_value *cv = s->values[NS_CSS_CLIP];
    if (!cv || cv->kind != NS_CSS_V_RECT) return FALSE;
    const ns_css_value *pv = s->values[NS_CSS_POSITION];
    if (!pv || pv->kind != NS_CSS_V_KEYWORD || !pv->u.keyword) return FALSE;
    if (strcmp(pv->u.keyword, "absolute") != 0 &&
        strcmp(pv->u.keyword, "fixed") != 0) return FALSE;
    double bw = ns_box_border_width(b);
    double bh = ns_box_border_height(b);
    double top    = cv->u.rect.is_auto[0] ? 0  : cv->u.rect.v[0];
    double right  = cv->u.rect.is_auto[1] ? bw : cv->u.rect.v[1];
    double bottom = cv->u.rect.is_auto[2] ? bh : cv->u.rect.v[2];
    double left   = cv->u.rect.is_auto[3] ? 0  : cv->u.rect.v[3];
    return (right - left) <= 0 || (bottom - top) <= 0;
}

/* Integer z-index of the box, 0 for auto. */
static int
box_z_index(const ns_box *b)
{
    const ns_style *s = b ? b->style : NULL;
    if (!s) return 0;
    const ns_css_value *v = s->values[NS_CSS_Z_INDEX];
    if (!v || v->kind != NS_CSS_V_LENGTH) return 0;
    return (int)v->u.length.v;
}

typedef struct paint_entry {
    const ns_box *box;
    int key;
    guint order;
} paint_entry;

/* Orders paint entries by layer key, then document order. */
static int
paint_entry_cmp(const void *a, const void *b)
{
    const paint_entry *pa = a;
    const paint_entry *pb = b;
    if (pa->key != pb->key) return pa->key < pb->key ? -1 : 1;
    if (pa->order != pb->order) return pa->order < pb->order ? -1 : 1;
    return 0;
}

static gboolean
box_has_z_index(const ns_box *b)
{
    const ns_css_value *v = b && b->style ? b->style->values[NS_CSS_Z_INDEX] : NULL;
    return v && v->kind == NS_CSS_V_LENGTH;
}

/* TRUE if the box's parent is a flex or grid container. */
static gboolean
box_is_flex_or_grid_item(const ns_box *b)
{
    const ns_style *ps = b && b->parent ? b->parent->style : NULL;
    if (!ps) return FALSE;
    ns_display d = ns_css_display_of(ps);
    return ns_display_is_flex_container(d) || ns_display_is_grid_container(d);
}

/* TRUE if z-index applies: positioned boxes, or flex/grid items with z-index. */
static gboolean
box_is_z_ordered(const ns_box *b)
{
    return box_is_positioned(b) ||
           (box_has_z_index(b) && box_is_flex_or_grid_item(b));
}

static gboolean
box_is_float(const ns_box *b)
{
    const ns_css_value *v = b && b->style ? b->style->values[NS_CSS_FLOAT] : NULL;
    return v && v->kind == NS_CSS_V_KEYWORD && v->u.keyword &&
           (strcmp(v->u.keyword, "left") == 0 ||
            strcmp(v->u.keyword, "right") == 0);
}

/* Stacking sort key: z-index*2 for z-ordered boxes, 1 for floats, 0 otherwise. */
static int
box_paint_key(const ns_box *b)
{
    if (box_is_z_ordered(b)) return box_z_index(b) * 2;
    return box_is_float(b) ? 1 : 0;
}

/* TRUE if the box paints in the positioned layer (z-ordered, z-index >= 0). */
static gboolean
box_defers_to_positioned_layer(const ns_box *b)
{
    return box_is_z_ordered(b) && box_z_index(b) >= 0;
}

/* Compares two nodes in document order via their ancestor chains; 0 if unknown. */
static int
dom_tree_order_cmp(const ns_node *a, const ns_node *b)
{
    if (!a || !b || a == b) return 0;
    const ns_node *pa[128], *pb[128];
    int na = 0, nb = 0;
    for (const ns_node *n = a; n && na < 128; n = n->parent) pa[na++] = n;
    for (const ns_node *n = b; n && nb < 128; n = n->parent) pb[nb++] = n;
    if (na >= 128 || nb >= 128) return 0;
    int ia = na - 1, ib = nb - 1;
    while (ia >= 0 && ib >= 0 && pa[ia] == pb[ib]) { ia--; ib--; }
    if (ia < 0) return -1;
    if (ib < 0) return 1;
    if (pa[ia]->parent != pb[ib]->parent) return 0;
    for (const ns_node *s = pa[ia]->next_sibling; s; s = s->next_sibling)
        if (s == pb[ib]) return -1;
    return 1;
}

/* TRUE if the box has a transform, making it a containing block for fixed descendants. */
static gboolean
box_contains_fixed(const ns_box *b)
{
    return b && ns_style_has_transform(b->style);
}

/* TRUE if clip's overflow clip applies to abs/fixed descendant d per containing blocks. */
static gboolean
overflow_clip_contains(const ns_box *clip, const ns_box *d)
{
    const ns_style *s = d->style;
    const ns_css_value *v = s ? s->values[NS_CSS_POSITION] : NULL;
    const char *kw = v && v->kind == NS_CSS_V_KEYWORD ? v->u.keyword : NULL;
    gboolean fixed = kw && strcmp(kw, "fixed") == 0;
    if (!fixed && !(kw && strcmp(kw, "absolute") == 0)) return TRUE;
    for (const ns_box *p = d->parent; p; p = p->parent) {
        if (p == clip)
            return box_contains_fixed(p) || (!fixed && box_is_positioned(p));
        if (box_contains_fixed(p) || (!fixed && box_is_positioned(p)))
            return TRUE;
    }
    return FALSE;
}

typedef struct deferred_capture {
    const ns_box *box;
    double dev_x, dev_y;
    guint seq;
} deferred_capture;

static guint g_paint_capture_seq;

/* Orders deferred positioned boxes by z-index, document order, then capture sequence. */
static int
deferred_capture_cmp(const deferred_capture *a, const deferred_capture *b)
{
    int za = box_z_index(a->box), zb = box_z_index(b->box);
    if (za != zb) return za < zb ? -1 : 1;
    if (!a->box || !b->box) return (a->box != NULL) - (b->box != NULL);
    int c = dom_tree_order_cmp(a->box->dom, b->box->dom);
    if (c) return c;
    return a->seq < b->seq ? -1 : a->seq > b->seq ? 1 : 0;
}

static gint
deferred_capture_sort(gconstpointer va, gconstpointer vb)
{
    return deferred_capture_cmp(*(const deferred_capture *const *)va,
                                *(const deferred_capture *const *)vb);
}

/* Binary-inserts a capture into the sorted queue at or after index from. */
static void
deferred_queue_insert(GPtrArray *queue, guint from, deferred_capture *cap)
{
    guint lo = from, hi = queue->len;
    while (lo < hi) {
        guint mid = lo + (hi - lo) / 2;
        if (deferred_capture_cmp(g_ptr_array_index(queue, mid), cap) <= 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    g_ptr_array_insert(queue, (gint)lo, cap);
}

/* Paints deferred positioned boxes in z-order at their captured device offsets. */
static void
paint_flush_deferred(cairo_t *cr, GPtrArray *list, const char *highlight)
{
    if (!list || list->len == 0) return;
    GPtrArray *queue = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < list->len; i++)
        g_ptr_array_add(queue, g_memdup2(g_ptr_array_index(list, i),
                                         sizeof(deferred_capture)));
    g_ptr_array_sort(queue, deferred_capture_sort);
    const ns_box *saved_flush = g_paint_flush_box;
    for (guint i = 0; i < queue->len; i++) {
        const deferred_capture *cap = g_ptr_array_index(queue, i);
        double cur_x = 0, cur_y = 0;
        cairo_user_to_device(cr, &cur_x, &cur_y);
        double dx = cap->dev_x - cur_x;
        double dy = cap->dev_y - cur_y;
        if (isnan(dx) || isnan(dy)) dx = dy = 0;
        cairo_save(cr);
        if (dx != 0 || dy != 0) cairo_translate(cr, dx, dy);
        g_paint_flush_box = cap->box;
        if (g_dbg_paint_x >= 0 && cap->box->dom) {
            double gx0, gy0, gx1, gy1;
            cairo_clip_extents(cr, &gx0, &gy0, &gx1, &gy1);
            g_printerr("[flush-one] <%s#%s y=%.0f h=%.0f> d=%.0f,%.0f "
                       "clip=%.0f,%.0f..%.0f,%.0f\n",
                       cap->box->dom->name ? cap->box->dom->name : "?",
                       ns_element_get_attr(cap->box->dom, "id")
                           ? ns_element_get_attr(cap->box->dom, "id")
                           : "",
                       cap->box->y, cap->box->content_height,
                       dx, dy, gx0, gy0, gx1, gy1);
        }
        GPtrArray *saved_list = g_paint_deferred_list;
        g_paint_deferred_list = NULL;
        g_paint_defer_depth++;
        paint_walk(cr, cap->box, highlight);
        GPtrArray *fresh = g_paint_deferred_list;
        g_paint_deferred_list = saved_list;
        g_paint_defer_depth--;
        cairo_restore(cr);
        if (fresh) {
            while (fresh->len > 0)
                deferred_queue_insert(queue, i + 1,
                                      g_ptr_array_steal_index(fresh, 0));
            g_ptr_array_free(fresh, TRUE);
        }
    }
    g_paint_flush_box = saved_flush;
    g_ptr_array_free(queue, TRUE);
}

static double g_paint_anchor_dx, g_paint_anchor_dy;

/* Restores cairo state and the saved anchor-positioning offsets. */
static void
paint_anchor_leave(cairo_t *cr, double saved_dx, double saved_dy)
{
    cairo_restore(cr);
    g_paint_anchor_dx = saved_dx;
    g_paint_anchor_dy = saved_dy;
}

/* Paint offset for fixed (viewport origin) or sticky positioning against the viewport. */
static void
compute_sticky_offset(const ns_box *b, cairo_t *cr,
                      double *out_dx, double *out_dy)
{
    *out_dx = 0;
    *out_dy = 0;
    if (!b || !b->style) return;
    if (ns_box_is_fixed(b)) {
        if (g_paint_have_viewport) {
            *out_dx = g_paint_vp_x0;
            *out_dy = g_paint_vp_y0;
        }
        return;
    }
    if (!keyword_is(b->style->values[NS_CSS_POSITION], "sticky")) return;
    double clip_x1, clip_y1, clip_x2, clip_y2;
    paint_viewport_user_extents(cr, &clip_x1, &clip_y1, &clip_x2, &clip_y2);
    ns_box_sticky_offset(b, clip_x1, clip_y1, clip_x2, clip_y2,
                         out_dx, out_dy);
}

/* Maps mix-blend-mode to the corresponding cairo operator; OVER by default. */
static cairo_operator_t
blend_mode_operator(const ns_style *s)
{
    if (!s || !s->values[NS_CSS_MIX_BLEND_MODE]) return CAIRO_OPERATOR_OVER;
    const ns_css_value *v = s->values[NS_CSS_MIX_BLEND_MODE];
    if (v->kind != NS_CSS_V_KEYWORD || !v->u.keyword) return CAIRO_OPERATOR_OVER;
    const char *k = v->u.keyword;
    if (strcmp(k, "multiply")    == 0) return CAIRO_OPERATOR_MULTIPLY;
    if (strcmp(k, "screen")      == 0) return CAIRO_OPERATOR_SCREEN;
    if (strcmp(k, "overlay")     == 0) return CAIRO_OPERATOR_OVERLAY;
    if (strcmp(k, "darken")      == 0) return CAIRO_OPERATOR_DARKEN;
    if (strcmp(k, "lighten")     == 0) return CAIRO_OPERATOR_LIGHTEN;
    if (strcmp(k, "color-dodge") == 0) return CAIRO_OPERATOR_COLOR_DODGE;
    if (strcmp(k, "color-burn")  == 0) return CAIRO_OPERATOR_COLOR_BURN;
    if (strcmp(k, "hard-light")  == 0) return CAIRO_OPERATOR_HARD_LIGHT;
    if (strcmp(k, "soft-light")  == 0) return CAIRO_OPERATOR_SOFT_LIGHT;
    if (strcmp(k, "difference")  == 0) return CAIRO_OPERATOR_DIFFERENCE;
    if (strcmp(k, "exclusion")   == 0) return CAIRO_OPERATOR_EXCLUSION;
    if (strcmp(k, "hue")         == 0) return CAIRO_OPERATOR_HSL_HUE;
    if (strcmp(k, "saturation")  == 0) return CAIRO_OPERATOR_HSL_SATURATION;
    if (strcmp(k, "color")       == 0) return CAIRO_OPERATOR_HSL_COLOR;
    if (strcmp(k, "luminosity")  == 0) return CAIRO_OPERATOR_HSL_LUMINOSITY;
    return CAIRO_OPERATOR_OVER;
}

static const ns_box *g_paint_skip_box;
static gboolean g_paint_have_clip;
static double g_paint_clip_y0, g_paint_clip_y1;
static double g_paint_cull_margin = 400.0;

/* Builds a linear or radial cairo pattern for a mask gradient; NULL for conic. */
static cairo_pattern_t *
mask_gradient_pattern(const ns_css_gradient *gr,
                      double bx, double by, double bw, double bh)
{
    if (!gr || gr->conic || gr->n_stops < 1) return NULL;
    double cx = bx + gr->center_x * bw + gr->center_x_px;
    double cy = by + gr->center_y * bh + gr->center_y_px;
    double dxh = 0, dyh = 0, r_outer = 1, r_outer_y = 1, line_len;
    if (gr->radial) {
        ns_css_gradient_radii(gr, bw, bh, cx - bx, cy - by, &r_outer, &r_outer_y);
        line_len = r_outer;
    } else {
        double rad = ns_css_gradient_angle(gr, bw, bh) * G_PI / 180.0;
        double dx = sin(rad), dy = -cos(rad);
        double half = (fabs(dx) * bw + fabs(dy) * bh) / 2.0;
        dxh = dx * half; dyh = dy * half;
        line_len = 2.0 * half;
    }
    if (line_len <= 0) line_len = 1;
    double frac[NS_CSS_GRADIENT_STOPS_MAX];
    for (int i = 0; i < gr->n_stops; i++)
        frac[i] = gr->stops[i].pos + gr->stops[i].pos_px / line_len;
    double start, period;
    paint_gradient_repeat_window(gr, frac, &start, &period);
    cairo_pattern_t *pat;
    if (gr->radial) {
        pat = cairo_pattern_create_radial(0, 0, start, 0, 0, start + period);
        cairo_matrix_t m;
        cairo_matrix_init_scale(&m, 1.0 / r_outer, 1.0 / r_outer_y);
        cairo_matrix_translate(&m, -cx, -cy);
        cairo_pattern_set_matrix(pat, &m);
    } else {
        double x0 = cx - dxh, y0 = cy - dyh;
        pat = cairo_pattern_create_linear(
            x0 + 2.0 * dxh * start, y0 + 2.0 * dyh * start,
            x0 + 2.0 * dxh * (start + period),
            y0 + 2.0 * dyh * (start + period));
    }
    paint_gradient_add_stops(pat, gr, frac, period);
    if (gr->repeating) cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
    return pat;
}

/* Caches clip and viewport extents for culling and resets anchor offsets for a paint pass. */
static void
paint_cache_clip(cairo_t *cr)
{
    double x0, x1;
    cairo_clip_extents(cr, &x0, &g_paint_clip_y0, &x1, &g_paint_clip_y1);
    double vx0 = x0, vy0 = g_paint_clip_y0, vx1 = x1, vy1 = g_paint_clip_y1;
    if (g_paint_have_device_vp)
        paint_viewport_user_extents(cr, &vx0, &vy0, &vx1, &vy1);
    g_paint_have_clip = TRUE;
    g_paint_vp_x0 = vx0;
    g_paint_vp_y0 = vy0;
    g_paint_have_viewport = isfinite(vx0) && isfinite(vy0) &&
                            (vx0 != 0 || vy0 != 0);
    g_paint_anchor_dx = 0;
    g_paint_anchor_dy = 0;
}

static const ns_box *g_paint_tex_root;

typedef struct ns_quad3 {
    const ns_box *box;
    ns_mat4 m;
    double bx, by, bw, bh;
    double depth;
    guint seq;
    gboolean own_only;
} ns_quad3;

typedef struct quad_tex_entry {
    cairo_surface_t *surf;
    int tw, th;
} quad_tex_entry;

static GHashTable *g_paint_3d_tex;

static void
quad_tex_entry_free(gpointer p)
{
    quad_tex_entry *e = p;
    cairo_surface_destroy(e->surf);
    g_free(e);
}

/* TRUE if the box has a filter other than none. */
static gboolean
box_has_filter(const ns_box *b)
{
    const ns_css_value *filter = b->style ? b->style->values[NS_CSS_FILTER] : NULL;
    return filter && !ns_css_keyword_is(filter, "none");
}

/* TRUE if a childless box draws nothing outside its border box (no shadow/filter/outline). */
static gboolean
box_ink_within_border_box(const ns_box *b)
{
    if (b->first_child) return FALSE;
    const ns_style *s = b->style;
    if (!s) return TRUE;
    const ns_css_value *shadow = s->values[NS_CSS_BOX_SHADOW];
    if (shadow && shadow->kind == NS_CSS_V_SHADOW && shadow->u.shadow.n > 0)
        return FALSE;
    if (box_has_filter(b)) return FALSE;
    const ns_css_value *outline = s->values[NS_CSS_OUTLINE_STYLE];
    if (outline && !ns_css_keyword_is(outline, "none")) return FALSE;
    return TRUE;
}

static gboolean
box_preserve3d(const ns_box *b)
{
    if (!b->style || !b->style->values[NS_CSS_TRANSFORM_STYLE]) return FALSE;
    const char *kw = ns_style_keyword(b->style, NS_CSS_TRANSFORM_STYLE);
    return kw && strcmp(kw, "preserve-3d") == 0;
}

static double
box_perspective_px(const ns_box *b)
{
    const ns_css_value *v =
        b->style ? b->style->values[NS_CSS_PERSPECTIVE] : NULL;
    if (v && v->kind == NS_CSS_V_LENGTH && v->u.length.v > 0)
        return v->u.length.v;
    return 0;
}

/* TRUE if the box roots a 3D context: has perspective or starts a preserve-3d chain. */
static gboolean
box_establishes_3d(const ns_box *b)
{
    if (box_perspective_px(b) > 0) return TRUE;
    if (!box_preserve3d(b)) return FALSE;
    return !(b->parent && box_preserve3d(b->parent));
}

/* TRUE if the box itself paints a background, border or outline. */
static gboolean
box_has_own_decor(const ns_box *b)
{
    const ns_style *st = b->style;
    if (!st) return FALSE;
    const ns_css_value *bg = st->values[NS_CSS_BACKGROUND_COLOR];
    if (bg && bg->kind == NS_CSS_V_COLOR && bg->u.color.a > 0) return TRUE;
    const ns_css_value *bi = st->values[NS_CSS_BACKGROUND_IMAGE];
    if (bi && (bi->kind == NS_CSS_V_URL || bi->kind == NS_CSS_V_GRADIENT))
        return TRUE;
    if (b->border.left > 0 || b->border.right > 0 ||
        b->border.top > 0 || b->border.bottom > 0)
        return TRUE;
    const ns_css_value *ow = st->values[NS_CSS_OUTLINE_WIDTH];
    const ns_css_value *os = st->values[NS_CSS_OUTLINE_STYLE];
    if (ow && os && os->kind == NS_CSS_V_KEYWORD && os->u.keyword &&
        strcmp(os->u.keyword, "none") != 0 && length_or(ow, 0) > 0)
        return TRUE;
    return FALSE;
}

/* TRUE if the box or any descendant draws visible content. */
static gboolean
box_subtree_paints(const ns_box *b)
{
    if (box_hides_subtree(b)) return FALSE;
    gboolean self_hidden = box_is_hidden(b);
    if (!self_hidden &&
        (b->kind == NS_BOX_IMAGE || b->kind == NS_BOX_VIDEO ||
         b->kind == NS_BOX_INLINE || b->kind == NS_BOX_TEXT))
        return TRUE;
    if (!self_hidden && box_has_own_decor(b)) return TRUE;
    for (const ns_box *c = b->first_child; c; c = c->next_sibling)
        if (box_subtree_paints(c)) return TRUE;
    return FALSE;
}

/* Resolves a transform-origin property to an absolute point, defaulting to center. */
static void
box_transform_origin(const ns_box *b, double bx, double by, double bw,
                     double bh, ns_css_prop prop,
                     double *ox, double *oy, double *oz)
{
    *ox = bx + bw / 2.0;
    *oy = by + bh / 2.0;
    *oz = 0;
    const ns_css_value *origin = b->style ? b->style->values[prop] : NULL;
    if (origin && origin->kind == NS_CSS_V_TRANSFORM &&
        origin->u.transform.n_ops > 0) {
        const ns_css_transform_op *o = &origin->u.transform.ops[0];
        *ox = bx + (o->a_is_percent ? o->a / 100.0 * bw : o->a);
        *oy = by + (o->b_is_percent ? o->b / 100.0 * bh : o->b);
        *oz = o->c;
    }
}

/* Flattens a preserve-3d subtree into quads, accumulating transforms and perspective. */
static void
collect_3d_quads(const ns_box *b, const ns_mat4 *pm, GArray *quads)
{
    if (box_hides_subtree(b) || b == g_paint_skip_box) return;
    double bx, by, bw, bh;
    ns_box_border_rect(b, &bx, &by, &bw, &bh);
    ns_mat4 m = *pm;
    const ns_css_transform *anim_tf =
        g_paint_anim ? ns_anim_get_transform(g_paint_anim, b->dom) : NULL;
    ns_css_transform eff;
    eff.n_ops = 0;
    if (anim_tf || ns_style_has_transform(b->style))
        ns_css_style_effective_transform(b->style, anim_tf, &eff);
    if (eff.n_ops > 0) {
        double ox, oy, oz;
        box_transform_origin(b, bx, by, bw, bh, NS_CSS_TRANSFORM_ORIGIN,
                             &ox, &oy, &oz);
        ns_mat4 tm;
        ns_css_transform_to_mat4(&eff, bw, bh, &tm);
        ns_mat4_translate(&m, ox, oy, oz);
        ns_mat4_multiply(&m, &tm, &m);
        ns_mat4_translate(&m, -ox, -oy, -oz);
    }
    gboolean p3d = box_preserve3d(b);
    if (!p3d || !b->first_child) {
        if (box_subtree_paints(b)) {
            ns_quad3 q = { b, m, bx, by, bw, bh, 0, quads->len, FALSE };
            g_array_append_val(quads, q);
        }
        return;
    }
    if (box_has_own_decor(b)) {
        ns_quad3 q = { b, m, bx, by, bw, bh, 0, quads->len, TRUE };
        g_array_append_val(quads, q);
    }
    ns_mat4 cm = m;
    double d = box_perspective_px(b);
    if (d > 0) {
        double pox, poy, poz;
        box_transform_origin(b, bx, by, bw, bh, NS_CSS_PERSPECTIVE_ORIGIN,
                             &pox, &poy, &poz);
        ns_mat4_translate(&cm, pox, poy, 0);
        ns_mat4_perspective(&cm, d);
        ns_mat4_translate(&cm, -pox, -poy, 0);
    }
    for (const ns_box *c = b->first_child; c; c = c->next_sibling)
        collect_3d_quads(c, &cm, quads);
}

/* Renders a box to a texture (cached when static) and maps it onto its projected 3D quad. */
static void
paint_quad3(cairo_t *cr, const ns_quad3 *q, const char *highlight)
{
    if (q->bw < 0.5 || q->bh < 0.5) return;
    const double weps = 0.02;
    double px[4], py[4], pws[4];
    const double cxs[4] = { q->bx, q->bx + q->bw, q->bx + q->bw, q->bx };
    const double cys[4] = { q->by, q->by, q->by + q->bh, q->by + q->bh };
    int behind = 0;
    for (int i = 0; i < 4; i++) {
        double ox, oy, oz, ow;
        ns_mat4_apply(&q->m, cxs[i], cys[i], 0, &ox, &oy, &oz, &ow);
        pws[i] = ow;
        if (ow < weps) {
            behind++;
            px[i] = 0;
            py[i] = 0;
            continue;
        }
        px[i] = ox / ow;
        py[i] = oy / ow;
    }
    if (behind == 4) return;
    gboolean clipped = behind > 0;
    double clx0, cly0, clx1, cly1;
    cairo_clip_extents(cr, &clx0, &cly0, &clx1, &cly1);
    double minx = 0, maxx = 0, miny = 0, maxy = 0;
    if (!clipped) {
        double area2 = (px[1] - px[0]) * (py[3] - py[0]) -
                       (px[3] - px[0]) * (py[1] - py[0]);
        if (fabs(area2) < 0.01) return;
        if (area2 < 0 && q->box->style) {
            const char *bfv =
                ns_style_keyword(q->box->style, NS_CSS_BACKFACE_VISIBILITY);
            if (bfv && strcmp(bfv, "hidden") == 0) return;
        }
        minx = px[0]; maxx = px[0]; miny = py[0]; maxy = py[0];
        for (int i = 1; i < 4; i++) {
            minx = MIN(minx, px[i]);
            maxx = MAX(maxx, px[i]);
            miny = MIN(miny, py[i]);
            maxy = MAX(maxy, py[i]);
        }
        if (maxx < clx0 || minx > clx1 || maxy < cly0 || miny > cly1) return;
    } else {
        minx = clx0; maxx = clx1; miny = cly0; maxy = cly1;
    }

    double k = clipped ? 2.0
                       : MAX((maxx - minx) / MAX(q->bw, 1.0),
                             (maxy - miny) / MAX(q->bh, 1.0));
    k = CLAMP(k, 1.0, 3.0);
    double maxdim = MAX(q->bw, q->bh);
    if (maxdim > 0.0 && maxdim * k > 4096.0)
        k = 4096.0 / maxdim;
    int tw = (int)ceil(q->bw * k);
    int th = (int)ceil(q->bh * k);
    if (tw < 1 || th < 1) return;
    if (tw > 4096) { k *= 4096.0 / tw; tw = 4096; th = (int)ceil(q->bh * k); }
    if (th > 4096) { k *= 4096.0 / th; th = 4096; tw = (int)ceil(q->bw * k); }
    gboolean cacheable = q->box->dom && !q->own_only &&
                         !q->box->first_child &&
                         q->box->kind == NS_BOX_BLOCK &&
                         !(ns_node_is_tag(q->box->dom, NS_TAG_CANVAS));
    if (cacheable && g_paint_anim) {
        double anim_op;
        guint8 anim_col[4];
        if (ns_anim_get_opacity(g_paint_anim, q->box->dom, &anim_op) ||
            ns_anim_get_color(g_paint_anim, q->box->dom,
                              NS_CSS_ANIM_TARGET_COLOR, anim_col) ||
            ns_anim_get_color(g_paint_anim, q->box->dom,
                              NS_CSS_ANIM_TARGET_BG_COLOR, anim_col))
            cacheable = FALSE;
    }
    cairo_surface_t *tex = NULL;
    if (cacheable && g_paint_3d_tex) {
        quad_tex_entry *e =
            g_hash_table_lookup(g_paint_3d_tex, (gpointer)q->box);
        if (e && e->tw == tw && e->th == th)
            tex = cairo_surface_reference(e->surf);
    }
    if (!tex) {
        tex = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
        if (cairo_surface_status(tex) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(tex);
            return;
        }
        cairo_t *tcr = cairo_create(tex);
        cairo_scale(tcr, k, k);
        cairo_translate(tcr, -q->bx, -q->by);
        const ns_box *saved_root = g_paint_tex_root;
        const ns_box *saved_flush = g_paint_flush_box;
        g_paint_tex_root = q->box;
        g_paint_flush_box = q->box;
        g_paint_no_cull++;
        if (q->own_only)
            paint_block(tcr, q->box);
        else
            paint_walk(tcr, q->box, highlight);
        g_paint_no_cull--;
        g_paint_tex_root = saved_root;
        g_paint_flush_box = saved_flush;
        cairo_destroy(tcr);
        const ns_style *st = q->box->style;
        const char *filter_kw = st && st->values[NS_CSS_FILTER] &&
            st->values[NS_CSS_FILTER]->kind == NS_CSS_V_KEYWORD
            ? st->values[NS_CSS_FILTER]->u.keyword : NULL;
        if (filter_kw && filter_has_bitmap_effect(filter_kw)) {
            cairo_surface_flush(tex);
            apply_image_filter(cairo_image_surface_get_data(tex),
                               cairo_image_surface_get_stride(tex),
                               tw, th, filter_kw);
            cairo_surface_mark_dirty(tex);
        }
        if (cacheable) {
            if (!g_paint_3d_tex)
                g_paint_3d_tex =
                    g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                          NULL, quad_tex_entry_free);
            quad_tex_entry *e = g_new(quad_tex_entry, 1);
            e->surf = cairo_surface_reference(tex);
            e->tw = tw;
            e->th = th;
            g_hash_table_replace(g_paint_3d_tex, (gpointer)q->box, e);
        }
    }

    double wmin = pws[0], wmax = pws[0];
    for (int i = 1; i < 4; i++) {
        wmin = MIN(wmin, pws[i]);
        wmax = MAX(wmax, pws[i]);
    }
    int n = 1;
    if (clipped) {
        n = 32;
    } else if ((wmax - wmin) / MAX(wmin, 1e-9) > 0.02) {
        double dim = MAX(maxx - minx, maxy - miny);
        n = (int)(dim / 24.0);
        n = CLAMP(n, 2, 32);
    }
    int np = n + 1;
    double *gx = g_new(double, (gsize)np * np * 3);
    double *gy = gx + np * np;
    double *gw = gy + np * np;
    for (int j = 0; j <= n; j++)
        for (int i = 0; i <= n; i++) {
            double ox, oy, oz, ow;
            ns_mat4_apply(&q->m,
                          q->bx + q->bw * i / n,
                          q->by + q->bh * j / n, 0,
                          &ox, &oy, &oz, &ow);
            gw[j * np + i] = ow;
            if (ow < weps) {
                gx[j * np + i] = 0;
                gy[j * np + i] = 0;
            } else {
                gx[j * np + i] = ox / ow;
                gy[j * np + i] = oy / ow;
            }
        }
    cairo_pattern_t *pat = cairo_pattern_create_for_surface(tex);
    cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
    cairo_pattern_set_filter(pat, CAIRO_FILTER_GOOD);
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < n; i++) {
            double cws[4] = { gw[j * np + i], gw[j * np + i + 1],
                              gw[(j + 1) * np + i + 1], gw[(j + 1) * np + i] };
            int cell_behind = 0;
            for (int c2 = 0; c2 < 4; c2++)
                if (cws[c2] < weps) cell_behind++;
            if (cell_behind == 4) continue;
            double sx[8], sy[8], ss[8], st[8];
            int nv;
            if (cell_behind == 0) {
                sx[0] = gx[j * np + i];       sy[0] = gy[j * np + i];
                sx[1] = gx[j * np + i + 1];   sy[1] = gy[j * np + i + 1];
                sx[2] = gx[(j + 1) * np + i + 1];
                sy[2] = gy[(j + 1) * np + i + 1];
                sx[3] = gx[(j + 1) * np + i]; sy[3] = gy[(j + 1) * np + i];
                ss[0] = 0; st[0] = 0; ss[1] = 1; st[1] = 0;
                ss[2] = 1; st[2] = 1; ss[3] = 0; st[3] = 1;
                nv = 4;
            } else {
                const double cs[4] = { 0, 1, 1, 0 };
                const double ct[4] = { 0, 0, 1, 1 };
                nv = 0;
                for (int c2 = 0; c2 < 4; c2++) {
                    int c3 = (c2 + 1) & 3;
                    gboolean in_a = cws[c2] >= weps;
                    gboolean in_b = cws[c3] >= weps;
                    if (in_a) {
                        ss[nv] = cs[c2];
                        st[nv] = ct[c2];
                        nv++;
                    }
                    if (in_a != in_b) {
                        double t = (weps - cws[c2]) / (cws[c3] - cws[c2]);
                        ss[nv] = cs[c2] + (cs[c3] - cs[c2]) * t;
                        st[nv] = ct[c2] + (ct[c3] - ct[c2]) * t;
                        nv++;
                    }
                }
                if (nv < 3) continue;
                for (int v = 0; v < nv; v++) {
                    double ox, oy, oz, ow;
                    ns_mat4_apply(&q->m,
                                  q->bx + q->bw * (i + ss[v]) / n,
                                  q->by + q->bh * (j + st[v]) / n, 0,
                                  &ox, &oy, &oz, &ow);
                    if (ow < weps * 0.5) { nv = 0; break; }
                    sx[v] = ox / ow;
                    sy[v] = oy / ow;
                }
                if (nv < 3) continue;
            }
            double d_s1 = ss[1] - ss[0], d_t1 = st[1] - st[0];
            double d_s2 = ss[2] - ss[0], d_t2 = st[2] - st[0];
            double pdet = d_s1 * d_t2 - d_s2 * d_t1;
            if (fabs(pdet) < 1e-9) continue;
            double ma = ((sx[1] - sx[0]) * d_t2 - (sx[2] - sx[0]) * d_t1) / pdet;
            double mc = ((sx[2] - sx[0]) * d_s1 - (sx[1] - sx[0]) * d_s2) / pdet;
            double mb = ((sy[1] - sy[0]) * d_t2 - (sy[2] - sy[0]) * d_t1) / pdet;
            double md = ((sy[2] - sy[0]) * d_s1 - (sy[1] - sy[0]) * d_s2) / pdet;
            double me = sx[0] - ma * ss[0] - mc * st[0];
            double mf = sy[0] - mb * ss[0] - md * st[0];
            double ccx = 0, ccy = 0;
            for (int v = 0; v < nv; v++) { ccx += sx[v]; ccy += sy[v]; }
            ccx /= nv;
            ccy /= nv;
            double pad = n > 1 ? 0.35 : 0.0;
            cairo_save(cr);
            cairo_new_path(cr);
            for (int v = 0; v < nv; v++) {
                double dx2 = sx[v] - ccx, dy2 = sy[v] - ccy;
                double dlen = sqrt(dx2 * dx2 + dy2 * dy2);
                double ex = sx[v], ey = sy[v];
                if (dlen > 1e-9) {
                    ex += dx2 / dlen * pad;
                    ey += dy2 / dlen * pad;
                }
                if (v == 0) cairo_move_to(cr, ex, ey);
                else        cairo_line_to(cr, ex, ey);
            }
            cairo_close_path(cr);
            cairo_clip(cr);
            cairo_matrix_t cm2;
            cairo_matrix_init(&cm2, ma, mb, mc, md, me, mf);
            cairo_transform(cr, &cm2);
            cairo_matrix_t pm2;
            cairo_matrix_init(&pm2, (double)tw / n, 0, 0, (double)th / n,
                              (double)tw * i / n, (double)th * j / n);
            cairo_pattern_set_matrix(pat, &pm2);
            cairo_set_source(cr, pat);
            cairo_rectangle(cr, -0.5, -0.5, 2.0, 2.0);
            cairo_fill(cr);
            cairo_restore(cr);
        }
    }
    cairo_pattern_destroy(pat);
    cairo_surface_destroy(tex);
    g_free(gx);
}

/* Orders 3D quads back to front by depth, then collection order. */
static int
quad3_cmp(gconstpointer pa, gconstpointer pb)
{
    const ns_quad3 *a = pa, *b = pb;
    if (a->depth < b->depth) return -1;
    if (a->depth > b->depth) return 1;
    if (a->seq < b->seq) return -1;
    if (a->seq > b->seq) return 1;
    return 0;
}

static GHashTable *g_paint_3d_reg;

static void
paint_3d_reg_value_free(gpointer v)
{
    g_array_free(v, TRUE);
}

/* Drops the cached 3D quad registry and quad textures. */
void
ns_paint_3d_invalidate(void)
{
    if (g_paint_3d_reg) g_hash_table_remove_all(g_paint_3d_reg);
    if (g_paint_3d_tex) g_hash_table_remove_all(g_paint_3d_tex);
}

/* TRUE if the box was registered as a 3D root last paint or establishes one. */
gboolean
ns_paint_3d_registered(const ns_box *b)
{
    if (g_paint_3d_reg && g_hash_table_contains(g_paint_3d_reg, (gpointer)b))
        return TRUE;
    return box_establishes_3d(b);
}

/* Stores a snapshot of a 3D root's quads for later hit testing. */
static void
paint_3d_register(const ns_box *root, const GArray *quads)
{
    if (!g_paint_3d_reg)
        g_paint_3d_reg = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                               NULL, paint_3d_reg_value_free);
    GArray *snap = g_array_sized_new(FALSE, FALSE, sizeof(ns_quad3),
                                     quads->len);
    g_array_append_vals(snap, quads->data, quads->len);
    g_hash_table_replace(g_paint_3d_reg, (gpointer)root, snap);
}

/* Inverts a quad's projective mapping at a screen point; returns u,v and depth if inside. */
static gboolean
quad3_unproject(const ns_quad3 *q, double sx, double sy,
                double *u_out, double *v_out, double *depth_out)
{
    const double *m = q->m.m;
    double a = m[0] * q->bw, b = m[1] * q->bh;
    double c = m[0] * q->bx + m[1] * q->by + m[3];
    double d = m[4] * q->bw, e = m[5] * q->bh;
    double f = m[4] * q->bx + m[5] * q->by + m[7];
    double g = m[12] * q->bw, h = m[13] * q->bh;
    double k = m[12] * q->bx + m[13] * q->by + m[15];
    double i0 = e * k - f * h;
    double i1 = c * h - b * k;
    double i2 = b * f - c * e;
    double i3 = f * g - d * k;
    double i4 = a * k - c * g;
    double i5 = c * d - a * f;
    double i6 = d * h - e * g;
    double i7 = b * g - a * h;
    double i8 = a * e - b * d;
    double det = a * i0 + b * i3 + c * i6;
    if (fabs(det) < 1e-12) return FALSE;
    double tu = i0 * sx + i1 * sy + i2;
    double tv = i3 * sx + i4 * sy + i5;
    double tw = i6 * sx + i7 * sy + i8;
    if (fabs(tw) < 1e-12) return FALSE;
    double u = tu / tw, v = tv / tw;
    if (u < -0.002 || u > 1.002 || v < -0.002 || v > 1.002) return FALSE;
    double px = q->bx + u * q->bw, py = q->by + v * q->bh;
    double w = m[12] * px + m[13] * py + m[15];
    if (w < 1e-6) return FALSE;
    double z = m[8] * px + m[9] * py + m[11];
    *u_out = u;
    *v_out = v;
    *depth_out = z / w;
    return TRUE;
}

typedef struct quad_pick_cand {
    guint idx;
    double depth, u, v;
} quad_pick_cand;

/* Orders hit candidates front-most first (higher depth, then later quad). */
static int
quad_pick_cand_cmp(gconstpointer pa, gconstpointer pb)
{
    const quad_pick_cand *a = pa, *b = pb;
    if (a->depth > b->depth) return -1;
    if (a->depth < b->depth) return 1;
    if (a->idx > b->idx) return -1;
    if (a->idx < b->idx) return 1;
    return 0;
}

static GArray *collect_root_quads(const ns_box *b);

static GPtrArray *g_paint_3d_picking;

static const ns_box *paint_3d_pick_quads(const ns_box *root3d, double x, double y);

/* Hit-tests a 3D rendering context; a root already being picked yields no match. */
const ns_box *
ns_paint_3d_pick(const ns_box *root3d, double x, double y)
{
    if (!g_paint_3d_picking) g_paint_3d_picking = g_ptr_array_new();
    for (guint i = 0; i < g_paint_3d_picking->len; i++)
        if (g_ptr_array_index(g_paint_3d_picking, i) == root3d) return NULL;
    g_ptr_array_add(g_paint_3d_picking, (gpointer)root3d);
    const ns_box *result = paint_3d_pick_quads(root3d, x, y);
    g_ptr_array_remove_index(g_paint_3d_picking, g_paint_3d_picking->len - 1);
    return result;
}

/* Unprojects the point onto a 3D root's quads, front to back, and hit-tests the first one hit. */
static const ns_box *
paint_3d_pick_quads(const ns_box *root3d, double x, double y)
{
    GArray *quads = g_paint_3d_reg
        ? g_hash_table_lookup(g_paint_3d_reg, (gpointer)root3d) : NULL;
    if (!quads) {
        GArray *fresh = collect_root_quads(root3d);
        paint_3d_register(root3d, fresh);
        g_array_free(fresh, TRUE);
        quads = g_hash_table_lookup(g_paint_3d_reg, (gpointer)root3d);
        if (!quads) return NULL;
    }
    GArray *cands = g_array_new(FALSE, FALSE, sizeof(quad_pick_cand));
    for (guint i = 0; i < quads->len; i++) {
        const ns_quad3 *q = &g_array_index(quads, ns_quad3, i);
        quad_pick_cand c = { i, 0, 0, 0 };
        if (quad3_unproject(q, x, y, &c.u, &c.v, &c.depth))
            g_array_append_val(cands, c);
    }
    g_array_sort(cands, quad_pick_cand_cmp);
    const ns_box *result = NULL;
    for (guint i = 0; i < cands->len && !result; i++) {
        const quad_pick_cand *c = &g_array_index(cands, quad_pick_cand, i);
        const ns_quad3 *q = &g_array_index(quads, ns_quad3, c->idx);
        double lx = q->bx + c->u * q->bw;
        double ly = q->by + c->v * q->bh;
        result = ns_box_hit_test(q->box, lx, ly);
    }
    g_array_free(cands, TRUE);
    return result;
}

/* Collects a 3D root's quads under its perspective and sorts them by center depth. */
static GArray *
collect_root_quads(const ns_box *b)
{
    GArray *quads = g_array_new(FALSE, FALSE, sizeof(ns_quad3));
    ns_mat4 root;
    ns_mat4_identity(&root);
    if (box_establishes_3d(b)) {
        double d = box_perspective_px(b);
        if (d > 0) {
            double bx, by, bw, bh;
            ns_box_border_rect(b, &bx, &by, &bw, &bh);
            double pox, poy, poz;
            box_transform_origin(b, bx, by, bw, bh,
                                 NS_CSS_PERSPECTIVE_ORIGIN,
                                 &pox, &poy, &poz);
            ns_mat4_translate(&root, pox, poy, 0);
            ns_mat4_perspective(&root, d);
            ns_mat4_translate(&root, -pox, -poy, 0);
        }
        for (const ns_box *c = b->first_child; c; c = c->next_sibling)
            collect_3d_quads(c, &root, quads);
    } else {
        collect_3d_quads(b, &root, quads);
    }
    for (guint i = 0; i < quads->len; i++) {
        ns_quad3 *q = &g_array_index(quads, ns_quad3, i);
        double ox, oy, oz, ow;
        ns_mat4_apply(&q->m, q->bx + q->bw / 2.0, q->by + q->bh / 2.0, 0,
                      &ox, &oy, &oz, &ow);
        if (ow > 1e-6) {
            q->depth = oz / ow;
        } else {
            q->depth = -1e30;
            const double cxs[4] = { q->bx, q->bx + q->bw,
                                    q->bx + q->bw, q->bx };
            const double cys[4] = { q->by, q->by,
                                    q->by + q->bh, q->by + q->bh };
            for (int c = 0; c < 4; c++) {
                ns_mat4_apply(&q->m, cxs[c], cys[c], 0, &ox, &oy, &oz, &ow);
                if (ow > 1e-6 && oz / ow > q->depth) q->depth = oz / ow;
            }
        }
    }
    g_array_sort(quads, quad3_cmp);
    return quads;
}

/* Paints a 3D rendering context: the root's own block, then its quads depth-sorted. */
static void
paint_3d_root(cairo_t *cr, const ns_box *b, const char *highlight)
{
    if (box_establishes_3d(b) &&
        (b->kind == NS_BOX_BLOCK || b->kind == NS_BOX_TABLE ||
         b->kind == NS_BOX_TABLE_CAPTION || b->kind == NS_BOX_TABLE_CELL))
        paint_block(cr, b);
    GArray *quads = collect_root_quads(b);
    paint_3d_register(b, quads);
    if (g_getenv("NS_3D_DEBUG")) {
        fprintf(stderr, "3d root <%s class=%s> %u quads\n",
                b->dom && b->dom->name ? b->dom->name : "?",
                b->dom ? (ns_element_get_attr(b->dom, "class") ?: "") : "",
                quads->len);
        for (guint i = 0; i < quads->len; i++) {
            const ns_quad3 *q = &g_array_index(quads, ns_quad3, i);
            double cxs[4] = { q->bx, q->bx + q->bw, q->bx + q->bw, q->bx };
            double cys[4] = { q->by, q->by, q->by + q->bh, q->by + q->bh };
            fprintf(stderr, "  quad <%s class=%s> rect %.0f,%.0f %gx%g depth %.2f corners",
                    q->box->dom && q->box->dom->name ? q->box->dom->name : "?",
                    q->box->dom ? (ns_element_get_attr(q->box->dom, "class") ?: "") : "",
                    q->bx, q->by, q->bw, q->bh, q->depth);
            for (int c = 0; c < 4; c++) {
                double ox, oy, oz, ow;
                ns_mat4_apply(&q->m, cxs[c], cys[c], 0, &ox, &oy, &oz, &ow);
                if (ow > 1e-6)
                    fprintf(stderr, " (%.1f,%.1f)", ox / ow, oy / ow);
                else
                    fprintf(stderr, " (w=%.3f!)", ow);
            }
            fprintf(stderr, "\n");
        }
    }
    g_paint_no_cull++;
    for (guint i = 0; i < quads->len; i++) {
        double w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        if (g_dbg_paint_x >= 0)
            cairo_clip_extents(cr, &w0, &w1, &w2, &w3);
        paint_quad3(cr, &g_array_index(quads, ns_quad3, i), highlight);
        if (g_dbg_paint_x >= 0) {
            double v0, v1, v2, v3;
            cairo_clip_extents(cr, &v0, &v1, &v2, &v3);
            if (fabs(v0 - w0) > 0.5 || fabs(v1 - w1) > 0.5 ||
                fabs(v2 - w2) > 0.5 || fabs(v3 - w3) > 0.5) {
                const ns_quad3 *q = &g_array_index(quads, ns_quad3, i);
                g_printerr("[quad3-LEAK] <%s class=%s> rect %.0f,%.0f "
                           "%gx%g\n",
                           q->box->dom && q->box->dom->name
                               ? q->box->dom->name : "?",
                           q->box->dom
                               ? (ns_element_get_attr(q->box->dom, "class")
                                      ?: "")
                               : "",
                           q->bx, q->by, q->bw, q->bh);
            }
        }
    }
    g_paint_no_cull--;
    g_array_free(quads, TRUE);
}

/* Debug aid (NS_DBG_PAINT_AT): logs NaN geometry and boxes under the probe point. */
static void
ns_dbg_paint_probe(cairo_t *cr, const ns_box *b)
{
    if (g_dbg_paint_x == -2) {
        const char *s = g_getenv("NS_DBG_PAINT_AT");
        g_dbg_paint_x = g_dbg_paint_y = -1;
        if (s) sscanf(s, "%d,%d", &g_dbg_paint_x, &g_dbg_paint_y);
    }
    if (g_dbg_paint_x < 0) return;
    if (isnan(b->x) || isnan(b->y) ||
        isnan(b->content_width) || isnan(b->content_height)) {
        GString *ch = g_string_new("[paint-NAN]");
        for (const ns_box *p2 = b; p2; p2 = p2->parent) {
            const char *nm = p2->dom && p2->dom->name ? p2->dom->name : "?";
            const char *id = p2->dom && p2->dom->kind == NS_NODE_ELEMENT
                           ? ns_element_get_attr(p2->dom, "id") : NULL;
            g_string_append_printf(ch, " <%s#%s%s>", nm, id ? id : "",
                                   isnan(p2->x) ? " NAN" : "");
        }
        g_printerr("%s\n", ch->str);
        g_string_free(ch, TRUE);
    }
    if (b->dom && b->dom->name &&
        strcmp(b->dom->name, "ytd-watch-metadata") == 0) {
        GString *chain = g_string_new("[paint-chain]");
        for (const ns_box *p2 = b; p2; p2 = p2->parent) {
            const char *nm = p2->dom && p2->dom->name ? p2->dom->name : "?";
            const char *id = p2->dom && p2->dom->kind == NS_NODE_ELEMENT
                           ? ns_element_get_attr(p2->dom, "id") : NULL;
            g_string_append_printf(chain, " <%s#%s y=%.0f h=%.0f>",
                                   nm, id ? id : "", p2->y,
                                   p2->content_height);
        }
        g_printerr("%s\n", chain->str);
        g_string_free(chain, TRUE);
    }
    double x0 = b->x, y0 = b->y;
    double x1 = b->x + b->content_width, y1 = b->y + b->content_height;
    cairo_user_to_device(cr, &x0, &y0);
    cairo_user_to_device(cr, &x1, &y1);
    if (isnan(x0) && !isnan(b->x)) {
        GString *ch = g_string_new("[paint-CTM-NAN]");
        for (const ns_box *p2 = b; p2; p2 = p2->parent) {
            const char *nm = p2->dom && p2->dom->name ? p2->dom->name : "?";
            const char *id = p2->dom && p2->dom->kind == NS_NODE_ELEMENT
                           ? ns_element_get_attr(p2->dom, "id") : NULL;
            g_string_append_printf(ch, " <%s#%s sx=%.0f sy=%.0f>",
                                   nm, id ? id : "",
                                   p2->scroll_x, p2->scroll_y);
        }
        g_printerr("%s\n", ch->str);
        g_string_free(ch, TRUE);
    }
    if (g_dbg_paint_x < x0 || g_dbg_paint_x > x1 ||
        g_dbg_paint_y < y0 || g_dbg_paint_y > y1)
        return;
    const ns_css_value *bgv =
        b->style ? b->style->values[NS_CSS_BACKGROUND_COLOR] : NULL;
    char bg[64] = "-";
    if (bgv && bgv->kind == NS_CSS_V_COLOR)
        g_snprintf(bg, sizeof bg, "rgba(%d,%d,%d,%d)",
                   (int)bgv->u.color.r, (int)bgv->u.color.g,
                   (int)bgv->u.color.b, (int)bgv->u.color.a);
    double kx0, ky0, kx1, ky1;
    cairo_clip_extents(cr, &kx0, &ky0, &kx1, &ky1);
    g_printerr("[paint-at] <%s> %.0f,%.0f %.0fx%.0f bg=%s clip=%.0f,%.0f..%.0f,%.0f\n",
               b->dom && b->dom->name ? b->dom->name : "?",
               x0, y0, x1 - x0, y1 - y0, bg, kx0, ky0, kx1, ky1);
}

/* TRUE if the box forms a stacking context that keeps negative-z descendants inside. */
static gboolean
box_keeps_negative_descendants(const ns_box *b)
{
    const ns_style *s = b->style;
    if (box_is_z_ordered(b) && box_has_z_index(b)) return TRUE;
    if (box_opacity(b) < 0.999 || box_establishes_3d(b) || box_has_filter(b))
        return TRUE;
    if (!s) return FALSE;
    if (blend_mode_operator(s) != CAIRO_OPERATOR_OVER) return TRUE;
    if (ns_style_has_transform(s) ||
        s->values[NS_CSS_MASK_IMAGE] || s->values[NS_CSS_CLIP_PATH])
        return TRUE;
    if (ns_overflow_keyword_clips(ns_style_keyword(s, NS_CSS_OVERFLOW_X)) ||
        ns_overflow_keyword_clips(ns_style_keyword(s, NS_CSS_OVERFLOW_Y)) ||
        ns_overflow_keyword_clips(ns_style_keyword(s, NS_CSS_OVERFLOW)))
        return TRUE;
    return ns_css_keyword_is(s->values[NS_CSS_POSITION], "sticky");
}

/* TRUE if the box is a stacking context (fixed position or other triggers). */
static gboolean
box_is_stacking_context(const ns_box *b)
{
    const ns_css_value *v = b->style ? b->style->values[NS_CSS_POSITION] : NULL;
    if (v && v->kind == NS_CSS_V_KEYWORD && v->u.keyword &&
        strcmp(v->u.keyword, "fixed") == 0)
        return TRUE;
    return box_keeps_negative_descendants(b);
}

/* Collects negative-z descendants belonging to this stacking context for early painting. */
static void
collect_negative_z(const ns_box *b, GPtrArray *out)
{
    for (const ns_box *c = b->first_child; c; c = c->next_sibling) {
        if (box_hides_subtree(c)) continue;
        if (g_paint_hoisted && g_hash_table_contains(g_paint_hoisted, c))
            continue;
        if (box_is_z_ordered(c) && box_z_index(c) < 0) {
            g_ptr_array_add(out, (gpointer)c);
            continue;
        }
        if (box_keeps_negative_descendants(c)) continue;
        collect_negative_z(c, out);
    }
}

/* TRUE if any descendant is z-ordered with a negative z-index. */
static gboolean
tree_has_negative_z(const ns_box *b)
{
    for (const ns_box *c = b->first_child; c; c = c->next_sibling) {
        if (box_is_z_ordered(c) && box_z_index(c) < 0) return TRUE;
        if (tree_has_negative_z(c)) return TRUE;
    }
    return FALSE;
}

/* Orders negative-z boxes by z-index, then document order. */
static int
negative_z_cmp(gconstpointer va, gconstpointer vb)
{
    const ns_box *a = *(const ns_box *const *)va;
    const ns_box *b = *(const ns_box *const *)vb;
    int za = box_z_index(a), zb = box_z_index(b);
    if (za != zb) return za < zb ? -1 : 1;
    return dom_tree_order_cmp(a->dom, b->dom);
}

/* Returns the filter a box paints through an offscreen layer, or NULL. */
static const char *
box_filter_layer_keyword(const ns_box *b)
{
    if (!b->style || b == g_paint_tex_root) return NULL;
    if (b->kind != NS_BOX_BLOCK && b->kind != NS_BOX_TABLE &&
        b->kind != NS_BOX_TABLE_CAPTION && b->kind != NS_BOX_TABLE_CELL &&
        b->kind != NS_BOX_SVG)
        return NULL;
    const ns_css_value *v = b->style->values[NS_CSS_FILTER];
    if (!v || v->kind != NS_CSS_V_KEYWORD || !v->u.keyword) return NULL;
    return filter_has_bitmap_effect(v->u.keyword) ? v->u.keyword : NULL;
}

/* Widens [x0, x1] to the border boxes of a subtree. */
static void
box_ink_extents_x(const ns_box *b, double *x0, double *x1, int depth)
{
    double bx, by, bw, bh;
    ns_box_border_rect(b, &bx, &by, &bw, &bh);
    if (bw > 0 && isfinite(bx) && isfinite(bw)) {
        *x0 = MIN(*x0, bx);
        *x1 = MAX(*x1, bx + bw);
    }
    if (depth >= 64) return;
    for (const ns_box *c = b->first_child; c; c = c->next_sibling)
        box_ink_extents_x(c, x0, x1, depth + 1);
}

#define NS_FILTER_LAYER_INK_MARGIN 64.0

#define NS_PAINT_GROUP_INK_MARGIN 64.0
#define NS_PAINT_GROUP_INK_BUDGET 512

/* Vertical extent [*y0, *y1] that a subtree paints into at rest, in the
 * coordinates of the group box that contains it.  A subtree that paints
 * nothing (a degenerate transform) returns an empty extent, *y0 > *y1.
 * FALSE when the extent cannot be bounded here: a box shadow or filter, a
 * running animated transform, a 3D context, a fixed or sticky descendant, a
 * transform that mixes x into y, or more boxes than the budget. */
static gboolean
box_resting_ink_y(const ns_box *b, const ns_box *group, int *budget, int depth,
                  double *y0, double *y1)
{
    if (--*budget < 0 || depth >= 64) return FALSE;
    const ns_style *st = b->style;
    if (st) {
        const ns_css_value *shadow = st->values[NS_CSS_BOX_SHADOW];
        if (shadow && shadow->kind == NS_CSS_V_SHADOW && shadow->u.shadow.n > 0)
            return FALSE;
    }
    if (box_has_filter(b)) return FALSE;
    if (g_paint_anim && b->dom &&
        ns_anim_get_transform(g_paint_anim, b->dom) != NULL)
        return FALSE;
    if (b != group) {
        const ns_css_value *pv = st ? st->values[NS_CSS_POSITION] : NULL;
        if (pv && pv->kind == NS_CSS_V_KEYWORD && pv->u.keyword &&
            (strcmp(pv->u.keyword, "fixed") == 0 ||
             strcmp(pv->u.keyword, "sticky") == 0))
            return FALSE;
        if (box_establishes_3d(b)) return FALSE;
    }
    double bx, by, bw, bh;
    ns_box_border_rect(b, &bx, &by, &bw, &bh);
    if (!isfinite(bx) || !isfinite(by) || !isfinite(bw) || !isfinite(bh))
        return FALSE;
    double top = MIN(by, b->y);
    double bottom = by + bh + MAX(b->margin.bottom, 0);
    if (b->paint_bottom > b->paint_top && b->paint_top > -G_MAXDOUBLE / 2 &&
        b->paint_bottom < G_MAXDOUBLE / 2) {
        top = MIN(top, b->paint_top);
        bottom = MAX(bottom, b->paint_bottom);
    }
    for (const ns_box *c = b->first_child; c; c = c->next_sibling) {
        double c0, c1;
        if (!box_resting_ink_y(c, group, budget, depth + 1, &c0, &c1))
            return FALSE;
        if (c0 > c1) continue;
        top = MIN(top, c0);
        bottom = MAX(bottom, c1);
    }
    for (guint i = 0; b->inline_atomics && i < b->inline_atomics->len; i++) {
        const ns_inline_atomic *atomic =
            &g_array_index(b->inline_atomics, ns_inline_atomic, i);
        const ns_box *ab = atomic->box;
        double a0, a1;
        if (!ab) continue;
        if (!box_resting_ink_y(ab, group, budget, depth + 1, &a0, &a1))
            return FALSE;
        if (a0 > a1) continue;
        double dy = b->y + atomic->owner_offset_y - ab->y;
        double rel = isfinite(atomic->relative_y) ? atomic->relative_y : 0;
        top = MIN(top, a0 + dy + MIN(rel, 0));
        bottom = MAX(bottom, a1 + dy + MAX(rel, 0));
    }
    if (b != group && st &&
        (st->values[NS_CSS_TRANSFORM] || st->values[NS_CSS_TRANSLATE] ||
         st->values[NS_CSS_ROTATE] || st->values[NS_CSS_SCALE])) {
        ns_css_transform tf;
        tf.n_ops = 0;
        ns_css_style_effective_transform(st, NULL, &tf);
        if (tf.n_ops > 0) {
            ns_mat4 m;
            ns_css_transform_to_mat4(&tf, bw, bh, &m);
            double ox, oy, oz;
            box_transform_origin(b, bx, by, bw, bh, NS_CSS_TRANSFORM_ORIGIN,
                                 &ox, &oy, &oz);
            for (int i = 0; i < 16; i++)
                if (!isfinite(m.m[i])) return FALSE;
            if (!isfinite(oy)) return FALSE;
            if (m.m[12] != 0 || m.m[13] != 0 || m.m[15] != 1) return FALSE;
            if (fabs(m.m[0] * m.m[5] - m.m[1] * m.m[4]) < 1e-6) {
                *y0 = 1;
                *y1 = 0;
                return TRUE;
            }
            /* y' = m4 * x + m5 * y + m7 about the origin: only a transform
             * that keeps x out of y maps a vertical extent to one. */
            if (fabs(m.m[4]) > 1e-9) return FALSE;
            double t0 = oy + m.m[5] * (top - oy) + m.m[7];
            double t1 = oy + m.m[5] * (bottom - oy) + m.m[7];
            top = MIN(t0, t1);
            bottom = MAX(t0, t1);
        }
    }
    *y0 = top;
    *y1 = bottom;
    return TRUE;
}

/* Clips cr to the rows an opacity, blend or mask group can paint into, so
 * the group cairo pushes is that tall and not as tall as the whole clip.
 * TRUE if a clip was set (the caller restores). */
static gboolean
paint_group_clip(cairo_t *cr, const ns_box *b)
{
    int budget = NS_PAINT_GROUP_INK_BUDGET;
    double y0, y1;
    if (!box_resting_ink_y(b, b, &budget, 0, &y0, &y1)) return FALSE;
    if (!isfinite(y0) || !isfinite(y1) || !(y1 > y0)) return FALSE;
    double cx0, cy0, cx1, cy1;
    cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
    if (!isfinite(cx0) || !isfinite(cx1) || !(cx1 > cx0)) return FALSE;
    cairo_save(cr);
    cairo_rectangle(cr, cx0, y0 - NS_PAINT_GROUP_INK_MARGIN, cx1 - cx0,
                    y1 - y0 + 2 * NS_PAINT_GROUP_INK_MARGIN);
    cairo_clip(cr);
    return TRUE;
}

typedef enum {
    FILTER_LAYER_NONE,
    FILTER_LAYER_OPEN,
    FILTER_LAYER_INVISIBLE,
} filter_layer_state;

typedef struct filter_layer {
    cairo_t         *outer;
    cairo_t         *cr;
    cairo_surface_t *surf;
    double           x, y, k, sigma;
    const char      *filter;
} filter_layer;

/* Opens an offscreen layer over a filtered box's ink, at a lower scale for wide blurs. */
static filter_layer_state
filter_layer_begin(cairo_t *cr, const ns_box *b, const char *filter,
                   gboolean transformed, filter_layer *fl)
{
    double sigma = filter_blur_sigma_px(filter);
    double spread = ceil(sigma * 3.0);
    double cx0, cy0, cx1, cy1;
    cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
    double x0 = cx0, y0 = cy0, x1 = cx1, y1 = cy1;
    if (!transformed) {
        double bx, by, bw, bh;
        ns_box_border_rect(b, &bx, &by, &bw, &bh);
        x0 = bx;
        x1 = bx + bw;
        box_ink_extents_x(b, &x0, &x1, 0);
        y0 = by;
        y1 = by + bh;
        if (b->paint_bottom > b->paint_top) {
            y0 = MIN(y0, b->paint_top);
            y1 = MAX(y1, b->paint_bottom);
        }
        x0 -= NS_FILTER_LAYER_INK_MARGIN;
        y0 -= NS_FILTER_LAYER_INK_MARGIN;
        x1 += NS_FILTER_LAYER_INK_MARGIN;
        y1 += NS_FILTER_LAYER_INK_MARGIN;
        if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) {
            x0 = cx0;
            y0 = cy0;
            x1 = cx1;
            y1 = cy1;
        }
    }
    x0 = MAX(x0, cx0 - spread) - spread;
    y0 = MAX(y0, cy0 - spread) - spread;
    x1 = MIN(x1, cx1 + spread) + spread;
    y1 = MIN(y1, cy1 + spread) + spread;
    if (x1 - x0 < 1 || y1 - y0 < 1 || x1 < cx0 || x0 > cx1 ||
        y1 < cy0 || y0 > cy1)
        return FILTER_LAYER_INVISIBLE;
    double ux = 1, uy = 0;
    cairo_user_to_device_distance(cr, &ux, &uy);
    double k = MAX(hypot(ux, uy), 0.05);
    if (sigma > 0) k = MIN(k, MAX(8.0 / sigma, 0.05));
    double maxdim = MAX(x1 - x0, y1 - y0);
    if (maxdim * k > 4096.0) k = 4096.0 / maxdim;
    int tw = (int)ceil((x1 - x0) * k);
    int th = (int)ceil((y1 - y0) * k);
    if (tw < 1 || th < 1) return FILTER_LAYER_INVISIBLE;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                       tw, th);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return FILTER_LAYER_NONE;
    }
    cairo_t *tcr = cairo_create(surf);
    cairo_scale(tcr, k, k);
    cairo_translate(tcr, -x0, -y0);
    g_paint_filter_depth++;
    *fl = (filter_layer){
        .outer = cr, .cr = tcr, .surf = surf,
        .x = x0, .y = y0, .k = k, .sigma = sigma, .filter = filter,
    };
    return FILTER_LAYER_OPEN;
}

/* Drops a filter layer without painting it. */
static void
filter_layer_discard(filter_layer *fl)
{
    g_paint_filter_depth--;
    cairo_destroy(fl->cr);
    cairo_surface_destroy(fl->surf);
    fl->cr = NULL;
    fl->surf = NULL;
}

/* Filters a layer's pixels and composites them onto the outer context. */
static void
filter_layer_end(filter_layer *fl)
{
    g_paint_filter_depth--;
    cairo_destroy(fl->cr);
    fl->cr = NULL;
    cairo_surface_flush(fl->surf);
    guchar *data = cairo_image_surface_get_data(fl->surf);
    int stride = cairo_image_surface_get_stride(fl->surf);
    int w = cairo_image_surface_get_width(fl->surf);
    int h = cairo_image_surface_get_height(fl->surf);
    apply_filter_color_ops(data, stride, w, h, fl->filter);
    gaussian_blur_argb(data, stride, w, h, fl->sigma * fl->k);
    cairo_surface_mark_dirty(fl->surf);
    cairo_t *cr = fl->outer;
    cairo_save(cr);
    cairo_translate(cr, fl->x, fl->y);
    cairo_scale(cr, 1.0 / fl->k, 1.0 / fl->k);
    cairo_set_source_surface(cr, fl->surf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(fl->surf);
    fl->surf = NULL;
}

/* Recursive painter: culling, stacking, transforms, opacity/blend groups, clips, scrollbars. */
static void
paint_walk(cairo_t *cr, const ns_box *b, const char *highlight)
{
    if (!b) return;
    /* A hidden box skips only its own painting (background, borders,
     * text, canvas, scrollbars); its children are still walked when one
     * of them is visible. */
    if (box_hides_subtree(b)) return;
    gboolean self_hidden = box_is_hidden(b);
    ns_dbg_paint_probe(cr, b);
    if (box_clip_hides(b)) return;
    if (b == g_paint_skip_box) return;
    if (g_paint_hoisted && b != g_paint_flush_box &&
        g_hash_table_contains(g_paint_hoisted, b))
        return;
    if (g_paint_defer_depth > 0 && b != g_paint_flush_box &&
        box_defers_to_positioned_layer(b)) {
        if (!g_paint_deferred_list)
            g_paint_deferred_list = g_ptr_array_new_with_free_func(g_free);
        deferred_capture *cap = g_new0(deferred_capture, 1);
        cap->box = b;
        cap->seq = g_paint_capture_seq++;
        cairo_user_to_device(cr, &cap->dev_x, &cap->dev_y);
        g_ptr_array_add(g_paint_deferred_list, cap);
        if (g_dbg_paint_x >= 0 && b->dom && b->dom->name)
            g_printerr("[paint-defer] <%s#%s> y=%.0f h=%.0f\n",
                       b->dom->name,
                       ns_element_get_attr(b->dom, "id")
                           ? ns_element_get_attr(b->dom, "id") : "",
                       b->y, b->content_height);
        return;
    }
    if (!g_paint_no_cull && g_paint_have_clip &&
        b->paint_bottom > b->paint_top) {
        double top = b->paint_top + g_paint_anchor_dy;
        double bottom = b->paint_bottom + g_paint_anchor_dy;
        if (bottom < g_paint_clip_y0 - g_paint_cull_margin ||
            top > g_paint_clip_y1 + g_paint_cull_margin)
            return;
    }
    double dbg_e0 = 0, dbg_e1 = 0, dbg_e2 = 0, dbg_e3 = 0;
    if (g_dbg_paint_x >= 0)
        cairo_clip_extents(cr, &dbg_e0, &dbg_e1, &dbg_e2, &dbg_e3);
    const ns_style *style = b->style;
    double op = box_opacity(b);
    if (op <= 0.0) return;
    cairo_operator_t blend = blend_mode_operator(style);
    const ns_css_value *mask_v = style ? style->values[NS_CSS_MASK_IMAGE] : NULL;
    gboolean mask_grad = mask_v && mask_v->kind == NS_CSS_V_GRADIENT &&
                         !mask_v->u.gradient.conic;
    gboolean grouped = op < 0.999 || blend != CAIRO_OPERATOR_OVER || mask_grad;
    double sticky_dx = 0, sticky_dy = 0;
    compute_sticky_offset(b, cr, &sticky_dx, &sticky_dy);
    if (isnan(sticky_dx) || isnan(sticky_dy)) {
        if (g_dbg_paint_x >= 0)
            g_printerr("[paint-nan-guard] sticky <%s>\n",
                       b->dom && b->dom->name ? b->dom->name : "?");
        sticky_dx = sticky_dy = 0;
    }
    gboolean has_sticky = (sticky_dx != 0 || sticky_dy != 0);
    double saved_anchor_dx = g_paint_anchor_dx;
    double saved_anchor_dy = g_paint_anchor_dy;
    if (has_sticky) {
        cairo_save(cr);
        cairo_translate(cr, sticky_dx, sticky_dy);
        g_paint_anchor_dx += sticky_dx;
        g_paint_anchor_dy += sticky_dy;
    }
    const ns_css_transform *anim_tf =
        g_paint_anim ? ns_anim_get_transform(g_paint_anim, b->dom) : NULL;
    ns_css_transform eff_tf;
    eff_tf.n_ops = 0;
    if (anim_tf || ns_style_has_transform(style))
        ns_css_style_effective_transform(style, anim_tf, &eff_tf);
    gboolean has_transform = eff_tf.n_ops > 0;
    if (b == g_paint_tex_root) {
        has_transform = FALSE;
    } else if (box_establishes_3d(b) ||
               (has_transform && ns_css_transform_is_3d(&eff_tf))) {
        double u0 = 0, u1 = 0, u2 = 0, u3 = 0;
        if (g_dbg_paint_x >= 0)
            cairo_clip_extents(cr, &u0, &u1, &u2, &u3);
        paint_3d_root(cr, b, highlight);
        if (g_dbg_paint_x >= 0) {
            double z0, z1, z2, z3;
            cairo_clip_extents(cr, &z0, &z1, &z2, &z3);
            if (fabs(z0 - u0) > 0.5 || fabs(z1 - u1) > 0.5 ||
                fabs(z2 - u2) > 0.5 || fabs(z3 - u3) > 0.5)
                g_printerr("[3droot-LEAK] <%s class=%.60s>\n",
                           b->dom && b->dom->name ? b->dom->name : "?",
                           b->dom ? (ns_element_get_attr(b->dom, "class")
                                         ?: "")
                                  : "");
        }
        if (has_sticky) paint_anchor_leave(cr, saved_anchor_dx, saved_anchor_dy);
        return;
    }

    filter_layer fl = { 0 };
    const char *filter_kw = box_filter_layer_keyword(b);
    if (filter_kw) {
        filter_layer_state fs = filter_layer_begin(cr, b, filter_kw,
                                                   has_transform, &fl);
        if (fs == FILTER_LAYER_INVISIBLE) {
            if (has_sticky)
                paint_anchor_leave(cr, saved_anchor_dx, saved_anchor_dy);
            return;
        }
        if (fs == FILTER_LAYER_OPEN) g_paint_no_cull++;
    }

    gboolean box_offscreen = FALSE;
    if (!has_transform && !has_sticky && !g_paint_no_cull) {
        const ns_css_value *posv = style ? style->values[NS_CSS_POSITION] : NULL;
        gboolean is_fixed = posv && posv->kind == NS_CSS_V_KEYWORD &&
                            posv->u.keyword && strcmp(posv->u.keyword, "fixed") == 0;
        if (!is_fixed) {
            double by = b->y + b->margin.top + g_paint_anchor_dy;
            double bh = ns_box_border_height(b);
            if (g_paint_have_clip &&
                (by + bh < g_paint_clip_y0 - g_paint_cull_margin ||
                 by > g_paint_clip_y1 + g_paint_cull_margin))
                box_offscreen = TRUE;
        }
    }

    gboolean group_clipped = grouped && !has_transform &&
                             box_ink_within_border_box(b);
    if (group_clipped) {
        double gx, gy, gw, gh;
        ns_box_border_rect(b, &gx, &gy, &gw, &gh);
        cairo_save(cr);
        cairo_rectangle(cr, gx, gy, gw, gh);
        cairo_clip(cr);
    } else if (grouped && !has_transform && !has_sticky && !filter_kw) {
        group_clipped = paint_group_clip(cr, b);
    }
    if (grouped) cairo_push_group(cr);
    if (fl.cr) cr = fl.cr;
    cairo_matrix_t box_cm;
    gboolean have_box_cm = FALSE;
    if (has_transform) {
        cairo_save(cr);
        double bx, by, bw, bh;
        ns_box_border_rect(b, &bx, &by, &bw, &bh);
        double ox, oy, oz;
        box_transform_origin(b, bx, by, bw, bh, NS_CSS_TRANSFORM_ORIGIN,
                             &ox, &oy, &oz);
        ns_mat4 m;
        ns_css_transform_to_mat4(&eff_tf, bw, bh, &m);
        cairo_matrix_t cm;
        cairo_matrix_init(&cm, m.m[0], m.m[4], m.m[1], m.m[5],
                          m.m[3], m.m[7]);
        if (isnan(m.m[0]) || isnan(m.m[4]) || isnan(m.m[1]) ||
            isnan(m.m[5]) || isnan(m.m[3]) || isnan(m.m[7]) ||
            isnan(ox) || isnan(oy)) {
            if (g_dbg_paint_x >= 0)
                g_printerr("[paint-nan-guard] transform <%s>\n",
                           b->dom && b->dom->name ? b->dom->name : "?");
        } else if (fabs(m.m[0] * m.m[5] - m.m[1] * m.m[4]) < 1e-6) {
            cairo_restore(cr);
            if (fl.cr) {
                g_paint_no_cull--;
                cr = fl.outer;
                filter_layer_discard(&fl);
            }
            if (grouped)
                cairo_pattern_destroy(cairo_pop_group(cr));
            if (has_sticky) paint_anchor_leave(cr, saved_anchor_dx, saved_anchor_dy);
            return;
        } else {
            cairo_translate(cr, ox, oy);
            cairo_transform(cr, &cm);
            cairo_translate(cr, -ox, -oy);
            cairo_matrix_t pre, post;
            cairo_matrix_init_translate(&pre, -ox, -oy);
            cairo_matrix_init_translate(&post, ox, oy);
            cairo_matrix_multiply(&box_cm, &pre, &cm);
            cairo_matrix_multiply(&box_cm, &box_cm, &post);
            have_box_cm = TRUE;
        }
    }
    gboolean has_path_clip = FALSE;
    gboolean clip_after_filter = FALSE;
    if ((b->kind == NS_BOX_BLOCK || b->kind == NS_BOX_TABLE ||
         b->kind == NS_BOX_TABLE_CAPTION || b->kind == NS_BOX_TABLE_CELL) &&
        style && style->values[NS_CSS_CLIP_PATH] &&
        style->values[NS_CSS_CLIP_PATH]->kind == NS_CSS_V_KEYWORD &&
        style->values[NS_CSS_CLIP_PATH]->u.keyword &&
        strcmp(style->values[NS_CSS_CLIP_PATH]->u.keyword, "none") != 0) {
        if (fl.cr) {
            clip_after_filter = TRUE;
        } else {
            cairo_save(cr);
            if (apply_box_clip_path(cr, b)) has_path_clip = TRUE;
            else                             cairo_restore(cr);
        }
    }
    if (!box_offscreen && !self_hidden) {
        double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        if (g_dbg_paint_x >= 0)
            cairo_clip_extents(cr, &s0, &s1, &s2, &s3);
        if (b->kind == NS_BOX_BLOCK || b->kind == NS_BOX_TABLE ||
            b->kind == NS_BOX_TABLE_CAPTION ||
            b->kind == NS_BOX_TABLE_ROW || b->kind == NS_BOX_TABLE_CELL ||
            b->kind == NS_BOX_IMAGE || b->kind == NS_BOX_VIDEO ||
            b->kind == NS_BOX_MATH || b->kind == NS_BOX_SVG) {
            paint_block(cr, b);
            if (g_dbg_paint_x >= 0) {
                double t0, t1, t2, t3;
                cairo_clip_extents(cr, &t0, &t1, &t2, &t3);
                if (fabs(t0 - s0) > 0.5 || fabs(t1 - s1) > 0.5 ||
                    fabs(t2 - s2) > 0.5 || fabs(t3 - s3) > 0.5)
                    g_printerr("[block-LEAK] <%s class=%.60s>\n",
                               b->dom && b->dom->name ? b->dom->name : "?",
                               b->dom
                                   ? (ns_element_get_attr(b->dom, "class")
                                          ?: "")
                                   : "");
            }
        }
        if (b->kind == NS_BOX_BLOCK) {
            paint_marker(cr, b);
        }
        if (b->kind == NS_BOX_INLINE) {
            paint_inline(cr, b, highlight);
            if (g_dbg_paint_x >= 0) {
                double t0, t1, t2, t3;
                cairo_clip_extents(cr, &t0, &t1, &t2, &t3);
                if (fabs(t0 - s0) > 0.5 || fabs(t1 - s1) > 0.5 ||
                    fabs(t2 - s2) > 0.5 || fabs(t3 - s3) > 0.5)
                    g_printerr("[inline-LEAK] <%s> text=%.30s\n",
                               b->dom && b->dom->name ? b->dom->name : "?",
                               b->text ? b->text : "");
            }
        }
        if (b->kind == NS_BOX_IMAGE)
            paint_image(cr, b);
        if (b->kind == NS_BOX_VIDEO)
            paint_video(cr, b);
        if (b->kind == NS_BOX_MATH)
            paint_math(cr, b);
        if (b->kind == NS_BOX_SVG)
            paint_svg(cr, b);
    }
    if (!self_hidden && ns_node_is_tag(b->dom, NS_TAG_CANVAS) && g_paint_js) {
        cairo_surface_t *surf = ns_js_canvas_surface(g_paint_js, b->dom);
        if (surf) {
            int sw = cairo_image_surface_get_width(surf);
            int sh = cairo_image_surface_get_height(surf);
            if (sw > 0 && sh > 0) {
                double dx = b->x + b->margin.left + b->border.left + b->padding.left;
                double dy = b->y + b->margin.top  + b->border.top  + b->padding.top;
                double dw = b->content_width > 0 ? b->content_width : sw;
                double dh = b->content_height > 0 ? b->content_height : sh;
                cairo_save(cr);
                cairo_translate(cr, dx, dy);
                cairo_scale(cr, dw / sw, dh / sh);
                cairo_set_source_surface(cr, surf, 0, 0);
                cairo_paint(cr);
                cairo_restore(cr);
            }
        }
    }

    guint n_children = 0;
    for (const ns_box *c = b->first_child; c; c = c->next_sibling)
        n_children++;
    paint_entry entries_buf[64];
    paint_entry *entries = n_children <= G_N_ELEMENTS(entries_buf)
        ? entries_buf : g_new(paint_entry, n_children);
    guint order = 0;
    gboolean any_z = FALSE;
    for (const ns_box *c = b->first_child; c; c = c->next_sibling) {
        paint_entry e;
        e.box = c;
        e.order = order++;
        e.key = box_paint_key(c);
        if (e.key != 0) any_z = TRUE;
        entries[e.order] = e;
    }
    if (any_z)
        qsort(entries, n_children, sizeof(paint_entry), paint_entry_cmp);
    const char *ovx = b->style ? ns_style_keyword(b->style, NS_CSS_OVERFLOW_X) : NULL;
    const char *ovy = b->style ? ns_style_keyword(b->style, NS_CSS_OVERFLOW_Y) : NULL;
    const char *ovs = b->style ? ns_style_keyword(b->style, NS_CSS_OVERFLOW) : NULL;
    if (!ovx) ovx = ovs;
    if (!ovy) ovy = ovs;
    gboolean is_root = (b->parent == NULL) ||
                       (b->dom && b->dom->name &&
                        (ns_node_is_tag(b->dom, NS_TAG_HTML) ||
                         ns_node_is_tag(b->dom, NS_TAG_BODY)));
    gboolean clip_overflow = !is_root &&
                             (ns_overflow_keyword_clips(ovx) || ns_overflow_keyword_clips(ovy));
    if (clip_overflow &&
        (b->kind == NS_BOX_BLOCK || b->kind == NS_BOX_TABLE_CAPTION ||
         b->kind == NS_BOX_TABLE_CELL)) {
        double px = b->x + b->margin.left + b->border.left;
        double py = b->y + b->margin.top  + b->border.top;
        double pw = b->content_width + b->padding.left + b->padding.right;
        double ph = b->content_height + b->padding.top + b->padding.bottom;
        if (pw < 0) pw = 0;
        if (ph < 0) ph = 0;
        if (isnan(px) || isnan(py) || isnan(pw) || isnan(ph)) {
            if (g_dbg_paint_x >= 0)
                g_printerr("[paint-nan-guard] overflow-clip <%s>\n",
                           b->dom && b->dom->name ? b->dom->name : "?");
            px = py = 0; pw = ph = 0;
        }
        const ns_style *bs = b->style;
        gboolean explicit_h = bs &&
            ((bs->values[NS_CSS_MAX_HEIGHT] &&
              (bs->values[NS_CSS_MAX_HEIGHT]->kind == NS_CSS_V_LENGTH ||
               bs->values[NS_CSS_MAX_HEIGHT]->kind == NS_CSS_V_CALC)) ||
             (bs->values[NS_CSS_HEIGHT] &&
              (bs->values[NS_CSS_HEIGHT]->kind == NS_CSS_V_LENGTH ||
               bs->values[NS_CSS_HEIGHT]->kind == NS_CSS_V_CALC)));
        gboolean explicit_w = bs &&
            ((bs->values[NS_CSS_MAX_WIDTH] &&
              (bs->values[NS_CSS_MAX_WIDTH]->kind == NS_CSS_V_LENGTH ||
               bs->values[NS_CSS_MAX_WIDTH]->kind == NS_CSS_V_CALC)) ||
             (bs->values[NS_CSS_WIDTH] &&
              (bs->values[NS_CSS_WIDTH]->kind == NS_CSS_V_LENGTH ||
               bs->values[NS_CSS_WIDTH]->kind == NS_CSS_V_CALC)));
        if (!explicit_w && b->kind == NS_BOX_BLOCK && b->parent &&
            b->parent->style && (!bs || !bs->values[NS_CSS_WIDTH] ||
                                 bs->values[NS_CSS_WIDTH]->kind == NS_CSS_V_KEYWORD)) {
            const ns_css_value *pwv = b->parent->style->values[NS_CSS_WIDTH];
            explicit_w = pwv && (pwv->kind == NS_CSS_V_LENGTH ||
                                 pwv->kind == NS_CSS_V_CALC);
        }
        if ((pw > 0 || explicit_w) && (ph > 0 || explicit_h)) {
            cairo_save(cr);
            corner_radii ov_radii = box_border_radii(b, pw, ph);
            if (!corner_radii_zero(ov_radii))
                rounded_rect_path(cr, px, py, pw, ph, ov_radii);
            else
                cairo_rectangle(cr, px, py, pw, ph);
            cairo_clip(cr);
            if (g_dbg_paint_x >= 0) {
                double ex0, ey0, ex1, ey1;
                cairo_clip_extents(cr, &ex0, &ey0, &ex1, &ey1);
                g_printerr("[paint-clip%s] <%s#%s> rect %.0f,%.0f %.0fx%.0f"
                           " -> clip %.0f,%.0f..%.0f,%.0f\n",
                           (ey1 - ey0 < 1 || ex1 - ex0 < 1) ? "-EMPTY" : "",
                           b->dom && b->dom->name ? b->dom->name : "?",
                           b->dom ? (ns_element_get_attr(b->dom, "id")
                                     ? ns_element_get_attr(b->dom, "id") : "")
                                  : "",
                           px, py, pw, ph, ex0, ey0, ex1, ey1);
            }
            if ((b->scroll_x != 0 || b->scroll_y != 0) &&
                !isnan(b->scroll_x) && !isnan(b->scroll_y))
                cairo_translate(cr, -b->scroll_x, -b->scroll_y);
        } else {
            clip_overflow = FALSE;
        }
    } else {
        clip_overflow = FALSE;
    }
    gboolean own_layer_scope = b->parent == NULL || grouped || has_transform ||
                               clip_overflow || has_path_clip ||
                               box_has_filter(b) ||
                               (b == g_paint_flush_box &&
                                box_is_stacking_context(b));
    GPtrArray *saved_layer_list = NULL;
    GPtrArray *hoisted = NULL;
    if (own_layer_scope) {
        saved_layer_list = g_paint_deferred_list;
        g_paint_deferred_list = NULL;
        g_paint_defer_depth++;
        if (!b->parent) g_paint_any_negative_z = tree_has_negative_z(b);
        hoisted = g_ptr_array_new();
        if (g_paint_any_negative_z) collect_negative_z(b, hoisted);
        if (hoisted->len == 0) {
            g_ptr_array_free(hoisted, TRUE);
            hoisted = NULL;
        }
    }
    if (has_transform || has_sticky) g_paint_no_cull++;
    if (hoisted) {
        g_ptr_array_sort(hoisted, negative_z_cmp);
        if (!g_paint_hoisted)
            g_paint_hoisted = g_hash_table_new(NULL, NULL);
        for (guint i = 0; i < hoisted->len; i++)
            g_hash_table_add(g_paint_hoisted, hoisted->pdata[i]);
        const ns_box *saved_flush = g_paint_flush_box;
        for (guint i = 0; i < hoisted->len; i++) {
            g_paint_flush_box = hoisted->pdata[i];
            paint_walk(cr, hoisted->pdata[i], highlight);
        }
        g_paint_flush_box = saved_flush;
    }
    for (guint i = 0; i < n_children; i++)
        paint_walk(cr, entries[i].box, highlight);
    if (has_transform || has_sticky) g_paint_no_cull--;
    GPtrArray *deferred_mine = NULL;
    if (own_layer_scope) {
        deferred_mine = g_paint_deferred_list;
        g_paint_deferred_list = saved_layer_list;
        g_paint_defer_depth--;
        if (deferred_mine && !clip_overflow && !has_path_clip) {
            if (g_dbg_paint_x >= 0) {
                double fx0, fy0, fx1, fy1;
                cairo_clip_extents(cr, &fx0, &fy0, &fx1, &fy1);
                g_printerr("[paint-flush] owner=<%s#%s> n=%u "
                           "clip=%.0f,%.0f..%.0f,%.0f\n",
                           b->dom && b->dom->name ? b->dom->name : "?",
                           b->dom && ns_element_get_attr(b->dom, "id")
                               ? ns_element_get_attr(b->dom, "id") : "",
                           deferred_mine->len, fx0, fy0, fx1, fy1);
            }
            if (has_transform || has_sticky) g_paint_no_cull++;
            paint_flush_deferred(cr, deferred_mine, highlight);
            if (has_transform || has_sticky) g_paint_no_cull--;
            g_ptr_array_free(deferred_mine, TRUE);
            deferred_mine = NULL;
        }
    }
    const char *sbw_kw = b->style && b->style->values[NS_CSS_SCROLLBAR_WIDTH] &&
        b->style->values[NS_CSS_SCROLLBAR_WIDTH]->kind == NS_CSS_V_KEYWORD
        ? b->style->values[NS_CSS_SCROLLBAR_WIDTH]->u.keyword : NULL;
    gboolean sb_hidden = sbw_kw && strcmp(sbw_kw, "none") == 0;
    double sb_size = (sbw_kw && strcmp(sbw_kw, "thin") == 0) ? 5.0 : 8.0;
    double th_r = 0, th_g = 0, th_b = 0, th_a = 0.40;
    double tk_r = 0, tk_g = 0, tk_b = 0, tk_a = 0.06;
    const char *sbc_kw = b->style && b->style->values[NS_CSS_SCROLLBAR_COLOR] &&
        b->style->values[NS_CSS_SCROLLBAR_COLOR]->kind == NS_CSS_V_KEYWORD
        ? b->style->values[NS_CSS_SCROLLBAR_COLOR]->u.keyword : NULL;
    if (sbc_kw && g_ascii_strcasecmp(sbc_kw, "auto") != 0) {
        char **ct = g_strsplit_set(sbc_kw, " \t", -1);
        int idx = 0;
        for (int i = 0; ct[i] && idx < 2; i++) {
            char *t = g_strstrip(ct[i]);
            guint8 r, g, bb, a;
            if (*t && ns_css_parse_color(t, &r, &g, &bb, &a)) {
                if (idx == 0) { th_r = r/255.0; th_g = g/255.0; th_b = bb/255.0; th_a = a/255.0; }
                else          { tk_r = r/255.0; tk_g = g/255.0; tk_b = bb/255.0; tk_a = a/255.0; }
                idx++;
            }
        }
        g_strfreev(ct);
    }
    if (clip_overflow && b->scrolls && !sb_hidden && !self_hidden &&
        (b->scroll_max_x > 0 || b->scroll_max_y > 0)) {
        double px = b->x + b->margin.left + b->border.left;
        double py = b->y + b->margin.top  + b->border.top;
        double pw = b->content_width + b->padding.left + b->padding.right;
        double ph = b->content_height + b->padding.top + b->padding.bottom;
        if (b->scroll_x != 0 || b->scroll_y != 0)
            cairo_translate(cr, b->scroll_x, b->scroll_y);
        if (b->scroll_max_y > 0 && ph > 16) {
            double track_w = sb_size;
            double track_x = px + pw - track_w - 1.0;
            double track_y = py + 1.0;
            double track_h = ph - 2.0;
            double total_h = ph + b->scroll_max_y;
            double thumb_h = track_h * (ph / total_h);
            if (thumb_h < 16.0) thumb_h = 16.0;
            if (thumb_h > track_h) thumb_h = track_h;
            double thumb_y = track_y +
                (track_h - thumb_h) * (b->scroll_y / b->scroll_max_y);
            cairo_save(cr);
            cairo_set_source_rgba(cr, tk_r, tk_g, tk_b, tk_a);
            cairo_rectangle(cr, track_x, track_y, track_w, track_h);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, th_r, th_g, th_b, th_a);
            cairo_rectangle(cr, track_x + 1, thumb_y, track_w - 2, thumb_h);
            cairo_fill(cr);
            cairo_restore(cr);
        }
        if (b->scroll_max_x > 0 && pw > 16) {
            double track_h = sb_size;
            double track_x = px + 1.0;
            double track_y = py + ph - track_h - 1.0;
            double track_w = pw - 2.0 -
                (b->scroll_max_y > 0 ? sb_size : 0.0);
            double total_w = pw + b->scroll_max_x;
            double thumb_w = track_w * (pw / total_w);
            if (thumb_w < 16.0) thumb_w = 16.0;
            if (thumb_w > track_w) thumb_w = track_w;
            double thumb_x = track_x +
                (track_w - thumb_w) * (b->scroll_x / b->scroll_max_x);
            cairo_save(cr);
            cairo_set_source_rgba(cr, tk_r, tk_g, tk_b, tk_a);
            cairo_rectangle(cr, track_x, track_y, track_w, track_h);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, th_r, th_g, th_b, th_a);
            cairo_rectangle(cr, thumb_x, track_y + 1, thumb_w, track_h - 2);
            cairo_fill(cr);
            cairo_restore(cr);
        }
    }

    const ns_fragment_context *fragment_context = b->fragment_context;
    if (b->kind == NS_BOX_BLOCK && b->style && fragment_context &&
        fragment_context->kind == NS_FRAGMENT_CONTEXT_COLUMNS &&
        fragment_context->fragmentainers->len >= 2) {
        {
            double rule_w = length_or(b->style->values[NS_CSS_COLUMN_RULE_WIDTH], 0);
            const ns_css_value *rstyle =
                b->style->values[NS_CSS_COLUMN_RULE_STYLE];
            gboolean rdrawable = rstyle && rstyle->kind == NS_CSS_V_KEYWORD &&
                rstyle->u.keyword && strcmp(rstyle->u.keyword, "none") != 0 &&
                strcmp(rstyle->u.keyword, "hidden") != 0;
            if (rule_w > 0 && rdrawable) {
                rgba rc = rgba_of(b->style->values[NS_CSS_COLUMN_RULE_COLOR],
                                  0.50, 0.50, 0.50, 1.0);
                cairo_save(cr);
                set_source_rgba(cr, rc);
                cairo_set_line_width(cr, rule_w);
                if (strcmp(rstyle->u.keyword, "dashed") == 0) {
                    double dashes[] = { rule_w * 3, rule_w * 2 };
                    cairo_set_dash(cr, dashes, 2, 0);
                } else if (strcmp(rstyle->u.keyword, "dotted") == 0) {
                    double dashes[] = { rule_w, rule_w };
                    cairo_set_dash(cr, dashes, 2, 0);
                }
                for (guint i = 0;
                     i + 1 < fragment_context->fragmentainers->len; i++) {
                    const ns_fragmentainer *left = &g_array_index(
                        fragment_context->fragmentainers,
                        ns_fragmentainer, i);
                    const ns_fragmentainer *right = &g_array_index(
                        fragment_context->fragmentainers,
                        ns_fragmentainer, i + 1);
                    double rx = (left->x + left->inline_size + right->x) / 2.0;
                    double top = MIN(left->y, right->y);
                    double bottom = MAX(left->y + left->block_size,
                                        right->y + right->block_size);
                    cairo_move_to(cr, rx, top);
                    cairo_line_to(cr, rx, bottom);
                    cairo_stroke(cr);
                }
                cairo_restore(cr);
            }
        }
    }
    if (clip_overflow && deferred_mine) {
        GPtrArray *inside = NULL;
        for (guint i = 0; i < deferred_mine->len;) {
            deferred_capture *cap = g_ptr_array_index(deferred_mine, i);
            if (overflow_clip_contains(b, cap->box)) {
                if (!inside) inside = g_ptr_array_new_with_free_func(g_free);
                g_ptr_array_add(inside, g_ptr_array_steal_index(deferred_mine, i));
            } else {
                i++;
            }
        }
        if (inside) {
            if (has_transform || has_sticky) g_paint_no_cull++;
            paint_flush_deferred(cr, inside, highlight);
            if (has_transform || has_sticky) g_paint_no_cull--;
            g_ptr_array_free(inside, TRUE);
        }
        if (deferred_mine->len == 0) {
            g_ptr_array_free(deferred_mine, TRUE);
            deferred_mine = NULL;
        }
    }
    if (clip_overflow) cairo_restore(cr);
    if (entries != entries_buf) g_free(entries);

    if (has_path_clip) cairo_restore(cr);
    if (deferred_mine) {
        if (g_dbg_paint_x >= 0) {
            double fx0, fy0, fx1, fy1;
            cairo_clip_extents(cr, &fx0, &fy0, &fx1, &fy1);
            g_printerr("[paint-flush-postclip] owner=<%s#%s> n=%u "
                       "clip=%.0f,%.0f..%.0f,%.0f\n",
                       b->dom && b->dom->name ? b->dom->name : "?",
                       b->dom && ns_element_get_attr(b->dom, "id")
                           ? ns_element_get_attr(b->dom, "id") : "",
                       deferred_mine->len, fx0, fy0, fx1, fy1);
        }
        if (has_transform || has_sticky) g_paint_no_cull++;
        paint_flush_deferred(cr, deferred_mine, highlight);
        if (has_transform || has_sticky) g_paint_no_cull--;
        g_ptr_array_free(deferred_mine, TRUE);
    }
    if (hoisted) {
        for (guint i = 0; i < hoisted->len; i++)
            g_hash_table_remove(g_paint_hoisted, hoisted->pdata[i]);
        g_ptr_array_free(hoisted, TRUE);
    }

    if (has_transform) cairo_restore(cr);
    if (fl.cr) {
        g_paint_no_cull--;
        cr = fl.outer;
        if (clip_after_filter) {
            cairo_save(cr);
            cairo_matrix_t outer_m;
            cairo_get_matrix(cr, &outer_m);
            if (have_box_cm) cairo_transform(cr, &box_cm);
            apply_box_clip_path(cr, b);
            cairo_set_matrix(cr, &outer_m);
        }
        filter_layer_end(&fl);
        if (clip_after_filter) cairo_restore(cr);
    }

    if (grouped) {
        cairo_pop_group_to_source(cr);
        cairo_operator_t saved_op = cairo_get_operator(cr);
        if (blend != CAIRO_OPERATOR_OVER) cairo_set_operator(cr, blend);
        cairo_pattern_t *mp = NULL;
        if (mask_grad) {
            double bx = b->x + b->margin.left, by = b->y + b->margin.top;
            double bw = ns_box_border_width(b);
            double bh = ns_box_border_height(b);
            mp = mask_gradient_pattern(&mask_v->u.gradient, bx, by, bw, bh);
        }
        if (mp) {
            if (op < 0.999) {
                cairo_pattern_t *group =
                    cairo_pattern_reference(cairo_get_source(cr));
                cairo_push_group(cr);
                cairo_set_source(cr, group);
                cairo_mask(cr, mp);
                cairo_pop_group_to_source(cr);
                cairo_paint_with_alpha(cr, op);
                cairo_pattern_destroy(group);
            } else {
                cairo_mask(cr, mp);
            }
            cairo_pattern_destroy(mp);
        } else {
            cairo_paint_with_alpha(cr, op);
        }
        if (blend != CAIRO_OPERATOR_OVER) cairo_set_operator(cr, saved_op);
    }
    if (group_clipped) cairo_restore(cr);

    if (has_sticky) paint_anchor_leave(cr, saved_anchor_dx, saved_anchor_dy);
    if (g_dbg_paint_x >= 0) {
        double q0, q1, q2, q3;
        cairo_clip_extents(cr, &q0, &q1, &q2, &q3);
        if (fabs(q0 - dbg_e0) > 0.5 || fabs(q1 - dbg_e1) > 0.5 ||
            fabs(q2 - dbg_e2) > 0.5 || fabs(q3 - dbg_e3) > 0.5)
            g_printerr("[clip-LEAK] <%s#%s class=%.70s kind=%d grp=%d "
                       "tf=%d ov=%d pc=%d st=%d> "
                       "entry=%.0f,%.0f..%.0f,%.0f exit=%.0f,%.0f..%.0f,%.0f\n",
                       b->dom && b->dom->name ? b->dom->name : "?",
                       b->dom && b->dom->kind == NS_NODE_ELEMENT &&
                       ns_element_get_attr(b->dom, "id")
                           ? ns_element_get_attr(b->dom, "id") : "",
                       b->dom && b->dom->kind == NS_NODE_ELEMENT
                           ? (ns_element_get_attr(b->dom, "class") ?: "")
                           : "",
                       (int)b->kind, grouped, has_transform, clip_overflow,
                       has_path_clip, has_sticky,
                       dbg_e0, dbg_e1, dbg_e2, dbg_e3, q0, q1, q2, q3);
    }
}

/* Depth-first search for the first box whose element has the given tag name. */
static const ns_box *
find_element_box_named(const ns_box *b, const char *name)
{
    if (!b) return NULL;
    if (b->dom && b->dom->kind == NS_NODE_ELEMENT && b->dom->name &&
        strcmp(b->dom->name, name) == 0)
        return b;
    for (const ns_box *c = b->first_child; c; c = c->next_sibling) {
        const ns_box *hit = find_element_box_named(c, name);
        if (hit) return hit;
    }
    return NULL;
}

/* TRUE and the color if the box has a non-transparent background-color. */
static gboolean
box_solid_background(const ns_box *b, rgba *out)
{
    const ns_style *s = b ? b->style : NULL;
    if (s && s->values[NS_CSS_BACKGROUND_COLOR] &&
        s->values[NS_CSS_BACKGROUND_COLOR]->kind == NS_CSS_V_COLOR &&
        s->values[NS_CSS_BACKGROUND_COLOR]->u.color.a > 0) {
        *out = rgba_of(s->values[NS_CSS_BACKGROUND_COLOR], 1, 1, 1, 1);
        return TRUE;
    }
    return FALSE;
}

/* Canvas background propagated from the html, else body, background color. */
static gboolean
canvas_background_of(const ns_box *root, rgba *out)
{
    if (!root) return FALSE;
    const ns_box *html = find_element_box_named(root, "html");
    if (box_solid_background(html, out)) return TRUE;
    const ns_box *body = find_element_box_named(root, "body");
    if (box_solid_background(body, out)) return TRUE;
    return FALSE;
}

/* Box of the active modal dialog in the top layer, if any. */
static const ns_box *
top_layer_box(const ns_box *root)
{
    const ns_node *modal = ns_dom_active_modal();
    if (!modal) return NULL;
    return ns_box_find(root, modal);
}

/* Paints the modal top-layer box over everything, with its ::backdrop fill. */
static void
paint_top_layer(cairo_t *cr, const ns_box *root, const char *highlight)
{
    const ns_box *top = top_layer_box(root);
    if (!top) return;
    const ns_style *s = top->style;
    const ns_style *bd = s ? s->backdrop : NULL;
    if (bd && bd->values[NS_CSS_BACKGROUND_COLOR]) {
        rgba c = rgba_of(bd->values[NS_CSS_BACKGROUND_COLOR], 0, 0, 0, 0);
        double x1, y1, x2, y2;
        cairo_clip_extents(cr, &x1, &y1, &x2, &y2);
        cairo_save(cr);
        set_source_rgba(cr, c);
        cairo_rectangle(cr, x1, y1, x2 - x1, y2 - y1);
        cairo_fill(cr);
        cairo_restore(cr);
    }
    const ns_box *saved = g_paint_skip_box;
    const ns_box *saved_flush = g_paint_flush_box;
    g_paint_skip_box = NULL;
    g_paint_flush_box = top;
    paint_walk(cr, top, highlight);
    g_paint_flush_box = saved_flush;
    g_paint_skip_box = saved;
}

/* Draws each open drop-down list recorded by paint_inline again over the
 * finished page, clipped to the list's rectangle so only the list itself is
 * repainted.  Like a native popup it escapes the clips and stacking of the
 * <select>'s ancestors, which hit testing mirrors in ns_box_hit_dom. */
static void
paint_open_dropdowns(cairo_t *cr, const char *highlight)
{
    GArray *list = g_paint_dropdowns;
    g_paint_dropdowns = NULL;
    g_paint_root_cr = NULL;
    if (!list) return;
    g_paint_dropdown_pass = TRUE;
    for (guint i = 0; i < list->len; i++) {
        const paint_dropdown *d = &g_array_index(list, paint_dropdown, i);
        cairo_save(cr);
        cairo_set_matrix(cr, &d->ctm);
        cairo_rectangle(cr, d->x, d->y, d->w, d->h);
        cairo_clip(cr);
        paint_inline(cr, d->box, highlight);
        cairo_restore(cr);
    }
    g_paint_dropdown_pass = FALSE;
    g_array_free(list, TRUE);
}

/* Starts recording open drop-down lists painted on cr. */
static void
paint_open_dropdowns_begin(cairo_t *cr)
{
    if (g_paint_dropdowns) g_array_free(g_paint_dropdowns, TRUE);
    g_paint_dropdowns = g_array_new(FALSE, FALSE, sizeof(paint_dropdown));
    g_paint_root_cr = cr;
}

/* Paints a box tree: canvas background, main tree, then the top layer. */
void
ns_paint(cairo_t *cr, const ns_box *root, const char *highlight_query)
{
    ns_paint_list_ordinals_begin();
    rgba bg = { 254.0 / 255, 254.0 / 255, 254.0 / 255, 1 };
    canvas_background_of(root, &bg);
    cairo_save(cr);
    set_source_rgba(cr, bg);
    cairo_paint(cr);
    cairo_restore(cr);
    paint_cache_clip(cr);
    paint_open_dropdowns_begin(cr);
    g_paint_skip_box = top_layer_box(root);
    paint_walk(cr, root, highlight_query);
    g_paint_skip_box = NULL;
    paint_top_layer(cr, root, highlight_query);
    paint_open_dropdowns(cr, highlight_query);
    g_paint_have_clip = FALSE;
    g_paint_have_viewport = FALSE;
    ns_paint_list_ordinals_end();
}

/* Like ns_paint, but also highlights the given text selection. */
void
ns_paint_with_selection(cairo_t *cr, const ns_box *root,
                        const char *highlight_query,
                        const struct ns_selection *sel)
{
    ns_paint_list_ordinals_begin();
    rgba bg = { 254.0 / 255, 254.0 / 255, 254.0 / 255, 1 };
    canvas_background_of(root, &bg);
    cairo_save(cr);
    set_source_rgba(cr, bg);
    cairo_paint(cr);
    cairo_restore(cr);
    paint_cache_clip(cr);
    g_paint_sel_runs = ns_selection_ranges(root, sel);
    paint_open_dropdowns_begin(cr);
    g_paint_skip_box = top_layer_box(root);
    paint_walk(cr, root, highlight_query);
    g_paint_skip_box = NULL;
    paint_top_layer(cr, root, highlight_query);
    paint_open_dropdowns(cr, highlight_query);
    g_clear_pointer(&g_paint_sel_runs, g_hash_table_destroy);
    g_paint_have_clip = FALSE;
    g_paint_have_viewport = FALSE;
    ns_paint_list_ordinals_end();
}
