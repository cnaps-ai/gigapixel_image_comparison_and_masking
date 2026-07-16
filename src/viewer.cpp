// viewer.cpp — desktop image comparison for gigapixel images (32K x 32K).
//
// C++ port of viewer.py using Dear ImGui + GLFW + OpenGL (a lightweight
// immediate-mode UI) in place of PyQt6, and libvips in place of pyvips.
//
// Usage:
//     viewer                         # opens a picker for 2-4 images
//     viewer a.png b.png             # two images (slider/toggle/mask)
//     viewer a.png b.png c.png [d]   # 3-4 images (synchronized grid)
//
// Modes (2 images):
//     Slider  — drag the vertical bar to wipe between the two images
//     Toggle  — key 1 = left, key 2 = right, Space = flip
// Zoom: mouse wheel.  Pan: drag the background.
// Fit (F), 1:1 (100%), Native px (0 = 1 image px per screen px).
// Mask editing (M to toggle, 2 images only):
//     Left-drag paint · Right-drag erase · [ / ] brush size ·
//     Ctrl+Z undo · Ctrl+Shift+Z redo · Save Mask writes a PNG.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <vips/vips8>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include <GLFW/glfw3.h>

#if __has_include(<tinyfiledialogs/tinyfiledialogs.h>)
#include <tinyfiledialogs/tinyfiledialogs.h>
#elif __has_include(<tinyfiledialogs.h>)
#include <tinyfiledialogs.h>
#else
#error "tinyfiledialogs.h not found (install via vcpkg: tinyfiledialogs)"
#endif

#include "compare_core.h"
#include "prepare.h"

#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __APPLE__
#include <OpenGL/gl.h>
#else
#include <GL/gl.h>
#endif
// GL_CLAMP_TO_EDGE is a GL 1.2 constant; some <GL/gl.h> (Windows) only expose
// GL 1.1. Define it defensively.
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

namespace fs = std::filesystem;

// -------- file dialog filters --------
static const char* kImgPatterns[] = {"*.png", "*.jpg",  "*.jpeg", "*.tif",
                                     "*.tiff", "*.bmp", "*.webp"};
static const int kImgPatternCount = 7;

// -------- GL texture wrapper --------
struct Tex {
    GLuint id = 0;
    int w = 0, h = 0;
    // `smooth` uses bilinear filtering (for the blurry low-res preview shown
    // while interacting); full-res frames use nearest so no colours are invented.
    void upload(const Buffer& b, bool smooth = false) {
        GLint filt = smooth ? GL_LINEAR : GL_NEAREST;
        if (!id) glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, b.w, b.h, 0, GL_RGB,
                     GL_UNSIGNED_BYTE, b.data.data());
        w = b.w;
        h = b.h;
    }
    ImTextureID imid() const { return (ImTextureID)(intptr_t)id; }
};

// Rendering quality while a gesture (pan/zoom/slider/paint) is in progress: the
// frame is rendered at PREVIEW_SCALE of the device resolution (a quarter of the
// pixels at 0.5) and stretched up, then re-rendered at full resolution once the
// gesture has been idle for SETTLE_FRAMES frames.
static constexpr double PREVIEW_SCALE = 0.5;
static constexpr int SETTLE_FRAMES = 6;

// -------- drag & drop queue (filled by GLFW callback) --------
static std::vector<std::string> g_dropped;
static void drop_callback(GLFWwindow*, int count, const char** paths) {
    for (int i = 0; i < count; ++i) g_dropped.emplace_back(paths[i]);
}

// -------- background preparation job --------
struct LoadJob {
    std::thread th;
    std::atomic<bool> running{false};
    std::atomic<bool> done{false};
    std::atomic<bool> ok{false};
    std::mutex mtx;
    std::string status;
    std::vector<std::string> inputs;
    std::vector<std::string> prepared;
    std::string error;

    void set_status(const std::string& s) {
        std::lock_guard<std::mutex> lk(mtx);
        status = s;
    }
    std::string get_status() {
        std::lock_guard<std::mutex> lk(mtx);
        return status;
    }
    void start(std::vector<std::string> paths) {
        if (th.joinable()) th.join();
        inputs = std::move(paths);
        prepared.clear();
        error.clear();
        done = false;
        ok = false;
        running = true;
        th = std::thread([this] {
            try {
                for (const auto& p : inputs) {
                    std::string out = prepare::prepare(
                        p, "", "lzw", 512, false,
                        [this](const std::string& m) { set_status(m); });
                    prepared.push_back(out);
                }
                ok = true;
            } catch (const std::exception& e) {
                error = e.what();
                ok = false;
            }
            done = true;
        });
    }
    void finish() {
        if (th.joinable()) th.join();
        running = false;
    }
};

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------
enum class ViewMode { Start, Pair, Grid };

struct App {
    ViewMode view = ViewMode::Start;
    float dpr = 1.0f;  // device px per logical (ImGui) px

    std::string status;
    std::string left_path, right_path;

    // Start screen slots.
    std::string slots[4];

    // Pair comparison.
    std::unique_ptr<Compare> cmp;
    std::unique_ptr<MaskLayer> mask;
    std::string pair_mode = "slider";  // "slider" | "toggle"
    std::string show_side = "left";
    double frac = 0.5;
    double pcx = 0, pcy = 0, pzoom = 1.0;
    bool editing = false, show_mask = true;
    double brush_radius = 40.0;
    Tex pair_tex;
    int pair_last_ow = -1, pair_last_oh = -1;  // last render-buffer size
    int pair_ow = 1, pair_oh = 1;              // full device viewport size (for fit)
    bool pair_dirty = true;
    int pair_settle = 0;          // frames left of low-res preview
    bool pair_was_preview = false;

    // Pair interaction transients.
    bool panning = false, drag_slider = false, stroking = false;
    int stroke_button = 0;
    bool stroke_erase = false;
    double stroke_last_vx = 0, stroke_last_vy = 0;
    std::vector<std::uint8_t> pending_undo;
    std::vector<std::vector<std::uint8_t>> undo_stack, redo_stack;

