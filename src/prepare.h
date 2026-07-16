// prepare.h — convert a flat image into a tiled, pyramidal BigTIFF for fast
// random region reads at multiple resolutions (C++ port of prepare.py).
//
// libvips streams the source with low memory, so it handles 32K x 32K / ~1GB
// files that cannot be decoded whole. The result is cached in a hidden
// `.tiles/` folder next to the source as `.tiles/<name>.pyr.tif`, validated by
// a content fingerprint (size + head/tail SHA-256) alongside the build options.
#pragma once
#include <functional>
#include <string>

namespace prepare {

using LogFn = std::function<void(const std::string&)>;

// True if `path` is already a tiled, pyramidal TIFF usable directly.
bool is_ready(const std::string& path);

// Return the path to a tiled pyramidal TIFF for `input_path`, building it if
// needed. Throws std::runtime_error on failure. `log` receives progress lines.
std::string prepare(const std::string& input_path,
                    const std::string& out_path = "",
                    const std::string& compression = "lzw",
                    int tile = 512,
                    bool force = false,
                    const LogFn& log = nullptr);

}  // namespace prepare
