// compare_core.cpp — see compare_core.h.
#include "compare_core.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

using vips::VImage;

namespace {

// Normalise a vips image to 3-band uint8 RGB (lazily; no pixels computed yet).
VImage to_rgb(VImage img) {
    if (img.format() != VIPS_FORMAT_UCHAR)
        img = img.cast(VIPS_FORMAT_UCHAR);          // usually already uchar (no-op)
    if (vips_image_hasalpha(img.get_image()))
        img = img.flatten();                        // drop alpha over background
    if (img.bands() == 1)
        img = img.colourspace(VIPS_INTERPRETATION_sRGB);  // gray -> 3-band RGB
    if (img.bands() > 3)
        img = img.extract_band(0, VImage::option()->set("n", 3));
    return img;
}

}  // namespace

Layer::Layer(const std::string& path) {
    VImage base = VImage::new_from_file(
        path.c_str(),
        VImage::option()->set("page", 0)->set("access", VIPS_ACCESS_RANDOM));
    try {
        if (base.get_typeof("n-pages") != 0) n = base.get_int("n-pages");
    } catch (...) {
        n = 1;
    }
    if (n < 1) n = 1;
    pages.reserve(n);
    for (int L = 0; L < n; ++L)
        pages.push_back(VImage::new_from_file(
            path.c_str(),
            VImage::option()->set("page", L)->set("access", VIPS_ACCESS_RANDOM)));
    W = pages[0].width();
    H = pages[0].height();
}

Buffer render_layer(Layer& layer, int W0, double cx, double cy, double zoom,
                    int out_w, int out_h) {
    double scale_i = double(layer.W) / double(W0);  // this layer's px per virtual px
    double m = zoom / scale_i;                       // device px per layer px

    // Choose pyramid level: largest downsample ds=2^L with ds <= 1/m.
    int L;
    if (m >= 1.0) {
        L = 0;
    } else {
        L = std::min(layer.n - 1, int(std::floor(std::log2(1.0 / m))));
        if (L < 0) L = 0;
    }
    double ds = std::pow(2.0, L);
    VImage page = layer.pages[L];
    double k = m * ds;  // resize factor: level px -> device px

    VImage scaled = (std::fabs(k - 1.0) < 1e-6)
                        ? page
                        : page.resize(k, VImage::option()->set("kernel",
                                                               VIPS_KERNEL_NEAREST));
    int SW = scaled.width(), SH = scaled.height();

    // Visible virtual window -> device/scaled coords (X = x_v * zoom).
    double vw = out_w / zoom;
    double vh = out_h / zoom;
    double vx0 = cx - vw / 2.0;
    double vy0 = cy - vh / 2.0;
    int X0 = int(std::lround(vx0 * zoom));
    int Y0 = int(std::lround(vy0 * zoom));

    Buffer buf(out_w, out_h, 3);
    int sx0 = std::max(0, X0);
    int sy0 = std::max(0, Y0);
    int sx1 = std::min(SW, X0 + out_w);
    int sy1 = std::min(SH, Y0 + out_h);
    if (sx1 <= sx0 || sy1 <= sy0) return buf;  // nothing visible

    // Crop the visible region, normalise to RGB, and place it into the full
    // (out_w x out_h) frame with a black border in one vips pipeline — this
    // avoids an intermediate host buffer and a manual row-by-row paste.
    VImage region = to_rgb(scaled.extract_area(sx0, sy0, sx1 - sx0, sy1 - sy0));
    int dx = sx0 - X0;
    int dy = sy0 - Y0;
    VImage placed = region.embed(dx, dy, out_w, out_h,
                                 VImage::option()->set("extend", VIPS_EXTEND_BLACK));

    size_t size = 0;
    void* mem = placed.write_to_memory(&size);
    std::memcpy(buf.data.data(), mem, std::min(size, buf.data.size()));
    g_free(mem);
    return buf;
}

// ---- Compare ----
Compare::Compare(const std::string& left_path, const std::string& right_path)
    : left(left_path), right(right_path) {
    W0 = left.W;  // virtual space == left image full-res grid
    H0 = left.H;
}

bool Compare::aspect_mismatch() const {
    double arL = double(left.W) / double(left.H);
    double arR = double(right.W) / double(right.H);
    return std::fabs(arL - arR) > 0.01;
}

Buffer Compare::render_layer_of(Layer& layer, double cx, double cy, double zoom,
                                int out_w, int out_h) {
    return render_layer(layer, W0, cx, cy, zoom, out_w, out_h);
}

Buffer Compare::render(double cx, double cy, double zoom, int out_w, int out_h,
                       const std::string& mode, double frac,
                       const std::string& show) {
    if (mode == "toggle") {
        Layer& layer = (show == "left") ? left : right;
        return render_layer_of(layer, cx, cy, zoom, out_w, out_h);
    }
    // slider: left on the [0..split] columns, right on the rest.
    Buffer l = render_layer_of(left, cx, cy, zoom, out_w, out_h);
    Buffer r = render_layer_of(right, cx, cy, zoom, out_w, out_h);
    int split = std::max(0, std::min(out_w, int(std::lround(frac * out_w))));
    Buffer& out = r;
    for (int y = 0; y < out_h; ++y)
        std::memcpy(&out.data[(size_t(y) * out_w) * 3],
                    &l.data[(size_t(y) * out_w) * 3], size_t(split) * 3);
    return out;
}

// ---- MultiCompare ----
MultiCompare::MultiCompare(const std::vector<std::string>& paths) {
    layers.reserve(paths.size());
    for (const auto& p : paths) layers.emplace_back(p);
    W0 = layers[0].W;
    H0 = layers[0].H;
}

