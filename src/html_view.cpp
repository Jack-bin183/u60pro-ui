/*
 * html_view.cpp - render an HTML/CSS page to the RGB565 framebuffer using
 * litehtml (layout/CSS) + FreeType (text). devui becomes a thin HTML shell:
 * the UI is authored in ui/index.html, this draws it.
 *
 * No JavaScript; CSS grid is unsupported by litehtml (falls back to block).
 *
 * SPDX-License-Identifier: MIT
 */
#include <litehtml.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include <map>

/* PNG/JPEG decoding for load_image/draw_image (vendored, header-only). */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "../third_party/stb/stb_image.h"

using namespace litehtml;

/* ---- target framebuffer (shared with drm_disp, 180° rotated panel) ---- */
static uint16_t *g_fb;
static int g_w, g_h, g_pitch_px, g_rotate = 1;

static inline void put_px(int x, int y, int r, int g, int b, int a)
{
    if (x < 0 || y < 0 || x >= g_w || y >= g_h || a <= 0) return;
    int dx = g_rotate ? (g_w - 1 - x) : x;
    int dy = g_rotate ? (g_h - 1 - y) : y;
    uint16_t *p = &g_fb[dy * g_pitch_px + dx];
    if (a < 255) {
        uint16_t o = *p;
        int orr = ((o >> 11) & 0x1F) << 3, og = ((o >> 5) & 0x3F) << 2, ob = (o & 0x1F) << 3;
        r = (r * a + orr * (255 - a)) / 255;
        g = (g * a + og * (255 - a)) / 255;
        b = (b * a + ob * (255 - a)) / 255;
    }
    *p = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* ---- FreeType ---- */
static FT_Library g_ft;
static FT_Face    g_face;

struct ft_font { int size; int ascent, descent, height; };

/* UI base dir (for <link> CSS / images) and last-clicked anchor href. */
static std::string g_ui_dir = "/data/ui";
static std::string g_clicked;

static unsigned utf8_next(const char *&s)
{
    unsigned c = (unsigned char)*s++;
    if (c < 0x80) return c;
    int n = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : 1;
    c &= (0x3F >> n);
    while (n-- && (*s & 0xC0) == 0x80) c = (c << 6) | (*s++ & 0x3F);
    return c;
}

/* Coverage (0..1) of pixel center (px,py) inside a per-corner rounded rect
 * [X1,X2) x [Y1,Y2). Corner radii are in CSS order tl,tr,br,bl. The straight
 * edges are crisp; only the corner arcs are anti-aliased. */
static double rrect_cov(int px, int py, int X1, int Y1, int X2, int Y2,
                        int tl, int tr, int br, int bl)
{
    if (px < X1 || px >= X2 || py < Y1 || py >= Y2) return 0.0;
    int r = 0, cx = 0, cy = 0;
    if      (tl > 0 && px < X1 + tl && py < Y1 + tl) { r = tl; cx = X1 + tl; cy = Y1 + tl; }
    else if (tr > 0 && px >= X2 - tr && py < Y1 + tr) { r = tr; cx = X2 - tr; cy = Y1 + tr; }
    else if (br > 0 && px >= X2 - br && py >= Y2 - br) { r = br; cx = X2 - br; cy = Y2 - br; }
    else if (bl > 0 && px < X1 + bl && py >= Y2 - bl) { r = bl; cx = X1 + bl; cy = Y2 - bl; }
    else return 1.0;   /* straight zone, fully inside the box */
    double dx = px + 0.5 - cx, dy = py + 0.5 - cy;
    double cov = (double)r - std::sqrt(dx * dx + dy * dy) + 0.5;   /* 1px AA band */
    return cov < 0 ? 0.0 : cov > 1 ? 1.0 : cov;
}

/* Interpolate a gradient color at t (0..1) across litehtml's normalized stops. */
static web_color grad_color(const std::vector<background_layer::color_point> &cp, float t)
{
    if (cp.empty()) return web_color(0, 0, 0, 0);
    if (t <= cp.front().offset) return cp.front().color;
    if (t >= cp.back().offset)  return cp.back().color;
    for (size_t i = 1; i < cp.size(); i++) {
        if (t <= cp[i].offset) {
            const web_color &a = cp[i - 1].color, &b = cp[i].color;
            float span = cp[i].offset - cp[i - 1].offset;
            float f = span > 1e-6f ? (t - cp[i - 1].offset) / span : 0.0f;
            return web_color((int)(a.red   + (b.red   - a.red)   * f + 0.5f),
                             (int)(a.green + (b.green - a.green) * f + 0.5f),
                             (int)(a.blue  + (b.blue  - a.blue)  * f + 0.5f),
                             (int)(a.alpha + (b.alpha - a.alpha) * f + 0.5f));
        }
    }
    return cp.back().color;
}

/* ---- container ---- */
class fb_container : public document_container {
    std::vector<position> m_clip;

    position eff_clip() const {
        position r(0, 0, (pixel_t)g_w, (pixel_t)g_h);
        for (auto &c : m_clip) {
            pixel_t x1 = std::max(r.left(), c.left()), y1 = std::max(r.top(), c.top());
            pixel_t x2 = std::min(r.right(), c.right()), y2 = std::min(r.bottom(), c.bottom());
            r = position(x1, y1, std::max<pixel_t>(0, x2 - x1), std::max<pixel_t>(0, y2 - y1));
        }
        return r;
    }
    void fill(pixel_t fx, pixel_t fy, pixel_t fw, pixel_t fh, web_color c) {
        if (c.alpha == 0) return;
        position cl = eff_clip();
        int x1 = std::max((int)fx, (int)cl.left()),  y1 = std::max((int)fy, (int)cl.top());
        int x2 = std::min((int)(fx + fw), (int)cl.right()), y2 = std::min((int)(fy + fh), (int)cl.bottom());
        for (int y = y1; y < y2; y++)
            for (int x = x1; x < x2; x++)
                put_px(x, y, c.red, c.green, c.blue, c.alpha);
    }

    /* Fill a rect with per-corner rounded corners (CSS order tl,tr,br,bl). */
    void fill_round(pixel_t fx, pixel_t fy, pixel_t fw, pixel_t fh, web_color c,
                    int tl, int tr, int br, int bl) {
        if (c.alpha == 0) return;
        if (tl <= 0 && tr <= 0 && br <= 0 && bl <= 0) { fill(fx, fy, fw, fh, c); return; }
        int X1 = (int)fx, Y1 = (int)fy, X2 = (int)(fx + fw), Y2 = (int)(fy + fh);
        int m = std::min((X2 - X1) / 2, (Y2 - Y1) / 2);   /* clamp radii to half-size */
        if (tl > m) tl = m; if (tr > m) tr = m; if (br > m) br = m; if (bl > m) bl = m;
        position cl = eff_clip();
        int x1 = std::max(X1, (int)cl.left()), y1 = std::max(Y1, (int)cl.top());
        int x2 = std::min(X2, (int)cl.right()), y2 = std::min(Y2, (int)cl.bottom());
        for (int y = y1; y < y2; y++)
            for (int x = x1; x < x2; x++) {
                double cov = rrect_cov(x, y, X1, Y1, X2, Y2, tl, tr, br, bl);
                if (cov > 0) put_px(x, y, c.red, c.green, c.blue, (int)(c.alpha * cov + 0.5));
            }
    }

    /* Stroke a uniform-radius rounded-rect outline of thickness t, drawn inside
     * the box like a CSS border (ring = outer rounded rect minus inner inset). */
    void stroke_round(pixel_t fx, pixel_t fy, pixel_t fw, pixel_t fh, web_color c, int t, int r) {
        if (c.alpha == 0 || t <= 0) return;
        int X1 = (int)fx, Y1 = (int)fy, X2 = (int)(fx + fw), Y2 = (int)(fy + fh);
        int m = std::min((X2 - X1) / 2, (Y2 - Y1) / 2);
        if (r > m) r = m; if (r < 0) r = 0;
        int ri = r - t; if (ri < 0) ri = 0;
        int iX1 = X1 + t, iY1 = Y1 + t, iX2 = X2 - t, iY2 = Y2 - t;
        int has_inner = (iX2 > iX1 && iY2 > iY1);
        position cl = eff_clip();
        int x1 = std::max(X1, (int)cl.left()), y1 = std::max(Y1, (int)cl.top());
        int x2 = std::min(X2, (int)cl.right()), y2 = std::min(Y2, (int)cl.bottom());
        for (int y = y1; y < y2; y++)
            for (int x = x1; x < x2; x++) {
                double co = rrect_cov(x, y, X1, Y1, X2, Y2, r, r, r, r);
                double ci = has_inner ? rrect_cov(x, y, iX1, iY1, iX2, iY2, ri, ri, ri, ri) : 0.0;
                double cov = co - ci;
                if (cov <= 0) continue; if (cov > 1) cov = 1;
                put_px(x, y, c.red, c.green, c.blue, (int)(c.alpha * cov + 0.5));
            }
    }

    /* ---- decoded-image cache (keyed by resolved absolute path) ---- */
    struct cached_img { int w = 0, h = 0; std::vector<uint8_t> rgba; bool ok = false; };
    std::map<std::string, cached_img> m_imgs;

    std::string resolve_img(const char *src) const {
        if (!src || !*src) return std::string();
        if (src[0] == '/') return std::string(src);
        return g_ui_dir + "/" + src;
    }

    /* Bilinear RGBA sample (edge-clamped) at fractional source coord (fx,fy). */
    static void sample_bilinear(const cached_img &im, double fx, double fy, int out[4]) {
        int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
        double dx = fx - x0, dy = fy - y0;
        auto px = [&](int xx, int yy, int ch) -> int {
            if (xx < 0) xx = 0; if (xx >= im.w) xx = im.w - 1;
            if (yy < 0) yy = 0; if (yy >= im.h) yy = im.h - 1;
            return im.rgba[((size_t)yy * im.w + xx) * 4 + ch];
        };
        for (int ch = 0; ch < 4; ch++) {
            double top = px(x0, y0, ch)     * (1 - dx) + px(x0 + 1, y0, ch)     * dx;
            double bot = px(x0, y0 + 1, ch) * (1 - dx) + px(x0 + 1, y0 + 1, ch) * dx;
            out[ch] = (int)(top * (1 - dy) + bot * dy + 0.5);
        }
    }

    /* Fill a gradient: tfn(x,y) -> position 0..1 along the gradient. Clipped to
     * border_box ∩ clip_box ∩ current clip, and masked by border_radius. */
    template <class F>
    void grad_fill(const background_layer &l, const std::vector<background_layer::color_point> &cp, F tfn) {
        if (cp.empty()) return;
        position cl = eff_clip();
        const position &bb = l.border_box;
        int X1 = std::max({ (int)bb.left(),   (int)l.clip_box.left(),   (int)cl.left() });
        int Y1 = std::max({ (int)bb.top(),    (int)l.clip_box.top(),    (int)cl.top() });
        int X2 = std::min({ (int)bb.right(),  (int)l.clip_box.right(),  (int)cl.right() });
        int Y2 = std::min({ (int)bb.bottom(), (int)l.clip_box.bottom(), (int)cl.bottom() });
        const border_radiuses &r = l.border_radius;
        int tl = (int)r.top_left_x, tr = (int)r.top_right_x, br = (int)r.bottom_right_x, bl = (int)r.bottom_left_x;
        int bx1 = (int)bb.left(), by1 = (int)bb.top(), bx2 = (int)bb.right(), by2 = (int)bb.bottom();
        bool rounded = tl || tr || br || bl;
        for (int y = Y1; y < Y2; y++)
            for (int x = X1; x < X2; x++) {
                float t = tfn(x, y); if (t < 0) t = 0; if (t > 1) t = 1;
                web_color c = grad_color(cp, t);
                int a = c.alpha;
                if (rounded) { double cov = rrect_cov(x, y, bx1, by1, bx2, by2, tl, tr, br, bl);
                               if (cov <= 0) continue; if (cov < 1) a = (int)(a * cov); }
                if (a > 0) put_px(x, y, c.red, c.green, c.blue, a);
            }
    }

public:
    uint_ptr create_font(const font_description &d, const document *, font_metrics *fm) override {
        auto *f = new ft_font();
        f->size = (int)d.size;
        FT_Set_Pixel_Sizes(g_face, 0, f->size);
        f->ascent  = g_face->size->metrics.ascender >> 6;
        f->descent = -(g_face->size->metrics.descender >> 6);
        f->height  = g_face->size->metrics.height >> 6;
        if (fm) {
            fm->font_size = d.size;
            fm->ascent = f->ascent; fm->descent = f->descent;
            fm->height = f->height ? f->height : f->size;
            fm->x_height = f->size / 2; fm->ch_width = f->size / 2;
            fm->draw_spaces = true;
        }
        return (uint_ptr)f;
    }
    void delete_font(uint_ptr h) override { delete (ft_font *)h; }

    pixel_t text_width(const char *text, uint_ptr h) override {
        auto *f = (ft_font *)h;
        FT_Set_Pixel_Sizes(g_face, 0, f->size);
        pixel_t w = 0;
        for (const char *s = text; *s; ) {
            unsigned cp = utf8_next(s);
            if (FT_Load_Char(g_face, cp, FT_LOAD_DEFAULT)) continue;
            w += g_face->glyph->advance.x >> 6;
        }
        return w;
    }

    void draw_text(uint_ptr, const char *text, uint_ptr h, web_color color, const position &pos) override {
        auto *f = (ft_font *)h;
        FT_Set_Pixel_Sizes(g_face, 0, f->size);
        int pen = (int)pos.x;
        int base = (int)pos.y + f->ascent;
        position cl = eff_clip();
        for (const char *s = text; *s; ) {
            unsigned cp = utf8_next(s);
            if (FT_Load_Char(g_face, cp, FT_LOAD_RENDER)) continue;
            FT_GlyphSlot gl = g_face->glyph;
            FT_Bitmap &bm = gl->bitmap;
            int ox = pen + gl->bitmap_left, oy = base - gl->bitmap_top;
            for (int r = 0; r < (int)bm.rows; r++) {
                int yy = oy + r;
                if (yy < (int)cl.top() || yy >= (int)cl.bottom()) continue;
                for (int cx = 0; cx < (int)bm.width; cx++) {
                    int xx = ox + cx;
                    if (xx < (int)cl.left() || xx >= (int)cl.right()) continue;
                    int a = bm.buffer[r * bm.pitch + cx];
                    if (a) put_px(xx, yy, color.red, color.green, color.blue, a * color.alpha / 255);
                }
            }
            pen += gl->advance.x >> 6;
        }
    }

    pixel_t pt_to_px(float pt) const override { return (pixel_t)(pt * 96.0f / 72.0f + 0.5f); }
    pixel_t get_default_font_size() const override { return 16; }
    const char *get_default_font_name() const override { return "sans-serif"; }

    void draw_solid_fill(uint_ptr, const background_layer &layer, const web_color &color) override {
        const position &b = layer.border_box;
        const border_radiuses &r = layer.border_radius;
        fill_round(b.x, b.y, b.width, b.height, color,
                   (int)r.top_left_x, (int)r.top_right_x,
                   (int)r.bottom_right_x, (int)r.bottom_left_x);
    }
    void draw_linear_gradient(uint_ptr, const background_layer &l, const background_layer::linear_gradient &g) override {
        float dx = g.end.x - g.start.x, dy = g.end.y - g.start.y;
        float len2 = dx * dx + dy * dy; if (len2 < 1e-6f) len2 = 1e-6f;
        grad_fill(l, g.color_points, [&](int x, int y) {
            return ((x + 0.5f - g.start.x) * dx + (y + 0.5f - g.start.y) * dy) / len2;
        });
    }
    void draw_radial_gradient(uint_ptr, const background_layer &l, const background_layer::radial_gradient &g) override {
        float rx = g.radius.x > 1e-3f ? g.radius.x : 1e-3f;
        float ry = g.radius.y > 1e-3f ? g.radius.y : 1e-3f;
        grad_fill(l, g.color_points, [&](int x, int y) {
            float nx = (x + 0.5f - g.position.x) / rx, ny = (y + 0.5f - g.position.y) / ry;
            return std::sqrt(nx * nx + ny * ny);
        });
    }
    void draw_conic_gradient(uint_ptr, const background_layer &l, const background_layer::conic_gradient &g) override {
        const float TAU = 6.2831853f;
        grad_fill(l, g.color_points, [&](int x, int y) {       /* 0=top, clockwise */
            float ang = std::atan2((float)(x + 0.5f - g.position.x), -(float)(y + 0.5f - g.position.y));
            float t = (ang - g.angle * (TAU / 360.0f)) / TAU;
            return t - std::floor(t);
        });
    }

    void draw_borders(uint_ptr, const borders &b, const position &p, bool) override {
        /* Uniform width + color + a corner radius -> draw one rounded outline so
         * the border follows the rounded fill instead of poking square corners. */
        int rad = (int)b.radius.top_left_x;
        int tw = (int)b.top.width;
        int uniform = tw > 0 && b.top.style != border_style_none &&
                      (int)b.bottom.width == tw && (int)b.left.width == tw && (int)b.right.width == tw;
        if (rad > 0 && uniform) {
            stroke_round(p.x, p.y, p.width, p.height, b.top.color, tw, rad);
            return;
        }
        if (b.top.width > 0    && b.top.style    != border_style_none) fill(p.x, p.y, p.width, b.top.width, b.top.color);
        if (b.bottom.width > 0 && b.bottom.style != border_style_none) fill(p.x, p.bottom() - b.bottom.width, p.width, b.bottom.width, b.bottom.color);
        if (b.left.width > 0   && b.left.style   != border_style_none) fill(p.x, p.y, b.left.width, p.height, b.left.color);
        if (b.right.width > 0  && b.right.style  != border_style_none) fill(p.right() - b.right.width, p.y, b.right.width, p.height, b.right.color);
    }

    void draw_list_marker(uint_ptr, const list_marker &) override {}

    /* images: decode PNG/JPEG via stb, cache by path, blit bilinear-scaled into
     * the layer box, alpha-composited and masked by border_radius. Single tile
     * (no background-repeat tiling); covers <img> and non-repeating backgrounds. */
    void load_image(const char *src, const char *, bool) override {
        std::string key = resolve_img(src);
        if (key.empty() || m_imgs.count(key)) return;
        cached_img im; int n = 0;
        unsigned char *d = stbi_load(key.c_str(), &im.w, &im.h, &n, 4);
        if (d) { im.rgba.assign(d, d + (size_t)im.w * im.h * 4); im.ok = true; stbi_image_free(d); }
        m_imgs[key] = std::move(im);
    }
    void get_image_size(const char *src, const char *base, size &sz) override {
        std::string key = resolve_img(src);
        auto it = m_imgs.find(key);
        if (it == m_imgs.end()) { load_image(src, base, false); it = m_imgs.find(key); }
        if (it != m_imgs.end() && it->second.ok) { sz.width = it->second.w; sz.height = it->second.h; }
        else { sz.width = sz.height = 0; }
    }
    void draw_image(uint_ptr, const background_layer &l, const std::string &url, const std::string &) override {
        auto it = m_imgs.find(resolve_img(url.c_str()));
        if (it == m_imgs.end() || !it->second.ok) return;
        const cached_img &im = it->second;
        const position &ob = l.origin_box;
        if (ob.width <= 0 || ob.height <= 0) return;
        position cl = eff_clip();
        int X1 = std::max({ (int)ob.left(),   (int)l.clip_box.left(),   (int)cl.left() });
        int Y1 = std::max({ (int)ob.top(),    (int)l.clip_box.top(),    (int)cl.top() });
        int X2 = std::min({ (int)ob.right(),  (int)l.clip_box.right(),  (int)cl.right() });
        int Y2 = std::min({ (int)ob.bottom(), (int)l.clip_box.bottom(), (int)cl.bottom() });
        const border_radiuses &r = l.border_radius;
        int tl = (int)r.top_left_x, tr = (int)r.top_right_x, br = (int)r.bottom_right_x, bl = (int)r.bottom_left_x;
        bool rounded = tl || tr || br || bl;
        int bx1 = (int)l.border_box.left(), by1 = (int)l.border_box.top();
        int bx2 = (int)l.border_box.right(), by2 = (int)l.border_box.bottom();
        double sx = (double)im.w / ob.width, sy = (double)im.h / ob.height;
        for (int y = Y1; y < Y2; y++)
            for (int x = X1; x < X2; x++) {
                double fx = ((x + 0.5) - ob.left()) * sx - 0.5;
                double fy = ((y + 0.5) - ob.top())  * sy - 0.5;
                int p[4]; sample_bilinear(im, fx, fy, p);
                int a = p[3];
                if (rounded) { double cov = rrect_cov(x, y, bx1, by1, bx2, by2, tl, tr, br, bl);
                               if (cov <= 0) continue; if (cov < 1) a = (int)(a * cov); }
                if (a > 0) put_px(x, y, p[0], p[1], p[2], a);
            }
    }

    void set_clip(const position &pos, const border_radiuses &) override { m_clip.push_back(pos); }
    void del_clip() override { if (!m_clip.empty()) m_clip.pop_back(); }

    void get_viewport(position &v) const override { v = position(0, 0, (pixel_t)g_w, (pixel_t)g_h); }
    void get_media_features(media_features &m) const override {
        m.type = media_type_screen;
        m.width = m.device_width = (pixel_t)g_w;
        m.height = m.device_height = (pixel_t)g_h;
        m.color = 8; m.resolution = 96;
    }
    void get_language(string &, string &) const override {}

    /* trivial stubs */
    void set_caption(const char *) override {}
    void set_base_url(const char *) override {}
    void link(const std::shared_ptr<document> &, const element::ptr &) override {}
    void on_anchor_click(const char *url, const element::ptr &) override { g_clicked = url ? url : ""; }
    void on_mouse_event(const element::ptr &, mouse_event) override {}
    void set_cursor(const char *) override {}
    void transform_text(string &, text_transform) override {}
    void import_css(string &text, const string &url, string &) override {
        std::string path = g_ui_dir + "/" + url;
        FILE *f = fopen(path.c_str(), "rb");
        if (!f) return;
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 0) { text.resize(n); if (fread(&text[0], 1, n, f) != (size_t)n) text.clear(); }
        fclose(f);
    }
    element::ptr create_element(const char *, const string_map &, const std::shared_ptr<document> &) override { return nullptr; }
};

