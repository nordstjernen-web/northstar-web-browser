/* Northstar Web Browser — layout box tree types and API: boxes, inline runs, fragmentainers.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef NS_LAYOUT_H
#define NS_LAYOUT_H

#include <glib.h>

#include "css.h"
#include "dom.h"

G_BEGIN_DECLS

typedef enum ns_box_kind {
    NS_BOX_BLOCK,
    NS_BOX_INLINE,
    NS_BOX_TEXT,
    NS_BOX_IMAGE,
    NS_BOX_TABLE,
    NS_BOX_TABLE_CAPTION,
    NS_BOX_TABLE_ROW,
    NS_BOX_TABLE_CELL,
    NS_BOX_VIDEO,
    NS_BOX_MATH,
    NS_BOX_SVG,
} ns_box_kind;

const char *ns_box_kind_name(ns_box_kind k);

typedef struct ns_edges {
    double top, right, bottom, left;
} ns_edges;

typedef struct ns_link_range {
    gsize start;
    gsize len;
    char *href;
    char *target;
    const ns_node *dom;
} ns_link_range;

typedef enum ns_inline_attr_kind {
    NS_INLINE_BOLD,
    NS_INLINE_ITALIC,
    NS_INLINE_MONOSPACE,
    NS_INLINE_UNDERLINE,
    NS_INLINE_OVERLINE,
    NS_INLINE_STRIKETHROUGH,
    NS_INLINE_INPUT_FIELD,
    NS_INLINE_INPUT_FIELD_FOCUSED,
    NS_INLINE_BUTTON,
    NS_INLINE_CHECKBOX,
    NS_INLINE_CHECKBOX_CHECKED,
    NS_INLINE_RADIO,
    NS_INLINE_RADIO_CHECKED,
    NS_INLINE_PROGRESS,
    NS_INLINE_METER,
    NS_INLINE_FONT_SIZE,
    NS_INLINE_FONT_WEIGHT,
    NS_INLINE_FONT_STRETCH,
    NS_INLINE_FONT_FEATURES,
    NS_INLINE_FONT_VARIATIONS,
    NS_INLINE_COLOR,
    NS_INLINE_FONT_FAMILY,
    NS_INLINE_BG_COLOR,
    NS_INLINE_RISE,
    NS_INLINE_UPRIGHT,
    NS_INLINE_SMALL_CAPS,
    NS_INLINE_CARET,
    NS_INLINE_SELECTION,
    NS_INLINE_COMPOSITION,
    NS_INLINE_ELEMENT,
    NS_INLINE_SPELLCHECK,
} ns_inline_attr_kind;

typedef struct ns_inline_attr {
    ns_inline_attr_kind kind;
    gsize start;
    gsize len;
    double font_size_px;
    double rise_px;
    int font_weight;
    int font_stretch;
    int font_kerning;
    const char *font_ligatures;
    const char *font_features;
    const char *font_variations;
    double box_w, box_h;
    gboolean native_chrome;
    guint8 r, g, b, a;
    const char *family;
    const ns_node *dom;
    const ns_style *style;
    const char *bg_image_src;
    void *bg_image;
    /* Single-line text fields: value_len bytes starting value_off bytes into
     * this attr's range show the value from codepoint value_skip_cps on (it
     * scrolls when longer than the field). value_shown is FALSE for a
     * placeholder or empty field. */
    gboolean value_shown;
    gsize value_off, value_len;
    glong value_skip_cps;
} ns_inline_attr;

typedef struct ns_inline_atomic {
    gsize byte_off;
    struct ns_box *box;
    double owner_offset_x;
    double owner_offset_y;
    double relative_x;
    double relative_y;
} ns_inline_atomic;

typedef struct ns_box_media {
    char  *image_src;
    void  *image;
    char  *bg_image_src;
    void  *bg_image;
    char  *marker_image_src;
    void  *marker_image;
    char  *border_image_src;
    void  *border_image;
    GPtrArray *bg_layer_srcs;
    GPtrArray *bg_layer_images;
    char  *video_src;
    void  *video;
    char  *video_poster;
    char  *video_audio_src;
    gboolean declared_image_size;
    gboolean intrinsic_ratio_only;
    double   image_density;
} ns_box_media;

typedef enum ns_fragment_context_kind {
    NS_FRAGMENT_CONTEXT_COLUMNS,
} ns_fragment_context_kind;

