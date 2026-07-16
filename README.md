# Gigapixel Image Comparison & Masking — C++ / native executables

A native desktop tool to compare **2–4 images** (same aspect ratio, any size)
and paint an export mask. This is a **C++ port** of the Python/PyQt6 tool in
[`../gigapixel-image-compare-mask/`](../gigapixel-image-compare-mask/) — it
behaves the same but ships as standalone executables with **no Python
dependency at all**.

Two images give a **slider** (drag a vertical bar) and a **toggle** mode
(keys `1` / `2`) plus **mask painting**; three or four images give a
**synchronized grid** (2–3 side by side, 4 as a 2×2) where every panel pans and
zooms together. Built for very large images — **32K × 16K, 32K × 32K, ~1 GB** —
which a browser cannot decode whole.

## What replaced what

| Python (`gigapixel-image-compare-mask`) | C++ (this project)                       |
|-----------------------------------------|------------------------------------------|
| `pyvips` (Python bindings on libvips)   | **libvips** C++ API (`vips-cpp`) directly |
| PyQt6 GUI                               | **Dear ImGui** + **GLFW** + **OpenGL** (lightweight immediate-mode UI) |
| Pillow (`PIL.Image` / `ImageDraw`) mask | plain C++ buffer + software brush rasteriser (libvips only for load/save) |
| native file/save dialogs (Qt)           | **tinyfiledialogs** (vendored in `third_party/`) |
| `viewer.py`                             | `viewer` executable                      |
| `compare_core.py`                       | `src/compare_core.{h,cpp}` (`gigacore` lib) |
| `prepare.py`                            | `prepare` executable + `src/prepare.{h,cpp}` |

libvips is a C library (GLib-based), **not** Python — it is the same engine
pyvips wrapped, so the gigapixel tiling/streaming behaviour is identical while
all Python is removed.

## Files

| File | Role |
|------|------|
| `src/viewer.cpp` | ImGui GUI (toolbar, 2-image modes, N-image synchronized grid, zoom/pan, fidelity badge, mask editing) |
| `src/compare_core.{h,cpp}` | Render engine — `render_layer`/`Compare`/`MultiCompare`, level selection, region crop, compositing, `MaskLayer` (no GUI) |
| `src/prepare.{h,cpp}` | Flat image → tiled pyramidal BigTIFF, content-fingerprinted cache |
| `src/prepare_main.cpp` | Standalone `prepare` CLI |
| `src/sha256.{h,cpp}` | SHA-256 for the cache fingerprint |
| `CMakeLists.txt`, `vcpkg.json` | Build configuration and dependency manifest |

## Build

Dependencies are declared in `vcpkg.json` and pulled in automatically by the
vcpkg toolchain in manifest mode:

- **libvips** with the `cplusplus`, `tiff`, `png`, `jpeg`, and `webp` features —
  the C++ API and image loaders are all *optional* in vcpkg and off by default,
  so they must be requested (they are, in `vcpkg.json`). Without them libvips
  cannot read PNG/JPEG or write the tiled TIFFs the tool depends on.
- **glfw3**, **imgui** (glfw + opengl3 bindings), **pkgconf** (used to locate
  libvips, which ships no CMake config).
- **tinyfiledialogs** is *vendored* in `third_party/` and compiled directly, so
  no download of it is needed.

This project was built and verified on Windows 11 with Visual Studio 2022,
CMake 4.4, and vcpkg — producing `viewer.exe` and `prepare.exe`, with libvips
(8.18.2) and its DLLs deployed next to them.

### Prerequisites

