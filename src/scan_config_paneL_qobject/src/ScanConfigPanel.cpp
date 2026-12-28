#include "ScanConfigPanel.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QGroupBox>
#include <QButtonGroup>
#include <QSignalBlocker>
#include <algorithm>
#include <cmath>

ScanConfigPanel::ScanConfigPanel(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    m_scanAreaLabel = new QLabel("Scan Area: (Shift+drag on mosaic or pick two waypoints below)");
    m_scanAreaLabel->setWordWrap(true);
    layout->addWidget(m_scanAreaLabel);

    // Define scan rectangle from two saved waypoints
    auto *wpRectGroup = new QGroupBox("Area from Two Waypoints", this);
    auto *wpRectLayout = new QVBoxLayout(wpRectGroup);
    wpRectLayout->setContentsMargins(6, 6, 6, 6);
    wpRectLayout->setSpacing(4);

    auto *wpForm = new QFormLayout;
    wpForm->setContentsMargins(0, 0, 0, 0);
    wpForm->setSpacing(4);
    m_comboWaypoint1 = new QComboBox(wpRectGroup);
    m_comboWaypoint1->setObjectName(QStringLiteral("m_comboScanWaypoint1"));
    m_comboWaypoint2 = new QComboBox(wpRectGroup);
    m_comboWaypoint2->setObjectName(QStringLiteral("m_comboScanWaypoint2"));
    wpForm->addRow("Corner 1:", m_comboWaypoint1);
    wpForm->addRow("Corner 2:", m_comboWaypoint2);
    wpRectLayout->addLayout(wpForm);

    m_lblWaypointRectInfo = new QLabel("Save at least 2 waypoints to define a scan rectangle.", wpRectGroup);
    m_lblWaypointRectInfo->setWordWrap(true);
    m_lblWaypointRectInfo->setStyleSheet(QStringLiteral("color: #888; font-size: 11px;"));
    wpRectLayout->addWidget(m_lblWaypointRectInfo);

    auto *wpBtnRow = new QHBoxLayout;
    wpBtnRow->setSpacing(4);
    m_btnSetWaypointArea = new QPushButton("Set Scan Area", wpRectGroup);
    m_btnSetWaypointArea->setObjectName(QStringLiteral("m_btnSetScanAreaFromWaypoints"));
    m_btnSetWaypointArea->setToolTip("Replace the scan area with the rectangle spanning Corner 1 and Corner 2.");
    m_btnAddWaypointArea = new QPushButton("Add Area", wpRectGroup);
    m_btnAddWaypointArea->setObjectName(QStringLiteral("m_btnAddScanAreaFromWaypoints"));
    m_btnAddWaypointArea->setToolTip("Append the rectangle spanning Corner 1 and Corner 2 as an additional scan region.");
    wpBtnRow->addWidget(m_btnSetWaypointArea, 1);
    wpBtnRow->addWidget(m_btnAddWaypointArea);
    wpRectLayout->addLayout(wpBtnRow);

    layout->addWidget(wpRectGroup);

    // Scan axis (X-rows vs Y-columns)
    auto *axisLayout = new QHBoxLayout;
    axisLayout->addWidget(new QLabel("Scan Axis:"));
    m_radioScanXRows = new QRadioButton("X-Rows");
    m_radioScanYCols = new QRadioButton("Y-Columns");
    m_radioScanXRows->setToolTip("Scan continuous horizontal strips along X, stepping along Y between rows.");
    m_radioScanYCols->setToolTip("Scan continuous vertical strips along Y, stepping along X between columns.");
    m_radioScanYCols->setChecked(true);
    auto *axisGroup = new QButtonGroup(this);
    axisGroup->addButton(m_radioScanXRows);
    axisGroup->addButton(m_radioScanYCols);
    axisLayout->addWidget(m_radioScanXRows);
    axisLayout->addWidget(m_radioScanYCols);
    axisLayout->addStretch();
    layout->addLayout(axisLayout);

    // Scan style (one-way vs serpentine; labels adapt to selected Scan Axis)
    auto *styleLayout = new QHBoxLayout;
    styleLayout->addWidget(new QLabel("Pattern:"));
    m_radioOneWay = new QRadioButton("One-Way (+Y)");
    m_radioSerpentine = new QRadioButton("Serpentine");
    m_radioOneWay->setChecked(true);
    auto *styleGroup = new QButtonGroup(this);
    styleGroup->addButton(m_radioOneWay);
    styleGroup->addButton(m_radioSerpentine);
    styleLayout->addWidget(m_radioOneWay);
    styleLayout->addWidget(m_radioSerpentine);
    styleLayout->addStretch();
    layout->addLayout(styleLayout);

    // Homing
    m_homeXAtStartCheckbox = new QCheckBox("Home X at start of scan");
    m_homeYAtStartCheckbox = new QCheckBox("Home Y at start of scan");
    m_homeXAtStartCheckbox->setChecked(false);
    m_homeYAtStartCheckbox->setChecked(false);
    layout->addWidget(m_homeXAtStartCheckbox);
    layout->addWidget(m_homeYAtStartCheckbox);

    m_homeXCheckbox = new QCheckBox("Home X before each column");
    m_homeYCheckbox = new QCheckBox("Home Y before each column");
    m_homeXCheckbox->setChecked(false);
    m_homeYCheckbox->setChecked(false);
    layout->addWidget(m_homeXCheckbox);
    layout->addWidget(m_homeYCheckbox);

    // Feedrates & strip overlap
    auto *scanParamsForm = new QFormLayout;
    scanParamsForm->setContentsMargins(0, 0, 0, 0);
    scanParamsForm->setSpacing(4);

    m_scanFeedrateInput = new QSpinBox(this);
    m_scanFeedrateInput->setObjectName(QStringLiteral("m_scanFeedrateInput"));
    m_scanFeedrateInput->setRange(1, 3000);
    m_scanFeedrateInput->setSuffix(QStringLiteral(" mm/min"));
    m_scanFeedrateInput->setValue(100);
    m_scanFeedrateInput->setToolTip("Feedrate during active image capture along each strip.");
    scanParamsForm->addRow("Scan Feedrate:", m_scanFeedrateInput);

    m_returnFeedrateInput = new QSpinBox(this);
    m_returnFeedrateInput->setObjectName(QStringLiteral("m_returnFeedrateInput"));
    m_returnFeedrateInput->setRange(1, 3000);
    m_returnFeedrateInput->setSuffix(QStringLiteral(" mm/min"));
    m_returnFeedrateInput->setValue(1500);
    m_returnFeedrateInput->setToolTip(
        "Feedrate for non-capture approach and return moves between strips (keep at 1500-2000 mm/min to avoid skipping steps).");
    scanParamsForm->addRow("Return Feedrate:", m_returnFeedrateInput);

    m_stripOverlapInput = new QSpinBox(this);
    m_stripOverlapInput->setObjectName(QStringLiteral("m_stripOverlapInput"));
    m_stripOverlapInput->setRange(5, 60);
    m_stripOverlapInput->setSuffix(QStringLiteral(" %"));
    m_stripOverlapInput->setValue(30);
    m_stripOverlapInput->setToolTip(
        "Percentage of camera FOV overlapped between adjacent scan strips (30-35% improves cross-strip registration).");
    scanParamsForm->addRow("Strip Overlap:", m_stripOverlapInput);

    layout->addLayout(scanParamsForm);

    // Status
    m_statusLabel = new QLabel("Status: Idle");
    layout->addWidget(m_statusLabel);

    m_progressBar = new QProgressBar;
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    layout->addWidget(m_progressBar);

    // Buttons
    auto *btnLayout = new QHBoxLayout;
    m_startButton = new QPushButton("Start Scan");
    m_cancelButton = new QPushButton("Cancel Scan");
    btnLayout->addWidget(m_startButton);
    btnLayout->addWidget(m_cancelButton);
    layout->addLayout(btnLayout);

    m_cancelButton->setEnabled(false);
    m_startButton->setEnabled(false);

    connect(m_comboWaypoint1, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ScanConfigPanel::updateWaypointRectControls);
    connect(m_comboWaypoint2, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ScanConfigPanel::updateWaypointRectControls);
    connect(m_btnSetWaypointArea, &QPushButton::clicked,
            this, &ScanConfigPanel::onSetAreaFromWaypointsClicked);
    connect(m_btnAddWaypointArea, &QPushButton::clicked,
            this, &ScanConfigPanel::onAddAreaFromWaypointsClicked);
    connect(m_radioScanXRows, &QRadioButton::toggled,
            this, &ScanConfigPanel::updateScanAxisLabels);
    connect(m_radioScanYCols, &QRadioButton::toggled,
            this, &ScanConfigPanel::updateScanAxisLabels);
    connect(m_startButton, &QPushButton::clicked, this, &ScanConfigPanel::onStartClicked);
    connect(m_cancelButton, &QPushButton::clicked, this, &ScanConfigPanel::cancelScanSignal);

    updateScanAxisLabels();
    updateWaypointRectControls();
}

