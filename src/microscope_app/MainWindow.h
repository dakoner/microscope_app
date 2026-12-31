#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QGroupBox>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPointF>
#include <QPushButton>
#include <QRadioButton>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QString>
#include <QTabWidget>
#include <QTimer>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Ui {
class MainWindow;
}

class MindVisionCamera;
class VideoThread;
class CNCControlPanel;
class LEDController;
class WaypointPanel;
class MosaicPanel;
class IntensityChart;
class HistogramWidget;
class ScanConfigPanel;
class ColorPickerWidget;
class PythonScintillaEditor;
class QsciScintilla;
struct _object;
typedef _object PyObject;

#include "MovingObjectTracker.h"

#ifndef MICROSCOPE_ENABLE_YOLO
#define MICROSCOPE_ENABLE_YOLO 0
#endif

#if MICROSCOPE_ENABLE_YOLO
// Include for Detection struct (needed for std::vector<Detection>)
#include "YOLOInferenceWorker.h"

class YOLOInferenceWorker; // Forward declare again for the member pointer
#endif

class MainWindow : public QMainWindow {
  Q_OBJECT
public:
  explicit MainWindow(QWidget *parent = nullptr);
  ~MainWindow() override;

  // Thread-affine entry points used by the local MCP bridge.  These are kept
  // deliberately small so an AI client can use the same code paths as the UI.
  std::string mcpStatusJson() const;
  std::string mcpStartCameraJson();
  std::string mcpStopCameraJson();
  std::string mcpSnapshotJson();
  std::string mcpSetRecordingJson(bool enabled);
  std::string mcpSetExposureJson(double milliseconds);
  std::string mcpSetGainJson(int gain);
  std::string mcpSetAutoExposureJson(bool enabled);
  std::string mcpSetYoloJson(bool enabled);
  std::string mcpMoveStageJson(double xMm, double yMm, int feedrate);
  std::string mcpEmergencyStopStageJson();
  // Rectangular mosaic scan.  Unset optional arguments keep the values the
  // Stage Control panel currently shows.
  std::string mcpStartScanJson(double xMin, double yMin, double xMax,
                               double yMax, std::optional<int> feedrate = {},
                               std::optional<bool> serpentine = {},
                               std::optional<bool> homeX = {},
                               std::optional<bool> homeY = {});
  std::string mcpCancelScanJson();
  // Closed-loop autofocus over the Z axis.
  std::string mcpStartAutofocusJson(double rangeMm, double stepMm);
  std::string mcpCancelAutofocusJson();
  // Saved waypoints / specimen bookmarks.
  std::string mcpListWaypointsJson() const;
  std::string mcpSaveWaypointJson(const std::string &name);
  std::string mcpGotoWaypointJson(const std::string &idOrName, bool includeZ);
  std::string mcpDeleteWaypointJson(const std::string &idOrName);

protected:
  void closeEvent(QCloseEvent *event) override;
  void resizeEvent(QResizeEvent *event) override;
  void changeEvent(QEvent *event) override;
  void keyPressEvent(QKeyEvent *event) override;
  void keyReleaseEvent(QKeyEvent *event) override;
  bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
  // Camera
  void onStartClicked();
  void onStopClicked();
  void onRecordClicked();
  void onSnapshotClicked();
  void onHomeAndRunClicked();
  void onCameraConnectionModeChanged(int index);
  void onReconnectCameraClicked();
  void onMicroscopeModeChanged(bool inverted);

  // Camera settings
  void onAutoExposureToggled(bool checked);
  void onRoiToggled(bool checked);
  void onExposureTimeChanged(double value);
  void onExposureSliderChanged(int value);
  void onGainChanged(int value);
  void onGainSliderChanged(int value);
  void onAeTargetChanged(int value);
  void onAeSliderChanged(int value);
  void onTriggerModeChanged(int id, bool checked);
  void onSoftTriggerClicked();
  void onTriggerCountChanged(int value);
  void onTriggerDelayChanged(int value);
  void onTriggerIntervalChanged(int value);
  void onExtModeChanged(int index);
  void onExtJitterChanged(int value);
  void onExtShutterChanged(int index);
  void onStrobeModeChanged(int index);
  void onStrobePolarityChanged(int index);
  void onStrobeDelayChanged(int value);
  void onStrobeWidthChanged(int value);
  void onAutoWbToggled(bool checked);
  void onWbOnceClicked();
  void onWbResetClicked();
  void onWbGainSpinChanged();
  void pollCameraParams();

