#ifndef SCANCONFIGPANEL_H
#define SCANCONFIGPANEL_H

#include <QWidget>
#include <QComboBox>
#include <QPushButton>
#include <QLabel>
#include <QProgressBar>
#include <QCheckBox>
#include <QRadioButton>
#include <QSpinBox>
#include <QRectF>
#include <QString>
#include <QVector>

struct ScanWaypointOption {
    QString id;
    QString name;
    double xMm = 0.0;
    double yMm = 0.0;
};

class ScanConfigPanel : public QWidget
{
    Q_OBJECT
public:
    explicit ScanConfigPanel(QWidget *parent = nullptr);

    void updateScanAreas(const QVector<QRectF> &areas);
    void setWaypoints(const QVector<ScanWaypointOption> &waypoints);
    void scanFinished(bool success);
    // Mirrors the widget state of a locally started scan (used by MCP starts).
    void scanStarted();

    QVector<QRectF> scanAreas() const { return m_scanAreas; }
    bool scanXRows() const { return m_radioScanXRows->isChecked(); }
    bool scanSerpentine() const { return m_radioSerpentine->isChecked(); }
    bool scanHomeXAtStart() const { return m_homeXAtStartCheckbox->isChecked(); }
    bool scanHomeYAtStart() const { return m_homeYAtStartCheckbox->isChecked(); }
    bool scanHomeX() const { return m_homeXCheckbox->isChecked(); }
    bool scanHomeY() const { return m_homeYCheckbox->isChecked(); }
    int scanFeedrate() const { return m_scanFeedrateInput->value(); }
    int returnFeedrate() const { return m_returnFeedrateInput->value(); }
    int stripOverlapPercent() const { return m_stripOverlapInput->value(); }

public slots:
    void updateStatus(const QString &status);
    void updateProgress(int current, int total);

signals:
    // areas, homeX, homeY, isSerpentine, scanFeedrate, homeXAtStart, homeYAtStart,
    // scanXRows, returnFeedrate, stripOverlapPercent
    void startScanSignal(const QVector<QRectF> &areas, bool homeX, bool homeY,
                         bool serpentine, int feedrate,
                         bool homeXAtStart, bool homeYAtStart,
                         bool scanXRows, int returnFeedrate,
                         int stripOverlapPercent);
    void cancelScanSignal();
    void scanAreaFromWaypointsRequested(const QRectF &areaMm, bool append);

private slots:
    void onStartClicked();
    void onSetAreaFromWaypointsClicked();
    void onAddAreaFromWaypointsClicked();
    void updateWaypointRectControls();
    void updateScanAxisLabels();

private:
    bool selectedWaypointRect(QRectF *rectOut, QString *reasonOut = nullptr) const;

    QLabel *m_scanAreaLabel = nullptr;
    QComboBox *m_comboWaypoint1 = nullptr;
    QComboBox *m_comboWaypoint2 = nullptr;
    QPushButton *m_btnSetWaypointArea = nullptr;
    QPushButton *m_btnAddWaypointArea = nullptr;
    QLabel *m_lblWaypointRectInfo = nullptr;
    QRadioButton *m_radioScanXRows = nullptr;
    QRadioButton *m_radioScanYCols = nullptr;
    QRadioButton *m_radioSerpentine = nullptr;
    QRadioButton *m_radioOneWay = nullptr;
    QCheckBox *m_homeXAtStartCheckbox = nullptr;
    QCheckBox *m_homeYAtStartCheckbox = nullptr;
    QCheckBox *m_homeXCheckbox = nullptr;
    QCheckBox *m_homeYCheckbox = nullptr;
    QSpinBox *m_scanFeedrateInput = nullptr;
    QSpinBox *m_returnFeedrateInput = nullptr;
    QSpinBox *m_stripOverlapInput = nullptr;
    QLabel *m_statusLabel = nullptr;
    QProgressBar *m_progressBar = nullptr;
    QPushButton *m_startButton = nullptr;
    QPushButton *m_cancelButton = nullptr;

    QVector<QRectF> m_scanAreas;
    QVector<ScanWaypointOption> m_waypoints;
    bool m_isScanningUi = false;
};

#endif // SCANCONFIGPANEL_H
