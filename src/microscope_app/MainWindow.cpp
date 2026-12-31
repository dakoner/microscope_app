#include "MainWindow.h"
#include "ui_MainWindow.h"

#ifdef slots
#undef slots
#define COPILOT_RESTORE_QT_SLOTS_MACRO
#endif
#include <Python.h>
#ifdef COPILOT_RESTORE_QT_SLOTS_MACRO
#define slots Q_SLOTS
#undef COPILOT_RESTORE_QT_SLOTS_MACRO
#endif

#include <QAbstractSpinBox>
#include <QApplication>
#include <QCloseEvent>
#include <QKeyEvent>
#include <QKeySequence>
#include <QTextEdit>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QMenuBar>
#include <QStatusBar>
#include <QToolBar>
#include <QTextCursor>
#include <QPainter>
#include <QPen>
#include <QColor>
#include <QLineF>
#include <QTransform>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QDir>
#include <QDateTime>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QStandardPaths>
#include <Qsci/qsciscintilla.h>
#include <Qsci/qscilexerpython.h>
#include <tiffio.h>

#include <cmath>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <limits>
#ifdef _WIN32
#include <windows.h>
#endif

#include "MindVisionCamera.h"
#include "VideoThread.h"
#include "CNCControlPanel.h"
#include "FocusMetric.h"
#include "LEDController.h"
#include "WaypointPanel.h"
#include "MosaicPanel.h"
#include "ScanConfigPanel.h"
#include "IntensityChart.h"
#include "HistogramWidget.h"
#include "ColorPickerWidget.h"
#if MICROSCOPE_ENABLE_YOLO
#include "YOLOInferenceWorker.h"
#endif
#include "PythonScintillaEditor.h"

static MainWindow *g_mainWindowForPython = nullptr;

namespace {
constexpr double kMinimumExposureMs = 0.001;
constexpr double kExposureSliderStepMs = 0.001;

#ifdef _WIN32
int qtJogKeyToWindowsVk(int key)
{
    switch (key) {
    case Qt::Key_Left:     return VK_LEFT;
    case Qt::Key_Right:    return VK_RIGHT;
    case Qt::Key_Up:       return VK_UP;
    case Qt::Key_Down:     return VK_DOWN;
    case Qt::Key_PageUp:   return VK_PRIOR;
    case Qt::Key_PageDown: return VK_NEXT;
    case Qt::Key_A:        return 'A';
    case Qt::Key_D:        return 'D';
    case Qt::Key_W:        return 'W';
    case Qt::Key_S:        return 'S';
    case Qt::Key_E:        return 'E';
    case Qt::Key_Q:        return 'Q';
    default:               return 0;
    }
}

bool isPhysicalJogKeyDown(int key)
{
    const int vk = qtJogKeyToWindowsVk(key);
    return vk != 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}
#endif

// Application-level event filter so key-release and app-deactivation events can
// never be swallowed by a focused child widget while continuous jogging is active.
class JogReleaseEventFilter : public QObject
{
public:
    JogReleaseEventFilter(std::function<bool(QKeyEvent *)> onKeyRelease,
                          std::function<void()> onDeactivate,
                          QObject *parent = nullptr)
        : QObject(parent)
        , m_onKeyRelease(std::move(onKeyRelease))
        , m_onDeactivate(std::move(onDeactivate))
    {}

protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (!event) {
            return false;
        }
        if (event->type() == QEvent::ApplicationDeactivate) {
            if (m_onDeactivate) {
                m_onDeactivate();
            }
            return false;
        }
        if (event->type() == QEvent::KeyRelease) {
            if (m_onKeyRelease && m_onKeyRelease(static_cast<QKeyEvent *>(event))) {
                return true;
            }
        }
        return false;
    }

private:
    std::function<bool(QKeyEvent *)> m_onKeyRelease;
    std::function<void()> m_onDeactivate;
};
}

// ---------- helpers ----------

static double nowSec()
{
    return static_cast<double>(QDateTime::currentMSecsSinceEpoch()) / 1000.0;
}

static bool looksLikeProjectRoot(const QString &path)
{
    QDir dir(path);
    return dir.exists("microscope_app.pro")
        || dir.exists("stage_settings.json")
        || dir.exists("camera_settings.json");
}

static QString resolveProjectBaseDir()
{
    const QString cwd = QDir::currentPath();
    if (looksLikeProjectRoot(cwd)) {
        return cwd;
    }

    const QString appDir = QCoreApplication::applicationDirPath();
    const QString appParentDir = QFileInfo(appDir + "/..").absoluteFilePath();
    if (looksLikeProjectRoot(appParentDir)) {
        return appParentDir;
    }
    if (looksLikeProjectRoot(appDir)) {
        return appDir;
    }

    return cwd;
}

static QString resolveOutputBaseDir()
{
    const QString cwd = QDir::currentPath();
    if (looksLikeProjectRoot(cwd)) {
        return QDir(cwd).absoluteFilePath("videos");
    }

    const QString appDir = QCoreApplication::applicationDirPath();
    const QString appParentDir = QFileInfo(appDir + "/..").absoluteFilePath();
    if (looksLikeProjectRoot(appParentDir)) {
        return QDir(appParentDir).absoluteFilePath("videos");
    }
    if (looksLikeProjectRoot(appDir)) {
        return QDir(appDir).absoluteFilePath("videos");
    }

    const QString moviesDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (!moviesDir.isEmpty()) {
        return QDir(moviesDir).absoluteFilePath("microscope_app/videos");
    }

    return QDir(cwd).absoluteFilePath("videos");
}

static std::string mcpJsonResult(bool ok, const QString &message,
                                 const QJsonObject &extra = {})
{
    QJsonObject result = extra;
    result["ok"] = ok;
    result["message"] = message;
    return QJsonDocument(result).toJson(QJsonDocument::Compact).toStdString();
}

static void appendPlainTextBlock(QPlainTextEdit *widget, const QString &text)
{
    if (!widget) {
        return;
    }

    QTextCursor cursor = widget->textCursor();
    cursor.movePosition(QTextCursor::End);
    widget->setTextCursor(cursor);
    widget->insertPlainText(text);
    if (!text.endsWith('\n')) {
        widget->insertPlainText("\n");
    }
    widget->ensureCursorVisible();
}

template <typename CompositeBuffer>
static bool saveScanCompositeTilesAsBigTiff(CompositeBuffer &buffer,
                                            const QString &outputPath,
                                            QString *errorMessage)
{
    if (!buffer.isValid()) {
        if (errorMessage)
            *errorMessage = QStringLiteral("composite buffer is empty");
        return false;
    }

    if (buffer.spillFile) {
        std::fflush(buffer.spillFile);
    }

    const QByteArray encodedPath = QFile::encodeName(outputPath);
    TIFF *tiff = TIFFOpen(encodedPath.constData(), "w8");
    if (!tiff) {
        if (errorMessage)
            *errorMessage = QStringLiteral("could not open BigTIFF for writing");
        return false;
    }

    const uint32_t width = static_cast<uint32_t>(buffer.widthPx);
    const uint32_t height = static_cast<uint32_t>(buffer.heightPx);

    bool ok = true;
    QString failureReason;

    ok = ok && TIFFSetField(tiff, TIFFTAG_IMAGEWIDTH, width) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_IMAGELENGTH, height) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_SAMPLESPERPIXEL, 3) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_BITSPERSAMPLE, 8) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_COMPRESSION, COMPRESSION_LZW) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_PREDICTOR, PREDICTOR_HORIZONTAL) == 1;
    ok = ok && TIFFSetField(tiff, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tiff, 0)) == 1;

    if (!ok) {
        failureReason = QStringLiteral("could not configure TIFF fields");
    } else {
        std::vector<std::uint8_t> scanline(static_cast<std::size_t>(width) * 3, 255);
        constexpr int kTile = CompositeBuffer::kTileSize;
        std::vector<std::vector<std::uint8_t>> spilledRowRgb(static_cast<std::size_t>(buffer.tilesX));

        for (int ty = 0; ty < buffer.tilesY && ok; ++ty) {
            const int tileH = buffer.tileHeight(ty);

            // Load only the RGB bytes for any spilled tiles in this tile row.
            for (int tx = 0; tx < buffer.tilesX; ++tx) {
                spilledRowRgb[static_cast<std::size_t>(tx)].clear();
                const std::size_t idx =
                    static_cast<std::size_t>(ty) * static_cast<std::size_t>(buffer.tilesX) +
                    static_cast<std::size_t>(tx);
                const auto &tilePtr = buffer.tiles[idx];
                if ((!tilePtr || tilePtr->rgb.empty()) &&
                    idx < buffer.tileSpillOffsets.size() &&
                    buffer.tileSpillOffsets[idx] >= 0 &&
                    buffer.spillFile) {
                    const std::size_t rgbBytes =
                        static_cast<std::size_t>(buffer.tileWidth(tx)) *
                        static_cast<std::size_t>(tileH) * 3;
                    auto &bufRgb = spilledRowRgb[static_cast<std::size_t>(tx)];
                    bufRgb.resize(rgbBytes, 255);
                    if (CompositeBuffer::seekFile64(buffer.spillFile, buffer.tileSpillOffsets[idx])) {
                        if (std::fread(bufRgb.data(), 1, rgbBytes, buffer.spillFile) != rgbBytes) {
                            std::fill(bufRgb.begin(), bufRgb.end(), 255);
                        }
                    } else {
                        std::fill(bufRgb.begin(), bufRgb.end(), 255);
                    }
                }
            }

            for (int localY = 0; localY < tileH; ++localY) {
                const int row = ty * kTile + localY;
                for (int tx = 0; tx < buffer.tilesX; ++tx) {
                    const int tileW = buffer.tileWidth(tx);
                    const std::size_t sliceBytes = static_cast<std::size_t>(tileW) * 3;
                    std::uint8_t *dst = scanline.data() + static_cast<std::size_t>(tx) * kTile * 3;
                    const std::size_t idx =
                        static_cast<std::size_t>(ty) * static_cast<std::size_t>(buffer.tilesX) +
                        static_cast<std::size_t>(tx);
                    const auto &tilePtr = buffer.tiles[idx];
                    if (tilePtr && !tilePtr->rgb.empty()) {
                        const std::uint8_t *src =
                            tilePtr->rgb.data() + static_cast<std::size_t>(localY) * sliceBytes;
                        std::memcpy(dst, src, sliceBytes);
                    } else if (!spilledRowRgb[static_cast<std::size_t>(tx)].empty()) {
                        const std::uint8_t *src =
                            spilledRowRgb[static_cast<std::size_t>(tx)].data() +
                            static_cast<std::size_t>(localY) * sliceBytes;
                        std::memcpy(dst, src, sliceBytes);
                    } else {
                        std::memset(dst, 255, sliceBytes);
                    }
                }

                if (TIFFWriteScanline(tiff, scanline.data(), static_cast<uint32_t>(row), 0) != 1) {
                    ok = false;
                    failureReason = QString("failed while writing row %1").arg(row);
                    break;
                }
            }

            // Release resident tiles in this finished row immediately so RAM drops as we export.
            for (int tx = 0; tx < buffer.tilesX; ++tx) {
                const std::size_t idx =
                    static_cast<std::size_t>(ty) * static_cast<std::size_t>(buffer.tilesX) +
                    static_cast<std::size_t>(tx);
                buffer.tiles[idx].reset();
            }
        }
    }

    if (TIFFClose(tiff), !ok && errorMessage)
        *errorMessage = failureReason;

    buffer.closeAndRemoveSpillFile();
    return ok;
}

struct AutorulerResult
{
    double pixelsPerMm = 0.0;
    double micrometersPerPixel = 0.0;
    double rotationDegrees = 0.0;
    double medianTickSpacingPx = 0.0;
    int tickCount = 0;
    QImage annotatedPreview;
};

// Native Qt port of gemini-code-1791383218139.py.  It finds the dominant
// ruler orientation, rotates the frame, isolates the tick-mark band, then
// calculates the median minor-tick spacing.  A standard 1 mm calibration
// slide has 100 minor divisions per millimetre.
static bool detectAutoruler(const QImage &source, AutorulerResult &result, QString &error)
{
    constexpr double kDegreesPerRadian = 57.2957795130823208768;
    const QImage gray = source.convertToFormat(QImage::Format_Grayscale8);
    if (gray.width() < 8 || gray.height() < 8) {
        error = "camera frame is too small";
        return false;
    }

    const auto pixelAt = [](const QImage &image, int x, int y) {
        return static_cast<double>(image.constScanLine(y)[x]);
    };

    constexpr int kAngleBins = 180;
    std::vector<double> magnitudes(gray.width() * gray.height(), 0.0);
    double maxMagnitude = 0.0;
    for (int y = 1; y < gray.height() - 1; ++y) {
        for (int x = 1; x < gray.width() - 1; ++x) {
            const double gx = pixelAt(gray, x + 1, y - 1) + 2.0 * pixelAt(gray, x + 1, y)
                            + pixelAt(gray, x + 1, y + 1) - pixelAt(gray, x - 1, y - 1)
                            - 2.0 * pixelAt(gray, x - 1, y) - pixelAt(gray, x - 1, y + 1);
            const double gy = pixelAt(gray, x - 1, y + 1) + 2.0 * pixelAt(gray, x, y + 1)
                            + pixelAt(gray, x + 1, y + 1) - pixelAt(gray, x - 1, y - 1)
                            - 2.0 * pixelAt(gray, x, y - 1) - pixelAt(gray, x + 1, y - 1);
            const double magnitude = std::hypot(gx, gy);
            magnitudes[y * gray.width() + x] = magnitude;
            maxMagnitude = std::max(maxMagnitude, magnitude);
        }
    }
    if (maxMagnitude <= std::numeric_limits<double>::epsilon()) {
        error = "no edges found in the current camera frame";
        return false;
    }

    std::vector<double> angleHistogram(kAngleBins, 0.0);
    const double minMagnitude = maxMagnitude * 0.15;
    for (int y = 1; y < gray.height() - 1; ++y) {
        for (int x = 1; x < gray.width() - 1; ++x) {
            const double magnitude = magnitudes[y * gray.width() + x];
            if (magnitude <= minMagnitude)
                continue;

            const double gx = pixelAt(gray, x + 1, y) - pixelAt(gray, x - 1, y);
            const double gy = pixelAt(gray, x, y + 1) - pixelAt(gray, x, y - 1);
            double angle = std::atan2(gy, gx) * kDegreesPerRadian;
            if (angle < 0.0)
                angle += 180.0;
            if (angle >= 180.0)
                angle -= 180.0;
            const int bin = std::min(kAngleBins - 1, static_cast<int>(angle));
            angleHistogram[bin] += magnitude;
        }
    }

    const int dominantBin = static_cast<int>(std::distance(
        angleHistogram.begin(), std::max_element(angleHistogram.begin(), angleHistogram.end())));
    result.rotationDegrees = static_cast<double>(dominantBin);
    const QImage rotated = gray.transformed(QTransform().rotate(-result.rotationDegrees),
                                             Qt::SmoothTransformation);
    if (rotated.isNull()) {
        error = "could not rotate the camera frame";
        return false;
    }

    std::vector<double> rowSums(rotated.height(), 0.0);
    double maxRowSum = 0.0;
    for (int y = 1; y < rotated.height() - 1; ++y) {
        for (int x = 1; x < rotated.width() - 1; ++x) {
            const double horizontalEdge = std::abs(pixelAt(rotated, x + 1, y)
                                                 - pixelAt(rotated, x - 1, y));
            rowSums[y] += horizontalEdge;
        }
        maxRowSum = std::max(maxRowSum, rowSums[y]);
    }
    if (maxRowSum <= std::numeric_limits<double>::epsilon()) {
        error = "could not find a ruler tick-mark band";
        return false;
    }

    // Keep the strongest contiguous high-response rows so unrelated detail in
    // the frame cannot stretch the sampling band over the entire image.
    const double rowThreshold = maxRowSum * 0.4;
    int bestStart = -1;
    int bestEnd = -1;
    double bestStrength = 0.0;
    for (int y = 0; y < rotated.height();) {
        if (rowSums[y] <= rowThreshold) {
            ++y;
            continue;
        }
        const int start = y;
        double strength = 0.0;
        while (y < rotated.height() && rowSums[y] > rowThreshold) {
            strength += rowSums[y];
            ++y;
        }
        if (strength > bestStrength) {
            bestStrength = strength;
            bestStart = start;
            bestEnd = y - 1;
        }
    }
    if (bestStart < 0 || bestEnd < bestStart) {
        error = "could not isolate a ruler tick-mark band";
        return false;
    }

    const int centerY = (bestStart + bestEnd) / 2;
    const int bandHeight = std::max(3, static_cast<int>(std::lround((bestEnd - bestStart + 1) * 0.3)));
    const int bandTop = std::max(0, centerY - bandHeight / 2);
    const int bandBottom = std::min(rotated.height(), bandTop + bandHeight);
    if (bandBottom - bandTop < 2) {
        error = "detected ruler band is too narrow";
        return false;
    }

    std::vector<double> profile(rotated.width(), 0.0);
    double maxProfile = 0.0;
    double minProfile = std::numeric_limits<double>::max();
    for (int x = 0; x < rotated.width(); ++x) {
        for (int y = bandTop; y < bandBottom; ++y)
            profile[x] += 255.0 - pixelAt(rotated, x, y);
        profile[x] /= static_cast<double>(bandBottom - bandTop);
        minProfile = std::min(minProfile, profile[x]);
    }
    for (double &value : profile) {
        value -= minProfile;
        maxProfile = std::max(maxProfile, value);
    }
    if (maxProfile <= std::numeric_limits<double>::epsilon()) {
        error = "could not find ruler tick marks";
        return false;
    }

    const double peakThreshold = maxProfile * 0.15;
    std::vector<double> peaks;
    for (int x = 0; x < static_cast<int>(profile.size());) {
        if (profile[x] < peakThreshold) {
            ++x;
            continue;
        }
        int peakX = x;
        while (x < static_cast<int>(profile.size()) && profile[x] >= peakThreshold) {
            if (profile[x] > profile[peakX])
                peakX = x;
            ++x;
        }
        peaks.push_back(static_cast<double>(peakX));
    }
    if (peaks.size() < 2) {
        error = "not enough ruler ticks were detected";
        return false;
    }

    result.annotatedPreview = rotated.convertToFormat(QImage::Format_ARGB32);
    QPainter previewPainter(&result.annotatedPreview);
    previewPainter.fillRect(QRect(0, bandTop, rotated.width(), bandBottom - bandTop),
                            QColor(0, 140, 255, 65));
    QPen bandPen(QColor(0, 190, 255), 2, Qt::DashLine);
    previewPainter.setPen(bandPen);
    previewPainter.drawLine(0, bandTop, rotated.width() - 1, bandTop);
    previewPainter.drawLine(0, bandBottom - 1, rotated.width() - 1, bandBottom - 1);

    QPen peakPen(QColor(255, 75, 75), 2);
    previewPainter.setPen(peakPen);
    for (const double peak : peaks) {
        const int x = static_cast<int>(std::lround(peak));
        previewPainter.drawLine(x, bandTop, x, bandBottom - 1);
    }

    const QString rotationText = QString("Auto-aligned: rotate %1°")
        .arg(-result.rotationDegrees, 0, 'f', 1);
    const QRect textBounds(8, 8,
                           previewPainter.fontMetrics().horizontalAdvance(rotationText) + 16,
                           previewPainter.fontMetrics().height() + 8);
    previewPainter.fillRect(textBounds, QColor(0, 0, 0, 170));
    previewPainter.setPen(Qt::white);
    previewPainter.drawText(textBounds, Qt::AlignCenter, rotationText);
    previewPainter.end();

    std::vector<double> spacings;
    spacings.reserve(peaks.size() - 1);
    for (std::size_t i = 1; i < peaks.size(); ++i) {
        const double spacing = peaks[i] - peaks[i - 1];
        if (spacing > 0.0)
            spacings.push_back(spacing);
    }
    if (spacings.empty()) {
        error = "ruler tick spacing could not be calculated";
        return false;
    }
    std::sort(spacings.begin(), spacings.end());
    const std::size_t middle = spacings.size() / 2;
    result.medianTickSpacingPx = spacings.size() % 2 == 0
        ? (spacings[middle - 1] + spacings[middle]) / 2.0
        : spacings[middle];
    result.tickCount = static_cast<int>(peaks.size());
    result.pixelsPerMm = result.medianTickSpacingPx * 100.0;
    result.micrometersPerPixel = 1000.0 / result.pixelsPerMm;
    if (!std::isfinite(result.pixelsPerMm) || result.pixelsPerMm <= 0.0) {
        error = "invalid ruler calibration result";
        return false;
    }
    return true;
}

static QImage orientScanCompositeFrame(const QImage &image, int rotationDeg)
{
    const QImage source = (image.format() == QImage::Format_RGB888)
        ? image
        : image.convertToFormat(QImage::Format_RGB888);
    if (source.isNull())
        return {};

    // Camera axes are square to the stage axes on this rig: an X command moves
    // the image along +x and a Y command along +y (measured on the stage, see
    // SCAN_GEOMETRY.md).  The rotation stays configurable for rigs whose
    // camera is mounted turned relative to the stage.
    const int normalized = ((rotationDeg % 360) + 360) % 360;
    if (normalized == 0)
        return source;

    QTransform transform;
    transform.rotate(normalized);
    return source.transformed(transform);
}

static void setupPythonScriptEditor(QsciScintilla *editor)
{
    if (!editor) {
        return;
    }

    editor->setUtf8(true);
    editor->setWrapMode(QsciScintilla::WrapNone);
    editor->setTabWidth(4);
    editor->setIndentationsUseTabs(false);
    editor->setAutoIndent(true);
    editor->setBackspaceUnindents(true);
    editor->setCaretLineVisible(true);
    editor->setCaretLineBackgroundColor(QColor("#2d2d2d"));
    editor->setCaretForegroundColor(QColor("#d4d4d4"));
    editor->setMarginType(0, QsciScintilla::NumberMargin);
    editor->setMarginWidth(0, "9999");
    editor->setPaper(QColor("#1e1e1e"));
    editor->setColor(QColor("#d4d4d4"));
    editor->setSelectionForegroundColor(QColor("#d4d4d4"));
    editor->setSelectionBackgroundColor(QColor("#264f78"));

    QFont font("Courier", 10);
    font.setStyleStrategy(QFont::PreferAntialias);
    editor->setFont(font);

    auto *lexer = new QsciLexerPython(editor);
    lexer->setDefaultPaper(QColor("#1e1e1e"));
    lexer->setDefaultColor(QColor("#d4d4d4"));
    lexer->setColor(QColor("#569cd6"), QsciLexerPython::Keyword);
    lexer->setColor(QColor("#dcdcaa"), QsciLexerPython::DoubleQuotedString);
    lexer->setColor(QColor("#dcdcaa"), QsciLexerPython::SingleQuotedString);
    lexer->setColor(QColor("#4ec9b0"), QsciLexerPython::ClassName);
    lexer->setColor(QColor("#4ec9b0"), QsciLexerPython::FunctionMethodName);
    lexer->setColor(QColor("#6a9955"), QsciLexerPython::Comment);
    editor->setLexer(lexer);
}

static QString resolveEmbeddedPythonHome()
{
    const QStringList candidates = {
        "/home/davidek/.local/share/uv/python/cpython-3.11.15-linux-x86_64-gnu",
        "/home/davidek/.local/share/uv/python/cpython-3.11-linux-x86_64-gnu"
    };
    for (const QString &path : candidates) {
        if (QDir(path).exists()) {
            return path;
        }
    }
    return {};
}

static void configureEmbeddedPythonEnv()
{
    const QString pyHome = resolveEmbeddedPythonHome();
    if (pyHome.isEmpty()) {
        return;
    }

    const QString stdlib = pyHome + "/lib/python3.11";
    const QString dynload = stdlib + "/lib-dynload";
    const QString site = stdlib + "/site-packages";
    const QString pyPath = stdlib + ":" + dynload + ":" + site;

    qputenv("PYTHONHOME", pyHome.toUtf8());
    qputenv("PYTHONPATH", pyPath.toUtf8());
}

static PyObject *pyQtAppName(PyObject *, PyObject *)
{
    auto *app = QCoreApplication::instance();
    const QString name = app ? app->applicationName() : QString();
    return PyUnicode_FromString(name.toUtf8().constData());
}

static PyObject *pyQtAppQuit(PyObject *, PyObject *)
{
    if (auto *app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, "quit", Qt::QueuedConnection);
    }
    Py_RETURN_NONE;
}

static PyObject *pyQtAppProcessEvents(PyObject *, PyObject *)
{
    if (auto *app = QCoreApplication::instance()) {
        app->processEvents();
    }
    Py_RETURN_NONE;
}

static PyObject *pyQtMainWindowPtr(PyObject *, PyObject *)
{
    const auto ptr = reinterpret_cast<qulonglong>(g_mainWindowForPython);
    return PyLong_FromUnsignedLongLong(ptr);
}

static PyObject *pyQtAppPtr(PyObject *, PyObject *)
{
    const auto ptr = reinterpret_cast<qulonglong>(QCoreApplication::instance());
    return PyLong_FromUnsignedLongLong(ptr);
}

static PyMethodDef kQtAppNameMethod = {
    "_qt_app_name", pyQtAppName, METH_NOARGS, "Return Qt application name."
};

static PyMethodDef kQtAppQuitMethod = {
    "_qt_app_quit", pyQtAppQuit, METH_NOARGS, "Quit Qt application."
};

static PyMethodDef kQtAppProcessEventsMethod = {
    "_qt_app_process_events", pyQtAppProcessEvents, METH_NOARGS, "Process Qt events."
};

static PyMethodDef kQtMainWindowPtrMethod = {
    "_qt_main_window_ptr", pyQtMainWindowPtr, METH_NOARGS, "Return MainWindow pointer as integer."
};

static PyMethodDef kQtAppPtrMethod = {
    "_qt_app_ptr", pyQtAppPtr, METH_NOARGS, "Return QApplication pointer as integer."
};

// ---------- ctor / dtor ----------

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    m_pythonHostedExternally = qEnvironmentVariableIsSet("MICROSCOPE_PY_HOSTED")
        && qEnvironmentVariableIntValue("MICROSCOPE_PY_HOSTED") != 0;

    g_mainWindowForPython = this;
    ui = new Ui::MainWindow;
    ui->setupUi(this);
    m_poseClock.start();

    // Assign widget pointers from .ui
    m_mainSplitter = ui->m_mainSplitter;
    m_centerTabs = ui->m_centerTabs;
    m_videoLabel = ui->m_videoLabel;
    m_mosaicTabContainer = ui->m_mosaicTabContainer;
    m_logTextEdit = ui->m_logTextEdit;
    m_controlsGroup = ui->m_controlsGroup;
    m_chkAutoExposure = ui->m_chkAutoExposure;
    m_chkRoi = ui->m_chkRoi;
    m_spinExposureTime = ui->m_spinExposureTime;
    m_sliderExposure = ui->m_sliderExposure;
    m_spinGain = ui->m_spinGain;
    m_sliderGain = ui->m_sliderGain;
    m_spinAeTarget = ui->m_spinAeTarget;
    m_sliderAeTarget = ui->m_sliderAeTarget;
    m_wbGroup = ui->m_wbGroup;
    m_btnWbOnce = ui->m_btnWbOnce;
    m_btnWbReset = ui->m_btnWbReset;
    m_chkAutoWb = ui->m_chkAutoWb;
    m_spinWbRed = ui->m_spinWbRed;
    m_sliderWbRed = ui->m_sliderWbRed;
    m_spinWbGreen = ui->m_spinWbGreen;
    m_sliderWbGreen = ui->m_sliderWbGreen;
    m_spinWbBlue = ui->m_spinWbBlue;
    m_sliderWbBlue = ui->m_sliderWbBlue;
    m_lblWbStatus = ui->m_lblWbStatus;
    rebuildWhiteBalanceLuts();
    m_triggerGroup = ui->m_triggerGroup;
    m_rbContinuous = ui->m_rbContinuous;
    m_rbSoftware = ui->m_rbSoftware;
    m_rbHardware = ui->m_rbHardware;
    m_triggerBg = ui->m_triggerBg;
    m_btnSoftTrigger = ui->m_btnSoftTrigger;
    m_triggerParamsGroup = ui->m_triggerParamsGroup;
    m_spinTriggerCount = ui->m_spinTriggerCount;
    m_spinTriggerDelay = ui->m_spinTriggerDelay;
    m_spinTriggerInterval = ui->m_spinTriggerInterval;
    m_extTriggerGroup = ui->m_extTriggerGroup;
    m_comboExtMode = ui->m_comboExtMode;
    m_spinExtJitter = ui->m_spinExtJitter;
    m_comboExtShutter = ui->m_comboExtShutter;
    m_strobeGroup = ui->m_strobeGroup;
    m_comboStrobeMode = ui->m_comboStrobeMode;
    m_comboStrobePolarity = ui->m_comboStrobePolarity;
    m_spinStrobeDelay = ui->m_spinStrobeDelay;
    m_spinStrobeWidth = ui->m_spinStrobeWidth;
    m_cncControlPanel = ui->m_cncControlPanel;
    m_leftTabs = ui->m_leftTabs;
    m_btnRulerToggle = ui->m_btnRulerToggle;
    m_editRulerLen = ui->m_editRulerLen;
    m_lblRulerPx = ui->m_lblRulerPx;
    m_spinRulerCalib = ui->m_spinRulerCalib;
    m_lblRulerMeas = ui->m_lblRulerMeas;
    m_btnRulerCalibrate = ui->m_btnRulerCalibrate;
    m_btnAutoRuler = ui->m_btnAutoRuler;
    m_lblAutorulerResult = ui->m_lblAutorulerResult;
    m_lblAutorulerPreview = ui->m_lblAutorulerPreview;
    m_chkShowProfile = ui->m_chkShowProfile;
    m_intensityChart = ui->m_intensityChart;
    m_histogramWidget = ui->m_histogramWidget;
    m_btnColorPickerToggle = ui->m_btnColorPickerToggle;
    m_tabColorPicker = ui->m_tabColorPicker;
    m_btnRecord = ui->m_btnRecord;
    m_btnSnapshot = ui->m_btnSnapshot;
    m_actionStartCamera = ui->m_actionStartCamera;
    m_actionStopCamera = ui->m_actionStopCamera;
    m_actionRecord = ui->m_actionRecord;
    m_actionSnapshot = ui->m_actionSnapshot;
    m_actionHomeAndRun = ui->m_actionHomeAndRun;
    m_actionRuler = ui->m_actionRuler;
    m_actionColorPicker = ui->m_actionColorPicker;

    // Camera is started automatically; hide manual camera/home actions and empty main toolbar.
    m_actionStartCamera->setVisible(false);
    m_actionStopCamera->setVisible(false);
    m_actionHomeAndRun->setVisible(false);
    if (ui->mainToolbar) {
        ui->mainToolbar->setVisible(false);
    }

    // Post-setup customization
    m_videoLabel->installEventFilter(this);
    m_videoLabel->setFocusPolicy(Qt::StrongFocus);
    m_videoLabel->setMouseTracking(true);
    updateVideoCursor();
    m_mainSplitter->setSizes({440, 1000});
    m_triggerBg->setId(m_rbContinuous, 0);
    m_triggerBg->setId(m_rbSoftware, 1);
    m_triggerBg->setId(m_rbHardware, 2);
    m_intensityChart->hide();
    createCameraConnectionPanel();
    createIlluminationContourPanel();

    // Status bar labels (added at runtime)
    m_cursorCoordsLabel = new QLabel("Cursor: --");
    m_cursorCoordsLabel->setMinimumWidth(280);
    statusBar()->addPermanentWidget(m_cursorCoordsLabel);
    m_fpsLabel = new QLabel("FPS: 0.0");
    statusBar()->addPermanentWidget(m_fpsLabel);
    m_framesReceivedLabel = new QLabel("Camera Frames: 0");
    statusBar()->addPermanentWidget(m_framesReceivedLabel);
    m_framesMosaicLabel = new QLabel("Mosaic Frames: 0");
    statusBar()->addPermanentWidget(m_framesMosaicLabel);

    // LED Controller (replaces ledPlaceholder in m_leftTabs)
    m_ledController = new LEDController(this);
    int ledIdx = m_leftTabs->indexOf(ui->ledPlaceholder);
    m_leftTabs->removeTab(ledIdx);
    m_leftTabs->insertTab(ledIdx, m_ledController->widget(), "LED");

    // Saved Waypoints tab
    m_waypointPanel = new WaypointPanel(this);
    {
        const QDir projectDir(resolveProjectBaseDir());
        m_waypointPanel->setStoragePaths(projectDir.absoluteFilePath("waypoints.json"),
                                         projectDir.absoluteFilePath("waypoints"));
    }
    m_leftTabs->insertTab(ledIdx + 1, m_waypointPanel, "Waypoints");

    // Mosaic Scan configuration tab
    auto *scanTab = new QWidget(m_leftTabs);
    scanTab->setObjectName("scanPage");
    auto *scanTabLayout = new QVBoxLayout(scanTab);
    scanTabLayout->setContentsMargins(6, 6, 6, 6);
    m_btnBookmark = new QPushButton("Bookmark", scanTab);
    m_btnBookmark->setObjectName("m_btnBookmark");
    m_btnBookmark->setToolTip(
        "Save current (X, Y, Z) stage position as a waypoint (Ctrl+B)");
    scanTabLayout->addWidget(m_btnBookmark);
    m_scanPanel = new ScanConfigPanel(scanTab);
    scanTabLayout->addWidget(m_scanPanel);
    scanTabLayout->addStretch();
    connect(m_scanPanel, &ScanConfigPanel::startScanSignal, this, &MainWindow::startScan);
    connect(m_scanPanel, &ScanConfigPanel::cancelScanSignal, this, &MainWindow::cancelScan);
    connect(m_scanPanel, &ScanConfigPanel::scanAreaFromWaypointsRequested, this,
            [this](const QRectF &areaMm, bool append) {
                QRectF rect = areaMm.normalized();
                const double stageW = m_stageSettings["stage_width_mm"].toDouble();
                const double stageH = m_stageSettings["stage_height_mm"].toDouble();
                if (stageW > 0.0 && stageH > 0.0) {
                    rect = rect.intersected(QRectF(0.0, 0.0, stageW, stageH));
                }
                if (rect.width() < 1e-3 || rect.height() < 1e-3) {
                    log("Scan area from waypoints is empty or outside stage bounds.");
                    return;
                }
                QVector<QRectF> areas;
                if (append && m_scanPanel) {
                    areas = m_scanPanel->scanAreas();
                }
                areas.append(rect);
                if (m_mosaicPanel && m_rulerCalibration > 0.0) {
                    m_mosaicPanel->setScanSelectionsMm(areas);
                } else if (m_scanPanel) {
                    m_scanPanel->updateScanAreas(areas);
                }
                const QString msg = QString("%1 scan area from waypoints: X %2-%3, Y %4-%5 mm (%6 x %7 mm).")
                                        .arg(append ? QStringLiteral("Added") : QStringLiteral("Set"))
                                        .arg(rect.left(), 0, 'f', 2)
                                        .arg(rect.right(), 0, 'f', 2)
                                        .arg(rect.top(), 0, 'f', 2)
                                        .arg(rect.bottom(), 0, 'f', 2)
                                        .arg(rect.width(), 0, 'f', 2)
                                        .arg(rect.height(), 0, 'f', 2);
                log(msg);
                statusBar()->showMessage(msg, 4000);
            });
    m_leftTabs->insertTab(ledIdx + 2, scanTab, "Scan");

    // Detection & Tracking tab (YOLO Inference + CV Moving Object Tracker)
    createTrackingTab(ledIdx + 3);

    createPythonConsole();
    startPythonInterpreter();

    m_imageAnalysisTabIndex = m_leftTabs->indexOf(ui->imageAnalysisPage);

    m_actionSaveWaypoint = new QAction("Bookmark", this);
    m_actionSaveWaypoint->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_B));
    m_actionSaveWaypoint->setToolTip(
        "Save current (X, Y, Z) stage position as a waypoint (Ctrl+B)");
    if (ui->menuFile) {
        ui->menuFile->addAction(m_actionSaveWaypoint);
    }

    m_actionInvertedMode = new QAction("Inverted Microscope", this);
    m_actionInvertedMode->setCheckable(true);
    m_actionInvertedMode->setToolTip(
        "Flip camera frames vertically for inverted microscope optics (objective below stage).");
    if (ui->menuView) {
        ui->menuView->addSeparator();
        ui->menuView->addAction(m_actionInvertedMode);
    }
    connect(m_actionInvertedMode, &QAction::toggled, this, &MainWindow::onMicroscopeModeChanged);

#if MICROSCOPE_ENABLE_YOLO
    // YOLO Inference Worker (controls live in the Tracking tab)
    m_yoloWorker = new YOLOInferenceWorker(this);
#endif

    // Create picture-in-picture labels
    m_videoPipLabel = new QLabel(m_mosaicTabContainer);
    m_videoPipLabel->setFixedSize(240, 180);
    m_videoPipLabel->setStyleSheet("border: 2px solid #888; background-color: black;");
    m_videoPipLabel->setScaledContents(true);
    m_videoPipLabel->setAlignment(Qt::AlignCenter);

    m_mosaicPipLabel = new QLabel(m_centerTabs->widget(0));
    m_mosaicPipLabel->setFixedSize(240, 180);
    m_mosaicPipLabel->setStyleSheet("border: 2px solid #888; background-color: black;");
    m_mosaicPipLabel->setScaledContents(true);
    m_mosaicPipLabel->setAlignment(Qt::AlignCenter);

    setWindowState(windowState() | Qt::WindowMaximized);

    // Defer initial positioning until after the layout pass gives containers their real sizes
    QTimer::singleShot(0, this, &MainWindow::repositionPipOverlays);

    connectSignals();

#if MICROSCOPE_ENABLE_YOLO
    if (m_yoloWorker) {
        m_yoloWorker->start();
        if (!m_yoloWorker->isRunning()) {
            log("YOLO worker failed to start at initialization. Toggle YOLO to retry.");
        }
    }
#endif

    // Camera & video
    m_camera = new MindVisionCamera(this);

    connect(m_camera, &MindVisionCamera::fpsChanged, this, &MainWindow::updateFps);
    connect(m_camera, &MindVisionCamera::serverFpsChanged, this, &MainWindow::updateServerFps);
    connect(m_camera, &MindVisionCamera::errorOccurred, this, &MainWindow::handleError);
    // Surface actions taken on the shared hardware by an MCP client (stage actions
    // are shown in the CNC panel's own log instead).
    connect(m_camera, &MindVisionCamera::mcpAction, this,
            [this](const QString &kind, const QString &message) {
                if (kind == QLatin1String("stage") || message.isEmpty()) {
                    return;
                }
                log(QString("[MCP] %1").arg(message));
            });
    m_videoThread = new VideoThread(this);
    m_scanVideoThread = new VideoThread(this);

    // Camera frame signal – connect to frameReady
    connect(m_camera, &MindVisionCamera::frameReady, this,
            [this](QImage image, qint64 ts) {
        if (!image.isNull()) {
            // In-place vertical flip for inverted microscope mode avoids allocating a
            // fresh 3.9 MB QImage on the GUI thread at 100-210 FPS.
            if (m_microscopeInverted) {
                const int h = image.height();
                const int bpl = image.bytesPerLine();
                if (h > 1 && bpl > 0) {
                    static thread_local std::vector<uchar> flipRowBuf;
                    if (static_cast<int>(flipRowBuf.size()) < bpl) {
                        flipRowBuf.resize(static_cast<std::size_t>(bpl));
                    }
                    uchar *bits = image.bits();
                    for (int y = 0; y < h / 2; ++y) {
                        uchar *top = bits + static_cast<std::size_t>(y) * static_cast<std::size_t>(bpl);
                        uchar *bot = bits + static_cast<std::size_t>(h - 1 - y) * static_cast<std::size_t>(bpl);
                        std::memcpy(flipRowBuf.data(), top, static_cast<std::size_t>(bpl));
                        std::memcpy(top, bot, static_cast<std::size_t>(bpl));
                        std::memcpy(bot, flipRowBuf.data(), static_cast<std::size_t>(bpl));
                    }
                }
            }

            const double nowMono = monotonicNowSec();
            const bool needRawCache = m_lastRawFrame.isNull() || (nowMono - m_lastRawFrameCacheSec) >= 0.25;
            if (!m_usingHardwareWb) {
                if (m_wbAuto) {
                    const double now = nowSec();
                    if (now - m_lastAutoWbTime >= 0.5) {
                        m_lastAutoWbTime = now;
                        int tr = 100, tg = 100, tb = 100;
                        if (computeAutoWhiteBalanceGains(image, tr, tg, tb)) {
                            m_wbRedGain = std::clamp(static_cast<int>(std::lround(0.35 * tr + 0.65 * m_wbRedGain)), 10, 400);
                            m_wbGreenGain = std::clamp(static_cast<int>(std::lround(0.35 * tg + 0.65 * m_wbGreenGain)), 10, 400);
                            m_wbBlueGain = std::clamp(static_cast<int>(std::lround(0.35 * tb + 0.65 * m_wbBlueGain)), 10, 400);
                            rebuildWhiteBalanceLuts();
                            syncWhiteBalanceUiFromState();
                        }
                    }
                }
                if (needRawCache) {
                    m_lastRawFrame = image.copy();
                    m_lastRawFrameCacheSec = nowMono;
                }
                // Mutate image in-place (refcount == 1) without triggering a 3.9 MB CoW copy per frame.
                applySoftwareWhiteBalance(image);
            } else if (needRawCache) {
                m_lastRawFrame = image;
                m_lastRawFrameCacheSec = nowMono;
            }
        }

        const double frameTimestampSec = resolveFrameTimestampSec(ts);
        ++m_framesReceivedCount;
        updateFrameStatsLabel();

        // Recording
        if (m_videoThread && m_videoThread->isRunning())
            m_videoThread->addFrame(image);
        if (m_scanVideoThread && m_scanVideoThread->isRunning() && m_scanCaptureEnabled)
            m_scanVideoThread->addFrame(image);

        // Temporarily unthrottled: process every frame.
        m_lastUiUpdateTime = nowSec();
        updateFrame(std::move(image), frameTimestampSec);
    });

    // Param poll timer
    connect(&m_paramPollTimer, &QTimer::timeout, this, &MainWindow::pollCameraParams);

    // Real-time camera drag-to-pan update timer (~20 Hz while dragging)
    m_cameraPanTimer.setInterval(50);
    connect(&m_cameraPanTimer, &QTimer::timeout, this, [this]() {
        if (m_cameraPanning && m_cameraPanMoved) {
            dispatchCameraPanStep(false);
        }
    });

    // Dead-man watchdog: if the window loses focus or Windows drops a WM_KEYUP,
    // immediately prune released keys and cancel continuous keyboard jogging.
    connect(&m_jogWatchdogTimer, &QTimer::timeout, this, [this]() {
        if (!isActiveWindow() || m_isScanning ||
            (m_cncControlPanel && m_cncControlPanel->isAutofocusActive())) {
            clearKeyboardJog();
            return;
        }
#ifdef _WIN32
        bool changed = false;
        for (auto it = m_physicallyHeldJogKeys.begin(); it != m_physicallyHeldJogKeys.end();) {
            if (!isPhysicalJogKeyDown(*it)) {
                m_heldJogKeys.remove(*it);
                it = m_physicallyHeldJogKeys.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed) {
            updateKeyboardJog();
        }
#endif
    });

    if (qApp) {
        m_jogReleaseFilter = new JogReleaseEventFilter(
            [this](QKeyEvent *ke) -> bool {
                if (!ke) {
                    return false;
                }
                if (ke->key() == Qt::Key_Shift && !ke->isAutoRepeat() && !m_heldJogKeys.isEmpty()) {
                    m_jogShiftHeld = false;
                    updateKeyboardJog();
                    return false;
                }
                if (m_heldJogKeys.contains(ke->key())) {
                    return handleJogKeyEvent(ke, false);
                }
                return false;
            },
            [this]() { clearKeyboardJog(); },
            this);
        qApp->installEventFilter(m_jogReleaseFilter);
    }

    // CNC panel
    if (m_cncControlPanel) {
        connect(m_cncControlPanel, &CNCControlPanel::positionUpdatedWithTimestamp, this, &MainWindow::onCncPositionUpdated);
        connect(m_cncControlPanel, &CNCControlPanel::stateUpdated, this, &MainWindow::onCncStateUpdated);
        connect(m_cncControlPanel, &CNCControlPanel::scanFinished, this, &MainWindow::onScanFinished);
        connect(m_cncControlPanel, &CNCControlPanel::scanRowStartReady, this, &MainWindow::onScanRowStartReady);
        connect(m_cncControlPanel, &CNCControlPanel::scanRowReady, this, &MainWindow::onRowFinished);
        connect(m_cncControlPanel, &CNCControlPanel::autofocusStarted, this, &MainWindow::onAutofocusStarted);
        connect(m_cncControlPanel, &CNCControlPanel::autofocusFinished, this, &MainWindow::onAutofocusFinished);
    }

    // LED controller
    connect(m_ledController, &LEDController::logSignal, this, &MainWindow::log);

    // Waypoint panel
    if (m_waypointPanel) {
        connect(m_waypointPanel, &WaypointPanel::saveCurrentRequested,
                this, &MainWindow::onSaveWaypointRequested);
        connect(m_waypointPanel, &WaypointPanel::updateCurrentRequested,
                this, &MainWindow::onUpdateWaypointRequested);
        connect(m_waypointPanel, &WaypointPanel::gotoWaypointRequested,
                this, &MainWindow::onGotoWaypointRequested);
        connect(m_waypointPanel, &WaypointPanel::waypointsChanged,
                this, &MainWindow::syncWaypointsToMosaic);
        connect(m_waypointPanel, &WaypointPanel::logSignal,
                this, &MainWindow::log);
    }

    // Initial states
    m_actionStopCamera->setEnabled(false);
    m_actionRecord->setEnabled(false);
    m_actionSnapshot->setEnabled(false);
    if (m_btnRecord) m_btnRecord->setEnabled(false);
    if (m_btnSnapshot) m_btnSnapshot->setEnabled(false);
    m_controlsGroup->setEnabled(false);
    m_triggerGroup->setEnabled(false);
    m_triggerParamsGroup->setEnabled(false);
    m_extTriggerGroup->setEnabled(false);
    m_strobeGroup->setEnabled(false);

    log("Application started.");

    QTimer::singleShot(0, this, [this]() {
        loadSettings();
        onStartClicked();
    });
}

MainWindow::~MainWindow()
{
    waitForScanFinalizers();
    if (qApp && m_jogReleaseFilter) {
        qApp->removeEventFilter(m_jogReleaseFilter);
    }
    if (g_mainWindowForPython == this) {
        g_mainWindowForPython = nullptr;
    }
    if (!m_pythonHostedExternally) {
        stopPythonInterpreter();
    }
    delete ui;
}

void MainWindow::connectSignals()
{
    // Refresh video label when switching back to the camera tab
    connect(m_centerTabs, &QTabWidget::currentChanged, this, [this](int) {
        clearCursorStatus();
        if (m_centerTabs->currentWidget() == m_videoLabel && !m_currentImage.isNull()) {
            m_currentPixmap = QPixmap::fromImage(m_currentImage);
            refreshVideoLabel();
        }
    });

    // Actions
    connect(m_actionStartCamera, &QAction::triggered, this, &MainWindow::onStartClicked);
    connect(m_actionStopCamera, &QAction::triggered, this, &MainWindow::onStopClicked);
    connect(m_actionRecord, &QAction::triggered, this, &MainWindow::onRecordClicked);
    connect(m_actionSnapshot, &QAction::triggered, this, &MainWindow::onSnapshotClicked);
    if (m_btnRecord) {
        connect(m_btnRecord, &QPushButton::clicked, this, &MainWindow::onRecordClicked);
    }
    if (m_btnSnapshot) {
        connect(m_btnSnapshot, &QPushButton::clicked, this, &MainWindow::onSnapshotClicked);
    }
    connect(m_actionHomeAndRun, &QAction::triggered, this, &MainWindow::onHomeAndRunClicked);
    connect(m_actionRuler, &QAction::toggled, this, &MainWindow::onRulerToggled);
    connect(m_actionColorPicker, &QAction::toggled, this, &MainWindow::onColorPickerToggled);
    if (m_actionSaveWaypoint) {
        connect(m_actionSaveWaypoint, &QAction::triggered, this, [this]() {
            onSaveWaypointRequested(QString());
        });
    }
    if (m_btnBookmark) {
        connect(m_btnBookmark, &QPushButton::clicked, this, [this]() {
            onSaveWaypointRequested(QString());
        });
    }

#if MICROSCOPE_ENABLE_YOLO
    // YOLO Inference
    if (m_chkYoloInference) {
        connect(m_chkYoloInference, &QCheckBox::toggled, this, &MainWindow::onYoloToggled);
    }
    if (m_spinYoloConf) {
        connect(m_spinYoloConf, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
                this, &MainWindow::onYoloConfChanged);
    }
    if (m_sliderYoloConf && m_spinYoloConf) {
        connect(m_sliderYoloConf, &QSlider::valueChanged, this, [this](int val) {
            m_spinYoloConf->setValue(val / 100.0);
        });
    }
    if (m_yoloWorker) {
        connect(m_yoloWorker, &YOLOInferenceWorker::detectionsReady, this, &MainWindow::onDetectionsReady);
        connect(m_yoloWorker, &YOLOInferenceWorker::errorOccurred, this, &MainWindow::onYoloError);
    }
#endif

    // Moving Object Tracker (CV)
    if (m_chkMotionTrack) {
        connect(m_chkMotionTrack, &QCheckBox::toggled, this, &MainWindow::onMotionTrackToggled);
    }
    if (m_chkMotionTrails) {
        connect(m_chkMotionTrails, &QCheckBox::toggled, this, [this](bool checked) {
            m_motionShowTrails = checked;
            refreshVideoLabel();
        });
    }
    if (m_btnMotionReset) {
        connect(m_btnMotionReset, &QPushButton::clicked, this, &MainWindow::onMotionTrackResetClicked);
    }
    if (m_btnStopFollow) {
        connect(m_btnStopFollow, &QPushButton::clicked, this, [this]() {
            stopFollowingTrack(QStringLiteral("Stage follow stopped."));
        });
    }
    if (m_motionTracksList) {
        connect(m_motionTracksList, &QListWidget::itemClicked,
                this, &MainWindow::onMotionTrackItemClicked);
    }
    for (QSpinBox *sb : {m_spinMotionThresh, m_spinMotionMinArea, m_spinMotionMaxArea,
                         m_spinMotionMaxDist, m_spinMotionPermanence}) {
        if (sb) {
            connect(sb, QOverload<int>::of(&QSpinBox::valueChanged),
                    this, &MainWindow::onMotionTrackConfigChanged);
        }
    }

    // Camera controls
    connect(m_chkAutoExposure, &QCheckBox::toggled, this, &MainWindow::onAutoExposureToggled);
    connect(m_chkRoi, &QCheckBox::toggled, this, &MainWindow::onRoiToggled);
    connect(m_spinExposureTime, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, &MainWindow::onExposureTimeChanged);
    connect(m_sliderExposure, &QSlider::valueChanged, this, &MainWindow::onExposureSliderChanged);
    connect(m_spinGain, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onGainChanged);
    connect(m_sliderGain, &QSlider::valueChanged, this, &MainWindow::onGainSliderChanged);
    connect(m_spinAeTarget, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onAeTargetChanged);
    connect(m_sliderAeTarget, &QSlider::valueChanged, this, &MainWindow::onAeSliderChanged);
    connect(m_triggerBg, &QButtonGroup::idToggled, this, &MainWindow::onTriggerModeChanged);
    connect(m_btnSoftTrigger, &QPushButton::clicked, this, &MainWindow::onSoftTriggerClicked);
    connect(m_spinTriggerCount, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onTriggerCountChanged);
    connect(m_spinTriggerDelay, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onTriggerDelayChanged);
    connect(m_spinTriggerInterval, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onTriggerIntervalChanged);
    connect(m_comboExtMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onExtModeChanged);
    connect(m_spinExtJitter, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onExtJitterChanged);
    connect(m_comboExtShutter, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onExtShutterChanged);
    connect(m_comboStrobeMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onStrobeModeChanged);
    connect(m_comboStrobePolarity, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onStrobePolarityChanged);
    connect(m_spinStrobeDelay, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onStrobeDelayChanged);
    connect(m_spinStrobeWidth, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onStrobeWidthChanged);

    // White balance
    connect(m_chkAutoWb, &QCheckBox::toggled, this, &MainWindow::onAutoWbToggled);
    connect(m_btnWbOnce, &QPushButton::clicked, this, &MainWindow::onWbOnceClicked);
    connect(m_btnWbReset, &QPushButton::clicked, this, &MainWindow::onWbResetClicked);
    connect(m_spinWbRed, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onWbGainSpinChanged);
    connect(m_spinWbGreen, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onWbGainSpinChanged);
    connect(m_spinWbBlue, QOverload<int>::of(&QSpinBox::valueChanged), this, &MainWindow::onWbGainSpinChanged);
    connect(m_sliderWbRed, &QSlider::valueChanged, m_spinWbRed, &QSpinBox::setValue);
    connect(m_sliderWbGreen, &QSlider::valueChanged, m_spinWbGreen, &QSpinBox::setValue);
    connect(m_sliderWbBlue, &QSlider::valueChanged, m_spinWbBlue, &QSpinBox::setValue);

    // Image Analysis (Color Picker & Ruler)
    if (m_btnColorPickerToggle) {
        connect(m_btnColorPickerToggle, &QPushButton::toggled, this, &MainWindow::onColorPickerToggled);
    }
    if (m_btnRulerToggle) {
        connect(m_btnRulerToggle, &QPushButton::toggled, this, &MainWindow::onRulerToggled);
    }
    connect(m_btnRulerCalibrate, &QPushButton::clicked, this, &MainWindow::calibrateRuler);
    connect(m_btnAutoRuler, &QPushButton::clicked, this, &MainWindow::autoCalibrateRuler);
    connect(m_spinRulerCalib, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &MainWindow::onRulerCalibrationChanged);
    connect(m_chkShowProfile, &QCheckBox::toggled, this, &MainWindow::onShowProfileToggled);

    // PiP repositioning on tab change
    connect(m_centerTabs, &QTabWidget::currentChanged, this, [this](int) {
        QTimer::singleShot(100, this, &MainWindow::repositionPipOverlays);
    });

    // Install event filters for resize handling
    m_mosaicTabContainer->installEventFilter(this);
    auto *videoTabWidget = m_centerTabs->widget(0);
    if (videoTabWidget) {
        videoTabWidget->installEventFilter(this);
    }
}

// ---------- Close / Event Filter ----------

void MainWindow::closeEvent(QCloseEvent *event)
{
    clearKeyboardJog();
    saveSettings();
    onStopClicked();
    if (!m_pythonHostedExternally) {
        stopPythonInterpreter();
    }

    if (m_cncControlPanel)
        m_cncControlPanel->stop();
    m_ledController->stop();
    waitForScanFinalizers();

    QMainWindow::closeEvent(event);
}

void MainWindow::createCameraConnectionPanel()
{
    if (m_cameraConnectionGroup || !ui || !ui->exposureGainScrollContents) {
        return;
    }

    auto *pageLayout = ui->exposureGainLayout;
    if (!pageLayout) {
        return;
    }

    m_cameraConnectionGroup = new QGroupBox("Hardware Source (Camera & Stage)", ui->exposureGainScrollContents);
    auto *form = new QFormLayout(m_cameraConnectionGroup);

    m_comboCameraMode = new QComboBox(m_cameraConnectionGroup);
    m_comboCameraMode->addItem("Local (Direct USB / Serial)", "local");
    m_comboCameraMode->addItem("Remote (camera_server TCP)", "remote");
    form->addRow("Mode:", m_comboCameraMode);

    m_comboMicroscopeMode = new QComboBox(m_cameraConnectionGroup);
    m_comboMicroscopeMode->addItem("Upright (Objective Top)", "upright");
    m_comboMicroscopeMode->addItem("Inverted (Objective Bottom)", "inverted");
    m_comboMicroscopeMode->setToolTip(
        "Upright: standard top-down optics.\n"
        "Inverted: flips frames vertically on-screen, in recordings, and in the mosaic to match stage axes.");
    form->addRow("Optics:", m_comboMicroscopeMode);

    m_editRemoteHost = new QLineEdit("127.0.0.1", m_cameraConnectionGroup);
    m_editRemoteHost->setPlaceholderText("127.0.0.1 or remote IP");
    form->addRow("Remote Host:", m_editRemoteHost);

    m_spinRemotePort = new QSpinBox(m_cameraConnectionGroup);
    m_spinRemotePort->setRange(1, 65535);
    m_spinRemotePort->setValue(8766);
    form->addRow("Remote Port:", m_spinRemotePort);

    m_comboRemoteStreamFormat = new QComboBox(m_cameraConnectionGroup);
    m_comboRemoteStreamFormat->addItem("Raw Bayer8 (Lossless, Fast)", "bayer8");
    m_comboRemoteStreamFormat->addItem("Raw RGB888 (Lossless)", "rgb888");
    m_comboRemoteStreamFormat->addItem("JPEG (Lossy)", "jpeg");
    m_comboRemoteStreamFormat->setToolTip(
        "Raw Bayer8: lossless 1 byte/px from sensor, debayered on this PC (fastest & lossless; requires updated camera_server).\n"
        "Raw RGB888: lossless 3 bytes/px (~28 FPS max on 1 Gbps LAN).\n"
        "JPEG: lossy compressed stream using the quality setting below.");
    form->addRow("Stream Format:", m_comboRemoteStreamFormat);

    m_spinRemoteJpegQuality = new QSpinBox(m_cameraConnectionGroup);
    m_spinRemoteJpegQuality->setRange(1, 100);
    m_spinRemoteJpegQuality->setValue(85);
    m_spinRemoteJpegQuality->setToolTip("JPEG quality (1..100), used when Stream Format is JPEG.");
    form->addRow("JPEG Quality:", m_spinRemoteJpegQuality);

    m_chkRemoteRecordOnServer = new QCheckBox("Record video on remote host", m_cameraConnectionGroup);
    m_chkRemoteRecordOnServer->setChecked(false);
    form->addRow(m_chkRemoteRecordOnServer);

    m_btnConnectCamera = new QPushButton("Apply / Reconnect Hardware", m_cameraConnectionGroup);
    form->addRow(m_btnConnectCamera);

    m_lblCameraConnectionStatus = new QLabel("Status: Not connected", m_cameraConnectionGroup);
    m_lblCameraConnectionStatus->setWordWrap(true);
    form->addRow(m_lblCameraConnectionStatus);

    pageLayout->insertWidget(0, m_cameraConnectionGroup);

    connect(m_comboCameraMode, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onCameraConnectionModeChanged);
    connect(m_comboMicroscopeMode, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int index) {
                onMicroscopeModeChanged(index == 1);
            });
    connect(m_btnConnectCamera, &QPushButton::clicked,
            this, &MainWindow::onReconnectCameraClicked);
    auto applyRemoteStreamSetting = [this]() {
        const bool remote = m_comboCameraMode && (m_comboCameraMode->currentIndex() == 1);
        const bool isJpeg = m_comboRemoteStreamFormat &&
                            (m_comboRemoteStreamFormat->currentData().toString() == QLatin1String("jpeg"));
        if (m_spinRemoteJpegQuality) {
            m_spinRemoteJpegQuality->setEnabled(remote && isJpeg);
        }
        if (m_camera && m_camera->isRemoteMode()) {
            m_camera->setRemoteJpegQuality(effectiveRemoteStreamQuality());
            m_usingHardwareWb = m_camera->supportsHardwareWhiteBalance();
            updateWhiteBalanceStatusLabel();
        }
    };
    connect(m_comboRemoteStreamFormat, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [applyRemoteStreamSetting](int) { applyRemoteStreamSetting(); });
    connect(m_spinRemoteJpegQuality, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [applyRemoteStreamSetting](int) { applyRemoteStreamSetting(); });

    onCameraConnectionModeChanged(m_comboCameraMode->currentIndex());
}

void MainWindow::onCameraConnectionModeChanged(int index)
{
    const bool remote = (index == 1);
    const bool isJpeg = m_comboRemoteStreamFormat &&
                        (m_comboRemoteStreamFormat->currentData().toString() == QLatin1String("jpeg"));
    if (m_editRemoteHost) m_editRemoteHost->setEnabled(remote);
    if (m_spinRemotePort) m_spinRemotePort->setEnabled(remote);
    if (m_comboRemoteStreamFormat) m_comboRemoteStreamFormat->setEnabled(remote);
    if (m_spinRemoteJpegQuality) m_spinRemoteJpegQuality->setEnabled(remote && isJpeg);
    if (m_chkRemoteRecordOnServer) m_chkRemoteRecordOnServer->setEnabled(remote);
    updateCameraConnectionStatusLabel();
    refreshFpsLabel();
}

int MainWindow::effectiveRemoteStreamQuality() const
{
    if (m_comboRemoteStreamFormat) {
        const QString fmt = m_comboRemoteStreamFormat->currentData().toString();
        if (fmt == QLatin1String("bayer8")) {
            return -1;
        }
        if (fmt == QLatin1String("rgb888")) {
            return 0;
        }
    }
    return m_spinRemoteJpegQuality ? std::clamp(m_spinRemoteJpegQuality->value(), 1, 100) : 85;
}

void MainWindow::syncCameraConnectionFromUi()
{
    if (!m_camera) {
        return;
    }
    const bool remote = m_comboCameraMode && (m_comboCameraMode->currentIndex() == 1);
    const QString host = m_editRemoteHost ? m_editRemoteHost->text().trimmed() : QStringLiteral("127.0.0.1");
    const QString effectiveHost = host.isEmpty() ? QStringLiteral("127.0.0.1") : host;
    const quint16 port = static_cast<quint16>(m_spinRemotePort ? m_spinRemotePort->value() : 8766);
    const int quality = effectiveRemoteStreamQuality();
    m_remoteRecordingTarget = remote && m_chkRemoteRecordOnServer && m_chkRemoteRecordOnServer->isChecked();

    m_camera->setRemoteEndpoint(effectiveHost, port);
    m_camera->setRemoteJpegQuality(quality);
    m_camera->setRemoteMode(remote);

    if (m_cncControlPanel) {
        m_cncControlPanel->setRemoteEndpoint(effectiveHost, port);
        m_cncControlPanel->setRemoteMode(remote);
        m_cncControlPanel->refreshSerialPorts();

        const QString envStagePort = qEnvironmentVariable("MICROSCOPE_STAGE_PORT").trimmed();
        if (!envStagePort.isEmpty()) {
            m_cncControlPanel->setPreferredPort(envStagePort);
        }
        // stage_auto_connect from camera_settings.json is the standing default; an
        // explicit MICROSCOPE_STAGE_PORT still implies "connect to this port now".
        if (!m_cncControlPanel->isStageConnected()
            && (m_stageAutoConnect || !envStagePort.isEmpty())) {
            m_cncControlPanel->connectStage(envStagePort, 115200);
        }
    }

    updateCameraConnectionStatusLabel();
    refreshFpsLabel();
}

void MainWindow::updateCameraConnectionStatusLabel()
{
    if (!m_lblCameraConnectionStatus || !m_camera) {
        return;
    }
    if (m_camera->isRemoteMode()) {
        m_lblCameraConnectionStatus->setText(
            QString("Status: Remote %1:%2 (%3)")
                .arg(m_camera->remoteHost())
                .arg(m_camera->remotePort())
                .arg(m_isCameraRunning ? "Streaming" : "Stopped"));
    } else {
        m_lblCameraConnectionStatus->setText(
            QString("Status: Local SDK (%1)")
                .arg(m_isCameraRunning ? "Streaming" : "Stopped"));
    }
}

void MainWindow::onMicroscopeModeChanged(bool inverted)
{
    const bool changed = (m_microscopeInverted != inverted);
    m_microscopeInverted = inverted;

    if (m_comboMicroscopeMode) {
        const int wantIdx = inverted ? 1 : 0;
        if (m_comboMicroscopeMode->currentIndex() != wantIdx) {
            QSignalBlocker blocker(m_comboMicroscopeMode);
            m_comboMicroscopeMode->setCurrentIndex(wantIdx);
        }
    }
    if (m_actionInvertedMode && m_actionInvertedMode->isChecked() != inverted) {
        QSignalBlocker blocker(m_actionInvertedMode);
        m_actionInvertedMode->setChecked(inverted);
    }

    if (!changed) {
        return;
    }

    if (!m_currentImage.isNull()) {
        m_currentImage = m_currentImage.mirrored(false, true);
        m_currentPixmap = QPixmap::fromImage(m_currentImage);
        refreshVideoLabel();
    }
    if (m_mosaicPanel) {
        m_mosaicPanel->clearMosaic();
    }
    m_pendingLiveMosaicFrames.clear();
    m_hasLastLiveMosaicPose = false;

    log(inverted
            ? QStringLiteral("Microscope mode: Inverted (vertical image flip enabled; mosaic cleared).")
            : QStringLiteral("Microscope mode: Upright (vertical image flip disabled; mosaic cleared)."));
}

void MainWindow::onReconnectCameraClicked()
{
    if (m_isCameraRunning) {
        onStopClicked();
    }
    syncCameraConnectionFromUi();
    onStartClicked();
}

void MainWindow::createIlluminationContourPanel()
{
    if (ui->menuView) {
        m_actionIllumContour = ui->menuView->addAction(QStringLiteral("Illumination Contour Overlay"));
        m_actionIllumContour->setCheckable(true);
        m_actionIllumContour->setChecked(false);
    }

    if (!ui->histogramLayout) {
        return;
    }

    auto *group = new QGroupBox(QStringLiteral("Field Lighting Contour"), ui->histogramPage);
    auto *form = new QFormLayout(group);
    form->setContentsMargins(8, 8, 8, 8);
    form->setSpacing(6);

    m_chkIllumContour = new QCheckBox(QStringLiteral("Enable False-Color Contour Overlay"), group);
    m_chkIllumContour->setToolTip(
        QStringLiteral("Overlays smoothed iso-brightness contour bands on the camera view to align even field illumination."));
    form->addRow(m_chkIllumContour);

    m_comboIllumRange = new QComboBox(group);
    m_comboIllumRange->addItem(QStringLiteral("Auto (Min–Max)"), true);
    m_comboIllumRange->addItem(QStringLiteral("Absolute (0–255)"), false);
    m_comboIllumRange->setToolTip(
        QStringLiteral("Auto stretches the full color scale across the current min–max range so subtle gradients stand out."));
    form->addRow(QStringLiteral("Scale:"), m_comboIllumRange);

    m_spinIllumBands = new QSpinBox(group);
    m_spinIllumBands->setRange(4, 25);
    m_spinIllumBands->setValue(m_illumContourBands);
    m_spinIllumBands->setToolTip(QStringLiteral("Number of stepped iso-contour brightness bands."));
    form->addRow(QStringLiteral("Bands:"), m_spinIllumBands);

    auto *opacityRow = new QHBoxLayout();
    m_sliderIllumOpacity = new QSlider(Qt::Horizontal, group);
    m_sliderIllumOpacity->setRange(10, 100);
    m_sliderIllumOpacity->setValue(m_illumContourOpacity);
    m_lblIllumOpacityVal = new QLabel(QString("%1%").arg(m_illumContourOpacity), group);
    m_lblIllumOpacityVal->setMinimumWidth(34);
    opacityRow->addWidget(m_sliderIllumOpacity, 1);
    opacityRow->addWidget(m_lblIllumOpacityVal);
    form->addRow(QStringLiteral("Opacity:"), opacityRow);

    m_chkIllumCenter = new QCheckBox(QStringLiteral("Show Center && Peak Crosshair"), group);
    m_chkIllumCenter->setChecked(m_illumContourShowCenter);
    form->addRow(m_chkIllumCenter);

    m_lblIllumMetrics = new QLabel(QStringLiteral("Uniformity: --"), group);
    m_lblIllumMetrics->setWordWrap(true);
    m_lblIllumMetrics->setStyleSheet(QStringLiteral("QLabel { font-family: monospace; font-size: 11px; }"));
    form->addRow(m_lblIllumMetrics);

    ui->histogramLayout->addWidget(group);

    auto setContourEnabled = [this](bool enabled) {
        m_illumContourEnabled = enabled;
        if (m_chkIllumContour && m_chkIllumContour->isChecked() != enabled) {
            QSignalBlocker b(m_chkIllumContour);
            m_chkIllumContour->setChecked(enabled);
        }
        if (m_actionIllumContour && m_actionIllumContour->isChecked() != enabled) {
            QSignalBlocker b(m_actionIllumContour);
            m_actionIllumContour->setChecked(enabled);
        }
        if (!enabled && m_lblIllumMetrics) {
            m_lblIllumMetrics->setText(QStringLiteral("Uniformity: --"));
        }
        refreshVideoLabel();
    };

    connect(m_chkIllumContour, &QCheckBox::toggled, this, setContourEnabled);
    if (m_actionIllumContour) {
        connect(m_actionIllumContour, &QAction::toggled, this, setContourEnabled);
    }
    connect(m_comboIllumRange, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        m_illumContourAutoRange = m_comboIllumRange->currentData().toBool();
        if (m_illumContourEnabled) refreshVideoLabel();
    });
    connect(m_spinIllumBands, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int val) {
        m_illumContourBands = val;
        if (m_illumContourEnabled) refreshVideoLabel();
    });
    connect(m_sliderIllumOpacity, &QSlider::valueChanged, this, [this](int val) {
        m_illumContourOpacity = val;
        if (m_lblIllumOpacityVal) m_lblIllumOpacityVal->setText(QString("%1%").arg(val));
        if (m_illumContourEnabled) refreshVideoLabel();
    });
    connect(m_chkIllumCenter, &QCheckBox::toggled, this, [this](bool checked) {
        m_illumContourShowCenter = checked;
        if (m_illumContourEnabled) refreshVideoLabel();
    });
}

namespace {
QRgb falseColorTurbo(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    // Compact 7-stop Turbo-like false-color LUT (deep blue -> cyan -> green -> yellow -> orange -> red)
    static constexpr float kStops[7][3] = {
        { 48.0f,  18.0f,  59.0f},  // 0.000
        { 40.0f, 110.0f, 235.0f},  // 0.167
        { 25.0f, 200.0f, 220.0f},  // 0.333
        { 80.0f, 225.0f,  90.0f},  // 0.500
        {235.0f, 220.0f,  45.0f},  // 0.667
        {248.0f, 125.0f,  30.0f},  // 0.833
        {185.0f,  25.0f,  25.0f},  // 1.000
    };
    const float scaled = t * 6.0f;
    const int idx = std::min(5, static_cast<int>(scaled));
    const float frac = scaled - static_cast<float>(idx);
    const int r = static_cast<int>(std::lround(kStops[idx][0] + frac * (kStops[idx + 1][0] - kStops[idx][0])));
    const int g = static_cast<int>(std::lround(kStops[idx][1] + frac * (kStops[idx + 1][1] - kStops[idx][1])));
    const int b = static_cast<int>(std::lround(kStops[idx][2] + frac * (kStops[idx + 1][2] - kStops[idx][2])));
    return qRgba(r, g, b, 255);
}

void boxBlurSeparable(std::vector<float> &buf, std::vector<float> &tmp, int w, int h, int radius)
{
    if (radius <= 0 || w <= 1 || h <= 1) return;
    const int win = 2 * radius + 1;
    const float invWin = 1.0f / static_cast<float>(win);

    // Horizontal pass
    for (int y = 0; y < h; ++y) {
        const float *src = buf.data() + static_cast<size_t>(y) * w;
        float *dst = tmp.data() + static_cast<size_t>(y) * w;
        float sum = src[0] * static_cast<float>(radius + 1);
        for (int x = 1; x <= radius; ++x) {
            sum += src[std::min(x, w - 1)];
        }
        for (int x = 0; x < w; ++x) {
            dst[x] = sum * invWin;
            const int addIdx = std::min(x + radius + 1, w - 1);
            const int remIdx = std::max(x - radius, 0);
            sum += src[addIdx] - src[remIdx];
        }
    }

    // Vertical pass
    for (int x = 0; x < w; ++x) {
        float sum = tmp[static_cast<size_t>(x)] * static_cast<float>(radius + 1);
        for (int y = 1; y <= radius; ++y) {
            sum += tmp[static_cast<size_t>(std::min(y, h - 1)) * w + x];
        }
        for (int y = 0; y < h; ++y) {
            buf[static_cast<size_t>(y) * w + x] = sum * invWin;
            const int addIdx = std::min(y + radius + 1, h - 1);
            const int remIdx = std::max(y - radius, 0);
            sum += tmp[static_cast<size_t>(addIdx) * w + x] - tmp[static_cast<size_t>(remIdx) * w + x];
        }
    }
}
} // namespace

void MainWindow::drawIlluminationContourOverlay(QPixmap &display)
{
    if (m_currentImage.isNull() || display.isNull()) {
        return;
    }

    // Downsample to a fast working grid preserving aspect ratio
    const int gridW = std::min(240, std::max(32, m_currentImage.width()));
    const int gridH = std::max(24, static_cast<int>(std::lround(
        static_cast<double>(gridW) * m_currentImage.height() / std::max(1, m_currentImage.width()))));

    QImage gray = m_currentImage
                      .scaled(gridW, gridH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                      .convertToFormat(QImage::Format_Grayscale8);
    if (gray.isNull()) {
        return;
    }

    std::vector<float> field(static_cast<size_t>(gridW) * gridH, 0.0f);
    for (int y = 0; y < gridH; ++y) {
        const uchar *row = gray.constScanLine(y);
        float *dst = field.data() + static_cast<size_t>(y) * gridW;
        for (int x = 0; x < gridW; ++x) {
            dst[x] = static_cast<float>(row[x]);
        }
    }

    // Two-pass separable box blur approximates a smooth Gaussian illumination field
    std::vector<float> tmp(field.size(), 0.0f);
    const int radius = std::clamp(m_illumContourBlurRadius, 1, std::min(gridW, gridH) / 4);
    boxBlurSeparable(field, tmp, gridW, gridH, radius);
    boxBlurSeparable(field, tmp, gridW, gridH, radius);

    // Compute field uniformity stats
    float minVal = 255.0f;
    float maxVal = 0.0f;
    double sumAll = 0.0;
    double sumLeft = 0.0, sumRight = 0.0;
    double sumTop = 0.0, sumBottom = 0.0;
    int cntLeft = 0, cntRight = 0, cntTop = 0, cntBottom = 0;
    const int halfW = gridW / 2;
    const int halfH = gridH / 2;

    for (int y = 0; y < gridH; ++y) {
        const float *row = field.data() + static_cast<size_t>(y) * gridW;
        for (int x = 0; x < gridW; ++x) {
            const float v = row[x];
            if (v < minVal) minVal = v;
            if (v > maxVal) maxVal = v;
            sumAll += v;
            if (x < halfW) { sumLeft += v; ++cntLeft; } else { sumRight += v; ++cntRight; }
            if (y < halfH) { sumTop += v; ++cntTop; } else { sumBottom += v; ++cntBottom; }
        }
    }

    const double meanAll = sumAll / std::max<size_t>(1, field.size());
    const double meanLeft = sumLeft / std::max(1, cntLeft);
    const double meanRight = sumRight / std::max(1, cntRight);
    const double meanTop = sumTop / std::max(1, cntTop);
    const double meanBottom = sumBottom / std::max(1, cntBottom);

    const float uniformityPct = (maxVal > 1e-3f) ? (100.0f * minVal / maxVal) : 0.0f;
    const double lrTiltPct = (meanAll > 1e-3) ? (100.0 * (meanRight - meanLeft) / meanAll) : 0.0;
    const double tbTiltPct = (meanAll > 1e-3) ? (100.0 * (meanBottom - meanTop) / meanAll) : 0.0;
    const bool clipped = (maxVal >= 250.0f);

    // Stable illumination peak centroid using top 5% of dynamic range
    const float peakThresh = minVal + 0.95f * std::max(1.0f, maxVal - minVal);
    double peakSumW = 0.0, peakSumX = 0.0, peakSumY = 0.0;
    for (int y = 0; y < gridH; ++y) {
        const float *row = field.data() + static_cast<size_t>(y) * gridW;
        for (int x = 0; x < gridW; ++x) {
            if (row[x] >= peakThresh) {
                const double w = static_cast<double>(row[x] - peakThresh) + 0.1;
                peakSumW += w;
                peakSumX += w * (static_cast<double>(x) + 0.5);
                peakSumY += w * (static_cast<double>(y) + 0.5);
            }
        }
    }
    const double peakNormX = (peakSumW > 0.0) ? (peakSumX / peakSumW) / gridW : 0.5;
    const double peakNormY = (peakSumW > 0.0) ? (peakSumY / peakSumW) / gridH : 0.5;

    // Render stepped false-color iso-contour image
    const float lo = m_illumContourAutoRange ? minVal : 0.0f;
    const float hi = m_illumContourAutoRange ? std::max(minVal + 1.0f, maxVal) : 255.0f;
    const float invSpan = 1.0f / (hi - lo);
    const int bands = std::clamp(m_illumContourBands, 4, 25);

    std::vector<int> bandIdx(field.size(), 0);
    for (size_t i = 0; i < field.size(); ++i) {
        const float t = std::clamp((field[i] - lo) * invSpan, 0.0f, 1.0f);
        bandIdx[i] = std::min(bands - 1, static_cast<int>(t * bands));
    }

    QImage contourImg(gridW, gridH, QImage::Format_ARGB32);
    for (int y = 0; y < gridH; ++y) {
        QRgb *dst = reinterpret_cast<QRgb *>(contourImg.scanLine(y));
        const float *fRow = field.data() + static_cast<size_t>(y) * gridW;
        const int *bRow = bandIdx.data() + static_cast<size_t>(y) * gridW;
        const int *bNext = (y + 1 < gridH) ? (bandIdx.data() + static_cast<size_t>(y + 1) * gridW) : bRow;
        for (int x = 0; x < gridW; ++x) {
            const int b = bRow[x];
            const bool isBoundary = ((x + 1 < gridW) && bRow[x + 1] != b) || (bNext[x] != b);
            if (isBoundary) {
                dst[x] = qRgba(18, 18, 18, 255);
            } else if (fRow[x] >= 250.0f) {
                dst[x] = qRgba(255, 0, 255, 255); // Highlight clipped saturation
            } else {
                const float tBand = (static_cast<float>(b) + 0.5f) / static_cast<float>(bands);
                dst[x] = falseColorTurbo(tBand);
            }
        }
    }

    QPainter painter(&display);
    painter.setRenderHint(QPainter::Antialiasing);

    // Blend contour heatmap over the camera image
    painter.save();
    painter.setOpacity(std::clamp(m_illumContourOpacity, 10, 100) / 100.0);
    painter.drawImage(display.rect(), contourImg);
    painter.restore();

    const int W = display.width();
    const int H = display.height();

    // Draw optical center crosshair + illumination peak marker
    if (m_illumContourShowCenter) {
        const QPointF centerPt(W * 0.5, H * 0.5);
        const QPointF peakPt(peakNormX * W, peakNormY * H);

        // Optical center crosshair (white with dark outline)
        painter.setPen(QPen(QColor(0, 0, 0, 200), 3.0));
        painter.drawLine(QPointF(centerPt.x() - 14.0, centerPt.y()), QPointF(centerPt.x() + 14.0, centerPt.y()));
        painter.drawLine(QPointF(centerPt.x(), centerPt.y() - 14.0), QPointF(centerPt.x(), centerPt.y() + 14.0));
        painter.setPen(QPen(QColor(255, 255, 255, 240), 1.5));
        painter.drawLine(QPointF(centerPt.x() - 14.0, centerPt.y()), QPointF(centerPt.x() + 14.0, centerPt.y()));
        painter.drawLine(QPointF(centerPt.x(), centerPt.y() - 14.0), QPointF(centerPt.x(), centerPt.y() + 14.0));

        // Vector from center to illumination peak
        painter.setPen(QPen(QColor(255, 255, 255, 210), 1.8, Qt::DashLine));
        painter.drawLine(centerPt, peakPt);

        // Peak marker
        painter.setPen(QPen(QColor(0, 0, 0, 220), 3.5));
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(peakPt, 8.0, 8.0);
        painter.setPen(QPen(QColor(0, 255, 255, 255), 1.8));
        painter.drawEllipse(peakPt, 8.0, 8.0);
    }

    // Compact vertical colorbar on the right edge
    const int barW = 14;
    const int barH = std::clamp(H / 3, 90, 220);
    const int barX = W - barW - 14;
    const int barY = (H - barH) / 2;
    QImage barImg(1, barH, QImage::Format_ARGB32);
    for (int y = 0; y < barH; ++y) {
        const float t = 1.0f - static_cast<float>(y) / static_cast<float>(std::max(1, barH - 1));
        const int b = std::min(bands - 1, static_cast<int>(t * bands));
        const float tBand = (static_cast<float>(b) + 0.5f) / static_cast<float>(bands);
        *reinterpret_cast<QRgb *>(barImg.scanLine(y)) = falseColorTurbo(tBand);
    }
    painter.fillRect(barX - 4, barY - 18, barW + 10, barH + 36, QColor(0, 0, 0, 150));
    painter.drawImage(QRect(barX, barY, barW, barH), barImg);
    painter.setPen(QColor(230, 230, 230));
    painter.drawRect(barX, barY, barW, barH);
    QFont barFont = painter.font();
    barFont.setPointSize(8);
    barFont.setBold(true);
    painter.setFont(barFont);
    painter.drawText(QRect(barX - 10, barY - 16, barW + 20, 14), Qt::AlignCenter, QString::number(static_cast<int>(std::lround(hi))));
    painter.drawText(QRect(barX - 10, barY + barH + 2, barW + 20, 14), Qt::AlignCenter, QString::number(static_cast<int>(std::lround(lo))));

    // Top-left uniformity HUD pill
    const QString hudLine = QString("Uniformity: %1% | Range: %2–%3 | L/R: %4% | T/B: %5%%6")
        .arg(uniformityPct, 0, 'f', 1)
        .arg(static_cast<int>(std::lround(minVal)))
        .arg(static_cast<int>(std::lround(maxVal)))
        .arg(lrTiltPct >= 0.0 ? QString("+%1").arg(lrTiltPct, 0, 'f', 1) : QString::number(lrTiltPct, 'f', 1))
        .arg(tbTiltPct >= 0.0 ? QString("+%1").arg(tbTiltPct, 0, 'f', 1) : QString::number(tbTiltPct, 'f', 1))
        .arg(clipped ? QStringLiteral("  [CLIPPED]") : QString());

    QFont hudFont = painter.font();
    hudFont.setPointSize(9);
    hudFont.setBold(true);
    painter.setFont(hudFont);
    const QRect hudRect = painter.fontMetrics().boundingRect(hudLine).adjusted(-8, -4, 8, 4);
    painter.fillRect(10, 10, hudRect.width(), hudRect.height(), QColor(0, 0, 0, 175));
    painter.setPen(clipped ? QColor(255, 90, 255) : QColor(240, 240, 240));
    painter.drawText(18, 10 + hudRect.height() - 6, hudLine);
    painter.end();

    if (m_lblIllumMetrics) {
        const double offX = (peakNormX - 0.5) * 100.0;
        const double offY = (peakNormY - 0.5) * 100.0;
        m_lblIllumMetrics->setText(
            QString("Uniformity (min/max): %1%\nRange: %2–%3 (mean %4)%5\nL/R tilt: %6% | T/B tilt: %7%\nPeak offset: (%8%, %9%)")
                .arg(uniformityPct, 0, 'f', 1)
                .arg(static_cast<int>(std::lround(minVal)))
                .arg(static_cast<int>(std::lround(maxVal)))
                .arg(static_cast<int>(std::lround(meanAll)))
                .arg(clipped ? QStringLiteral(" [CLIPPED]") : QString())
                .arg(lrTiltPct >= 0.0 ? QString("+%1").arg(lrTiltPct, 0, 'f', 1) : QString::number(lrTiltPct, 'f', 1))
                .arg(tbTiltPct >= 0.0 ? QString("+%1").arg(tbTiltPct, 0, 'f', 1) : QString::number(tbTiltPct, 'f', 1))
                .arg(offX >= 0.0 ? QString("+%1").arg(offX, 0, 'f', 1) : QString::number(offX, 'f', 1))
                .arg(offY >= 0.0 ? QString("+%1").arg(offY, 0, 'f', 1) : QString::number(offY, 'f', 1)));
    }
}

void MainWindow::createTrackingTab(int insertIndex)
{
    if (!m_leftTabs) {
        return;
    }

    auto *scroll = new QScrollArea(m_leftTabs);
    scroll->setObjectName(QStringLiteral("trackingPage"));
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);

    auto *contents = new QWidget(scroll);
    auto *layout = new QVBoxLayout(contents);
    layout->setContentsMargins(6, 6, 6, 6);

    // ---- YOLO Inference Group ----
    auto *yoloGroup = new QGroupBox(QStringLiteral("YOLO Inference"), contents);
    auto *yoloForm = new QFormLayout(yoloGroup);

    m_chkYoloInference = new QCheckBox(QStringLiteral("Enable YOLO Inference"), yoloGroup);
    m_chkYoloInference->setObjectName(QStringLiteral("m_chkYoloInference"));
    m_chkYoloInference->setToolTip(QStringLiteral("Toggle real-time YOLO/TensorRT tardigrade detection."));
    yoloForm->addRow(m_chkYoloInference);

    m_spinYoloConf = new QDoubleSpinBox(yoloGroup);
    m_spinYoloConf->setObjectName(QStringLiteral("m_spinYoloConf"));
    m_spinYoloConf->setRange(0.05, 0.99);
    m_spinYoloConf->setDecimals(2);
    m_spinYoloConf->setSingleStep(0.05);
    m_spinYoloConf->setValue(0.50);
    yoloForm->addRow(QStringLiteral("Confidence:"), m_spinYoloConf);

    m_sliderYoloConf = new QSlider(Qt::Horizontal, yoloGroup);
    m_sliderYoloConf->setObjectName(QStringLiteral("m_sliderYoloConf"));
    m_sliderYoloConf->setRange(5, 99);
    m_sliderYoloConf->setValue(50);
    yoloForm->addRow(m_sliderYoloConf);

    m_lblYoloStatus = new QLabel(yoloGroup);
    m_lblYoloStatus->setObjectName(QStringLiteral("m_lblYoloStatus"));
    m_lblYoloStatus->setWordWrap(true);
#if MICROSCOPE_ENABLE_YOLO
    m_lblYoloStatus->setText(QStringLiteral("Status: Stopped"));
#else
    m_chkYoloInference->setEnabled(false);
    m_spinYoloConf->setEnabled(false);
    m_sliderYoloConf->setEnabled(false);
    m_lblYoloStatus->setText(QStringLiteral("Status: Unavailable (built without YOLO/TensorRT)"));
#endif
    yoloForm->addRow(m_lblYoloStatus);
    layout->addWidget(yoloGroup);

    // ---- Moving Object Tracking (Basic CV + Approximate Object Permanence) ----
    auto *motionGroup = new QGroupBox(QStringLiteral("Track Moving Objects (CV)"), contents);
    auto *motionLayout = new QVBoxLayout(motionGroup);

    m_chkMotionTrack = new QCheckBox(QStringLiteral("Track Moving Objects"), motionGroup);
    m_chkMotionTrack->setObjectName(QStringLiteral("m_chkMotionTrack"));
    m_chkMotionTrack->setToolTip(
        QStringLiteral("Detect moving foreground blobs with background subtraction and track them\n"
                       "with constant-velocity prediction and approximate object permanence."));
    motionLayout->addWidget(m_chkMotionTrack);

    m_chkMotionTrails = new QCheckBox(QStringLiteral("Show Movement Trails"), motionGroup);
    m_chkMotionTrails->setObjectName(QStringLiteral("m_chkMotionTrails"));
    m_chkMotionTrails->setChecked(true);
    motionLayout->addWidget(m_chkMotionTrails);

    m_btnMotionReset = new QPushButton(QStringLiteral("Reset Background / Clear Tracks"), motionGroup);
    m_btnMotionReset->setObjectName(QStringLiteral("m_btnMotionReset"));
    motionLayout->addWidget(m_btnMotionReset);

    auto *motionForm = new QFormLayout;
    const MotionTrackerConfig defaults;

    m_spinMotionThresh = new QSpinBox(motionGroup);
    m_spinMotionThresh->setObjectName(QStringLiteral("m_spinMotionThresh"));
    m_spinMotionThresh->setRange(4, 80);
    m_spinMotionThresh->setValue(defaults.diffThreshold);
    m_spinMotionThresh->setToolTip(QStringLiteral("Luminance difference threshold (lower = more sensitive)."));
    motionForm->addRow(QStringLiteral("Diff Threshold:"), m_spinMotionThresh);

    m_spinMotionMinArea = new QSpinBox(motionGroup);
    m_spinMotionMinArea->setObjectName(QStringLiteral("m_spinMotionMinArea"));
    m_spinMotionMinArea->setRange(20, 20000);
    m_spinMotionMinArea->setSingleStep(25);
    m_spinMotionMinArea->setSuffix(QStringLiteral(" px²"));
    m_spinMotionMinArea->setValue(defaults.minAreaPx);
    motionForm->addRow(QStringLiteral("Min Area:"), m_spinMotionMinArea);

    m_spinMotionMaxArea = new QSpinBox(motionGroup);
    m_spinMotionMaxArea->setObjectName(QStringLiteral("m_spinMotionMaxArea"));
    m_spinMotionMaxArea->setRange(500, 500000);
    m_spinMotionMaxArea->setSingleStep(1000);
    m_spinMotionMaxArea->setSuffix(QStringLiteral(" px²"));
    m_spinMotionMaxArea->setValue(defaults.maxAreaPx);
    motionForm->addRow(QStringLiteral("Max Area:"), m_spinMotionMaxArea);

    m_spinMotionMaxDist = new QSpinBox(motionGroup);
    m_spinMotionMaxDist->setObjectName(QStringLiteral("m_spinMotionMaxDist"));
    m_spinMotionMaxDist->setRange(10, 300);
    m_spinMotionMaxDist->setSingleStep(5);
    m_spinMotionMaxDist->setSuffix(QStringLiteral(" px"));
    m_spinMotionMaxDist->setValue(static_cast<int>(defaults.maxMatchDistPx));
    motionForm->addRow(QStringLiteral("Match Radius:"), m_spinMotionMaxDist);

    m_spinMotionPermanence = new QSpinBox(motionGroup);
    m_spinMotionPermanence->setObjectName(QStringLiteral("m_spinMotionPermanence"));
    m_spinMotionPermanence->setRange(0, 300);
    m_spinMotionPermanence->setSingleStep(5);
    m_spinMotionPermanence->setSuffix(QStringLiteral(" frames"));
    m_spinMotionPermanence->setValue(defaults.maxMissedFrames);
    m_spinMotionPermanence->setToolTip(
        QStringLiteral("Object permanence window: how many frames an occluded or paused\n"
                       "object is predicted and retained before expiring."));
    motionForm->addRow(QStringLiteral("Permanence:"), m_spinMotionPermanence);
    motionLayout->addLayout(motionForm);

    m_lblMotionStatus = new QLabel(QStringLiteral("Status: Stopped"), motionGroup);
    m_lblMotionStatus->setObjectName(QStringLiteral("m_lblMotionStatus"));
    m_lblMotionStatus->setWordWrap(true);
    motionLayout->addWidget(m_lblMotionStatus);

    auto *followRow = new QHBoxLayout;
    m_lblFollowStatus = new QLabel(QStringLiteral("Follow: Off (click an object below)"), motionGroup);
    m_lblFollowStatus->setObjectName(QStringLiteral("m_lblFollowStatus"));
    m_lblFollowStatus->setWordWrap(true);
    m_btnStopFollow = new QPushButton(QStringLiteral("Stop Follow"), motionGroup);
    m_btnStopFollow->setObjectName(QStringLiteral("m_btnStopFollow"));
    m_btnStopFollow->setEnabled(false);
    followRow->addWidget(m_lblFollowStatus, 1);
    followRow->addWidget(m_btnStopFollow);
    motionLayout->addLayout(followRow);

    m_motionTracksList = new QListWidget(motionGroup);
    m_motionTracksList->setObjectName(QStringLiteral("m_motionTracksList"));
    m_motionTracksList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_motionTracksList->setToolTip(
        QStringLiteral("Click a tracked object to move the stage and keep it centered in the frame.\n"
                       "Click again or press Esc to stop following."));
    m_motionTracksList->setMaximumHeight(170);
    motionLayout->addWidget(m_motionTracksList);

    layout->addWidget(motionGroup);
    layout->addStretch();

    scroll->setWidget(contents);
    if (insertIndex >= 0 && insertIndex <= m_leftTabs->count()) {
        m_leftTabs->insertTab(insertIndex, scroll, QStringLiteral("Tracking"));
    } else {
        m_leftTabs->addTab(scroll, QStringLiteral("Tracking"));
    }
}

void MainWindow::createPythonConsole()
{
    if (m_pythonEditor) {
        return;
    }

    if (!m_leftTabs) {
        return;
    }

    auto *pythonTab = new QWidget(m_leftTabs);
    auto *pythonLayout = new QVBoxLayout(pythonTab);
    pythonLayout->setContentsMargins(6, 6, 6, 6);
    m_pythonIdeTabs = new QTabWidget(pythonTab);
    pythonLayout->addWidget(m_pythonIdeTabs);

    auto *replTab = new QWidget(m_pythonIdeTabs);
    auto *replLayout = new QVBoxLayout(replTab);
    replLayout->setContentsMargins(0, 0, 0, 0);
    m_pythonEditor = new PythonScintillaEditor(replTab);
    m_pythonEditor->setMinimumHeight(220);
    replLayout->addWidget(m_pythonEditor);
    m_pythonIdeTabs->addTab(replTab, "Console");

    auto *scriptTab = new QWidget(m_pythonIdeTabs);
    auto *scriptLayout = new QVBoxLayout(scriptTab);
    scriptLayout->setContentsMargins(0, 0, 0, 0);

    auto *scriptToolbar = new QHBoxLayout;
    auto *openButton = new QPushButton("Open Script", scriptTab);
    auto *runButton = new QPushButton("Run Script", scriptTab);
    m_pythonScriptPathLabel = new QLabel("Unsaved buffer", scriptTab);
    m_pythonScriptPathLabel->setWordWrap(true);
    scriptToolbar->addWidget(openButton);
    scriptToolbar->addWidget(runButton);
    scriptToolbar->addWidget(m_pythonScriptPathLabel, 1);
    scriptLayout->addLayout(scriptToolbar);

    m_pythonScriptEditor = new QsciScintilla(scriptTab);
    setupPythonScriptEditor(m_pythonScriptEditor);
    m_pythonScriptEditor->setMinimumHeight(260);
    scriptLayout->addWidget(m_pythonScriptEditor, 1);

    m_pythonScriptOutput = new QPlainTextEdit(scriptTab);
    m_pythonScriptOutput->setReadOnly(true);
    m_pythonScriptOutput->setPlaceholderText("Script output will appear here.");
    m_pythonScriptOutput->setMinimumHeight(120);
    scriptLayout->addWidget(m_pythonScriptOutput);
    m_pythonIdeTabs->addTab(scriptTab, "Script");

    connect(openButton, &QPushButton::clicked, this, &MainWindow::loadPythonScriptFromDisk);
    connect(runButton, &QPushButton::clicked, this, &MainWindow::runPythonScriptEditorContents);

    // Add Python IDE as its own tab in the left-side tab group.
    m_leftTabs->addTab(pythonTab, "Python");

    // Connect the editor's commandReady signal to run Python code
    connect(m_pythonEditor, QOverload<const QString &>::of(&PythonScintillaEditor::commandReady),
            this, [this](const QString &command) {
                runPythonCode(command);
            });
}

void MainWindow::startPythonInterpreter()
{
    if (m_pythonInitialized) {
        if (m_pythonEditor) {
            m_pythonEditor->appendOutput("[Python] Interpreter already running.");
        }
        return;
    }

    if (!m_pythonHostedExternally) {
        configureEmbeddedPythonEnv();
        Py_Initialize();
    }

    if (!Py_IsInitialized()) {
        if (m_pythonEditor) {
            m_pythonEditor->appendOutput("Failed to initialize Python runtime.");
        }
        return;
    }

    PyGILState_STATE gilState = PyGILState_Ensure();

    m_pythonGlobals = PyDict_New();
    if (!m_pythonGlobals) {
        if (m_pythonEditor) {
            m_pythonEditor->appendOutput("Failed to allocate Python globals dictionary.");
        }
        PyGILState_Release(gilState);
        if (!m_pythonHostedExternally) {
            Py_FinalizeEx();
        }
        return;
    }

    PyObject *builtins = PyEval_GetBuiltins();
    if (builtins) {
        PyDict_SetItemString(m_pythonGlobals, "__builtins__", builtins);
    }

    PyObject *nameFn = PyCFunction_NewEx(&kQtAppNameMethod, nullptr, nullptr);
    PyObject *quitFn = PyCFunction_NewEx(&kQtAppQuitMethod, nullptr, nullptr);
    PyObject *processFn = PyCFunction_NewEx(&kQtAppProcessEventsMethod, nullptr, nullptr);
    PyObject *mainWindowPtrFn = PyCFunction_NewEx(&kQtMainWindowPtrMethod, nullptr, nullptr);
    PyObject *appPtrFn = PyCFunction_NewEx(&kQtAppPtrMethod, nullptr, nullptr);
    if (nameFn) {
        PyDict_SetItemString(m_pythonGlobals, "_qt_app_name", nameFn);
        Py_DECREF(nameFn);
    }
    if (quitFn) {
        PyDict_SetItemString(m_pythonGlobals, "_qt_app_quit", quitFn);
        Py_DECREF(quitFn);
    }
    if (processFn) {
        PyDict_SetItemString(m_pythonGlobals, "_qt_app_process_events", processFn);
        Py_DECREF(processFn);
    }
    if (mainWindowPtrFn) {
        PyDict_SetItemString(m_pythonGlobals, "_qt_main_window_ptr", mainWindowPtrFn);
        Py_DECREF(mainWindowPtrFn);
    }
    if (appPtrFn) {
        PyDict_SetItemString(m_pythonGlobals, "_qt_app_ptr", appPtrFn);
        Py_DECREF(appPtrFn);
    }

    static const char *kAppProxyScript =
        "import os, sys, glob\n"
        "\n"
        "def _append_venv_site_packages(base, venv_name):\n"
        "    pattern = os.path.join(base, venv_name, 'lib', 'python*', 'site-packages')\n"
        "    for p in glob.glob(pattern):\n"
        "        if p not in sys.path:\n"
        "            sys.path.insert(0, p)\n"
        "\n"
        "for _root in (os.getcwd(), os.path.abspath(os.path.join(os.getcwd(), '..'))):\n"
        "    _append_venv_site_packages(_root, '.venv311')\n"
        "    _append_venv_site_packages(_root, '.venv_sys')\n"
        "    _append_venv_site_packages(_root, '.venv')\n"
        "\n"
        "try:\n"
        "    from PySide6 import QtCore, QtWidgets\n"
        "    import shiboken6\n"
        "    qapp = shiboken6.wrapInstance(int(_qt_app_ptr()), QtWidgets.QApplication)\n"
        "    main_window = shiboken6.wrapInstance(int(_qt_main_window_ptr()), QtWidgets.QMainWindow)\n"
        "\n"
        "    class _QtAppProxy:\n"
        "        def name(self):\n"
        "            return _qt_app_name()\n"
        "        def quit(self):\n"
        "            return _qt_app_quit()\n"
        "        def process_events(self):\n"
        "            return _qt_app_process_events()\n"
        "        @property\n"
        "        def qt_app(self):\n"
        "            return qapp\n"
        "        @property\n"
        "        def main_window(self):\n"
        "            return main_window\n"
        "        def find_child(self, name):\n"
        "            return main_window.findChild(QtCore.QObject, name)\n"
        "        def children(self):\n"
        "            return main_window.findChildren(QtCore.QObject)\n"
        "\n"
        "    app = _QtAppProxy()\n"
        "except Exception as e:\n"
        "    class _FallbackProxy:\n"
        "        def name(self):\n"
        "            return _qt_app_name()\n"
        "        def quit(self):\n"
        "            return _qt_app_quit()\n"
        "        def process_events(self):\n"
        "            return _qt_app_process_events()\n"
        "\n"
        "    app = _FallbackProxy()\n"
        "    print(f'[Python] PySide6 bootstrap failed: {e}')\n";
    PyObject *proxyResult = PyRun_StringFlags(
        kAppProxyScript,
        Py_file_input,
        m_pythonGlobals,
        m_pythonGlobals,
        nullptr);
    if (!proxyResult) {
        if (m_pythonEditor) {
            m_pythonEditor->appendOutput("[Python] Failed to initialize app proxy.");
        }
        PyErr_Clear();
    } else {
        Py_DECREF(proxyResult);
    }

    PyGILState_Release(gilState);

    m_pythonInitialized = true;

    if (m_pythonEditor) {
        if (m_pythonHostedExternally) {
            m_pythonEditor->appendOutput("[Python] Hosted by external Python process.");
        }
        m_pythonEditor->appendOutput("[Python] Embedded interpreter started. Available: app, app.main_window, app.qt_app, app.find_child(name)");
        m_pythonEditor->showPrompt();
    }
}

void MainWindow::stopPythonInterpreter()
{
    if (m_pythonHostedExternally) {
        return;
    }

    if (!m_pythonInitialized) {
        return;
    }

    if (Py_IsInitialized()) {
        PyGILState_STATE gilState = PyGILState_Ensure();
        if (m_pythonGlobals) {
            Py_DECREF(m_pythonGlobals);
            m_pythonGlobals = nullptr;
        }
        PyGILState_Release(gilState);
    }

    if (Py_IsInitialized())
        Py_FinalizeEx();

    m_pythonInitialized = false;

    if (m_pythonEditor) {
        m_pythonEditor->appendOutput("[Python] Embedded interpreter stopped.");
        m_pythonEditor->resetEditor();
    }
}

void MainWindow::runPythonCode(const QString &command)
{
    executePythonCode(command, [this](const QString &text) {
        if (m_pythonEditor) {
            m_pythonEditor->appendOutput(text);
        }
    });
}

bool MainWindow::executePythonCode(const QString &code,
                                   const std::function<void(const QString &)> &appendOutput)
{
    if (!m_pythonInitialized || !m_pythonGlobals) {
        if (appendOutput) {
            appendOutput("Start Python first.");
        }
        return false;
    }

    if (code.trimmed().isEmpty()) {
        return false;
    }

    PyGILState_STATE gilState = PyGILState_Ensure();

    QByteArray codeUtf8 = code.toUtf8();
    PyObject *codeObj = PyUnicode_FromString(codeUtf8.constData());
    if (!codeObj) {
        if (appendOutput) {
            appendOutput("[Python] Failed to convert code to Unicode.");
        }
        PyErr_Clear();
        PyGILState_Release(gilState);
        return false;
    }

    PyDict_SetItemString(m_pythonGlobals, "__qt_code", codeObj);
    PyDict_SetItemString(m_pythonGlobals, "__qt_globals", m_pythonGlobals);
    Py_DECREF(codeObj);

    static const char *kExecScript =
        "import io, sys, contextlib, traceback\n"
        "__qt_out_buf = io.StringIO()\n"
        "__qt_err_buf = io.StringIO()\n"
        "with contextlib.redirect_stdout(__qt_out_buf), contextlib.redirect_stderr(__qt_err_buf):\n"
        "    try:\n"
        "        __qt_result = eval(__qt_code, __qt_globals)\n"
        "        if __qt_result is not None:\n"
        "            print(repr(__qt_result))\n"
        "    except SyntaxError:\n"
        "        try:\n"
        "            exec(__qt_code, __qt_globals, __qt_globals)\n"
        "        except Exception:\n"
        "            _et, _ev, _etb = sys.exc_info()\n"
        "            _tb = _etb.tb_next if _etb and _etb.tb_next else _etb\n"
        "            sys.stderr.write(''.join(traceback.format_exception(_et, _ev, _tb)))\n"
        "    except Exception:\n"
        "        _et, _ev, _etb = sys.exc_info()\n"
        "        _tb = _etb.tb_next if _etb and _etb.tb_next else _etb\n"
        "        sys.stderr.write(''.join(traceback.format_exception(_et, _ev, _tb)))\n"
        "__qt_out = __qt_out_buf.getvalue()\n"
        "__qt_err = __qt_err_buf.getvalue()\n";

    PyObject *result = PyRun_StringFlags(
        kExecScript,
        Py_file_input,
        m_pythonGlobals,
        m_pythonGlobals,
        nullptr);

    if (!result) {
        if (appendOutput) {
            appendOutput("[Python] Internal execution wrapper failed.");
        }
        PyErr_Clear();
    } else {
        Py_DECREF(result);

        PyObject *outObj = PyDict_GetItemString(m_pythonGlobals, "__qt_out");
        if (outObj && PyUnicode_Check(outObj)) {
            const char *outText = PyUnicode_AsUTF8(outObj);
            if (appendOutput && outText && outText[0] != '\0') {
                appendOutput(QString::fromUtf8(outText));
            }
        }

        PyObject *errObj = PyDict_GetItemString(m_pythonGlobals, "__qt_err");
        if (errObj && PyUnicode_Check(errObj)) {
            const char *errText = PyUnicode_AsUTF8(errObj);
            if (appendOutput && errText && errText[0] != '\0') {
                appendOutput(QString::fromUtf8(errText));
            }
        }
    }

    PyDict_DelItemString(m_pythonGlobals, "__qt_code");
    PyDict_DelItemString(m_pythonGlobals, "__qt_globals");
    PyGILState_Release(gilState);
    return result != nullptr;
}

void MainWindow::appendPythonScriptOutput(const QString &text)
{
    appendPlainTextBlock(m_pythonScriptOutput, text);
}

void MainWindow::loadPythonScriptFromDisk()
{
    const QString startDir = m_pythonScriptPath.isEmpty()
        ? QDir::currentPath()
        : QFileInfo(m_pythonScriptPath).absolutePath();
    const QString filename = QFileDialog::getOpenFileName(
        this,
        "Open Python Script",
        startDir,
        "Python Files (*.py);;All Files (*)");
    if (filename.isEmpty()) {
        return;
    }

    QFile file(filename);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        appendPythonScriptOutput(QString("[Python] Failed to open %1").arg(filename));
        return;
    }

    const QString contents = QString::fromUtf8(file.readAll());
    if (m_pythonScriptEditor) {
        m_pythonScriptEditor->setText(contents);
    }
    m_pythonScriptPath = filename;
    if (m_pythonScriptPathLabel) {
        m_pythonScriptPathLabel->setText(m_pythonScriptPath);
    }
    appendPythonScriptOutput(QString("[Python] Loaded script: %1").arg(filename));
}

void MainWindow::runPythonScriptEditorContents()
{
    if (!m_pythonScriptEditor) {
        return;
    }

    const QString code = m_pythonScriptEditor->text();
    appendPythonScriptOutput(QString("[Python] Running %1")
                                 .arg(m_pythonScriptPath.isEmpty() ? "editor buffer"
                                                                   : m_pythonScriptPath));

    executePythonCode(code, [this](const QString &text) {
        appendPythonScriptOutput(text);
    });
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    repositionPipOverlays();
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_videoLabel) {
        if (event->type() == QEvent::Resize) {
            refreshVideoLabel();
        } else if (event->type() == QEvent::KeyPress) {
            keyPressEvent(static_cast<QKeyEvent *>(event));
            return true;
        } else if (event->type() == QEvent::KeyRelease) {
            keyReleaseEvent(static_cast<QKeyEvent *>(event));
            return true;
        } else if (event->type() == QEvent::FocusOut) {
            clearKeyboardJog();
            cancelCameraPan();
        } else if (event->type() == QEvent::MouseMove || event->type() == QEvent::MouseButtonPress) {
            auto *me = static_cast<QMouseEvent *>(event);
            const QPointF pos = getImageCoords(me->position(), m_cameraPanning);
            if (pos.x() >= 0 && pos.y() >= 0) {
                updateHistogramPointer(pos);
                updateCameraCursorStatus(pos);
            } else {
                m_hasHistogramPointer = false;
                if (m_histogramWidget)
                    m_histogramWidget->clearPointerIntensity();
                clearCursorStatus();
            }
        } else if (event->type() == QEvent::Leave) {
            if (!m_cameraPanning) {
                m_hasHistogramPointer = false;
                if (m_histogramWidget)
                    m_histogramWidget->clearPointerIntensity();
                clearCursorStatus();
            }
        }

        if (m_rulerActive) {
            const auto eventType = event->type();
            if (eventType == QEvent::MouseButtonPress ||
                eventType == QEvent::MouseMove ||
                eventType == QEvent::MouseButtonRelease) {
                auto *me = static_cast<QMouseEvent *>(event);

                if (eventType == QEvent::MouseButtonPress && me->button() == Qt::LeftButton) {
                    QPointF pos = getImageCoords(me->position());
                    if (pos.x() >= 0 && pos.y() >= 0) {
                        m_rulerStart = pos;
                        m_rulerEnd = pos;
                        m_hasRulerStart = true;
                        m_hasRulerEnd = true;
                        m_videoLabel->grabMouse();
                        updateRulerStats();
                        refreshVideoLabel();
                    }
                } else if (eventType == QEvent::MouseMove && (me->buttons() & Qt::LeftButton)) {
                QPointF pos = getImageCoords(me->position());
                if (pos.x() >= 0 && pos.y() >= 0 && m_hasRulerStart) {
                    m_rulerEnd = pos;
                    m_hasRulerEnd = true;
                    updateRulerStats();
                    refreshVideoLabel();
                }
                } else if (eventType == QEvent::MouseButtonRelease && me->button() == Qt::LeftButton) {
                QPointF pos = getImageCoords(me->position());
                if (pos.x() >= 0 && pos.y() >= 0 && m_hasRulerStart) {
                    m_rulerEnd = pos;
                    m_hasRulerEnd = true;
                    updateRulerStats();
                    refreshVideoLabel();
                }
                    if (QWidget::mouseGrabber() == m_videoLabel)
                        m_videoLabel->releaseMouse();
                }

                // A ruler gesture belongs to the measurement tool, not QLabel.
                // Consuming it keeps the full press-drag-release sequence together.
                return true;
            }
        } else if (m_colorPickerActive) {
            auto *me = dynamic_cast<QMouseEvent *>(event);
            if (me && (event->type() == QEvent::MouseMove ||
                       event->type() == QEvent::MouseButtonPress)) {
                QPointF pos = getImageCoords(me->position());
                if (pos.x() >= 0 && pos.y() >= 0)
                    updateColorPicker(pos);
            }
        } else if (event->type() == QEvent::MouseButtonPress ||
                   event->type() == QEvent::MouseMove ||
                   event->type() == QEvent::MouseButtonRelease) {
            auto *me = static_cast<QMouseEvent *>(event);
            if (event->type() == QEvent::MouseButtonPress) {
                if (me->button() == Qt::RightButton && m_cameraPanning) {
                    cancelCameraPan();
                    return true;
                }
                if (me->button() == Qt::LeftButton &&
                    !(me->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
                    m_videoLabel->setFocus();
                    const QPointF pos = getImageCoords(me->position());
                    if (pos.x() >= 0 && pos.y() >= 0) {
                        m_cameraPanning = true;
                        m_cameraPanMoved = false;
                        m_cameraPanSentAny = false;
                        m_cameraPanWarned = false;
                        m_cameraPanHasOrigin = m_hasCncPosition;
                        m_cameraPanOriginXMm = m_currentCncXMm;
                        m_cameraPanOriginYMm = m_currentCncYMm;
                        m_cameraPanLastSentXMm = m_currentCncXMm;
                        m_cameraPanLastSentYMm = m_currentCncYMm;
                        m_cameraPanLastVecX = 0.0;
                        m_cameraPanLastVecY = 0.0;
                        m_cameraPanStart = pos;
                        m_cameraPanCurrent = pos;
                        m_videoLabel->grabMouse();
                        m_cameraPanTimer.start();
                        updateVideoCursor();
                        refreshVideoLabel();
                        return true;
                    }
                }
            } else if (event->type() == QEvent::MouseMove && m_cameraPanning) {
                const QPointF pos = getImageCoords(me->position(), true);
                if (pos.x() >= 0 && pos.y() >= 0) {
                    m_cameraPanCurrent = pos;
                    if (!m_cameraPanMoved &&
                        std::hypot(m_cameraPanCurrent.x() - m_cameraPanStart.x(),
                                   m_cameraPanCurrent.y() - m_cameraPanStart.y()) >= 3.0) {
                        m_cameraPanMoved = true;
                        dispatchCameraPanStep(false);
                    }
                    refreshVideoLabel();
                }
                return true;
            } else if (event->type() == QEvent::MouseButtonRelease &&
                       me->button() == Qt::LeftButton && m_cameraPanning) {
                cancelCameraPan();
                return true;
            }
        }
    } else if (m_mosaicPanel && watched == m_mosaicPanel->displayWidget()) {
        if (event->type() == QEvent::KeyPress) {
            keyPressEvent(static_cast<QKeyEvent *>(event));
            return true;
        } else if (event->type() == QEvent::KeyRelease) {
            keyReleaseEvent(static_cast<QKeyEvent *>(event));
            return true;
        } else if (event->type() == QEvent::FocusOut) {
            clearKeyboardJog();
        } else if (event->type() == QEvent::Leave) {
            clearCursorStatus();
        }
    } else if (watched == m_mosaicTabContainer && event->type() == QEvent::Resize) {
        repositionPipOverlays();
    } else if (m_centerTabs && watched == m_centerTabs->widget(0) && event->type() == QEvent::Resize) {
        repositionPipOverlays();
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::changeEvent(QEvent *event)
{
    if (event && (event->type() == QEvent::ActivationChange ||
                  event->type() == QEvent::WindowDeactivate ||
                  event->type() == QEvent::WindowStateChange)) {
        if (!isActiveWindow()) {
            clearKeyboardJog();
            cancelCameraPan();
        }
    }
    QMainWindow::changeEvent(event);
}

bool MainWindow::isTextInputFocused() const
{
    QWidget *fw = QApplication::focusWidget();
    if (!fw) {
        return false;
    }
    return qobject_cast<QLineEdit *>(fw) != nullptr
        || qobject_cast<QPlainTextEdit *>(fw) != nullptr
        || qobject_cast<QTextEdit *>(fw) != nullptr
        || qobject_cast<QAbstractSpinBox *>(fw) != nullptr
        || qobject_cast<QsciScintilla *>(fw) != nullptr
        || qobject_cast<QComboBox *>(fw) != nullptr;
}

static bool isJogKey(int key)
{
    switch (key) {
    case Qt::Key_Left:
    case Qt::Key_Right:
    case Qt::Key_Up:
    case Qt::Key_Down:
    case Qt::Key_PageUp:
    case Qt::Key_PageDown:
    case Qt::Key_A:
    case Qt::Key_D:
    case Qt::Key_W:
    case Qt::Key_S:
    case Qt::Key_E:
    case Qt::Key_Q:
        return true;
    default:
        return false;
    }
}

bool MainWindow::handleJogKeyEvent(QKeyEvent *event, bool pressed)
{
    if (!m_cncControlPanel || !event) {
        return false;
    }

    const int key = event->key();
    if (!isJogKey(key)) {
        return false;
    }

    // Never hijack typing in inputs/editors/console, or Ctrl/Alt shortcuts.
    if (pressed) {
        if (isTextInputFocused()) {
            return false;
        }
        if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
            return false;
        }
        if (m_isScanning || m_cncControlPanel->isAutofocusActive()) {
            return false;
        }
    } else {
        // Always allow releasing a key that was previously captured for jogging.
        if (!m_heldJogKeys.contains(key) && isTextInputFocused()) {
            return false;
        }
    }

    // Discrete single-step mode when Hold-to-Jog is unchecked.
    if (!m_cncControlPanel->isContinuousJogEnabled()) {
        if (!pressed) {
            return false;
        }
        switch (key) {
        case Qt::Key_Left:
        case Qt::Key_A:        m_cncControlPanel->moveLeft();    return true;
        case Qt::Key_Right:
        case Qt::Key_D:        m_cncControlPanel->moveRight();   return true;
        case Qt::Key_Up:
        case Qt::Key_W:        m_cncControlPanel->moveBack();    return true;
        case Qt::Key_Down:
        case Qt::Key_S:        m_cncControlPanel->moveForward(); return true;
        case Qt::Key_PageUp:
        case Qt::Key_E:        m_cncControlPanel->moveUp();      return true;
        case Qt::Key_PageDown:
        case Qt::Key_Q:        m_cncControlPanel->moveDown();    return true;
        default:               return false;
        }
    }

    // Continuous Hold-to-Jog mode: ignore OS key-repeat so only physical
    // press/release edges drive smooth FluidNC $J= + 0x85 motion.
    if (event->isAutoRepeat()) {
        return true;
    }

    m_jogShiftHeld = (event->modifiers() & Qt::ShiftModifier) != 0;
    if (pressed) {
        m_heldJogKeys.insert(key);
#ifdef _WIN32
        if (isPhysicalJogKeyDown(key)) {
            m_physicallyHeldJogKeys.insert(key);
        }
#endif
    } else {
        m_heldJogKeys.remove(key);
        m_physicallyHeldJogKeys.remove(key);
    }
    updateKeyboardJog();
    return true;
}

void MainWindow::updateKeyboardJog()
{
    if (!m_cncControlPanel) {
        return;
    }

    int dx = 0;
    int dy = 0;
    int dz = 0;
    if (m_heldJogKeys.contains(Qt::Key_Right) || m_heldJogKeys.contains(Qt::Key_D)) ++dx;
    if (m_heldJogKeys.contains(Qt::Key_Left)  || m_heldJogKeys.contains(Qt::Key_A)) --dx;
    if (m_heldJogKeys.contains(Qt::Key_Up)    || m_heldJogKeys.contains(Qt::Key_W)) --dy;
    if (m_heldJogKeys.contains(Qt::Key_Down)  || m_heldJogKeys.contains(Qt::Key_S)) ++dy;
    if (m_heldJogKeys.contains(Qt::Key_PageUp)   || m_heldJogKeys.contains(Qt::Key_E)) ++dz;
    if (m_heldJogKeys.contains(Qt::Key_PageDown) || m_heldJogKeys.contains(Qt::Key_Q)) --dz;

    if (dx == 0 && dy == 0 && dz == 0) {
        m_jogWatchdogTimer.stop();
        m_cncControlPanel->stopContinuousJog();
        return;
    }

    if (!m_jogWatchdogTimer.isActive()) {
        m_jogWatchdogTimer.start(80);
    }
    m_cncControlPanel->setContinuousJogVector(dx, dy, dz, m_jogShiftHeld);
}

void MainWindow::clearKeyboardJog()
{
    m_heldJogKeys.clear();
    m_physicallyHeldJogKeys.clear();
    m_jogShiftHeld = false;
    m_jogWatchdogTimer.stop();
    if (m_cncControlPanel) {
        m_cncControlPanel->stopContinuousJog();
    }
}

void MainWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape) {
        if (m_followedTrackId > 0) {
            stopFollowingTrack(QStringLiteral("Stage follow cancelled (Esc)."));
            event->accept();
            return;
        }
        if (m_cameraPanning) {
            cancelCameraPan();
            event->accept();
            return;
        }
        if (!m_heldJogKeys.isEmpty() ||
            (m_cncControlPanel && m_cncControlPanel->isContinuousJogActive())) {
            clearKeyboardJog();
            event->accept();
            return;
        }
    }

    if (event->key() == Qt::Key_Shift && !event->isAutoRepeat() && !m_heldJogKeys.isEmpty()) {
        m_jogShiftHeld = true;
        updateKeyboardJog();
    }

    if (event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) {
        clearKeyboardJog();
        toggleCenterViewTab();
        event->accept();
        return;
    }

    if (event->key() == Qt::Key_R && !isTextInputFocused() &&
        !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
        if (m_mosaicPanel) {
            m_mosaicPanel->clearMosaic();
            m_pendingLiveMosaicFrames.clear();
            m_hasLastLiveMosaicPose = false;
            log("Mosaic cleared.");
        }
        event->accept();
        return;
    }

    if ((event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) &&
        !isTextInputFocused() && m_centerTabs && m_centerTabs->currentWidget() == m_mosaicTabContainer &&
        m_mosaicPanel && m_mosaicPanel->displayWidget()) {
        if (m_mosaicPanel->displayWidget()->deleteActiveWaypoint()) {
            event->accept();
            return;
        }
        if (m_mosaicPanel->displayWidget()->removeActiveSelection()) {
            log("Removed active scan region.");
            event->accept();
            return;
        }
    }

    if (handleJogKeyEvent(event, true)) {
        event->accept();
        return;
    }

    QMainWindow::keyPressEvent(event);
}

void MainWindow::keyReleaseEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Shift && !event->isAutoRepeat()) {
        m_jogShiftHeld = false;
        if (!m_heldJogKeys.isEmpty()) {
            updateKeyboardJog();
        }
    }

    if (handleJogKeyEvent(event, false)) {
        event->accept();
        return;
    }

    QMainWindow::keyReleaseEvent(event);
}

void MainWindow::toggleCenterViewTab()
{
    if (!m_centerTabs || m_centerTabs->count() < 2)
        return;

    int nextIndex = (m_centerTabs->currentIndex() + 1) % 2;
    m_centerTabs->setCurrentIndex(nextIndex);

    if (nextIndex == 0) {
        if (m_videoLabel)
            m_videoLabel->setFocus();
    } else if (m_mosaicPanel && m_mosaicPanel->displayWidget()) {
        m_mosaicPanel->displayWidget()->setFocus();
    }
}

void MainWindow::repositionPipOverlays()
{
    constexpr int margin = 10;

    if (m_videoPipLabel && m_mosaicTabContainer) {
        int x = std::max(margin, m_mosaicTabContainer->width() - m_videoPipLabel->width() - margin);
        m_videoPipLabel->move(x, margin);
        m_videoPipLabel->raise();
    }

    if (m_mosaicPipLabel && m_centerTabs && m_centerTabs->widget(0)) {
        QWidget *videoTabWidget = m_centerTabs->widget(0);
        int x = std::max(margin, videoTabWidget->width() - m_mosaicPipLabel->width() - margin);
        m_mosaicPipLabel->move(x, margin);
        m_mosaicPipLabel->raise();
    }
}

// ---------- Video Display ----------

void MainWindow::refreshVideoLabel()
{
    if (m_currentPixmap.isNull()) return;

    QSize labelSize = m_videoLabel->size();
    const bool needRulerOverlay = (m_rulerActive && m_hasRulerStart);
#if MICROSCOPE_ENABLE_YOLO
    const bool needYoloOverlay = (m_yoloInferenceActive && !m_trackingPausedForJog && !m_latestDetections.empty());
#else
    const bool needYoloOverlay = false;
#endif
    const bool needMotionOverlay = (m_motionTrackActive && !m_trackingPausedForJog &&
                                    (!m_latestMotionTracks.empty() || m_followedTrackId > 0));
    const bool showActivePanEarly = m_cameraPanning &&
        std::hypot(m_cameraPanCurrent.x() - m_cameraPanStart.x(),
                   m_cameraPanCurrent.y() - m_cameraPanStart.y()) >= 3.0;
    const bool showFeedbackPanEarly = !showActivePanEarly && m_cameraPanFeedbackExpireMs > 0 &&
        QDateTime::currentMSecsSinceEpoch() < m_cameraPanFeedbackExpireMs;
    const bool needOverlayCopy = m_illumContourEnabled || needRulerOverlay || needYoloOverlay ||
                                 needMotionOverlay || showActivePanEarly || showFeedbackPanEarly;
    QPixmap display = needOverlayCopy ? m_currentPixmap.copy() : m_currentPixmap;

    // Draw false-color illumination contour overlay first so other overlays stay crisp on top
    if (m_illumContourEnabled) {
        drawIlluminationContourOverlay(display);
    }

    // Draw ruler if active
    if (m_rulerActive && m_hasRulerStart) {
        QPainter painter(&display);
        QPen pen(QColor(0, 255, 255), 2);
        painter.setPen(pen);
        QPointF end = m_hasRulerEnd ? m_rulerEnd : m_rulerStart;
        painter.drawLine(m_rulerStart, end);
        pen.setWidth(4);
        painter.setPen(pen);
        painter.drawPoint(m_rulerStart);
        painter.drawPoint(end);
        painter.end();
    }

#if MICROSCOPE_ENABLE_YOLO
    // Draw YOLO detections if inference is active
    if (m_yoloInferenceActive && !m_trackingPausedForJog && !m_latestDetections.empty()) {
        QPainter painter(&display);
        for (const Detection &det : m_latestDetections) {
            QColor boxColor(0, 255, 0);
            switch (det.classId) {
            case 0: boxColor = QColor(0, 255, 0); break;     // tardigrade
            case 1: boxColor = QColor(255, 220, 0); break;   // tardigrade egg
            case 2: boxColor = QColor(0, 210, 255); break;   // rotifer
            case 3: boxColor = QColor(255, 165, 0); break;   // floc
            default: break;
            }

            // Draw bounding box
            QPen pen(boxColor, 2);
            painter.setPen(pen);
            painter.drawRect(det.x, det.y, det.w, det.h);

            // Draw class label and confidence score
            QFont font = painter.font();
            font.setPointSize(8);
            painter.setFont(font);
            const QString label = !det.className.isEmpty()
                ? QString("%1 %2").arg(det.className).arg(det.conf, 0, 'f', 2)
                : QString::number(det.conf, 'f', 2);
            QRect textRect = painter.fontMetrics().boundingRect(label);
            QColor bgColor = boxColor;
            bgColor.setAlpha(180);
            painter.fillRect(det.x, det.y - textRect.height() - 2, textRect.width() + 4, textRect.height() + 2, bgColor);
            painter.setPen(QColor(0, 0, 0));
            painter.drawText(det.x + 2, det.y - 2, label);
        }
        painter.end();
    }
#endif

    // Draw CV moving-object tracks (with approximate object permanence styling)
    if (m_motionTrackActive && !m_trackingPausedForJog &&
        (!m_latestMotionTracks.empty() || m_followedTrackId > 0)) {
        QPainter painter(&display);
        painter.setRenderHint(QPainter::Antialiasing);

        // When stage-following an object, show the centering deadband target at frame center
        constexpr double kFollowDeadbandPx = 45.0;
        const QPointF frameCenter(display.width() / 2.0, display.height() / 2.0);
        if (m_followedTrackId > 0) {
            painter.setPen(QPen(QColor(0, 229, 255, 130), 1.5, Qt::DashLine));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(frameCenter, kFollowDeadbandPx, kFollowDeadbandPx);
            painter.drawLine(QPointF(frameCenter.x() - 10.0, frameCenter.y()),
                             QPointF(frameCenter.x() + 10.0, frameCenter.y()));
            painter.drawLine(QPointF(frameCenter.x(), frameCenter.y() - 10.0),
                             QPointF(frameCenter.x(), frameCenter.y() + 10.0));
        }

        QFont font = painter.font();
        font.setPointSize(9);
        font.setBold(true);
        painter.setFont(font);

        for (const TrackedObject &tr : m_latestMotionTracks) {
            const bool isFollowed = (tr.id == m_followedTrackId);
            QColor col = isFollowed ? QColor(0, 229, 255) : tr.color;
            if (tr.occluded) {
                col.setAlpha(155);
            }

            // Movement trail
            if (m_motionShowTrails && tr.trail.size() >= 2) {
                QColor trailCol = col;
                trailCol.setAlpha(tr.occluded ? 100 : 175);
                painter.setPen(QPen(trailCol, isFollowed ? 2.2 : 1.8));
                for (size_t i = 1; i < tr.trail.size(); ++i) {
                    painter.drawLine(tr.trail[i - 1], tr.trail[i]);
                }
            }

            // Tether line from followed object to frame center when outside deadband
            if (isFollowed) {
                const double err = std::hypot(tr.position.x() - frameCenter.x(),
                                              tr.position.y() - frameCenter.y());
                if (err > kFollowDeadbandPx) {
                    painter.setPen(QPen(QColor(0, 229, 255, 150), 1.5, Qt::DotLine));
                    painter.drawLine(tr.position, frameCenter);
                }
            }

            // Bounding box: solid when actively detected, dashed when held by permanence
            painter.setPen(QPen(col, isFollowed ? 3.0 : 2.0, tr.occluded ? Qt::DashLine : Qt::SolidLine));
            painter.setBrush(Qt::NoBrush);
            painter.drawRect(tr.bbox);

            // Centroid dot + velocity vector
            painter.setBrush(col);
            painter.drawEllipse(tr.position, isFollowed ? 4.0 : 3.0, isFollowed ? 4.0 : 3.0);
            const double speed = std::hypot(tr.velocity.x(), tr.velocity.y());
            if (speed > 1.0) {
                const QPointF tip(tr.position.x() + tr.velocity.x() * 4.0,
                                  tr.position.y() + tr.velocity.y() * 4.0);
                painter.setPen(QPen(col, 1.6));
                painter.drawLine(tr.position, tip);
            }

            // Track ID pill
            QString label = isFollowed
                ? QString("#%1 [FOLLOW]").arg(tr.id)
                : QString("#%1").arg(tr.id);
            if (tr.occluded) {
                label += QString(" (est %1)").arg(tr.missedFrames);
            }
            const QRect textRect = painter.fontMetrics().boundingRect(label);
            const double lx = std::clamp(tr.bbox.left(), 2.0,
                                         std::max(2.0, display.width() - textRect.width() - 8.0));
            const double ly = (tr.bbox.top() - textRect.height() - 6.0 >= 2.0)
                ? (tr.bbox.top() - textRect.height() - 6.0)
                : (tr.bbox.bottom() + 2.0);
            QColor bgCol = col;
            bgCol.setAlpha(tr.occluded ? 150 : 220);
            painter.fillRect(QRectF(lx, ly, textRect.width() + 8.0, textRect.height() + 4.0), bgCol);
            painter.setPen(QColor(0, 0, 0));
            painter.drawText(QPointF(lx + 4.0, ly + textRect.height() + 1.0), label);
        }
        painter.end();
    }

    // Draw active or recent camera drag-to-pan vector overlay
    const bool showActivePan = m_cameraPanning &&
        std::hypot(m_cameraPanCurrent.x() - m_cameraPanStart.x(),
                   m_cameraPanCurrent.y() - m_cameraPanStart.y()) >= 3.0;
    const bool showFeedbackPan = !showActivePan && m_cameraPanFeedbackExpireMs > 0 &&
        QDateTime::currentMSecsSinceEpoch() < m_cameraPanFeedbackExpireMs;
    if (showActivePan || showFeedbackPan) {
        const QPointF p0 = showActivePan ? m_cameraPanStart : m_cameraPanFeedbackStart;
        const QPointF p1 = showActivePan ? m_cameraPanCurrent : m_cameraPanFeedbackEnd;
        const QColor lineColor = showActivePan ? QColor(0, 229, 255, 235) : QColor(0, 229, 255, 175);

        QPainter painter(&display);
        painter.setRenderHint(QPainter::Antialiasing);

        // Anchor dot where the user grabbed the image
        painter.setPen(QPen(lineColor, 2.0));
        painter.setBrush(QColor(0, 229, 255, showActivePan ? 100 : 60));
        painter.drawEllipse(p0, 6.0, 6.0);

        // Drag line
        painter.setPen(QPen(lineColor, 2.0, showActivePan ? Qt::SolidLine : Qt::DashLine));
        painter.drawLine(p0, p1);

        // Arrowhead at p1
        const double vx = p1.x() - p0.x();
        const double vy = p1.y() - p0.y();
        const double len = std::hypot(vx, vy);
        if (len >= 6.0) {
            const double ux = vx / len;
            const double uy = vy / len;
            const double headLen = std::min(16.0, len * 0.4);
            const double headW = headLen * 0.45;
            const QPointF base(p1.x() - ux * headLen, p1.y() - uy * headLen);
            const QPointF left(base.x() - uy * headW, base.y() + ux * headW);
            const QPointF right(base.x() + uy * headW, base.y() - ux * headW);
            painter.setBrush(lineColor);
            painter.setPen(Qt::NoPen);
            painter.drawPolygon(QPolygonF({p1, left, right}));
        }

        // Live pan displacement readout while dragging
        if (showActivePan) {
            QString badge;
            const double scaleX = scanScaleXPxPerMm();
            const double scaleY = scanScaleYPxPerMm();
            if (scaleX > 0.0 && scaleY > 0.0) {
                const double du = -vx;
                const double dv = -vy;
                double stageDu = du;
                double stageDv = dv;
                const int rot = ((m_scanCameraRotationDeg % 360) + 360) % 360;
                if (rot == 90) {
                    stageDu = -dv;
                    stageDv = du;
                } else if (rot == 180) {
                    stageDu = -du;
                    stageDv = -dv;
                } else if (rot == 270) {
                    stageDu = dv;
                    stageDv = -du;
                }
                const double dxMm = stageDu / scaleX;
                const double dyMm = stageDv / scaleY;
                badge = QString("Pan: dX %1%2, dY %3%4 mm")
                            .arg(dxMm >= 0 ? "+" : "").arg(dxMm, 0, 'f', 3)
                            .arg(dyMm >= 0 ? "+" : "").arg(dyMm, 0, 'f', 3);
            } else {
                badge = QString("Pan: (%1, %2) px (uncalibrated)")
                            .arg(vx, 0, 'f', 0).arg(vy, 0, 'f', 0);
            }
            QFont font = painter.font();
            font.setPointSize(11);
            font.setBold(true);
            painter.setFont(font);
            const QRect textRect = painter.fontMetrics().boundingRect(badge);
            double bx = p1.x() + 14.0;
            double by = p1.y() - 14.0;
            if (bx + textRect.width() + 12.0 > display.width())
                bx = p1.x() - textRect.width() - 24.0;
            if (by - textRect.height() - 8.0 < 0.0)
                by = p1.y() + textRect.height() + 16.0;
            const QRectF bgRect(bx - 6.0, by - textRect.height() - 4.0,
                                textRect.width() + 12.0, textRect.height() + 8.0);
            painter.setBrush(QColor(12, 18, 28, 200));
            painter.setPen(QPen(lineColor, 1.0));
            painter.drawRoundedRect(bgRect, 4.0, 4.0);
            painter.setPen(QColor(235, 250, 255));
            painter.drawText(QPointF(bx, by - 2.0), badge);
        }

        painter.end();
    }

    m_videoLabel->setPixmap(display.scaled(labelSize, Qt::KeepAspectRatio, Qt::FastTransformation));
    m_lastVideoLabelSize = labelSize;

    if (m_videoPipLabel && m_videoPipLabel->isVisible() && !m_currentPixmap.isNull()) {
        m_videoPipLabel->setPixmap(m_currentPixmap.scaled(m_videoPipLabel->size(), Qt::KeepAspectRatio, Qt::FastTransformation));
    }
}

QPointF MainWindow::getImageCoords(const QPointF &mousePos, bool clamp)
{
    if (m_currentPixmap.isNull()) return {-1, -1};

    double lblW = m_videoLabel->width();
    double lblH = m_videoLabel->height();
    double imgW = m_currentPixmap.width();
    double imgH = m_currentPixmap.height();
    if (imgW == 0 || imgH == 0) return {-1, -1};

    double scaleW = lblW / imgW;
    double scaleH = lblH / imgH;
    double scale = std::min(scaleW, scaleH);
    double drawnW = imgW * scale;
    double drawnH = imgH * scale;
    double offX = (lblW - drawnW) / 2.0;
    double offY = (lblH - drawnH) / 2.0;

    double mx = mousePos.x();
    double my = mousePos.y();
    if (clamp) {
        mx = std::clamp(mx, offX, offX + drawnW);
        my = std::clamp(my, offY, offY + drawnH);
    } else if (mx < offX || mx > offX + drawnW || my < offY || my > offY + drawnH) {
        return {-1, -1};
    }

    return {(mx - offX) / scale, (my - offY) / scale};
}

void MainWindow::updateVideoCursor()
{
    if (!m_videoLabel)
        return;
    if (m_rulerActive || m_colorPickerActive) {
        m_videoLabel->setCursor(Qt::CrossCursor);
    } else if (m_cameraPanning) {
        m_videoLabel->setCursor(Qt::ClosedHandCursor);
    } else {
        m_videoLabel->setCursor(Qt::OpenHandCursor);
    }
}

void MainWindow::cancelCameraPan()
{
    if (!m_cameraPanning)
        return;
    const bool hadSent = m_cameraPanSentAny;
    m_cameraPanTimer.stop();
    m_cameraPanning = false;
    m_cameraPanMoved = false;
    m_cameraPanSentAny = false;
    if (QWidget::mouseGrabber() == m_videoLabel) {
        m_videoLabel->releaseMouse();
    }
    if (hadSent && m_cncControlPanel) {
        m_cncControlPanel->cancelLivePan();
    }
    updateVideoCursor();
    refreshVideoLabel();
}

void MainWindow::clearCursorStatus()
{
    if (m_cursorCoordsLabel) {
        m_cursorCoordsLabel->setText(QStringLiteral("Cursor: --"));
    }
}

void MainWindow::updateCameraCursorStatus(const QPointF &imagePos)
{
    if (!m_cursorCoordsLabel || m_currentPixmap.isNull())
        return;

    const double scaleX = scanScaleXPxPerMm();
    const double scaleY = scanScaleYPxPerMm();
    const int px = static_cast<int>(std::lround(imagePos.x()));
    const int py = static_cast<int>(std::lround(imagePos.y()));

    if (scaleX <= 0.0 || scaleY <= 0.0) {
        m_cursorCoordsLabel->setText(QString("Camera: (%1, %2) px | uncalibrated").arg(px).arg(py));
        return;
    }

    const double du = imagePos.x() - (m_currentPixmap.width() / 2.0);
    const double dv = imagePos.y() - (m_currentPixmap.height() / 2.0);
    double stageDu = du;
    double stageDv = dv;
    const int rot = ((m_scanCameraRotationDeg % 360) + 360) % 360;
    if (rot == 90) {
        stageDu = -dv;
        stageDv = du;
    } else if (rot == 180) {
        stageDu = -du;
        stageDv = -dv;
    } else if (rot == 270) {
        stageDu = dv;
        stageDv = -du;
    }

    const double dxMm = stageDu / scaleX;
    const double dyMm = stageDv / scaleY;
    if (m_hasCncPosition) {
        const double worldX = m_currentCncXMm + dxMm;
        const double worldY = m_currentCncYMm + dyMm;
        m_cursorCoordsLabel->setText(
            QString("Camera: (%1, %2) px | (%3, %4) mm")
                .arg(px)
                .arg(py)
                .arg(worldX, 0, 'f', 3)
                .arg(worldY, 0, 'f', 3));
    } else {
        m_cursorCoordsLabel->setText(
            QString("Camera: (%1, %2) px | (%3%4, %5%6) mm")
                .arg(px)
                .arg(py)
                .arg(dxMm >= 0 ? "+" : "")
                .arg(dxMm, 0, 'f', 3)
                .arg(dyMm >= 0 ? "+" : "")
                .arg(dyMm, 0, 'f', 3));
    }
}

void MainWindow::updateMosaicCursorStatus(double imgX, double imgY, double mmX, double mmY, bool inBounds)
{
    if (!m_cursorCoordsLabel)
        return;
    if (!inBounds) {
        clearCursorStatus();
        return;
    }
    m_cursorCoordsLabel->setText(
        QString("Mosaic: (%1, %2) px | (%3, %4) mm")
            .arg(static_cast<int>(std::lround(imgX)))
            .arg(static_cast<int>(std::lround(imgY)))
            .arg(mmX, 0, 'f', 2)
            .arg(mmY, 0, 'f', 2));
}

void MainWindow::dispatchCameraPanStep(bool forceFinal)
{
    if (!m_cncControlPanel || m_currentPixmap.isNull())
        return;

    if (m_isScanning) {
        if (!m_cameraPanWarned) {
            m_cameraPanWarned = true;
            log("Camera Pan ignored: a mosaic scan is in progress.");
        }
        return;
    }
    if (m_cncControlPanel->isAutofocusActive()) {
        if (!m_cameraPanWarned) {
            m_cameraPanWarned = true;
            log("Camera Pan ignored: autofocus is running.");
        }
        return;
    }

    const double scaleX = scanScaleXPxPerMm();
    const double scaleY = scanScaleYPxPerMm();
    if (scaleX <= 0.0 || scaleY <= 0.0) {
        if (!m_cameraPanWarned) {
            m_cameraPanWarned = true;
            const QString msg = QStringLiteral("Camera Pan requires ruler calibration first.");
            log(msg);
            statusBar()->showMessage(msg, 4000);
        }
        return;
    }

    if (!m_cncControlPanel->isStageConnected() || !m_cncControlPanel->hasControllerStatus()) {
        if (!m_cameraPanWarned) {
            m_cameraPanWarned = true;
            const QString msg = QStringLiteral("Camera Pan: CNC stage is not connected.");
            log(msg);
            statusBar()->showMessage(msg, 4000);
        }
        return;
    }

    if (!m_cameraPanHasOrigin) {
        if (!m_hasCncPosition) {
            if (!m_cameraPanWarned) {
                m_cameraPanWarned = true;
                const QString msg = QStringLiteral("Camera Pan: waiting for stage position.");
                log(msg);
                statusBar()->showMessage(msg, 4000);
            }
            return;
        }
        m_cameraPanHasOrigin = true;
        m_cameraPanOriginXMm = m_currentCncXMm;
        m_cameraPanOriginYMm = m_currentCncYMm;
        m_cameraPanLastSentXMm = m_currentCncXMm;
        m_cameraPanLastSentYMm = m_currentCncYMm;
    }

    // Real-time grab-and-drag panning: compute absolute target stage position from
    // the press-time stage origin + total drag offset.  Using an absolute target
    // eliminates feedback/overshoot as the live image shifts under the cursor.
    const double dragDu = m_cameraPanCurrent.x() - m_cameraPanStart.x();
    const double dragDv = m_cameraPanCurrent.y() - m_cameraPanStart.y();
    const double du = -dragDu;
    const double dv = -dragDv;

    double stageDu = du;
    double stageDv = dv;
    const int rot = ((m_scanCameraRotationDeg % 360) + 360) % 360;
    if (rot == 90) {
        stageDu = -dv;
        stageDv = du;
    } else if (rot == 180) {
        stageDu = -du;
        stageDv = -dv;
    } else if (rot == 270) {
        stageDu = dv;
        stageDv = -du;
    }

    double targetX = m_cameraPanOriginXMm + stageDu / scaleX;
    double targetY = m_cameraPanOriginYMm + stageDv / scaleY;

    constexpr double kSoftLimitMarginMm = 0.5;
    const double stageW = m_stageSettings.value("stage_width_mm").toDouble();
    const double stageH = m_stageSettings.value("stage_height_mm").toDouble();
    if (stageW > 2.0 * kSoftLimitMarginMm &&
        m_cameraPanOriginXMm >= -1.0 && m_cameraPanOriginXMm <= stageW + 1.0) {
        targetX = std::clamp(targetX, kSoftLimitMarginMm, stageW - kSoftLimitMarginMm);
    }
    if (stageH > 2.0 * kSoftLimitMarginMm &&
        m_cameraPanOriginYMm >= -1.0 && m_cameraPanOriginYMm <= stageH + 1.0) {
        targetY = std::clamp(targetY, kSoftLimitMarginMm, stageH - kSoftLimitMarginMm);
    }

    const double stepX = targetX - m_cameraPanLastSentXMm;
    const double stepY = targetY - m_cameraPanLastSentYMm;
    const double stepDist = std::hypot(stepX, stepY);
    const double minStepMm = forceFinal ? 0.001 : 0.005;
    if (stepDist < minStepMm) {
        return;
    }

    // If the user sharply reversed drag direction while the stage is still
    // travelling toward an earlier target, issue 0x85 before redirecting so the
    // reversal feels instant instead of finishing the old move first.
    bool cancelFirst = false;
    if (m_cameraPanSentAny) {
        const double lagDist = std::hypot(m_cameraPanLastSentXMm - m_currentCncXMm,
                                          m_cameraPanLastSentYMm - m_currentCncYMm);
        const double dot = stepX * m_cameraPanLastVecX + stepY * m_cameraPanLastVecY;
        if (lagDist > 0.05 && dot < 0.0 && stepDist > 0.02) {
            cancelFirst = true;
        }
    }

    m_heldJogKeys.clear();
    m_physicallyHeldJogKeys.clear();
    m_jogShiftHeld = false;
    m_jogWatchdogTimer.stop();

    const int feedrate = m_cncControlPanel->feedrate();
    m_cncControlPanel->sendLivePanTargetXy(targetX, targetY, feedrate, cancelFirst);

    m_cameraPanLastSentXMm = targetX;
    m_cameraPanLastSentYMm = targetY;
    m_cameraPanLastVecX = stepX;
    m_cameraPanLastVecY = stepY;
    m_cameraPanSentAny = true;
}

// ---------- Camera ----------

void MainWindow::onStartClicked()
{
    syncCameraConnectionFromUi();
    if (m_camera->open()) {
        if (m_camera->start()) {
            m_framesReceivedCount = 0;
            m_framesWrittenToMosaicCount = 0;
            updateFrameStatsLabel();

            m_isCameraRunning = true;
            m_actionStartCamera->setEnabled(false);
            m_actionStopCamera->setEnabled(true);
            m_actionRecord->setEnabled(true);
            m_actionSnapshot->setEnabled(true);
            if (m_btnRecord) m_btnRecord->setEnabled(true);
            if (m_btnSnapshot) m_btnSnapshot->setEnabled(true);
            m_controlsGroup->setEnabled(true);
            m_triggerGroup->setEnabled(true);
            m_strobeGroup->setEnabled(true);
            m_videoLabel->setText("Starting stream...");
            applyCameraSettings();
            syncUi();
            m_paramPollTimer.start(200);
            updateCameraConnectionStatusLabel();
            if (m_camera->isRemoteMode()) {
                log(QString("Remote camera started (%1:%2).")
                        .arg(m_camera->remoteHost())
                        .arg(m_camera->remotePort()));
            } else {
                log("Camera started.");
            }
        }
    } else {
        updateCameraConnectionStatusLabel();
    }
}

void MainWindow::onStopClicked()
{
    m_paramPollTimer.stop();
    m_isCameraRunning = false;
    stopScanRecording(false);
    if (m_videoThread->isRunning() || (m_camera && m_camera->isRemoteRecording()))
        onRecordClicked();

    m_camera->stop();
    m_camera->close();

    m_actionStartCamera->setEnabled(true);
    m_actionStopCamera->setEnabled(false);
    m_actionRecord->setEnabled(false);
    m_actionSnapshot->setEnabled(false);
    if (m_btnRecord) m_btnRecord->setEnabled(false);
    if (m_btnSnapshot) m_btnSnapshot->setEnabled(false);
    m_controlsGroup->setEnabled(false);
    m_triggerGroup->setEnabled(false);
    m_triggerParamsGroup->setEnabled(false);
    m_extTriggerGroup->setEnabled(false);
    m_strobeGroup->setEnabled(false);

    m_videoLabel->clear();
    m_videoLabel->setText("Camera Stopped");
    m_currentFps = 0.0;
    m_serverFps = 0.0;
    refreshFpsLabel();
    updateFrameStatsLabel();
    updateCameraConnectionStatusLabel();
    log("Camera stopped.");
}

void MainWindow::onRecordClicked()
{
    const bool remoteRecActive = m_camera && m_camera->isRemoteMode() && m_camera->isRemoteRecording();
    if (!m_videoThread->isRunning() && !remoteRecActive) {
        m_remoteRecordingTarget = m_camera && m_camera->isRemoteMode() &&
                                  m_chkRemoteRecordOnServer && m_chkRemoteRecordOnServer->isChecked();
        m_recordingRequested = true;
        log("Recording requested...");
    } else {
        if (remoteRecActive) {
            m_camera->stopRemoteRecording();
            log("Remote server recording stopped.");
        }
        if (m_videoThread->isRunning()) {
            m_videoThread->stopRecording();
            log("Recording stopped.");
        }
        m_actionRecord->setText("Record");
        if (m_btnRecord) m_btnRecord->setText("Record");
    }
}

void MainWindow::onSnapshotClicked()
{
    if (!m_currentImage.isNull()) {
        QDir snapDir("snapshots");
        snapDir.mkpath(".");
        QString filename = snapDir.filePath(
            QString("snapshot_%1.png").arg(QDateTime::currentSecsSinceEpoch()));
        m_currentImage.save(filename);
        log(QString("Snapshot saved: %1").arg(QFileInfo(filename).fileName()));
    }
}

void MainWindow::onHomeAndRunClicked()
{
    if (!m_cncControlPanel) return;
    int feedrate = m_cncControlPanel->feedrate();
    m_cncControlPanel->sendCommand("$H");
    m_cncControlPanel->sendCommand("G90");
    m_cncControlPanel->sendCommand(QString("G1 X0 Y0 F%1").arg(feedrate));
    m_cncControlPanel->sendCommand(QString("G1 X100 Y0 F%1").arg(feedrate));
    m_cncControlPanel->sendCommand("G4 P0");
    log("Executing Home and Run.");
}

// ---------- MCP bridge ----------

std::string MainWindow::mcpStatusJson() const
{
    QJsonObject result;
    // Report the camera's actual state rather than the GUI's own start/stop flag.
    // In remote mode this is the state the server last reported, so a camera started
    // or stopped by an MCP client shows up here.
    result["camera_running"] = m_camera && m_camera->isRunning();
    result["camera_connected"] = m_camera && m_camera->isConnected();
    result["camera_mode"] = (m_camera && m_camera->isRemoteMode()) ? "remote" : "local";
    if (m_camera && m_camera->isRemoteMode()) {
        result["remote_camera_host"] = m_camera->remoteHost();
        result["remote_camera_port"] = static_cast<int>(m_camera->remotePort());
        result["remote_jpeg_quality"] = m_camera->remoteJpegQuality();
    }
    const bool localRec = m_videoThread && m_videoThread->isRunning();
    const bool remoteRec = m_camera && m_camera->isRemoteRecording();
    result["recording"] = localRec || remoteRec;
    result["remote_recording"] = remoteRec;
    result["recording_requested"] = m_recordingRequested;
    result["scanning"] = m_isScanning;
    result["scan_saving"] = (m_pendingScanFinalizers.load() > 0);
#if MICROSCOPE_ENABLE_YOLO
    result["yolo_available"] = true;
    result["yolo_inference"] = m_yoloInferenceActive;
#else
    result["yolo_available"] = false;
    result["yolo_inference"] = false;
#endif
    result["frames_received"] = static_cast<qint64>(m_framesReceivedCount);
    result["frames_written_to_mosaic"] = static_cast<qint64>(m_framesWrittenToMosaicCount);
    result["fps"] = m_currentFps;
    if (m_camera && m_camera->isRemoteMode()) {
        result["server_fps"] = m_serverFps;
    }
    result["stage_mode"] = (m_cncControlPanel && m_cncControlPanel->isRemoteMode()) ? "remote" : "local";
    result["stage_connected"] = (m_cncControlPanel && m_cncControlPanel->isStageConnected());
    if (m_cncControlPanel) {
        result["stage_port"] = m_cncControlPanel->currentPortName();
    }
    result["cnc_state"] = m_cncState;
    if (m_cncControlPanel) {
        result["autofocus_active"] = m_cncControlPanel->isAutofocusActive();
        result["focus_score"] = m_cncControlPanel->lastFocusScore();
    }
    result["stage_position_mm"] = QJsonObject{
        {"x", m_currentCncXMm}, {"y", m_currentCncYMm}, {"z", m_currentCncZMm}
    };
    return mcpJsonResult(true, "Microscope status retrieved.", result);
}

std::string MainWindow::mcpStartCameraJson()
{
    if (!m_isCameraRunning)
        onStartClicked();
    return mcpJsonResult(m_isCameraRunning,
                         m_isCameraRunning ? "Camera is running." : "Camera could not be started.");
}

std::string MainWindow::mcpStopCameraJson()
{
    if (m_isCameraRunning)
        onStopClicked();
    return mcpJsonResult(true, "Camera is stopped.");
}

std::string MainWindow::mcpSnapshotJson()
{
    if (m_currentImage.isNull())
        return mcpJsonResult(false, "No camera frame is available. Start the camera and wait for a frame.");

    QDir snapDir("snapshots");
    snapDir.mkpath(".");
    const QString filename = snapDir.filePath(
        QString("snapshot_%1.png").arg(QDateTime::currentMSecsSinceEpoch()));
    if (!m_currentImage.save(filename))
        return mcpJsonResult(false, "Could not save the snapshot.");
    log(QString("MCP snapshot saved: %1").arg(QFileInfo(filename).fileName()));
    return mcpJsonResult(true, "Snapshot saved.", QJsonObject{{"path", QFileInfo(filename).absoluteFilePath()}});
}

std::string MainWindow::mcpSetRecordingJson(bool enabled)
{
    if (!m_isCameraRunning)
        return mcpJsonResult(false, "Start the camera before changing recording.");

    const bool active = (m_videoThread && m_videoThread->isRunning()) ||
                        (m_camera && m_camera->isRemoteRecording());
    if (enabled && !active && !m_recordingRequested) {
        onRecordClicked();
    } else if (!enabled && (active || m_recordingRequested)) {
        if (active)
            onRecordClicked();
        else
            m_recordingRequested = false;
    }
    return mcpJsonResult(true, enabled ? "Recording requested." : "Recording stopped.");
}

std::string MainWindow::mcpSetExposureJson(double milliseconds)
{
    if (milliseconds < kMinimumExposureMs || milliseconds > 10000.0)
        return mcpJsonResult(false, "Exposure must be between 0.001 and 10000 milliseconds.");
    m_spinExposureTime->setValue(milliseconds);
    return mcpJsonResult(true, "Exposure updated.", QJsonObject{{"exposure_ms", milliseconds}});
}

std::string MainWindow::mcpSetGainJson(int gain)
{
    if (gain < m_spinGain->minimum() || gain > m_spinGain->maximum())
        return mcpJsonResult(false, QString("Gain must be between %1 and %2.")
                                     .arg(m_spinGain->minimum()).arg(m_spinGain->maximum()));
    m_spinGain->setValue(gain);
    return mcpJsonResult(true, "Gain updated.", QJsonObject{{"gain", gain}});
}

std::string MainWindow::mcpSetAutoExposureJson(bool enabled)
{
    m_chkAutoExposure->setChecked(enabled);
    return mcpJsonResult(true, enabled ? "Auto exposure enabled." : "Auto exposure disabled.");
}

std::string MainWindow::mcpSetYoloJson(bool enabled)
{
#if MICROSCOPE_ENABLE_YOLO
    if (m_chkYoloInference)
        m_chkYoloInference->setChecked(enabled);
    else
        onYoloToggled(enabled);
    return mcpJsonResult(m_yoloInferenceActive == enabled,
                         enabled ? "YOLO inference enabled." : "YOLO inference disabled.");
#else
    if (!enabled) {
        return mcpJsonResult(true, "YOLO inference is disabled (not compiled in).");
    }
    return mcpJsonResult(false, "YOLO/TensorRT (nvinfer) support is not compiled in on this platform.");
#endif
}

std::string MainWindow::mcpMoveStageJson(double xMm, double yMm, int feedrate)
{
    if (!m_cncControlPanel)
        return mcpJsonResult(false, "The CNC stage controller is unavailable.");
    if (!std::isfinite(xMm) || !std::isfinite(yMm) || feedrate < 1 || feedrate > 5000)
        return mcpJsonResult(false, "Stage coordinates must be finite and feedrate must be 1 to 5000 mm/min.");
    if (!m_cncControlPanel->isStageConnected()) {
        m_cncControlPanel->connectStage();
    }
    m_cncControlPanel->sendCommand("G90");
    m_cncControlPanel->sendCommand(QString("G1 X%1 Y%2 F%3")
                                       .arg(xMm, 0, 'f', 3).arg(yMm, 0, 'f', 3).arg(feedrate));
    log(QString("MCP stage move requested: X%1 Y%2 F%3").arg(xMm).arg(yMm).arg(feedrate));
    return mcpJsonResult(true, "Stage move queued.",
                         QJsonObject{{"target_mm", QJsonObject{{"x", xMm}, {"y", yMm}}},
                                     {"feedrate_mm_min", feedrate}});
}

std::string MainWindow::mcpEmergencyStopStageJson()
{
    if (!m_cncControlPanel)
        return mcpJsonResult(false, "The CNC stage controller is unavailable.");
    m_cncControlPanel->sendCommand("!");
    m_cncControlPanel->stop();
    log("MCP emergency stop requested.");
    return mcpJsonResult(true, "Stage stop requested.");
}

std::string MainWindow::mcpStartScanJson(double xMin, double yMin, double xMax, double yMax,
                                         std::optional<int> feedrate, std::optional<bool> serpentine,
                                         std::optional<bool> homeX, std::optional<bool> homeY)
{
    if (m_isScanning)
        return mcpJsonResult(false, "A scan is already in progress.");
    if (!m_cncControlPanel)
        return mcpJsonResult(false, "The CNC stage controller is unavailable.");
    // Remote mode connects the stage lazily, so ask for the link the same way an
    // MCP stage move does before insisting that it exists.
    if (!m_cncControlPanel->isStageConnected())
        m_cncControlPanel->connectStage();
    if (!m_cncControlPanel->isStageConnected())
        return mcpJsonResult(false, "The stage is not connected. Connect it in the Stage Control panel first.");
    if (m_rulerCalibration <= 0)
        return mcpJsonResult(false, "Scan Error: Ruler not calibrated.");
    if (m_currentPixmap.isNull())
        return mcpJsonResult(false, "Scan Error: No camera image. Start the camera and wait for a frame.");
    if (!std::isfinite(xMin) || !std::isfinite(yMin) || !std::isfinite(xMax) || !std::isfinite(yMax))
        return mcpJsonResult(false, "Scan bounds must be finite stage coordinates.");
    if (xMax <= xMin || yMax <= yMin)
        return mcpJsonResult(false, "Scan region needs x_max > x_min and y_max > y_min.");

    const int scanFeedrate = feedrate.value_or(m_scanPanel ? m_scanPanel->scanFeedrate() : 100);
    if (scanFeedrate < 1 || scanFeedrate > 3000)
        return mcpJsonResult(false, "Scan feedrate must be between 1 and 3000 mm/min.");

    const double stageW = m_stageSettings.value("stage_width_mm").toDouble();
    const double stageH = m_stageSettings.value("stage_height_mm").toDouble();
    if (stageW > 0 && stageH > 0 && (xMin < 0 || yMin < 0 || xMax > stageW || yMax > stageH))
        return mcpJsonResult(false, QString("Scan region must stay inside the %1 x %2 mm stage area.")
                                        .arg(stageW).arg(stageH));

    const bool useSerpentine = serpentine.value_or(m_scanPanel ? m_scanPanel->scanSerpentine() : false);
    const bool useHomeX = homeX.value_or(m_scanPanel ? m_scanPanel->scanHomeX() : false);
    const bool useHomeY = homeY.value_or(m_scanPanel ? m_scanPanel->scanHomeY() : false);

    const QVector<QRectF> areas{QRectF(xMin, yMin, xMax - xMin, yMax - yMin)};
    if (m_mosaicPanel)
        m_mosaicPanel->setScanSelectionsMm(areas);
    if (m_scanPanel)
        m_scanPanel->updateScanAreas(areas);

    log(QString("MCP scan requested: X%1-%2 Y%3-%4 F%5")
            .arg(xMin).arg(xMax).arg(yMin).arg(yMax).arg(scanFeedrate));
    const bool useHomeXAtStart = m_scanPanel ? m_scanPanel->scanHomeXAtStart() : false;
    const bool useHomeYAtStart = m_scanPanel ? m_scanPanel->scanHomeYAtStart() : false;
    const bool useScanAlongX = m_scanPanel ? m_scanPanel->scanXRows() : false;
    const int useReturnFeedrate = m_scanPanel ? m_scanPanel->returnFeedrate() : 1500;
    const int useStripOverlapPct = m_scanPanel ? m_scanPanel->stripOverlapPercent() : 30;
    startScan(areas, useHomeX, useHomeY, useSerpentine, scanFeedrate,
              useHomeXAtStart, useHomeYAtStart, useScanAlongX,
              useReturnFeedrate, useStripOverlapPct);
    if (!m_isScanning)
        return mcpJsonResult(false, "The scan could not be started. Check the stage connection and log.");

    return mcpJsonResult(true, "Scan started.",
                         QJsonObject{{"region_mm", QJsonObject{{"x_min", xMin}, {"y_min", yMin},
                                                               {"x_max", xMax}, {"y_max", yMax}}},
                                     {"feedrate_mm_min", scanFeedrate},
                                     {"return_feedrate_mm_min", useReturnFeedrate},
                                     {"strip_overlap_percent", useStripOverlapPct},
                                     {"serpentine", useSerpentine},
                                     {"home_x", useHomeX},
                                     {"home_y", useHomeY},
                                     {"scan_axis", useScanAlongX ? "x_rows" : "y_columns"}});
}

std::string MainWindow::mcpCancelScanJson()
{
    if (!m_isScanning)
        return mcpJsonResult(false, "No scan is in progress.");
    log("MCP scan cancel requested.");
    cancelScan();
    return mcpJsonResult(true, "Scan cancelled.");
}

std::string MainWindow::mcpStartAutofocusJson(double rangeMm, double stepMm)
{
    if (!m_cncControlPanel)
        return mcpJsonResult(false, "Stage control panel is not available.");
    if (m_isScanning)
        return mcpJsonResult(false, "A mosaic scan is in progress; cancel it before focusing.");
    if (!m_cncControlPanel->isStageConnected())
        return mcpJsonResult(false, "The stage is not connected.");
    if (m_cncControlPanel->isAutofocusActive())
        return mcpJsonResult(false, "Autofocus is already running.");
    if (!m_camera || !m_camera->isRunning())
        return mcpJsonResult(false, "The camera is not running, so there is nothing to focus on.");

    log("MCP autofocus requested.");
    if (!m_cncControlPanel->startAutofocus(rangeMm, stepMm))
        return mcpJsonResult(false, "Autofocus could not be started; see the stage log.");
    return mcpJsonResult(true, "Autofocus started.",
                         QJsonObject{
                             {"stage_position_mm", QJsonObject{{"z", m_cncControlPanel->currentZPositionMm()}}}
                         });
}

std::string MainWindow::mcpCancelAutofocusJson()
{
    if (!m_cncControlPanel)
        return mcpJsonResult(false, "Stage control panel is not available.");
    if (!m_cncControlPanel->isAutofocusActive())
        return mcpJsonResult(false, "No autofocus search is running.");
    log("MCP autofocus cancel requested.");
    m_cncControlPanel->cancelAutofocus(QStringLiteral("Autofocus cancelled over MCP."));
    return mcpJsonResult(true, "Autofocus cancelled.");
}

static QJsonObject waypointToJson(const Waypoint &wp)
{
    QJsonObject obj;
    obj["id"] = wp.id;
    obj["name"] = wp.name;
    obj["x_mm"] = wp.xMm;
    obj["y_mm"] = wp.yMm;
    obj["z_mm"] = wp.zMm;
    obj["created_at"] = wp.createdAtIso;
    obj["has_thumbnail"] = !wp.thumbnailFile.isEmpty();
    if (!wp.thumbnailFile.isEmpty())
        obj["thumbnail_file"] = wp.thumbnailFile;
    return obj;
}

std::string MainWindow::mcpListWaypointsJson() const
{
    if (!m_waypointPanel)
        return mcpJsonResult(false, "Waypoints panel is not available.");
    QJsonArray arr;
    for (const Waypoint &wp : m_waypointPanel->waypoints()) {
        arr.append(waypointToJson(wp));
    }
    return mcpJsonResult(true, QString("Found %1 waypoint(s).").arg(arr.size()),
                         QJsonObject{{"count", arr.size()}, {"waypoints", arr}});
}

std::string MainWindow::mcpSaveWaypointJson(const std::string &name)
{
    if (!m_waypointPanel)
        return mcpJsonResult(false, "Waypoints panel is not available.");
    if (!m_hasCncPosition)
        return mcpJsonResult(false, "Cannot save waypoint: no stage position reported yet.");

    const Waypoint wp = m_waypointPanel->addWaypoint(
        QString::fromStdString(name),
        m_currentCncXMm, m_currentCncYMm, m_currentCncZMm,
        m_currentImage);
    log(QString("MCP waypoint saved: '%1' (X=%2, Y=%3, Z=%4 mm)")
            .arg(wp.name)
            .arg(wp.xMm, 0, 'f', 3)
            .arg(wp.yMm, 0, 'f', 3)
            .arg(wp.zMm, 0, 'f', 3));
    return mcpJsonResult(true, QString("Saved waypoint '%1'.").arg(wp.name),
                         QJsonObject{{"waypoint", waypointToJson(wp)}});
}

std::string MainWindow::mcpGotoWaypointJson(const std::string &idOrName, bool includeZ)
{
    if (!m_waypointPanel)
        return mcpJsonResult(false, "Waypoints panel is not available.");
    if (!m_cncControlPanel)
        return mcpJsonResult(false, "The CNC stage controller is unavailable.");
    if (m_isScanning)
        return mcpJsonResult(false, "A mosaic scan is in progress; cancel it before moving to a waypoint.");
    if (m_cncControlPanel->isAutofocusActive())
        return mcpJsonResult(false, "Autofocus is running; wait or cancel it before moving to a waypoint.");

    const Waypoint *wp = m_waypointPanel->findWaypointByIdOrName(QString::fromStdString(idOrName));
    if (!wp)
        return mcpJsonResult(false, QString("Waypoint '%1' not found.").arg(QString::fromStdString(idOrName)));

    if (!std::isfinite(wp->xMm) || !std::isfinite(wp->yMm) || !std::isfinite(wp->zMm))
        return mcpJsonResult(false, "Waypoint coordinates are invalid.");

    const double stageW = m_stageSettings.value("stage_width_mm").toDouble();
    const double stageH = m_stageSettings.value("stage_height_mm").toDouble();
    if (stageW > 0 && stageH > 0 && (wp->xMm < 0 || wp->yMm < 0 || wp->xMm > stageW || wp->yMm > stageH)) {
        return mcpJsonResult(false, QString("Waypoint '%1' is outside the %2 x %3 mm stage area.")
                                        .arg(wp->name).arg(stageW).arg(stageH));
    }

    if (!m_cncControlPanel->isStageConnected())
        m_cncControlPanel->connectStage();
    if (!m_cncControlPanel->isStageConnected())
        return mcpJsonResult(false, "The CNC stage is not connected.");

    const int xyFeed = m_cncControlPanel->feedrate();
    const int zFeed = m_cncControlPanel->zFeedrate();
    m_cncControlPanel->sendCommand("G90");
    m_cncControlPanel->sendCommand(QString("G1 X%1 Y%2 F%3")
                                       .arg(wp->xMm, 0, 'f', 3)
                                       .arg(wp->yMm, 0, 'f', 3)
                                       .arg(xyFeed));
    if (includeZ) {
        m_cncControlPanel->sendCommand(QString("G1 Z%1 F%2")
                                           .arg(wp->zMm, 0, 'f', 3)
                                           .arg(zFeed));
    }

    log(QString("MCP waypoint '%1': Moving to X=%2, Y=%3%4")
            .arg(wp->name)
            .arg(wp->xMm, 0, 'f', 3)
            .arg(wp->yMm, 0, 'f', 3)
            .arg(includeZ ? QString(", Z=%1 mm").arg(wp->zMm, 0, 'f', 3) : QString(" mm (XY only)")));
    return mcpJsonResult(true, QString("Moving to waypoint '%1'.").arg(wp->name),
                         QJsonObject{{"waypoint", waypointToJson(*wp)},
                                     {"include_z", includeZ},
                                     {"xy_feedrate_mm_min", xyFeed},
                                     {"z_feedrate_mm_min", zFeed}});
}

std::string MainWindow::mcpDeleteWaypointJson(const std::string &idOrName)
{
    if (!m_waypointPanel)
        return mcpJsonResult(false, "Waypoints panel is not available.");
    QString removedName;
    if (!m_waypointPanel->removeWaypointByIdOrName(QString::fromStdString(idOrName), &removedName))
        return mcpJsonResult(false, QString("Waypoint '%1' not found.").arg(QString::fromStdString(idOrName)));
    log(QString("MCP waypoint deleted: '%1'").arg(removedName));
    return mcpJsonResult(true, QString("Deleted waypoint '%1'.").arg(removedName));
}

// ---------- Frame pipeline ----------

void MainWindow::updateFrame(QImage image, double frameTimestampSec)
{
    if (image.isNull()) return;

    // Recording start trigger
    if (m_recordingRequested) {
        m_recordingRequested = false;
        double recordFps = m_currentFps > 0.1 ? m_currentFps : 30.0;
        if (m_remoteRecordingTarget && m_camera && m_camera->isRemoteMode()) {
            QString filename = QString("recording_%1.mkv").arg(QDateTime::currentSecsSinceEpoch());
            if (m_camera->startRemoteRecording(image.width(), image.height(), recordFps, filename)) {
                m_actionRecord->setText("Stop Recording");
                if (m_btnRecord) m_btnRecord->setText("Stop Recording");
                log(QString("Remote server recording started: %1").arg(filename));
            } else {
                log("Failed to start remote server recording.");
            }
        } else {
            QDir videoDir(resolveOutputBaseDir());
            videoDir.mkpath(".");
            QString filename = videoDir.filePath(
                QString("recording_%1.mkv").arg(QDateTime::currentSecsSinceEpoch()));
            m_videoThread->startRecording(image.width(), image.height(), recordFps, filename);
            m_actionRecord->setText("Stop Recording");
            if (m_btnRecord) m_btnRecord->setText("Stop Recording");
            log(QString("Recording started: %1").arg(QFileInfo(filename).fileName()));
        }
    }

    m_currentImage = image;
    const bool videoTabVisible = m_centerTabs->currentWidget() == m_videoLabel;
    bool shouldRefreshVideoTab = videoTabVisible;
    if (videoTabVisible && m_isScanning) {
        const double nowVid = monotonicNowSec();
        if (nowVid - m_lastVideoTabScanRefreshSec < 0.033) {
            shouldRefreshVideoTab = false;
        } else {
            m_lastVideoTabScanRefreshSec = nowVid;
        }
    }
    if (shouldRefreshVideoTab || m_currentPixmap.isNull()) {
        m_currentPixmap = QPixmap::fromImage(m_currentImage);
    }
    if (!m_isScanning) {
        updateFocusMetric(image);
    }
    updateHistogram(image);
    if (m_hasHistogramPointer)
        updateHistogramPointer(m_histogramPointer);

    if (isManualJogging()) {
        setTrackingPausedForJog(true);
    } else if (m_trackingPausedForJog && m_cncState == QLatin1String("Idle")) {
        setTrackingPausedForJog(false);
    }

    if (m_motionTrackActive && !m_trackingPausedForJog && !m_isScanning) {
        bool stageMoved = false;
        QPointF stageImageShiftPx(0.0, 0.0);
        if (m_cncState == QLatin1String("Jog") ||
            m_cncState == QLatin1String("Run") ||
            m_cncState == QLatin1String("Home")) {
            stageMoved = true;
        }
        if (m_hasCncPosition && m_motionHasPrevStage) {
            const double stageDxMm = m_currentCncXMm - m_motionPrevStageXMm;
            const double stageDyMm = m_currentCncYMm - m_motionPrevStageYMm;
            if (std::hypot(stageDxMm, stageDyMm) > 0.002) {
                stageMoved = true;
                const double scaleX = scanScaleXPxPerMm();
                const double scaleY = scanScaleYPxPerMm();
                if (scaleX > 0.0 && scaleY > 0.0) {
                    const double stageDu = stageDxMm * scaleX;
                    const double stageDv = stageDyMm * scaleY;
                    const int rot = ((m_scanCameraRotationDeg % 360) + 360) % 360;
                    if (rot == 90) {
                        stageImageShiftPx = QPointF(-stageDv, stageDu);
                    } else if (rot == 180) {
                        stageImageShiftPx = QPointF(stageDu, stageDv);
                    } else if (rot == 270) {
                        stageImageShiftPx = QPointF(stageDv, -stageDu);
                    } else {
                        stageImageShiftPx = QPointF(-stageDu, -stageDv);
                    }
                }
            }
        }
        if (m_hasCncPosition) {
            m_motionPrevStageXMm = m_currentCncXMm;
            m_motionPrevStageYMm = m_currentCncYMm;
            m_motionHasPrevStage = true;
        }
        m_latestMotionTracks = m_motionTracker.processFrame(image, stageMoved, stageImageShiftPx);
        if (m_followedTrackId > 0) {
            updateStageFollowForTracks(image);
        }
        updateMotionTrackingUi(false);
    }

    if (!videoTabVisible && m_videoPipLabel && !m_currentImage.isNull()) {
        const double nowPip = monotonicNowSec();
        const double pipMinInterval = m_isScanning ? 0.066 : 0.033;
        if (nowPip - m_lastVideoPipUpdateTime >= pipMinInterval) {
            m_lastVideoPipUpdateTime = nowPip;
            m_videoPipLabel->setPixmap(QPixmap::fromImage(
                m_currentImage.scaled(m_videoPipLabel->size(), Qt::KeepAspectRatio, Qt::FastTransformation)));
        }
    }
    if (shouldRefreshVideoTab) {
        refreshVideoLabel();
    }

    // Intensity profile
    if (videoTabVisible && m_rulerActive && m_chkShowProfile->isChecked() && m_hasRulerStart) {
        QPointF end = m_hasRulerEnd ? m_rulerEnd : m_rulerStart;
        updateIntensityProfile(m_rulerStart, end, &image);
    }

    const double effectiveLiveLagSec =
        (std::abs(m_scanPoseLagSec) > 1e-6) ? m_scanPoseLagSec : m_autoLivePoseLagSec;
    double poseX = m_currentCncXMm;
    double poseY = m_currentCncYMm;
    interpolatedPoseAt(frameTimestampSec - (m_isScanning ? m_scanPoseLagSec : effectiveLiveLagSec),
                       poseX, poseY);

    const bool shouldUpdateMosaicOverlay =
        m_mosaicPanel &&
        m_cncState != "Home";

    if (m_isScanning && m_scanRecordingActive && m_scanCaptureEnabled) {
        // Defer metadata and composite stitching until a newer CNC pose brackets
        // frameTimestampSec; only draw an overlay-only update when no frame was stitched.
        m_pendingScanFrames.push_back({image, frameTimestampSec, m_scanCaptureSegmentNumber});
        const bool stitched = flushPendingScanFrames(false);
        if (!stitched && shouldUpdateMosaicOverlay) {
            m_mosaicPanel->updateMosaic(image, poseX, poseY, false);
        }
    } else if (shouldUpdateMosaicOverlay) {
        if (m_isScanning) {
            m_mosaicPanel->updateMosaic(image, poseX, poseY, false);
        } else if (m_cncState == QLatin1String("Run") || m_cncState == QLatin1String("Jog")) {
            constexpr std::size_t kMaxPendingLiveFrames = 6;
            while (m_pendingLiveMosaicFrames.size() >= kMaxPendingLiveFrames) {
                m_pendingLiveMosaicFrames.pop_front();
            }
            m_pendingLiveMosaicFrames.push_back({image, frameTimestampSec, 0});
            const bool stitched = flushPendingLiveMosaicFrames(false);
            if (!stitched) {
                // Keep the green live viewport rectangle responsive without double-painting
                // the Mosaic widget when a frame was already stitched above.
                m_mosaicPanel->updateMosaic(image, poseX, poseY, false);
            }
        } else {
            if (!m_pendingLiveMosaicFrames.empty()) {
                flushPendingLiveMosaicFrames(true);
            }
            m_mosaicPanel->updateMosaic(image, poseX, poseY, true);
            m_hasLastLiveMosaicPose = true;
            m_lastLiveMosaicPoseXMm = poseX;
            m_lastLiveMosaicPoseYMm = poseY;
            m_lastMosaicUpdateTime = nowSec();
            ++m_framesWrittenToMosaicCount;
            updateFrameStatsLabel();
            maybeUpdateMosaicPipPreview(false);
        }
    }

#if MICROSCOPE_ENABLE_YOLO
    // YOLO inference (paused while jogging so stale tracks/boxes stay disabled until Idle)
    if (m_yoloInferenceActive && !m_trackingPausedForJog && m_yoloWorker && m_yoloWorker->isRunning()) {
        m_yoloWorker->inferFrame(image, m_yoloConfThreshold);
    }
#endif
}

void MainWindow::updateFocusMetric(const QImage &image)
{
    if (!m_cncControlPanel) {
        return;
    }
    // The Laplacian pass is cheap but not free, and the closed loop only needs a
    // few measurements per second, so both the live readout and the search run at
    // roughly 10 Hz instead of the full camera rate.
    const double now = nowSec();
    if (now - m_lastFocusSampleTime < 0.1) {
        return;
    }
    m_lastFocusSampleTime = now;
    m_cncControlPanel->submitFocusSample(focus::sharpnessScore(image));
}

void MainWindow::updateFrameStatsLabel()
{
    const double nowMono = monotonicNowSec();
    if ((nowMono - m_lastFrameStatsUpdateSec) < 0.10) {
        return;
    }
    m_lastFrameStatsUpdateSec = nowMono;
    if (m_framesReceivedLabel) {
        m_framesReceivedLabel->setText(QString("Camera Frames: %1").arg(m_framesReceivedCount));
    }
    if (m_framesMosaicLabel) {
        m_framesMosaicLabel->setText(QString("Mosaic Frames: %1").arg(m_framesWrittenToMosaicCount));
    }
}

void MainWindow::refreshFpsLabel()
{
    if (!m_fpsLabel)
        return;
    if (m_camera && m_camera->isRemoteMode()) {
        m_fpsLabel->setText(
            QString("FPS: %1 (Client) | %2 (Server)")
                .arg(m_currentFps, 0, 'f', 1)
                .arg(m_serverFps, 0, 'f', 1));
    } else {
        m_fpsLabel->setText(QString("FPS: %1").arg(m_currentFps, 0, 'f', 1));
    }
}

void MainWindow::updateFps(double fps)
{
    m_currentFps = fps;
    refreshFpsLabel();
}

void MainWindow::updateServerFps(double fps)
{
    m_serverFps = fps;
    refreshFpsLabel();
}

void MainWindow::handleError(QString message)
{
    log(QString("Camera Error: %1").arg(message));
    m_videoLabel->setText(QString("Error: %1").arg(message));
    m_actionStartCamera->setEnabled(true);
    m_actionStopCamera->setEnabled(false);
    m_controlsGroup->setEnabled(false);
    m_triggerGroup->setEnabled(false);
    m_triggerParamsGroup->setEnabled(false);
    m_extTriggerGroup->setEnabled(false);
    m_strobeGroup->setEnabled(false);
}

// ---------- Camera settings ----------

void MainWindow::syncUi()
{
    double minExp, maxExp;
    m_camera->getExposureTimeRange(minExp, maxExp);

    // Keep fine-grained controls available even when the SDK reports a coarser
    // preferred step.  The camera returns the actual value after it applies any
    // hardware-specific quantization.
    minExp = kMinimumExposureMs;
    m_spinExposureTime->setDecimals(3);
    m_spinExposureTime->setSingleStep(kExposureSliderStepMs);
    m_spinExposureTime->setRange(minExp, maxExp);
    m_sliderExposure->setRange(
        0, static_cast<int>(std::round((maxExp - minExp) / kExposureSliderStepMs)));

    int minGain, maxGain;
    m_camera->getAnalogGainRange(minGain, maxGain);
    m_spinGain->setRange(minGain, maxGain);
    m_sliderGain->setRange(minGain, maxGain);

    bool isAuto = m_camera->getAutoExposure();
    m_chkAutoExposure->setChecked(isAuto);
    m_spinExposureTime->setEnabled(!isAuto);
    m_sliderExposure->setEnabled(!isAuto);
    m_spinAeTarget->setEnabled(isAuto);
    m_sliderAeTarget->setEnabled(isAuto);

    m_spinAeTarget->setRange(0, 255);
    m_sliderAeTarget->setRange(0, 255);
    int aeTarget = m_camera->getAeTarget();
    m_spinAeTarget->blockSignals(true);
    m_spinAeTarget->setValue(aeTarget);
    m_spinAeTarget->blockSignals(false);
    m_sliderAeTarget->blockSignals(true);
    m_sliderAeTarget->setValue(aeTarget);
    m_sliderAeTarget->blockSignals(false);

    double curExp = m_camera->getExposureTime();
    m_spinExposureTime->blockSignals(true);
    m_spinExposureTime->setValue(curExp);
    m_spinExposureTime->blockSignals(false);
    updateSliderFromTime(curExp, minExp, maxExp);

    int curGain = m_camera->getAnalogGain();
    m_spinGain->blockSignals(true);
    m_spinGain->setValue(curGain);
    m_spinGain->blockSignals(false);
    m_sliderGain->blockSignals(true);
    m_sliderGain->setValue(curGain);
    m_sliderGain->blockSignals(false);

    m_usingHardwareWb = m_camera->supportsHardwareWhiteBalance();
    if (m_usingHardwareWb) {
        if (!m_wbHasSavedSettings) {
            m_wbAuto = m_camera->getAutoWhiteBalance();
            int r = 100, g = 100, b = 100;
            if (m_camera->getRgbGain(r, g, b)) {
                m_wbRedGain = std::clamp(r, 0, 400);
                m_wbGreenGain = std::clamp(g, 0, 400);
                m_wbBlueGain = std::clamp(b, 0, 400);
            }
        }
    }
    rebuildWhiteBalanceLuts();
    syncWhiteBalanceUiFromState();
    updateWhiteBalanceStatusLabel();
}

void MainWindow::updateSliderFromTime(double current, double minVal, double maxVal)
{
    m_sliderExposure->blockSignals(true);
    if (maxVal > minVal)
        m_sliderExposure->setValue(
            static_cast<int>(std::round((current - minVal) / kExposureSliderStepMs)));
    m_sliderExposure->blockSignals(false);
}

void MainWindow::applyCameraSettings()
{
    m_camera->setAutoExposure(m_chkAutoExposure->isChecked());
    m_camera->setExposureTime(m_spinExposureTime->value());
    m_camera->setAnalogGain(m_spinGain->value());

    m_usingHardwareWb = m_camera->supportsHardwareWhiteBalance();
    if (m_usingHardwareWb && m_wbHasSavedSettings) {
        if (m_wbAuto) {
            if (!m_camera->setAutoWhiteBalance(true)) {
                m_usingHardwareWb = false;
            }
        } else {
            if (!m_camera->setRgbGain(m_wbRedGain, m_wbGreenGain, m_wbBlueGain)) {
                m_usingHardwareWb = false;
            }
        }
    }
    rebuildWhiteBalanceLuts();
    updateWhiteBalanceStatusLabel();
}

void MainWindow::pollCameraParams()
{
    // Poll whenever the camera is live, including when only an MCP client has it
    // running, so the panel keeps showing what the hardware is actually doing.
    if (!m_isCameraRunning && !(m_camera && m_camera->isOpen())) return;

    double curExp = m_camera->getExposureTime();
    if (!m_sliderExposure->isSliderDown() && !m_spinExposureTime->hasFocus()) {
        if (std::abs(m_spinExposureTime->value() - curExp) >= kExposureSliderStepMs / 2.0) {
            m_spinExposureTime->blockSignals(true);
            m_spinExposureTime->setValue(curExp);
            m_spinExposureTime->blockSignals(false);
            updateSliderFromTime(curExp, m_spinExposureTime->minimum(), m_spinExposureTime->maximum());
        }
    }

    int curGain = m_camera->getAnalogGain();
    if (!m_sliderGain->isSliderDown() && !m_spinGain->hasFocus()) {
        if (std::abs(m_spinGain->value() - curGain) > 0) {
            m_spinGain->blockSignals(true);
            m_spinGain->setValue(curGain);
            m_spinGain->blockSignals(false);
            m_sliderGain->blockSignals(true);
            m_sliderGain->setValue(curGain);
            m_sliderGain->blockSignals(false);
        }
    }

    // Auto exposure and the AE target are not covered above: if an MCP client flips
    // them, the panel would otherwise keep showing the previous mode.
    bool curAuto = m_camera->getAutoExposure();
    if (m_chkAutoExposure->isChecked() != curAuto) {
        m_chkAutoExposure->blockSignals(true);
        m_chkAutoExposure->setChecked(curAuto);
        m_chkAutoExposure->blockSignals(false);
        m_spinExposureTime->setEnabled(!curAuto);
        m_sliderExposure->setEnabled(!curAuto);
        m_spinAeTarget->setEnabled(curAuto);
        m_sliderAeTarget->setEnabled(curAuto);
    }

    int curAeTarget = m_camera->getAeTarget();
    if (!m_sliderAeTarget->isSliderDown() && !m_spinAeTarget->hasFocus()
        && m_spinAeTarget->value() != curAeTarget) {
        m_spinAeTarget->blockSignals(true);
        m_spinAeTarget->setValue(curAeTarget);
        m_spinAeTarget->blockSignals(false);
        m_sliderAeTarget->blockSignals(true);
        m_sliderAeTarget->setValue(curAeTarget);
        m_sliderAeTarget->blockSignals(false);
    }

    if (m_usingHardwareWb) {
        const bool wbDragging =
            (m_sliderWbRed && m_sliderWbRed->isSliderDown()) ||
            (m_sliderWbGreen && m_sliderWbGreen->isSliderDown()) ||
            (m_sliderWbBlue && m_sliderWbBlue->isSliderDown()) ||
            (m_spinWbRed && m_spinWbRed->hasFocus()) ||
            (m_spinWbGreen && m_spinWbGreen->hasFocus()) ||
            (m_spinWbBlue && m_spinWbBlue->hasFocus());
        if (!wbDragging) {
            int r = m_wbRedGain, g = m_wbGreenGain, b = m_wbBlueGain;
            if (m_camera->getRgbGain(r, g, b)) {
                r = std::clamp(r, 0, 400);
                g = std::clamp(g, 0, 400);
                b = std::clamp(b, 0, 400);
                if (r != m_wbRedGain || g != m_wbGreenGain || b != m_wbBlueGain) {
                    m_wbRedGain = r;
                    m_wbGreenGain = g;
                    m_wbBlueGain = b;
                    syncWhiteBalanceUiFromState();
                }
            }
        }
    }
}

void MainWindow::rebuildWhiteBalanceLuts()
{
    m_wbLutIdentity = (m_wbRedGain == 100 && m_wbGreenGain == 100 && m_wbBlueGain == 100);
    for (int i = 0; i < 256; ++i) {
        m_wbLutR[i] = static_cast<uchar>(std::clamp(static_cast<int>(std::lround(i * m_wbRedGain / 100.0)), 0, 255));
        m_wbLutG[i] = static_cast<uchar>(std::clamp(static_cast<int>(std::lround(i * m_wbGreenGain / 100.0)), 0, 255));
        m_wbLutB[i] = static_cast<uchar>(std::clamp(static_cast<int>(std::lround(i * m_wbBlueGain / 100.0)), 0, 255));
    }
}

void MainWindow::syncWhiteBalanceUiFromState()
{
    if (m_chkAutoWb) {
        QSignalBlocker b(m_chkAutoWb);
        m_chkAutoWb->setChecked(m_wbAuto);
    }
    if (m_spinWbRed) {
        QSignalBlocker b(m_spinWbRed);
        m_spinWbRed->setValue(m_wbRedGain);
    }
    if (m_sliderWbRed) {
        QSignalBlocker b(m_sliderWbRed);
        m_sliderWbRed->setValue(m_wbRedGain);
    }
    if (m_spinWbGreen) {
        QSignalBlocker b(m_spinWbGreen);
        m_spinWbGreen->setValue(m_wbGreenGain);
    }
    if (m_sliderWbGreen) {
        QSignalBlocker b(m_sliderWbGreen);
        m_sliderWbGreen->setValue(m_wbGreenGain);
    }
    if (m_spinWbBlue) {
        QSignalBlocker b(m_spinWbBlue);
        m_spinWbBlue->setValue(m_wbBlueGain);
    }
    if (m_sliderWbBlue) {
        QSignalBlocker b(m_sliderWbBlue);
        m_sliderWbBlue->setValue(m_wbBlueGain);
    }
}

void MainWindow::updateWhiteBalanceStatusLabel()
{
    if (!m_lblWbStatus) {
        return;
    }
    m_lblWbStatus->setText(m_usingHardwareWb
                               ? QStringLiteral("Mode: Hardware ISP")
                               : QStringLiteral("Mode: Software LUT"));
}

void MainWindow::applySoftwareWhiteBalance(QImage &image) const
{
    if (image.isNull() || m_wbLutIdentity || m_usingHardwareWb) {
        return;
    }

    const int w = image.width();
    const int h = image.height();
    const auto fmt = image.format();

    if (fmt == QImage::Format_RGB888) {
        for (int y = 0; y < h; ++y) {
            uchar *row = image.scanLine(y);
            for (int x = 0; x < w; ++x) {
                row[0] = m_wbLutR[row[0]];
                row[1] = m_wbLutG[row[1]];
                row[2] = m_wbLutB[row[2]];
                row += 3;
            }
        }
    } else if (fmt == QImage::Format_BGR888) {
        for (int y = 0; y < h; ++y) {
            uchar *row = image.scanLine(y);
            for (int x = 0; x < w; ++x) {
                row[0] = m_wbLutB[row[0]];
                row[1] = m_wbLutG[row[1]];
                row[2] = m_wbLutR[row[2]];
                row += 3;
            }
        }
    } else if (fmt == QImage::Format_RGB32 || fmt == QImage::Format_ARGB32 || fmt == QImage::Format_ARGB32_Premultiplied) {
        for (int y = 0; y < h; ++y) {
            QRgb *row = reinterpret_cast<QRgb *>(image.scanLine(y));
            for (int x = 0; x < w; ++x) {
                const QRgb px = row[x];
                row[x] = qRgba(m_wbLutR[qRed(px)], m_wbLutG[qGreen(px)], m_wbLutB[qBlue(px)], qAlpha(px));
            }
        }
    } else {
        QImage rgb = image.convertToFormat(QImage::Format_RGB888);
        applySoftwareWhiteBalance(rgb);
        image = std::move(rgb);
    }
}

bool MainWindow::computeAutoWhiteBalanceGains(const QImage &image, int &rOut, int &gOut, int &bOut) const
{
    if (image.isNull()) {
        return false;
    }

    const QImage rgb = (image.format() == QImage::Format_RGB888)
                           ? image
                           : image.convertToFormat(QImage::Format_RGB888);
    const int w = rgb.width();
    const int h = rgb.height();
    if (w <= 0 || h <= 0) {
        return false;
    }

    // Subsample every 4th pixel for speed (<1 ms on 1280x1024).
    const int stride = 4;
    std::array<int, 256> lumHist{};
    int nonClippedCount = 0;
    double allSumR = 0.0, allSumG = 0.0, allSumB = 0.0;
    int allCount = 0;

    for (int y = 0; y < h; y += stride) {
        const uchar *row = rgb.constScanLine(y);
        for (int x = 0; x < w; x += stride) {
            const int r = row[x * 3];
            const int g = row[x * 3 + 1];
            const int b = row[x * 3 + 2];
            if (r > 5 || g > 5 || b > 5) {
                allSumR += r;
                allSumG += g;
                allSumB += b;
                ++allCount;
            }
            if (r < 252 && g < 252 && b < 252 && (r > 8 || g > 8 || b > 8)) {
                const int lum = (r * 77 + g * 150 + b * 29) >> 8;
                ++lumHist[lum];
                ++nonClippedCount;
            }
        }
    }

    double sumR = 0.0, sumG = 0.0, sumB = 0.0;
    int count = 0;

    // Target the brightfield illumination background (70th..98th percentile luminance)
    // so stained or dark specimens in the center don't skew the white reference.
    if (nonClippedCount >= 64) {
        const int lowTarget = static_cast<int>(nonClippedCount * 0.70);
        const int highTarget = static_cast<int>(nonClippedCount * 0.98);
        int accum = 0;
        int lumLo = 0;
        int lumHi = 255;
        bool foundLo = false;
        for (int i = 0; i < 256; ++i) {
            accum += lumHist[i];
            if (!foundLo && accum >= lowTarget) {
                lumLo = i;
                foundLo = true;
            }
            if (accum >= highTarget) {
                lumHi = i;
                break;
            }
        }
        if (lumHi < lumLo) {
            lumHi = lumLo;
        }

        for (int y = 0; y < h; y += stride) {
            const uchar *row = rgb.constScanLine(y);
            for (int x = 0; x < w; x += stride) {
                const int r = row[x * 3];
                const int g = row[x * 3 + 1];
                const int b = row[x * 3 + 2];
                if (r < 252 && g < 252 && b < 252) {
                    const int lum = (r * 77 + g * 150 + b * 29) >> 8;
                    if (lum >= lumLo && lum <= lumHi) {
                        sumR += r;
                        sumG += g;
                        sumB += b;
                        ++count;
                    }
                }
            }
        }
    }

    // Fallback to full-frame Gray-World if almost everything is clipped or dark.
    if (count < 32) {
        if (allCount < 16) {
            return false;
        }
        sumR = allSumR;
        sumG = allSumG;
        sumB = allSumB;
        count = allCount;
    }

    const double meanR = std::max(1.0, sumR / count);
    const double meanG = std::max(1.0, sumG / count);
    const double meanB = std::max(1.0, sumB / count);
    const double target = (meanR + meanG + meanB) / 3.0;

    rOut = std::clamp(static_cast<int>(std::lround(100.0 * target / meanR)), 10, 400);
    gOut = std::clamp(static_cast<int>(std::lround(100.0 * target / meanG)), 10, 400);
    bOut = std::clamp(static_cast<int>(std::lround(100.0 * target / meanB)), 10, 400);
    return true;
}

void MainWindow::refreshWhiteBalancePreview()
{
    if (m_usingHardwareWb || m_lastRawFrame.isNull()) {
        return;
    }
    QImage balanced = m_lastRawFrame;
    applySoftwareWhiteBalance(balanced);
    m_currentImage = balanced;
    m_currentPixmap = QPixmap::fromImage(m_currentImage);
    refreshVideoLabel();
    updateHistogram(m_currentImage);
}

void MainWindow::onAutoWbToggled(bool checked)
{
    m_wbAuto = checked;
    m_wbHasSavedSettings = true;
    m_lastAutoWbTime = 0.0;

    if (m_usingHardwareWb && m_camera && m_camera->isOpen()) {
        if (!m_camera->setAutoWhiteBalance(checked)) {
            m_usingHardwareWb = false;
            updateWhiteBalanceStatusLabel();
        }
    }

    if (!m_usingHardwareWb && checked && !m_lastRawFrame.isNull()) {
        int r = 100, g = 100, b = 100;
        if (computeAutoWhiteBalanceGains(m_lastRawFrame, r, g, b)) {
            m_wbRedGain = r;
            m_wbGreenGain = g;
            m_wbBlueGain = b;
            rebuildWhiteBalanceLuts();
            syncWhiteBalanceUiFromState();
            refreshWhiteBalancePreview();
        }
    }

    log(QString("Auto White Balance: %1 (%2)")
            .arg(checked ? "ON" : "OFF")
            .arg(m_usingHardwareWb ? "Hardware ISP" : "Software LUT"));
}

void MainWindow::onWbOnceClicked()
{
    m_wbAuto = false;
    m_wbHasSavedSettings = true;

    if (m_usingHardwareWb && m_camera && m_camera->isOpen()) {
        if (m_camera->setOnceWhiteBalance()) {
            syncWhiteBalanceUiFromState();
            // CameraSetOnceWB takes effect on the next frame; read back gains shortly after.
            QTimer::singleShot(250, this, [this]() {
                if (!m_camera || !m_usingHardwareWb) return;
                int r = 100, g = 100, b = 100;
                if (m_camera->getRgbGain(r, g, b)) {
                    m_wbRedGain = std::clamp(r, 0, 400);
                    m_wbGreenGain = std::clamp(g, 0, 400);
                    m_wbBlueGain = std::clamp(b, 0, 400);
                    syncWhiteBalanceUiFromState();
                    log(QString("One-Shot White Balance (Hardware ISP): R=%1% G=%2% B=%3%")
                            .arg(m_wbRedGain).arg(m_wbGreenGain).arg(m_wbBlueGain));
                }
            });
            return;
        }
        m_usingHardwareWb = false;
        updateWhiteBalanceStatusLabel();
    }

    if (m_lastRawFrame.isNull()) {
        log("Auto WB (Once): waiting for a camera frame.");
        syncWhiteBalanceUiFromState();
        return;
    }

    int r = 100, g = 100, b = 100;
    if (computeAutoWhiteBalanceGains(m_lastRawFrame, r, g, b)) {
        m_wbRedGain = r;
        m_wbGreenGain = g;
        m_wbBlueGain = b;
        rebuildWhiteBalanceLuts();
        syncWhiteBalanceUiFromState();
        refreshWhiteBalancePreview();
        log(QString("One-Shot White Balance (Software LUT): R=%1% G=%2% B=%3%")
                .arg(m_wbRedGain).arg(m_wbGreenGain).arg(m_wbBlueGain));
    } else {
        log("Auto WB (Once): frame too dark to compute white balance.");
        syncWhiteBalanceUiFromState();
    }
}

void MainWindow::onWbResetClicked()
{
    m_wbAuto = false;
    m_wbHasSavedSettings = true;
    m_wbRedGain = 100;
    m_wbGreenGain = 100;
    m_wbBlueGain = 100;
    rebuildWhiteBalanceLuts();
    syncWhiteBalanceUiFromState();

    if (m_usingHardwareWb && m_camera && m_camera->isOpen()) {
        if (!m_camera->setRgbGain(100, 100, 100)) {
            m_usingHardwareWb = false;
            updateWhiteBalanceStatusLabel();
        }
    }
    refreshWhiteBalancePreview();
    log("White Balance reset to R=100% G=100% B=100%.");
}

void MainWindow::onWbGainSpinChanged()
{
    m_wbAuto = false;
    m_wbHasSavedSettings = true;
    m_wbRedGain = m_spinWbRed ? m_spinWbRed->value() : 100;
    m_wbGreenGain = m_spinWbGreen ? m_spinWbGreen->value() : 100;
    m_wbBlueGain = m_spinWbBlue ? m_spinWbBlue->value() : 100;
    rebuildWhiteBalanceLuts();
    syncWhiteBalanceUiFromState();

    if (m_usingHardwareWb && m_camera && m_camera->isOpen()) {
        if (!m_camera->setRgbGain(m_wbRedGain, m_wbGreenGain, m_wbBlueGain)) {
            m_usingHardwareWb = false;
            updateWhiteBalanceStatusLabel();
        }
    }
    refreshWhiteBalancePreview();
}

void MainWindow::onAutoExposureToggled(bool checked)
{
    if (!m_isCameraRunning) return;
    if (m_camera->setAutoExposure(checked)) {
        m_spinExposureTime->setEnabled(!checked);
        m_sliderExposure->setEnabled(!checked);
        m_spinAeTarget->setEnabled(checked);
        m_sliderAeTarget->setEnabled(checked);
        if (!checked) {
            double curExp = m_camera->getExposureTime();
            m_spinExposureTime->setValue(curExp);
            updateSliderFromTime(curExp, m_spinExposureTime->minimum(), m_spinExposureTime->maximum());
        }
    } else {
        m_chkAutoExposure->setChecked(!checked);
    }
}

void MainWindow::onRoiToggled(bool checked)
{
    if (!m_camera->setRoi(checked))
        m_chkRoi->setChecked(!checked);
}

void MainWindow::onExposureTimeChanged(double value)
{
    if (!m_isCameraRunning) return;
    m_camera->setExposureTime(value);
    double actual = m_camera->getExposureTime();
    m_spinExposureTime->blockSignals(true);
    m_spinExposureTime->setValue(actual);
    m_spinExposureTime->blockSignals(false);
    updateSliderFromTime(actual, m_spinExposureTime->minimum(), m_spinExposureTime->maximum());
}

void MainWindow::onExposureSliderChanged(int value)
{
    double minExp = m_spinExposureTime->minimum();
    double newTime = minExp + value * kExposureSliderStepMs;
    m_spinExposureTime->setValue(newTime);
}

void MainWindow::onGainChanged(int value)
{
    if (!m_isCameraRunning) return;
    m_camera->setAnalogGain(value);
    m_sliderGain->blockSignals(true);
    m_sliderGain->setValue(value);
    m_sliderGain->blockSignals(false);
}

void MainWindow::onGainSliderChanged(int value)
{
    m_spinGain->setValue(value);
}

void MainWindow::onAeTargetChanged(int value)
{
    if (!m_isCameraRunning) return;
    m_camera->setAeTarget(value);
    m_sliderAeTarget->blockSignals(true);
    m_sliderAeTarget->setValue(value);
    m_sliderAeTarget->blockSignals(false);
}

void MainWindow::onAeSliderChanged(int value)
{
    m_spinAeTarget->setValue(value);
}

void MainWindow::onTriggerModeChanged(int id, bool checked)
{
    if (!checked) return;
    if (m_camera->setTriggerMode(id)) {
        m_btnSoftTrigger->setEnabled(id == 1);
        m_triggerParamsGroup->setEnabled(id >= 1);
        m_extTriggerGroup->setEnabled(id == 2);
    } else {
        log(QString("Failed to set trigger mode %1").arg(id));
    }
}

void MainWindow::onSoftTriggerClicked() { m_camera->triggerSoftware(); }
void MainWindow::onTriggerCountChanged(int value) { m_camera->setTriggerCount(value); }
void MainWindow::onTriggerDelayChanged(int value) { m_camera->setTriggerDelay(value); }
void MainWindow::onTriggerIntervalChanged(int value) { m_camera->setTriggerInterval(value); }
void MainWindow::onExtModeChanged(int index) { m_camera->setExternalTriggerSignalType(index); }
void MainWindow::onExtJitterChanged(int value) { m_camera->setExternalTriggerJitterTime(value); }
void MainWindow::onExtShutterChanged(int index) { m_camera->setExternalTriggerShutterMode(index); }

void MainWindow::onStrobeModeChanged(int index)
{
    m_camera->setStrobeMode(index);
    bool isManual = index == 1;
    m_comboStrobePolarity->setEnabled(isManual);
    m_spinStrobeDelay->setEnabled(isManual);
    m_spinStrobeWidth->setEnabled(isManual);
}

void MainWindow::onStrobePolarityChanged(int index) { m_camera->setStrobePolarity(index); }
void MainWindow::onStrobeDelayChanged(int value) { m_camera->setStrobeDelayTime(value); }
void MainWindow::onStrobeWidthChanged(int value) { m_camera->setStrobePulseWidth(value); }

// ---------- Ruler ----------

void MainWindow::onRulerToggled(bool checked)
{
    m_rulerActive = checked;
    if (m_btnRulerToggle && m_btnRulerToggle->isChecked() != checked) {
        QSignalBlocker b(m_btnRulerToggle);
        m_btnRulerToggle->setChecked(checked);
    }
    if (m_actionRuler && m_actionRuler->isChecked() != checked) {
        QSignalBlocker b(m_actionRuler);
        m_actionRuler->setChecked(checked);
    }
    const int imageAnalysisIdx = m_leftTabs ? m_leftTabs->indexOf(ui->imageAnalysisPage) : -1;
    if (checked) {
        cancelCameraPan();
        if (m_leftTabs && imageAnalysisIdx >= 0) {
            m_leftTabs->setTabVisible(imageAnalysisIdx, true);
            m_leftTabs->setCurrentIndex(imageAnalysisIdx);
        }
        if (m_colorPickerActive)
            m_actionColorPicker->setChecked(false);
    } else {
        m_hasRulerStart = false;
        m_hasRulerEnd = false;
        refreshVideoLabel();
        m_intensityChart->hide();
        m_chkShowProfile->setChecked(false);
    }
    updateVideoCursor();
}

void MainWindow::calibrateRuler()
{
    if (!m_hasRulerStart || !m_hasRulerEnd) return;
    QLineF line(m_rulerStart, m_rulerEnd);
    double pxDist = line.length();
    if (pxDist < 1.0) { log("Ruler: Line too short to calibrate."); return; }
    double knownMm = m_editRulerLen->text().toDouble();
    if (knownMm <= 0.0) return;
    m_rulerCalibration = pxDist / knownMm;
    if (m_spinRulerCalib) {
        QSignalBlocker blocker(m_spinRulerCalib);
        m_spinRulerCalib->setValue(m_rulerCalibration);
    }
    log(QString("Ruler Calibrated: %1 px/mm").arg(m_rulerCalibration, 0, 'f', 2));
    updateRulerStats();
    initMosaicPanel(true);
}

void MainWindow::onRulerCalibrationChanged(double value)
{
    m_rulerCalibration = value > 0.0 ? value : 0.0;
    if (m_rulerCalibration <= 0.0) {
        if (!m_hasRulerStart) {
            m_lblRulerPx->setText("0.0 px");
        }
        m_lblRulerMeas->setText("0.00 mm");
        log("Ruler calibration cleared.");
        return;
    }

    const double knownMm = m_editRulerLen ? m_editRulerLen->text().toDouble() : 0.0;
    if (knownMm > 0.0) {
        const double backCalibPx = m_rulerCalibration * knownMm;
        m_lblRulerPx->setText(QString("%1 px").arg(backCalibPx, 0, 'f', 1));
        m_lblRulerMeas->setText(QString("%1 mm").arg(knownMm, 0, 'f', 2));

        // If a ruler line is drawn on the image, adjust its length to match the
        // back-calibrated pixel distance along the same direction.
        if (m_hasRulerStart && m_hasRulerEnd) {
            QLineF line(m_rulerStart, m_rulerEnd);
            if (line.length() >= 1.0) {
                line.setLength(backCalibPx);
                m_rulerEnd = line.p2();
                refreshVideoLabel();
                if (m_chkShowProfile && m_chkShowProfile->isChecked() && !m_currentPixmap.isNull()) {
                    updateIntensityProfile(m_rulerStart, m_rulerEnd);
                }
            }
        }
        log(QString("Ruler calibration set: %1 px/mm (pixel distance: %2 px for %3 mm)")
                .arg(m_rulerCalibration, 0, 'f', 2)
                .arg(backCalibPx, 0, 'f', 1)
                .arg(knownMm, 0, 'f', 2));
    } else {
        updateRulerStats();
        log(QString("Ruler calibration set: %1 px/mm").arg(m_rulerCalibration, 0, 'f', 2));
    }

    initMosaicPanel(true);
}

void MainWindow::autoCalibrateRuler()
{
    if (m_currentImage.isNull()) {
        log("Autoruler: no camera frame is available.");
        m_lblAutorulerResult->setText("Autoruler failed: no camera frame is available.");
        m_lblAutorulerPreview->clear();
        return;
    }

    AutorulerResult result;
    QString error;
    if (!detectAutoruler(m_currentImage, result, error)) {
        log(QString("Autoruler failed: %1.").arg(error));
        m_lblAutorulerResult->setText(QString("Autoruler failed: %1.").arg(error));
        m_lblAutorulerPreview->clear();
        return;
    }

    m_rulerCalibration = result.pixelsPerMm;
    if (m_spinRulerCalib) {
        QSignalBlocker blocker(m_spinRulerCalib);
        m_spinRulerCalib->setValue(m_rulerCalibration);
    }
    m_lblAutorulerResult->setText(
        QString("Rotation applied: %1°  |  Peaks: %2  |  Median spacing: %3 px\n"
                "Calibration: %4 px/mm  (%5 μm/px)")
            .arg(-result.rotationDegrees, 0, 'f', 1)
            .arg(result.tickCount)
            .arg(result.medianTickSpacingPx, 0, 'f', 2)
            .arg(result.pixelsPerMm, 0, 'f', 2)
            .arg(result.micrometersPerPixel, 0, 'f', 4));
    m_lblAutorulerPreview->setPixmap(QPixmap::fromImage(result.annotatedPreview).scaled(
        m_lblAutorulerPreview->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));

    const QString autorulerOutputPath = QDir::current().absoluteFilePath("autoruler.png");
    if (result.annotatedPreview.save(autorulerOutputPath, "PNG")) {
        log(QString("Autoruler result image saved: %1").arg(autorulerOutputPath));
    } else {
        log(QString("Autoruler warning: could not save %1").arg(autorulerOutputPath));
    }
    log(QString("Autoruler calibrated: %1 px/mm (%2 μm/px; %3 ticks; %4 px median spacing; %5° rotation)")
            .arg(result.pixelsPerMm, 0, 'f', 2)
            .arg(result.micrometersPerPixel, 0, 'f', 4)
            .arg(result.tickCount)
            .arg(result.medianTickSpacingPx, 0, 'f', 2)
            .arg(result.rotationDegrees, 0, 'f', 1));
    updateRulerStats();
    initMosaicPanel(true);
}

void MainWindow::updateRulerStats()
{
    if (!m_hasRulerStart) return;
    QPointF end = m_hasRulerEnd ? m_rulerEnd : m_rulerStart;
    QLineF line(m_rulerStart, end);
    double pxDist = line.length();
    m_lblRulerPx->setText(QString("%1 px").arg(pxDist, 0, 'f', 1));
    if (m_rulerCalibration > 0)
        m_lblRulerMeas->setText(QString("%1 mm").arg(pxDist / m_rulerCalibration, 0, 'f', 2));
    else
        m_lblRulerMeas->setText("0.00 mm");

    if (m_chkShowProfile->isChecked() && !m_currentPixmap.isNull())
        updateIntensityProfile(m_rulerStart, end);
}

void MainWindow::onShowProfileToggled(bool checked)
{
    if (checked) {
        m_intensityChart->show();
        updateRulerStats();
    } else {
        m_intensityChart->hide();
    }
}

void MainWindow::updateIntensityProfile(QPointF p1, QPointF p2, const QImage *image)
{
    QImage qimg;
    if (image)
        qimg = *image;
    else if (!m_currentPixmap.isNull())
        qimg = m_currentPixmap.toImage();
    else
        return;

    QLineF line(p1, p2);
    int length = static_cast<int>(line.length());
    if (length < 2) return;

    QVector<int> data;
    data.reserve(length);
    for (int i = 0; i < length; ++i) {
        QPointF pt = line.pointAt(static_cast<double>(i) / length);
        int x = static_cast<int>(pt.x());
        int y = static_cast<int>(pt.y());
        if (x >= 0 && x < qimg.width() && y >= 0 && y < qimg.height()) {
            QColor col(qimg.pixel(x, y));
            data.append((col.red() + col.green() + col.blue()) / 3);
        }
    }
    m_intensityChart->setData(data);
}

void MainWindow::updateHistogram(const QImage &image)
{
    if (!m_histogramWidget || !m_histogramWidget->isVisible()) {
        return;
    }
    const double nowMono = monotonicNowSec();
    if ((nowMono - m_lastHistogramUpdateSec) < 0.10) {
        return;
    }
    m_lastHistogramUpdateSec = nowMono;
    m_histogramWidget->setImage(image);
}

void MainWindow::updateHistogramPointer(const QPointF &pos)
{
    if (!m_histogramWidget || m_currentImage.isNull())
        return;

    const int x = static_cast<int>(pos.x());
    const int y = static_cast<int>(pos.y());
    if (x < 0 || y < 0 || x >= m_currentImage.width() || y >= m_currentImage.height())
        return;

    const QRgb pixel = m_currentImage.pixel(x, y);
    const int luminance = (54 * qRed(pixel) + 183 * qGreen(pixel) + 19 * qBlue(pixel) + 128) >> 8;
    m_histogramPointer = pos;
    m_hasHistogramPointer = true;
    m_histogramWidget->setPointerIntensity(x, y, luminance);
}

// ---------- Color Picker ----------

void MainWindow::onColorPickerToggled(bool checked)
{
    m_colorPickerActive = checked;
    if (m_btnColorPickerToggle && m_btnColorPickerToggle->isChecked() != checked) {
        QSignalBlocker b(m_btnColorPickerToggle);
        m_btnColorPickerToggle->setChecked(checked);
    }
    if (m_actionColorPicker && m_actionColorPicker->isChecked() != checked) {
        QSignalBlocker b(m_actionColorPicker);
        m_actionColorPicker->setChecked(checked);
    }
    const int imageAnalysisIdx = m_leftTabs ? m_leftTabs->indexOf(ui->imageAnalysisPage) : -1;
    if (checked) {
        cancelCameraPan();
        if (m_leftTabs && imageAnalysisIdx >= 0) {
            m_leftTabs->setTabVisible(imageAnalysisIdx, true);
            m_leftTabs->setCurrentIndex(imageAnalysisIdx);
        }
        if (m_rulerActive)
            m_actionRuler->setChecked(false);
    }
    updateVideoCursor();
}

#if MICROSCOPE_ENABLE_YOLO
// ---------- YOLO Inference ----------

void MainWindow::onYoloToggled(bool checked)
{
    m_yoloInferenceActive = checked;
    if (checked) {
        if (m_yoloWorker && !m_yoloWorker->isRunning()) {
            m_yoloWorker->start();
            if (!m_yoloWorker->isRunning()) {
                log("YOLO inference could not start. Check model path and TensorRT runtime.");
                m_yoloInferenceActive = false;
                if (m_chkYoloInference) {
                    QSignalBlocker b(m_chkYoloInference);
                    m_chkYoloInference->setChecked(false);
                }
                if (m_lblYoloStatus) {
                    m_lblYoloStatus->setText(QStringLiteral("Status: Failed to start"));
                }
                return;
            }
        }
        if (m_lblYoloStatus) {
            m_lblYoloStatus->setText(QStringLiteral("Status: Active (0 detections)"));
        }
        log("YOLO inference started");
    } else {
        log("YOLO inference stopped");
        m_latestDetections.clear();
        if (m_lblYoloStatus) {
            m_lblYoloStatus->setText(QStringLiteral("Status: Stopped"));
        }
        refreshVideoLabel();
    }
}

void MainWindow::onYoloConfChanged(double value)
{
    m_yoloConfThreshold = static_cast<float>(std::clamp(value, 0.05, 0.99));
    if (m_sliderYoloConf) {
        QSignalBlocker b(m_sliderYoloConf);
        m_sliderYoloConf->setValue(static_cast<int>(std::lround(m_yoloConfThreshold * 100.0f)));
    }
}

void MainWindow::onDetectionsReady(const std::vector<Detection> &detections)
{
    if (m_trackingPausedForJog) {
        return;
    }
    m_latestDetections = detections;
    if (m_lblYoloStatus && m_yoloInferenceActive) {
        m_lblYoloStatus->setText(QString("Status: Active (%1 detections)").arg(detections.size()));
    }
    // Only refresh if video tab is visible to avoid unnecessary repaints
    if (m_yoloInferenceActive && m_centerTabs->currentWidget() == m_videoLabel) {
        refreshVideoLabel();
    }
}

void MainWindow::onYoloError(const QString &message)
{
    log(QString("YOLO Error: %1").arg(message));
    m_yoloInferenceActive = false;
    if (m_chkYoloInference) {
        QSignalBlocker b(m_chkYoloInference);
        m_chkYoloInference->setChecked(false);
    }
    if (m_lblYoloStatus) {
        m_lblYoloStatus->setText(QString("Status: Error (%1)").arg(message));
    }
}
#endif

// ---------- Moving Object Tracking (CV) ----------

void MainWindow::onMotionTrackToggled(bool checked)
{
    m_motionTrackActive = checked;
    m_motionHasPrevStage = false;
    m_followMoveInFlight = false;
    stopFollowingTrack();
    if (checked) {
        onMotionTrackConfigChanged();
        m_motionTracker.reset();
        m_latestMotionTracks.clear();
        m_trackingPausedForJog = isManualJogging();
        log("Moving object tracking started.");
    } else {
        m_motionTracker.reset();
        m_latestMotionTracks.clear();
#if MICROSCOPE_ENABLE_YOLO
        if (!m_yoloInferenceActive) {
            m_trackingPausedForJog = false;
        }
#else
        m_trackingPausedForJog = false;
#endif
        log("Moving object tracking stopped.");
    }
    updateMotionTrackingUi(true);
    refreshVideoLabel();
}

void MainWindow::onMotionTrackConfigChanged()
{
    MotionTrackerConfig cfg = m_motionTracker.config();
    if (m_spinMotionThresh) cfg.diffThreshold = m_spinMotionThresh->value();
    if (m_spinMotionMinArea) cfg.minAreaPx = m_spinMotionMinArea->value();
    if (m_spinMotionMaxArea) {
        cfg.maxAreaPx = std::max(cfg.minAreaPx, m_spinMotionMaxArea->value());
    }
    if (m_spinMotionMaxDist) cfg.maxMatchDistPx = static_cast<double>(m_spinMotionMaxDist->value());
    if (m_spinMotionPermanence) cfg.maxMissedFrames = m_spinMotionPermanence->value();
    m_motionTracker.setConfig(cfg);
}

void MainWindow::onMotionTrackResetClicked()
{
    stopFollowingTrack();
    m_motionTracker.reset();
    m_latestMotionTracks.clear();
    m_motionHasPrevStage = false;
    updateMotionTrackingUi(true);
    refreshVideoLabel();
    log("Moving object tracker background and tracks reset.");
}

void MainWindow::onMotionTrackItemClicked(QListWidgetItem *item)
{
    if (!item) {
        return;
    }
    const int clickedId = item->data(Qt::UserRole).toInt();
    if (clickedId <= 0) {
        return;
    }

    if (m_followedTrackId == clickedId) {
        stopFollowingTrack(QString("Stage follow stopped for #%1.").arg(clickedId));
        return;
    }

    m_followedTrackId = clickedId;
    m_followCooldownUntilSec = 0.0;
    m_followWarned = false;
    if (m_btnStopFollow) {
        m_btnStopFollow->setEnabled(true);
    }
    if (m_lblFollowStatus) {
        m_lblFollowStatus->setText(QString("Follow: #%1 (centering)").arg(clickedId));
    }
    log(QString("Stage follow enabled for tracked object #%1.").arg(clickedId));
    if (!m_currentImage.isNull()) {
        updateStageFollowForTracks(m_currentImage);
    }
    updateMotionTrackingUi(true);
    refreshVideoLabel();
}

void MainWindow::stopFollowingTrack(const QString &reason)
{
    const bool wasFollowing = (m_followedTrackId > 0);
    m_followedTrackId = -1;
    m_followMoveInFlight = false;
    m_followCooldownUntilSec = 0.0;
    m_followWarned = false;
    if (m_btnStopFollow) {
        m_btnStopFollow->setEnabled(false);
    }
    if (m_lblFollowStatus) {
        m_lblFollowStatus->setText(QStringLiteral("Follow: Off (click an object below)"));
    }
    if (m_motionTracksList) {
        m_motionTracksList->clearSelection();
    }
    if (wasFollowing && !reason.isEmpty()) {
        log(reason);
    }
    if (wasFollowing) {
        updateMotionTrackingUi(true);
        refreshVideoLabel();
    }
}

void MainWindow::updateStageFollowForTracks(const QImage &image)
{
    if (m_followedTrackId <= 0 || image.isNull() || !m_cncControlPanel) {
        return;
    }

    // Never fight manual user input or active automated stage operations.
    if (m_isScanning || m_cncControlPanel->isAutofocusActive() ||
        m_cameraPanning || !m_heldJogKeys.isEmpty()) {
        stopFollowingTrack(QStringLiteral("Stage follow stopped: manual or scan motion active."));
        return;
    }

    const TrackedObject *target = nullptr;
    for (const TrackedObject &tr : m_latestMotionTracks) {
        if (tr.id == m_followedTrackId) {
            target = &tr;
            break;
        }
    }
    if (!target) {
        stopFollowingTrack(QString("Stage follow stopped: object #%1 expired.").arg(m_followedTrackId));
        return;
    }

    const double scaleX = scanScaleXPxPerMm();
    const double scaleY = scanScaleYPxPerMm();
    if (scaleX <= 0.0 || scaleY <= 0.0) {
        if (!m_followWarned) {
            m_followWarned = true;
            const QString msg = QStringLiteral("Stage Follow requires ruler calibration first.");
            log(msg);
            statusBar()->showMessage(msg, 4000);
            if (m_lblFollowStatus) {
                m_lblFollowStatus->setText(QStringLiteral("Follow: Needs calibration"));
            }
        }
        return;
    }

    if (!m_cncControlPanel->isStageConnected() || !m_cncControlPanel->hasControllerStatus()) {
        if (!m_followWarned) {
            m_followWarned = true;
            const QString msg = QStringLiteral("Stage Follow: CNC stage is not connected.");
            log(msg);
            statusBar()->showMessage(msg, 4000);
            if (m_lblFollowStatus) {
                m_lblFollowStatus->setText(QStringLiteral("Follow: Stage disconnected"));
            }
        }
        return;
    }

    // Hold patiently while occluded (object permanence) rather than chasing blind predictions.
    if (target->occluded) {
        if (m_lblFollowStatus) {
            m_lblFollowStatus->setText(
                QString("Follow: #%1 occluded (est %2)").arg(target->id).arg(target->missedFrames));
        }
        return;
    }

    const double now = nowSec();
    const bool stageBusy = (m_cncState == QLatin1String("Jog") ||
                            m_cncState == QLatin1String("Run") ||
                            m_cncState == QLatin1String("Home"));
    if (stageBusy) {
        // Keep a brief settle window after the stage finishes moving.
        m_followCooldownUntilSec = std::max(m_followCooldownUntilSec, now + 0.30);
        return;
    }
    if (now < m_followCooldownUntilSec) {
        return;
    }

    constexpr double kDeadbandPx = 45.0;
    const double du = target->position.x() - (image.width() / 2.0);
    const double dv = target->position.y() - (image.height() / 2.0);
    const double errPx = std::hypot(du, dv);
    if (errPx < kDeadbandPx) {
        if (m_lblFollowStatus) {
            m_lblFollowStatus->setText(
                QString("Follow: #%1 centered (%2 px)").arg(target->id).arg(errPx, 0, 'f', 0));
        }
        return;
    }

    double stageDu = du;
    double stageDv = dv;
    const int rot = ((m_scanCameraRotationDeg % 360) + 360) % 360;
    if (rot == 90) {
        stageDu = -dv;
        stageDv = du;
    } else if (rot == 180) {
        stageDu = -du;
        stageDv = -dv;
    } else if (rot == 270) {
        stageDu = dv;
        stageDv = -du;
    }

    double dxMm = stageDu / scaleX;
    double dyMm = stageDv / scaleY;

    constexpr double kSoftLimitMarginMm = 0.5;
    const double stageW = m_stageSettings.value("stage_width_mm").toDouble();
    const double stageH = m_stageSettings.value("stage_height_mm").toDouble();
    if (m_hasCncPosition && stageW > 2.0 * kSoftLimitMarginMm &&
        m_currentCncXMm >= -1.0 && m_currentCncXMm <= stageW + 1.0) {
        const double clampedX = std::clamp(m_currentCncXMm + dxMm,
                                           kSoftLimitMarginMm, stageW - kSoftLimitMarginMm);
        dxMm = clampedX - m_currentCncXMm;
    }
    if (m_hasCncPosition && stageH > 2.0 * kSoftLimitMarginMm &&
        m_currentCncYMm >= -1.0 && m_currentCncYMm <= stageH + 1.0) {
        const double clampedY = std::clamp(m_currentCncYMm + dyMm,
                                           kSoftLimitMarginMm, stageH - kSoftLimitMarginMm);
        dyMm = clampedY - m_currentCncYMm;
    }

    const double distMm = std::hypot(dxMm, dyMm);
    if (distMm < 0.005) {
        return;
    }

    const int feedrate = m_cncControlPanel->feedrate();
    m_followMoveInFlight = true;
    m_cncControlPanel->sendRelativeXyJog(dxMm, dyMm, feedrate);

    const double travelSec = (feedrate > 0) ? (60.0 * distMm / feedrate) : 0.4;
    m_followCooldownUntilSec = now + std::clamp(travelSec + 0.35, 0.35, 3.0);

    if (m_lblFollowStatus) {
        m_lblFollowStatus->setText(
            QString("Follow: #%1 -> dX %2, dY %3 mm")
                .arg(target->id)
                .arg(dxMm, 0, 'f', 3)
                .arg(dyMm, 0, 'f', 3));
    }
}

bool MainWindow::isManualJogging() const
{
    if (!m_heldJogKeys.isEmpty() || m_cameraPanning) {
        return true;
    }
    return (m_cncState == QLatin1String("Jog") && !m_followMoveInFlight);
}

void MainWindow::setTrackingPausedForJog(bool paused)
{
    if (m_trackingPausedForJog == paused) {
        return;
    }
    m_trackingPausedForJog = paused;

    if (paused) {
        m_followMoveInFlight = false;
        if (m_followedTrackId > 0) {
            stopFollowingTrack(QStringLiteral("Stage follow stopped: manual jog active."));
        }
        m_motionTracker.reset();
        m_latestMotionTracks.clear();
        m_motionHasPrevStage = false;
#if MICROSCOPE_ENABLE_YOLO
        m_latestDetections.clear();
        if (m_lblYoloStatus && m_yoloInferenceActive) {
            m_lblYoloStatus->setText(QStringLiteral("Status: Paused (jogging)"));
        }
#endif
        updateMotionTrackingUi(true);
        refreshVideoLabel();
    } else {
        m_motionTracker.reset();
        m_latestMotionTracks.clear();
        m_motionHasPrevStage = false;
#if MICROSCOPE_ENABLE_YOLO
        if (m_lblYoloStatus && m_yoloInferenceActive) {
            m_lblYoloStatus->setText(QStringLiteral("Status: Active"));
        }
#endif
        updateMotionTrackingUi(true);
    }
}

void MainWindow::updateMotionTrackingUi(bool force)
{
    if (!m_lblMotionStatus || !m_motionTracksList) {
        return;
    }
    if (!m_motionTrackActive) {
        m_lblMotionStatus->setText(QStringLiteral("Status: Stopped"));
        m_motionTracksList->clear();
        return;
    }
    if (m_trackingPausedForJog) {
        m_lblMotionStatus->setText(QStringLiteral("Status: Paused (jogging)"));
        m_motionTracksList->clear();
        return;
    }

    const double now = nowSec();
    if (!force && (now - m_lastMotionUiUpdateTime) < 0.2) {
        return;
    }
    m_lastMotionUiUpdateTime = now;

    const int vis = m_motionTracker.visibleCount();
    const int occ = m_motionTracker.occludedCount();
    m_lblMotionStatus->setText(
        QString("Active: %1 visible, %2 held (permanence)").arg(vis).arg(occ));

    // Update rows in-place by track ID so clicking an item in the list is never disrupted.
    QSet<int> activeIds;
    activeIds.reserve(static_cast<int>(m_latestMotionTracks.size()));
    for (const TrackedObject &tr : m_latestMotionTracks) {
        activeIds.insert(tr.id);
    }

    for (int i = m_motionTracksList->count() - 1; i >= 0; --i) {
        QListWidgetItem *it = m_motionTracksList->item(i);
        if (!it || !activeIds.contains(it->data(Qt::UserRole).toInt())) {
            delete m_motionTracksList->takeItem(i);
        }
    }

    for (int row = 0; row < static_cast<int>(m_latestMotionTracks.size()); ++row) {
        const TrackedObject &tr = m_latestMotionTracks[row];
        const double speed = std::hypot(tr.velocity.x(), tr.velocity.y());
        const bool isFollowed = (tr.id == m_followedTrackId);
        const QString state = tr.occluded
            ? QString("EST(%1)").arg(tr.missedFrames)
            : (tr.templateLocked
                   ? QString("LOCK %1%").arg(static_cast<int>(std::lround(tr.matchScore * 100.0)))
                   : QStringLiteral("TRACK"));
        const QString text = QString("%1#%2 [%3] (%4, %5) px | %6 px/f | %7 px²")
                                 .arg(isFollowed ? QStringLiteral("[FOLLOW] ") : QString())
                                 .arg(tr.id)
                                 .arg(state)
                                 .arg(tr.position.x(), 0, 'f', 0)
                                 .arg(tr.position.y(), 0, 'f', 0)
                                 .arg(speed, 0, 'f', 1)
                                 .arg(tr.areaPx, 0, 'f', 0);

        QListWidgetItem *item = nullptr;
        for (int i = 0; i < m_motionTracksList->count(); ++i) {
            QListWidgetItem *cand = m_motionTracksList->item(i);
            if (cand && cand->data(Qt::UserRole).toInt() == tr.id) {
                item = cand;
                break;
            }
        }
        if (!item) {
            item = new QListWidgetItem(text);
            item->setData(Qt::UserRole, tr.id);
            m_motionTracksList->insertItem(row, item);
        } else {
            item->setText(text);
        }

        QFont f = item->font();
        f.setBold(isFollowed);
        item->setFont(f);
        item->setForeground(isFollowed ? QBrush(QColor(0, 170, 210)) : QBrush());
        if (isFollowed) {
            m_motionTracksList->setCurrentItem(item);
        }
    }
}

void MainWindow::updateColorPicker(const QPointF &pos)
{
    if (m_currentPixmap.isNull()) return;
    int x = static_cast<int>(pos.x());
    int y = static_cast<int>(pos.y());
    if (x >= 0 && x < m_currentPixmap.width() && y >= 0 && y < m_currentPixmap.height()) {
        QImage img = m_currentPixmap.toImage();
        QColor color(img.pixel(x, y));
        m_tabColorPicker->updateColor(x, y, color.red(), color.green(), color.blue());
    }
}

// ---------- Mosaic / Scan ----------

void MainWindow::initMosaicPanel(bool forceRecreate)
{
    if (m_mosaicPanel && !forceRecreate)
        return;

    if (m_rulerCalibration <= 0) {
        log("Cannot create Mosaic Panel: Ruler not calibrated.");
        return;
    }
    if (!m_stageSettings.contains("stage_width_mm")) {
        log("Cannot create Mosaic Panel: Stage settings not loaded.");
        return;
    }

    // Clear old contents of the mosaic tab
    m_pendingLiveMosaicFrames.clear();
    m_hasLastLiveMosaicPose = false;
    auto *layout = qobject_cast<QVBoxLayout *>(m_mosaicTabContainer->layout());
    while (QLayoutItem *item = layout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    m_mosaicPanel = nullptr;
    if (forceRecreate && m_scanPanel) {
        m_scanPanel->updateScanAreas({});
    }

    double stageW = m_stageSettings["stage_width_mm"].toDouble();
    double stageH = m_stageSettings["stage_height_mm"].toDouble();
    m_mosaicPanel = new MosaicPanel(stageW, stageH, m_rulerCalibration);
    connect(m_mosaicPanel, &MosaicPanel::requestMove, this, &MainWindow::onMosaicMoveRequested);
    connect(m_mosaicPanel, &MosaicPanel::requestScan, this, &MainWindow::onMosaicScanRequested);
    connect(m_mosaicPanel, &MosaicPanel::selectionsChanged, this,
            [this](const QVector<QRectF> &areas) {
                if (!m_scanPanel)
                    return;
                m_scanPanel->updateScanAreas(areas);
                if (areas.isEmpty())
                    log("Scan areas cleared.");
            });
    connect(m_mosaicPanel, &MosaicPanel::waypointMoved, this,
            [this](const QString &waypointId, double xMm, double yMm) {
                if (!m_waypointPanel)
                    return;
                QString movedName;
                if (m_waypointPanel->moveWaypointXY(waypointId, xMm, yMm, &movedName)) {
                    const QString msg = QString("Moved waypoint '%1' to X=%2, Y=%3 mm.")
                                            .arg(movedName)
                                            .arg(xMm, 0, 'f', 3)
                                            .arg(yMm, 0, 'f', 3);
                    log(msg);
                    statusBar()->showMessage(msg, 3000);
                }
            });
    connect(m_mosaicPanel, &MosaicPanel::waypointDeleteRequested, this,
            [this](const QString &waypointId) {
                if (!m_waypointPanel)
                    return;
                QString removedName;
                if (m_waypointPanel->removeWaypointByIdOrName(waypointId, &removedName)) {
                    const QString msg = QString("Waypoint deleted: '%1'").arg(removedName);
                    log(msg);
                    statusBar()->showMessage(msg, 3000);
                }
            });
    connect(m_mosaicPanel, &MosaicPanel::cursorMoved,
            this, &MainWindow::updateMosaicCursorStatus);
    if (m_mosaicPanel->displayWidget()) {
        m_mosaicPanel->displayWidget()->installEventFilter(this);
        m_mosaicPanel->displayWidget()->setFocusPolicy(Qt::StrongFocus);
        connect(m_mosaicPanel->displayWidget(), &MosaicWidget::toggleViewRequested,
                this, &MainWindow::toggleCenterViewTab);
    }

    layout->addWidget(m_mosaicPanel, 1);

    syncWaypointsToMosaic();
}

void MainWindow::onCncPositionUpdated(double x, double y, double z, qint64 sourceTimestampMs)
{
    m_currentCncXMm = x;
    m_currentCncYMm = y;
    m_currentCncZMm = z;
    m_hasCncPosition = true;
    const double poseTsSec =
        (sourceTimestampMs > 0) ? resolveFrameTimestampSec(sourceTimestampMs) : monotonicNowSec();
    addPoseSample(x, y, poseTsSec);
    if (m_mosaicPanel)
        m_mosaicPanel->setCncPosition(x, y);
    if (m_waypointPanel)
        m_waypointPanel->setCurrentPosition(x, y, z, true);
    if (!m_pendingScanFrames.empty())
        flushPendingScanFrames(false);
    if (!m_pendingLiveMosaicFrames.empty())
        flushPendingLiveMosaicFrames(false);
}

double MainWindow::monotonicNowSec() const
{
    return static_cast<double>(m_poseClock.nsecsElapsed()) * 1e-9;
}

double MainWindow::resolveFrameTimestampSec(qint64 sourceTimestampMs)
{
    const double arrivalSec = monotonicNowSec();
    if (sourceTimestampMs <= 0) {
        return arrivalSec;
    }

    const double srcSec = static_cast<double>(sourceTimestampMs) * 1e-3;
    const double sampleOffset = arrivalSec - srcSec;
    if (!m_hasFrameClockOffset || std::abs(sampleOffset - m_frameClockOffsetSec) > 2.0) {
        m_frameClockOffsetSec = sampleOffset;
        m_hasFrameClockOffset = true;
    } else if (sampleOffset < m_frameClockOffsetSec) {
        // Track minimum (arrival - capture) so variable TCP/JPEG/UI jitter is removed
        // without depending on host clocks being synchronized.
        m_frameClockOffsetSec = sampleOffset;
    } else {
        // Gentle upward leak to absorb slow clock drift between camera host and GUI.
        m_frameClockOffsetSec += 0.0005 * (sampleOffset - m_frameClockOffsetSec);
    }

    return std::min(srcSec + m_frameClockOffsetSec, arrivalSec);
}

bool MainWindow::flushPendingScanFrames(bool forceAll)
{
    if (m_pendingScanFrames.empty())
        return false;

    const double nowMonotonic = monotonicNowSec();
    // Use a strictly constant pose lag across every strip of a scan (m_scanPoseLagSec, default 0).
    // Never feed live m_autoLivePoseLagSec into scan poses: any strip-to-strip lag drift
    // directly shifts consecutive strips along the scan axis by speed * deltaLag.
    const double effectiveLagSec = m_scanPoseLagSec;
    bool stitchedAny = false;

    while (!m_pendingScanFrames.empty()) {
        const PendingScanFrame &front = m_pendingScanFrames.front();
        const double targetPoseSec = front.frameTimestampSec - effectiveLagSec;
        const bool hasBracketingPose =
            !m_poseSamples.empty() && m_poseSamples.back().timestampSec >= targetPoseSec;
        const bool timedOut = (nowMonotonic - front.frameTimestampSec) > 0.5;

        if (!forceAll && !hasBracketingPose && !timedOut)
            break;

        PendingScanFrame item = std::move(m_pendingScanFrames.front());
        m_pendingScanFrames.pop_front();

        double poseX = m_currentCncXMm;
        double poseY = m_currentCncYMm;
        double vx = 0.0;
        double vy = 0.0;
        interpolatedPoseAndVelocityAt(item.frameTimestampSec - effectiveLagSec, poseX, poseY, vx, vy);

        appendScanFrameMetadata(item.image.width(), item.image.height(),
                                item.frameTimestampSec, poseX, poseY, item.segmentNumber);

        const double minFovMm = std::min(m_scanFovXMm, m_scanFovYMm);
        const double keyframeStepMm = (minFovMm > 0.0) ? (minFovMm * 0.25) : 0.0;
        const bool isFirstInStrip = (m_scanCompositeLastSegment != item.segmentNumber);
        const bool isLastInFlush = (forceAll && m_pendingScanFrames.empty());

        const double distFromLastCompMm = std::hypot(poseX - m_scanCompositeLastPoseXMm,
                                                     poseY - m_scanCompositeLastPoseYMm);
        const bool shouldStampComposite =
            isFirstInStrip || isLastInFlush || keyframeStepMm <= 0.0 || distFromLastCompMm >= keyframeStepMm;

        // Distance/time-gate live MosaicPanel stamping at 100-210 FPS (~8% FOV step = ~92% overlap,
        // or >= 33 ms, or strip start/end / composite keyframe) while scan_capture.mkv &
        // scan_metadata.json keep every camera frame.
        // Stamp scans directly at constant-lag interpolated CNC poses (no per-frame optical
        // ZNCC warping during active scans, which can false-lock on periodic halftone/bar patterns).
        const double mosaicStepMm = (minFovMm > 0.0) ? (minFovMm * 0.08) : 0.0;
        const bool isFirstMosaicInStrip = (m_scanMosaicLastSegment != item.segmentNumber);
        const double distFromLastMosaicMm = std::hypot(poseX - m_scanMosaicLastPoseXMm,
                                                       poseY - m_scanMosaicLastPoseYMm);
        const bool shouldUpdateLiveMosaic =
            isFirstMosaicInStrip || shouldStampComposite || isLastInFlush ||
            mosaicStepMm <= 0.0 || distFromLastMosaicMm >= mosaicStepMm ||
            (nowMonotonic - m_scanMosaicLastStampSec) >= 0.033;

        if (m_mosaicPanel && shouldUpdateLiveMosaic) {
            m_mosaicPanel->updateMosaic(item.image, poseX, poseY, true, 255, false);
            m_scanMosaicLastSegment = item.segmentNumber;
            m_scanMosaicLastPoseXMm = poseX;
            m_scanMosaicLastPoseYMm = poseY;
            m_scanMosaicLastStampSec = nowMonotonic;
        }

        if (shouldStampComposite) {
            updateScanCompositeBuffer(item.image, poseX, poseY);
            m_scanCompositeLastSegment = item.segmentNumber;
            m_scanCompositeLastPoseXMm = poseX;
            m_scanCompositeLastPoseYMm = poseY;
        }

        m_lastMosaicUpdateTime = nowSec();
        ++m_framesWrittenToMosaicCount;
        stitchedAny = true;
    }

    if (stitchedAny) {
        updateFrameStatsLabel();
        maybeUpdateMosaicPipPreview(forceAll);
    }
    return stitchedAny;
}

void MainWindow::maybeUpdateMosaicPipPreview(bool force)
{
    if (!m_mosaicPanel || !m_mosaicPipLabel || !m_mosaicPipLabel->isVisible()) {
        return;
    }
    const double nowMonotonic = monotonicNowSec();
    if (!force && (nowMonotonic - m_lastMosaicPipUpdateSec) < 0.20) {
        return;
    }
    m_lastMosaicPipUpdateSec = nowMonotonic;
    QPixmap mosaicPixmap = m_mosaicPanel->createPreview(m_mosaicPipLabel->size());
    if (!mosaicPixmap.isNull()) {
        m_mosaicPipLabel->setPixmap(mosaicPixmap);
    }
}

bool MainWindow::flushPendingLiveMosaicFrames(bool forceAll)
{
    if (m_pendingLiveMosaicFrames.empty() || !m_mosaicPanel || m_isScanning) {
        if (m_isScanning) {
            m_pendingLiveMosaicFrames.clear();
        }
        return false;
    }

    const double nowMonotonic = monotonicNowSec();
    const double effectiveLagSec =
        (std::abs(m_scanPoseLagSec) > 1e-6) ? m_scanPoseLagSec : m_autoLivePoseLagSec;
    const double exposureSec =
        (m_spinExposureTime && m_spinExposureTime->value() > 0.0)
            ? (m_spinExposureTime->value() * 1e-3)
            : 0.005;
    bool stitchedAny = false;

    while (!m_pendingLiveMosaicFrames.empty()) {
        const PendingScanFrame &front = m_pendingLiveMosaicFrames.front();
        const double targetPoseSec = front.frameTimestampSec - effectiveLagSec;
        const bool hasBracketingPose =
            !m_poseSamples.empty() && m_poseSamples.back().timestampSec >= targetPoseSec;
        const bool timedOut = (nowMonotonic - front.frameTimestampSec) > 0.25;

        if (!forceAll && !hasBracketingPose && !timedOut)
            break;

        PendingScanFrame item = std::move(m_pendingLiveMosaicFrames.front());
        m_pendingLiveMosaicFrames.pop_front();

        // While actively moving, drop stale unbracketed frames rather than stamping at a lagged pose.
        const bool stageMoving = (m_cncState == QLatin1String("Run") || m_cncState == QLatin1String("Jog"));
        if (!forceAll && !hasBracketingPose && timedOut && stageMoving) {
            continue;
        }

        double poseX = m_currentCncXMm;
        double poseY = m_currentCncYMm;
        double vx = 0.0;
        double vy = 0.0;
        interpolatedPoseAndVelocityAt(item.frameTimestampSec - effectiveLagSec, poseX, poseY, vx, vy);

        double minStepMm = 0.0;
        if (m_rulerCalibration > 0.0 && item.image.width() > 0 && item.image.height() > 0) {
            const double minFovMm = std::min(item.image.width(), item.image.height()) / m_rulerCalibration;
            // 18% FOV step still gives >5x overlapping coverage for Voronoi center-priority seams
            // while avoiding redundant mosaic/ZNCC work on every jog frame.
            minStepMm = minFovMm * 0.18;
        }
        const bool isLastForced = (forceAll && m_pendingLiveMosaicFrames.empty());
        const double distMm = std::hypot(poseX - m_lastLiveMosaicPoseXMm, poseY - m_lastLiveMosaicPoseYMm);
        if (!m_hasLastLiveMosaicPose || isLastForced || minStepMm <= 0.0 || distMm >= minStepMm) {
            const double speedMmPerSec = std::hypot(vx, vy);
            const double blurMosaicPx =
                (m_rulerCalibration > 0.0)
                    ? (speedMmPerSec * exposureSec * m_rulerCalibration * MosaicPanel::SCALE_FACTOR)
                    : 0.0;

            int maxQuality = 255;
            if (blurMosaicPx > 6.0) {
                // Heavily streaked rapid slew: fill empty space only, never degrade sharper tiles.
                maxQuality = 60;
            } else if (speedMmPerSec >= 4.0) {
                maxQuality = 130;
            } else if (speedMmPerSec >= 1.2) {
                maxQuality = 180;
            } else if (speedMmPerSec >= 0.08) {
                maxQuality = 225;
            }

            QPointF alignedShiftMm(0.0, 0.0);
            // Skip ZNCC on pure Z-jogs or stationary frames.
            const bool shouldAlign = (speedMmPerSec >= 0.08);
            m_mosaicPanel->updateMosaic(item.image, poseX, poseY, true, maxQuality,
                                        shouldAlign, vx, vy, &alignedShiftMm);

            // Online camera-vs-stage latency calibration from high-confidence optical matches.
            if (std::abs(m_scanPoseLagSec) <= 1e-6 &&
                speedMmPerSec >= 0.35 &&
                std::hypot(alignedShiftMm.x(), alignedShiftMm.y()) > 1e-5) {
                const double shiftAlongV =
                    (alignedShiftMm.x() * vx + alignedShiftMm.y() * vy) / speedMmPerSec;
                const double lagObs = std::clamp(effectiveLagSec - shiftAlongV / speedMmPerSec,
                                                 0.0, 0.15);
                m_autoLivePoseLagSec += 0.15 * (lagObs - m_autoLivePoseLagSec);
            }

            m_hasLastLiveMosaicPose = true;
            m_lastLiveMosaicPoseXMm = poseX + alignedShiftMm.x();
            m_lastLiveMosaicPoseYMm = poseY + alignedShiftMm.y();
            m_lastMosaicUpdateTime = nowSec();
            ++m_framesWrittenToMosaicCount;
            stitchedAny = true;

            // Cap live non-scan stitching to 1 frame per GUI tick so jog video stays responsive.
            if (!forceAll) {
                break;
            }
        }
    }

    if (stitchedAny) {
        updateFrameStatsLabel();
        maybeUpdateMosaicPipPreview(forceAll);
    }
    return stitchedAny;
}

void MainWindow::addPoseSample(double x, double y, double timestampSec)
{
    if (!m_poseSamples.empty() && timestampSec < m_poseSamples.back().timestampSec) {
        timestampSec = m_poseSamples.back().timestampSec;
    }
    m_poseSamples.push_back({timestampSec, x, y});

    constexpr std::size_t kMaxPoseSamples = 512;
    constexpr double kMaxPoseWindowSec = 8.0;

    while (m_poseSamples.size() > kMaxPoseSamples) {
        m_poseSamples.pop_front();
    }

    while (!m_poseSamples.empty() &&
           (timestampSec - m_poseSamples.front().timestampSec) > kMaxPoseWindowSec) {
        m_poseSamples.pop_front();
    }
}

bool MainWindow::interpolatedPoseAt(double timestampSec, double &xOut, double &yOut) const
{
    double vx = 0.0;
    double vy = 0.0;
    return interpolatedPoseAndVelocityAt(timestampSec, xOut, yOut, vx, vy);
}

bool MainWindow::interpolatedPoseAndVelocityAt(double timestampSec, double &xOut, double &yOut,
                                               double &vxOut, double &vyOut) const
{
    vxOut = 0.0;
    vyOut = 0.0;
    if (m_poseSamples.empty())
        return false;

    if (m_poseSamples.size() == 1) {
        xOut = m_poseSamples.front().xMm;
        yOut = m_poseSamples.front().yMm;
        return true;
    }

    if (timestampSec <= m_poseSamples.front().timestampSec) {
        xOut = m_poseSamples.front().xMm;
        yOut = m_poseSamples.front().yMm;
        return true;
    }

    if (timestampSec >= m_poseSamples.back().timestampSec) {
        xOut = m_poseSamples.back().xMm;
        yOut = m_poseSamples.back().yMm;
        const PoseSample &prev = m_poseSamples[m_poseSamples.size() - 2];
        const PoseSample &last = m_poseSamples.back();
        const double dt = last.timestampSec - prev.timestampSec;
        if (dt > 1e-4 && dt < 0.5) {
            vxOut = (last.xMm - prev.xMm) / dt;
            vyOut = (last.yMm - prev.yMm) / dt;
        }
        return true;
    }

    for (std::size_t i = 1; i < m_poseSamples.size(); ++i) {
        const PoseSample &left = m_poseSamples[i - 1];
        const PoseSample &right = m_poseSamples[i];

        if (timestampSec <= right.timestampSec) {
            const double dt = right.timestampSec - left.timestampSec;
            const double alpha = (dt > 1e-9) ? (timestampSec - left.timestampSec) / dt : 0.0;
            xOut = left.xMm + alpha * (right.xMm - left.xMm);
            yOut = left.yMm + alpha * (right.yMm - left.yMm);
            if (dt > 1e-4 && dt < 0.5) {
                vxOut = (right.xMm - left.xMm) / dt;
                vyOut = (right.yMm - left.yMm) / dt;
            }
            return true;
        }
    }

    return false;
}

void MainWindow::onCncStateUpdated(const QString &state)
{
    const bool wasMoving = (m_cncState == QLatin1String("Run") || m_cncState == QLatin1String("Jog"));
    m_cncState = state;
    const bool isMoving = (m_cncState == QLatin1String("Run") || m_cncState == QLatin1String("Jog"));
    if (m_cncControlPanel && !m_isScanning && isMoving != wasMoving) {
        // On remote camera_server (e.g. gork), keep '?' polling at 100 ms during manual moves so
        // stage_send_raw never contends with the server's USB camera stream; FluidNC auto-reports
        // ($Report/Interval) already supply high-rate motion poses without polling.
        const int movingIntervalMs = m_cncControlPanel->isRemoteMode() ? 100 : 40;
        m_cncControlPanel->setStatusPollIntervalMs(isMoving ? movingIntervalMs : 100);
    }
    if (!isMoving && !m_pendingLiveMosaicFrames.empty()) {
        flushPendingLiveMosaicFrames(true);
    }
    if (state == QLatin1String("Idle")) {
        m_followMoveInFlight = false;
        if (m_trackingPausedForJog && m_heldJogKeys.isEmpty() && !m_cameraPanning) {
            setTrackingPausedForJog(false);
        }
    } else if (state == QLatin1String("Jog") && !m_followMoveInFlight) {
        setTrackingPausedForJog(true);
    }
}

void MainWindow::onAutofocusStarted()
{
    // Auto exposure changes image contrast, and the sharpness score is only
    // comparable between frames measured under the same exposure.
    m_autoExposureBeforeAutofocus = m_chkAutoExposure && m_chkAutoExposure->isChecked();
    if (m_autoExposureBeforeAutofocus) {
        m_chkAutoExposure->setChecked(false);
        log("Autofocus: auto exposure paused so the focus score stays comparable.");
    }
    log("Autofocus started.");
}

void MainWindow::onAutofocusFinished(bool success, double bestZMm, double bestScore,
                                     const QString &message)
{
    if (m_chkAutoExposure && m_chkAutoExposure->isChecked() != m_autoExposureBeforeAutofocus) {
        m_chkAutoExposure->setChecked(m_autoExposureBeforeAutofocus);
    }
    m_autoExposureBeforeAutofocus = false;
    log(message);
    if (success) {
        log(QString("Autofocus: Z=%1 mm, focus score %2")
                .arg(bestZMm, 0, 'f', 3)
                .arg(bestScore, 0, 'f', 1));
    }
}

void MainWindow::onMosaicMoveRequested(double x, double y)
{
    if (!m_cncControlPanel) return;
    int feedrate = m_cncControlPanel->feedrate();
    m_cncControlPanel->sendCommand(QString("G90 G1 X%1 Y%2 F%3")
                                       .arg(x, 0, 'f', 3).arg(y, 0, 'f', 3).arg(feedrate));
    log(QString("Mosaic Click: Moving to X=%1, Y=%2").arg(x, 0, 'f', 3).arg(y, 0, 'f', 3));
}

void MainWindow::onSaveWaypointRequested(const QString &name)
{
    if (!m_waypointPanel) return;
    if (!m_hasCncPosition) {
        const QString msg = QStringLiteral("Cannot save waypoint: no stage position reported yet. Connect the CNC stage first.");
        log(msg);
        statusBar()->showMessage(msg, 4000);
        return;
    }

    const Waypoint wp = m_waypointPanel->addWaypoint(
        name, m_currentCncXMm, m_currentCncYMm, m_currentCncZMm, m_currentImage);
    const QString msg = QString("Saved waypoint '%1' at X=%2, Y=%3, Z=%4 mm.")
                            .arg(wp.name)
                            .arg(wp.xMm, 0, 'f', 3)
                            .arg(wp.yMm, 0, 'f', 3)
                            .arg(wp.zMm, 0, 'f', 3);
    log(msg);
    statusBar()->showMessage(msg, 4000);
}

void MainWindow::onUpdateWaypointRequested(const QString &waypointId)
{
    if (!m_waypointPanel) return;
    if (!m_hasCncPosition) {
        const QString msg = QStringLiteral("Cannot update waypoint: no stage position reported yet.");
        log(msg);
        statusBar()->showMessage(msg, 4000);
        return;
    }

    const Waypoint *existing = m_waypointPanel->findWaypointByIdOrName(waypointId);
    const QString wpName = existing ? existing->name : waypointId;
    if (m_waypointPanel->updateWaypoint(waypointId, m_currentCncXMm, m_currentCncYMm,
                                        m_currentCncZMm, m_currentImage)) {
        const QString msg = QString("Updated waypoint '%1' to X=%2, Y=%3, Z=%4 mm.")
                                .arg(wpName)
                                .arg(m_currentCncXMm, 0, 'f', 3)
                                .arg(m_currentCncYMm, 0, 'f', 3)
                                .arg(m_currentCncZMm, 0, 'f', 3);
        log(msg);
        statusBar()->showMessage(msg, 4000);
    }
}

void MainWindow::onGotoWaypointRequested(const QString &id, const QString &name,
                                         double xMm, double yMm, double zMm, bool includeZ)
{
    Q_UNUSED(id);
    if (!m_cncControlPanel) return;
    if (m_isScanning) {
        log("Cannot move to waypoint while a mosaic scan is in progress.");
        return;
    }
    if (m_cncControlPanel->isAutofocusActive()) {
        log("Cannot move to waypoint while autofocus is running.");
        return;
    }
    if (!std::isfinite(xMm) || !std::isfinite(yMm) || !std::isfinite(zMm)) {
        log(QString("Waypoint '%1' has invalid coordinates.").arg(name));
        return;
    }

    const double stageW = m_stageSettings.value("stage_width_mm").toDouble();
    const double stageH = m_stageSettings.value("stage_height_mm").toDouble();
    if (stageW > 0 && stageH > 0 && (xMm < 0 || yMm < 0 || xMm > stageW || yMm > stageH)) {
        log(QString("Waypoint '%1' is outside the %2 x %3 mm stage area.")
                .arg(name).arg(stageW).arg(stageH));
        return;
    }

    if (!m_cncControlPanel->isStageConnected()) {
        m_cncControlPanel->connectStage();
    }
    if (!m_cncControlPanel->isStageConnected()) {
        log("Cannot move to waypoint: CNC stage is not connected.");
        return;
    }

    const int xyFeed = m_cncControlPanel->feedrate();
    const int zFeed = m_cncControlPanel->zFeedrate();
    m_cncControlPanel->sendCommand("G90");
    m_cncControlPanel->sendCommand(QString("G1 X%1 Y%2 F%3")
                                       .arg(xMm, 0, 'f', 3)
                                       .arg(yMm, 0, 'f', 3)
                                       .arg(xyFeed));
    if (includeZ) {
        m_cncControlPanel->sendCommand(QString("G1 Z%1 F%2")
                                           .arg(zMm, 0, 'f', 3)
                                           .arg(zFeed));
    }

    const QString msg = QString("Waypoint '%1': Moving to X=%2, Y=%3%4")
                            .arg(name)
                            .arg(xMm, 0, 'f', 3)
                            .arg(yMm, 0, 'f', 3)
                            .arg(includeZ ? QString(", Z=%1 mm").arg(zMm, 0, 'f', 3)
                                          : QString(" mm (XY only)"));
    log(msg);
    statusBar()->showMessage(msg, 4000);
}

void MainWindow::syncWaypointsToMosaic()
{
    if (!m_waypointPanel)
        return;

    const auto &waypoints = m_waypointPanel->waypoints();
    if (m_mosaicPanel) {
        QVector<StageWaypoint> markers;
        markers.reserve(waypoints.size());
        for (const Waypoint &wp : waypoints) {
            StageWaypoint sw;
            sw.id = wp.id;
            sw.name = wp.name;
            sw.xMm = wp.xMm;
            sw.yMm = wp.yMm;
            markers.append(sw);
        }
        m_mosaicPanel->setStageWaypoints(markers);
    }

    if (m_scanPanel) {
        QVector<ScanWaypointOption> scanOpts;
        scanOpts.reserve(waypoints.size());
        for (const Waypoint &wp : waypoints) {
            ScanWaypointOption opt;
            opt.id = wp.id;
            opt.name = wp.name;
            opt.xMm = wp.xMm;
            opt.yMm = wp.yMm;
            scanOpts.append(opt);
        }
        m_scanPanel->setWaypoints(scanOpts);
    }
}

void MainWindow::onMosaicScanRequested(double xMin, double yMin, double xMax, double yMax)
{
    log("[DEBUG] onMosaicScanRequested called");

    if (m_isScanning) { log("Scan already in progress."); return; }
    if (!m_cncControlPanel) { log("CNC panel not available."); return; }
    if (m_rulerCalibration <= 0) { log("Scan Error: Ruler not calibrated."); return; }
    if (m_currentPixmap.isNull()) { log("Scan Error: No camera image."); return; }

    Q_UNUSED(xMin);
    Q_UNUSED(yMin);
    Q_UNUSED(xMax);
    Q_UNUSED(yMax);
    log("Scan area selected. Configure and start scan in the 'Stage Control' panel.");
}

void MainWindow::startScan(const QVector<QRectF> &areas, bool homeX, bool homeY,
                            bool serpentine, int feedrate,
                            bool homeXAtStart, bool homeYAtStart,
                            bool scanAlongX,
                            int returnFeedrate,
                            int stripOverlapPercent)
{
    clearKeyboardJog();
    if (!m_cncControlPanel || areas.isEmpty()) return;

    // An open serial port is not a live controller.  Refuse before any state is
    // set: otherwise the scan runs, captures nothing, and writes an empty mosaic.
    if (!m_cncControlPanel->isStageConnected() || !m_cncControlPanel->hasControllerStatus()) {
        log("Scan refused: the stage controller has not reported a status. "
            "Check that the controller is powered and answering '?' on the serial port.");
        if (m_scanPanel)
            m_scanPanel->scanFinished(false);
        return;
    }

    m_scanRegions = areas;
    m_scanRegionIndex = 0;
    m_scanHomeX = homeX;
    m_scanHomeY = homeY;
    m_scanSerpentine = serpentine;
    m_scanAlongX = scanAlongX;
    m_scanFeedrate = std::clamp(feedrate, 1, 3000);
    m_scanReturnFeedrate = std::clamp(returnFeedrate, 1, 3000);
    m_scanStripOverlapPct = std::clamp(stripOverlapPercent, 5, 60);
    m_isScanning = true;
    // The scan owns the stage, so the Z axis is not available for focusing.
    if (m_cncControlPanel)
        m_cncControlPanel->setAutofocusAllowed(false);
    if (m_scanPanel)
        m_scanPanel->scanStarted();

    int imgW = m_currentPixmap.width();
    int imgH = m_currentPixmap.height();

    // Camera axes are square to the stage axes, so the frame width maps to stage X
    // and the height to stage Y unless a camera rotation is configured.
    const bool axesSwapped = (m_scanCameraRotationDeg % 180) != 0;
    const int orientedW = axesSwapped ? imgH : imgW;
    const int orientedH = axesSwapped ? imgW : imgH;
    m_scanFovXMm = orientedW / scanScaleXPxPerMm();
    m_scanFovYMm = orientedH / scanScaleYPxPerMm();
    const double stepFraction = 1.0 - (static_cast<double>(m_scanStripOverlapPct) / 100.0);
    m_scanStepX = m_scanAlongX ? 0.0 : (m_scanFovXMm * stepFraction);
    m_scanStepY = m_scanAlongX ? (m_scanFovYMm * stepFraction) : 0.0;

    m_cncControlPanel->setStatusPollIntervalMs(25);
    if (m_camera)
        m_camera->setPreviewQueueDepth(32);
    m_cncControlPanel->sendCommand("G90");
    m_cncControlPanel->sendCommand(QString("F%1").arg(m_scanReturnFeedrate));
    // Optional one-time homing at scan start (skip if per-row homing already homes before row 0).
    if (homeXAtStart && !homeX) {
        log("Homing X at start of scan...");
        m_cncControlPanel->sendCommand("$HX");
    }
    if (homeYAtStart && !homeY) {
        log("Homing Y at start of scan...");
        m_cncControlPanel->sendCommand("$HY");
    }
    if (!setupNextScanRegion()) {
        m_isScanning = false;
        if (m_camera)
            m_camera->setPreviewQueueDepth(1);
        m_cncControlPanel->setStatusPollIntervalMs(100);
        m_cncControlPanel->setAutofocusAllowed(true);
        if (m_scanPanel)
            m_scanPanel->scanFinished(false);
    }
}

void MainWindow::scanNextRow()
{
    if (!m_isScanning || !m_cncControlPanel) return;

    const int travelFeedrate = std::max(1, m_scanReturnFeedrate);

    if (m_scanAlongX) {
        // X-row scanning: scan along X for each Y-row
        if (m_scanCurrentRow < m_scanTotalRows) {
            m_scanCaptureSegmentNumber = m_scanCurrentRow + 1;
            const double scanHeight = m_scanYMax - m_scanYMin;
            const double scanWidth = m_scanXMax - m_scanXMin;
            const double maxCenterY = m_scanYMax - (m_scanFovYMm / 2.0);
            const double yTarget = (scanHeight <= m_scanFovYMm)
                ? (0.5 * (m_scanYMin + m_scanYMax))
                : std::min(m_scanCurrentY, maxCenterY);
            const double startX = (scanWidth <= m_scanFovXMm)
                ? (0.5 * (m_scanXMin + m_scanXMax))
                : (m_scanXMin + (m_scanFovXMm / 2.0));
            const double endX = (scanWidth <= m_scanFovXMm)
                ? startX
                : (m_scanXMax - (m_scanFovXMm / 2.0));
            const bool reverseRow = m_scanSerpentine && (m_scanCurrentRow % 2 == 1);
            const double rowStartX = reverseRow ? endX : startX;
            const double rowEndX = reverseRow ? startX : endX;

            if (m_scanHomeX || m_scanHomeY) {
                if (m_scanHomeY)
                    m_cncControlPanel->sendCommand("$HY");
                if (m_scanHomeX)
                    m_cncControlPanel->sendCommand("$HX");

                // Move Y first to the target row, then X (no diagonal moves).
                m_cncControlPanel->sendCommand(
                    QString("G1 Y%1 F%2")
                        .arg(yTarget, 0, 'f', 3)
                        .arg(travelFeedrate));
                m_cncControlPanel->sendCommand(
                    QString("G1 X%1 F%2")
                        .arg(rowStartX, 0, 'f', 3)
                        .arg(travelFeedrate));
                m_scanIsFirstStrip = false;
            } else if (m_scanIsFirstStrip || !m_scanSerpentine) {
                // Move Y first to the target row, then X (no diagonal moves).
                m_cncControlPanel->sendCommand(
                    QString("G1 Y%1 F%2")
                        .arg(yTarget, 0, 'f', 3)
                        .arg(travelFeedrate));
                m_cncControlPanel->sendCommand(
                    QString("G1 X%1 F%2")
                        .arg(rowStartX, 0, 'f', 3)
                        .arg(travelFeedrate));
                m_scanIsFirstStrip = false;
            } else {
                m_cncControlPanel->sendCommand(
                    QString("G1 Y%1 F%2")
                        .arg(yTarget, 0, 'f', 3)
                        .arg(travelFeedrate));
            }

            m_cncControlPanel->sendCommand("G4 P0");
            m_cncControlPanel->sendCommand("__SCAN_ROW_START__");
            m_cncControlPanel->sendCommand(
                QString("G1 X%1 F%2")
                    .arg(rowEndX, 0, 'f', 3)
                    .arg(m_scanFeedrate));
            m_cncControlPanel->sendCommand("G4 P0");
            m_cncControlPanel->sendCommand("__SCAN_ROW_END__");

            m_scanCurrentRow++;
            m_scanCurrentY += m_scanStepY;
        } else {
            m_cncControlPanel->sendCommand("__SCAN_DONE__");
        }
        return;
    }

    // Y-column scanning: scan along Y for each X-column
    if (m_scanCurrentCol < m_scanTotalCols) {
        m_scanCaptureSegmentNumber = m_scanCurrentCol + 1;
        const double scanWidth = m_scanXMax - m_scanXMin;
        const double scanHeight = m_scanYMax - m_scanYMin;
        const double maxCenterX = m_scanXMax - (m_scanFovXMm / 2.0);
        const double xTarget = (scanWidth <= m_scanFovXMm)
            ? (0.5 * (m_scanXMin + m_scanXMax))
            : std::min(m_scanCurrentX, maxCenterX);
        const double startY = (scanHeight <= m_scanFovYMm)
            ? (0.5 * (m_scanYMin + m_scanYMax))
            : (m_scanYMin + (m_scanFovYMm / 2.0));
        const double endY = (scanHeight <= m_scanFovYMm)
            ? startY
            : (m_scanYMax - (m_scanFovYMm / 2.0));
        bool reverseCol = m_scanSerpentine && (m_scanCurrentCol % 2 == 1);
        double colStartY = reverseCol ? endY : startY;
        double colEndY = reverseCol ? startY : endY;

        if (m_scanHomeX || m_scanHomeY) {
            if (m_scanHomeY)
                m_cncControlPanel->sendCommand("$HY");
            if (m_scanHomeX)
                m_cncControlPanel->sendCommand("$HX");

            // Move X first to the target column, then Y (no diagonal moves).
            m_cncControlPanel->sendCommand(
                QString("G1 X%1 F%2")
                    .arg(xTarget, 0, 'f', 3)
                    .arg(travelFeedrate));
            m_cncControlPanel->sendCommand(
                QString("G1 Y%1 F%2")
                    .arg(colStartY, 0, 'f', 3)
                    .arg(travelFeedrate));
            m_scanIsFirstStrip = false;
        } else if (m_scanIsFirstStrip || !m_scanSerpentine) {
            // Move X first to the target column, then Y (no diagonal moves).
            m_cncControlPanel->sendCommand(
                QString("G1 X%1 F%2")
                    .arg(xTarget, 0, 'f', 3)
                    .arg(travelFeedrate));
            m_cncControlPanel->sendCommand(
                QString("G1 Y%1 F%2")
                    .arg(colStartY, 0, 'f', 3)
                    .arg(travelFeedrate));
            m_scanIsFirstStrip = false;
        } else {
            m_cncControlPanel->sendCommand(
                QString("G1 X%1 F%2")
                    .arg(xTarget, 0, 'f', 3)
                    .arg(travelFeedrate));
        }

        m_cncControlPanel->sendCommand("G4 P0");
        m_cncControlPanel->sendCommand("__SCAN_ROW_START__");
        m_cncControlPanel->sendCommand(
            QString("G1 Y%1 F%2")
                .arg(colEndY, 0, 'f', 3)
                .arg(m_scanFeedrate));
        m_cncControlPanel->sendCommand("G4 P0");
        m_cncControlPanel->sendCommand("__SCAN_ROW_END__");

        m_scanCurrentCol++;
        m_scanCurrentX += m_scanStepX;
    } else {
        m_cncControlPanel->sendCommand("__SCAN_DONE__");
    }
}

void MainWindow::onScanRowStartReady()
{
    if (!m_scanRecordingActive)
        return;

    m_scanCaptureEnabled = true;
}

void MainWindow::onRowFinished()
{
    if (!m_isScanning) return;
    flushPendingScanFrames(true);
    m_scanCaptureEnabled = false;
    m_scanCaptureSegmentNumber = 0;
    m_scanCompletedStrips++;
    const int totalStrips = m_scanAlongX ? m_scanTotalRows : m_scanTotalCols;
    if (m_scanPanel)
        m_scanPanel->updateProgress(m_scanCompletedStrips, totalStrips);
    QTimer::singleShot(100, this, &MainWindow::scanNextRow);
}

void MainWindow::cancelScan()
{
    if (!m_isScanning) return;
    m_isScanning = false;
    if (m_camera)
        m_camera->setPreviewQueueDepth(1);
    m_pendingScanFrames.clear();
    m_scanRegions.clear();
    m_scanRegionIndex = 0;
    if (m_cncControlPanel) {
        m_cncControlPanel->setStatusPollIntervalMs(100);
        m_cncControlPanel->sendCommand("!");
        m_cncControlPanel->stop();
        m_cncControlPanel->setAutofocusAllowed(true);
    }
    // Offload ffmpeg close, partial metadata write, and composite tile deallocation
    // so cancelling a large scan never freezes the UI.
    finalizeScanRegionAsync(/*completed=*/false, /*saveComposite=*/false);
    log("Scan cancelled by user.");
    if (m_scanPanel)
        m_scanPanel->scanFinished(false);
}

void MainWindow::onScanFinished()
{
    if (!m_isScanning) return;
    flushPendingScanFrames(true);
    // Finalize video recording, scan_metadata.json, and scan_composite.tif off the GUI thread
    // so large scans do not hang the UI on completion.
    finalizeScanRegionAsync(/*completed=*/true, /*saveComposite=*/true);

    m_scanRegionIndex++;
    if (setupNextScanRegion())
        return;

    m_isScanning = false;
    if (m_camera)
        m_camera->setPreviewQueueDepth(1);
    m_scanRegions.clear();
    m_scanRegionIndex = 0;
    if (m_cncControlPanel) {
        m_cncControlPanel->setStatusPollIntervalMs(100);
        m_cncControlPanel->sendCommand(QString("F%1").arg(std::max(1, m_cncControlPanel->feedrate())));
        // The stage is free again now that the last region is done.
        m_cncControlPanel->setAutofocusAllowed(true);
    }
    log("Mosaic scan finished (saving files in background).");
    if (m_scanPanel) {
        m_scanPanel->scanFinished(true);
        if (m_pendingScanFinalizers.load() > 0) {
            m_scanPanel->updateStatus("Saving scan files in background...");
        }
    }
}

bool MainWindow::setupNextScanRegion()
{
    if (!m_isScanning || m_scanRegionIndex < 0 || m_scanRegionIndex >= m_scanRegions.size())
        return false;

    const QRectF area = m_scanRegions.at(m_scanRegionIndex);
    const int imgW = m_currentPixmap.width();
    const int imgH = m_currentPixmap.height();

    m_scanXMin = area.x();
    m_scanYMin = area.y();
    m_scanXMax = area.x() + area.width();
    m_scanYMax = area.y() + area.height();

    const double scanWidth = m_scanXMax - m_scanXMin;
    const double scanHeight = m_scanYMax - m_scanYMin;
    m_scanCurrentRow = 0;
    m_scanCurrentCol = 0;
    m_scanCompletedStrips = 0;
    m_scanIsFirstStrip = true;

    if (m_scanAlongX) {
        m_scanTotalRows = (m_scanStepY > 0.0)
            ? ((scanHeight <= m_scanFovYMm)
                   ? 1
                   : (static_cast<int>(std::ceil((scanHeight - m_scanFovYMm) / m_scanStepY)) + 1))
            : 0;
        m_scanTotalCols = 0;
        m_scanCurrentY = (scanHeight <= m_scanFovYMm)
            ? (0.5 * (m_scanYMin + m_scanYMax))
            : (m_scanYMin + (m_scanFovYMm / 2.0));
        m_scanCurrentX = m_scanXMin + (m_scanFovXMm / 2.0);
    } else {
        m_scanTotalCols = (m_scanStepX > 0.0)
            ? ((scanWidth <= m_scanFovXMm)
                   ? 1
                   : (static_cast<int>(std::ceil((scanWidth - m_scanFovXMm) / m_scanStepX)) + 1))
            : 0;
        m_scanTotalRows = m_scanTotalCols;
        m_scanCurrentX = (scanWidth <= m_scanFovXMm)
            ? (0.5 * (m_scanXMin + m_scanXMax))
            : (m_scanXMin + (m_scanFovXMm / 2.0));
        m_scanCurrentY = m_scanYMin + (m_scanFovYMm / 2.0);
    }

    m_pendingScanFrames.clear();
    m_scanSessionTimestamp = QDateTime::currentSecsSinceEpoch();
    QDir videosDir(resolveOutputBaseDir());
    videosDir.mkpath(".");
    m_scanVideoOutputDir = videosDir.filePath(
        QString("scan_region_%1_%2")
            .arg(m_scanRegionIndex + 1, 2, 10, QChar('0'))
            .arg(m_scanSessionTimestamp));
    QDir().mkpath(m_scanVideoOutputDir);
    resetScanCompositeBuffer();
    initializeScanCompositeBuffer(imgW, imgH);
    log(QString("Scan output directory: %1").arg(QDir(m_scanVideoOutputDir).absolutePath()));
    m_scanFrameMetadata.clear();
    m_scanVideoFilename.clear();
    m_scanRecordFps = 0.0;
    writeScanMetadataFile(imgW, imgH, false);

    const int totalStrips = m_scanAlongX ? m_scanTotalRows : m_scanTotalCols;
    const QString stripLabel = m_scanAlongX ? QStringLiteral("X-rows") : QStringLiteral("Y-columns");
    const double activeStepMm = m_scanAlongX ? m_scanStepY : m_scanStepX;
    log(QString("Starting Mosaic Scan region %1/%2: %3 %4.")
            .arg(m_scanRegionIndex + 1)
            .arg(m_scanRegions.size())
            .arg(totalStrips)
            .arg(stripLabel));
    log(QString("Scan geometry: FOV %1 x %2 mm, %3 step %4 mm (overlap %5%, scan F%6, return F%7), scale %8 x %9 px/mm, camera rotation %10 deg.")
            .arg(m_scanFovXMm, 0, 'f', 3)
            .arg(m_scanFovYMm, 0, 'f', 3)
            .arg(m_scanAlongX ? QStringLiteral("row") : QStringLiteral("column"))
            .arg(activeStepMm, 0, 'f', 3)
            .arg(m_scanStripOverlapPct)
            .arg(m_scanFeedrate)
            .arg(m_scanReturnFeedrate)
            .arg(scanScaleXPxPerMm(), 0, 'f', 1)
            .arg(scanScaleYPxPerMm(), 0, 'f', 1)
            .arg(m_scanCameraRotationDeg));
    if (m_scanPanel) {
        m_scanPanel->updateStatus(
            QString("Scanning region %1/%2 (%3 %4).")
                .arg(m_scanRegionIndex + 1)
                .arg(m_scanRegions.size())
                .arg(totalStrips)
                .arg(stripLabel));
        m_scanPanel->updateProgress(0, totalStrips);
    }

    startScanRecording();
    scanNextRow();
    return true;
}

void MainWindow::startScanRecording()
{
    if (!m_scanVideoThread || !m_isCameraRunning || m_currentImage.isNull())
        return;

    if (m_scanVideoThread->isRunning()) {
        stopScanRecording(false);
    }

    if (m_scanVideoOutputDir.isEmpty()) {
        QDir videosDir(resolveOutputBaseDir());
        videosDir.mkpath(".");
        if (m_scanSessionTimestamp == 0)
            m_scanSessionTimestamp = QDateTime::currentSecsSinceEpoch();
        m_scanVideoOutputDir = videosDir.filePath(QString("scan_%1").arg(m_scanSessionTimestamp));
        QDir().mkpath(m_scanVideoOutputDir);
        log(QString("Scan output directory: %1").arg(QDir(m_scanVideoOutputDir).absolutePath()));
    }

    // m_currentFps is the camera's sensor readout rate as reported by the
    // server, which can be several times the rate at which frames actually
    // reach us.  Using it for the container makes the recording's timing and
    // frame count meaningless, so clamp to something plausible and record the
    // real rate from the writer when the recording stops.
    double requestedFps = m_currentFps > 0.1 ? m_currentFps : 30.0;
    if (requestedFps > 60.0)
        requestedFps = 30.0;
    QString filename = QDir(m_scanVideoOutputDir).filePath("scan_capture.mkv");

    m_scanVideoThread->startRecording(m_currentImage.width(), m_currentImage.height(),
                                      requestedFps, filename);
    m_scanRecordingActive = true;
    m_scanCaptureEnabled = false;
    m_scanCaptureSegmentNumber = 0;
    m_scanVideoFilename = QFileInfo(filename).fileName();
    m_scanRecordFps = requestedFps;
    m_scanRecordFpsRequested = requestedFps;
    m_scanRecordFpsMeasured = 0.0;
    m_scanRecordFramesWritten = 0;
    m_scanRecordFramesDropped = 0;
    m_scanFrameMetadata.clear();
    log(QString("Scan recording started: %1").arg(QFileInfo(filename).fileName()));
}

void MainWindow::stopScanRecording(bool completed)
{
    const bool hadVideoRecording = m_scanVideoThread && m_scanVideoThread->isRunning();

    if (hadVideoRecording) {
        m_scanVideoThread->stopRecording();
        m_scanVideoThread->wait(5000);
        m_scanRecordFpsMeasured = m_scanVideoThread->measuredFps();
        m_scanRecordFramesWritten = m_scanVideoThread->framesWritten();
        m_scanRecordFramesDropped = m_scanVideoThread->framesDropped();
    }

    if (!m_scanVideoOutputDir.isEmpty() && !m_currentImage.isNull()) {
        writeScanMetadataFile(m_currentImage.width(), m_currentImage.height(), completed);
    }

    m_scanRecordingActive = false;
    m_scanCaptureEnabled = false;
    m_scanCaptureSegmentNumber = 0;

    if (hadVideoRecording) {
        log(QString("Scan recording %1. %2 frames written, %3 dropped, %4 fps.")
                .arg(completed ? "saved" : "stopped")
                .arg(m_scanRecordFramesWritten)
                .arg(m_scanRecordFramesDropped)
                .arg(m_scanRecordFpsMeasured, 0, 'f', 1));
    }
}

void MainWindow::writeScanMetadataFile(int imageWidth, int imageHeight, bool completed)
{
    if (m_scanVideoOutputDir.isEmpty())
        return;

    QJsonObject root;
    root["session_timestamp"] = QString::number(m_scanSessionTimestamp);
    root["created_utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);

    QJsonObject imageSize;
    imageSize["width"] = imageWidth;
    imageSize["height"] = imageHeight;
    root["image_size_px"] = imageSize;

    root["pixel_scale_px_per_mm"] = m_rulerCalibration;
    if (m_rulerCalibration > 0.0) {
        root["pixel_scale_mm_per_px"] = 1.0 / m_rulerCalibration;
    }
    // Stage-mm -> composite-pixel scale actually used to lay out the mosaic.
    root["scan_scale_x_px_per_mm"] = scanScaleXPxPerMm();
    root["scan_scale_y_px_per_mm"] = scanScaleYPxPerMm();
    root["scan_camera_rotation_deg"] = m_scanCameraRotationDeg;
    root["microscope_mode"] = m_microscopeInverted ? QStringLiteral("inverted")
                                                   : QStringLiteral("upright");

    QJsonObject scanArea;
    scanArea["x_min"] = m_scanXMin;
    scanArea["y_min"] = m_scanYMin;
    scanArea["x_max"] = m_scanXMax;
    scanArea["y_max"] = m_scanYMax;
    scanArea["width"] = m_scanXMax - m_scanXMin;
    scanArea["height"] = m_scanYMax - m_scanYMin;
    root["scan_area_mm"] = scanArea;

    QJsonObject stageSize;
    stageSize["width"] = m_stageSettings.value("stage_width_mm").toDouble();
    stageSize["height"] = m_stageSettings.value("stage_height_mm").toDouble();
    root["stage_size_mm"] = stageSize;

    QJsonObject fov;
    fov["x"] = m_scanFovXMm;
    fov["y"] = m_scanFovYMm;
    root["fov_mm"] = fov;

    root["scan_axis"] = m_scanAlongX ? QStringLiteral("x_rows") : QStringLiteral("y_columns");
    root["step_x_mm"] = m_scanStepX;
    root["step_y_mm"] = m_scanStepY;
    root["strip_overlap_percent"] = m_scanStripOverlapPct;
    root["planned_rows"] = m_scanAlongX ? m_scanTotalRows : m_scanTotalCols;
    root["planned_strips"] = m_scanAlongX ? m_scanTotalRows : m_scanTotalCols;
    root["feedrate"] = m_scanFeedrate;
    root["return_feedrate"] = m_scanReturnFeedrate;
    root["serpentine"] = m_scanSerpentine;
    root["home_x"] = m_scanHomeX;
    root["home_y"] = m_scanHomeY;
    root["completed"] = completed;
    root["region_index"] = m_scanRegionIndex + 1;
    root["region_count"] = m_scanRegions.size();
    root["video_directory"] = QFileInfo(m_scanVideoOutputDir).fileName();
    root["video_directory_absolute"] = QDir(m_scanVideoOutputDir).absolutePath();
    root["video_file"] = m_scanVideoFilename;
    root["record_fps_requested"] = m_scanRecordFpsRequested;
    root["record_fps_measured"] = m_scanRecordFpsMeasured;
    root["record_frames_written"] = m_scanRecordFramesWritten;
    root["record_frames_dropped"] = m_scanRecordFramesDropped;
    // Kept for readers that only know about the old field.
    root["record_fps"] = m_scanRecordFpsMeasured > 0.0 ? m_scanRecordFpsMeasured
                                                       : m_scanRecordFps;
    root["frame_count"] = static_cast<int>(m_scanFrameMetadata.size());

    QJsonArray frames;
    for (const auto &frame : m_scanFrameMetadata) {
        QJsonObject obj;
        obj["frame_index"] = frame.frameIndex;
        obj["segment_number"] = frame.segmentNumber;
        obj["timestamp_sec"] = frame.frameTimestampSec;
        obj["stage_x_mm"] = frame.stageXmm;
        obj["stage_y_mm"] = frame.stageYmm;

        QJsonObject imageSizeEntry;
        imageSizeEntry["width"] = frame.imageWidthPx;
        imageSizeEntry["height"] = frame.imageHeightPx;
        obj["image_size_px"] = imageSizeEntry;
        frames.append(obj);
    }
    root["frames"] = frames;

    QString metaPath = QDir(m_scanVideoOutputDir).filePath("scan_metadata.json");
    log(QString("[DEBUG] Writing scan metadata: %1").arg(metaPath));
    QFile file(metaPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        log(QString("Scan metadata error: could not write %1").arg(file.fileName()));
        return;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    log(QString("[DEBUG] scan_metadata.json written OK: %1").arg(metaPath));
}

void MainWindow::appendScanFrameMetadata(int imageWidth, int imageHeight,
                                         double frameTimestampSec, double stageX, double stageY,
                                         int segmentNumber)
{
    ScanFrameMetadata entry;
    entry.frameIndex = static_cast<int>(m_scanFrameMetadata.size());
    entry.segmentNumber = segmentNumber >= 0 ? segmentNumber : m_scanCaptureSegmentNumber;
    entry.imageWidthPx = imageWidth;
    entry.imageHeightPx = imageHeight;
    entry.frameTimestampSec = frameTimestampSec;
    entry.stageXmm = stageX;
    entry.stageYmm = stageY;
    m_scanFrameMetadata.push_back(entry);
}

bool MainWindow::ScanCompositeBuffer::openSpillFileLocked()
{
    if (spillFile) {
        return true;
    }
    if (spillFilePath.isEmpty()) {
        spillFilePath = QDir::temp().filePath(
            QString("microscope_scan_spill_%1.bin").arg(reinterpret_cast<quintptr>(this)));
    }
#ifdef _WIN32
    spillFile = _wfopen(spillFilePath.toStdWString().c_str(), L"w+b");
#else
    const QByteArray encoded = QFile::encodeName(spillFilePath);
    spillFile = std::fopen(encoded.constData(), "w+b");
#endif
    if (spillFile) {
        std::setvbuf(spillFile, nullptr, _IOFBF, 1024 * 1024);
    }
    return spillFile != nullptr;
}

void MainWindow::ScanCompositeBuffer::closeAndRemoveSpillFile()
{
    if (spillFile) {
        std::fclose(spillFile);
        spillFile = nullptr;
    }
    if (!spillFilePath.isEmpty() && QFile::exists(spillFilePath)) {
        QFile::remove(spillFilePath);
    }
}

void MainWindow::ScanCompositeBuffer::evictLruTile()
{
    if (lruList.empty()) {
        return;
    }
    const std::size_t evIdx = lruList.back();
    lruList.pop_back();
    inLru[evIdx] = 0;

    auto &slot = tiles[evIdx];
    if (!slot) {
        return;
    }
    if (openSpillFileLocked()) {
        const std::size_t rgbBytes = slot->rgb.size();
        const std::size_t covBytes = slot->cov.size();
        const std::int64_t slotBytes = static_cast<std::int64_t>(rgbBytes + covBytes);
        if (tileSpillOffsets[evIdx] < 0) {
            tileSpillOffsets[evIdx] = spillWritePos;
            spillWritePos += slotBytes;
        }
        if (seekFile64(spillFile, tileSpillOffsets[evIdx])) {
            std::fwrite(slot->rgb.data(), 1, rgbBytes, spillFile);
            std::fwrite(slot->cov.data(), 1, covBytes, spillFile);
            ++spillEvictions;
        }
    }
    slot.reset();
}

MainWindow::ScanCompositeTile &MainWindow::ScanCompositeBuffer::ensureTileResident(int tx, int ty)
{
    const std::size_t idx =
        static_cast<std::size_t>(ty) * static_cast<std::size_t>(tilesX) +
        static_cast<std::size_t>(tx);
    auto &slot = tiles[idx];
    if (slot) {
        if (inLru[idx]) {
            lruList.splice(lruList.begin(), lruList, lruPos[idx]);
        }
        return *slot;
    }

    while (lruList.size() >= kMaxResidentTiles) {
        evictLruTile();
    }

    const std::size_t pxCount =
        static_cast<std::size_t>(tileWidth(tx)) * static_cast<std::size_t>(tileHeight(ty));
    const std::size_t rgbBytes = pxCount * 3;
    const std::size_t covBytes = pxCount;

    slot = std::make_unique<ScanCompositeTile>();
    bool reloaded = false;
    if (tileSpillOffsets[idx] >= 0 && spillFile) {
        slot->rgb.resize(rgbBytes);
        slot->cov.resize(covBytes);
        if (seekFile64(spillFile, tileSpillOffsets[idx]) &&
            std::fread(slot->rgb.data(), 1, rgbBytes, spillFile) == rgbBytes &&
            std::fread(slot->cov.data(), 1, covBytes, spillFile) == covBytes) {
            reloaded = true;
        }
    }
    if (!reloaded) {
        slot->rgb.assign(rgbBytes, 255);
        slot->cov.assign(covBytes, 0);
    }

    lruList.push_front(idx);
    lruPos[idx] = lruList.begin();
    inLru[idx] = 1;
    return *slot;
}

template <typename CompositeBuffer>
static void stampFrameIntoScanCompositeBuffer(CompositeBuffer &buf,
                                              const QImage &image,
                                              double stageXmm,
                                              double stageYmm)
{
    if (image.isNull() || !buf.isValid() || buf.scaleX <= 0.0 || buf.scaleY <= 0.0)
        return;

    const QImage source = orientScanCompositeFrame(image, buf.cameraRotationDeg);
    if (source.isNull())
        return;

    const int srcW = source.width();
    const int srcH = source.height();
    if (buf.weightLutW != srcW || buf.weightLutH != srcH) {
        buf.weightLutW = srcW;
        buf.weightLutH = srcH;
        buf.weightLutX.resize(static_cast<std::size_t>(srcW));
        buf.weightLutY.resize(static_cast<std::size_t>(srcH));
        constexpr double kPi = 3.14159265358979323846;
        for (int x = 0; x < srcW; ++x) {
            buf.weightLutX[static_cast<std::size_t>(x)] =
                static_cast<std::uint16_t>(std::lround(256.0 * std::sin(kPi * (x + 0.5) / srcW)));
        }
        for (int y = 0; y < srcH; ++y) {
            buf.weightLutY[static_cast<std::size_t>(y)] =
                static_cast<std::uint16_t>(std::lround(254.0 * std::sin(kPi * (y + 0.5) / srcH)));
        }
    }

    const double fovWidthMm = static_cast<double>(srcW) / buf.scaleX;
    const double fovHeightMm = static_cast<double>(srcH) / buf.scaleY;
    const double tlXmm = stageXmm - (fovWidthMm / 2.0);
    const double tlYmm = stageYmm - (fovHeightMm / 2.0);

    const int drawX = static_cast<int>(std::lround((tlXmm - buf.scanXMin) * buf.scaleX));
    const int drawY = static_cast<int>(std::lround((tlYmm - buf.scanYMin) * buf.scaleY));
    const QRect frameRect(drawX, drawY, srcW, srcH);
    const QRect bufferRect(0, 0, buf.widthPx, buf.heightPx);
    const QRect intersection = frameRect.intersected(bufferRect);
    if (intersection.isEmpty())
        return;

    constexpr int kBlendBand = 12;
    constexpr int kTile = CompositeBuffer::kTileSize;

    const int txStart = intersection.left() / kTile;
    const int txEnd = intersection.right() / kTile;
    const int tyStart = intersection.top() / kTile;
    const int tyEnd = intersection.bottom() / kTile;

    const std::uint16_t *wxLut = buf.weightLutX.data();
    const std::uint16_t *wyLut = buf.weightLutY.data();

    for (int ty = tyStart; ty <= tyEnd; ++ty) {
        const int tileOriginY = ty * kTile;
        const int tileH = buf.tileHeight(ty);
        const int y0 = std::max(intersection.top(), tileOriginY);
        const int y1 = std::min(intersection.bottom(), tileOriginY + tileH - 1);

        for (int tx = txStart; tx <= txEnd; ++tx) {
            const int tileOriginX = tx * kTile;
            const int tileW = buf.tileWidth(tx);
            const int x0 = std::max(intersection.left(), tileOriginX);
            const int x1 = std::min(intersection.right(), tileOriginX + tileW - 1);

            auto &tile = buf.ensureTileResident(tx, ty);

            for (int destY = y0; destY <= y1; ++destY) {
                const int srcY = destY - frameRect.y();
                const int localY = destY - tileOriginY;
                const int wy = wyLut[srcY];
                const uchar *srcLine = source.constScanLine(srcY);
                std::uint8_t *destRgbLine =
                    tile.rgb.data() + static_cast<std::size_t>(localY) * static_cast<std::size_t>(tileW) * 3;
                std::uint8_t *covLine =
                    tile.cov.data() + static_cast<std::size_t>(localY) * static_cast<std::size_t>(tileW);

                for (int destX = x0; destX <= x1; ++destX) {
                    const int srcX = destX - frameRect.x();
                    const int localX = destX - tileOriginX;
                    const int newQ = 1 + ((static_cast<int>(wxLut[srcX]) * wy + 128) >> 8);
                    const int prevQ = covLine[localX];

                    const uchar *sp = srcLine + srcX * 3;
                    std::uint8_t *dp = destRgbLine + localX * 3;
                    if (prevQ == 0 || newQ >= prevQ + kBlendBand) {
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                        covLine[localX] = static_cast<std::uint8_t>(newQ);
                    } else if (newQ > prevQ - kBlendBand) {
                        const int alpha = ((newQ - (prevQ - kBlendBand)) * 256) / (2 * kBlendBand);
                        const int inv = 256 - alpha;
                        dp[0] = static_cast<std::uint8_t>((dp[0] * inv + sp[0] * alpha + 128) >> 8);
                        dp[1] = static_cast<std::uint8_t>((dp[1] * inv + sp[1] * alpha + 128) >> 8);
                        dp[2] = static_cast<std::uint8_t>((dp[2] * inv + sp[2] * alpha + 128) >> 8);
                        if (newQ > prevQ) {
                            covLine[localX] = static_cast<std::uint8_t>(newQ);
                        }
                    }
                }
            }
        }
    }
}

void MainWindow::initializeScanCompositeBuffer(int imageWidth, int imageHeight)
{
    resetScanCompositeBuffer();

    const double scaleX = scanScaleXPxPerMm();
    const double scaleY = scanScaleYPxPerMm();
    if (scaleX <= 0.0 || scaleY <= 0.0 || imageWidth <= 0 || imageHeight <= 0)
        return;

    const int widthPx = std::max(1, static_cast<int>(std::ceil((m_scanXMax - m_scanXMin) * scaleX)));
    const int heightPx = std::max(1, static_cast<int>(std::ceil((m_scanYMax - m_scanYMin) * scaleY)));

    // Sparse on-demand tiled buffer with 1 GiB LRU disk spill + dedicated
    // background stamping thread so full-res Voronoi compositing & tile
    // allocations never stall the GUI thread or exhaust RAM on gigapixel scans.
    auto buffer = std::make_shared<ScanCompositeBuffer>();
    buffer->widthPx = widthPx;
    buffer->heightPx = heightPx;
    buffer->tilesX = (widthPx + ScanCompositeBuffer::kTileSize - 1) / ScanCompositeBuffer::kTileSize;
    buffer->tilesY = (heightPx + ScanCompositeBuffer::kTileSize - 1) / ScanCompositeBuffer::kTileSize;
    buffer->scaleX = scaleX;
    buffer->scaleY = scaleY;
    buffer->scanXMin = m_scanXMin;
    buffer->scanYMin = m_scanYMin;
    buffer->cameraRotationDeg = m_scanCameraRotationDeg;
    const std::size_t totalTiles =
        static_cast<std::size_t>(buffer->tilesX) * static_cast<std::size_t>(buffer->tilesY);
    buffer->tiles.resize(totalTiles);
    buffer->tileSpillOffsets.assign(totalTiles, -1);
    buffer->lruPos.resize(totalTiles);
    buffer->inLru.assign(totalTiles, 0);
    if (!m_scanVideoOutputDir.isEmpty()) {
        buffer->spillFilePath = QDir(m_scanVideoOutputDir).filePath(".scan_composite_spill.bin");
    }

    ScanCompositeBuffer *rawBuf = buffer.get();
    buffer->stampThread = std::thread([rawBuf]() {
        while (true) {
            ScanCompositeStamp job;
            {
                std::unique_lock<std::mutex> lock(rawBuf->stampMutex);
                rawBuf->stampCv.wait(lock, [rawBuf]() {
                    return rawBuf->stampStop || !rawBuf->stampQueue.empty();
                });
                if (rawBuf->stampQueue.empty()) {
                    if (rawBuf->stampStop) {
                        break;
                    }
                    continue;
                }
                job = std::move(rawBuf->stampQueue.front());
                rawBuf->stampQueue.pop_front();
            }
            stampFrameIntoScanCompositeBuffer(*rawBuf, job.image, job.stageXmm, job.stageYmm);
        }
    });

    m_scanCompositeBuffer = std::move(buffer);
    m_scanCompositeWidthPx = widthPx;
    m_scanCompositeHeightPx = heightPx;
    m_scanCompositeSourceFrameWidthPx = imageWidth;
    m_scanCompositeSourceFrameHeightPx = imageHeight;
}

void MainWindow::resetScanCompositeBuffer()
{
    m_scanCompositeBuffer.reset();
    m_scanCompositeWidthPx = 0;
    m_scanCompositeHeightPx = 0;
    m_scanCompositeSourceFrameWidthPx = 0;
    m_scanCompositeSourceFrameHeightPx = 0;
    m_scanCompositeLastSegment = -1;
    m_scanCompositeLastPoseXMm = 0.0;
    m_scanCompositeLastPoseYMm = 0.0;
    m_scanMosaicLastSegment = -1;
    m_scanMosaicLastPoseXMm = 0.0;
    m_scanMosaicLastPoseYMm = 0.0;
    m_scanMosaicLastStampSec = 0.0;
}

void MainWindow::updateScanCompositeBuffer(const QImage &image, double stageXmm, double stageYmm)
{
    const double scaleX = scanScaleXPxPerMm();
    const double scaleY = scanScaleYPxPerMm();
    if (image.isNull() || scaleX <= 0.0 || scaleY <= 0.0)
        return;

    if (!m_scanCompositeBuffer || !m_scanCompositeBuffer->isValid() ||
        m_scanCompositeSourceFrameWidthPx != image.width() ||
        m_scanCompositeSourceFrameHeightPx != image.height()) {
        initializeScanCompositeBuffer(image.width(), image.height());
    }

    if (!m_scanCompositeBuffer || !m_scanCompositeBuffer->isValid())
        return;

    {
        std::lock_guard<std::mutex> lock(m_scanCompositeBuffer->stampMutex);
        // Bound pending stamp queue RAM (~1 GiB max) if disk spill momentarily lags.
        while (m_scanCompositeBuffer->stampQueue.size() >= ScanCompositeBuffer::kMaxStampQueueDepth) {
            m_scanCompositeBuffer->stampQueue.pop_front();
        }
        m_scanCompositeBuffer->stampQueue.push_back(ScanCompositeStamp{image, stageXmm, stageYmm});
    }
    m_scanCompositeBuffer->stampCv.notify_one();
}

void MainWindow::saveScanCompositeBuffer()
{
    if (m_scanVideoOutputDir.isEmpty() || !m_scanCompositeBuffer || !m_scanCompositeBuffer->isValid())
        return;

    m_scanCompositeBuffer->finishStamping(true);
    const QString outputPath = QDir(m_scanVideoOutputDir).filePath("scan_composite.tif");
    QString errorMessage;
    if (saveScanCompositeTilesAsBigTiff(*m_scanCompositeBuffer, outputPath, &errorMessage)) {
        log(QString("Scan composite saved: %1").arg(QFileInfo(outputPath).fileName()));
    } else {
        log(QString("Scan composite error: could not write %1 (%2)").arg(outputPath, errorMessage));
    }
}

void MainWindow::reapFinishedScanFinalizers()
{
    auto it = m_scanFinalizeWorkers.begin();
    while (it != m_scanFinalizeWorkers.end()) {
        if (it->done && it->done->load()) {
            if (it->thread.joinable()) {
                it->thread.join();
            }
            it = m_scanFinalizeWorkers.erase(it);
        } else {
            ++it;
        }
    }
}

void MainWindow::waitForScanFinalizers()
{
    for (auto &worker : m_scanFinalizeWorkers) {
        if (worker.thread.joinable()) {
            worker.thread.join();
        }
    }
    m_scanFinalizeWorkers.clear();
}

void MainWindow::finalizeScanRegionAsync(bool completed, bool saveComposite)
{
    reapFinishedScanFinalizers();

    m_scanRecordingActive = false;
    m_scanCaptureEnabled = false;
    m_scanCaptureSegmentNumber = 0;

    // Detach the active recording thread so the GUI thread does not block waiting on ffmpeg
    // and so any subsequent scan region immediately has a fresh VideoThread ready.
    VideoThread *finishedVideo = nullptr;
    if (m_scanVideoThread && m_scanVideoThread->isRunning()) {
        finishedVideo = m_scanVideoThread;
        finishedVideo->setParent(nullptr);
        m_scanVideoThread = new VideoThread(this);
    }

    // Move heavy buffers & metadata ownership into the background job.
    std::shared_ptr<ScanCompositeBuffer> compositeBuf = std::move(m_scanCompositeBuffer);
    m_scanCompositeWidthPx = 0;
    m_scanCompositeHeightPx = 0;
    m_scanCompositeSourceFrameWidthPx = 0;
    m_scanCompositeSourceFrameHeightPx = 0;
    m_scanCompositeLastSegment = -1;
    m_scanCompositeLastPoseXMm = 0.0;
    m_scanCompositeLastPoseYMm = 0.0;

    std::vector<ScanFrameMetadata> frames = std::move(m_scanFrameMetadata);
    m_scanFrameMetadata.clear();

    const QString outputDir = m_scanVideoOutputDir;
    // Clear m_scanVideoOutputDir so later stop/close events cannot overwrite this finished scan's metadata.
    m_scanVideoOutputDir.clear();

    const int imageWidth = m_currentImage.width();
    const int imageHeight = m_currentImage.height();
    const bool shouldWriteMeta = !outputDir.isEmpty() && imageWidth > 0 && imageHeight > 0;

    // Snapshot all scalar metadata fields before returning control to the GUI thread.
    QJsonObject metaRoot;
    if (shouldWriteMeta) {
        metaRoot["session_timestamp"] = QString::number(m_scanSessionTimestamp);
        metaRoot["image_size_px"] = QJsonObject{{"width", imageWidth}, {"height", imageHeight}};
        metaRoot["pixel_scale_px_per_mm"] = m_rulerCalibration;
        if (m_rulerCalibration > 0.0) {
            metaRoot["pixel_scale_mm_per_px"] = 1.0 / m_rulerCalibration;
        }
        metaRoot["scan_scale_x_px_per_mm"] = scanScaleXPxPerMm();
        metaRoot["scan_scale_y_px_per_mm"] = scanScaleYPxPerMm();
        metaRoot["scan_camera_rotation_deg"] = m_scanCameraRotationDeg;
        metaRoot["microscope_mode"] = m_microscopeInverted ? QStringLiteral("inverted")
                                                           : QStringLiteral("upright");
        metaRoot["scan_area_mm"] = QJsonObject{
            {"x_min", m_scanXMin},
            {"y_min", m_scanYMin},
            {"x_max", m_scanXMax},
            {"y_max", m_scanYMax},
            {"width", m_scanXMax - m_scanXMin},
            {"height", m_scanYMax - m_scanYMin},
        };
        metaRoot["stage_size_mm"] = QJsonObject{
            {"width", m_stageSettings.value("stage_width_mm").toDouble()},
            {"height", m_stageSettings.value("stage_height_mm").toDouble()},
        };
        metaRoot["fov_mm"] = QJsonObject{{"x", m_scanFovXMm}, {"y", m_scanFovYMm}};
        metaRoot["scan_axis"] = m_scanAlongX ? QStringLiteral("x_rows") : QStringLiteral("y_columns");
        metaRoot["step_x_mm"] = m_scanStepX;
        metaRoot["step_y_mm"] = m_scanStepY;
        metaRoot["strip_overlap_percent"] = m_scanStripOverlapPct;
        metaRoot["planned_rows"] = m_scanAlongX ? m_scanTotalRows : m_scanTotalCols;
        metaRoot["planned_strips"] = m_scanAlongX ? m_scanTotalRows : m_scanTotalCols;
        metaRoot["feedrate"] = m_scanFeedrate;
        metaRoot["return_feedrate"] = m_scanReturnFeedrate;
        metaRoot["serpentine"] = m_scanSerpentine;
        metaRoot["home_x"] = m_scanHomeX;
        metaRoot["home_y"] = m_scanHomeY;
        metaRoot["completed"] = completed;
        metaRoot["region_index"] = m_scanRegionIndex + 1;
        metaRoot["region_count"] = m_scanRegions.size();
        metaRoot["video_directory"] = QFileInfo(outputDir).fileName();
        metaRoot["video_directory_absolute"] = QDir(outputDir).absolutePath();
        metaRoot["video_file"] = m_scanVideoFilename;
        metaRoot["record_fps_requested"] = m_scanRecordFpsRequested;
        metaRoot["record_fps"] = m_scanRecordFps;
    }

    if (!finishedVideo && !shouldWriteMeta && !compositeBuf) {
        return;
    }

    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    m_pendingScanFinalizers.fetch_add(1);
    QPointer<MainWindow> self(this);

    std::thread workerThread(
        [self, finishedVideo, compositeBuf = std::move(compositeBuf), frames = std::move(frames),
         outputDir, metaRoot, shouldWriteMeta, completed, saveComposite, doneFlag]() mutable {
            double measuredFps = 0.0;
            int framesWritten = 0;
            int framesDropped = 0;
            const bool hadVideo = (finishedVideo != nullptr);

            if (finishedVideo) {
                finishedVideo->stopRecording();
                finishedVideo->wait();
                measuredFps = finishedVideo->measuredFps();
                framesWritten = finishedVideo->framesWritten();
                framesDropped = finishedVideo->framesDropped();
                delete finishedVideo;
            }

            QString metaError;
            if (shouldWriteMeta) {
                metaRoot["created_utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
                metaRoot["record_fps_measured"] = measuredFps;
                metaRoot["record_frames_written"] = framesWritten;
                metaRoot["record_frames_dropped"] = framesDropped;
                if (measuredFps > 0.0) {
                    metaRoot["record_fps"] = measuredFps;
                }
                metaRoot["frame_count"] = static_cast<int>(frames.size());

                QJsonArray framesArray;
                for (const auto &frame : frames) {
                    QJsonObject obj;
                    obj["frame_index"] = frame.frameIndex;
                    obj["segment_number"] = frame.segmentNumber;
                    obj["timestamp_sec"] = frame.frameTimestampSec;
                    obj["stage_x_mm"] = frame.stageXmm;
                    obj["stage_y_mm"] = frame.stageYmm;
                    obj["image_size_px"] = QJsonObject{
                        {"width", frame.imageWidthPx},
                        {"height", frame.imageHeightPx},
                    };
                    framesArray.append(obj);
                }
                metaRoot["frames"] = framesArray;

                const QString metaPath = QDir(outputDir).filePath("scan_metadata.json");
                QFile file(metaPath);
                if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    metaError = QString("Scan metadata error: could not write %1").arg(file.fileName());
                } else {
                    file.write(QJsonDocument(metaRoot).toJson(QJsonDocument::Indented));
                }
            }

            // Free frame metadata vector on background thread.
            frames.clear();
            frames.shrink_to_fit();

            if (compositeBuf) {
                // Drain remaining queued full-res stamps on completion, or discard on cancel.
                compositeBuf->finishStamping(saveComposite);
            }

            bool compositeAttempted = false;
            bool compositeOk = false;
            QString compositeFileName;
            QString compositeError;
            if (saveComposite && !outputDir.isEmpty() && compositeBuf && compositeBuf->isValid()) {
                compositeAttempted = true;
                const QString compositePath = QDir(outputDir).filePath("scan_composite.tif");
                compositeFileName = QFileInfo(compositePath).fileName();
                compositeOk = saveScanCompositeTilesAsBigTiff(*compositeBuf, compositePath, &compositeError);
            }

            // Free all composite tiles on the background thread (never stall GUI thread).
            compositeBuf.reset();

            doneFlag->store(true);
            if (!self) {
                return;
            }

            QMetaObject::invokeMethod(
                self,
                [self, hadVideo, completed, framesWritten, framesDropped, measuredFps,
                 metaError, compositeAttempted, compositeOk, compositeFileName, compositeError]() {
                    if (!self)
                        return;
                    const int remaining = std::max(0, self->m_pendingScanFinalizers.fetch_sub(1) - 1);
                    if (hadVideo) {
                        self->m_scanRecordFpsMeasured = measuredFps;
                        self->m_scanRecordFramesWritten = framesWritten;
                        self->m_scanRecordFramesDropped = framesDropped;
                        self->log(QString("Scan recording %1. %2 frames written, %3 dropped, %4 fps.")
                                      .arg(completed ? "saved" : "stopped")
                                      .arg(framesWritten)
                                      .arg(framesDropped)
                                      .arg(measuredFps, 0, 'f', 1));
                    }
                    if (!metaError.isEmpty()) {
                        self->log(metaError);
                    }
                    if (compositeAttempted) {
                        if (compositeOk) {
                            self->log(QString("Scan composite saved: %1").arg(compositeFileName));
                        } else {
                            self->log(QString("Scan composite error: could not write %1 (%2)")
                                          .arg(compositeFileName, compositeError));
                        }
                    }
                    self->reapFinishedScanFinalizers();
                    if (!self->m_isScanning && remaining == 0 && self->m_scanPanel) {
                        self->m_scanPanel->updateStatus(completed ? "Scan saved (Idle)" : "Idle");
                    }
                },
                Qt::QueuedConnection);
        });

    m_scanFinalizeWorkers.push_back(ScanFinalizeWorker{std::move(workerThread), std::move(doneFlag)});
}

// ---------- Logging ----------

void MainWindow::log(const QString &message) const
{
    QString timestamp = QDateTime::currentDateTime().toString("HH:mm:ss");
    m_logTextEdit->appendPlainText(QString("[%1] %2").arg(timestamp, message));
}

// ---------- Settings ----------

void MainWindow::loadSettings()
{
    QFile file("camera_settings.json");
    if (file.open(QIODevice::ReadOnly)) {
        QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
        QJsonObject settings = doc.object();

        m_spinExposureTime->setValue(settings.value("exposure_time").toDouble(2000));
        m_spinGain->setValue(settings.value("gain").toInt(1));
        m_chkAutoExposure->setChecked(settings.value("auto_exposure").toBool(true));

        if (settings.contains("wb_auto") || settings.contains("wb_red_gain") ||
            settings.contains("wb_green_gain") || settings.contains("wb_blue_gain")) {
            m_wbHasSavedSettings = true;
            m_wbAuto = settings.value("wb_auto").toBool(false);
            m_wbRedGain = std::clamp(settings.value("wb_red_gain").toInt(100), 0, 400);
            m_wbGreenGain = std::clamp(settings.value("wb_green_gain").toInt(100), 0, 400);
            m_wbBlueGain = std::clamp(settings.value("wb_blue_gain").toInt(100), 0, 400);
            rebuildWhiteBalanceLuts();
            syncWhiteBalanceUiFromState();
        }

        if (settings.contains("camera_mode") && m_comboCameraMode) {
            const QString mode = settings.value("camera_mode").toString("local").toLower();
            m_comboCameraMode->setCurrentIndex(mode == "remote" ? 1 : 0);
        }
        if (settings.contains("microscope_mode")) {
            const QString opticsMode = settings.value("microscope_mode").toString("upright").toLower();
            onMicroscopeModeChanged(opticsMode == "inverted");
        }
        if (settings.contains("remote_camera_host") && m_editRemoteHost) {
            m_editRemoteHost->setText(settings.value("remote_camera_host").toString("127.0.0.1"));
        }
        if (settings.contains("remote_camera_port") && m_spinRemotePort) {
            m_spinRemotePort->setValue(settings.value("remote_camera_port").toInt(8766));
        }
        if (settings.contains("remote_jpeg_quality") && m_spinRemoteJpegQuality) {
            const int savedQ = settings.value("remote_jpeg_quality").toInt(85);
            if (savedQ >= 1) {
                m_spinRemoteJpegQuality->setValue(std::clamp(savedQ, 1, 100));
            }
        }
        if (m_comboRemoteStreamFormat) {
            const QString savedFmt = settings.value("remote_stream_format").toString("bayer8").toLower();
            int fmtIdx = m_comboRemoteStreamFormat->findData(savedFmt);
            if (fmtIdx < 0) fmtIdx = 0; // Default to Raw Bayer8 (Lossless, Fast)
            m_comboRemoteStreamFormat->setCurrentIndex(fmtIdx);
        }
        if (settings.contains("remote_record_on_server") && m_chkRemoteRecordOnServer) {
            m_chkRemoteRecordOnServer->setChecked(settings.value("remote_record_on_server").toBool(false));
        }

        if (settings.contains("ruler_calibration")) {
            m_rulerCalibration = settings.value("ruler_calibration").toDouble();
            if (m_rulerCalibration > 0) {
                if (m_spinRulerCalib) {
                    QSignalBlocker blocker(m_spinRulerCalib);
                    m_spinRulerCalib->setValue(m_rulerCalibration);
                }
                const double knownMm = m_editRulerLen ? m_editRulerLen->text().toDouble() : 0.0;
                if (knownMm > 0.0) {
                    m_lblRulerPx->setText(QString("%1 px").arg(m_rulerCalibration * knownMm, 0, 'f', 1));
                    m_lblRulerMeas->setText(QString("%1 mm").arg(knownMm, 0, 'f', 2));
                }
            }
        }

        if (settings.contains("scan_scale_x_px_per_mm"))
            m_scanScaleXPxPerMm = settings.value("scan_scale_x_px_per_mm").toDouble();
        if (settings.contains("scan_scale_y_px_per_mm"))
            m_scanScaleYPxPerMm = settings.value("scan_scale_y_px_per_mm").toDouble();
        if (settings.contains("scan_camera_rotation")) {
            const int rotation = settings.value("scan_camera_rotation").toInt(0);
            if (rotation == 0 || rotation == 90 || rotation == 180 || rotation == 270)
                m_scanCameraRotationDeg = rotation;
        }
        if (settings.contains("scan_pose_lag_ms"))
            m_scanPoseLagSec = settings.value("scan_pose_lag_ms").toDouble(0.0) * 1e-3;

        if (settings.contains("led_controller_port"))
            m_ledController->setPort(settings.value("led_controller_port").toString());

        if (settings.contains("cnc_controller_port") && m_cncControlPanel)
            m_cncControlPanel->setPreferredPort(settings.value("cnc_controller_port").toString());

        if (settings.contains("stage_auto_connect"))
            m_stageAutoConnect = settings.value("stage_auto_connect").toBool(false);

        log("Settings loaded.");
    }

    // Allow environment variables / CLI overrides to take precedence over camera_settings.json
    const QString envHost = qEnvironmentVariable("MICROSCOPE_CAMERA_HOST",
                                                 qEnvironmentVariable("MINDVISION_REMOTE_HOST")).trimmed();
    const QString envPort = qEnvironmentVariable("MICROSCOPE_CAMERA_PORT",
                                                 qEnvironmentVariable("MINDVISION_REMOTE_PORT")).trimmed();
    const QString envMode = qEnvironmentVariable("MICROSCOPE_CAMERA_MODE").trimmed().toLower();
    const QString envQuality = qEnvironmentVariable("MICROSCOPE_CAMERA_JPEG_QUALITY").trimmed();
    const QString envRemoteRec = qEnvironmentVariable("MICROSCOPE_CAMERA_REMOTE_RECORD").trimmed().toLower();

    if (!envHost.isEmpty() && m_editRemoteHost) {
        m_editRemoteHost->setText(envHost);
        if (m_comboCameraMode && envMode.isEmpty()) {
            m_comboCameraMode->setCurrentIndex(1);
        }
    }
    if (!envPort.isEmpty() && m_spinRemotePort) {
        bool ok = false;
        const int p = envPort.toInt(&ok);
        if (ok && p >= 1 && p <= 65535) {
            m_spinRemotePort->setValue(p);
        }
    }
    if (m_comboCameraMode) {
        if (envMode == "remote") {
            m_comboCameraMode->setCurrentIndex(1);
        } else if (envMode == "local") {
            m_comboCameraMode->setCurrentIndex(0);
        }
    }
    if (!envQuality.isEmpty()) {
        bool ok = false;
        const int q = envQuality.toInt(&ok);
        if (ok) {
            if (q < 0 && m_comboRemoteStreamFormat) {
                m_comboRemoteStreamFormat->setCurrentIndex(m_comboRemoteStreamFormat->findData("bayer8"));
            } else if (q == 0 && m_comboRemoteStreamFormat) {
                m_comboRemoteStreamFormat->setCurrentIndex(m_comboRemoteStreamFormat->findData("rgb888"));
            } else {
                if (m_comboRemoteStreamFormat) {
                    m_comboRemoteStreamFormat->setCurrentIndex(m_comboRemoteStreamFormat->findData("jpeg"));
                }
                if (m_spinRemoteJpegQuality) {
                    m_spinRemoteJpegQuality->setValue(std::clamp(q, 1, 100));
                }
            }
        }
    }
    if (!envRemoteRec.isEmpty() && m_chkRemoteRecordOnServer) {
        m_chkRemoteRecordOnServer->setChecked(
            envRemoteRec == "1" || envRemoteRec == "true" || envRemoteRec == "yes");
    }

    // MICROSCOPE_STAGE_AUTO_CONNECT overrides the stage_auto_connect setting,
    // so --auto-connect-stage / --no-auto-connect-stage win for a single run.
    const QString envStageAutoConnect = qEnvironmentVariable("MICROSCOPE_STAGE_AUTO_CONNECT").trimmed().toLower();
    if (!envStageAutoConnect.isEmpty()) {
        m_stageAutoConnect = envStageAutoConnect == "1" || envStageAutoConnect == "true"
                             || envStageAutoConnect == "yes";
    }

    syncCameraConnectionFromUi();
    loadStageSettings();
    if (m_waypointPanel)
        m_waypointPanel->loadWaypoints();
    initMosaicPanel();
}

void MainWindow::loadStageSettings()
{
    QFile file("stage_settings.json");
    if (file.open(QIODevice::ReadOnly)) {
        QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
        QJsonObject obj = doc.object();
        m_stageSettings["stage_width_mm"] = obj.value("stage_width_mm").toDouble();
        m_stageSettings["stage_height_mm"] = obj.value("stage_height_mm").toDouble();
        if (m_cncControlPanel) {
            m_cncControlPanel->setStageBoundsMm(
                m_stageSettings["stage_width_mm"].toDouble(),
                m_stageSettings["stage_height_mm"].toDouble());
        }
        log("Stage settings loaded.");
    }
}

void MainWindow::saveSettings()
{
    QJsonObject settings;
    settings["exposure_time"] = m_spinExposureTime->value();
    settings["gain"] = m_spinGain->value();
    settings["auto_exposure"] = m_chkAutoExposure->isChecked();
    settings["wb_auto"] = m_wbAuto;
    settings["wb_red_gain"] = m_wbRedGain;
    settings["wb_green_gain"] = m_wbGreenGain;
    settings["wb_blue_gain"] = m_wbBlueGain;
    settings["camera_mode"] = (m_comboCameraMode && m_comboCameraMode->currentIndex() == 1)
                                  ? QStringLiteral("remote")
                                  : QStringLiteral("local");
    settings["microscope_mode"] = m_microscopeInverted
                                      ? QStringLiteral("inverted")
                                      : QStringLiteral("upright");
    if (m_editRemoteHost)
        settings["remote_camera_host"] = m_editRemoteHost->text().trimmed();
    if (m_spinRemotePort)
        settings["remote_camera_port"] = m_spinRemotePort->value();
    if (m_comboRemoteStreamFormat)
        settings["remote_stream_format"] = m_comboRemoteStreamFormat->currentData().toString();
    if (m_spinRemoteJpegQuality)
        settings["remote_jpeg_quality"] = m_spinRemoteJpegQuality->value();
    if (m_chkRemoteRecordOnServer)
        settings["remote_record_on_server"] = m_chkRemoteRecordOnServer->isChecked();
    settings["ruler_calibration"] = m_rulerCalibration;
    settings["scan_scale_x_px_per_mm"] = m_scanScaleXPxPerMm;
    settings["scan_scale_y_px_per_mm"] = m_scanScaleYPxPerMm;
    settings["scan_camera_rotation"] = m_scanCameraRotationDeg;
    settings["led_controller_port"] = m_ledController->getPort();
    if (m_cncControlPanel)
        settings["cnc_controller_port"] = m_cncControlPanel->currentPortName();
    settings["stage_auto_connect"] = m_stageAutoConnect;

    QFile file("camera_settings.json");
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(settings).toJson(QJsonDocument::Indented));
        log("Settings saved.");
    }
}
