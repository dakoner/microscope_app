#include "MosaicPanel.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPainter>
#include <QPixmap>
#include <cmath>
#include <cstdint>
#include <algorithm>
#include <vector>

MosaicPanel::MosaicPanel(double stageWidthMm, double stageHeightMm,
                         double rulerCalibrationPxPerMm, QWidget *parent)
    : QWidget(parent)
    , m_stageWidthMm(stageWidthMm)
    , m_stageHeightMm(stageHeightMm)
    , m_calibrationPxPerMm(rulerCalibrationPxPerMm)
{
    m_mosaicWidthPx = int(m_stageWidthMm * m_calibrationPxPerMm * SCALE_FACTOR);
    m_mosaicHeightPx = int(m_stageHeightMm * m_calibrationPxPerMm * SCALE_FACTOR);

    if (m_calibrationPxPerMm <= 0 || m_mosaicWidthPx <= 0 || m_mosaicHeightPx <= 0) {
        auto *layout = new QVBoxLayout(this);
        layout->addWidget(new QLabel("Error: Invalid Calibration"));
        return;
    }

    m_cols = (m_mosaicWidthPx + TILE_SIZE - 1) / TILE_SIZE;
    m_rows = (m_mosaicHeightPx + TILE_SIZE - 1) / TILE_SIZE;

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    m_displayWidget = new MosaicWidget;
    m_positionLabel = new QLabel("CNC: 0.0 mm, 0.0 mm");
    m_cursorLabel = new QLabel;

    auto *hScrollbar = new QScrollBar(Qt::Horizontal);
    auto *vScrollbar = new QScrollBar(Qt::Vertical);

    // Layout: display widget + vertical scrollbar side by side, h scrollbar at bottom
    auto *bodyLayout = new QHBoxLayout;
    bodyLayout->setSpacing(0);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    bodyLayout->addWidget(m_displayWidget, 1);
    bodyLayout->addWidget(vScrollbar);

    mainLayout->addLayout(bodyLayout, 1);
    mainLayout->addWidget(hScrollbar);
    mainLayout->addWidget(m_positionLabel);
    mainLayout->addWidget(m_cursorLabel);

    m_displayWidget->setupScrollbars(hScrollbar, vScrollbar);
    m_displayWidget->setStageSize(m_stageWidthMm, m_stageHeightMm);
    m_displayWidget->setCalibration(m_calibrationPxPerMm);
    m_displayWidget->resetMosaic(m_mosaicWidthPx, m_mosaicHeightPx, TILE_SIZE);

    // Tiles are allocated lazily in updateMosaic() when the camera first writes to them.

    // Default target overlay: 15 mm diameter circle centered at (45.52, 42.75) mm.
    setStageCircles({std::make_tuple(45.52, 42.75, 7.5)});

    connect(m_displayWidget, &MosaicWidget::clicked, this, &MosaicPanel::onMosaicClicked);
    connect(m_displayWidget, &MosaicWidget::selectionsChanged, this, &MosaicPanel::onSelectionsChanged);
    connect(m_displayWidget, &MosaicWidget::mouseMoved, this, &MosaicPanel::onMosaicMouseMoved);
    connect(m_displayWidget, &MosaicWidget::waypointMoved,
            this, &MosaicPanel::onWaypointMoved);
    connect(m_displayWidget, &MosaicWidget::waypointDeleteRequested,
            this, &MosaicPanel::waypointDeleteRequested);
}

void MosaicPanel::setCncPosition(double xMm, double yMm)
{
    if (m_displayWidget)
        m_displayWidget->setCncPosition(xMm, yMm);
}

void MosaicPanel::setScanSelectionsMm(const QVector<QRectF> &mmRects)
{
    if (!m_displayWidget || m_calibrationPxPerMm <= 0)
        return;

    const double scale = m_calibrationPxPerMm * SCALE_FACTOR;
    QVector<QRectF> imageRects;
    imageRects.reserve(mmRects.size());
    for (const QRectF &rect : mmRects)
        imageRects.append(QRectF(rect.x() * scale, rect.y() * scale,
                                 rect.width() * scale, rect.height() * scale));
    m_displayWidget->setSelections(imageRects);
}

void MosaicPanel::setStageCircles(const QVector<std::tuple<double, double, double>> &circlesMm)
{
    QVector<QPair<QPointF, double>> px;
    for (const auto &[cx, cy, radius] : circlesMm) {
        double pxX = cx * m_calibrationPxPerMm * SCALE_FACTOR;
        double pxY = cy * m_calibrationPxPerMm * SCALE_FACTOR;
        double pxR = radius * m_calibrationPxPerMm * SCALE_FACTOR;
        px.append({QPointF(pxX, pxY), pxR});
    }
    m_displayWidget->setOverlayCircles(px);
}