    // Grid comparison.
    std::unique_ptr<MultiCompare> mc;
    std::vector<std::string> grid_names;
    double gcx = 0, gcy = 0, gzoom = 1.0;
    bool grid_toggle = false;  // false = grid, true = single-image toggle
    int show_index = 0;
    bool grid_fitted = false;
    Tex gtex[4];
    int gtex_last_ow[4] = {-1, -1, -1, -1};
    int gtex_last_oh[4] = {-1, -1, -1, -1};
    int grid_ow = 1, grid_oh = 1;   // full device size of cell 0 (for fit)
    bool grid_dirty = true;
    bool grid_panning = false;
    int grid_settle = 0;
    bool grid_was_preview = false;

    LoadJob job;

    // ---- helpers ----
    void mark_pair_dirty() { pair_dirty = true; }
    void mark_grid_dirty() { grid_dirty = true; }
};

static App g;

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------
static void begin_load(const std::vector<std::string>& paths) {
    g.status = "Preparing tiles... (first load of a large image can take a while)";
    g.job.start(paths);
}

static void finish_pair(const std::vector<std::string>& prepared) {
    try {
        g.cmp = std::make_unique<Compare>(prepared[0], prepared[1]);
    } catch (const std::exception& e) {
        tinyfd_messageBox("Load failed", e.what(), "ok", "error", 1);
        g.status = std::string("Load failed: ") + e.what();
        return;
    }
    g.mask = std::make_unique<MaskLayer>(g.cmp->W0, g.cmp->H0);
    g.brush_radius = std::max(5.0, g.cmp->W0 / 250.0);
    g.undo_stack.clear();
    g.redo_stack.clear();
    g.view = ViewMode::Pair;
    g.pair_mode = "slider";
    g.editing = false;
    g.pair_dirty = true;
    g.pair_last_ow = g.pair_last_oh = -1;
    // fit happens on first frame once we know the region size.
    g.pzoom = -1.0;  // sentinel: needs fit
    const auto& L = g.cmp->left;
    const auto& R = g.cmp->right;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "L: %dx%d   R: %dx%d%s", L.W, L.H, R.W, R.H,
                  g.cmp->aspect_mismatch() ? "   (!) aspect ratios differ" : "");
    g.status = buf;
}

static void finish_grid(const std::vector<std::string>& prepared,
                        const std::vector<std::string>& originals) {
    try {
        g.mc = std::make_unique<MultiCompare>(prepared);
    } catch (const std::exception& e) {
        tinyfd_messageBox("Load failed", e.what(), "ok", "error", 1);
        g.status = std::string("Load failed: ") + e.what();
        return;
    }
    g.grid_names.clear();
    for (const auto& p : originals) g.grid_names.push_back(fs::path(p).filename().string());
    g.view = ViewMode::Grid;
    g.grid_toggle = false;
    g.show_index = 0;
    g.grid_fitted = false;
    g.grid_dirty = true;
    for (int i = 0; i < 4; ++i) g.gtex_last_ow[i] = g.gtex_last_oh[i] = -1;
    std::string dims;
    for (const auto& l : g.mc->layers) {
        char b[64];
        std::snprintf(b, sizeof(b), "%dx%d", l.W, l.H);
        if (!dims.empty()) dims += "   ";
        dims += b;
    }
    g.status = std::to_string(prepared.size()) + " images:   " + dims;
}

static void poll_job() {
    if (!g.job.running) return;
    g.status = g.job.get_status();
    if (!g.job.done) return;
    g.job.finish();
    if (!g.job.ok) {
        tinyfd_messageBox("Load failed", g.job.error.c_str(), "ok", "error", 1);
        g.status = std::string("Load failed: ") + g.job.error;
        return;
    }
    if (g.job.prepared.size() == 2)
        finish_pair(g.job.prepared);
    else
        finish_grid(g.job.prepared, g.job.inputs);
}

static void load_paths(std::vector<std::string> paths) {
    if (paths.size() == 2 || (paths.size() >= 3 && paths.size() <= 4)) {
        if (paths.size() == 2) {
            g.left_path = paths[0];
            g.right_path = paths[1];
        }
        begin_load(paths);
    } else {
        tinyfd_messageBox("Select 2-4 images",
                          "Please provide between 2 and 4 images.", "ok",
                          "warning", 1);
    }
}

// ---------------------------------------------------------------------------
// View math (pair)
// ---------------------------------------------------------------------------
static void pair_fit(int ow, int oh) {
    if (!g.cmp || ow <= 1 || oh <= 1) return;
    g.pzoom = std::min(double(ow) / g.cmp->W0, double(oh) / g.cmp->H0);
    g.pcx = g.cmp->W0 / 2.0;
    g.pcy = g.cmp->H0 / 2.0;
    g.mark_pair_dirty();
}

static void pair_zoom_at(double factor, double lx, double ly, int ow, int oh) {
    if (!g.cmp) return;
    double X = lx * g.dpr, Y = ly * g.dpr;
    double vx0 = g.pcx - (ow / g.pzoom) / 2.0;
    double vy0 = g.pcy - (oh / g.pzoom) / 2.0;
    double vx = vx0 + X / g.pzoom;
    double vy = vy0 + Y / g.pzoom;
    g.pzoom = std::max(1e-4, std::min(64.0, g.pzoom * factor));
    vx0 = vx - X / g.pzoom;
    vy0 = vy - Y / g.pzoom;
    g.pcx = vx0 + (ow / g.pzoom) / 2.0;
    g.pcy = vy0 + (oh / g.pzoom) / 2.0;
    g.mark_pair_dirty();
}

static void pair_virtual_from_local(double lx, double ly, int ow, int oh,
                                    double* vx, double* vy) {
    double X = lx * g.dpr, Y = ly * g.dpr;
    double vx0 = g.pcx - (ow / g.pzoom) / 2.0;
    double vy0 = g.pcy - (oh / g.pzoom) / 2.0;
    *vx = vx0 + X / g.pzoom;
    *vy = vy0 + Y / g.pzoom;
}

