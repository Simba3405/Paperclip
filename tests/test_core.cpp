// paperclip/tests/test_core.cpp
// Unit tests for the core + net + image layers (no screen, no network).
#include "test_framework.h"

#include <string>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/core/util.h"
#include "paperclip/net/base64.h"
#include "paperclip/net/png.h"
#include "paperclip/vision/image.h"

using namespace pc;

PC_TEST(base64, roundtrip_simple) {
    const std::string text = "hello";
    std::string encoded = base64Encode((const uint8_t*)text.data(), text.size());
    PC_CHECK_STR_EQ(encoded, "aGVsbG8=");
    auto decoded = base64Decode(encoded);
    PC_CHECK_STR_EQ(std::string(decoded.begin(), decoded.end()), text);
}

PC_TEST(base64, roundtrip_binary) {
    std::vector<uint8_t> data;
    for (int i = 0; i < 256; i++) data.push_back((uint8_t)i);
    std::string encoded = base64Encode(data);
    auto decoded = base64Decode(encoded);
    PC_CHECK_EQ(decoded.size(), data.size());
    for (size_t i = 0; i < data.size(); i++) PC_CHECK(decoded[i] == data[i]);
}

PC_TEST(base64, handles_whitespace) {
    auto decoded = base64Decode("aGVs\nbG8=\r\n");
    PC_CHECK_STR_EQ(std::string(decoded.begin(), decoded.end()), std::string("hello"));
}

PC_TEST(util, trim_and_case) {
    PC_CHECK_STR_EQ(trim("  hello \r\n"), "hello");
    PC_CHECK_STR_EQ(toLower("AbC"), "abc");
    PC_CHECK_STR_EQ(toUpper("AbC"), "ABC");
}

PC_TEST(util, utf8_wide_roundtrip) {
    const std::string utf8 = "测试中文abc";
    std::wstring wide = utf8ToWide(utf8);
    PC_CHECK_STR_EQ(wideToUtf8(wide), utf8);
}

PC_TEST(util, normalize_fullwidth) {
    // Full-width "ＡＢＣ１２３" must normalise to ASCII.
    const std::string full = "\xEF\xBC\xA1\xEF\xBC\xA2\xEF\xBC\xA3";  // ABC fullwidth
    PC_CHECK_STR_EQ(normalizeForMatch(full), "abc");
}

PC_TEST(util, utf8_length) {
    PC_CHECK_EQ(utf8Length("abc"), (size_t)3);
    PC_CHECK_EQ(utf8Length("中文"), (size_t)2);
}

PC_TEST(util, hash_stability) {
    PC_CHECK_EQ(hashString("paperclip"), hashString("paperclip"));
    PC_CHECK(hashString("paperclip") != hashString("paperclip2"));
}

PC_TEST(image, create_and_pixel) {
    Image img = Image::create(4, 3, PixelFormat::BGRA8);
    PC_CHECK(img.width() == 4 && img.height() == 3);
    PC_CHECK(img.byteSize() == 4 * 3 * 4);
    img.setPixel(1, 1, 0xFFFF0000u);  // red
    PC_CHECK((img.pixel(1, 1) & 0x00FFFFFF) == 0x00FF0000u);
    PC_CHECK(img.gray(0, 0) == 0);    // untouched pixel is black
}

PC_TEST(image, convert_gray) {
    Image img = Image::create(2, 1, PixelFormat::BGRA8);
    img.setPixel(0, 0, 0xFFFFFFFFu);
    img.setPixel(1, 0, 0xFF000000u);
    Image gray = img.toGray();
    PC_CHECK(gray.format() == PixelFormat::GRAY8);
    PC_CHECK(gray.gray(0, 0) >= 250);
    PC_CHECK(gray.gray(1, 0) <= 2);
}

PC_TEST(image, crop_and_scale) {
    Image img = Image::create(100, 50, PixelFormat::BGRA8);
    for (int y = 0; y < 50; y++)
        for (int x = 0; x < 100; x++) img.setPixel(x, y, 0xFF204060u);
    Image c = img.crop(RectI(10, 10, 20, 20));
    PC_CHECK(c.width() == 20 && c.height() == 20);
    Image s = img.scaledToWidth(25);
    PC_CHECK(s.width() == 25);
    PC_CHECK_EQ(s.height(), 13);  // 50 * 25 / 100 ≈ 12.5 -> 13
    Image h = img.halved();
    PC_CHECK(h.width() == 50 && h.height() == 25);
}

PC_TEST(image, png_roundtrip) {
    Image img = Image::create(32, 16, PixelFormat::BGRA8);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 32; x++)
            img.setPixel(x, y, 0xFF000000u | (uint32_t)(x * 8) << 16 | (uint32_t)(y * 16) << 8 | 0x40u);
    std::vector<uint8_t> png = img.encodePng();
    PC_CHECK(png.size() > 40);
    // PNG signature
    const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    PC_CHECK(memcmp(png.data(), sig, 8) == 0);
    const std::string path = "UserData/unit_test_image.png";
    PC_CHECK(writeBinaryFile(path, png));
    Image loaded = Image::loadPng(path);
    PC_CHECK(loaded.width() == 32 && loaded.height() == 16);
    // Colors survive the roundtrip (compare a few pixels).
    PC_CHECK((loaded.pixel(5, 5) & 0x00FFFFFF) == (img.pixel(5, 5) & 0x00FFFFFF));
}