void MosaicPanel::setStageWaypoints(const QVector<StageWaypoint> &waypointsMm)
{
    if (!m_displayWidget || m_calibrationPxPerMm <= 0)
        return;

    const double scale = m_calibrationPxPerMm * SCALE_FACTOR;
    QVector<MosaicWaypointMarker> markers;
    markers.reserve(waypointsMm.size());
    for (const auto &wp : waypointsMm) {
        MosaicWaypointMarker m;
        m.id = wp.id;
        m.name = wp.name;
        m.imagePos = QPointF(wp.xMm * scale, wp.yMm * scale);
        markers.append(m);
    }
    m_displayWidget->setWaypoints(markers);
}

MosaicWidget *MosaicPanel::displayWidget() const
{
    return m_displayWidget;
}

void MosaicPanel::clearMosaic()
{
    m_tiles.clear();
    m_tileCoverage.clear();
    m_currentFrameRect = QRectF();
    m_cameraFrameWidthPx = 0;
    m_cameraFrameHeightPx = 0;

    if (m_displayWidget) {
        m_displayWidget->setCurrentFrameRect(QRectF());
        m_displayWidget->resetMosaic(m_mosaicWidthPx, m_mosaicHeightPx, TILE_SIZE);
    }
}

namespace {

// Fast anti-aliased integer box-area downscaler directly into Format_RGB32.
// Avoids Qt::SmoothTransformation's full-res RGB888->RGB32 intermediate copy (~10x faster).
QImage fastAreaDownscaleToRgb32(const QImage &src, int dstW, int dstH)
{
    const int srcW = src.width();
    const int srcH = src.height();
    if (src.isNull() || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
        return QImage();
    }
    if (srcW <= dstW || srcH <= dstH) {
        return src.scaled(dstW, dstH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                  .convertToFormat(QImage::Format_RGB32);
    }

    const QImage::Format fmt = src.format();
    if (fmt != QImage::Format_RGB888 &&
        fmt != QImage::Format_RGB32 &&
        fmt != QImage::Format_ARGB32 &&
        fmt != QImage::Format_ARGB32_Premultiplied) {
        return src.scaled(dstW, dstH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                  .convertToFormat(QImage::Format_RGB32);
    }

    QImage out(dstW, dstH, QImage::Format_RGB32);
    // Precompute source X spans [x0, x1) for each destination column.
    std::vector<int> x0Lut(static_cast<std::size_t>(dstW));
    std::vector<int> x1Lut(static_cast<std::size_t>(dstW));
    for (int dx = 0; dx < dstW; ++dx) {
        int x0 = (dx * srcW) / dstW;
        int x1 = ((dx + 1) * srcW) / dstW;
        if (x1 <= x0) x1 = std::min(srcW, x0 + 1);
        x0Lut[static_cast<std::size_t>(dx)] = x0;
        x1Lut[static_cast<std::size_t>(dx)] = x1;
    }

    const bool isRgb888 = (fmt == QImage::Format_RGB888);
    // Sample every 2nd source row/col when bin size >= 5 (e.g. 1280->192 has ~6.7px bins -> 3x3=9 samples/px,
    // zero aliasing and 4x faster than summing all 45 pixels per output bin).
    const int stepX = (srcW / dstW >= 5) ? 2 : 1;
    const int stepY = (srcH / dstH >= 5) ? 2 : 1;

    for (int dy = 0; dy < dstH; ++dy) {
        const int y0 = (dy * srcH) / dstH;
        int y1 = ((dy + 1) * srcH) / dstH;
        if (y1 <= y0) y1 = std::min(srcH, y0 + 1);
        QRgb *dstLine = reinterpret_cast<QRgb *>(out.scanLine(dy));

        for (int dx = 0; dx < dstW; ++dx) {
            const int x0 = x0Lut[static_cast<std::size_t>(dx)];
            const int x1 = x1Lut[static_cast<std::size_t>(dx)];
            int sumR = 0, sumG = 0, sumB = 0, count = 0;
            if (isRgb888) {
                for (int sy = y0; sy < y1; sy += stepY) {
                    const uchar *sLine = src.constScanLine(sy);
                    for (int sx = x0; sx < x1; sx += stepX) {
                        const int off = sx * 3;
                        sumR += sLine[off];
                        sumG += sLine[off + 1];
                        sumB += sLine[off + 2];
                        ++count;
                    }
                }
            } else {
                for (int sy = y0; sy < y1; sy += stepY) {
                    const QRgb *sLine = reinterpret_cast<const QRgb *>(src.constScanLine(sy));
                    for (int sx = x0; sx < x1; sx += stepX) {
                        const QRgb px = sLine[sx];
                        sumR += qRed(px);
                        sumG += qGreen(px);
                        sumB += qBlue(px);
                        ++count;
                    }
                }
            }
            const int invHalf = count >> 1;
            dstLine[dx] = qRgb((sumR + invHalf) / count,
                               (sumG + invHalf) / count,
                               (sumB + invHalf) / count);
        }
    }
    return out;
}

} // namespace

void MosaicPanel::updateMosaic(const QImage &cameraFrame, double cncXMm, double cncYMm,
                               bool stitchFrame, int maxQualityScore,
                               bool alignToExisting, double velXMmPerSec, double velYMmPerSec,
                               QPointF *alignedShiftMmOut)
{
    if (alignedShiftMmOut) {
        *alignedShiftMmOut = QPointF(0.0, 0.0);
    }
    if (m_calibrationPxPerMm <= 0 || cameraFrame.isNull()) return;

    if (m_cameraFrameWidthPx != cameraFrame.width() ||
        m_cameraFrameHeightPx != cameraFrame.height()) {
        m_cameraFrameWidthPx = cameraFrame.width();
        m_cameraFrameHeightPx = cameraFrame.height();
        int scaledGridW = std::max(1, static_cast<int>(std::lround(m_cameraFrameWidthPx * SCALE_FACTOR)));
        int scaledGridH = std::max(1, static_cast<int>(std::lround(m_cameraFrameHeightPx * SCALE_FACTOR)));
        m_displayWidget->setGridSize(scaledGridW, scaledGridH);
    }

    const double scale = m_calibrationPxPerMm * SCALE_FACTOR;
    double fovWidthMm = m_cameraFrameWidthPx / m_calibrationPxPerMm;
    double fovHeightMm = m_cameraFrameHeightPx / m_calibrationPxPerMm;

    double tlXmm = cncXMm - fovWidthMm / 2.0;
    double tlYmm = cncYMm - fovHeightMm / 2.0;

    int drawX = static_cast<int>(std::lround(tlXmm * scale));
    int drawY = static_cast<int>(std::lround(tlYmm * scale));

    int scaledW = std::max(1, static_cast<int>(std::lround(m_cameraFrameWidthPx * SCALE_FACTOR)));
    int scaledH = std::max(1, static_cast<int>(std::lround(m_cameraFrameHeightPx * SCALE_FACTOR)));
    QRect frameRect(drawX, drawY, scaledW, scaledH);
    m_currentFrameRect = QRectF(frameRect);

    m_displayWidget->beginUpdate();
    m_displayWidget->setCurrentFrameRect(m_currentFrameRect);
    m_displayWidget->setCncPosition(cncXMm, cncYMm);

    if (!stitchFrame) {
        m_displayWidget->endUpdate();
        if (!m_posLabelTimer.isValid() || m_posLabelTimer.elapsed() >= 100) {
            m_posLabelTimer.restart();
            m_positionLabel->setText(QString("CNC: %1 mm, %2 mm")
                                         .arg(cncXMm, 0, 'f', 1)
                                         .arg(cncYMm, 0, 'f', 1));
        }
        return;
    }

    QImage scaledFrame = fastAreaDownscaleToRgb32(cameraFrame, scaledW, scaledH);
    if (scaledFrame.isNull()) {
        m_displayWidget->endUpdate();
        return;
    }

    if (alignToExisting && !m_tiles.isEmpty()) {
        int shiftX = 0;
        int shiftY = 0;
        if (alignFrameToMosaic(scaledFrame, drawX, drawY, velXMmPerSec, velYMmPerSec, shiftX, shiftY)) {
            drawX += shiftX;
            drawY += shiftY;
            frameRect = QRect(drawX, drawY, scaledW, scaledH);
            if (alignedShiftMmOut && scale > 0.0) {
                *alignedShiftMmOut = QPointF(shiftX / scale, shiftY / scale);
            }
        }
    }

    int startCol = std::max(0, frameRect.left() / TILE_SIZE);
    int endCol = std::min(m_cols - 1, frameRect.right() / TILE_SIZE);
    int startRow = std::max(0, frameRect.top() / TILE_SIZE);
    int endRow = std::min(m_rows - 1, frameRect.bottom() / TILE_SIZE);

    ensureCenterWeightLut(scaledW, scaledH);
    const int clampedMaxQ = std::clamp(maxQualityScore, 1, 255);

    for (int r = startRow; r <= endRow; ++r) {
        for (int c = startCol; c <= endCol; ++c) {
            auto key = qMakePair(r, c);

            // Lazy tile allocation
            if (!m_tiles.contains(key)) {
                int tw = std::min(TILE_SIZE, m_mosaicWidthPx - c * TILE_SIZE);
                int th = std::min(TILE_SIZE, m_mosaicHeightPx - r * TILE_SIZE);
                QImage img(tw, th, QImage::Format_RGB32);
                img.fill(Qt::white);
                m_tiles[key] = img;
                QImage cov(tw, th, QImage::Format_Grayscale8);
                cov.fill(0);
                m_tileCoverage[key] = cov;
            }

            QImage &tile = m_tiles[key];
            QImage &coverage = m_tileCoverage[key];
            int tileX = c * TILE_SIZE;
            int tileY = r * TILE_SIZE;
            QRect tileRect(tileX, tileY, tile.width(), tile.height());
            QRect intersection = frameRect.intersected(tileRect);
            if (intersection.isEmpty()) continue;

            int destX = intersection.x() - tileX;
            int destY = intersection.y() - tileY;
            int srcX = intersection.x() - frameRect.x();
            int srcY = intersection.y() - frameRect.y();
            int srcW = intersection.width();
            int srcH = intersection.height();

            blendIntoTile(tile, coverage, destX, destY, scaledFrame, srcX, srcY, srcW, srcH, clampedMaxQ);
            m_displayWidget->updateTile(r, c, tile, QRect(destX, destY, srcW, srcH));
        }
    }

    m_displayWidget->endUpdate();

    if (!m_posLabelTimer.isValid() || m_posLabelTimer.elapsed() >= 100) {
        m_posLabelTimer.restart();
        m_positionLabel->setText(QString("CNC: %1 mm, %2 mm")
                                     .arg(cncXMm, 0, 'f', 1)
                                     .arg(cncYMm, 0, 'f', 1));
    }
}

QPixmap MosaicPanel::createPreview(const QSize &size) const
{
    if (!m_displayWidget)
        return {};
    return m_displayWidget->createViewportPreview(size);
}

void MosaicPanel::ensureCenterWeightLut(int frameW, int frameH)
{
    if (frameW <= 0 || frameH <= 0)
        return;
    if (m_weightLutW == frameW && m_weightLutH == frameH)
        return;

    m_weightLutW = frameW;
    m_weightLutH = frameH;
    m_weightLutX.resize(frameW);
    m_weightLutY.resize(frameH);

    constexpr double kPi = 3.14159265358979323846;
    for (int x = 0; x < frameW; ++x) {
        m_weightLutX[x] = static_cast<float>(std::sin(kPi * (x + 0.5) / frameW));
    }
    for (int y = 0; y < frameH; ++y) {
        m_weightLutY[y] = static_cast<float>(std::sin(kPi * (y + 0.5) / frameH));
    }
}

namespace {

// Fast separable box high-pass filter (subtracts (2*rad+1) box average) to remove
// illumination gradients and vignetting before masked ZNCC alignment.
void highPassBox(const std::vector<float> &src, int w, int h, int rad, std::vector<float> &dst)
{
    dst.resize(static_cast<std::size_t>(w) * h);
    if (w <= 0 || h <= 0)
        return;

    std::vector<float> tmp(static_cast<std::size_t>(w) * h, 0.0f);
    std::vector<float> prefix(static_cast<std::size_t>(std::max(w, h)) + 1, 0.0f);

    // Horizontal pass
    for (int y = 0; y < h; ++y) {
        const float *row = src.data() + static_cast<std::size_t>(y) * w;
        float *out = tmp.data() + static_cast<std::size_t>(y) * w;
        prefix[0] = 0.0f;
        for (int x = 0; x < w; ++x) {
            prefix[x + 1] = prefix[x] + row[x];
        }
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - rad);
            const int x1 = std::min(w - 1, x + rad);
            out[x] = (prefix[x1 + 1] - prefix[x0]) / static_cast<float>(x1 - x0 + 1);
        }
    }

    // Vertical pass + subtract from original
    for (int x = 0; x < w; ++x) {
        prefix[0] = 0.0f;
        for (int y = 0; y < h; ++y) {
            prefix[y + 1] = prefix[y] + tmp[static_cast<std::size_t>(y) * w + x];
        }
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - rad);
            const int y1 = std::min(h - 1, y + rad);
            const float low = (prefix[y1 + 1] - prefix[y0]) / static_cast<float>(y1 - y0 + 1);
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            dst[idx] = src[idx] - low;
        }
    }
}

} // namespace