void ScanConfigPanel::updateScanAxisLabels()
{
    const bool xRows = m_radioScanXRows && m_radioScanXRows->isChecked();
    if (m_radioOneWay) {
        m_radioOneWay->setText(xRows ? QStringLiteral("One-Way (+X)")
                                     : QStringLiteral("One-Way (+Y)"));
        m_radioOneWay->setToolTip(
            xRows ? QStringLiteral("Scan every row in the same direction (X_min to X_max, left to right), returning to the start of each row.")
                  : QStringLiteral("Scan every column in the same direction (Y_min to Y_max), returning to the start of each column."));
    }
    if (m_radioSerpentine) {
        m_radioSerpentine->setToolTip(
            xRows ? QStringLiteral("Alternate scan direction (+X / -X) on consecutive rows.")
                  : QStringLiteral("Alternate scan direction (+Y / -Y) on consecutive columns."));
    }
    if (m_homeXCheckbox) {
        m_homeXCheckbox->setText(xRows ? QStringLiteral("Home X before each row")
                                       : QStringLiteral("Home X before each column"));
    }
    if (m_homeYCheckbox) {
        m_homeYCheckbox->setText(xRows ? QStringLiteral("Home Y before each row")
                                       : QStringLiteral("Home Y before each column"));
    }
}

