#ifndef MOVINGOBJECTTRACKER_H
#define MOVINGOBJECTTRACKER_H

#include <QColor>
#include <QImage>
#include <QPointF>
#include <QRectF>
#include <deque>
#include <vector>

struct TrackedObject {
    int id = 0;
    QColor color;
    QPointF position;          // Current (or predicted) centroid in full-res image pixels
    QPointF velocity;          // Smoothed velocity in px/frame
    QRectF bbox;               // Bounding box in full-res image pixels
    double areaPx = 0.0;       // Area in full-res px^2
    double meanIntensity = 0.0;
    double matchScore = 0.0;   // Latest visual NCC score (0..1) when template-matched
    int hitCount = 0;          // Total frames matched
    int missedFrames = 0;      // Consecutive frames missed (object permanence counter)
    bool occluded = false;     // True while held via object permanence
    bool templateLocked = false; // True when currently locked via visual template matching
    std::deque<QPointF> trail; // Recent centroid history in full-res image pixels
};

struct MotionTrackerConfig {
    int diffThreshold = 12;       // Luminance difference threshold (4..80)
    int minAreaPx = 60;           // Minimum blob area in full-res px^2
    int maxAreaPx = 120000;       // Maximum blob area in full-res px^2
    double maxMatchDistPx = 95.0; // Base centroid association gate in full-res px
    int maxMissedFrames = 150;    // Object permanence window in frames (0..300)
    int minConfirmFrames = 2;     // Hits required before a track is confirmed/shown
    int maxTrailPoints = 100;     // Max trail history length per track
    float bgAlpha = 0.008f;       // Slow adaptive background learning rate
};

class MovingObjectTracker
{
public:
    MovingObjectTracker() = default;

    void setConfig(const MotionTrackerConfig &config) { m_config = config; }
    const MotionTrackerConfig &config() const { return m_config; }

    void reset();

    // Process one camera frame and return confirmed tracked objects (including
    // those locked via visual template matching or held via object permanence).
    std::vector<TrackedObject> processFrame(const QImage &image,
                                            bool stageMoved = false,
                                            const QPointF &stageImageShiftPx = QPointF());

    const std::vector<TrackedObject> &confirmedTracks() const { return m_confirmed; }
    int visibleCount() const { return m_visibleCount; }
    int occludedCount() const { return m_occludedCount; }

private:
    struct BlobDetection {
        QRectF bbox;
        QPointF centroid;
        double areaPx = 0.0;
        double meanIntensity = 0.0;
        bool hasTemporalMotion = false;
    };

    struct AppearanceTemplate {
        int w = 0;          // Template sample grid width
        int h = 0;          // Template sample grid height
        int cellStep = 1;   // Stride in working-grid cells per template sample
        std::vector<float> patch; // Zero-mean, unit-L2-norm patch (or raw before norm)
        std::vector<float> raw;   // Raw grayscale patch for smooth EMA updates
        double stddev = 0.0;
        bool valid = false;
    };

    struct InternalTrack {
        TrackedObject obj;
        QPointF lastObservedPos;
        QPointF spawnPos;
        double maxDispFromSpawn = 0.0;
        int motionlessFrames = 0;
        AppearanceTemplate tmpl;
    };

    void extractDownsampledGray(const QImage &image, std::vector<uint8_t> &grayOut,
                                int &gridW, int &gridH, int &scale) const;
    void cleanMask(const std::vector<uint8_t> &src, std::vector<uint8_t> &dst,
                   int w, int h) const;
    std::vector<BlobDetection> extractBlobs(const std::vector<uint8_t> &mask,
                                            const std::vector<uint8_t> &gray,
                                            const std::vector<uint8_t> &lagGray,
                                            int w, int h, int scale, int motionThresh) const;
    void captureOrUpdateTemplate(InternalTrack &entry,
                                 const std::vector<uint8_t> &gray,
                                 int w, int h, int scale, float blendAlpha) const;
    bool searchTemplateNCC(const InternalTrack &entry,
                           const std::vector<uint8_t> &gray,
                           int w, int h, int scale,
                           const QPointF &centerFullPx,
                           double searchRadiusFullPx,
                           double minScore,
                           QPointF &bestCenterFullPx,
                           double &bestScore) const;
    void updateTracks(const std::vector<BlobDetection> &detections,
                      const std::vector<uint8_t> &gray,
                      int gridW, int gridH, int scale,
                      int fullW, int fullH,
                      bool globalShift);

    MotionTrackerConfig m_config;
    bool m_initialized = false;
    int m_gridW = 0;
    int m_gridH = 0;
    int m_scale = 2;
    std::vector<float> m_bg;
    std::vector<uint8_t> m_grayBuf;
    std::deque<std::vector<uint8_t>> m_grayHistory;
    std::vector<uint8_t> m_maskBuf;
    std::vector<uint8_t> m_morphBuf;

    int m_nextId = 1;
    std::vector<InternalTrack> m_tracks;
    std::vector<TrackedObject> m_confirmed;
    int m_visibleCount = 0;
    int m_occludedCount = 0;
};

#endif // MOVINGOBJECTTRACKER_H