bool MosaicPanel::alignFrameToMosaic(const QImage &scaledFrame, int nominalDrawX, int nominalDrawY,
                                     double velXMmPerSec, double velYMmPerSec,
                                     int &shiftXOut, int &shiftYOut) const
{
    shiftXOut = 0;
    shiftYOut = 0;
    const int fw = scaledFrame.width();
    const int fh = scaledFrame.height();
    if (fw < 32 || fh < 32 || m_tiles.isEmpty()) {
        return false;
    }

    const double speed = std::hypot(velXMmPerSec, velYMmPerSec);
    int searchRx = 12;
    int searchRy = 12;
    if (speed > 0.15) {
        const double ux = std::abs(velXMmPerSec) / speed;
        const double uy = std::abs(velYMmPerSec) / speed;
        // Tight lag-compensated search window (~+/-20 mosaic px = +/-133 camera px along motion)
        // keeps per-frame optical alignment under ~1 ms during manual live moves.
        const double travelExtra = std::clamp(8.0 + 0.75 * speed, 8.0, 20.0);
        const int maxRx = std::min(24, fw / 4);
        const int maxRy = std::min(24, fh / 4);
        searchRx = std::clamp(static_cast<int>(std::lround(6.0 + travelExtra * ux)), 6, maxRx);
        searchRy = std::clamp(static_cast<int>(std::lround(6.0 + travelExtra * uy)), 6, maxRy);
    } else {
        searchRx = std::min(12, fw / 4);
        searchRy = std::min(12, fh / 4);
    }

    const int bufX0 = nominalDrawX - searchRx;
    const int bufY0 = nominalDrawY - searchRy;
    const int bufW = fw + 2 * searchRx;
    const int bufH = fh + 2 * searchRy;
    if (bufW <= 0 || bufH <= 0) {
        return false;
    }

    // Gather existing mosaic pixels and coverage over the search window.
    std::vector<float> mosGray(static_cast<std::size_t>(bufW) * bufH, 0.0f);
    std::vector<uint8_t> mosValid(static_cast<std::size_t>(bufW) * bufH, 0);
    double validSum = 0.0;
    int validTotal = 0;

    const QRect searchRect(bufX0, bufY0, bufW, bufH);
    const int startCol = std::max(0, searchRect.left() / TILE_SIZE);
    const int endCol = std::min(m_cols - 1, searchRect.right() / TILE_SIZE);
    const int startRow = std::max(0, searchRect.top() / TILE_SIZE);
    const int endRow = std::min(m_rows - 1, searchRect.bottom() / TILE_SIZE);

    for (int r = startRow; r <= endRow; ++r) {
        for (int c = startCol; c <= endCol; ++c) {
            const auto key = qMakePair(r, c);
            auto tileIt = m_tiles.constFind(key);
            auto covIt = m_tileCoverage.constFind(key);
            if (tileIt == m_tiles.constEnd() || covIt == m_tileCoverage.constEnd()) {
                continue;
            }
            const QImage &tile = tileIt.value();
            const QImage &cov = covIt.value();
            const int tileX = c * TILE_SIZE;
            const int tileY = r * TILE_SIZE;
            const QRect inter = searchRect.intersected(QRect(tileX, tileY, tile.width(), tile.height()));
            if (inter.isEmpty()) {
                continue;
            }

            for (int y = 0; y < inter.height(); ++y) {
                const int ty = inter.y() - tileY + y;
                const int by = inter.y() - bufY0 + y;
                const QRgb *tLine = reinterpret_cast<const QRgb *>(tile.constScanLine(ty));
                const uchar *cLine = cov.constScanLine(ty);
                float *mRow = mosGray.data() + static_cast<std::size_t>(by) * bufW;
                uint8_t *vRow = mosValid.data() + static_cast<std::size_t>(by) * bufW;
                const int bxStart = inter.x() - bufX0;
                const int txStart = inter.x() - tileX;
                for (int x = 0; x < inter.width(); ++x) {
                    if (cLine[txStart + x] >= 25) {
                        const QRgb px = tLine[txStart + x];
                        const float g = (77.0f * qRed(px) + 150.0f * qGreen(px) + 29.0f * qBlue(px)) * (1.0f / 256.0f);
                        mRow[bxStart + x] = g;
                        vRow[bxStart + x] = 1;
                        validSum += g;
                        ++validTotal;
                    }
                }
            }
        }
    }

    // Require enough existing mosaic coverage to anchor a match reliably.
    if (validTotal < (fw * fh) / 8) {
        return false;
    }

    // Fill uncovered mosaic pixels with valid mean before high-pass, and erode validity mask
    // so high-pass filtering never creates a fake edge along the empty-tile boundary.
    const float meanFill = static_cast<float>(validSum / std::max(1, validTotal));
    for (std::size_t i = 0; i < mosGray.size(); ++i) {
        if (!mosValid[i]) {
            mosGray[i] = meanFill;
        }
    }

    // Use a slightly broader high-pass radius at high speed (> 5 mm/s) so directional
    // motion blur doesn't wipe out correlation features.
    const int hpRad = (speed > 5.0) ? 7 : 4;
    std::vector<uint8_t> mosInterior(mosValid.size(), 0);
    for (int y = hpRad; y < bufH - hpRad; ++y) {
        for (int x = hpRad; x < bufW - hpRad; ++x) {
            if (mosValid[static_cast<std::size_t>(y) * bufW + x] &&
                mosValid[static_cast<std::size_t>(y - hpRad) * bufW + x] &&
                mosValid[static_cast<std::size_t>(y + hpRad) * bufW + x] &&
                mosValid[static_cast<std::size_t>(y) * bufW + (x - hpRad)] &&
                mosValid[static_cast<std::size_t>(y) * bufW + (x + hpRad)]) {
                mosInterior[static_cast<std::size_t>(y) * bufW + x] = 1;
            }
        }
    }

    // Build high-pass grayscale for both frame and mosaic patch.
    std::vector<float> frameGray(static_cast<std::size_t>(fw) * fh, 0.0f);
    for (int y = 0; y < fh; ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(scaledFrame.constScanLine(y));
        float *row = frameGray.data() + static_cast<std::size_t>(y) * fw;
        for (int x = 0; x < fw; ++x) {
            const QRgb px = line[x];
            row[x] = (77.0f * qRed(px) + 150.0f * qGreen(px) + 29.0f * qBlue(px)) * (1.0f / 256.0f);
        }
    }

    // Build 2x-downsampled buffers for fast coarse search (~4x fewer pixels, <0.5 ms total).
    const int cFw = fw / 2;
    const int cFh = fh / 2;
    const int cBufW = bufW / 2;
    const int cBufH = bufH / 2;
    const int cSearchRx = searchRx / 2;
    const int cSearchRy = searchRy / 2;
    if (cFw < 16 || cFh < 16 || cBufW <= cFw || cBufH <= cFh) {
        return false;
    }

    std::vector<float> cFrameGray(static_cast<std::size_t>(cFw) * cFh, 0.0f);
    for (int cy = 0; cy < cFh; ++cy) {
        const float *r0 = frameGray.data() + static_cast<std::size_t>(cy * 2) * fw;
        const float *r1 = r0 + fw;
        float *dst = cFrameGray.data() + static_cast<std::size_t>(cy) * cFw;
        for (int cx = 0; cx < cFw; ++cx) {
            const int x2 = cx * 2;
            dst[cx] = 0.25f * (r0[x2] + r0[x2 + 1] + r1[x2] + r1[x2 + 1]);
        }
    }

    std::vector<float> cMosGray(static_cast<std::size_t>(cBufW) * cBufH, meanFill);
    std::vector<uint8_t> cMosInterior(static_cast<std::size_t>(cBufW) * cBufH, 0);
    for (int cy = 0; cy < cBufH; ++cy) {
        const float *m0 = mosGray.data() + static_cast<std::size_t>(cy * 2) * bufW;
        const float *m1 = m0 + bufW;
        const uint8_t *v0 = mosInterior.data() + static_cast<std::size_t>(cy * 2) * bufW;
        const uint8_t *v1 = v0 + bufW;
        float *dstM = cMosGray.data() + static_cast<std::size_t>(cy) * cBufW;
        uint8_t *dstV = cMosInterior.data() + static_cast<std::size_t>(cy) * cBufW;
        for (int cx = 0; cx < cBufW; ++cx) {
            const int x2 = cx * 2;
            dstM[cx] = 0.25f * (m0[x2] + m0[x2 + 1] + m1[x2] + m1[x2 + 1]);
            dstV[cx] = (v0[x2] && v0[x2 + 1] && v1[x2] && v1[x2 + 1]) ? 1 : 0;
        }
    }

    const int cHpRad = std::max(2, hpRad / 2);
    std::vector<float> cFrameHp;
    std::vector<float> cMosHp;
    highPassBox(cFrameGray, cFw, cFh, cHpRad, cFrameHp);
    highPassBox(cMosGray, cBufW, cBufH, cHpRad, cMosHp);

    const int cMarginX = std::max(cHpRad + 1, cFw / 10);
    const int cMarginY = std::max(cHpRad + 1, cFh / 10);

    auto evalCoarseZncc = [&](int cdx, int cdy) -> float {
        float sumF = 0.0f, sumM = 0.0f;
        float sumFF = 0.0f, sumMM = 0.0f, sumFM = 0.0f;
        int n = 0;
        const int offX = cSearchRx + cdx;
        const int offY = cSearchRy + cdy;
        for (int y = cMarginY; y < cFh - cMarginY; y += 2) {
            const int my = offY + y;
            if (my < 0 || my >= cBufH) continue;
            const float *fRow = cFrameHp.data() + static_cast<std::size_t>(y) * cFw;
            const float *mRow = cMosHp.data() + static_cast<std::size_t>(my) * cBufW;
            const uint8_t *vRow = cMosInterior.data() + static_cast<std::size_t>(my) * cBufW;
            for (int x = cMarginX; x < cFw - cMarginX; x += 2) {
                const int mx = offX + x;
                if (mx < 0 || mx >= cBufW || !vRow[mx]) continue;
                const float fv = fRow[x];
                const float mv = mRow[mx];
                sumF += fv;
                sumM += mv;
                sumFF += fv * fv;
                sumMM += mv * mv;
                sumFM += fv * mv;
                ++n;
            }
        }
        if (n < 75) {
            return -2.0f;
        }
        const float invN = 1.0f / static_cast<float>(n);
        const float varF = sumFF - sumF * sumF * invN;
        const float varM = sumMM - sumM * sumM * invN;
        const float minVar = 8.0f * static_cast<float>(n);
        if (varF < minVar || varM < minVar) {
            return -2.0f;
        }
        const float cov = sumFM - sumF * sumM * invN;
        return cov / std::sqrt(varF * varM);
    };

    // Coarse grid search at half-res (step = 2 half-res px = 4 mosaic px).
    constexpr int cStep = 2;
    const int gxCount = (2 * cSearchRx) / cStep + 1;
    const int gyCount = (2 * cSearchRy) / cStep + 1;
    std::vector<float> scores(static_cast<std::size_t>(gxCount) * gyCount, -2.0f);

    float bestCoarse = -2.0f;
    int bestGx = -1;
    int bestGy = -1;
    for (int gy = 0; gy < gyCount; ++gy) {
        const int cdy = -cSearchRy + gy * cStep;
        for (int gx = 0; gx < gxCount; ++gx) {
            const int cdx = -cSearchRx + gx * cStep;
            const float corr = evalCoarseZncc(cdx, cdy);
            scores[static_cast<std::size_t>(gy) * gxCount + gx] = corr;
            if (corr > bestCoarse) {
                bestCoarse = corr;
                bestGx = gx;
                bestGy = gy;
            }
        }
    }

    if (bestGx < 0 || bestCoarse < 0.62f) {
        return false;
    }

    // Peak-to-second-peak ambiguity guard: reject periodic patterns (halftone dots / grids)
    // where a competing peak >= 8 mosaic px away is nearly as strong as the best peak.
    float secondBest = -2.0f;
    const int suppressCells = 2;
    for (int gy = 0; gy < gyCount; ++gy) {
        for (int gx = 0; gx < gxCount; ++gx) {
            if (std::abs(gx - bestGx) <= suppressCells && std::abs(gy - bestGy) <= suppressCells) {
                continue;
            }
            const float s = scores[static_cast<std::size_t>(gy) * gxCount + gx];
            if (s > secondBest) {
                secondBest = s;
            }
        }
    }
    if (secondBest > -1.5f && (bestCoarse - secondBest) < 0.05f) {
        return false;
    }

    // Only compute full-res high-pass once coarse search succeeds!
    std::vector<float> frameHp;
    std::vector<float> mosHp;
    highPassBox(frameGray, fw, fh, hpRad, frameHp);
    highPassBox(mosGray, bufW, bufH, hpRad, mosHp);

    const int marginX = std::max(hpRad + 2, fw / 10);
    const int marginY = std::max(hpRad + 2, fh / 10);

    auto evalFineZncc = [&](int dx, int dy, int stride) -> float {
        float sumF = 0.0f, sumM = 0.0f;
        float sumFF = 0.0f, sumMM = 0.0f, sumFM = 0.0f;
        int n = 0;
        const int offX = searchRx + dx;
        const int offY = searchRy + dy;
        for (int y = marginY; y < fh - marginY; y += stride) {
            const int my = offY + y;
            if (my < 0 || my >= bufH) continue;
            const float *fRow = frameHp.data() + static_cast<std::size_t>(y) * fw;
            const float *mRow = mosHp.data() + static_cast<std::size_t>(my) * bufW;
            const uint8_t *vRow = mosInterior.data() + static_cast<std::size_t>(my) * bufW;
            for (int x = marginX; x < fw - marginX; x += stride) {
                const int mx = offX + x;
                if (mx < 0 || mx >= bufW || !vRow[mx]) continue;
                const float fv = fRow[x];
                const float mv = mRow[mx];
                sumF += fv;
                sumM += mv;
                sumFF += fv * fv;
                sumMM += mv * mv;
                sumFM += fv * mv;
                ++n;
            }
        }
        const int minSamples = (stride >= 3) ? 140 : 280;
        if (n < minSamples) {
            return -2.0f;
        }
        const float invN = 1.0f / static_cast<float>(n);
        const float varF = sumFF - sumF * sumF * invN;
        const float varM = sumMM - sumM * sumM * invN;
        const float minVar = 10.24f * static_cast<float>(n);
        if (varF < minVar || varM < minVar) {
            return -2.0f;
        }
        const float cov = sumFM - sumF * sumM * invN;
        return cov / std::sqrt(varF * varM);
    };

    // Two-stage fine refinement around coarse peak:
    //   Stage 1: [-4..+4] step 2 (stride 3 -> 25 fast evals)
    //   Stage 2: [-1..+1] step 1 (stride 2 -> 9 precise evals)
    const int coarseDx = (-cSearchRx + bestGx * cStep) * 2;
    const int coarseDy = (-cSearchRy + bestGy * cStep) * 2;
    float bestMid = -2.0f;
    int midDx = coarseDx;
    int midDy = coarseDy;
    for (int dy = std::max(-searchRy, coarseDy - 4); dy <= std::min(searchRy, coarseDy + 4); dy += 2) {
        for (int dx = std::max(-searchRx, coarseDx - 4); dx <= std::min(searchRx, coarseDx + 4); dx += 2) {
            const float corr = evalFineZncc(dx, dy, 3);
            if (corr > bestMid) {
                bestMid = corr;
                midDx = dx;
                midDy = dy;
            }
        }
    }

    float bestFine = -2.0f;
    int bestDx = midDx;
    int bestDy = midDy;
    for (int dy = std::max(-searchRy, midDy - 1); dy <= std::min(searchRy, midDy + 1); ++dy) {
        for (int dx = std::max(-searchRx, midDx - 1); dx <= std::min(searchRx, midDx + 1); ++dx) {
            const float corr = evalFineZncc(dx, dy, 2);
            if (corr > bestFine) {
                bestFine = corr;
                bestDx = dx;
                bestDy = dy;
            }
        }
    }

    if (bestFine < 0.68f) {
        return false;
    }

    shiftXOut = bestDx;
    shiftYOut = bestDy;
    return true;
}