/* ---- C interface for the (C) main harness ---- */
static fb_container   *g_container;
static document::ptr   g_doc;
static int             g_scroll_y;   /* vertical scroll offset (logical px) */

extern "C" void html_view_init(uint16_t *fb, int w, int h, int pitch_px, int rotate, const char *font_path)
{
    g_fb = fb; g_w = w; g_h = h; g_pitch_px = pitch_px; g_rotate = rotate;
    FT_Init_FreeType(&g_ft);
    if (FT_New_Face(g_ft, font_path, 0, &g_face))
        fprintf(stderr, "html_view: cannot load font %s\n", font_path);
    g_container = new fb_container();
}

/* Parse + lay out + paint an HTML string into the framebuffer. Returns height. */
extern "C" int html_view_render_html(const char *html)
{
    g_doc = document::createFromString(html, g_container);
    if (!g_doc) return -1;
    g_doc->render((pixel_t)g_w);
    for (int i = 0; i < g_pitch_px * g_h; i++) g_fb[i] = 0;
    position clip(0, 0, (pixel_t)g_w, (pixel_t)g_h);
    g_doc->draw((uint_ptr)0, 0, -g_scroll_y, &clip);   /* shift up by scroll */
    element::ptr root = g_doc->root();                 /* full content height */
    return root ? (int)root->get_placement().height : g_h;
}