- A C++17 compiler (MSVC 2019+/Visual Studio 2022, GCC 9+, or Clang 10+)
- [CMake](https://cmake.org/) ≥ 3.20
- [vcpkg](https://github.com/microsoft/vcpkg) (clone + bootstrap once)
- `pkg-config` — vcpkg installs one; CMake uses it to find libvips.

### Windows (Visual Studio 2022 + vcpkg)

```powershell
# once: get vcpkg
git clone https://github.com/microsoft/vcpkg C:\vcpkg
C:\vcpkg\bootstrap-vcpkg.bat

# from this directory (gigapixel-image-comparison-and-masking)
cmake -B build -S . `
  -DCMAKE_TOOLCHAIN_FILE=C:\vcpkg\scripts\buildsystems\vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build build --config Release
```

The first configure downloads and builds libvips and its dependencies via
vcpkg, which can take a while. Executables land in `build\Release\`:
`viewer.exe` and `prepare.exe`. libvips DLLs are copied next to them by vcpkg's
applocal step.

### Linux / macOS

```sh
git clone https://github.com/microsoft/vcpkg ~/vcpkg && ~/vcpkg/bootstrap-vcpkg.sh
cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE=~/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build -j
```

Produces `build/viewer` and `build/prepare`.

> Prefer system packages? Install `libvips` (with the `vips-cpp` pkg-config
> module), `glfw3`, `imgui` (glfw + opengl3 bindings), and `tinyfiledialogs`
> from your package manager and configure CMake without the vcpkg toolchain.

## Run

```sh
viewer                     # opens the start screen — choose 2–4 images
viewer a.png b.png         # two images (slider / toggle / mask)
viewer a.png b.png c.png   # 3–4 images (synchronized grid)
```

The start screen has four slots. Click a slot to browse, or **drag & drop**
image files onto the window. Once 2–4 are chosen, press **Compare**. The
toolbar's **Open Images...** button returns to this screen anytime. Passing
paths on the command line skips the start screen.

On first load each image is converted to a tiled pyramidal BigTIFF cached in a
hidden `.tiles/` folder next to the source (`.tiles/<name>.pyr.tif`). Large
images take a while to tile the first time. Preparation runs on a background
thread so the window stays responsive and shows progress in the status bar.

The cache is **validated by content**: alongside each tile a
`<name>.pyr.tif.meta.json` records a fingerprint of the source (exact byte size
+ SHA-256 of its first/last 1 MiB) and the build options. On the next load the
source is re-fingerprinted and the tiles are **rebuilt if anything differs** —
so editing or replacing the source invalidates the tiles even if its
modification time is unchanged. Force a rebuild with `prepare --force <image>`.

Pre-tile explicitly if you prefer:

```sh
prepare left.png right.png          # LZW (fast, lossless), 512px tiles
prepare --deflate big.png           # smaller files, but much slower here
prepare --jpeg --tile 256 big.png   # JPEG-compressed tiles (lossy)
prepare --none big.png              # no compression (fastest, largest)
prepare --force big.png             # rebuild even if unchanged
```

### Why LZW is the default

Tiling a 32K × 16K (512 MP) source is dominated by the lossless codec. This
libvips is not built with `libdeflate`, so its `deflate` is slow — on a
worst-case (high-entropy) 512 MP image, measured here:

| codec | tiling time | output |
|-------|-------------|--------|
| deflate + predictor (old default) | ~82 s | 2.0 GB |
| **LZW (current default)** | **~19 s** | 2.7 GB |
| none | ~2 s | 2.0 GB |

LZW is ~4× faster than deflate while staying lossless, so it is the default.
Real photographic images (less entropy than noise) tile faster and compress
smaller than the worst-case figures above. Use `--deflate` if you care more
about cache size than build time, or `--none` for the fastest possible tiling
at the cost of disk space.

## Controls

- **Zoom** — mouse wheel. **Pan** — drag the background. Works in both views;
  in the grid, any panel drives all panels together (synchronized).
- **Fit** (`F`) · **1:1** (100%) · **Native px** (`0` — 1 image pixel = 1
  physical screen pixel).

Two-image comparison only:

- **Slider** (`S`) — drag the vertical bar to wipe between the two images.
- **Toggle** — `1` = left, `2` = right, `Space` = flip.

### Grid view (3–4 images)

Three images show side by side; four show as a 2×2. All panels share one center
and zoom, so the same region shows in every image. Each panel is labelled with
its filename.

- **Toggle** — show one image full-view and flip between them. Keys **`1`–`4`**
  pick an image; the **Toggle** button or `Space` cycles to the next.
  **Show All** (or `G`) returns to the grid.
- **Zoom/pan** stay synchronized and carry over between grid and toggle.

Slider and mask painting are two-image-only and hidden here.

## Mask editing (two images only)

Paint the regions that should come from the right image (e.g. LatticeNet) and
export a mask for `../artifact_merge.py`'s `--mask-image` (white = right image,
black = left image). Toggle with the **Edit Mask** button or `M`.

- **Left-drag** — paint · **Right-drag** — erase
- `[` / `]` — shrink / grow brush · shown live in the status bar
- `Ctrl+Z` / `Ctrl+Shift+Z` — undo / redo
- **Clear Mask** — wipe the mask back to blank (asks for confirmation)
- **Load Mask...** — open a previously saved mask PNG to keep editing it
- **Save Mask...** — write the current mask as a PNG (defaults to
  `<left-image-name>_mask.png`)

Mask editing is disabled while Toggle is active (the two conflict); switch back
to **Slider** to paint. The mask is held at a modest working resolution
(4096px wide by default), matching the Python tool.

## Performance

Rendering a gigapixel image means resampling only the visible tiles at the
current pyramid level; even so, a full-window redraw at 4K can cost 60–150 ms
per layer, which makes continuous panning feel sluggish. Two techniques keep the
UI responsive:

- **Adaptive resolution.** While you are actively panning, zooming, dragging the
  slider, or painting, each frame is rendered at half resolution (a quarter of
  the pixels) and stretched up with bilinear filtering. A fraction of a second
  after the gesture stops, the frame is re-rendered at full resolution with
  nearest-neighbour sampling — so motion is smooth and the still image is
  pixel-exact.
- **Skipping idle work.** The mask overlay (a full-frame per-pixel pass) is
  skipped entirely when nothing is painted, and a frame is only re-rendered when
  the view actually changes.

Memory stays low regardless of image size — a 32K × 16K (512 MP) pair streams in
~170 MB because only visible tiles are decoded, never the whole image.

## Pixel fidelity

Lossless (deflate) tiles + nearest-neighbour rendering, so no colours are
invented. The toolbar badge reports the current state:

- **NATIVE** — every image pixel maps to a whole block of screen pixels.
- **NEAREST-NEIGHBOR** — ≥100% but fractional scale; no blending.
- **DOWNSAMPLED** — below 100%; pixels dropped, single-pixel diffs can be missed.

If the two images differ in native resolution, they're overlaid on the left
(reference) image's grid to align them; the badge notes when the other image is
resampled. For an exact pixel-to-pixel compare, use images of the same native
resolution and view at **Native px**.