void MosaicPanel::blendIntoTile(QImage &tile, QImage &coverage,
                                int destX, int destY, const QImage &scaledRgb32,
                                int srcOffsetX, int srcOffsetY,
                                int regionW, int regionH, int maxQualityScore)
{
    if (regionW <= 0 || regionH <= 0 || scaledRgb32.isNull()) return;

    const int fullFrameW = scaledRgb32.width();
    const int fullFrameH = scaledRgb32.height();
    ensureCenterWeightLut(fullFrameW, fullFrameH);
    constexpr int kBlendBand = 12;
    const float maxQSpan = static_cast<float>(std::clamp(maxQualityScore, 1, 255) - 1);

    for (int y = 0; y < regionH; ++y) {
        if (destY + y >= tile.height()) break;
        const int fy = std::clamp(srcOffsetY + y, 0, fullFrameH - 1);
        const float wy = m_weightLutY[fy];
        const QRgb *srcLine = reinterpret_cast<const QRgb *>(scaledRgb32.constScanLine(fy)) + srcOffsetX;
        QRgb *tileLine = reinterpret_cast<QRgb *>(tile.scanLine(destY + y));
        uchar *covLine = coverage.scanLine(destY + y);

        for (int x = 0; x < regionW; ++x) {
            int dx = destX + x;
            if (dx >= tile.width()) break;
            const int fx = std::clamp(srcOffsetX + x, 0, fullFrameW - 1);
            const int newQ = std::clamp(
                static_cast<int>(std::lround(1.0f + maxQSpan * m_weightLutX[fx] * wy)),
                1, 255);
            const int prevQ = covLine[dx];

            if (prevQ == 0 || newQ >= prevQ + kBlendBand) {
                tileLine[dx] = srcLine[x];
                covLine[dx] = static_cast<uchar>(newQ);
            } else if (newQ > prevQ - kBlendBand) {
                // Smooth midpoint feathering only within the narrow seam band
                const int alpha = ((newQ - (prevQ - kBlendBand)) * 256) / (2 * kBlendBand);
                const int inv = 256 - alpha;
                const QRgb dst = tileLine[dx];
                const QRgb src = srcLine[x];
                const int r = (qRed(dst) * inv + qRed(src) * alpha + 128) >> 8;
                const int g = (qGreen(dst) * inv + qGreen(src) * alpha + 128) >> 8;
                const int b = (qBlue(dst) * inv + qBlue(src) * alpha + 128) >> 8;
                tileLine[dx] = qRgb(r, g, b);
                if (newQ > prevQ) {
                    covLine[dx] = static_cast<uchar>(newQ);
                }
            }
        }
    }
}