// ---------------------------------------------------------------------------
// View math (grid)
// ---------------------------------------------------------------------------
static void grid_fit(int ow, int oh) {
    if (!g.mc || ow <= 1 || oh <= 1) return;
    g.gzoom = std::min(double(ow) / g.mc->W0, double(oh) / g.mc->H0);
    g.gcx = g.mc->W0 / 2.0;
    g.gcy = g.mc->H0 / 2.0;
    g.grid_fitted = true;
    g.mark_grid_dirty();
}

static void grid_zoom_at(double factor, double lx, double ly, int ow, int oh) {
    if (!g.mc) return;
    double X = lx * g.dpr, Y = ly * g.dpr;
    double vx0 = g.gcx - (ow / g.gzoom) / 2.0;
    double vy0 = g.gcy - (oh / g.gzoom) / 2.0;
    double vx = vx0 + X / g.gzoom;
    double vy = vy0 + Y / g.gzoom;
    g.gzoom = std::max(1e-4, std::min(64.0, g.gzoom * factor));
    vx0 = vx - X / g.gzoom;
    vy0 = vy - Y / g.gzoom;
    g.gcx = vx0 + (ow / g.gzoom) / 2.0;
    g.gcy = vy0 + (oh / g.gzoom) / 2.0;
    g.mark_grid_dirty();
}

// ---------------------------------------------------------------------------
// Mask / mode helpers
// ---------------------------------------------------------------------------
static void set_pair_mode(const std::string& mode) {
    g.pair_mode = mode;
    if (mode == "toggle" && g.editing) {
        g.editing = false;
        g.status = "Mask editing disabled while toggling";
    }
    g.mark_pair_dirty();
}

static void toggle_side() {
    if (!g.cmp) {
        g.status = "Load two images first";
        return;
    }
    set_pair_mode("toggle");
    g.show_side = (g.show_side == "left") ? "right" : "left";
    g.mark_pair_dirty();
    g.status = std::string("Showing ") + (g.show_side == "left" ? "LEFT" : "RIGHT") +
               " image";
}

static void toggle_edit_mask() {
    if (!g.mask) {
        g.status = "Load both images first";
        return;
    }
    if (!g.editing && g.pair_mode == "toggle") set_pair_mode("slider");
    g.editing = !g.editing;
    g.status = g.editing ? "Editing mask - Left=paint  Right=erase  [ ]=brush size  "
                           "Ctrl+Z=undo  M=stop editing"
                         : "";
    g.mark_pair_dirty();
}

static void clear_mask() {
    if (!g.mask) return;
    if (tinyfd_messageBox("Clear mask", "Clear the entire mask?", "yesno",
                          "question", 0)) {
        g.mask->clear();
        g.undo_stack.clear();
        g.redo_stack.clear();
        g.mark_pair_dirty();
    }
}

static void load_mask() {
    if (!g.mask) {
        g.status = "Load both images first";
        return;
    }
    const char* pats[] = {"*.png", "*.jpg", "*.jpeg", "*.tif", "*.tiff"};
    const char* p = tinyfd_openFileDialog("Load mask", "", 5, pats, "Images", 0);
    if (!p) return;
    try {
        g.mask->load_from_file(p);
    } catch (const std::exception& e) {
        tinyfd_messageBox("Load mask failed", e.what(), "ok", "error", 1);
        return;
    }
    g.undo_stack.clear();
    g.redo_stack.clear();
    g.mark_pair_dirty();
    g.status = std::string("Mask loaded from ") + fs::path(p).filename().string();
}

static std::string default_mask_path() {
    std::string base = fs::path(g.left_path.empty() ? "mask" : g.left_path).stem().string();
    const char* sufs[] = {"_PiSA-SR", "_PiSA", "_pisa", "_LatticeNet", "_lattice"};
    for (const char* s : sufs) {
        std::string suf(s);
        if (base.size() >= suf.size() &&
            base.compare(base.size() - suf.size(), suf.size(), suf) == 0) {
            base = base.substr(0, base.size() - suf.size());
            break;
        }
    }
    fs::path d = g.left_path.empty() ? fs::path() : fs::path(g.left_path).parent_path();
    return (d / (base + "_mask.png")).string();
}

static void save_mask() {
    if (!g.mask) {
        g.status = "Load both images first";
        return;
    }
    std::string def = default_mask_path();
    const char* pats[] = {"*.png"};
    const char* p = tinyfd_saveFileDialog("Save mask", def.c_str(), 1, pats, "PNG");
    if (!p) return;
    std::string path = p;
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, ".png") != 0)
        path += ".png";
    try {
        g.mask->save_png(path);
        g.status = "Mask saved: " + path;
    } catch (const std::exception& e) {
        tinyfd_messageBox("Save mask failed", e.what(), "ok", "error", 1);
    }
}

static void do_undo() {
    if (!g.mask || g.undo_stack.empty()) return;
    g.redo_stack.push_back(g.mask->pixels());
    g.mask->set_pixels(g.undo_stack.back());
    g.undo_stack.pop_back();
    g.mark_pair_dirty();
}