/* Render an overlay on top of the current framebuffer (no clear): the body must
 * be transparent so only its boxes paint. g_doc is set to the overlay so taps
 * hit it. Used for modal dialogs. */
extern "C" int html_view_render_overlay(const char *html)
{
    g_doc = document::createFromString(html, g_container);
    if (!g_doc) return -1;
    g_doc->render((pixel_t)g_w);
    position clip(0, 0, (pixel_t)g_w, (pixel_t)g_h);
    g_doc->draw((uint_ptr)0, 0, 0, &clip);
    return 0;
}

/* Render into a plain logical W*H RGB565 buffer (no rotation) for animations. */
extern "C" int html_view_render_to(uint16_t *buf, const char *html)
{
    uint16_t *sfb = g_fb; int sp = g_pitch_px, sr = g_rotate;
    g_fb = buf; g_pitch_px = g_w; g_rotate = 0;
    int hh = html_view_render_html(html);
    g_fb = sfb; g_pitch_px = sp; g_rotate = sr;
    return hh;
}

extern "C" void html_view_set_uidir(const char *d) { g_ui_dir = d; }
extern "C" void html_view_set_scroll(int y) { g_scroll_y = y < 0 ? 0 : y; }

/* Render the full page (no rotation, no clip to 480) into a tall W*bufh logical
 * buffer, for smooth windowed scrolling. Returns content height. */
