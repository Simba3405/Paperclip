// paperclip/include/paperclip/vision/motion.h
// Dynamic vision: motion detection, tracking and scene-change analysis.
//
// The rest of the vision stack answers "what is on screen right now". This layer
// answers "what is *moving* and how fast" - required for animations, video,
// games and any task where the UI changes quickly. Designed for 30-60 fps on a
// 1080p stream by only analysing changed pixels.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/vision/image.h"

namespace pc {
namespace motion {

// One moving blob observed in a frame (already associated across frames).
struct MotionRegion {
    int id = -1;                 // stable tracking id (-1 = newly appeared)
    RectI box;                   // bounding box in frame coordinates
    PointI centroid;
    PointI prevCentroid;
    double velocityPxPerSec = 0;
    double directionDeg = 0;     // 0 = right, 90 = down (screen coordinates)
    double energy = 0;           // 0..1, fraction of changed pixels in the box
    double areaRatio = 0;        // box area / frame area
    int ageFrames = 0;           // how many frames this track has been alive
};

// Summary of one analyse() call.
struct MotionFrame {
    std::vector<MotionRegion> regions;
    double changedRatio = 0;     // changed pixels / frame pixels
    double motionEnergy = 0;     // aggregate 0..1 "how busy" the frame is
    bool sceneChanged = false;   // large-area change (window switch, page flip)
    uint64_t seq = 0;
    double timestampMs = 0;
    double analyzeMs = 0;
};

// Aggregate over a time window (used by the `<watch/>` agent tool).
struct MotionTimeline {
    double durationMs = 0;
    int frames = 0;
    double avgChangedRatio = 0;
    double peakChangedRatio = 0;
    double avgMotionEnergy = 0;
    int sceneChanges = 0;
    std::vector<MotionRegion> tracks;      // strongest tracks seen in the window
    std::string summary() const;           // Chinese one-liner for the model
};

struct MotionConfig {
    int lumaThreshold = 24;      // per-pixel difference to count as changed
    int minRegionArea = 48;      // ignore tiny noise blobs
    int maxRegions = 12;         // cap per frame
    double sceneChangeRatio = 0.35;  // frame delta above this = scene changed
    double trackIouThreshold = 0.20; // association threshold between frames
    int maxTrackMisses = 5;      // frames a track may disappear before dropping
};

class MotionAnalyzer {
public:
    MotionAnalyzer();
    ~MotionAnalyzer();
    MotionAnalyzer(const MotionAnalyzer&) = delete;
    MotionAnalyzer& operator=(const MotionAnalyzer&) = delete;

    void reset();
    void setConfig(const MotionConfig& config) { config_ = config; }
    const MotionConfig& config() const { return config_; }
    bool ready() const { return hasPrev_; }

    // Feed the next frame (any pixel format; internally converted to gray).
    MotionFrame analyze(const Image& frame, double timestampMs);

    // Aggregate the frames analysed so far into a timeline.
    MotionTimeline timeline() const;

private:
    struct TrackState {
        int id = 0;
        RectI box;
        PointI centroid;
        PointI prevCentroid;
        double lastSeenMs = 0;
        int ageFrames = 0;
        int misses = 0;
        double peakEnergy = 0;
        double peakVelocity = 0;
        double directionDeg = 0;
        double totalMoved = 0;
    };
    struct Impl;
    std::unique_ptr<Impl> impl_;
    MotionConfig config_;
    bool hasPrev_ = false;
};

}  // namespace motion
}  // namespace pc
