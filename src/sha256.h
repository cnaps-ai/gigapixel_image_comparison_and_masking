// sha256.h — minimal SHA-256 (public-domain style) for the tile-cache fingerprint.
#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t len);
    // Returns the lowercase hex digest and resets state.
    std::string hexdigest();

private:
    void transform(const uint8_t block[64]);
    uint64_t bitlen_ = 0;
    uint32_t state_[8];
    uint8_t buf_[64];
    size_t buflen_ = 0;
};
