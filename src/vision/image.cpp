// paperclip/src/vision/image.cpp
#include "paperclip/vision/image.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "paperclip/net/png.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include <cstdio>
#include "../../third_party/stb/stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <cstdio>
#include "../../third_party/stb/stb_image_write.h"

namespace pc {

int bytesPerPixel(PixelFormat f) {
    switch (f) {
        case PixelFormat::BGRA8:
        case PixelFormat::RGBA8:
            return 4;
        case PixelFormat::RGB24:
            return 3;
        case PixelFormat::GRAY8:
            return 1;
    }
    return 0;
}

const char* pixelFormatName(PixelFormat f) {
    switch (f) {
        case PixelFormat::BGRA8: return "BGRA8";
        case PixelFormat::RGBA8: return "RGBA8";
        case PixelFormat::RGB24: return "RGB24";
        case PixelFormat::GRAY8: return "GRAY8";
    }
    return "?";
}

// ------------------------------ geometry ------------------------------
RectI RectI::intersect(const RectI& o) const {
    int x0 = std::max(x, o.x);
    int y0 = std::max(y, o.y);
    int x1 = std::min(right(), o.right());
    int y1 = std::min(bottom(), o.bottom());
    if (x1 <= x0 || y1 <= y0) return RectI();
    return RectI(x0, y0, x1 - x0, y1 - y0);
}

RectI RectI::united(const RectI& o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    int x0 = std::min(x, o.x), y0 = std::min(y, o.y);
    int x1 = std::max(right(), o.right()), y1 = std::max(bottom(), o.bottom());
    return RectI(x0, y0, x1 - x0, y1 - y0);
}

RectI RectI::expanded(int m) const {
    return RectI(x - m, y - m, w + m * 2, h + m * 2);
}

RectI RectI::shrunk(double ratio) const {
    int dx = (int)std::lround(w * ratio);
    int dy = (int)std::lround(h * ratio);
    RectI r(x + dx, y + dy, w - dx * 2, h - dy * 2);
    if (r.w < 1) r.w = 1;
    if (r.h < 1) r.h = 1;
    return r;
}

std::string RectI::toString() const {
    char buf[64];
    snprintf(buf, sizeof(buf), "(%d,%d %dx%d)", x, y, w, h);
    return buf;
}

RectI RectF::toRect() const {
    return RectI((int)std::lround(x), (int)std::lround(y), (int)std::lround(w), (int)std::lround(h));
}

double rectIoU(const RectI& a, const RectI& b) {
    RectI in = a.intersect(b);
    if (in.empty()) return 0.0;
    double inter = (double)in.area();
    double uni = (double)a.area() + (double)b.area() - inter;
    return uni > 0 ? inter / uni : 0.0;
}

int rectDistanceSq(const RectI& a, const RectI& b) {
    // Distance between rectangle centers, squared.
    PointI ca = a.center(), cb = b.center();
    int dx = ca.x - cb.x, dy = ca.y - cb.y;
    return dx * dx + dy * dy;
}

// ------------------------------ image ------------------------------
Image Image::create(int width, int height, PixelFormat format) {
    Image img;
    if (width <= 0 || height <= 0) return img;
    int bpp = bytesPerPixel(format);
    if (bpp <= 0) return img;
    img.width_ = width;
    img.height_ = height;
    img.format_ = format;
    img.stride_ = width * bpp;
    img.data_ = std::make_shared<std::vector<uint8_t>>((size_t)img.stride_ * height, 0);
    return img;
}

Image Image::wrap(std::shared_ptr<std::vector<uint8_t>> buffer, int width, int height,
                  PixelFormat format, int stride) {
    Image img;
    if (!buffer || width <= 0 || height <= 0) return img;
    int bpp = bytesPerPixel(format);
    img.data_ = std::move(buffer);
    img.width_ = width;
    img.height_ = height;
    img.format_ = format;
    img.stride_ = stride > 0 ? stride : width * bpp;
    return img;
}

Image Image::fromBgra(int width, int height, const uint8_t* bgra, int srcStride) {
    Image img = create(width, height, PixelFormat::BGRA8);
    if (img.empty() || !bgra) return img;
    int src = srcStride > 0 ? srcStride : width * 4;
    for (int y = 0; y < height; y++) {
        memcpy(img.row(y), bgra + (size_t)y * src, (size_t)width * 4);
    }
    return img;
}

Image Image::loadPng(const std::string& path) {
    Image img;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return img;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) { fclose(f); return img; }
    std::vector<uint8_t> buf((size_t)size);
    size_t rd = fread(buf.data(), 1, buf.size(), f);
    fclose(f);
    if (rd != buf.size()) return img;
    int w = 0, h = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(buf.data(), (int)buf.size(), &w, &h, &channels, 4);
    if (!pixels) return img;
    img = create(w, h, PixelFormat::RGBA8);
    if (!img.empty()) memcpy(img.pixels(), pixels, (size_t)w * h * 4);
    stbi_image_free(pixels);
    return img;
}