  // Frame pipeline
  void updateFrame(QImage image, double frameTimestampSec);
  // Push one sharpness measurement per camera frame into the stage panel's
  // closed-loop autofocus search.
  void updateFocusMetric(const QImage &image);
  void updateFps(double fps);
  void updateServerFps(double fps);
  void handleError(QString message);

#if MICROSCOPE_ENABLE_YOLO
  // YOLO inference
  void onYoloToggled(bool checked);
  void onYoloConfChanged(double value);
  void onDetectionsReady(const std::vector<Detection> &detections);
  void onYoloError(const QString &message);
#endif

  // Moving object tracking (CV)
  void onMotionTrackToggled(bool checked);
  void onMotionTrackConfigChanged();
  void onMotionTrackResetClicked();
  void onMotionTrackItemClicked(QListWidgetItem *item);
  void stopFollowingTrack(const QString &reason = QString());

  // Python console
  void startPythonInterpreter();
  void stopPythonInterpreter();
  void runPythonCode(const QString &command);

  // Ruler / Measurement
  void onRulerToggled(bool checked);
  void calibrateRuler();
  void autoCalibrateRuler();
  void onRulerCalibrationChanged(double value);
  void onShowProfileToggled(bool checked);

  // Color Picker
  void onColorPickerToggled(bool checked);

  // Mosaic / Scan
  void onCncPositionUpdated(double x, double y, double z,
                            qint64 sourceTimestampMs = 0);
  void onCncStateUpdated(const QString &state);
  void onMosaicMoveRequested(double x, double y);
  void onMosaicScanRequested(double xMin, double yMin, double xMax,
                             double yMax);
  void startScan(const QVector<QRectF> &areas, bool homeX, bool homeY,
                 bool serpentine, int feedrate,
                 bool homeXAtStart = false, bool homeYAtStart = false,
                 bool scanAlongX = false,
                 int returnFeedrate = 1500,
                 int stripOverlapPercent = 30);
  void scanNextRow();
  void onScanRowStartReady();
  void onRowFinished();
  void cancelScan();
  void onScanFinished();

  // Closed-loop autofocus
  void onAutofocusStarted();
  void onAutofocusFinished(bool success, double bestZMm, double bestScore,
                           const QString &message);

  // Saved waypoints / specimen bookmarks
  void onSaveWaypointRequested(const QString &name);
  void onUpdateWaypointRequested(const QString &waypointId);
  void onGotoWaypointRequested(const QString &id, const QString &name,
                               double xMm, double yMm, double zMm,
                               bool includeZ);
  void syncWaypointsToMosaic();
  bool isTextInputFocused() const;
  bool handleJogKeyEvent(QKeyEvent *event, bool pressed);
  void updateKeyboardJog();
  void clearKeyboardJog();

