// prepare_main.cpp — standalone tiling CLI (equivalent of `python prepare.py`).
//
//   prepare big_left.png big_right.png
//   prepare --force big_left.png        # rebuild even if unchanged
//   prepare --jpeg --tile 256 img.png
#include <cstdio>
#include <string>
#include <vector>

#include <vips/vips8>

#include "prepare.h"

int main(int argc, char** argv) {
    if (VIPS_INIT(argv[0])) {
        std::fprintf(stderr, "failed to initialise libvips\n");
        return 1;
    }

    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        std::printf(
            "Usage: prepare <image> [<image> ...] [--tile N] [--force]\n"
            "                [--lzw | --deflate | --jpeg | --none]\n"
            "  Default compression is lzw (fast, lossless). deflate is smaller\n"
            "  but much slower here; jpeg is lossy; none is largest/fastest.\n");
        vips_shutdown();
        return 1;
    }

    std::string compression = "lzw";  // fast lossless default
    int tile = 512;
    bool force = false;
    std::vector<std::string> inputs;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--jpeg") {
            compression = "jpeg";
        } else if (a == "--lzw") {
            compression = "lzw";
        } else if (a == "--deflate") {
            compression = "deflate";
        } else if (a == "--none") {
            compression = "none";
        } else if (a == "--tile" && i + 1 < args.size()) {
            tile = std::stoi(args[++i]);
        } else if (a == "--force") {
            force = true;
        } else {
            inputs.push_back(a);
        }
    }

    int rc = 0;
    auto log = [](const std::string& m) { std::printf("%s\n", m.c_str()); };
    for (const auto& p : inputs) {
        try {
            prepare::prepare(p, "", compression, tile, force, log);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "error: %s\n", e.what());
            rc = 1;
        }
    }
    std::printf("Done.\n");
    vips_shutdown();
    return rc;
}