typedef struct ns_fragmentainer {
    double x, y;
    double inline_size, block_size;
} ns_fragmentainer;

typedef struct ns_fragment_context {
    ns_fragment_context_kind kind;
    GArray *fragmentainers;
} ns_fragment_context;

typedef struct ns_grid_track_edges {
    double start, end;
} ns_grid_track_edges;

typedef struct ns_box {
    ns_box_kind kind;
    const ns_node  *dom;
    const ns_style *style;

    double x, y;

    double content_width, content_height;
    double first_baseline;
    double definite_height;
    double measured_content_height;
    double cb_height_override;
    double cb_width_override;
    double flex_main_size;
    gboolean has_flex_main;
    gboolean is_rendered_legend;
    double paint_top, paint_bottom;
    ns_edges margin, padding, border;

    double scroll_x, scroll_y;
    double scroll_max_x, scroll_max_y;
    gboolean scrolls;

    char *text;

    const ns_style *inline_layout_cache_style;
    double inline_layout_cache_width;
    double inline_layout_cache_height;
    gboolean inline_layout_cache_valid;
    int vertical_wm;
    int text_orient;
    const ns_style *inline_natural_cache_style;
    double inline_natural_cache_width;
    gboolean inline_natural_cache_valid;
    const ns_style *inline_min_cache_style;
    double inline_min_cache_width;
    gboolean inline_min_cache_valid;

    void *paint_layout;

    GArray *links;
    GArray *attrs;
    GArray *inline_atomics;
    GArray *table_col_hints;
    GArray *grid_col_tracks;
    GArray *grid_row_tracks;
    int grid_explicit_cols;
    int grid_explicit_rows;

    ns_box_media *media;
    GHashTable   *svg_styles;

    int colspan;
    int rowspan;
    ns_fragment_context *fragment_context;

    struct ns_box *parent;
    struct ns_box *first_child;
    struct ns_box *last_child;
    struct ns_box *next_sibling;
} ns_box;

/* Width of the box's border box: content plus padding plus border. */
static inline double
ns_box_border_width(const ns_box *b)
{
    return b->content_width + b->padding.left + b->padding.right +
           b->border.left + b->border.right;
}

/* Height of the box's border box: content plus padding plus border. */
static inline double
ns_box_border_height(const ns_box *b)
{
    return b->content_height + b->padding.top + b->padding.bottom +
           b->border.top + b->border.bottom;
}

/* Border-box rectangle of a box in layout coordinates (position plus margins). */
static inline void
ns_box_border_rect(const ns_box *b, double *x, double *y, double *w, double *h)
{
    *x = b->x + b->margin.left;
    *y = b->y + b->margin.top;
    *w = ns_box_border_width(b);
    *h = ns_box_border_height(b);
}

struct _PangoAttrList;
struct _PangoLayout;
void ns_inline_apply_atomic_shapes(struct _PangoAttrList *list, const ns_box *box);
void ns_inline_layout_set_attrs(struct _PangoLayout *layout,
                                struct _PangoAttrList *list, const ns_box *box);
double ns_text_indent_px(const ns_style *s, double basis);
double ns_control_css_extra_w(const ns_node *dom, const ns_style *s);
/* Border-box width of an inline form control from its CSS width, else its measured width. */
double ns_inline_control_width(const ns_inline_attr *r, const ns_box *box);

void ns_box_free(ns_box *box);

double ns_box_max_bottom(const ns_box *root, double seed);

gboolean ns_box_fieldset_legend_gap(const ns_box *fieldset, double *border_inset,
                                    double *gap_x0, double *gap_x1,
                                    double *gap_y0, double *gap_y1);

void ns_paint_drop_box_cache(ns_box *box);

struct ns_image_cache;
ns_box *ns_layout_build(const ns_node *doc, GHashTable *styles,
                        double viewport_width,
                        const ns_node *focused_input,
                        gsize focused_caret_byte,
                        gsize focused_sel_anchor_byte,
                        struct ns_image_cache *image_cache,
                        const char *base_url);

gboolean ns_layout_frame_viewport(const ns_node *frame, double *w, double *h);

gboolean ns_layout_reads_label_attr(const ns_node *n, const char *name);
gboolean ns_overflow_keyword_clips(const char *overflow);
gboolean ns_style_has_box_paint(const ns_style *s);