  void log(const QString &message) const;

private:
  void connectSignals();
  void createCameraConnectionPanel();
  void createIlluminationContourPanel();
  void drawIlluminationContourOverlay(QPixmap &display);
  void createTrackingTab(int insertIndex);
  void updateMotionTrackingUi(bool force = false);
  bool isManualJogging() const;
  void setTrackingPausedForJog(bool paused);
  void updateStageFollowForTracks(const QImage &image);
  void syncCameraConnectionFromUi();
  int effectiveRemoteStreamQuality() const;
  void updateCameraConnectionStatusLabel();
  void createPythonConsole();
  bool
  executePythonCode(const QString &code,
                    const std::function<void(const QString &)> &appendOutput);
  void appendPythonScriptOutput(const QString &text);
  void loadPythonScriptFromDisk();
  void runPythonScriptEditorContents();
  void toggleCenterViewTab();
  void repositionPipOverlays();
  void startScanRecording();
  void stopScanRecording(bool completed);
  bool setupNextScanRegion();
  double monotonicNowSec() const;
  double resolveFrameTimestampSec(qint64 sourceTimestampMs);
  void addPoseSample(double x, double y, double timestampSec);
  bool interpolatedPoseAt(double timestampSec, double &xOut,
                          double &yOut) const;
  bool interpolatedPoseAndVelocityAt(double timestampSec, double &xOut,
                                     double &yOut, double &vxOut,
                                     double &vyOut) const;
  bool flushPendingScanFrames(bool forceAll);
  bool flushPendingLiveMosaicFrames(bool forceAll);
  void maybeUpdateMosaicPipPreview(bool force = false);
  void syncUi();
  void updateSliderFromTime(double current, double minVal, double maxVal);
  void refreshVideoLabel();
  void updateFrameStatsLabel();
  void refreshFpsLabel();
  void updateCameraCursorStatus(const QPointF &imagePos);
  void updateMosaicCursorStatus(double imgX, double imgY, double mmX,
                                double mmY, bool inBounds);
  void clearCursorStatus();
  QPointF getImageCoords(const QPointF &mousePos, bool clamp = false);
  void updateVideoCursor();
  void cancelCameraPan();
  void dispatchCameraPanStep(bool forceFinal);
  void updateRulerStats();
  void updateIntensityProfile(QPointF p1, QPointF p2,
                              const QImage *image = nullptr);
  void updateHistogram(const QImage &image);
  void updateHistogramPointer(const QPointF &pos);
  void updateColorPicker(const QPointF &pos);
  void applyCameraSettings();
  void rebuildWhiteBalanceLuts();
  void syncWhiteBalanceUiFromState();
  void applySoftwareWhiteBalance(QImage &image) const;
  bool computeAutoWhiteBalanceGains(const QImage &image, int &rOut, int &gOut,
                                    int &bOut) const;
  void refreshWhiteBalancePreview();
  void updateWhiteBalanceStatusLabel();
  void initMosaicPanel(bool forceRecreate = false);
  void loadSettings();
  void saveSettings();
  void loadStageSettings();
  void writeScanMetadataFile(int imageWidth, int imageHeight, bool completed);
  void appendScanFrameMetadata(int imageWidth, int imageHeight,
                               double frameTimestampSec, double stageX,
                               double stageY, int segmentNumber = -1);
  void initializeScanCompositeBuffer(int imageWidth, int imageHeight);
  void resetScanCompositeBuffer();
  void updateScanCompositeBuffer(const QImage &image, double stageXmm,
                                 double stageYmm);
  void saveScanCompositeBuffer();
  void finalizeScanRegionAsync(bool completed, bool saveComposite);
  void reapFinishedScanFinalizers();
  void waitForScanFinalizers();

  // Camera
  MindVisionCamera *m_camera = nullptr;
  VideoThread *m_videoThread = nullptr;
  VideoThread *m_scanVideoThread = nullptr;
  bool m_isCameraRunning = false;
  bool m_recordingRequested = false;
  bool m_remoteRecordingTarget = false;
  double m_currentFps = 30.0;
  double m_serverFps = 0.0;
  double m_lastUiUpdateTime = 0.0;
  double m_lastMosaicUpdateTime = 0.0;
  double m_lastVideoPipUpdateTime = 0.0;
  std::uint64_t m_framesReceivedCount = 0;
  std::uint64_t m_framesWrittenToMosaicCount = 0;
  QPixmap m_currentPixmap;
  QImage m_currentImage;
  QPointF m_histogramPointer;
  bool m_hasHistogramPointer = false;
  QSize m_lastVideoLabelSize;

  // Hardware
  CNCControlPanel *m_cncControlPanel = nullptr;
  LEDController *m_ledController = nullptr;
  WaypointPanel *m_waypointPanel = nullptr;

