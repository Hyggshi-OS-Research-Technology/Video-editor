#include "PreviewWidget.h"
#include "TransformOverlay.h"
#include "AudioMeterWidget.h"
#include "../render/GLVideoWidget.h"
#include "../i18n/LanguageManager.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QSlider>
#include <QLabel>
#include <QFont>
#include <QResizeEvent>
#include <QToolButton>
#include <QMenu>
#include <QActionGroup>
#include <QDialog>
#include <QStyle>

namespace hc {

PreviewWidget::PreviewWidget(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("previewWorkspace"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 12, 14, 10);
    layout->setSpacing(10);

    auto* previewHeader = new QHBoxLayout();
    previewHeader->setContentsMargins(0, 0, 2, 0);
    previewHeader->addStretch(1);

    m_zoomButton = new QToolButton(this);
    m_zoomButton->setObjectName(QStringLiteral("previewZoomButton"));
    m_zoomButton->setText(tr("Fit"));
    m_zoomButton->setPopupMode(QToolButton::InstantPopup);
    auto* zoomMenu = new QMenu(m_zoomButton);
    auto* zoomGroup = new QActionGroup(zoomMenu);
    zoomGroup->setExclusive(true);
    const struct { const char* label; double scale; } zoomItems[] = {
        {"Fit", 0.0}, {"25%", 0.25}, {"50%", 0.50}, {"75%", 0.75},
        {"100%", 1.0}, {"150%", 1.5}, {"200%", 2.0}
    };
    for (const auto& item : zoomItems) {
        auto* action = zoomMenu->addAction(QString::fromLatin1(item.label));
        action->setCheckable(true);
        action->setChecked(item.scale == 0.0);
        action->setData(item.scale);
        zoomGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, action]() {
            setPreviewScale(action->data().toDouble());
        });
    }
    m_zoomButton->setMenu(zoomMenu);
    previewHeader->addWidget(m_zoomButton);

    auto* fullscreenButton = new QToolButton(this);
    fullscreenButton->setObjectName(QStringLiteral("previewFullscreenButton"));
    fullscreenButton->setIcon(style()->standardIcon(QStyle::SP_TitleBarMaxButton));
    fullscreenButton->setToolTip(tr("Fullscreen preview"));
    connect(fullscreenButton, &QToolButton::clicked,
            this, &PreviewWidget::toggleFullscreenPreview);
    previewHeader->addWidget(fullscreenButton);
    layout->addLayout(previewHeader);

    m_glRow = new QHBoxLayout();
    m_glRow->setContentsMargins(0, 0, 0, 0);
    m_glRow->setSpacing(4);

    m_gl = new GLVideoWidget(this);
    m_gl->setObjectName(QStringLiteral("previewCanvas"));
    m_gl->installEventFilter(this);
    m_audioMeter = new AudioMeterWidget(this);
    m_audioMeter->setFixedWidth(32);
    m_audioMeter->setVisible(false); // Hidden by default

    m_glRow->addWidget(m_gl, 1);
    m_glRow->addWidget(m_audioMeter);
    layout->addLayout(m_glRow, 1);

    // Transform bounding-box overlay (on top of GL surface).
    m_transformOverlay = new TransformOverlay(m_gl);
    connect(m_transformOverlay, &TransformOverlay::dragStarted,
            this, &PreviewWidget::previewTransformDragStarted);
    connect(m_transformOverlay, &TransformOverlay::transformChanged,
            this, &PreviewWidget::previewTransformChanged);
    connect(m_transformOverlay, &TransformOverlay::transformCommitted,
            this, &PreviewWidget::previewTransformCommitted);

    relayoutOverlays();

    auto* transport = new QHBoxLayout();
    transport->setContentsMargins(4, 2, 4, 2);
    transport->setSpacing(10);
    m_playBtn = new QPushButton(this);
    m_playBtn->setObjectName(QStringLiteral("primaryAction"));
    m_playBtn->setFixedWidth(94);
    connect(m_playBtn, &QPushButton::clicked, this, &PreviewWidget::playPauseClicked);
    transport->addWidget(m_playBtn);

    m_slider = new QSlider(Qt::Horizontal, this);
    m_slider->setRange(0, 0);
    // Scrub ("lever") behaviour, matching desktop editors like CapCut: while
    // the user drags the seek bar we PAUSE playback (so audio doesn't sputter
    // out of whichever position the cursor happens to cross), throttle seeks
    // to ~40/s (so a fast drag doesn't storm the decoder), and keep the
    // timecode readout live under the cursor.
    connect(m_slider, &QSlider::sliderPressed, this, [this]() {
        m_sliderBeingDragged = true;
        m_scrubThrottle.invalidate(); // ensure the first move seeks at once
        emit scrubStarted();
    });
    connect(m_slider, &QSlider::sliderMoved, this, [this](int ms) {
        const Ticks t = static_cast<Ticks>(ms) * 1000;
        updateTimeLabel(t);
        if (!m_scrubThrottle.isValid() || m_scrubThrottle.elapsed() >= 25) {
            m_scrubThrottle.restart();
            emit seekRequested(t);
        }
    });
    connect(m_slider, &QSlider::sliderReleased, this, [this]() {
        m_sliderBeingDragged = false;
        emit seekRequested(static_cast<Ticks>(m_slider->value()) * 1000);
        emit scrubFinished();
    });
    transport->addWidget(m_slider, 1);

    m_timeLabel = new QLabel("00:00:00.000 / 00:00:00.000", this);
    m_timeLabel->setObjectName(QStringLiteral("timecodeLabel"));
    m_timeLabel->setMinimumWidth(210);
    m_timeLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    transport->addWidget(m_timeLabel);

    m_meterToggleBtn = new QPushButton(tr("VU"), this);
    m_meterToggleBtn->setCheckable(true);
    m_meterToggleBtn->setChecked(false);
    m_meterToggleBtn->setToolTip(LTR("preview.meter.tooltip"));
    m_meterToggleBtn->setFixedWidth(56);
    connect(m_meterToggleBtn, &QPushButton::toggled, this, [this](bool checked) {
        if (m_audioMeter) m_audioMeter->setVisible(checked);
    });
    transport->addWidget(m_meterToggleBtn);

    layout->addLayout(transport);

    retranslateUi();
    connect(&LanguageManager::instance(), &LanguageManager::languageChanged,
            this, &PreviewWidget::retranslateUi);
}

