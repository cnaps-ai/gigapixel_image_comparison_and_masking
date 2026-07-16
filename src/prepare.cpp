// prepare.cpp — see prepare.h.
#include "prepare.h"

#include <vips/vips8>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "sha256.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using vips::VImage;
using vips::VError;

namespace prepare {
namespace {

// Fingerprint format version; bump if the tiling output format changes so old
// caches are treated as stale.
constexpr int kMetaVersion = 1;
// Bytes hashed from the start and end of the source. A full-file hash of a ~1GB
// image is slow; hashing the ends (plus exact byte size) reliably detects real
// edits/replacements while staying fast.
constexpr std::uint64_t kFingerprintChunk = 1u << 20;  // 1 MiB

struct Fingerprint {
    int version = 0;
    std::uint64_t size = 0;
    std::uint64_t chunk = 0;
    std::string ends_sha256;
    int tile = 0;
    std::string compression;

    bool operator==(const Fingerprint& o) const {
        return version == o.version && size == o.size && chunk == o.chunk &&
               ends_sha256 == o.ends_sha256 && tile == o.tile &&
               compression == o.compression;
    }
};

void log_msg(const LogFn& log, const std::string& m) {
    if (log) log(m);
}

// On Windows, set the hidden attribute so a `.tiles` folder is out of the way
// in Explorer (the leading dot alone doesn't hide it). No-op elsewhere.
void hide_dir(const std::string& path) {
#ifdef _WIN32
    SetFileAttributesA(path.c_str(), FILE_ATTRIBUTE_HIDDEN);
#else
    (void)path;
#endif
}

std::string basename_of(const std::string& path) {
    return fs::path(path).filename().string();
}

std::string stem_of(const std::string& path) {
    return fs::path(path).stem().string();
}

Fingerprint source_fingerprint(const std::string& path, int tile,
                               const std::string& compression) {
    std::error_code ec;
    std::uint64_t size = fs::file_size(path, ec);
    if (ec) throw std::runtime_error("cannot stat: " + path);

    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open: " + path);

    Sha256 h;
    std::vector<char> chunk(kFingerprintChunk);
    std::uint64_t head = std::min<std::uint64_t>(kFingerprintChunk, size);
    f.read(chunk.data(), static_cast<std::streamsize>(head));
    h.update(chunk.data(), static_cast<size_t>(f.gcount()));
    if (size > kFingerprintChunk) {
        f.clear();
        f.seekg(static_cast<std::streamoff>(size - kFingerprintChunk), std::ios::beg);
        f.read(chunk.data(), static_cast<std::streamsize>(kFingerprintChunk));
        h.update(chunk.data(), static_cast<size_t>(f.gcount()));
    }

    Fingerprint fp;
    fp.version = kMetaVersion;
    fp.size = size;
    fp.chunk = kFingerprintChunk;
    fp.ends_sha256 = h.hexdigest();
    fp.tile = tile;
    fp.compression = compression;
    return fp;
}

std::string meta_path(const std::string& out_path) {
    return out_path + ".meta.json";
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o.push_back('\\');
        o.push_back(c);
    }
    return o;
}

void write_meta(const std::string& out_path, const Fingerprint& fp) {
    std::ofstream f(meta_path(out_path), std::ios::binary | std::ios::trunc);
    if (!f) return;  // a missing sidecar just means a rebuild next time; not fatal
    f << "{\n"
      << "  \"version\": " << fp.version << ",\n"
      << "  \"size\": " << fp.size << ",\n"
      << "  \"chunk\": " << fp.chunk << ",\n"
      << "  \"ends_sha256\": \"" << json_escape(fp.ends_sha256) << "\",\n"
      << "  \"tile\": " << fp.tile << ",\n"
      << "  \"compression\": \"" << json_escape(fp.compression) << "\"\n"
      << "}\n";
}

// Extract the raw value token for "key" from a flat JSON object string.
bool json_value(const std::string& s, const std::string& key, std::string* out) {
    std::string needle = "\"" + key + "\"";
    size_t k = s.find(needle);
    if (k == std::string::npos) return false;
    size_t colon = s.find(':', k + needle.size());
    if (colon == std::string::npos) return false;
    size_t i = colon + 1;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
        ++i;
    if (i >= s.size()) return false;
    if (s[i] == '"') {  // string value
        size_t start = ++i;
        std::string val;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\' && i + 1 < s.size()) ++i;
            val.push_back(s[i++]);
        }
        (void)start;
        *out = val;
    } else {  // number/bare token up to , or } or whitespace
        size_t start = i;
        while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != '\n' &&
               s[i] != '\r' && s[i] != ' ' && s[i] != '\t')
            ++i;
        *out = s.substr(start, i - start);
    }
    return true;
}

