// paperclip/include/paperclip/vision/cv.h
// Paperclip's own lightweight computer-vision primitives (no OpenCV).
// Everything here is deterministic, allocation-light and tuned for 1080p
// desktop frames on a CPU: this is the "local vision engine" pixel layer.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paperclip/vision/image.h"

namespace pc {
namespace cv {

// ------------------------------ grayscale / threshold ------------------------------
// Integral image (summed area table) for O(1) box statistics.
struct Integral {
    int width = 0;
    int height = 0;
    std::vector<uint64_t> sum;
    std::vector<uint64_t> sqsum;
    void build(const Image& gray);
    uint64_t areaSum(const RectI& r) const;
    double mean(const RectI& r) const;
    double variance(const RectI& r) const;
    double stdDev(const RectI& r) const;
};

Image thresholdOtsu(const Image& gray, int* outThreshold = nullptr);
Image thresholdAdaptive(const Image& gray, int blockSize = 15, double c = 8.0);
Image thresholdFixed(const Image& gray, int threshold);
int otsuThreshold(const Image& gray);

// ------------------------------ filters ------------------------------
Image boxBlur(const Image& gray, int radius);
Image gaussianBlur(const Image& gray, int radius);
Image medianBlur(const Image& gray, int radius);
Image dilate(const Image& bin, int radius);
Image erode(const Image& bin, int radius);
void sobel(const Image& gray, Image& outDx, Image& outDy);
Image gradientMagnitude(const Image& gray);
Image canny(const Image& gray, double lowThreshold = 40.0, double highThreshold = 100.0);
// Directional gradient energy: useful for detecting flat UI edges vs text.
Image edgeOrientationEnergy(const Image& gray, int orientationDeg);

// ------------------------------ binary analysis ------------------------------
struct Component {
    RectI box;
    int area = 0;             // pixel count
    int label = 0;
    double fillRatio = 0;     // area / box.area
    PointI centroid;
};

// 8-connected components on a GRAY8 binary image (0 = background).
std::vector<Component> connectedComponents(const Image& bin, int minArea = 4, int maxArea = 0);
// Labels image (int32 per pixel, 1-based; 0 = background). Returns label count.
int labelComponents(const Image& bin, std::vector<int32_t>& labels, std::vector<Component>& out,
                    int minArea = 4);

// Group nearby boxes into rows (text lines / list items). tolerancePx: vertical gap.
std::vector<RectI> groupIntoRows(const std::vector<RectI>& boxes, int tolerancePx = 4);
std::vector<RectI> groupIntoColumns(const std::vector<RectI>& boxes, int tolerancePx = 4);

// ------------------------------ structural detection ------------------------------
// Rectangles with near-uniform borders: buttons, cards, panels, input fields.
struct RectCandidate {
    RectI box;
    float score = 0;             // 0..1 confidence it is a UI container
    int borderStrength = 0;
    bool filled = false;
    bool rounded = false;
};
std::vector<RectCandidate> detectRectangles(const Image& gray, const RectI& roi = RectI(),
                                            int minSize = 8, int maxSize = 2000);

// Text line localisation using Stroke Width Transform style analysis (no OCR).
struct TextLine {
    RectI box;
    float confidence = 0;        // 0..1
    int estHeight = 0;           // glyph height
    int wordCount = 0;
    bool bold = false;
    int orientation = 0;         // 0 = horizontal, 90 = vertical
};
std::vector<TextLine> detectTextLines(const Image& gray, const RectI& roi = RectI(),
                                      int minHeight = 8, int maxHeight = 80);

// Dominant color of a region as 0xAARRGGBB.
uint32_t dominantColor(const Image& img, const RectI& r);
// True when a region is visually flat (few distinct colors) -> background/panel.
bool isFlatRegion(const Image& img, const RectI& r, double maxStdDev = 4.0);

// ------------------------------ matching ------------------------------
struct TemplateMatch {
    RectI box;
    float score = 0;             // normalized cross correlation, -1..1
};
// Normalized cross correlation template matching over a region.
std::vector<TemplateMatch> matchTemplate(const Image& haystack, const Image& needle,
                                         double minScore = 0.75, int maxResults = 8,
                                         const RectI& roi = RectI());

// Multi-scale normalized cross correlation (game visual robustness: UI/game elements
// are often rendered at 0.75x / 1.0x / 1.25x of the captured template size).
// Runs matchTemplate at 0.75 / 1.00 / 1.25 needle scales, keeps the best spatially
// distinct matches across scales and returns them sorted by score (descending).
// Match.box is always in haystack coordinates; its width/height identify the scale
// (0.75x/1.0x/1.25x of needle). Large haystacks use a 0.5 downscaled coarse pass
// plus full-resolution local refinement so 1080p stays in the tens of milliseconds.
std::vector<TemplateMatch> matchTemplateMultiScale(const Image& haystack, const Image& needle,
                                                   double minScore = 0.75, int maxResults = 8,
                                                   const RectI& roi = RectI());

// Structural similarity of two equal-sized/ratio crops (0..1).
double regionSimilarity(const Image& a, const RectI& ra, const Image& b, const RectI& rb);

// ------------------------------ change detection ------------------------------
struct DiffResult {
    RectI bbox;                       // union of changed pixels
    double changedRatio = 0;          // changed / area
    Image mask;                       // GRAY8, 255 = changed
    std::vector<RectI> regions;       // clustered change regions
    bool significant(double minRatio = 0.002, int minPixels = 40) const;
};
DiffResult frameDiff(const Image& a, const Image& b, int lumaThreshold = 24,
                     const RectI& roi = RectI());
// Changed-pixel ratio inside a single region (cheap verification primitive).
double changedRatio(const Image& a, const Image& b, const RectI& region, int lumaThreshold = 24);

// ------------------------------ fingerprints ------------------------------
uint64_t perceptualHash(const Image& img);                 // 64-bit dHash of luma
uint64_t regionHash(const Image& img, const RectI& r);      // appearance fingerprint
double hammingSimilarity(uint64_t a, uint64_t b);           // 0..1

// ------------------------------ utils ------------------------------
// Fast downscale using area averaging (better than bilinear for OCR input).
Image areaDownscale(const Image& src, int maxWidth);
// Binary morphology convenience: open then close to clean noise.
Image cleanBinary(const Image& bin, int radius = 1);
// Saliency heat map (edge density + color contrast), GRAY8 0..255.
Image saliencyMap(const Image& img);

}  // namespace cv
}  // namespace pc