QSize PreviewWidget::sizeHint() const {
    return QSize(720, 420);
}

void PreviewWidget::retranslateUi() {
    if (m_playBtn) m_playBtn->setText(LTR(m_playing ? "preview.pause" : "preview.play"));
    if (m_meterToggleBtn) m_meterToggleBtn->setToolTip(LTR("preview.meter.tooltip"));
}

void PreviewWidget::setAudioMeterVisible(bool visible) {
    if (m_meterToggleBtn) m_meterToggleBtn->setChecked(visible);
    if (m_audioMeter) m_audioMeter->setVisible(visible);
}

bool PreviewWidget::isAudioMeterVisible() const {
    return m_audioMeter && m_audioMeter->isVisible();
}

void PreviewWidget::setSelectedTransform(const Transform& t, int srcW, int srcH,
                                         int canvasW, int canvasH) {
    relayoutOverlays();
    if (m_transformOverlay)
        m_transformOverlay->setSelectedClip(t, srcW, srcH, canvasW, canvasH,
                                            m_gl ? m_gl->viewScale() : 0.0);
}

void PreviewWidget::updateOverlayTransform(const Transform& t) {
    relayoutOverlays();
    if (m_transformOverlay)
        m_transformOverlay->setTransformExternal(t);
}

void PreviewWidget::clearTransformOverlay() {
    if (m_transformOverlay)
        m_transformOverlay->clearSelection();
}

