#include "MovingObjectTracker.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <queue>

namespace {

constexpr int kHistoryLagFrames = 5;

QColor colorForTrackId(int id)
{
    const int hue = (id * 67 + 20) % 360;
    return QColor::fromHsv(hue, 220, 250);
}

void despeckle3x3(const std::vector<uint8_t> &src, std::vector<uint8_t> &dst, int w, int h)
{
    dst.assign(static_cast<size_t>(w) * h, 0);
    for (int y = 1; y < h - 1; ++y) {
        const uint8_t *rPrev = src.data() + static_cast<size_t>(y - 1) * w;
        const uint8_t *rCurr = src.data() + static_cast<size_t>(y) * w;
        const uint8_t *rNext = src.data() + static_cast<size_t>(y + 1) * w;
        uint8_t *out = dst.data() + static_cast<size_t>(y) * w;
        for (int x = 1; x < w - 1; ++x) {
            if (!rCurr[x]) continue;
            const int neighbors = rPrev[x - 1] + rPrev[x] + rPrev[x + 1] +
                                  rCurr[x - 1] +            rCurr[x + 1] +
                                  rNext[x - 1] + rNext[x] + rNext[x + 1];
            if (neighbors >= 2) {
                out[x] = 1;
            }
        }
    }
}

void dilate3x3(const std::vector<uint8_t> &src, std::vector<uint8_t> &dst, int w, int h)
{
    dst.assign(static_cast<size_t>(w) * h, 0);
    for (int y = 1; y < h - 1; ++y) {
        const uint8_t *rPrev = src.data() + static_cast<size_t>(y - 1) * w;
        const uint8_t *rCurr = src.data() + static_cast<size_t>(y) * w;
        const uint8_t *rNext = src.data() + static_cast<size_t>(y + 1) * w;
        uint8_t *out = dst.data() + static_cast<size_t>(y) * w;
        for (int x = 1; x < w - 1; ++x) {
            if (rCurr[x] || rCurr[x - 1] || rCurr[x + 1] ||
                rPrev[x] || rNext[x] ||
                rPrev[x - 1] || rPrev[x + 1] || rNext[x - 1] || rNext[x + 1]) {
                out[x] = 1;
            }
        }
    }
}

void erodeCross3x3(const std::vector<uint8_t> &src, std::vector<uint8_t> &dst, int w, int h)
{
    dst.assign(static_cast<size_t>(w) * h, 0);
    for (int y = 1; y < h - 1; ++y) {
        const uint8_t *rPrev = src.data() + static_cast<size_t>(y - 1) * w;
        const uint8_t *rCurr = src.data() + static_cast<size_t>(y) * w;
        const uint8_t *rNext = src.data() + static_cast<size_t>(y + 1) * w;
        uint8_t *out = dst.data() + static_cast<size_t>(y) * w;
        for (int x = 1; x < w - 1; ++x) {
            if (rCurr[x] && rCurr[x - 1] && rCurr[x + 1] && rPrev[x] && rNext[x]) {
                out[x] = 1;
            }
        }
    }
}

} // namespace

void MovingObjectTracker::reset()
{
    m_initialized = false;
    m_gridW = 0;
    m_gridH = 0;
    m_bg.clear();
    m_grayHistory.clear();
    m_tracks.clear();
    m_confirmed.clear();
    m_visibleCount = 0;
    m_occludedCount = 0;
    m_nextId = 1;
}