    // Mosaic / Scan
    MosaicPanel *m_mosaicPanel = nullptr;
    QWidget *m_mosaicTabContainer = nullptr;
    ScanConfigPanel *m_scanPanel = nullptr;
    QPushButton *m_btnBookmark = nullptr;
    double m_currentCncXMm = 0.0;
    double m_currentCncYMm = 0.0;
    double m_currentCncZMm = 0.0;
    bool m_hasCncPosition = false;
    double m_lastFocusSampleTime = 0.0;
    // Auto exposure is paused while autofocus searches, because a changing
    // exposure changes the sharpness score and would mislead the search.
    bool m_autoExposureBeforeAutofocus = false;
    QString m_cncState = "Idle";
    bool m_isScanning = false;
    QVector<QRectF> m_scanRegions;
    int m_scanRegionIndex = 0;
    int m_scanCurrentRow = 0;
    int m_scanTotalRows = 0;
    int m_scanCompletedStrips = 0;
    // Column-based scanning variables
    int m_scanCurrentCol = 0;
    int m_scanTotalCols = 0;
    double m_scanStepX = 0;
    double m_scanCurrentX = 0;
    double m_scanXMin = 0, m_scanYMin = 0, m_scanXMax = 0, m_scanYMax = 0;
    bool m_scanHomeX = false, m_scanHomeY = false;
    bool m_scanSerpentine = false;
    bool m_scanAlongX = false;
    int m_scanFeedrate = 500;
    int m_scanReturnFeedrate = 1500;
    int m_scanStripOverlapPct = 30;
    double m_scanStepY = 0;
    double m_scanCurrentY = 0;
    bool m_scanIsFirstStrip = true;
    double m_scanFovXMm = 0, m_scanFovYMm = 0;
    // Effective stage-mm -> image-pixel scale used to lay out the composite.
    // Defaults to the ruler calibration; override per axis when the stage does
    // not travel exactly the commanded distance.
    double m_scanScaleXPxPerMm = 0.0, m_scanScaleYPxPerMm = 0.0;
    // Camera sensor rotation relative to the stage axes (0/90/180/270).
    int m_scanCameraRotationDeg = 0;
    double scanScaleXPxPerMm() const
    {
        return m_scanScaleXPxPerMm > 0.0 ? m_scanScaleXPxPerMm : m_rulerCalibration;
    }
    double scanScaleYPxPerMm() const
    {
        return m_scanScaleYPxPerMm > 0.0 ? m_scanScaleYPxPerMm : m_rulerCalibration;
    }
    QString m_scanVideoOutputDir;
    qint64 m_scanSessionTimestamp = 0;
    bool m_scanRecordingActive = false;
    bool m_scanCaptureEnabled = false;
    int m_scanCaptureSegmentNumber = 0;
    QString m_scanVideoFilename;
    double m_scanRecordFps = 0.0;
    double m_scanRecordFpsRequested = 0.0;
    double m_scanRecordFpsMeasured = 0.0;
    int m_scanRecordFramesWritten = 0;
    int m_scanRecordFramesDropped = 0;
    struct ScanCompositeStamp {
        QImage image;
        double stageXmm = 0.0;
        double stageYmm = 0.0;
    };
    struct ScanCompositeTile {
        std::vector<std::uint8_t> rgb; // tileW * tileH * 3 (RGB888, initialized to 255 = white)
        std::vector<std::uint8_t> cov; // tileW * tileH (0..255 quality, initialized to 0)
    };
    struct ScanCompositeBuffer {
        static constexpr int kTileSize = 512;
        // Cap in-RAM composite tiles to ~1 GiB (1024 * 512x512 * 4B = 1 GiB) so
        // large full-plate scans never exhaust system RAM or trigger OS paging stalls.
        // Evicted tiles spill transparently to a temporary file in the scan directory
        // and reload on demand if touched again or during final BigTIFF export.
        static constexpr std::size_t kMaxResidentTiles = 1024;
        static constexpr std::size_t kMaxStampQueueDepth = 256;
        int widthPx = 0;
        int heightPx = 0;
        int tilesX = 0;
        int tilesY = 0;
        double scaleX = 0.0;
        double scaleY = 0.0;
        double scanXMin = 0.0;
        double scanYMin = 0.0;
        int cameraRotationDeg = 0;
        std::vector<std::unique_ptr<ScanCompositeTile>> tiles;