void ScanConfigPanel::updateScanAreas(const QVector<QRectF> &areas)
{
    m_scanAreas = areas;
    if (areas.isEmpty()) {
        m_scanAreaLabel->setText("Scan Area: (Shift+drag on mosaic or pick two waypoints below)");
    } else if (areas.size() == 1) {
        const QRectF &r = areas.first();
        m_scanAreaLabel->setText(
            QString("Scan Area: X %1-%2, Y %3-%4 mm (%5 x %6 mm)")
                .arg(r.left(), 0, 'f', 2)
                .arg(r.right(), 0, 'f', 2)
                .arg(r.top(), 0, 'f', 2)
                .arg(r.bottom(), 0, 'f', 2)
                .arg(r.width(), 0, 'f', 2)
                .arg(r.height(), 0, 'f', 2));
    } else {
        m_scanAreaLabel->setText(QString("Scan Area: %1 areas selected").arg(areas.size()));
    }
    m_startButton->setEnabled(!areas.isEmpty() && !m_isScanningUi);
    if (!m_isScanningUi) {
        scanFinished(false);
    }
}

void ScanConfigPanel::setWaypoints(const QVector<ScanWaypointOption> &waypoints)
{
    const QString prevId1 = m_comboWaypoint1 ? m_comboWaypoint1->currentData().toString() : QString();
    const QString prevId2 = m_comboWaypoint2 ? m_comboWaypoint2->currentData().toString() : QString();
    m_waypoints = waypoints;

    if (!m_comboWaypoint1 || !m_comboWaypoint2) {
        return;
    }

    QSignalBlocker b1(m_comboWaypoint1);
    QSignalBlocker b2(m_comboWaypoint2);
    m_comboWaypoint1->clear();
    m_comboWaypoint2->clear();

    for (const auto &wp : m_waypoints) {
        const QString label = QString("%1 (%2, %3 mm)")
                                  .arg(wp.name)
                                  .arg(wp.xMm, 0, 'f', 2)
                                  .arg(wp.yMm, 0, 'f', 2);
        m_comboWaypoint1->addItem(label, wp.id);
        m_comboWaypoint2->addItem(label, wp.id);
    }

    auto findIdx = [this](const QString &id) -> int {
        if (id.isEmpty()) return -1;
        for (int i = 0; i < m_waypoints.size(); ++i) {
            if (m_waypoints.at(i).id == id) return i;
        }
        return -1;
    };

    int idx1 = findIdx(prevId1);
    int idx2 = findIdx(prevId2);
    if (m_waypoints.size() >= 2) {
        if (idx1 < 0 && idx2 < 0) {
            // Default to the two most recently added waypoints for quick Bookmark -> Bookmark -> Set flow.
            idx1 = m_waypoints.size() - 2;
            idx2 = m_waypoints.size() - 1;
        } else if (idx1 < 0) {
            idx1 = (idx2 == 0) ? 1 : 0;
        } else if (idx2 < 0 || idx2 == idx1) {
            idx2 = (idx1 == m_waypoints.size() - 1) ? (m_waypoints.size() - 2) : (m_waypoints.size() - 1);
        }
        m_comboWaypoint1->setCurrentIndex(idx1);
        m_comboWaypoint2->setCurrentIndex(idx2);
    } else if (m_waypoints.size() == 1) {
        m_comboWaypoint1->setCurrentIndex(0);
        m_comboWaypoint2->setCurrentIndex(0);
    }

    updateWaypointRectControls();
}