void PreviewWidget::setCanvasSize(int width, int height) {
    m_canvasWidth = std::max(1, width);
    m_canvasHeight = std::max(1, height);
    if (m_transformOverlay) {
        m_transformOverlay->setView(m_canvasWidth, m_canvasHeight,
                                    m_gl ? m_gl->viewScale() : 0.0);
    }
    if (m_gl) m_gl->update();
}

void PreviewWidget::setPreviewScale(double scale) {
    if (m_gl) m_gl->setViewScale(scale);
    if (m_transformOverlay) {
        m_transformOverlay->setView(m_canvasWidth, m_canvasHeight, scale);
    }
    if (m_zoomButton) {
        const QString label = scale <= 0.0
            ? tr("Fit")
            : QStringLiteral("%1%").arg(qRound(scale * 100.0));
        m_zoomButton->setText(label);
        if (m_zoomButton->menu()) {
            for (QAction* action : m_zoomButton->menu()->actions()) {
                if (qFuzzyCompare(action->data().toDouble() + 1.0, scale + 1.0)) {
                    action->setChecked(true);
                    break;
                }
            }
        }
    }
}

void PreviewWidget::toggleFullscreenPreview() {
    if (m_fullscreenDialog) {
        m_fullscreenDialog->close();
        return;
    }

    auto* dialog = new QDialog(this, Qt::Window);
    dialog->setWindowTitle(tr("Preview"));
    dialog->setModal(false);
    dialog->setStyleSheet(QStringLiteral("QDialog { background: #090a0b; }") );
    auto* fullscreenLayout = new QVBoxLayout(dialog);
    fullscreenLayout->setContentsMargins(0, 0, 0, 0);
    m_glRow->removeWidget(m_gl);
    fullscreenLayout->addWidget(m_gl);
    m_fullscreenDialog = dialog;
    connect(dialog, &QDialog::finished, this, [this, dialog](int) {
        if (m_fullscreenDialog != dialog) return;
        m_fullscreenDialog = nullptr;
        m_gl->setParent(this);
        m_glRow->addWidget(m_gl, 1);
        dialog->deleteLater();
        relayoutOverlays();
    });
    dialog->showFullScreen();
    relayoutOverlays();
}

void PreviewWidget::setPlaying(bool playing) {
    m_playing = playing;
    m_playBtn->setText(LTR(playing ? "preview.pause" : "preview.play"));
}

void PreviewWidget::updateTimeLabel(Ticks t) {
    m_timeLabel->setText(QString("%1 / %2").arg(formatTimecode(t), formatTimecode(m_duration)));
}

void PreviewWidget::setAudioLevels(float left, float right) {
    if (m_audioMeter) m_audioMeter->setLevels(left, right);
}

void PreviewWidget::setPosition(Ticks t) {
    m_currentTime = t;
    if (!m_sliderBeingDragged) {
        m_slider->blockSignals(true);
        if (m_slider->maximum() < static_cast<int>(t / 1000)) {
            m_slider->setRange(0, static_cast<int>(t / 1000));
        }
        m_slider->setValue(static_cast<int>(t / 1000));
        m_slider->blockSignals(false);
    }
    updateTimeLabel(t);
}

void PreviewWidget::setDuration(Ticks d) {
    m_duration = d;
    m_slider->setRange(0, std::max(0, static_cast<int>(d / 1000)));
}

void PreviewWidget::setTextOverlay(const QString&) {
    // Text layers are now rendered directly via the GL video pipeline
}

void PreviewWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    relayoutOverlays();
}

bool PreviewWidget::eventFilter(QObject* obj, QEvent* event) {
    if (obj == m_gl && (event->type() == QEvent::Resize || event->type() == QEvent::Move)) {
        relayoutOverlays();
    }
    return QWidget::eventFilter(obj, event);
}

void PreviewWidget::relayoutOverlays() {
    if (!m_gl || !m_transformOverlay) return;
    m_transformOverlay->setGeometry(0, 0, m_gl->width(), m_gl->height());
    m_transformOverlay->raise();
}

} // namespace hc