static void do_redo() {
    if (!g.mask || g.redo_stack.empty()) return;
    g.undo_stack.push_back(g.mask->pixels());
    g.mask->set_pixels(g.redo_stack.back());
    g.redo_stack.pop_back();
    g.mark_pair_dirty();
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
// Render into a (rw x rh) buffer using render-space zoom `rzoom` (which is the
// logical zoom scaled by the preview factor), then upload. `smooth` picks the
// texture filter. The mask overlay pass is skipped entirely when nothing is
// painted — it is a full-frame per-pixel loop and was a big idle cost.
static void render_pair_texture(int rw, int rh, double rzoom, bool smooth) {
    Buffer arr = g.cmp->render(g.pcx, g.pcy, rzoom, rw, rh, g.pair_mode, g.frac,
                               g.show_side);
    if (g.mask && g.show_mask && !g.mask->empty()) {
        Buffer m = g.mask->crop_resize(g.pcx, g.pcy, rzoom, rw, rh);
        const double a = 0.35;
        for (size_t i = 0; i < m.data.size(); ++i) {
            if (m.data[i] > 0) {
                std::uint8_t* px = &arr.data[i * 3];
                px[0] = std::uint8_t(std::min(255.0, px[0] * (1 - a) + 255 * a));
                px[1] = std::uint8_t(std::min(255.0, px[1] * (1 - a) + 40 * a));
                px[2] = std::uint8_t(std::min(255.0, px[2] * (1 - a) + 40 * a));
            }
        }
    }
    g.pair_tex.upload(arr, smooth);
}

// ---------------------------------------------------------------------------
// Pixel-fidelity readout
// ---------------------------------------------------------------------------
static void fidelity_label(double dpp, bool resampled, bool slider_or_grid_note,
                           const char* note_txt, std::string* out, ImVec4* col) {
    int pct = int(std::lround(dpp / g.dpr * 100));
    std::string txt;
    ImVec4 c;
    if (dpp < 0.99) {
        txt = "DOWNSAMPLED - zoom to >=100%";
        c = ImVec4(1.0f, 0.45f, 0.45f, 1);
    } else if (std::fabs(dpp - std::round(dpp)) > 0.02) {
        txt = "NEAREST-NEIGHBOR - no blending";
        c = ImVec4(0.95f, 0.85f, 0.35f, 1);
    } else if (resampled && slider_or_grid_note) {
        txt = note_txt;
        c = ImVec4(0.95f, 0.85f, 0.35f, 1);
    } else {
        if (dpp != 1)
            txt = "NATIVE x" + std::to_string(int(std::round(dpp))) + " OK";
        else
            txt = "NATIVE 1:1 OK";
        c = ImVec4(0.4f, 0.9f, 0.5f, 1);
    }
    *out = std::to_string(pct) + "%  -  " + txt;
    *col = c;
}

// ---------------------------------------------------------------------------
// UI: start screen
// ---------------------------------------------------------------------------
static void browse_into(int index) {
    const char* sel = tinyfd_openFileDialog("Choose image(s)", "", kImgPatternCount,
                                            kImgPatterns, "Images", 1);
    if (!sel) return;
    // tinyfd returns multiple paths joined by '|'.
    std::string s = sel;
    std::vector<std::string> parts;
    size_t start = 0, bar;
    while ((bar = s.find('|', start)) != std::string::npos) {
        parts.push_back(s.substr(start, bar - start));
        start = bar + 1;
    }
    parts.push_back(s.substr(start));
    int i = index;
    for (auto& p : parts) {
        if (i >= 4) break;
        g.slots[i++] = p;
    }
}

static int first_empty_slot() {
    for (int i = 0; i < 4; ++i)
        if (g.slots[i].empty()) return i;
    return -1;
}

static int selected_count() {
    int n = 0;
    for (int i = 0; i < 4; ++i)
        if (!g.slots[i].empty()) ++n;
    return n;
}

static void consume_drops() {
    if (g_dropped.empty()) return;
    if (g.view == ViewMode::Start) {
        int start = first_empty_slot();
        if (start < 0) {
            g.status = "All 4 slots are full - clear one first.";
        } else {
            for (auto& f : g_dropped) {
                if (start >= 4) break;
                g.slots[start++] = f;
            }
        }
    }
    g_dropped.clear();
}

static void draw_start_screen() {
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float cardW = std::min(560.0f, avail.x - 20);
    ImGui::SetCursorPosX((ImGui::GetCursorPosX() + (avail.x - cardW) * 0.5f));
    ImGui::BeginChild("card", ImVec2(cardW, 0), false);

    ImGui::SetWindowFontScale(1.6f);
    ImGui::TextUnformatted("Compare 2-4 images");
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Spacing();

    int n = selected_count();
    const char* hint;
    if (n == 0)
        hint = "Click a slot to choose an image, or drag & drop files here.";
    else if (n == 1)
        hint = "Add at least one more image (2-4 total).";
    else if (n <= 3)
        hint = "images selected - will show side by side.";
    else
        hint = "images selected - will show as a 2x2 grid.";
    if (n >= 2) {
        ImGui::Text("%d %s", n, hint);
    } else {
        ImGui::TextUnformatted(hint);
    }
    ImGui::Spacing();

    // 2x2 grid of slots.
    float slotW = (cardW - 14) * 0.5f;
    for (int i = 0; i < 4; ++i) {
        if (i % 2 == 1) ImGui::SameLine(0, 14);
        ImGui::BeginChild(("slot" + std::to_string(i)).c_str(),
                          ImVec2(slotW, 120), true);
        ImGui::Text("%d", i + 1);
        if (!g.slots[i].empty()) {
            ImGui::SameLine(slotW - 40);
            if (ImGui::SmallButton(("X##" + std::to_string(i)).c_str()))
                g.slots[i].clear();
        }
        ImGui::Spacing();
        std::string label = g.slots[i].empty()
                                ? std::string("Click to choose\nor drop here")
                                : fs::path(g.slots[i]).filename().string();
        ImVec2 btnsz(slotW - 16, 60);
        if (ImGui::Button((label + "##btn" + std::to_string(i)).c_str(), btnsz))
            browse_into(i);
        if (!g.slots[i].empty() && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", g.slots[i].c_str());
        ImGui::EndChild();
    }

    ImGui::Spacing();
    bool ok = (n >= 2 && n <= 4);
    if (!ok) ImGui::BeginDisabled();
    std::string cmp_label = (n >= 2) ? ("Compare " + std::to_string(n) + " images")
                                     : std::string("Compare");
    if (ImGui::Button(cmp_label.c_str(), ImVec2(cardW - 16, 38))) {
        std::vector<std::string> sel;
        for (int i = 0; i < 4; ++i)
            if (!g.slots[i].empty()) sel.push_back(g.slots[i]);
        load_paths(sel);
    }
    if (!ok) ImGui::EndDisabled();

    ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// UI: pair canvas
// ---------------------------------------------------------------------------
static bool near_slider(double lx_points, float region_w_points) {
    return std::fabs(lx_points - g.frac * region_w_points) < 14.0;
}

static void draw_pair_canvas() {
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size = ImGui::GetContentRegionAvail();
    if (size.x < 1 || size.y < 1) return;

    int ow = std::max(1, int(std::lround(size.x * g.dpr)));
    int oh = std::max(1, int(std::lround(size.y * g.dpr)));
    g.pair_ow = ow;
    g.pair_oh = oh;

    if (g.pzoom < 0) pair_fit(ow, oh);  // first-frame fit

    // Adaptive resolution: while a gesture is active (persisted across frames by
    // the interaction flags below, plus a wheel this frame) render at a reduced
    // resolution; when it settles, render once at full resolution.
    ImGuiIO& io = ImGui::GetIO();
    bool mouse_in = io.MousePos.x >= origin.x && io.MousePos.x < origin.x + size.x &&
                    io.MousePos.y >= origin.y && io.MousePos.y < origin.y + size.y;
    bool active = g.panning || g.drag_slider || g.stroking ||
                  (mouse_in && io.MouseWheel != 0.0f);
    if (active)
        g.pair_settle = SETTLE_FRAMES;
    else if (g.pair_settle > 0)
        --g.pair_settle;
    bool preview = g.pair_settle > 0;
    if (preview != g.pair_was_preview) {
        g.pair_dirty = true;
        g.pair_was_preview = preview;
    }

    double scale = preview ? PREVIEW_SCALE : 1.0;
    int rw = std::max(1, int(std::lround(ow * scale)));
    int rh = std::max(1, int(std::lround(oh * scale)));
    if (g.pair_dirty || rw != g.pair_last_ow || rh != g.pair_last_oh) {
        render_pair_texture(rw, rh, g.pzoom * scale, preview);
        g.pair_last_ow = rw;
        g.pair_last_oh = rh;
        g.pair_dirty = false;
    }

    ImGui::InvisibleButton("pair_canvas", size,
                           ImGuiButtonFlags_MouseButtonLeft |
                               ImGuiButtonFlags_MouseButtonRight);
    bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddImage(g.pair_tex.imid(), origin,
                 ImVec2(origin.x + size.x, origin.y + size.y));

    ImVec2 m = io.MousePos;
    double lx = m.x - origin.x, ly = m.y - origin.y;

    // --- begin interactions on press (only when hovering) ---
    bool lclick = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool rclick = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    if (hovered && (lclick || rclick) && g.cmp) {
        bool ns = (g.pair_mode == "slider") && near_slider(lx, size.x);
        if (g.editing && g.mask && !(ns && lclick)) {
            g.pending_undo = g.mask->pixels();
            g.stroking = true;
            g.stroke_button = rclick ? ImGuiMouseButton_Right : ImGuiMouseButton_Left;
            g.stroke_erase = rclick;
            double vx, vy;
            pair_virtual_from_local(lx, ly, ow, oh, &vx, &vy);
            g.stroke_last_vx = vx;
            g.stroke_last_vy = vy;
            g.mask->stroke(vx, vy, vx, vy, g.brush_radius, g.stroke_erase);
            g.mark_pair_dirty();
        } else if (ns && lclick) {
            g.drag_slider = true;
        } else if (lclick) {
            g.panning = true;
        }
    }

    // --- continue drags ---
    if (g.stroking) {
        if (ImGui::IsMouseDown(g.stroke_button)) {
            double vx, vy;
            pair_virtual_from_local(lx, ly, ow, oh, &vx, &vy);
            g.mask->stroke(g.stroke_last_vx, g.stroke_last_vy, vx, vy,
                           g.brush_radius, g.stroke_erase);
            g.stroke_last_vx = vx;
            g.stroke_last_vy = vy;
            g.mark_pair_dirty();
        } else {
            g.stroking = false;
            // Record the pre-stroke snapshot captured at stroke start.
            g.undo_stack.push_back(g.pending_undo);
            if (g.undo_stack.size() > 30) g.undo_stack.erase(g.undo_stack.begin());
            g.redo_stack.clear();
        }
    }
    if (g.drag_slider) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            double fx = double(m.x - origin.x) / double(std::max(1.0f, size.x));
            g.frac = std::min(1.0, std::max(0.0, fx));
            g.mark_pair_dirty();
        } else {
            g.drag_slider = false;
        }
    }
    if (g.panning) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            double dx = io.MouseDelta.x * g.dpr, dy = io.MouseDelta.y * g.dpr;
            g.pcx -= dx / g.pzoom;
            g.pcy -= dy / g.pzoom;
            if (io.MouseDelta.x != 0 || io.MouseDelta.y != 0) g.mark_pair_dirty();
        } else {
            g.panning = false;
        }
    }

    // --- wheel zoom ---
    if (hovered && io.MouseWheel != 0.0f) {
        double factor = io.MouseWheel > 0 ? 1.15 : 1.0 / 1.15;
        pair_zoom_at(factor, lx, ly, ow, oh);
    }

    // --- cursor hints ---
    if (hovered && !g.panning && !g.drag_slider) {
        if (g.pair_mode == "slider" && near_slider(lx, size.x))
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    }

    // --- overlays: slider bar + handle ---
    if (g.pair_mode == "slider" && g.cmp) {
        float x = origin.x + float(g.frac) * size.x;
        dl->AddLine(ImVec2(x, origin.y), ImVec2(x, origin.y + size.y),
                    IM_COL32(26, 140, 240, 255), 2.0f);
        dl->AddCircleFilled(ImVec2(x, origin.y + size.y / 2), 15,
                            IM_COL32(26, 140, 240, 255));
        dl->AddCircle(ImVec2(x, origin.y + size.y / 2), 15,
                      IM_COL32(255, 255, 255, 255), 0, 2.0f);
    }
    // --- brush cursor ---
    if (g.editing && g.mask && hovered) {
        float r = std::max(2.0f, float(std::lround(g.brush_radius * g.pzoom / g.dpr)));
        dl->AddCircle(ImVec2(m.x, m.y), r, IM_COL32(255, 80, 80, 220), 0, 1.5f);
    }
}

