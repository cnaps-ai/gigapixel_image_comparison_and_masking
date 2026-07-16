// compare_core.h — gigapixel comparison engine (no GUI), C++ port of
// compare_core.py.
//
// Coordinate model
// ----------------
// The LEFT (first) image's full-resolution pixel grid is the shared "virtual"
// space, so images stay aligned even if they differ in size (same aspect
// ratio).
//
//   * center (cx, cy) : virtual coords at the middle of the viewport
//   * zoom            : DEVICE pixels per virtual pixel
//                       (zoom == 1 -> 1 image pixel per physical screen pixel)
//
// For any zoom we pick the pyramid level nearest the target resolution, crop
// only the visible region, and resize it (nearest-neighbor, so no color
// blending) to the device-pixel viewport. Every layer maps virtual x to the
// same device column (X = x * zoom), guaranteeing pixel-accurate alignment.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <vips/vips8>

// Contiguous 8-bit image buffer: `data` is row-major, 3 bytes/pixel (RGB) when
// `channels == 3`, or 1 byte/pixel (grayscale mask) when `channels == 1`.
struct Buffer {
    int w = 0, h = 0, channels = 3;
    std::vector<std::uint8_t> data;
    Buffer() = default;
    Buffer(int w_, int h_, int ch_) : w(w_), h(h_), channels(ch_),
                                      data(size_t(w_) * h_ * ch_, 0) {}
};

// One image as a list of pyramid levels (level 0 = full resolution).
class Layer {
public:
    explicit Layer(const std::string& path);
    int n = 1;
    std::vector<vips::VImage> pages;
    int W = 0, H = 0;
};

// Render `layer`'s visible region into an (out_h, out_w, 3) RGB buffer.
// W0 is the shared virtual-grid width (a reference image's full-res width).
Buffer render_layer(Layer& layer, int W0, double cx, double cy, double zoom,
                    int out_w, int out_h);

class Compare {
public:
    Compare(const std::string& left_path, const std::string& right_path);
    bool aspect_mismatch() const;
    Buffer render_layer_of(Layer& layer, double cx, double cy, double zoom,
                           int out_w, int out_h);
    // mode: "slider" | "toggle";  show: "left" | "right".
    Buffer render(double cx, double cy, double zoom, int out_w, int out_h,
                  const std::string& mode = "slider", double frac = 0.5,
                  const std::string& show = "left");

    Layer left;
    Layer right;
    int W0 = 0, H0 = 0;  // virtual space == left image full-res grid
};

// 2–4 images sharing the first image's full-res grid as the virtual space, for
// a synchronized side-by-side / grid view.
class MultiCompare {
public:
    explicit MultiCompare(const std::vector<std::string>& paths);
    Buffer render_index(int i, double cx, double cy, double zoom, int out_w,
                        int out_h);
    bool any_resampled() const;

    std::vector<Layer> layers;
    int W0 = 0, H0 = 0;
};

// A paintable mask aligned to the shared virtual (left-image) grid, marking
// which regions of the SR output should come from LatticeNet (white=255)
// instead of PiSA-SR (black=0). Held at a modest working resolution.
class MaskLayer {
public:
    MaskLayer(int W0, int H0, int work_w = 4096);
    void clear();
    void load_from_file(const std::string& path);
    void save_png(const std::string& path) const;
    // Paint (or erase) a thick round-capped line between two points given in
    // virtual (W0,H0) coords. radius_img is a brush radius in virtual px.
    void stroke(double x0, double y0, double x1, double y1, double radius_img,
                bool erase);
    // Nearest-neighbor crop into the same virtual window render_layer uses, for
    // overlay display. Returns an (out_h, out_w) single-channel buffer.
    Buffer crop_resize(double cx, double cy, double zoom, int out_w, int out_h) const;

    // Direct pixel access for undo/redo snapshots.
    const std::vector<std::uint8_t>& pixels() const { return img_; }
    void set_pixels(const std::vector<std::uint8_t>& px);

    // True when nothing is painted, so the viewer can skip the overlay pass.
    bool empty() const { return !any_painted_; }

    int W0 = 0, H0 = 0;
    int w = 0, h = 0;
    double scale = 1.0;  // mask px per virtual (W0) px

private:
    std::vector<std::uint8_t> img_;  // w*h, single channel
    bool any_painted_ = false;       // cleared by clear(); set by paint/load
};
