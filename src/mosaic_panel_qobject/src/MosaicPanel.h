#ifndef MOSAICPANEL_H
#define MOSAICPANEL_H

#include <QWidget>
#include <QImage>
#include <QLabel>
#include <QScrollBar>
#include <QMap>
#include <QPair>
#include <QRectF>
#include <QElapsedTimer>

#include "MosaicWidget.h"

struct StageWaypoint {
    QString id;
    QString name;
    double xMm = 0.0;
    double yMm = 0.0;
};

class MosaicPanel : public QWidget
{
    Q_OBJECT
public:
    static constexpr int TILE_SIZE = 512;
    static constexpr double SCALE_FACTOR = 0.15;

    MosaicPanel(double stageWidthMm, double stageHeightMm,
                double rulerCalibrationPxPerMm, QWidget *parent = nullptr);

    void clearMosaic();
    void updateMosaic(const QImage &cameraFrame, double cncXMm, double cncYMm,
                      bool stitchFrame = true,
                      int maxQualityScore = 255,
                      bool alignToExisting = false,
                      double velXMmPerSec = 0.0,
                      double velYMmPerSec = 0.0,
                      QPointF *alignedShiftMmOut = nullptr);
    void setCncPosition(double xMm, double yMm);
    // Highlights scan regions given in stage millimetres and feeds them to the
    // scan configuration panel through selectionsChanged().
    void setScanSelectionsMm(const QVector<QRectF> &mmRects);
    void setStageCircles(const QVector<std::tuple<double, double, double>> &circlesMm);
    void setStageWaypoints(const QVector<StageWaypoint> &waypointsMm);
    QPixmap createPreview(const QSize &size) const;
    MosaicWidget *displayWidget() const;

signals:
    void requestMove(double x, double y);
    void requestScan(double xMin, double yMin, double xMax, double yMax);
    void selectionsChanged(const QVector<QRectF> &mmRects);
    void waypointMoved(const QString &waypointId, double xMm, double yMm);
    void waypointDeleteRequested(const QString &waypointId);
    void cursorMoved(double imgX, double imgY, double mmX, double mmY, bool inBounds);

private slots:
    void onMosaicClicked(double imgX, double imgY);
    void onSelectionsChanged(const QVector<QRectF> &qrectfList);
    void onMosaicMouseMoved(double imgX, double imgY);
    void onWaypointMoved(const QString &waypointId, double imgX, double imgY);

private:
    void ensureCenterWeightLut(int frameW, int frameH);
    bool alignFrameToMosaic(const QImage &scaledFrame, int nominalDrawX, int nominalDrawY,
                            double velXMmPerSec, double velYMmPerSec,
                            int &shiftXOut, int &shiftYOut) const;
    void blendIntoTile(QImage &tile, QImage &coverage, int destX, int destY,
                       const QImage &scaledRgb32, int srcOffsetX, int srcOffsetY,
                       int regionW, int regionH, int maxQualityScore);

    double m_stageWidthMm;
    double m_stageHeightMm;
    double m_calibrationPxPerMm;
    int m_mosaicWidthPx;
    int m_mosaicHeightPx;
    int m_cols;
    int m_rows;

    MosaicWidget *m_displayWidget = nullptr;
    QLabel *m_positionLabel = nullptr;
    QLabel *m_cursorLabel = nullptr;

    QMap<QPair<int,int>, QImage> m_tiles;
    QMap<QPair<int,int>, QImage> m_tileCoverage;
    QRectF m_currentFrameRect;

    int m_cameraFrameWidthPx = 0;
    int m_cameraFrameHeightPx = 0;
    int m_weightLutW = 0;
    int m_weightLutH = 0;
    QVector<float> m_weightLutX;
    QVector<float> m_weightLutY;
    QElapsedTimer m_posLabelTimer;
};

#endif // MOSAICPANEL_H