extern "C" int html_view_render_tall(uint16_t *buf, const char *html, int bufh)
{
    uint16_t *sfb = g_fb; int sh = g_h, sp = g_pitch_px, sr = g_rotate, ssc = g_scroll_y;
    g_fb = buf; g_h = bufh; g_pitch_px = g_w; g_rotate = 0; g_scroll_y = 0;
    int hh = html_view_render_html(html);
    g_fb = sfb; g_h = sh; g_pitch_px = sp; g_rotate = sr; g_scroll_y = ssc;
    return hh;
}

/* Fill a rect directly (used for the scrollbar overlay). */
extern "C" void html_view_fill_rect(int x, int y, int w, int h, int r, int g, int b, int a)
{
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++)
            put_px(xx, yy, r, g, b, a);
}

/* Hit-test a tap; returns the clicked anchor href ("" if none). */
extern "C" const char *html_view_click(float x, float y)
{
    g_clicked.clear();
    if (g_doc) {
        position::vector rb;
        float yy = y + g_scroll_y;   /* content is shifted up by scroll */
        g_doc->on_lbutton_down(x, yy, x, yy, rb);
        g_doc->on_lbutton_up(x, yy, x, yy, rb);
    }
    return g_clicked.c_str();
}

/* ---- custom chart drawing: native polylines into a litehtml placeholder ----
 * Flow: render the page (which lays out an empty <div id="chart-..">), query the
 * div's box with html_view_rect(), then draw series into it with html_view_polyline().
 * Coords are logical (pre-rotation); put_px maps to the panel. */