Buffer MultiCompare::render_index(int i, double cx, double cy, double zoom,
                                  int out_w, int out_h) {
    return render_layer(layers[i], W0, cx, cy, zoom, out_w, out_h);
}

bool MultiCompare::any_resampled() const {
    for (const auto& l : layers)
        if (l.W != W0) return true;
    return false;
}

// ---- MaskLayer ----
MaskLayer::MaskLayer(int W0_, int H0_, int work_w) : W0(W0_), H0(H0_) {
    w = std::min(work_w, W0);
    h = std::max(1, int(std::lround(double(H0) * w / W0)));
    scale = double(w) / double(W0);  // mask px per virtual (W0) px
    img_.assign(size_t(w) * h, 0);
}

void MaskLayer::clear() {
    std::fill(img_.begin(), img_.end(), std::uint8_t(0));
    any_painted_ = false;
}

void MaskLayer::set_pixels(const std::vector<std::uint8_t>& px) {
    img_ = px;
    any_painted_ = false;
    for (std::uint8_t v : img_)
        if (v) { any_painted_ = true; break; }
}

void MaskLayer::load_from_file(const std::string& path) {
    // Replace contents from an arbitrary-size mask image (any mode/size),
    // nearest-resized to this mask's canvas and thresholded at >127.
    VImage src = VImage::new_from_file(
        path.c_str(), VImage::option()->set("access", VIPS_ACCESS_SEQUENTIAL));
    src = src.colourspace(VIPS_INTERPRETATION_B_W).cast(VIPS_FORMAT_UCHAR);
    double hscale = double(w) / double(src.width());
    double vscale = double(h) / double(src.height());
    VImage scaled = src.resize(hscale, VImage::option()
                                            ->set("vscale", vscale)
                                            ->set("kernel", VIPS_KERNEL_NEAREST));
    size_t size = 0;
    void* mem = scaled.write_to_memory(&size);
    const std::uint8_t* p = static_cast<const std::uint8_t*>(mem);
    int sw = scaled.width(), sh = scaled.height();
    std::fill(img_.begin(), img_.end(), std::uint8_t(0));
    int cw = std::min(w, sw), ch = std::min(h, sh);
    any_painted_ = false;
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            std::uint8_t v = (p[size_t(y) * sw + x] > 127) ? 255 : 0;
            img_[size_t(y) * w + x] = v;
            if (v) any_painted_ = true;
        }
    g_free(mem);
}

void MaskLayer::save_png(const std::string& path) const {
    VImage out = VImage::new_from_memory(
        const_cast<std::uint8_t*>(img_.data()), img_.size(), w, h, 1,
        VIPS_FORMAT_UCHAR);
    out.pngsave(path.c_str());
}

void MaskLayer::stroke(double x0, double y0, double x1, double y1,
                       double radius_img, bool erase) {
    double s = scale;
    double r = std::max(1.0, std::lround(radius_img * s) * 1.0);
    std::uint8_t val = erase ? 0 : 255;
    if (!erase) any_painted_ = true;
    double ax = x0 * s, ay = y0 * s;  // segment endpoints in mask px
    double bx = x1 * s, by = y1 * s;

    // Fill every mask pixel within `r` of segment [a,b] (a round-capped
    // "capsule"), matching PIL's thick line + round end-cap ellipses.
    int minx = int(std::floor(std::min(ax, bx) - r));
    int maxx = int(std::ceil(std::max(ax, bx) + r));
    int miny = int(std::floor(std::min(ay, by) - r));
    int maxy = int(std::ceil(std::max(ay, by) + r));
    minx = std::max(0, minx);
    miny = std::max(0, miny);
    maxx = std::min(w - 1, maxx);
    maxy = std::min(h - 1, maxy);

    double dx = bx - ax, dy = by - ay;
    double len2 = dx * dx + dy * dy;
    double r2 = r * r;
    for (int py = miny; py <= maxy; ++py) {
        for (int px = minx; px <= maxx; ++px) {
            double t = 0.0;
            if (len2 > 1e-9) {
                t = ((px - ax) * dx + (py - ay) * dy) / len2;
                t = std::max(0.0, std::min(1.0, t));
            }
            double cxp = ax + t * dx, cyp = ay + t * dy;
            double ex = px - cxp, ey = py - cyp;
            if (ex * ex + ey * ey <= r2) img_[size_t(py) * w + px] = val;
        }
    }
}

Buffer MaskLayer::crop_resize(double cx, double cy, double zoom, int out_w,
                              int out_h) const {
    // Nearest-neighbor sample of the mask into the same virtual window that
    // render_layer uses. For each output pixel, map to a virtual coord, then to
    // a mask pixel, and copy it (matches PIL crop + NEAREST resize).
    Buffer buf(out_w, out_h, 1);
    double vw = out_w / zoom, vh = out_h / zoom;
    double vx0 = cx - vw / 2.0, vy0 = cy - vh / 2.0;
    for (int oy = 0; oy < out_h; ++oy) {
        double vy = vy0 + oy / zoom;
        int my = int(std::floor(vy * scale));
        if (my < 0 || my >= h) continue;
        for (int ox = 0; ox < out_w; ++ox) {
            double vx = vx0 + ox / zoom;
            int mx = int(std::floor(vx * scale));
            if (mx < 0 || mx >= w) continue;
            buf.data[size_t(oy) * out_w + ox] = img_[size_t(my) * w + mx];
        }
    }
    return buf;
}