bool read_meta(const std::string& out_path, Fingerprint* fp) {
    std::ifstream f(meta_path(out_path), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    std::string s = ss.str();

    std::string v;
    try {
        if (!json_value(s, "version", &v)) return false;
        fp->version = std::stoi(v);
        if (!json_value(s, "size", &v)) return false;
        fp->size = std::stoull(v);
        if (!json_value(s, "chunk", &v)) return false;
        fp->chunk = std::stoull(v);
        if (!json_value(s, "ends_sha256", &fp->ends_sha256)) return false;
        if (!json_value(s, "tile", &v)) return false;
        fp->tile = std::stoi(v);
        if (!json_value(s, "compression", &fp->compression)) return false;
    } catch (...) {
        return false;
    }
    return true;
}

}  // namespace

bool is_ready(const std::string& path) {
    try {
        VImage img = VImage::new_from_file(
            path.c_str(), VImage::option()->set("access", VIPS_ACCESS_RANDOM));
        bool tiled = img.get_typeof("tiff.tile-width") != 0;
        int pages = 1;
        if (img.get_typeof("n-pages") != 0) pages = img.get_int("n-pages");
        return tiled && pages > 1;
    } catch (...) {
        return false;
    }
}

std::string prepare(const std::string& input_path, const std::string& out_path_in,
                    const std::string& compression, int tile, bool force,
                    const LogFn& log) {
    if (!fs::exists(input_path))
        throw std::runtime_error("File not found: " + input_path);

    // A source that is already tiled+pyramidal can be used as-is.
    if (is_ready(input_path)) {
        log_msg(log, "  " + basename_of(input_path) +
                         ": already tiled+pyramidal, using directly");
        return input_path;
    }

    std::string out_path = out_path_in;
    if (out_path.empty()) {
        fs::path cache_dir = fs::absolute(input_path).parent_path() / ".tiles";
        std::error_code ec;
        fs::create_directories(cache_dir, ec);
        hide_dir(cache_dir.string());
        out_path = (cache_dir / (stem_of(input_path) + ".pyr.tif")).string();
    }

    std::string base = basename_of(input_path);
    Fingerprint fingerprint = source_fingerprint(input_path, tile, compression);

    // Reuse the cached tiles only if the source is provably unchanged.
    if (!force && fs::exists(out_path)) {
        Fingerprint meta;
        bool have_meta = read_meta(out_path, &meta);
        if (have_meta && meta == fingerprint) {
            log_msg(log, "  " + base + ": unchanged — using cached " +
                             basename_of(out_path));
            return out_path;
        }
        std::error_code ec;
        if (!have_meta &&
            fs::last_write_time(out_path, ec) >= fs::last_write_time(input_path, ec)) {
            // Legacy cache with no fingerprint but still newer than the source:
            // trust it once, and record a fingerprint for future content checks.
            log_msg(log, "  " + base + ": using cached " + basename_of(out_path) +
                             " (adding fingerprint)");
            write_meta(out_path, fingerprint);
            return out_path;
        }
        log_msg(log, "  " + base + ": source changed — rebuilding tiles");
    }

    VImage img = VImage::new_from_file(
        input_path.c_str(),
        VImage::option()->set("access", VIPS_ACCESS_SEQUENTIAL));
    double mp = double(img.width()) * double(img.height()) / 1e6;
    {
        std::ostringstream m;
        m << "  " << base << ": " << img.width() << "x" << img.height() << " ("
          << std::llround(mp) << " MP) -> tiling...";
        log_msg(log, m.str());
    }

    // Codec choice is dominated by encode speed for gigapixel sources. This
    // libvips is not built with libdeflate, so `deflate` is ~4x slower than LZW
    // for the same (lossless) result — LZW is the default. The horizontal
    // predictor only helps deflate/zstd ratio and costs time, so it is applied
    // only there.
    VipsForeignTiffCompression comp;
    VipsForeignTiffPredictor pred = VIPS_FOREIGN_TIFF_PREDICTOR_NONE;
    if (compression == "jpeg") {
        comp = VIPS_FOREIGN_TIFF_COMPRESSION_JPEG;
    } else if (compression == "deflate") {
        comp = VIPS_FOREIGN_TIFF_COMPRESSION_DEFLATE;
        pred = VIPS_FOREIGN_TIFF_PREDICTOR_HORIZONTAL;
    } else if (compression == "none") {
        comp = VIPS_FOREIGN_TIFF_COMPRESSION_NONE;
    } else {  // "lzw" (default) and anything else
        comp = VIPS_FOREIGN_TIFF_COMPRESSION_LZW;
    }

    auto t0 = std::chrono::steady_clock::now();
    img.tiffsave(out_path.c_str(),
                 VImage::option()
                     ->set("tile", true)
                     ->set("tile_width", tile)
                     ->set("tile_height", tile)
                     ->set("pyramid", true)
                     ->set("compression", comp)
                     ->set("predictor", pred)
                     ->set("bigtiff", true));
    double secs = std::chrono::duration<double>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
    write_meta(out_path, fingerprint);
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.1fs", secs);
        log_msg(log, "    -> " + basename_of(out_path) + "  (" + buf + ")");
    }
    return out_path;
}

}  // namespace prepare