/* Bresenham line, thick px wide, clipped to [rx,rx+rw) x [ry,ry+rh). */
static void chart_line(int x0, int y0, int x1, int y1,
                       int rx, int ry, int rw, int rh, int r, int g, int b, int thick)
{
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        for (int ty = 0; ty < thick; ty++)
            for (int tx = 0; tx < thick; tx++) {
                int px = x0 + tx, py = y0 + ty;
                if (px >= rx && px < rx + rw && py >= ry && py < ry + rh)
                    put_px(px, py, r, g, b, 255);
            }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* Find an element by CSS selector and return its laid-out box. 1 if found. */
extern "C" int html_view_rect(const char *sel, int *x, int *y, int *w, int *h)
{
    if (!g_doc) return 0;
    element::ptr root = g_doc->root();
    if (!root) return 0;
    element::ptr el = root->select_one(sel);
    if (!el) return 0;
    position p = el->get_placement();
    *x = (int)p.x; *y = (int)p.y - g_scroll_y; *w = (int)p.width; *h = (int)p.height;
    return (*w > 1 && *h > 1);
}

/* Draw a value series as a polyline inside the rect. vals normalized by
 * [vmin,vmax]; top = vmax. fill_a>0 fills the area under the line at that alpha. */
extern "C" void html_view_polyline(int x, int y, int w, int h,
                                   const int *vals, int n, int vmin, int vmax,
                                   int r, int g, int b, int thick, int fill_a)
{
    if (n <= 0 || w <= 1 || h <= 1) return;
    if (vmax <= vmin) vmax = vmin + 1;

    if (fill_a > 0) {
        for (int col = 0; col < w; col++) {
            double t = (n > 1) ? (double)col / (w - 1) * (n - 1) : 0.0;
            int i0 = (int)t; double fr = t - i0;
            int v0 = vals[i0], v1 = (i0 + 1 < n) ? vals[i0 + 1] : v0;
            double v = v0 + (v1 - v0) * fr;
            if (v < vmin) v = vmin; if (v > vmax) v = vmax;
            int py = y + (h - 1) - (int)((v - vmin) * (h - 1) / (vmax - vmin));
            for (int yy = py; yy < y + h; yy++) put_px(x + col, yy, r, g, b, fill_a);
        }
    }

    int px = 0, py = 0;
    for (int i = 0; i < n; i++) {
        int v = vals[i]; if (v < vmin) v = vmin; if (v > vmax) v = vmax;
        int cx = x + (n > 1 ? i * (w - 1) / (n - 1) : 0);
        int cy = y + (h - 1) - (int)((long)(v - vmin) * (h - 1) / (vmax - vmin));
        if (i > 0) chart_line(px, py, cx, cy, x, y, w, h, r, g, b, thick);
        px = cx; py = cy;
    }
}