bool ScanConfigPanel::selectedWaypointRect(QRectF *rectOut, QString *reasonOut) const
{
    if (m_waypoints.size() < 2) {
        if (reasonOut) *reasonOut = QStringLiteral("Save at least 2 waypoints to define a scan rectangle.");
        return false;
    }
    const int idx1 = m_comboWaypoint1 ? m_comboWaypoint1->currentIndex() : -1;
    const int idx2 = m_comboWaypoint2 ? m_comboWaypoint2->currentIndex() : -1;
    if (idx1 < 0 || idx1 >= m_waypoints.size() || idx2 < 0 || idx2 >= m_waypoints.size()) {
        if (reasonOut) *reasonOut = QStringLiteral("Select two waypoints.");
        return false;
    }
    if (idx1 == idx2) {
        if (reasonOut) *reasonOut = QStringLiteral("Select two different waypoints.");
        return false;
    }

    const auto &w1 = m_waypoints.at(idx1);
    const auto &w2 = m_waypoints.at(idx2);
    const double xMin = std::min(w1.xMm, w2.xMm);
    const double xMax = std::max(w1.xMm, w2.xMm);
    const double yMin = std::min(w1.yMm, w2.yMm);
    const double yMax = std::max(w1.yMm, w2.yMm);
    const double w = xMax - xMin;
    const double h = yMax - yMin;
    if (w < 1e-3 || h < 1e-3) {
        if (reasonOut) *reasonOut = QStringLiteral("Selected waypoints share an X or Y coordinate (zero-area rectangle).");
        return false;
    }
    if (rectOut) {
        *rectOut = QRectF(xMin, yMin, w, h);
    }
    return true;
}