Image Image::clone() const {
    Image img = create(width_, height_, format_);
    if (!img.empty()) memcpy(img.pixels(), pixels(), byteSize());
    img.id_ = id_;
    img.timestampMs_ = timestampMs_;
    return img;
}

Image Image::crop(const RectI& r0) const {
    RectI r = r0.intersect(bounds());
    if (r.empty() || empty()) return Image();
    int bpp = channels();
    Image img = create(r.w, r.h, format_);
    if (img.empty()) return img;
    for (int y = 0; y < r.h; y++) {
        memcpy(img.row(y), row(r.y + y) + (size_t)r.x * bpp, (size_t)r.w * bpp);
    }
    img.id_ = id_;
    img.timestampMs_ = timestampMs_;
    return img;
}

Image Image::scaledTo(int newW, int newH) const {
    if (empty() || newW <= 0 || newH <= 0) return Image();
    if (newW == width_ && newH == height_) return clone();
    Image img = create(newW, newH, format_);
    if (img.empty()) return img;
    int bpp = channels();
    const double sx = (double)width_ / newW;
    const double sy = (double)height_ / newH;
    for (int y = 0; y < newH; y++) {
        double fy = (y + 0.5) * sy - 0.5;
        int y0 = (int)std::floor(fy);
        double wy = fy - y0;
        int y1 = std::min(y0 + 1, height_ - 1);
        if (y0 < 0) { y0 = 0; wy = 0; }
        const uint8_t* r0 = row(y0);
        const uint8_t* r1 = row(y1);
        uint8_t* dst = img.row(y);
        for (int x = 0; x < newW; x++) {
            double fx = (x + 0.5) * sx - 0.5;
            int x0 = (int)std::floor(fx);
            double wx = fx - x0;
            int x1 = std::min(x0 + 1, width_ - 1);
            if (x0 < 0) { x0 = 0; wx = 0; }
            const uint8_t* p00 = r0 + (size_t)x0 * bpp;
            const uint8_t* p01 = r0 + (size_t)x1 * bpp;
            const uint8_t* p10 = r1 + (size_t)x0 * bpp;
            const uint8_t* p11 = r1 + (size_t)x1 * bpp;
            for (int c = 0; c < bpp; c++) {
                double top = p00[c] * (1.0 - wx) + p01[c] * wx;
                double bot = p10[c] * (1.0 - wx) + p11[c] * wx;
                dst[(size_t)x * bpp + c] = (uint8_t)std::lround(top * (1.0 - wy) + bot * wy);
            }
        }
    }
    img.id_ = id_;
    img.timestampMs_ = timestampMs_;
    return img;
}

Image Image::scaledToWidth(int newW) const {
    if (empty() || newW <= 0) return Image();
    int nh = (int)std::lround((double)height_ * newW / width_);
    if (nh < 1) nh = 1;
    return scaledTo(newW, nh);
}