// ---------------------------------------------------------------------------
// UI: grid
// ---------------------------------------------------------------------------
static void cell_rect(int n, int i, ImVec2 origin, ImVec2 size, ImVec2* p0,
                      ImVec2* p1) {
    const float gap = 2.0f;
    if (g.grid_toggle) {
        *p0 = origin;
        *p1 = ImVec2(origin.x + size.x, origin.y + size.y);
        return;
    }
    if (n <= 3) {
        float cw = (size.x - gap * (n - 1)) / n;
        float x = origin.x + i * (cw + gap);
        *p0 = ImVec2(x, origin.y);
        *p1 = ImVec2(x + cw, origin.y + size.y);
    } else {
        int col = i % 2, row = i / 2;
        float cw = (size.x - gap) / 2, ch = (size.y - gap) / 2;
        float x = origin.x + col * (cw + gap), y = origin.y + row * (ch + gap);
        *p0 = ImVec2(x, y);
        *p1 = ImVec2(x + cw, y + ch);
    }
}

static void draw_grid() {
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size = ImGui::GetContentRegionAvail();
    if (size.x < 1 || size.y < 1 || !g.mc) return;
    int n = int(g.mc->layers.size());
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Fit once we know a real cell size.
    if (!g.grid_fitted) {
        ImVec2 c0, c1;
        cell_rect(n, 0, origin, size, &c0, &c1);
        int ow = int((c1.x - c0.x) * g.dpr), oh = int((c1.y - c0.y) * g.dpr);
        grid_fit(ow, oh);
    }

    // Which cells are on screen this frame: (layer index, slot, rect).
    struct Cell { int idx, slot; ImVec2 c0, c1; };
    std::vector<Cell> cells;
    if (g.grid_toggle) {
        ImVec2 c0, c1;
        cell_rect(n, g.show_index, origin, size, &c0, &c1);
        cells.push_back({g.show_index, g.show_index, c0, c1});
    } else {
        for (int i = 0; i < n; ++i) {
            ImVec2 c0, c1;
            cell_rect(n, i, origin, size, &c0, &c1);
            cells.push_back({i, i, c0, c1});
        }
    }
    {
        ImVec2 c0, c1;
        cell_rect(n, 0, origin, size, &c0, &c1);
        g.grid_ow = std::max(1, int(std::lround((c1.x - c0.x) * g.dpr)));
        g.grid_oh = std::max(1, int(std::lround((c1.y - c0.y) * g.dpr)));
    }

    // Adaptive resolution while a gesture is active (grid renders up to 4 layers,
    // so this matters even more than for the pair view).
    bool mouse_in = io.MousePos.x >= origin.x && io.MousePos.x < origin.x + size.x &&
                    io.MousePos.y >= origin.y && io.MousePos.y < origin.y + size.y;
    bool active = g.grid_panning || (mouse_in && io.MouseWheel != 0.0f);
    if (active)
        g.grid_settle = SETTLE_FRAMES;
    else if (g.grid_settle > 0)
        --g.grid_settle;
    bool preview = g.grid_settle > 0;
    if (preview != g.grid_was_preview) {
        g.grid_dirty = true;
        g.grid_was_preview = preview;
    }
    double gscale = preview ? PREVIEW_SCALE : 1.0;

    // Render pass first (mirrors the pair canvas): draws with the current
    // params and clears grid_dirty, so input handled below only takes effect on
    // the next frame — never rendered stale.
    for (const Cell& cell : cells) {
        int ow = std::max(1, int(std::lround((cell.c1.x - cell.c0.x) * g.dpr * gscale)));
        int oh = std::max(1, int(std::lround((cell.c1.y - cell.c0.y) * g.dpr * gscale)));
        if (g.grid_dirty || ow != g.gtex_last_ow[cell.slot] ||
            oh != g.gtex_last_oh[cell.slot]) {
            Buffer b = g.mc->render_index(cell.idx, g.gcx, g.gcy, g.gzoom * gscale,
                                          ow, oh);
            g.gtex[cell.slot].upload(b, preview);
            g.gtex_last_ow[cell.slot] = ow;
            g.gtex_last_oh[cell.slot] = oh;
        }
        dl->AddImage(g.gtex[cell.slot].imid(), cell.c0, cell.c1);
        dl->AddRect(cell.c0, cell.c1, IM_COL32(58, 58, 58, 255));
        const std::string& name = g.grid_names[cell.idx];
        ImVec2 ts = ImGui::CalcTextSize(name.c_str());
        ImVec2 b0(cell.c0.x + 6, cell.c0.y + 6);
        ImVec2 b1(b0.x + ts.x + 12, b0.y + ts.y + 6);
        dl->AddRectFilled(b0, b1, IM_COL32(0, 0, 0, 150), 3);
        dl->AddText(ImVec2(b0.x + 6, b0.y + 3), IM_COL32(255, 255, 255, 255),
                    name.c_str());
    }
    g.grid_dirty = false;

    // Input pass: invisible buttons for hover/click, then apply zoom/pan (which
    // set grid_dirty for the next frame).
    for (size_t s = 0; s < cells.size(); ++s) {
        const Cell& cell = cells[s];
        ImGui::SetCursorScreenPos(cell.c0);
        ImGui::PushID(int(s));
        ImGui::InvisibleButton("grid_cell", ImVec2(cell.c1.x - cell.c0.x,
                                                   cell.c1.y - cell.c0.y),
                               ImGuiButtonFlags_MouseButtonLeft);
        bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        if (hovered) {
            int ow = std::max(1, int(std::lround((cell.c1.x - cell.c0.x) * g.dpr)));
            int oh = std::max(1, int(std::lround((cell.c1.y - cell.c0.y) * g.dpr)));
            double lx = io.MousePos.x - cell.c0.x, ly = io.MousePos.y - cell.c0.y;
            if (io.MouseWheel != 0)
                grid_zoom_at(io.MouseWheel > 0 ? 1.15 : 1 / 1.15, lx, ly, ow, oh);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) g.grid_panning = true;
        }
    }

    // Shared pan across all panels.
    if (g.grid_panning) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            double dx = io.MouseDelta.x * g.dpr, dy = io.MouseDelta.y * g.dpr;
            g.gcx -= dx / g.gzoom;
            g.gcy -= dy / g.gzoom;
            if (io.MouseDelta.x != 0 || io.MouseDelta.y != 0) g.mark_grid_dirty();
        } else {
            g.grid_panning = false;
        }
    }
}

