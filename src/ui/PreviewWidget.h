#pragma once
#include <QWidget>
#include <QElapsedTimer>
#include "../core/TimeTypes.h"
#include "../core/Clip.h"

class QPushButton;
class QSlider;
class QLabel;
class QToolButton;
class QHBoxLayout;
class QDialog;
class QResizeEvent;

namespace hc {

class GLVideoWidget;
class TransformOverlay;

class AudioMeterWidget;

// Preview pane: the OpenGL video surface plus a standard transport bar
// (play/pause, scrub slider, current/total timecode) and digital audio meter.
class PreviewWidget : public QWidget {
    Q_OBJECT
public:
    explicit PreviewWidget(QWidget* parent = nullptr);

    GLVideoWidget* glWidget() const { return m_gl; }
    AudioMeterWidget* audioMeter() const { return m_audioMeter; }

    QSize sizeHint() const override;

    void setAudioMeterVisible(bool visible);
    bool isAudioMeterVisible() const;
    void retranslateUi();

    // Show/hide the bounding-box overlay for the currently selected clip.
    // srcW/srcH = source media pixel dimensions.
    void setSelectedTransform(const Transform& t, int srcW, int srcH,
                              int canvasW = 1920, int canvasH = 1080);
    // Update overlay transform without changing clip selection.
    void updateOverlayTransform(const Transform& t);
    void clearTransformOverlay();
    void setCanvasSize(int width, int height);

public slots:
    void setPlaying(bool playing);
    void setPosition(hc::Ticks t);
    void setDuration(hc::Ticks d);
    void setTextOverlay(const QString& text);
    void setAudioLevels(float left, float right);

signals:
    void playPauseClicked();
    void seekRequested(hc::Ticks t);
    // Emitted when the user grabs / releases the seek bar ("lever"). MainWindow
    // pauses playback on scrubStarted (so audio doesn't sputter from whatever
    // position the cursor crosses mid-drag) and resumes on scrubFinished.
    void scrubStarted();
    void scrubFinished();
    // Emitted when the user first grabs a bounding-box handle/box (start of a
    // drag gesture) — MainWindow pushes the undo snapshot here.
    void previewTransformDragStarted();
    // Emitted while user drags a bounding-box handle (real-time).
    void previewTransformChanged(hc::Transform transform);
    // Emitted when user releases (final re-render).
    void previewTransformCommitted(hc::Transform transform);

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* obj, QEvent* event) override;

private:
    void relayoutOverlays();
    void updateTimeLabel(hc::Ticks t);
    void setPreviewScale(double scale);
    void toggleFullscreenPreview();

    GLVideoWidget*    m_gl;
    QHBoxLayout*      m_glRow = nullptr;
    QToolButton*      m_zoomButton = nullptr;
    QDialog*          m_fullscreenDialog = nullptr;
    TransformOverlay* m_transformOverlay = nullptr;
    AudioMeterWidget* m_audioMeter = nullptr;
    QPushButton*      m_playBtn;
    QPushButton*      m_meterToggleBtn = nullptr;
    QSlider*          m_slider;
    QLabel*           m_timeLabel;
    QLabel*           m_textLabel = nullptr;
    Ticks             m_duration = 0;
    Ticks             m_currentTime = 0;
    bool              m_playing = false;
    bool              m_sliderBeingDragged = false;
    int               m_canvasWidth = 1920;
    int               m_canvasHeight = 1080;
    // Throttles scrub seeks to ~40/s so a fast lever drag doesn't storm the
    // decoder with one synchronous frame per pixel and stall the UI thread.
    QElapsedTimer     m_scrubThrottle;
};

} // namespace hc