Image Image::halved() const {
    if (empty() || width_ < 2 || height_ < 2) return clone();
    int nw = width_ / 2, nh = height_ / 2;
    Image img = create(nw, nh, format_);
    if (img.empty()) return img;
    int bpp = channels();
    for (int y = 0; y < nh; y++) {
        const uint8_t* r0 = row(y * 2);
        const uint8_t* r1 = row(y * 2 + 1);
        uint8_t* dst = img.row(y);
        for (int x = 0; x < nw; x++) {
            for (int c = 0; c < bpp; c++) {
                int v = r0[(size_t)(x * 2) * bpp + c] + r0[(size_t)(x * 2 + 1) * bpp + c] +
                        r1[(size_t)(x * 2) * bpp + c] + r1[(size_t)(x * 2 + 1) * bpp + c];
                dst[(size_t)x * bpp + c] = (uint8_t)(v / 4);
            }
        }
    }
    img.id_ = id_;
    img.timestampMs_ = timestampMs_;
    return img;
}

Image Image::convert(PixelFormat target) const {
    if (empty()) return Image();
    if (target == format_) return clone();
    int bpp = channels();
    const int tbpp = bytesPerPixel(target);
    Image img = create(width_, height_, target);
    if (img.empty()) return img;
    static const int rIdx[4] = {2, 0, 0, 0};
    static const int gIdx[4] = {1, 1, 1, 0};
    static const int bIdx[4] = {0, 2, 2, 0};
    const int* ri = &rIdx[0];
    const int* gi = &gIdx[0];
    const int* bi = &bIdx[0];
    switch (format_) {
        case PixelFormat::BGRA8: ri = &rIdx[0]; gi = &gIdx[0]; bi = &bIdx[0]; break;
        case PixelFormat::RGBA8: ri = &rIdx[1]; gi = &gIdx[1]; bi = &bIdx[1]; break;
        case PixelFormat::RGB24: ri = &rIdx[2]; gi = &gIdx[2]; bi = &bIdx[2]; break;
        case PixelFormat::GRAY8: ri = gi = bi = &rIdx[3]; break;
    }
    for (int y = 0; y < height_; y++) {
        const uint8_t* src = row(y);
        uint8_t* dst = img.row(y);
        for (int x = 0; x < width_; x++) {
            const uint8_t* s = src + (size_t)x * bpp;
            uint8_t* d = dst + (size_t)x * tbpp;
            int r = s[*ri];
            int g = format_ == PixelFormat::GRAY8 ? s[0] : s[*gi];
            int b = format_ == PixelFormat::GRAY8 ? s[0] : s[*bi];
            int a = bpp == 4 ? s[3] : 255;
            switch (target) {
                case PixelFormat::BGRA8: d[0] = (uint8_t)b; d[1] = (uint8_t)g; d[2] = (uint8_t)r; d[3] = (uint8_t)a; break;
                case PixelFormat::RGBA8: d[0] = (uint8_t)r; d[1] = (uint8_t)g; d[2] = (uint8_t)b; d[3] = (uint8_t)a; break;
                case PixelFormat::RGB24: d[0] = (uint8_t)r; d[1] = (uint8_t)g; d[2] = (uint8_t)b; break;
                case PixelFormat::GRAY8: d[0] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8); break;
            }
        }
    }
    img.id_ = id_;
    img.timestampMs_ = timestampMs_;
    return img;
}

Image Image::toGray() const { return convert(PixelFormat::GRAY8); }
Image Image::toRgb24() const { return convert(PixelFormat::RGB24); }
Image Image::toRgba8() const { return convert(PixelFormat::RGBA8); }