        // LRU disk-spill cache state (accessed exclusively by stampThread while stamping,
        // and by the finalizer thread after finishStamping() joins stampThread).
        QString spillFilePath;
        std::FILE *spillFile = nullptr;
        std::int64_t spillWritePos = 0;
        std::size_t spillEvictions = 0;
        std::vector<std::int64_t> tileSpillOffsets;
        std::list<std::size_t> lruList;
        std::vector<std::list<std::size_t>::iterator> lruPos;
        std::vector<std::uint8_t> inLru;

        // Background stamping state so 1280x1024 Voronoi compositing & tile allocations
        // never block the GUI thread during high-speed 3000 mm/min scans.
        std::mutex stampMutex;
        std::condition_variable stampCv;
        std::deque<ScanCompositeStamp> stampQueue;
        bool stampStop = false;
        std::thread stampThread;
        int weightLutW = 0;
        int weightLutH = 0;
        std::vector<std::uint16_t> weightLutX;
        std::vector<std::uint16_t> weightLutY;

        ~ScanCompositeBuffer()
        {
            finishStamping(false);
            closeAndRemoveSpillFile();
        }

        bool isValid() const { return widthPx > 0 && heightPx > 0 && !tiles.empty(); }
        int tileWidth(int tx) const
        {
            const int rem = widthPx - tx * kTileSize;
            return rem < kTileSize ? rem : kTileSize;
        }
        int tileHeight(int ty) const
        {
            const int rem = heightPx - ty * kTileSize;
            return rem < kTileSize ? rem : kTileSize;
        }
        static bool seekFile64(std::FILE *fp, std::int64_t offset)
        {
#ifdef _WIN32
            return _fseeki64(fp, offset, SEEK_SET) == 0;
#else
            return fseeko(fp, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
        }
        bool openSpillFileLocked();
        void evictLruTile();
        ScanCompositeTile &ensureTileResident(int tx, int ty);
        void closeAndRemoveSpillFile();
        void finishStamping(bool drainPending)
        {
            {
                std::lock_guard<std::mutex> lock(stampMutex);
                if (!drainPending) {
                    stampQueue.clear();
                }
                stampStop = true;
            }
            stampCv.notify_all();
            if (stampThread.joinable()) {
                stampThread.join();
            }
        }
    };
    std::shared_ptr<ScanCompositeBuffer> m_scanCompositeBuffer;
    int m_scanCompositeWidthPx = 0;
    int m_scanCompositeHeightPx = 0;
    int m_scanCompositeSourceFrameWidthPx = 0;
    int m_scanCompositeSourceFrameHeightPx = 0;
    int m_scanCompositeLastSegment = -1;
    double m_scanCompositeLastPoseXMm = 0.0;
    double m_scanCompositeLastPoseYMm = 0.0;

    // Live mosaic gating & UI throttling during high-FPS scans
    int m_scanMosaicLastSegment = -1;
    double m_scanMosaicLastPoseXMm = 0.0;
    double m_scanMosaicLastPoseYMm = 0.0;
    double m_scanMosaicLastStampSec = 0.0;
    double m_lastFrameStatsUpdateSec = 0.0;
    double m_lastVideoTabScanRefreshSec = 0.0;

    struct ScanFinalizeWorker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<ScanFinalizeWorker> m_scanFinalizeWorkers;
    std::atomic<int> m_pendingScanFinalizers{0};

  struct ScanFrameMetadata {
    int frameIndex = 0;
    int segmentNumber = 0;
    int imageWidthPx = 0;
    int imageHeightPx = 0;
    double frameTimestampSec = 0.0;
    double stageXmm = 0.0;
    double stageYmm = 0.0;
  };
  std::vector<ScanFrameMetadata> m_scanFrameMetadata;