PC_TEST(image, rect_math) {
    RectI a(0, 0, 10, 10);
    RectI b(5, 5, 10, 10);
    RectI in = a.intersect(b);
    PC_CHECK(in.x == 5 && in.y == 5 && in.w == 5 && in.h == 5);
    RectI un = a.united(b);
    PC_CHECK(un.x == 0 && un.y == 0 && un.w == 15 && un.h == 15);
    PC_CHECK(a.contains(PointI(9, 9)));
    PC_CHECK(!a.contains(PointI(10, 10)));
    PC_CHECK_NEAR(rectIoU(a, b), 25.0 / 175.0, 0.001);
    PC_CHECK_STR_EQ(RectI(1, 2, 3, 4).toString(), "(1,2 3x4)");
}

PC_TEST(config, parse_v1_text) {
    const std::string path = "UserData/unit_test_config.txt";
    writeTextFile(path,
                  "# comment\n"
                  "vision main https://api.example.com/v1 sk-key1 model-vision\n"
                  "text coder https://api.example.com/v1 sk-key2 model-code\n"
                  "route vision main\n"
                  "route coding coder\n"
                  "option max_steps 42\n"
                  "option shot_width 960\n");
    Config cfg;
    PC_CHECK(cfg.loadText(path));
    PC_CHECK_EQ((int)cfg.models().size(), 2);
    const ModelConfig* v = cfg.route("vision");
    PC_CHECK(v != nullptr);
    if (v) {
        PC_CHECK_STR_EQ(v->model, "model-vision");
        PC_CHECK(v->vision);
    }
    PC_CHECK_EQ(cfg.optInt("max_steps", 0), 42);
    PC_CHECK_EQ(cfg.optInt("shot_width", 0), 960);
    PC_CHECK_EQ(cfg.optInt("missing", 7), 7);
}

PC_TEST(config, parse_v2_json) {
    const std::string path = "UserData/unit_test_config.json";
    writeTextFile(path,
                  "{\n"
                  "  \"models\": {\"v1\": {\"base_url\": \"https://x/v1\", \"api_key\": \"k\", \"model\": \"m1\", \"vision\": true}},\n"
                  "  \"routes\": {\"vision\": \"v1\"},\n"
                  "  \"vision\": {\"ocr\": false, \"shot_width\": 800, \"capture_fps\": 30},\n"
                  "  \"agent\": {\"max_steps\": 12, \"auto_verify\": false}\n"
                  "}\n");
    Config cfg;
    PC_CHECK(cfg.loadJson(path));
    PC_CHECK(cfg.route("vision") != nullptr);
    PC_CHECK(cfg.vision().enableOcr == false);
    PC_CHECK_EQ(cfg.vision().agentShotWidth, 800);
    PC_CHECK_NEAR(cfg.vision().captureFps, 30.0, 0.001);
    PC_CHECK_EQ(cfg.agent().maxSteps, 12);
    PC_CHECK(cfg.agent().autoVerify == false);
}

PC_TEST(png, encode_decode_rgb24) {
    std::vector<uint8_t> rgb(16 * 8 * 3);
    for (size_t i = 0; i < rgb.size(); i++) rgb[i] = (uint8_t)(i * 7);
    std::vector<uint8_t> png = encodePng(rgb.data(), 16, 8, PngColorFormat::RGB24);
    PC_CHECK(png.size() > 40);
    const std::string path = "UserData/unit_test_rgb.png";
    PC_CHECK(writeBinaryFile(path, png));
    std::vector<uint8_t> decoded;
    int w = 0, h = 0;
    PC_CHECK(decodePng(path, decoded, w, h));
    PC_CHECK(w == 16 && h == 8);
    PC_CHECK_EQ(decoded.size(), (size_t)(16 * 8 * 4));
}

PC_TEST(util, path_helpers) {
    PC_CHECK_STR_EQ(fileName("C:\\a\\b\\c.txt"), "c.txt");
    PC_CHECK_STR_EQ(fileStem("C:\\a\\b\\c.txt"), "c");
    PC_CHECK_STR_EQ(fileExt("C:\\a\\b\\C.PNG"), "png");
    PC_CHECK(endsWith("hello.png", ".png"));
    PC_CHECK(startsWith("hello.png", "hel"));
}

PC_TEST(util, split_join) {
    auto parts = split("a,b,c", ',');
    PC_CHECK_EQ(parts.size(), (size_t)3);
    PC_CHECK_STR_EQ(join(parts, "-"), "a-b-c");
}