Image Image::toBgr() const {
    Image img = toRgb24();
    if (img.empty()) return img;
    for (int y = 0; y < img.height(); y++) {
        uint8_t* p = img.row(y);
        for (int x = 0; x < img.width(); x++) {
            std::swap(p[x * 3], p[x * 3 + 2]);
        }
    }
    return img;
}

uint8_t Image::gray(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return 0;
    const uint8_t* p = row(y);
    switch (format_) {
        case PixelFormat::GRAY8: return p[x];
        case PixelFormat::RGB24: return (uint8_t)((p[x * 3] * 77 + p[x * 3 + 1] * 150 + p[x * 3 + 2] * 29) >> 8);
        case PixelFormat::BGRA8: return (uint8_t)((p[x * 4 + 2] * 77 + p[x * 4 + 1] * 150 + p[x * 4] * 29) >> 8);
        case PixelFormat::RGBA8: return (uint8_t)((p[x * 4] * 77 + p[x * 4 + 1] * 150 + p[x * 4 + 2] * 29) >> 8);
    }
    return 0;
}

uint32_t Image::pixel(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return 0;
    const uint8_t* p = row(y);
    switch (format_) {
        case PixelFormat::BGRA8:
            return 0xFF000000u | ((uint32_t)p[x * 4 + 2] << 16) | ((uint32_t)p[x * 4 + 1] << 8) | p[x * 4];
        case PixelFormat::RGBA8:
            return 0xFF000000u | ((uint32_t)p[x * 4] << 16) | ((uint32_t)p[x * 4 + 1] << 8) | p[x * 4 + 2];
        case PixelFormat::RGB24:
            return 0xFF000000u | ((uint32_t)p[x * 3] << 16) | ((uint32_t)p[x * 3 + 1] << 8) | p[x * 3 + 2];
        case PixelFormat::GRAY8: {
            uint32_t g = p[x];
            return 0xFF000000u | (g << 16) | (g << 8) | g;
        }
    }
    return 0;
}

void Image::setPixel(int x, int y, uint32_t argb) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    uint8_t* p = row(y);
    uint8_t r = (uint8_t)((argb >> 16) & 0xFF), g = (uint8_t)((argb >> 8) & 0xFF), b = (uint8_t)(argb & 0xFF);
    uint8_t a = (uint8_t)((argb >> 24) & 0xFF);
    switch (format_) {
        case PixelFormat::BGRA8: p[x * 4] = b; p[x * 4 + 1] = g; p[x * 4 + 2] = r; p[x * 4 + 3] = a; break;
        case PixelFormat::RGBA8: p[x * 4] = r; p[x * 4 + 1] = g; p[x * 4 + 2] = b; p[x * 4 + 3] = a; break;
        case PixelFormat::RGB24: p[x * 3] = r; p[x * 3 + 1] = g; p[x * 3 + 2] = b; break;
        case PixelFormat::GRAY8: p[x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8); break;
    }
}

double Image::meanLuma(const RectI& r0) const {
    if (empty()) return 0;
    RectI r = r0.empty() ? bounds() : r0.intersect(bounds());
    if (r.empty()) return 0;
    double sum = 0;
    for (int y = r.y; y < r.bottom(); y++)
        for (int x = r.x; x < r.right(); x++) sum += gray(x, y);
    return sum / (double)r.area();
}

double Image::lumaStdDev(const RectI& r0) const {
    if (empty()) return 0;
    RectI r = r0.empty() ? bounds() : r0.intersect(bounds());
    if (r.empty()) return 0;
    double sum = 0, sq = 0;
    for (int y = r.y; y < r.bottom(); y++) {
        for (int x = r.x; x < r.right(); x++) {
            double v = gray(x, y);
            sum += v;
            sq += v * v;
        }
    }
    double n = (double)r.area();
    double mean = sum / n;
    double var = sq / n - mean * mean;
    return var > 0 ? std::sqrt(var) : 0.0;
}

