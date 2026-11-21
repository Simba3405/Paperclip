// paperclip/include/paperclip/vision/image.h
// Core image container shared by capture / CV / OCR / Studio.
// Frames are reference-counted so a capture thread can hand pixels to the vision
// pipeline and the UI without copying.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pc {

// ------------------------------ geometry ------------------------------
struct PointI {
    int x = 0;
    int y = 0;
    PointI() = default;
    PointI(int px, int py) : x(px), y(py) {}
    bool operator==(const PointI& o) const { return x == o.x && y == o.y; }
};

struct RectI {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    RectI() = default;
    RectI(int px, int py, int pw, int ph) : x(px), y(py), w(pw), h(ph) {}
    int right() const { return x + w; }
    int bottom() const { return y + h; }
    int area() const { return w > 0 && h > 0 ? w * h : 0; }
    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(const PointI& p) const { return p.x >= x && p.x < right() && p.y >= y && p.y < bottom(); }
    bool contains(const RectI& r) const { return r.x >= x && r.y >= y && r.right() <= right() && r.bottom() <= bottom(); }
    RectI intersect(const RectI& o) const;
    RectI united(const RectI& o) const;
    RectI expanded(int margin) const;
    // Shrink by percentage of width/height (0.1 = 10% each side).
    RectI shrunk(double ratio) const;
    PointI center() const { return PointI(x + w / 2, y + h / 2); }
    double aspect() const { return h > 0 ? (double)w / (double)h : 0.0; }
    std::string toString() const;
    bool operator==(const RectI& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
};

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    RectF() = default;
    RectF(float px, float py, float pw, float ph) : x(px), y(py), w(pw), h(ph) {}
    RectI toRect() const;
};

double rectIoU(const RectI& a, const RectI& b);
int rectDistanceSq(const RectI& a, const RectI& b);

// ------------------------------ image ------------------------------
enum class PixelFormat : uint8_t {
    BGRA8 = 0,   // 4 bytes, native DXGI order
    RGBA8 = 1,   // 4 bytes
    RGB24 = 2,   // 3 bytes
    GRAY8 = 3,   // 1 byte
};

int bytesPerPixel(PixelFormat f);
const char* pixelFormatName(PixelFormat f);

class Image {
public:
    Image() = default;

    static Image create(int width, int height, PixelFormat format);
    static Image fromBgra(int width, int height, const uint8_t* bgra, int srcStride = 0);
    static Image loadPng(const std::string& path);   // RGBA8; empty image on failure

    bool empty() const { return width_ <= 0 || height_ <= 0 || !data_; }
    int width() const { return width_; }
    int height() const { return height_; }
    int stride() const { return stride_; }
    PixelFormat format() const { return format_; }
    int channels() const { return bytesPerPixel(format_); }
    size_t byteSize() const { return stride_ > 0 ? (size_t)stride_ * height_ : 0; }
    RectI bounds() const { return RectI(0, 0, width_, height_); }

    uint8_t* pixels() { return data_ ? data_->data() : nullptr; }
    const uint8_t* pixels() const { return data_ ? data_->data() : nullptr; }
    uint8_t* row(int y) { return pixels() + (size_t)y * stride_; }
    const uint8_t* row(int y) const { return pixels() + (size_t)y * stride_; }

    // Frame identity / timing (set by capture, propagated by transforms).
    uint64_t id() const { return id_; }
    void setId(uint64_t v) { id_ = v; }
    double timestampMs() const { return timestampMs_; }
    void setTimestampMs(double v) { timestampMs_ = v; }

    // Copies (deep).
    Image clone() const;
    Image crop(const RectI& r) const;
    Image scaledTo(int width, int height) const;           // bilinear
    Image scaledToWidth(int width) const;
    Image convert(PixelFormat format) const;
    Image toGray() const;
    Image toBgr() const;                                  // RGB24 copy, viewed as BGR for PNG writers
    Image toRgb24() const;
    Image toRgba8() const;
    Image halved() const;                                 // fast 2x downsample

    // Shared view of raw memory (no copy). Used to wrap capture buffers.
    static Image wrap(std::shared_ptr<std::vector<uint8_t>> buffer, int width, int height,
                      PixelFormat format, int stride);

    // Convenience accessors (bounds checked, returns 0 when out of range).
    uint8_t gray(int x, int y) const;                     // luma from any format
    uint32_t pixel(int x, int y) const;                   // 0xAARRGGBB
    void setPixel(int x, int y, uint32_t argb);

    // Standard deviation of luma over a rect (cheap "is this flat?" test).
    double lumaStdDev(const RectI& r) const;
    double meanLuma(const RectI& r) const;

    // Encode helpers.
    std::vector<uint8_t> encodePng() const;
    std::vector<uint8_t> encodeJpeg(int quality = 80) const;

private:
    std::shared_ptr<std::vector<uint8_t>> data_;
    int width_ = 0;
    int height_ = 0;
    int stride_ = 0;
    PixelFormat format_ = PixelFormat::BGRA8;
    uint64_t id_ = 0;
    double timestampMs_ = 0;
};

// Shared frame wrapper including desktop origin and cursor metadata.
struct Frame {
    Image image;
    RectI screenOrigin;        // desktop coords of image pixel (0,0)
    PointI cursor;             // desktop coords
    bool cursorVisible = false;
    uint64_t seq = 0;
    double captureMs = 0;
    double timestampMs = 0;
    bool valid() const { return !image.empty(); }
    PointI toScreen(const PointI& imagePoint) const {
        return PointI(imagePoint.x + screenOrigin.x, imagePoint.y + screenOrigin.y);
    }
    PointI toImage(const PointI& screenPoint) const {
        return PointI(screenPoint.x - screenOrigin.x, screenPoint.y - screenOrigin.y);
    }
};

}  // namespace pc