void MovingObjectTracker::extractDownsampledGray(const QImage &image,
                                                 std::vector<uint8_t> &grayOut,
                                                 int &gridW, int &gridH, int &scale) const
{
    const int fullW = image.width();
    const int fullH = image.height();
    // 2x downsampling (640x512 from 1280x1024) preserves small organisms while staying <2 ms/frame.
    scale = (fullW >= 640 && fullH >= 480) ? 2 : 1;
    gridW = std::max(1, fullW / scale);
    gridH = std::max(1, fullH / scale);
    grayOut.assign(static_cast<size_t>(gridW) * gridH, 0);

    const QImage rgb = (image.format() == QImage::Format_RGB888 ||
                        image.format() == QImage::Format_BGR888 ||
                        image.format() == QImage::Format_Grayscale8)
                           ? image
                           : image.convertToFormat(QImage::Format_RGB888);

    const auto fmt = rgb.format();
    const int blockPixels = scale * scale;

    for (int gy = 0; gy < gridH; ++gy) {
        uint8_t *dstRow = grayOut.data() + static_cast<size_t>(gy) * gridW;
        const int y0 = gy * scale;
        for (int gx = 0; gx < gridW; ++gx) {
            const int x0 = gx * scale;
            int sum = 0;
            for (int dy = 0; dy < scale; ++dy) {
                const uchar *row = rgb.constScanLine(y0 + dy);
                if (fmt == QImage::Format_RGB888) {
                    const uchar *p = row + x0 * 3;
                    for (int dx = 0; dx < scale; ++dx) {
                        sum += (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
                        p += 3;
                    }
                } else if (fmt == QImage::Format_BGR888) {
                    const uchar *p = row + x0 * 3;
                    for (int dx = 0; dx < scale; ++dx) {
                        sum += (p[2] * 77 + p[1] * 150 + p[0] * 29) >> 8;
                        p += 3;
                    }
                } else {
                    const uchar *p = row + x0;
                    for (int dx = 0; dx < scale; ++dx) {
                        sum += p[dx];
                    }
                }
            }
            dstRow[gx] = static_cast<uint8_t>(sum / blockPixels);
        }
    }
}

void MovingObjectTracker::cleanMask(const std::vector<uint8_t> &src,
                                    std::vector<uint8_t> &dst,
                                    int w, int h) const
{
    std::vector<uint8_t> tmp1;
    std::vector<uint8_t> tmp2;
    // Despeckle kills isolated sensor noise without erasing small organisms;
    // closing bridges translucent interiors and nearby fragments.
    despeckle3x3(src, tmp1, w, h);
    dilate3x3(tmp1, tmp2, w, h);
    erodeCross3x3(tmp2, dst, w, h);
}

std::vector<MovingObjectTracker::BlobDetection>
MovingObjectTracker::extractBlobs(const std::vector<uint8_t> &mask,
                                  const std::vector<uint8_t> &gray,
                                  const std::vector<uint8_t> &lagGray,
                                  int w, int h, int scale, int motionThresh) const
{
    std::vector<BlobDetection> blobs;
    std::vector<uint8_t> visited(static_cast<size_t>(w) * h, 0);
    std::queue<int> q;

    const double cellArea = static_cast<double>(scale * scale);
    const int minCells = std::max(3, static_cast<int>(std::ceil(m_config.minAreaPx / cellArea)));
    const int maxCells = std::max(minCells, static_cast<int>(std::floor(m_config.maxAreaPx / cellArea)));
    const bool hasLag = (lagGray.size() == gray.size());

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int idx0 = y * w + x;
            if (!mask[idx0] || visited[idx0]) {
                continue;
            }

            visited[idx0] = 1;
            q.push(idx0);

            int count = 0;
            int movingCells = 0;
            int minX = x, maxX = x, minY = y, maxY = y;
            double sumX = 0.0, sumY = 0.0, sumI = 0.0;

            while (!q.empty()) {
                const int idx = q.front();
                q.pop();
                const int cy = idx / w;
                const int cx = idx - cy * w;

                ++count;
                if (hasLag &&
                    std::abs(static_cast<int>(gray[idx]) - static_cast<int>(lagGray[idx])) >= motionThresh) {
                    ++movingCells;
                }
                if (cx < minX) minX = cx;
                if (cx > maxX) maxX = cx;
                if (cy < minY) minY = cy;
                if (cy > maxY) maxY = cy;
                sumX += cx;
                sumY += cy;
                sumI += gray[idx];

                for (int ny = std::max(0, cy - 1); ny <= std::min(h - 1, cy + 1); ++ny) {
                    for (int nx = std::max(0, cx - 1); nx <= std::min(w - 1, cx + 1); ++nx) {
                        const int nidx = ny * w + nx;
                        if (mask[nidx] && !visited[nidx]) {
                            visited[nidx] = 1;
                            q.push(nidx);
                        }
                    }
                }
            }

            if (count < minCells || count > maxCells) {
                continue;
            }

            BlobDetection blob;
            const double halfScale = 0.5 * scale;
            blob.bbox = QRectF(minX * scale, minY * scale,
                               (maxX - minX + 1) * scale,
                               (maxY - minY + 1) * scale);
            blob.centroid = QPointF((sumX / count) * scale + halfScale,
                                    (sumY / count) * scale + halfScale);
            blob.areaPx = count * cellArea;
            blob.meanIntensity = sumI / count;
            blob.hasTemporalMotion = !hasLag || (movingCells >= std::max(2, count / 14));
            blobs.push_back(blob);
        }
    }

    return blobs;
}