std::vector<uint8_t> Image::encodePng() const {
    std::vector<uint8_t> out;
    if (empty()) return out;
    // stb writes channels in memory order, so BGRA must be swapped to RGBA.
    Image source = (format_ == PixelFormat::BGRA8) ? toRgba8() : *this;
    int len = 0;
    int comp = source.channels() == 1 ? 1 : (source.channels() == 3 ? 3 : 4);
    unsigned char* png = stbi_write_png_to_mem(source.pixels(), source.stride(), source.width(),
                                               source.height(), comp, &len);
    if (!png) return out;
    out.assign(png, png + len);
    STBIW_FREE(png);
    return out;
}

std::vector<uint8_t> Image::encodeJpeg(int quality) const {
    std::vector<uint8_t> out;
    if (empty()) return out;
    Image rgb = toRgb24();
    if (rgb.empty()) return out;
    out.reserve((size_t)rgb.width() * rgb.height() / 4 + 1024);
    auto writer = [](void* context, void* data, int size) {
        auto* vec = (std::vector<uint8_t>*)context;
        const uint8_t* p = (const uint8_t*)data;
        vec->insert(vec->end(), p, p + size);
    };
    stbi_write_jpg_to_func(writer, &out, rgb.width(), rgb.height(), 3, rgb.pixels(), quality);
    return out;
}

bool decodePng(const std::string& path, std::vector<uint8_t>& outRgba8, int& outW, int& outH) {
    Image img = Image::loadPng(path);
    if (img.empty()) return false;
    img = img.toRgba8();
    outRgba8.assign(img.pixels(), img.pixels() + img.byteSize());
    outW = img.width();
    outH = img.height();
    return true;
}

std::vector<uint8_t> encodePng(const uint8_t* pixels, int width, int height,
                               PngColorFormat format, int stride) {
    int comp = 3;
    PixelFormat pf = PixelFormat::RGB24;
    switch (format) {
        case PngColorFormat::RGB24: comp = 3; pf = PixelFormat::RGB24; break;
        case PngColorFormat::BGRA8: comp = 4; pf = PixelFormat::BGRA8; break;
        case PngColorFormat::RGBA8: comp = 4; pf = PixelFormat::RGBA8; break;
        case PngColorFormat::GRAY8: comp = 1; pf = PixelFormat::GRAY8; break;
    }
    if (!pixels || width <= 0 || height <= 0) return {};
    int srcStride = stride > 0 ? stride : width * bytesPerPixel(pf);
    // stb writes as stored; BGRA needs channel swap, RGBA/RGB/GRAY are fine.
    auto buf = std::make_shared<std::vector<uint8_t>>(pixels, pixels + (size_t)srcStride * height);
    Image img = Image::wrap(buf, width, height, pf, srcStride);
    if (pf == PixelFormat::BGRA8) {
        Image rgba = img.toRgba8();
        int len = 0;
        unsigned char* png = stbi_write_png_to_mem(rgba.pixels(), rgba.stride(), width, height, 4, &len);
        std::vector<uint8_t> out;
        if (png) { out.assign(png, png + len); STBIW_FREE(png); }
        return out;
    }
    return img.encodePng();
}

bool savePng(const std::string& path, const uint8_t* pixels, int width, int height,
             PngColorFormat format, int stride) {
    std::vector<uint8_t> png = encodePng(pixels, width, height, format, stride);
    if (png.empty()) return false;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    fwrite(png.data(), 1, png.size(), f);
    fclose(f);
    return true;
}

std::vector<uint8_t> encodeJpeg(const uint8_t* bgra, int width, int height, int quality, int stride) {
    if (!bgra || width <= 0 || height <= 0) return {};
    int srcStride = stride > 0 ? stride : width * 4;
    auto buf = std::make_shared<std::vector<uint8_t>>(bgra, bgra + (size_t)srcStride * height);
    Image img = Image::wrap(buf, width, height, PixelFormat::BGRA8, srcStride);
    return img.encodeJpeg(quality);
}

}  // namespace pc
