// paperclip/include/paperclip/vision/ocr.h
// Local OCR engine. Primary backend: in-process Windows.Media.Ocr (WinRT via the
// raw ABI, no extra runtime). Fallbacks are provided by the implementation and
// reported via backendName().
#pragma once

#include <string>
#include <vector>

#include "paperclip/vision/elements.h"
#include "paperclip/vision/image.h"

namespace pc {

struct OcrOptions {
    // Downscale wide frames before recognition (Windows OCR has a pixel limit
    // and smaller inputs are much faster); coordinates are mapped back.
    int maxWidth = 1600;
    bool wordBoxes = true;
    // Bias recognition towards UI text: upscale small crops 2x.
    bool upscaleSmall = true;
};

class OcrEngine {
public:
    OcrEngine();
    ~OcrEngine();
    OcrEngine(const OcrEngine&) = delete;
    OcrEngine& operator=(const OcrEngine&) = delete;

    static bool available();

    // langTag such as "zh-Hans-CN"; empty = user profile languages.
    bool initialize(const std::string& langTag = "");
    void shutdown();
    bool ready() const { return ready_; }

    // Recognize text in an image (image coordinates returned).
    std::vector<OcrLine> recognize(const Image& image, const OcrOptions& options = {});

    const std::string& language() const { return language_; }
    const std::string& backendName() const { return backend_; }
    double lastRecognizeMs() const { return lastRecognizeMs_; }
    const std::string& lastError() const { return lastError_; }

    // Convenience: run OCR over a full snapshot frame and merge lines into it.
    void annotate(Snapshot& snapshot, const OcrOptions& options = {});

    // Opaque implementation type (defined in ocr_win.cpp). Public so file-local
    // helpers can take a reference; the instance itself stays private.
    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
    bool ready_ = false;
    std::string language_;
    std::string backend_ = "none";
    double lastRecognizeMs_ = 0;
    mutable std::string lastError_;
};

}  // namespace pc