typedef struct ns_progress_state {
    gboolean determinate;
    double max;
    double value;
    double frac;
} ns_progress_state;

typedef struct ns_meter_state {
    double min;
    double max;
    double value;
    double low;
    double high;
    double optimum;
    double frac;
    int quality;
} ns_meter_state;

ns_progress_state ns_progress_state_for(const ns_node *n);
ns_meter_state    ns_meter_state_for(const ns_node *n);
void              ns_meter_quality_rgb(int quality, guint8 rgb[3]);

typedef struct ns_layout_restyle_plan ns_layout_restyle_plan;
ns_layout_restyle_plan *ns_layout_restyle_plan_new(ns_box *root,
                                                   GHashTable *styles,
                                                   GHashTable *old_to_new,
                                                   GHashTable *moved);
const GPtrArray *ns_layout_restyle_plan_changed(
    const ns_layout_restyle_plan *plan);
void ns_layout_restyle_apply(ns_layout_restyle_plan *plan);
void ns_layout_restyle_plan_free(ns_layout_restyle_plan *plan);

char *ns_layout_diff(const ns_box *a, const ns_box *b);

void ns_layout_set_open_select(const ns_node *select);
void ns_layout_set_datalist_open(gboolean open);
char *ns_vertical_stack_text(const char *text);

void ns_layout_collect_images(const ns_box *root, GPtrArray *out_boxes);
void ns_layout_collect_videos(const ns_box *root, GPtrArray *out_boxes);

const char *ns_box_hit_link(const ns_box *root, double x, double y);
void ns_layout_set_composition(gsize start, gsize len);
gboolean ns_box_caret_rect(const ns_box *root, double *x, double *y, double *h);
gboolean ns_box_text_field_caret_at(const ns_box *root, double x, double y,
                                    const ns_node *field, gboolean clamp,
                                    glong *out_cp);

const ns_box *ns_box_hit_test(const ns_box *root, double x, double y);
/* Depth-first search for the first box generated by a DOM node. */
const ns_box *ns_box_find(const ns_box *root, const ns_node *node);
gboolean ns_box_clips_out_point(const ns_box *b, double x, double y);
void ns_box_set_hit_viewport(double scroll_x, double scroll_y);
gboolean ns_box_is_fixed(const ns_box *b);
void ns_box_sticky_offset(const ns_box *b, double vp_x0, double vp_y0,
                          double vp_x1, double vp_y1,
                          double *out_dx, double *out_dy);
void ns_box_hit_offset(const ns_box *b, double *dx, double *dy);
const ns_node *ns_box_hit_dom(const ns_box *root, double x, double y);
GPtrArray *ns_box_hit_dom_stack(const ns_box *root, double x, double y);

ns_box *ns_box_hit_scrollable(ns_box *root, double x, double y);

void ns_box_scroll_snap(ns_box *scroller);
void ns_box_scroll_snap_from(ns_box *scroller, double prev_x, double prev_y);

gboolean ns_box_scroll_snap_viewport(ns_box *root, const ns_style *s,
                                     double viewport_w, double viewport_h,
                                     double max_x, double max_y,
                                     double prev_x, double prev_y,
                                     double *x, double *y);
ns_box *ns_box_hit_scrollbar(ns_box *root, double x, double y,
                             double *lx, double *ly);

gboolean ns_box_inline_rect_for_dom(const ns_box *root, const ns_node *target,
                                    double *x, double *y,
                                    double *w, double *h);

char *ns_img_chosen_url(const ns_node *n);
double ns_img_chosen_density(const ns_node *n);

guint ns_box_count_matches(const ns_box *root, const char *needle,
                           gboolean case_sensitive);

const ns_box *ns_box_first_match_below(const ns_box *root,
                                       const char *needle,
                                       double y_threshold,
                                       gboolean case_sensitive);

const ns_box *ns_box_first_match_above(const ns_box *root,
                                       const char *needle,
                                       double y_threshold,
                                       gboolean case_sensitive);

guint ns_box_match_ordinal(const ns_box *root,
                           const char *needle,
                           const ns_box *target,
                           gboolean case_sensitive);

char *ns_layout_grid_resolved_tracks(const ns_box *box, gboolean columns);

G_END_DECLS

#endif