void MosaicPanel::onMosaicClicked(double imgX, double imgY)
{
    double mmX = imgX / (m_calibrationPxPerMm * SCALE_FACTOR);
    double mmY = imgY / (m_calibrationPxPerMm * SCALE_FACTOR);
    emit requestMove(mmX, mmY);
}

void MosaicPanel::onSelectionsChanged(const QVector<QRectF> &qrectfList)
{
    QVector<QRectF> mmRects;
    for (const auto &r : qrectfList) {
        double x1 = r.x() / (m_calibrationPxPerMm * SCALE_FACTOR);
        double y1 = r.y() / (m_calibrationPxPerMm * SCALE_FACTOR);
        double x2 = r.right() / (m_calibrationPxPerMm * SCALE_FACTOR);
        double y2 = r.bottom() / (m_calibrationPxPerMm * SCALE_FACTOR);
        mmRects.append(QRectF(QPointF(std::min(x1, x2), std::min(y1, y2)),
                              QPointF(std::max(x1, x2), std::max(y1, y2))));
    }
    emit selectionsChanged(mmRects);

    // Emit as scan request for the last selection
    if (!mmRects.isEmpty()) {
        const auto &last = mmRects.last();
            qDebug("[DEBUG] MosaicPanel emitting requestScan: xMin=%f yMin=%f xMax=%f yMax=%f", last.left(), last.top(), last.right(), last.bottom());
        emit requestScan(last.left(), last.top(), last.right(), last.bottom());
    }
}