  struct PoseSample {
    double timestampSec = 0.0;
    double xMm = 0.0;
    double yMm = 0.0;
  };
  struct PendingScanFrame {
    QImage image;
    double frameTimestampSec = 0.0;
    int segmentNumber = 0;
  };
  QElapsedTimer m_poseClock;
  std::deque<PoseSample> m_poseSamples;
  std::deque<PendingScanFrame> m_pendingScanFrames;
  std::deque<PendingScanFrame> m_pendingLiveMosaicFrames;
  bool m_hasLastLiveMosaicPose = false;
  double m_lastLiveMosaicPoseXMm = 0.0;
  double m_lastLiveMosaicPoseYMm = 0.0;
  bool m_hasFrameClockOffset = false;
  double m_frameClockOffsetSec = 0.0;
  double m_scanPoseLagSec = 0.0;
  double m_autoLivePoseLagSec = 0.0;
  double m_lastMosaicPipUpdateSec = 0.0;
  double m_lastRawFrameCacheSec = 0.0;
  double m_lastHistogramUpdateSec = 0.0;

#if MICROSCOPE_ENABLE_YOLO
  // YOLO Inference / Tardigrade tracking
  YOLOInferenceWorker *m_yoloWorker = nullptr;
  std::vector<Detection> m_latestDetections;
  bool m_yoloInferenceActive = false;
  float m_yoloConfThreshold = 0.5f;
#endif

  // Tracking tab widgets (YOLO + CV Moving Object Tracker)
  QCheckBox *m_chkYoloInference = nullptr;
  QDoubleSpinBox *m_spinYoloConf = nullptr;
  QSlider *m_sliderYoloConf = nullptr;
  QLabel *m_lblYoloStatus = nullptr;

  MovingObjectTracker m_motionTracker;
  std::vector<TrackedObject> m_latestMotionTracks;
  bool m_motionTrackActive = false;
  bool m_trackingPausedForJog = false;
  bool m_followMoveInFlight = false;
  bool m_motionShowTrails = true;
  bool m_motionHasPrevStage = false;
  double m_motionPrevStageXMm = 0.0;
  double m_motionPrevStageYMm = 0.0;
  double m_lastMotionUiUpdateTime = 0.0;
  int m_followedTrackId = -1;
  double m_followCooldownUntilSec = 0.0;
  bool m_followWarned = false;
  QCheckBox *m_chkMotionTrack = nullptr;
  QCheckBox *m_chkMotionTrails = nullptr;
  QPushButton *m_btnMotionReset = nullptr;
  QPushButton *m_btnStopFollow = nullptr;
  QSpinBox *m_spinMotionThresh = nullptr;
  QSpinBox *m_spinMotionMinArea = nullptr;
  QSpinBox *m_spinMotionMaxArea = nullptr;
  QSpinBox *m_spinMotionMaxDist = nullptr;
  QSpinBox *m_spinMotionPermanence = nullptr;
  QLabel *m_lblMotionStatus = nullptr;
  QLabel *m_lblFollowStatus = nullptr;
  QListWidget *m_motionTracksList = nullptr;

  // False-color illumination contour overlay
  bool m_illumContourEnabled = false;
  bool m_illumContourAutoRange = true;
  bool m_illumContourShowCenter = true;
  int m_illumContourBands = 10;
  int m_illumContourOpacity = 65;
  int m_illumContourBlurRadius = 6;
  QCheckBox *m_chkIllumContour = nullptr;
  QComboBox *m_comboIllumRange = nullptr;
  QSpinBox *m_spinIllumBands = nullptr;
  QSlider *m_sliderIllumOpacity = nullptr;
  QLabel *m_lblIllumOpacityVal = nullptr;
  QCheckBox *m_chkIllumCenter = nullptr;
  QLabel *m_lblIllumMetrics = nullptr;
  QAction *m_actionIllumContour = nullptr;

  // Python interpreter console
  bool m_pythonInitialized = false;
  bool m_pythonHostedExternally = false;
  PyObject *m_pythonGlobals = nullptr;
  QTabWidget *m_pythonIdeTabs = nullptr;
  PythonScintillaEditor *m_pythonEditor = nullptr;
  QsciScintilla *m_pythonScriptEditor = nullptr;
  QPlainTextEdit *m_pythonScriptOutput = nullptr;
  QLabel *m_pythonScriptPathLabel = nullptr;
  QString m_pythonScriptPath;

