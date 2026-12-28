#ifndef MOSAICWIDGET_H
#define MOSAICWIDGET_H

#include <QWidget>
#include <QElapsedTimer>
#include <QImage>
#include <QMap>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QScrollBar>
#include <QPair>
#include <QString>
#include <QTimer>

struct MosaicWaypointMarker {
    QString id;
    QString name;
    QPointF imagePos;
};

class MosaicWidget : public QWidget
{
    Q_OBJECT
public:
    explicit MosaicWidget(QWidget *parent = nullptr);

    void setupScrollbars(QScrollBar *hBar, QScrollBar *vBar);
    void setStageSize(double widthMm, double heightMm);
    void setCalibration(double pxPerMm);
    void setGridSize(int width, int height);
    void setCurrentFrameRect(const QRectF &rect);
    void setCncPosition(double xMm, double yMm);
    void setOverlayCircles(const QVector<QPair<QPointF, double>> &circles);
    void setWaypoints(const QVector<MosaicWaypointMarker> &waypoints);
    // Replaces the scan selections with mosaic-image rectangles.
    void setSelections(const QVector<QRectF> &imageRects);
    QVector<QRectF> selections() const { return m_selectedRects; }
    bool removeActiveSelection();
    bool deleteActiveWaypoint();
    QString activeWaypointId() const { return m_activeWaypointId; }
    void resetMosaic(int width, int height, int tileSize);
    void updateTile(int row, int col, const QImage &image, const QRect &dirtyLocalRect = QRect());
    void beginUpdate();
    void endUpdate();
    QPointF widgetToImageCoords(const QPointF &widgetPos) const;
    QPointF imageToWidgetCoords(const QPointF &imagePos) const;
    void fitToWindow();
    QPixmap createViewportPreview(const QSize &size) const;

signals:
    void clicked(double imgX, double imgY);
    void selectionsChanged(const QVector<QRectF> &rects);
    void mouseMoved(double imgX, double imgY);
    void selectionMade(double x, double y, double w, double h);
    void waypointMoved(const QString &waypointId, double imgX, double imgY);
    void waypointDeleteRequested(const QString &waypointId);
    void toggleViewRequested();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;

private:
    enum class RectHandle {
        None,
        Move,
        Left,
        Right,
        Top,
        Bottom,
        TopLeft,
        TopRight,
        BottomLeft,
        BottomRight
    };

    struct RectHit {
        int index = -1;
        RectHandle handle = RectHandle::None;
    };

    double minZoomFactor() const;
    void doZoom(int direction, QPointF center = QPointF());
    void clampPanOffset();
    void updateScrollbars();
    void drawAxes(QPainter &painter);
    void drawSelectionHandles(QPainter &painter);
    RectHit hitTestSelection(const QPointF &widgetPos) const;
    int hitTestWaypointIndex(const QPointF &widgetPos) const;
    QString hitTestWaypoint(const QPointF &widgetPos) const;
    static Qt::CursorShape cursorForHandle(RectHandle handle);

    QMap<QPair<int,int>, QImage> m_tiles;
    QImage m_overviewImage;
    double m_overviewScale = 1.0;
    int m_tileSize = 32768;
    int m_totalWidth = 0;
    int m_totalHeight = 0;
    int m_gridWidth = 0;
    int m_gridHeight = 0;

    double m_zoomFactor = 1.0;
    QPointF m_panOffset;
    QPointF m_lastMousePos;

    bool m_isPanning = false;
    bool m_isSelecting = false;
    bool m_isEditingRect = false;
    bool m_isDraggingWaypoint = false;
    int m_dragWaypointIndex = -1;
    QString m_activeWaypointId;
    QPointF m_dragWaypointStartImgPos;
    QPointF m_dragWaypointOrigImgPos;
    int m_activeRectIndex = -1;
    RectHandle m_editHandle = RectHandle::None;
    QPointF m_editStartImgPos;
    QRectF m_editOriginalRect;

    double m_stageWidthMm = 0;
    double m_stageHeightMm = 0;
    double m_calibrationPxPerMm = 0;

    QRectF m_currentFrameRect;
    QPointF m_cncImagePos;  // CNC position in mosaic image coords
    QVector<QRectF> m_selectedRects;
    QVector<QPair<QPointF, double>> m_overlayCircles;
    QVector<MosaicWaypointMarker> m_waypoints;

    QPointF m_selStartPos;
    QPointF m_selCurrentPos;

    QScrollBar *m_hScrollbar = nullptr;
    QScrollBar *m_vScrollbar = nullptr;
    bool m_updatingScrollbars = false;
    bool m_batchUpdate = false;
    bool m_hasInitializedView = false;
    QTimer m_deferredUpdateTimer;
    QElapsedTimer m_lastPaintTimer;
};

#endif // MOSAICWIDGET_H