void MosaicPanel::onMosaicMouseMoved(double imgX, double imgY)
{
    if (m_calibrationPxPerMm > 0) {
        const bool inBounds = (imgX >= 0.0 && imgX <= m_mosaicWidthPx &&
                               imgY >= 0.0 && imgY <= m_mosaicHeightPx);
        double mmX = imgX / (m_calibrationPxPerMm * SCALE_FACTOR);
        double mmY = imgY / (m_calibrationPxPerMm * SCALE_FACTOR);
        if (m_cursorLabel) {
            m_cursorLabel->setText(QString("Cursor: %1 mm, %2 mm")
                                       .arg(mmX, 0, 'f', 2)
                                       .arg(mmY, 0, 'f', 2));
        }
        emit cursorMoved(imgX, imgY, mmX, mmY, inBounds);
    }
}

void MosaicPanel::onWaypointMoved(const QString &waypointId, double imgX, double imgY)
{
    if (m_calibrationPxPerMm <= 0.0 || waypointId.isEmpty()) {
        return;
    }
    const double scale = m_calibrationPxPerMm * SCALE_FACTOR;
    double mmX = std::clamp(imgX / scale, 0.0, m_stageWidthMm);
    double mmY = std::clamp(imgY / scale, 0.0, m_stageHeightMm);
    emit waypointMoved(waypointId, mmX, mmY);
}