  // Ruler / Measurement
  bool m_rulerActive = false;
  QPointF m_rulerStart;
  QPointF m_rulerEnd;
  bool m_hasRulerStart = false;
  bool m_hasRulerEnd = false;
  double m_rulerCalibration = 0.0; // px/mm (0 = not calibrated)

  // Color picker
  bool m_colorPickerActive = false;

  // Optics orientation: Inverted flips incoming frames vertically so screen,
  // mosaic, recordings, and click-to-center stay aligned with the stage axes.
  bool m_microscopeInverted = false;

  // White balance (hardware ISP when supported, fast 256-entry RGB LUT fallback
  // otherwise)
  bool m_usingHardwareWb = false;
  bool m_wbAuto = false;
  bool m_wbHasSavedSettings = false;
  int m_wbRedGain = 100;
  int m_wbGreenGain = 100;
  int m_wbBlueGain = 100;
  bool m_wbLutIdentity = true;
  std::array<uchar, 256> m_wbLutR{};
  std::array<uchar, 256> m_wbLutG{};
  std::array<uchar, 256> m_wbLutB{};
  QImage m_lastRawFrame;
  double m_lastAutoWbTime = 0.0;

  // Camera real-time drag-to-pan state & visual feedback
  bool m_cameraPanning = false;
  bool m_cameraPanMoved = false;
  bool m_cameraPanHasOrigin = false;
  bool m_cameraPanSentAny = false;
  bool m_cameraPanWarned = false;
  QPointF m_cameraPanStart;
  QPointF m_cameraPanCurrent;
  double m_cameraPanOriginXMm = 0.0;
  double m_cameraPanOriginYMm = 0.0;
  double m_cameraPanLastSentXMm = 0.0;
  double m_cameraPanLastSentYMm = 0.0;
  double m_cameraPanLastVecX = 0.0;
  double m_cameraPanLastVecY = 0.0;
  QPointF m_cameraPanFeedbackStart;
  QPointF m_cameraPanFeedbackEnd;
  qint64 m_cameraPanFeedbackExpireMs = 0;
  QTimer m_cameraPanTimer;

  // Stage settings
  QVariantMap m_stageSettings;
  bool m_stageAutoConnect = false;

  // Timer
  QTimer m_paramPollTimer;
  QTimer m_jogWatchdogTimer;
  QObject *m_jogReleaseFilter = nullptr;
  QSet<int> m_heldJogKeys;
  QSet<int> m_physicallyHeldJogKeys;
  bool m_jogShiftHeld = false;

  // Ui
  Ui::MainWindow *ui = nullptr;

  // ---- UI elements ----
  QSplitter *m_mainSplitter = nullptr;

  // Video
  QTabWidget *m_centerTabs = nullptr;
  QLabel *m_videoLabel = nullptr;
  QLabel *m_videoPipLabel = nullptr;  // PiP in mosaic tab
  QLabel *m_mosaicPipLabel = nullptr; // PiP in video tab

  // Status bar
  QLabel *m_cursorCoordsLabel = nullptr;
  QLabel *m_fpsLabel = nullptr;
  QLabel *m_framesReceivedLabel = nullptr;
  QLabel *m_framesMosaicLabel = nullptr;

  // Log
  QPlainTextEdit *m_logTextEdit = nullptr;