void MovingObjectTracker::captureOrUpdateTemplate(InternalTrack &entry,
                                                  const std::vector<uint8_t> &gray,
                                                  int w, int h, int scale,
                                                  float blendAlpha) const
{
    const QRectF &bb = entry.obj.bbox;
    // Pad the crop slightly around the object so the contrast boundary is captured.
    const int padCells = 3;
    const int boxWCells = std::max(8, static_cast<int>(std::round(bb.width() / scale)) + 2 * padCells);
    const int boxHCells = std::max(8, static_cast<int>(std::round(bb.height() / scale)) + 2 * padCells);

    // Keep template grid compact (<= 20x20 samples) so NCC search stays <0.15 ms per track.
    int step = 1;
    while (std::max(boxWCells / step, boxHCells / step) > 20) {
        ++step;
    }
    const int tw = std::clamp(boxWCells / step, 7, 20);
    const int th = std::clamp(boxHCells / step, 7, 20);

    const int cx = static_cast<int>(std::round(entry.obj.position.x() / scale));
    const int cy = static_cast<int>(std::round(entry.obj.position.y() / scale));
    const int halfW = (tw - 1) * step / 2;
    const int halfH = (th - 1) * step / 2;
    if (cx - halfW < 0 || cx + halfW >= w || cy - halfH < 0 || cy + halfH >= h) {
        return;
    }

    const size_t n = static_cast<size_t>(tw) * th;
    std::vector<float> curRaw(n);
    double sum = 0.0;
    for (int ty = 0; ty < th; ++ty) {
        const int gy = cy - halfH + ty * step;
        const uint8_t *row = gray.data() + static_cast<size_t>(gy) * w;
        for (int tx = 0; tx < tw; ++tx) {
            const int gx = cx - halfW + tx * step;
            const float val = static_cast<float>(row[gx]);
            curRaw[static_cast<size_t>(ty) * tw + tx] = val;
            sum += val;
        }
    }

    auto &t = entry.tmpl;
    const bool sameShape = (t.valid && t.w == tw && t.h == th && t.cellStep == step && t.raw.size() == n);
    if (!sameShape || blendAlpha >= 0.99f) {
        t.w = tw;
        t.h = th;
        t.cellStep = step;
        t.raw = std::move(curRaw);
    } else {
        for (size_t i = 0; i < n; ++i) {
            t.raw[i] = (1.0f - blendAlpha) * t.raw[i] + blendAlpha * curRaw[i];
        }
    }

    // Recompute zero-mean unit-norm patch for fast dot-product NCC.
    double mean = 0.0;
    for (float v : t.raw) mean += v;
    mean /= static_cast<double>(n);

    t.patch.resize(n);
    double sqSum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const float d = t.raw[i] - static_cast<float>(mean);
        t.patch[i] = d;
        sqSum += static_cast<double>(d) * d;
    }
    t.stddev = std::sqrt(sqSum / static_cast<double>(n));
    if (sqSum > 1e-3 && t.stddev >= 3.0) {
        const float invNorm = static_cast<float>(1.0 / std::sqrt(sqSum));
        for (float &v : t.patch) v *= invNorm;
        t.valid = true;
    } else {
        t.valid = false;
    }
}