void ScanConfigPanel::updateWaypointRectControls()
{
    QRectF rect;
    QString reason;
    const bool valid = selectedWaypointRect(&rect, &reason);
    const bool enableCombos = !m_isScanningUi && !m_waypoints.isEmpty();
    if (m_comboWaypoint1) m_comboWaypoint1->setEnabled(enableCombos);
    if (m_comboWaypoint2) m_comboWaypoint2->setEnabled(enableCombos);
    if (m_btnSetWaypointArea) m_btnSetWaypointArea->setEnabled(!m_isScanningUi && valid);
    if (m_btnAddWaypointArea) m_btnAddWaypointArea->setEnabled(!m_isScanningUi && valid);
    if (m_lblWaypointRectInfo) {
        if (valid) {
            m_lblWaypointRectInfo->setText(
                QString("Rectangle: X %1-%2, Y %3-%4 mm (%5 x %6 mm)")
                    .arg(rect.left(), 0, 'f', 2)
                    .arg(rect.right(), 0, 'f', 2)
                    .arg(rect.top(), 0, 'f', 2)
                    .arg(rect.bottom(), 0, 'f', 2)
                    .arg(rect.width(), 0, 'f', 2)
                    .arg(rect.height(), 0, 'f', 2));
        } else {
            m_lblWaypointRectInfo->setText(reason);
        }
    }
}

void ScanConfigPanel::onSetAreaFromWaypointsClicked()
{
    QRectF rect;
    if (selectedWaypointRect(&rect)) {
        emit scanAreaFromWaypointsRequested(rect, false);
    }
}

void ScanConfigPanel::onAddAreaFromWaypointsClicked()
{
    QRectF rect;
    if (selectedWaypointRect(&rect)) {
        emit scanAreaFromWaypointsRequested(rect, true);
    }
}

void ScanConfigPanel::scanStarted()
{
    m_isScanningUi = true;
    m_startButton->setEnabled(false);
    m_homeXAtStartCheckbox->setEnabled(false);
    m_homeYAtStartCheckbox->setEnabled(false);
    m_homeXCheckbox->setEnabled(false);
    m_homeYCheckbox->setEnabled(false);
    m_radioScanXRows->setEnabled(false);
    m_radioScanYCols->setEnabled(false);
    m_radioOneWay->setEnabled(false);
    m_radioSerpentine->setEnabled(false);
    m_scanFeedrateInput->setEnabled(false);
    m_returnFeedrateInput->setEnabled(false);
    m_stripOverlapInput->setEnabled(false);
    m_cancelButton->setEnabled(true);
    updateWaypointRectControls();
    updateStatus("Scan started...");
}

void ScanConfigPanel::onStartClicked()
{
    scanStarted();

    emit startScanSignal(m_scanAreas,
                         m_homeXCheckbox->isChecked(),
                         m_homeYCheckbox->isChecked(),
                         m_radioSerpentine->isChecked(),
                         m_scanFeedrateInput->value(),
                         m_homeXAtStartCheckbox->isChecked(),
                         m_homeYAtStartCheckbox->isChecked(),
                         m_radioScanXRows->isChecked(),
                         m_returnFeedrateInput->value(),
                         m_stripOverlapInput->value());
}

void ScanConfigPanel::scanFinished(bool /* success */)
{
    m_isScanningUi = false;
    m_startButton->setEnabled(!m_scanAreas.isEmpty());
    m_cancelButton->setEnabled(false);
    m_homeXAtStartCheckbox->setEnabled(true);
    m_homeYAtStartCheckbox->setEnabled(true);
    m_homeXCheckbox->setEnabled(true);
    m_homeYCheckbox->setEnabled(true);
    m_radioScanXRows->setEnabled(true);
    m_radioScanYCols->setEnabled(true);
    m_radioOneWay->setEnabled(true);
    m_radioSerpentine->setEnabled(true);
    m_scanFeedrateInput->setEnabled(true);
    m_returnFeedrateInput->setEnabled(true);
    m_stripOverlapInput->setEnabled(true);
    updateWaypointRectControls();
}

void ScanConfigPanel::updateStatus(const QString &status)
{
    m_statusLabel->setText("Status: " + status);
}

void ScanConfigPanel::updateProgress(int current, int total)
{
    m_progressBar->setMaximum(total);
    m_progressBar->setValue(current);
}