  // Camera controls
  QPushButton *m_btnRecord = nullptr;
  QPushButton *m_btnSnapshot = nullptr;
  QGroupBox *m_cameraConnectionGroup = nullptr;
  QComboBox *m_comboCameraMode = nullptr;
  QComboBox *m_comboMicroscopeMode = nullptr;
  QLineEdit *m_editRemoteHost = nullptr;
  QSpinBox *m_spinRemotePort = nullptr;
  QComboBox *m_comboRemoteStreamFormat = nullptr;
  QSpinBox *m_spinRemoteJpegQuality = nullptr;
  QCheckBox *m_chkRemoteRecordOnServer = nullptr;
  QPushButton *m_btnConnectCamera = nullptr;
  QLabel *m_lblCameraConnectionStatus = nullptr;
  QCheckBox *m_chkAutoExposure = nullptr;
  QCheckBox *m_chkRoi = nullptr;
  QDoubleSpinBox *m_spinExposureTime = nullptr;
  QSlider *m_sliderExposure = nullptr;
  QSpinBox *m_spinGain = nullptr;
  QSlider *m_sliderGain = nullptr;
  QSpinBox *m_spinAeTarget = nullptr;
  QSlider *m_sliderAeTarget = nullptr;
  QRadioButton *m_rbContinuous = nullptr;
  QRadioButton *m_rbSoftware = nullptr;
  QRadioButton *m_rbHardware = nullptr;
  QButtonGroup *m_triggerBg = nullptr;
  QPushButton *m_btnSoftTrigger = nullptr;
  QSpinBox *m_spinTriggerCount = nullptr;
  QSpinBox *m_spinTriggerDelay = nullptr;
  QSpinBox *m_spinTriggerInterval = nullptr;
  QComboBox *m_comboExtMode = nullptr;
  QSpinBox *m_spinExtJitter = nullptr;
  QComboBox *m_comboExtShutter = nullptr;
  QComboBox *m_comboStrobeMode = nullptr;
  QComboBox *m_comboStrobePolarity = nullptr;
  QSpinBox *m_spinStrobeDelay = nullptr;
  QSpinBox *m_spinStrobeWidth = nullptr;
  QGroupBox *m_controlsGroup = nullptr;
  QGroupBox *m_wbGroup = nullptr;
  QPushButton *m_btnWbOnce = nullptr;
  QPushButton *m_btnWbReset = nullptr;
  QCheckBox *m_chkAutoWb = nullptr;
  QSpinBox *m_spinWbRed = nullptr;
  QSlider *m_sliderWbRed = nullptr;
  QSpinBox *m_spinWbGreen = nullptr;
  QSlider *m_sliderWbGreen = nullptr;
  QSpinBox *m_spinWbBlue = nullptr;
  QSlider *m_sliderWbBlue = nullptr;
  QLabel *m_lblWbStatus = nullptr;
  QGroupBox *m_triggerGroup = nullptr;
  QGroupBox *m_triggerParamsGroup = nullptr;
  QGroupBox *m_extTriggerGroup = nullptr;
  QGroupBox *m_strobeGroup = nullptr;

  // Left tab group
  QTabWidget *m_leftTabs = nullptr;

  // Ruler
  QPushButton *m_btnRulerToggle = nullptr;
  QLineEdit *m_editRulerLen = nullptr;
  QLabel *m_lblRulerPx = nullptr;
  QDoubleSpinBox *m_spinRulerCalib = nullptr;
  QLabel *m_lblRulerMeas = nullptr;
  QPushButton *m_btnRulerCalibrate = nullptr;
  QPushButton *m_btnAutoRuler = nullptr;
  QLabel *m_lblAutorulerResult = nullptr;
  QLabel *m_lblAutorulerPreview = nullptr;
  QCheckBox *m_chkShowProfile = nullptr;
  IntensityChart *m_intensityChart = nullptr;
  HistogramWidget *m_histogramWidget = nullptr;

  // Color Picker
  QPushButton *m_btnColorPickerToggle = nullptr;
  ColorPickerWidget *m_tabColorPicker = nullptr;
  int m_imageAnalysisTabIndex = 0;

  // Actions
  QAction *m_actionStartCamera = nullptr;
  QAction *m_actionStopCamera = nullptr;
  QAction *m_actionRecord = nullptr;
  QAction *m_actionSnapshot = nullptr;
  QAction *m_actionRuler = nullptr;
  QAction *m_actionColorPicker = nullptr;
  QAction *m_actionHomeAndRun = nullptr;
  QAction *m_actionSaveWaypoint = nullptr;
  QAction *m_actionInvertedMode = nullptr;
};

#endif // MAINWINDOW_H