bool MovingObjectTracker::searchTemplateNCC(const InternalTrack &entry,
                                            const std::vector<uint8_t> &gray,
                                            int w, int h, int scale,
                                            const QPointF &centerFullPx,
                                            double searchRadiusFullPx,
                                            double minScore,
                                            QPointF &bestCenterFullPx,
                                            double &bestScore) const
{
    const auto &t = entry.tmpl;
    if (!t.valid || t.w <= 0 || t.h <= 0) {
        return false;
    }

    const int tw = t.w;
    const int th = t.h;
    const int step = t.cellStep;
    const size_t n = static_cast<size_t>(tw) * th;
    const int halfW = (tw - 1) * step / 2;
    const int halfH = (th - 1) * step / 2;

    const int cx0 = static_cast<int>(std::round(centerFullPx.x() / scale));
    const int cy0 = static_cast<int>(std::round(centerFullPx.y() / scale));
    const int radCells = std::clamp(static_cast<int>(std::ceil(searchRadiusFullPx / scale)), 4, 90);

    const int minCx = std::max(halfW, cx0 - radCells);
    const int maxCx = std::min(w - 1 - halfW, cx0 + radCells);
    const int minCy = std::max(halfH, cy0 - radCells);
    const int maxCy = std::min(h - 1 - halfH, cy0 + radCells);
    if (minCx > maxCx || minCy > maxCy) {
        return false;
    }

    auto evalAt = [&](int cx, int cy, int sampleStride) -> double {
        double sumI = 0.0;
        double sumI2 = 0.0;
        double dot = 0.0;
        int cnt = 0;
        for (int ty = 0; ty < th; ty += sampleStride) {
            const int gy = cy - halfH + ty * step;
            const uint8_t *row = gray.data() + static_cast<size_t>(gy) * w;
            const float *tRow = t.patch.data() + static_cast<size_t>(ty) * tw;
            for (int tx = 0; tx < tw; tx += sampleStride) {
                const double iv = static_cast<double>(row[cx - halfW + tx * step]);
                sumI += iv;
                sumI2 += iv * iv;
                dot += iv * static_cast<double>(tRow[tx]);
                ++cnt;
            }
        }
        if (cnt <= 1) return -1.0;
        const double var = sumI2 - (sumI * sumI) / static_cast<double>(cnt);
        if (var < 9.0 * cnt) { // reject flat featureless patches
            return -1.0;
        }
        // When sampleStride == 1, t.patch is already zero-mean & unit-norm, so dot / sqrt(var) == exact NCC.
        if (sampleStride == 1) {
            return dot / std::sqrt(var);
        }
        // For subsampled coarse search, normalize template subset norm too.
        double tSum = 0.0, tSum2 = 0.0;
        for (int ty = 0; ty < th; ty += sampleStride) {
            const float *tRow = t.patch.data() + static_cast<size_t>(ty) * tw;
            for (int tx = 0; tx < tw; tx += sampleStride) {
                const double tv = static_cast<double>(tRow[tx]);
                tSum += tv;
                tSum2 += tv * tv;
            }
        }
        const double tVar = tSum2 - (tSum * tSum) / static_cast<double>(cnt);
        if (tVar <= 1e-9) return -1.0;
        const double cov = dot - (sumI * tSum) / static_cast<double>(cnt);
        return cov / std::sqrt(var * tVar);
    };

    // Coarse-to-fine search: 2-cell stride coarse pass, then 1-cell exact refinement.
    const int coarseStep = (radCells > 10) ? 2 : 1;
    const int coarseSampleStride = (tw >= 14 && th >= 14 && radCells > 12) ? 2 : 1;

    double bestCoarse = -2.0;
    int bestCx = cx0;
    int bestCy = cy0;
    for (int cy = minCy; cy <= maxCy; cy += coarseStep) {
        for (int cx = minCx; cx <= maxCx; cx += coarseStep) {
            const double s = evalAt(cx, cy, coarseSampleStride);
            if (s > bestCoarse) {
                bestCoarse = s;
                bestCx = cx;
                bestCy = cy;
            }
        }
    }

    if (bestCoarse < minScore - 0.15) {
        return false;
    }

    // Fine 1-cell exact NCC pass around coarse peak.
    const int fMinX = std::max(minCx, bestCx - coarseStep - 1);
    const int fMaxX = std::min(maxCx, bestCx + coarseStep + 1);
    const int fMinY = std::max(minCy, bestCy - coarseStep - 1);
    const int fMaxY = std::min(maxCy, bestCy + coarseStep + 1);

    double bestFine = -2.0;
    int fineCx = bestCx;
    int fineCy = bestCy;
    for (int cy = fMinY; cy <= fMaxY; ++cy) {
        for (int cx = fMinX; cx <= fMaxX; ++cx) {
            const double s = evalAt(cx, cy, 1);
            if (s > bestFine) {
                bestFine = s;
                fineCx = cx;
                fineCy = cy;
            }
        }
    }

    if (bestFine < minScore) {
        return false;
    }

    bestScore = bestFine;
    bestCenterFullPx = QPointF(fineCx * scale + 0.5 * scale, fineCy * scale + 0.5 * scale);
    return true;
}