// ---------------------------------------------------------------------------
// Grid actions
// ---------------------------------------------------------------------------
static void grid_show_all() {
    if (!g.grid_toggle) return;
    g.grid_toggle = false;
    g.grid_dirty = true;
    for (int i = 0; i < 4; ++i) g.gtex_last_ow[i] = g.gtex_last_oh[i] = -1;
}

static void grid_show_only(int index) {
    if (!g.mc || index < 0 || index >= int(g.mc->layers.size())) return;
    g.grid_toggle = true;
    g.show_index = index;
    g.grid_dirty = true;
    for (int i = 0; i < 4; ++i) g.gtex_last_ow[i] = g.gtex_last_oh[i] = -1;
    g.status = "Showing image " + std::to_string(index + 1) + "/" +
               std::to_string(g.mc->layers.size()) + ": " + g.grid_names[index];
}

static void grid_cycle() {
    if (!g.mc) return;
    if (!g.grid_toggle)
        grid_show_only(0);
    else
        grid_show_only((g.show_index + 1) % int(g.mc->layers.size()));
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------
static void handle_keys() {
    if (ImGui::GetIO().WantTextInput) return;
    if (g.view == ViewMode::Pair) {
        ImGuiIO& io = ImGui::GetIO();
        int ow = std::max(1, g.pair_ow), oh = std::max(1, g.pair_oh);
        if (ImGui::IsKeyPressed(ImGuiKey_1)) {
            set_pair_mode("toggle");
            g.show_side = "left";
        } else if (ImGui::IsKeyPressed(ImGuiKey_2)) {
            set_pair_mode("toggle");
            g.show_side = "right";
        } else if (ImGui::IsKeyPressed(ImGuiKey_S)) {
            set_pair_mode("slider");
        } else if (ImGui::IsKeyPressed(ImGuiKey_F)) {
            pair_fit(ow, oh);
        } else if (ImGui::IsKeyPressed(ImGuiKey_0)) {
            g.pzoom = 1.0;
            g.mark_pair_dirty();
        } else if (ImGui::IsKeyPressed(ImGuiKey_Space) && g.pair_mode == "toggle") {
            g.show_side = (g.show_side == "left") ? "right" : "left";
            g.mark_pair_dirty();
        } else if (ImGui::IsKeyPressed(ImGuiKey_M)) {
            toggle_edit_mask();
        } else if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket)) {
            g.brush_radius = std::max(2.0, g.brush_radius / 1.25);
            char b[64];
            std::snprintf(b, sizeof(b), "brush radius: %.0fpx", g.brush_radius);
            g.status = b;
        } else if (ImGui::IsKeyPressed(ImGuiKey_RightBracket)) {
            g.brush_radius *= 1.25;
            char b[64];
            std::snprintf(b, sizeof(b), "brush radius: %.0fpx", g.brush_radius);
            g.status = b;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Z) && io.KeyCtrl) {
            if (io.KeyShift)
                do_redo();
            else
                do_undo();
        }
    } else if (g.view == ViewMode::Grid) {
        int ow = std::max(1, g.grid_ow), oh = std::max(1, g.grid_oh);
        if (ImGui::IsKeyPressed(ImGuiKey_F)) {
            grid_fit(ow, oh);
        } else if (ImGui::IsKeyPressed(ImGuiKey_0)) {
            g.gzoom = 1.0;
            g.mark_grid_dirty();
        } else if (ImGui::IsKeyPressed(ImGuiKey_G) || ImGui::IsKeyPressed(ImGuiKey_S)) {
            grid_show_all();
        } else if (ImGui::IsKeyPressed(ImGuiKey_Space)) {
            grid_cycle();
        } else {
            for (int d = 1; d <= 9; ++d)
                if (ImGui::IsKeyPressed(ImGuiKey(int(ImGuiKey_1) + d - 1)))
                    grid_show_only(d - 1);
        }
    }
}

