// paperclip/include/paperclip/net/png.h
// Zero-dependency PNG encoder. Encodes RGB24 or BGRA8 (alpha dropped) buffers.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pc {

enum class PngColorFormat { RGB24, BGRA8, RGBA8, GRAY8 };

// Encode pixels to PNG bytes. Returns empty vector on invalid input.
std::vector<uint8_t> encodePng(const uint8_t* pixels, int width, int height,
                               PngColorFormat format = PngColorFormat::RGB24,
                               int stride = 0 /* 0 = computed */);

bool savePng(const std::string& path, const uint8_t* pixels, int width, int height,
             PngColorFormat format = PngColorFormat::RGB24, int stride = 0);

// Minimal PNG decoder for RGBA8/RGB8 (non-interlaced, filter types 0-4).
// Used by tests and by template loading; returns false when unsupported.
bool decodePng(const std::string& path, std::vector<uint8_t>& outRgba8, int& outW, int& outH);

// JPEG encoder via GDI+ (Windows only, quality 0-100). Used to shrink model input.
std::vector<uint8_t> encodeJpeg(const uint8_t* bgra, int width, int height, int quality = 80,
                                int stride = 0);

}  // namespace pc