void MovingObjectTracker::updateTracks(const std::vector<BlobDetection> &detections,
                                       const std::vector<uint8_t> &gray,
                                       int gridW, int gridH, int scale,
                                       int fullW, int fullH,
                                       bool globalShift)
{
    const size_t nTracks = m_tracks.size();
    const size_t nDets = detections.size();

    // 1. Predict each track's next position using damped constant-velocity motion.
    std::vector<QPointF> predicted(nTracks);
    for (size_t i = 0; i < nTracks; ++i) {
        const auto &tr = m_tracks[i].obj;
        const double damp = tr.occluded ? 0.88 : 0.95;
        QPointF p(tr.position.x() + tr.velocity.x() * damp,
                  tr.position.y() + tr.velocity.y() * damp);
        p.setX(std::clamp(p.x(), 0.0, static_cast<double>(std::max(1, fullW - 1))));
        p.setY(std::clamp(p.y(), 0.0, static_cast<double>(std::max(1, fullH - 1))));
        predicted[i] = p;
    }

    // 2. Stage A: Match tracks to detected moving blobs (when not in a global stage shift).
    std::vector<bool> trackMatched(nTracks, false);
    std::vector<bool> detMatched(nDets, false);

    if (!globalShift && nDets > 0 && nTracks > 0) {
        struct MatchCand {
            size_t trackIdx;
            size_t detIdx;
            double cost;
        };
        std::vector<MatchCand> cands;
        cands.reserve(nTracks * nDets);

        const double baseGate = std::max(15.0, m_config.maxMatchDistPx);
        for (size_t ti = 0; ti < nTracks; ++ti) {
            const auto &tr = m_tracks[ti].obj;
            const double gate = baseGate * (1.0 + 0.04 * std::min(tr.missedFrames, 25));
            const double trRadius = std::sqrt(std::max(1.0, tr.areaPx));
            const double trSpeed = std::hypot(tr.velocity.x(), tr.velocity.y());
            for (size_t di = 0; di < nDets; ++di) {
                const auto &det = detections[di];
                const double dist = std::hypot(det.centroid.x() - predicted[ti].x(),
                                               det.centroid.y() - predicted[ti].y());
                if (dist > gate) {
                    continue;
                }
                const double detRadius = std::sqrt(std::max(1.0, det.areaPx));
                const double sizeDiff = std::abs(detRadius - trRadius);
                const double intenDiff = std::abs(det.meanIntensity - tr.meanIntensity);
                const double staticPenalty = (!det.hasTemporalMotion && trSpeed > 1.2) ? 50.0 : 0.0;
                const double cost = dist + 0.10 * intenDiff + 0.08 * sizeDiff + staticPenalty;
                cands.push_back({ti, di, cost});
            }
        }

        std::sort(cands.begin(), cands.end(),
                  [](const MatchCand &a, const MatchCand &b) { return a.cost < b.cost; });

        for (const auto &c : cands) {
            if (trackMatched[c.trackIdx] || detMatched[c.detIdx]) {
                continue;
            }
            trackMatched[c.trackIdx] = true;
            detMatched[c.detIdx] = true;

            auto &entry = m_tracks[c.trackIdx];
            auto &tr = entry.obj;
            const auto &det = detections[c.detIdx];

            const int dtFrames = std::max(1, tr.missedFrames + 1);
            const QPointF obsVel((det.centroid.x() - entry.lastObservedPos.x()) / dtFrames,
                                 (det.centroid.y() - entry.lastObservedPos.y()) / dtFrames);
            if (tr.hitCount <= 1) {
                tr.velocity = obsVel;
            } else {
                tr.velocity = QPointF(0.45 * obsVel.x() + 0.55 * tr.velocity.x(),
                                      0.45 * obsVel.y() + 0.55 * tr.velocity.y());
            }

            if (tr.occluded) {
                tr.position = det.centroid;
                tr.bbox = det.bbox;
            } else {
                tr.position = QPointF(0.70 * det.centroid.x() + 0.30 * tr.position.x(),
                                      0.70 * det.centroid.y() + 0.30 * tr.position.y());
                tr.bbox = QRectF(0.65 * det.bbox.x() + 0.35 * tr.bbox.x(),
                                 0.65 * det.bbox.y() + 0.35 * tr.bbox.y(),
                                 0.65 * det.bbox.width() + 0.35 * tr.bbox.width(),
                                 0.65 * det.bbox.height() + 0.35 * tr.bbox.height());
            }

            entry.lastObservedPos = det.centroid;
            entry.maxDispFromSpawn = std::max(
                entry.maxDispFromSpawn,
                std::hypot(tr.position.x() - entry.spawnPos.x(),
                           tr.position.y() - entry.spawnPos.y()));
            tr.areaPx = 0.5 * det.areaPx + 0.5 * tr.areaPx;
            tr.meanIntensity = 0.5 * det.meanIntensity + 0.5 * tr.meanIntensity;
            if (det.hasTemporalMotion || std::hypot(tr.velocity.x(), tr.velocity.y()) >= 0.8) {
                entry.motionlessFrames = 0;
            } else {
                entry.motionlessFrames += 1;
            }
            if (tr.hitCount >= m_config.minConfirmFrames || det.hasTemporalMotion) {
                tr.hitCount += 1;
            }
            tr.missedFrames = 0;
            tr.occluded = false;
            tr.templateLocked = false;
            tr.matchScore = 1.0;
            tr.trail.push_back(tr.position);
            while (static_cast<int>(tr.trail.size()) > m_config.maxTrailPoints) {
                tr.trail.pop_front();
            }

            // Capture or gently update visual appearance template whenever matched cleanly.
            if (tr.hitCount >= m_config.minConfirmFrames) {
                const float tmplAlpha = entry.tmpl.valid ? 0.08f : 1.0f;
                captureOrUpdateTemplate(entry, gray, gridW, gridH, scale, tmplAlpha);
            }
        }
    }

    // 3. Stage B: Visual NCC Template Rescue for unmatched confirmed tracks!
    //    Keeps objects locked even when they pause, move slowly, or right after a stage move.
    for (size_t ti = 0; ti < nTracks; ++ti) {
        if (trackMatched[ti]) {
            continue;
        }
        auto &entry = m_tracks[ti];
        auto &tr = entry.obj;
        if (tr.hitCount < m_config.minConfirmFrames || !entry.tmpl.valid) {
            continue;
        }

        const double baseRad = std::max(36.0, m_config.maxMatchDistPx * 0.75);
        const double searchRad = globalShift
            ? std::max(baseRad, 110.0)
            : std::min(150.0, baseRad * (1.0 + 0.04 * std::min(tr.missedFrames, 25)));
        const double minNcc = (tr.missedFrames > 10) ? 0.68 : 0.58;

        QPointF matchedCenter;
        double nccScore = 0.0;
        if (searchTemplateNCC(entry, gray, gridW, gridH, scale,
                              predicted[ti], searchRad, minNcc,
                              matchedCenter, nccScore)) {
            trackMatched[ti] = true;
            const int dtFrames = std::max(1, tr.missedFrames + 1);
            const QPointF obsVel((matchedCenter.x() - entry.lastObservedPos.x()) / dtFrames,
                                 (matchedCenter.y() - entry.lastObservedPos.y()) / dtFrames);
            if (!globalShift) {
                tr.velocity = QPointF(0.40 * obsVel.x() + 0.60 * tr.velocity.x(),
                                      0.40 * obsVel.y() + 0.60 * tr.velocity.y());
            } else {
                tr.velocity = QPointF(tr.velocity.x() * 0.5, tr.velocity.y() * 0.5);
            }
            const QPointF delta = matchedCenter - tr.position;
            tr.position = matchedCenter;
            tr.bbox.translate(delta);
            entry.lastObservedPos = matchedCenter;
            entry.maxDispFromSpawn = std::max(
                entry.maxDispFromSpawn,
                std::hypot(tr.position.x() - entry.spawnPos.x(),
                           tr.position.y() - entry.spawnPos.y()));
            tr.missedFrames = 0;
            tr.occluded = false;
            tr.templateLocked = true;
            tr.matchScore = nccScore;
            if (std::hypot(delta.x(), delta.y()) >= 1.5) {
                tr.trail.push_back(tr.position);
                while (static_cast<int>(tr.trail.size()) > m_config.maxTrailPoints) {
                    tr.trail.pop_front();
                }
            }
            // Only very gently refresh template when visual lock is super crisp (>=0.80)
            // so the template adapts to slow rotation without drifting onto background.
            if (nccScore >= 0.80 && !globalShift) {
                captureOrUpdateTemplate(entry, gray, gridW, gridH, scale, 0.03f);
            }
        }
    }

    // 4. Unmatched tracks: hold via approximate object permanence up to maxMissedFrames.
    std::vector<InternalTrack> survivors;
    survivors.reserve(m_tracks.size() + nDets);
    for (size_t ti = 0; ti < nTracks; ++ti) {
        if (trackMatched[ti]) {
            survivors.push_back(std::move(m_tracks[ti]));
            continue;
        }

        auto &entry = m_tracks[ti];
        auto &tr = entry.obj;
        tr.missedFrames += 1;
        tr.occluded = true;
        tr.templateLocked = false;
        tr.matchScore = 0.0;

        const bool isConfirmed = (tr.hitCount >= m_config.minConfirmFrames);
        const int maxAllowed = isConfirmed ? m_config.maxMissedFrames : 2;
        if (tr.missedFrames > maxAllowed) {
            continue;
        }

        const QPointF delta = predicted[ti] - tr.position;
        tr.position = predicted[ti];
        tr.bbox.translate(delta);
        tr.velocity = QPointF(tr.velocity.x() * 0.85, tr.velocity.y() * 0.85);
        survivors.push_back(std::move(entry));
    }

    // 5. Spawn new tentative tracks only for detections with real multi-frame motion
    //    that do not overlap an already-locked confirmed track.
    if (!globalShift) {
        for (size_t di = 0; di < nDets; ++di) {
            if (detMatched[di] || !detections[di].hasTemporalMotion) {
                continue;
            }
            const auto &det = detections[di];
            bool overlapsExisting = false;
            for (const auto &s : survivors) {
                if (s.obj.hitCount >= m_config.minConfirmFrames &&
                    s.obj.bbox.adjusted(-12, -12, 12, 12).contains(det.centroid)) {
                    overlapsExisting = true;
                    break;
                }
            }
            if (overlapsExisting) {
                continue;
            }

            InternalTrack entry;
            entry.obj.id = m_nextId++;
            entry.obj.color = colorForTrackId(entry.obj.id);
            entry.obj.position = det.centroid;
            entry.obj.velocity = QPointF(0.0, 0.0);
            entry.obj.bbox = det.bbox;
            entry.obj.areaPx = det.areaPx;
            entry.obj.meanIntensity = det.meanIntensity;
            entry.obj.hitCount = 1;
            entry.obj.missedFrames = 0;
            entry.obj.occluded = false;
            entry.obj.templateLocked = false;
            entry.obj.trail.push_back(det.centroid);
            entry.lastObservedPos = det.centroid;
            entry.spawnPos = det.centroid;
            entry.maxDispFromSpawn = 0.0;
            survivors.push_back(std::move(entry));
        }
    }

    m_tracks = std::move(survivors);

    // 6. Publish confirmed tracks sorted by ID.
    m_confirmed.clear();
    m_visibleCount = 0;
    m_occludedCount = 0;
    for (const auto &entry : m_tracks) {
        if (entry.obj.hitCount >= m_config.minConfirmFrames) {
            m_confirmed.push_back(entry.obj);
            if (entry.obj.occluded) {
                ++m_occludedCount;
            } else {
                ++m_visibleCount;
            }
        }
    }
    std::sort(m_confirmed.begin(), m_confirmed.end(),
              [](const TrackedObject &a, const TrackedObject &b) { return a.id < b.id; });
}