// ---------------------------------------------------------------------------
// Toolbar
// ---------------------------------------------------------------------------
static bool tb_button(const char* label, bool active = false) {
    if (active)
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.35f, 0.6f, 1.0f));
    bool r = ImGui::Button(label);
    if (active) ImGui::PopStyleColor();
    return r;
}

static void open_side(const std::string& side) {
    const char* p = tinyfd_openFileDialog(("Open " + side + " image").c_str(), "",
                                          kImgPatternCount, kImgPatterns, "Images", 0);
    if (!p) return;
    if (side == "left")
        g.left_path = p;
    else
        g.right_path = p;
    if (!g.left_path.empty() && !g.right_path.empty())
        load_paths({g.left_path, g.right_path});
    else
        g.status = side + " set - open the other image";
}

static void draw_toolbar() {
    if (tb_button("Open Images...")) {
        g.view = ViewMode::Start;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("|");
    ImGui::SameLine();

    if (g.view == ViewMode::Pair) {
        if (tb_button("Open Left")) open_side("left");
        ImGui::SameLine();
        if (tb_button("Open Right")) open_side("right");
        ImGui::SameLine();
        ImGui::TextUnformatted("|");
        ImGui::SameLine();
        if (tb_button("Slider", g.pair_mode == "slider")) set_pair_mode("slider");
        ImGui::SameLine();
        if (tb_button("Toggle (1/2)", g.pair_mode == "toggle")) toggle_side();
        ImGui::SameLine();
        ImGui::TextUnformatted("|");
        ImGui::SameLine();
    } else if (g.view == ViewMode::Grid) {
        int n = g.mc ? int(g.mc->layers.size()) : 0;
        std::string tl = "Toggle (1-" + std::to_string(n) + ")";
        if (tb_button(tl.c_str(), g.grid_toggle)) grid_cycle();
        ImGui::SameLine();
        if (tb_button("Show All", !g.grid_toggle)) grid_show_all();
        ImGui::SameLine();
        ImGui::TextUnformatted("|");
        ImGui::SameLine();
    }

    if (g.view == ViewMode::Pair || g.view == ViewMode::Grid) {
        if (tb_button("Fit")) {
            if (g.view == ViewMode::Pair)
                pair_fit(std::max(1, g.pair_ow), std::max(1, g.pair_oh));
            else
                grid_fit(std::max(1, g.grid_ow), std::max(1, g.grid_oh));
        }
        ImGui::SameLine();
        if (tb_button("1:1")) {
            if (g.view == ViewMode::Pair) {
                g.pzoom = g.dpr;
                g.mark_pair_dirty();
            } else {
                g.gzoom = g.dpr;
                g.mark_grid_dirty();
            }
        }
        ImGui::SameLine();
        if (tb_button("Native px")) {
            if (g.view == ViewMode::Pair) {
                g.pzoom = 1.0;
                g.mark_pair_dirty();
            } else {
                g.gzoom = 1.0;
                g.mark_grid_dirty();
            }
        }
    }

    if (g.view == ViewMode::Pair) {
        ImGui::SameLine();
        ImGui::TextUnformatted("|");
        ImGui::SameLine();
        bool tog = (g.pair_mode == "toggle");
        if (tog) ImGui::BeginDisabled();
        if (tb_button("Edit Mask", g.editing)) toggle_edit_mask();
        ImGui::SameLine();
        if (tb_button("Clear Mask")) clear_mask();
        ImGui::SameLine();
        if (tb_button("Load Mask...")) load_mask();
        ImGui::SameLine();
        if (tb_button("Save Mask...")) save_mask();
        if (tog) ImGui::EndDisabled();
    }

    // pixel-fidelity readout
    if (g.view == ViewMode::Pair && g.cmp) {
        std::string txt;
        ImVec4 col;
        bool resampled = g.cmp->left.W != g.cmp->right.W;
        fidelity_label(g.pzoom, resampled, g.pair_mode == "slider",
                       "NATIVE (left) - right resampled", &txt, &col);
        if (g.editing) {
            char b[48];
            std::snprintf(b, sizeof(b), "  -  brush %.0fpx", g.brush_radius);
            txt += b;
        }
        ImGui::SameLine();
        ImGui::TextColored(col, "   %s", txt.c_str());
    } else if (g.view == ViewMode::Grid && g.mc) {
        std::string txt;
        ImVec4 col;
        fidelity_label(g.gzoom, g.mc->any_resampled(), true,
                       "NATIVE (ref) - others resampled", &txt, &col);
        int n = int(g.mc->layers.size());
        std::string view = g.grid_toggle
                               ? ("#" + std::to_string(g.show_index + 1) + "/" +
                                  std::to_string(n))
                               : ("grid x" + std::to_string(n));
        ImGui::SameLine();
        ImGui::TextColored(col, "   %s  -  %s", view.c_str(), txt.c_str());
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    if (VIPS_INIT(argv[0])) {
        std::fprintf(stderr, "failed to initialise libvips\n");
        return 1;
    }

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
        if (argv[i][0] != '-') args.push_back(argv[i]);

    if (!glfwInit()) {
        std::fprintf(stderr, "failed to initialise GLFW\n");
        return 1;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#endif
    GLFWwindow* window =
        glfwCreateWindow(1200, 750, "Image Compare - gigapixel", nullptr, nullptr);
    if (!window) {
        std::fprintf(stderr, "failed to create window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // don't write imgui.ini

    float xscale = 1.0f, yscale = 1.0f;
    glfwGetWindowContentScale(window, &xscale, &yscale);
    if (xscale > 1.0f) {
        ImGui::GetStyle().ScaleAllSizes(xscale);
        io.FontGlobalScale = xscale;
    }

    ImGui::StyleColorsDark();
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 150");

    // Set our drop callback after ImGui installs its own, so file drops reach us.
    glfwSetDropCallback(window, drop_callback);

    // Load from the command line if given (2 = pair, 3-4 = grid).
    if (args.size() >= 2 && args.size() <= 4) load_paths(args);

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        poll_job();
        consume_drops();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        g.dpr = io.DisplayFramebufferScale.x > 0 ? io.DisplayFramebufferScale.x : 1.0f;

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 6));
        ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                 ImGuiWindowFlags_NoBringToFrontOnFocus |
                                 ImGuiWindowFlags_NoNavFocus |
                                 ImGuiWindowFlags_NoScrollbar;
        ImGui::Begin("main", nullptr, flags);

        draw_toolbar();
        ImGui::Separator();

        float footer = ImGui::GetFrameHeightWithSpacing();
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImGui::BeginChild("content", ImVec2(avail.x, avail.y - footer), false,
                          ImGuiWindowFlags_NoScrollbar |
                              ImGuiWindowFlags_NoScrollWithMouse);
        if (g.view == ViewMode::Start)
            draw_start_screen();
        else if (g.view == ViewMode::Pair)
            draw_pair_canvas();
        else
            draw_grid();
        ImGui::EndChild();

        ImGui::Separator();
        ImGui::TextUnformatted(g.status.c_str());

        handle_keys();

        ImGui::End();
        ImGui::PopStyleVar(2);

        ImGui::Render();
        int display_w, display_h;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.12f, 0.12f, 0.12f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    if (g.job.th.joinable()) g.job.th.join();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    vips_shutdown();
    return 0;
}