std::vector<TrackedObject> MovingObjectTracker::processFrame(const QImage &image,
                                                             bool stageMoved,
                                                             const QPointF &stageImageShiftPx)
{
    if (image.isNull() || image.width() <= 0 || image.height() <= 0) {
        return m_confirmed;
    }

    // Shift existing tracks by the expected stage-induced image displacement.
    const bool hasStageShift =
        std::hypot(stageImageShiftPx.x(), stageImageShiftPx.y()) >= 0.5;
    if (hasStageShift && !m_tracks.empty()) {
        const double maxX = static_cast<double>(std::max(1, image.width() - 1));
        const double maxY = static_cast<double>(std::max(1, image.height() - 1));
        for (auto &entry : m_tracks) {
            auto &tr = entry.obj;
            const QPointF oldPos = tr.position;
            tr.position.setX(std::clamp(tr.position.x() + stageImageShiftPx.x(), 0.0, maxX));
            tr.position.setY(std::clamp(tr.position.y() + stageImageShiftPx.y(), 0.0, maxY));
            const QPointF applied = tr.position - oldPos;
            tr.bbox.translate(applied);
            entry.lastObservedPos += applied;
            entry.spawnPos += applied;
            for (QPointF &pt : tr.trail) {
                pt += applied;
            }
        }
    }

    int gridW = 0, gridH = 0, scale = 2;
    extractDownsampledGray(image, m_grayBuf, gridW, gridH, scale);
    const size_t nPix = static_cast<size_t>(gridW) * gridH;

    if (!m_initialized || gridW != m_gridW || gridH != m_gridH || scale != m_scale) {
        m_gridW = gridW;
        m_gridH = gridH;
        m_scale = scale;
        m_bg.resize(nPix);
        for (size_t i = 0; i < nPix; ++i) {
            m_bg[i] = static_cast<float>(m_grayBuf[i]);
        }
        m_grayHistory.clear();
        m_grayHistory.push_back(m_grayBuf);
        m_initialized = true;
        m_tracks.clear();
        m_confirmed.clear();
        m_visibleCount = 0;
        m_occludedCount = 0;
        return m_confirmed;
    }

    // Compute foreground difference mask against slow adaptive background.
    m_maskBuf.assign(nPix, 0);
    const float thresh = static_cast<float>(std::clamp(m_config.diffThreshold, 2, 120));
    size_t fgCount = 0;
    for (size_t i = 0; i < nPix; ++i) {
        if (std::abs(static_cast<float>(m_grayBuf[i]) - m_bg[i]) >= thresh) {
            m_maskBuf[i] = 1;
            ++fgCount;
        }
    }

    const double fgRatio = static_cast<double>(fgCount) / static_cast<double>(std::max<size_t>(1, nPix));
    const bool globalShift = stageMoved || (fgRatio > 0.35);

    if (globalShift) {
        // Rapidly re-sync background during stage moves / lighting flashes, while
        // STILL running visual NCC template lock on confirmed tracks!
        constexpr float kFastAlpha = 0.50f;
        for (size_t i = 0; i < nPix; ++i) {
            m_bg[i] += kFastAlpha * (static_cast<float>(m_grayBuf[i]) - m_bg[i]);
        }
        updateTracks({}, m_grayBuf, gridW, gridH, scale, image.width(), image.height(), true);
        m_grayHistory.clear();
        m_grayHistory.push_back(m_grayBuf);
        return m_confirmed;
    }

    cleanMask(m_maskBuf, m_morphBuf, gridW, gridH);
    const int motionThresh = std::max(3, static_cast<int>(std::lround(thresh * 0.65)));
    const auto &lagGray = m_grayHistory.front();
    const auto detections = extractBlobs(m_morphBuf, m_grayBuf, lagGray, gridW, gridH, scale, motionThresh);
    updateTracks(detections, m_grayBuf, gridW, gridH, scale, image.width(), image.height(), false);

    // Protect confirmed tracks from dissolving into the background too quickly
    // when an organism pauses briefly, while allowing stationary Frame-1 ghosts to fade.
    std::vector<uint8_t> protectedCells(nPix, 0);
    for (const auto &entry : m_tracks) {
        if (entry.obj.hitCount < m_config.minConfirmFrames ||
            entry.maxDispFromSpawn < 10.0 ||
            entry.motionlessFrames > 180) {
            continue;
        }
        const auto &tr = entry.obj;
        const int x0 = std::clamp(static_cast<int>(tr.bbox.left()) / scale - 2, 0, gridW - 1);
        const int x1 = std::clamp(static_cast<int>(tr.bbox.right()) / scale + 2, 0, gridW - 1);
        const int y0 = std::clamp(static_cast<int>(tr.bbox.top()) / scale - 2, 0, gridH - 1);
        const int y1 = std::clamp(static_cast<int>(tr.bbox.bottom()) / scale + 2, 0, gridH - 1);
        for (int y = y0; y <= y1; ++y) {
            uint8_t *row = protectedCells.data() + static_cast<size_t>(y) * gridW;
            for (int x = x0; x <= x1; ++x) {
                row[x] = 1;
            }
        }
    }

    const float normalAlpha = std::clamp(m_config.bgAlpha, 0.002f, 0.25f);
    const float slowAlpha = normalAlpha * 0.05f;
    for (size_t i = 0; i < nPix; ++i) {
        const float a = protectedCells[i] ? slowAlpha : normalAlpha;
        m_bg[i] += a * (static_cast<float>(m_grayBuf[i]) - m_bg[i]);
    }

    m_grayHistory.push_back(m_grayBuf);
    while (static_cast<int>(m_grayHistory.size()) > kHistoryLagFrames) {
        m_grayHistory.pop_front();
    }

    return m_confirmed;
}
