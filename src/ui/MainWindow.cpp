#include "MainWindow.h"
#include "../core/Autosave.h"
#include "MediaPoolWidget.h"
#include "TimelineWidget.h"
#include "PreviewWidget.h"
#include "PropertiesPanel.h"
#include "TransformPanel.h"
#include "TextPanel.h"
#include "AudioFilterPanel.h"
#include "EffectsPanel.h"
#include "PresetLibrary.h"
#include "ProjectSettingsDialog.h"
#include "ExportDialog.h"
#include "SourcePreviewDialog.h"
#include "PluginManagerDialog.h"
#include "ScreenRecordDialog.h"
#include "WindowSettingsDialog.h"
#include "ThemeManager.h"
#include "../i18n/LanguageManager.h"
#include "../playback/PlaybackController.h"
#include "../decode/Decoder.h"

#include <QMenuBar>
#include <QMenu>
#include <QAction>
#include <QToolBar>
#include <QToolButton>
#include <QDockWidget>
#include <QScrollArea>
#include <QFileDialog>
#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QLabel>
#include <QKeySequence>
#include <QActionGroup>
#include <QSettings>
#include <QResizeEvent>
#include <QCloseEvent>
#include <QStyle>
#include <QFileInfo>
#include <QTimer>
#include <QDir>
#include <QStandardPaths>
#include <cmath>

namespace hc {

namespace {
// QScrollArea has no "viewport resized" signal, so we override the event
// directly to let TimelineWidget auto-scale its track row height to fill
// the available space (see TimelineWidget::recomputeTrackHeight()) instead
// of always needing a vertical scroll even with only 2-3 tracks.
class TimelineScrollArea : public QScrollArea {
public:
    explicit TimelineScrollArea(TimelineWidget* timeline, QWidget* parent = nullptr)
        : QScrollArea(parent), m_timeline(timeline) {
        setMinimumHeight(80);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }

    QSize sizeHint() const override { return QSize(1000, 280); }
    QSize minimumSizeHint() const override { return QSize(200, 80); }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QScrollArea::resizeEvent(event);
        if (m_timeline) m_timeline->setAvailableHeight(viewport()->height());
    }

private:
    TimelineWidget* m_timeline;
};
} // namespace

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle("HyggshiCut");
    setMinimumSize(1024, 640);
    resize(1400, 900);

    setCorner(Qt::BottomLeftCorner, Qt::BottomDockWidgetArea);
    setCorner(Qt::BottomRightCorner, Qt::BottomDockWidgetArea);
    setCorner(Qt::TopLeftCorner, Qt::LeftDockWidgetArea);
    setCorner(Qt::TopRightCorner, Qt::RightDockWidgetArea);
    setDockNestingEnabled(true);

    m_project = std::make_unique<Project>();
    m_project->timeline().addTrack(TrackType::Visual, tr("Visual 1"));
    m_project->timeline().addTrack(TrackType::Audio, tr("Audio 1"));

    // Lives for the whole app session (see MainWindow.h) so its on-disk
    // proxy cache is reused across New/Open project instead of being
    // rebuilt from scratch every time.
    m_proxyManager = std::make_unique<ProxyManager>();
    connect(m_proxyManager.get(), &ProxyManager::proxyStatusChanged, this, &MainWindow::onProxyStatusChanged);
    connect(m_proxyManager.get(), &ProxyManager::proxyReady, this, &MainWindow::onProxyReady);
    connect(m_proxyManager.get(), &ProxyManager::proxyFailed, this, &MainWindow::onProxyFailed);
    connect(m_proxyManager.get(), &ProxyManager::queueProgress, this, &MainWindow::onProxyQueueProgress);

    m_preview = new PreviewWidget(this);
    setCentralWidget(m_preview);

    buildMenus();
    buildToolbar();

    // Permanent zoom readout in the status bar (updated live via
    // TimelineWidget::zoomChanged). Created once here so language/UI rebuilds
    // never accumulate duplicate labels.
    m_zoomLabel = new QLabel(this);
    statusBar()->addPermanentWidget(m_zoomLabel);

    rebuildProjectDependentUi();

    // Crash recovery must run before the user can touch anything, otherwise
    // a New/Open would start overwriting state the snapshot refers to.
    m_autosave = std::make_unique<AutosaveManager>();
    connect(m_autosave.get(), &AutosaveManager::autosaved, this,
            [this](const QString&, const QDateTime& when) {
                statusBar()->showMessage(
                    LTR("status.autosaved").arg(when.toString(QStringLiteral("HH:mm:ss"))), 2500);
            });
    connect(m_autosave.get(), &AutosaveManager::autosaveFailed, this,
            [this](const QString& err) {
                statusBar()->showMessage(LTR("status.autosaveFailed").arg(err), 6000);
            });

    QTimer::singleShot(0, this, [this] {
        offerCrashRecovery();
        startAutosaveForCurrentProject();
    });

    statusBar()->showMessage(LTR("status.ready"));
}

void MainWindow::startAutosaveForCurrentProject() {
    if (!m_autosave) return;
    // Poll the window's own dirty flag so an untouched project is not
    // rewritten every tick.
    m_autosave->start(m_project.get(), [this] { return m_modified; });
}

void MainWindow::offerCrashRecovery() {
    const QList<RecoverySession> sessions = AutosaveManager::findRecoverableSessions();
    if (sessions.isEmpty()) return;

    // Newest first; offer that one. The rest are listed so nothing is lost
    // silently, and all are cleaned up once the user has decided.
    const RecoverySession& s = sessions.front();

    const QString displayName =
        s.projectName.isEmpty() ? LTR("recovery.untitled") : s.projectName;
    const QString where = s.originalPath.isEmpty() ? LTR("recovery.neverSaved") : s.originalPath;

    QString body = LTR("recovery.body")
                       .arg(displayName)
                       .arg(s.savedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")))
                       .arg(where);
    if (sessions.size() > 1) {
        body += QStringLiteral("\n\n") + LTR("recovery.alsoFound").arg(sessions.size() - 1);
    }

    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(LTR("recovery.title"));
    box.setText(body);
    QPushButton* recoverBtn = box.addButton(LTR("recovery.recover"), QMessageBox::AcceptRole);
    QPushButton* discardBtn = box.addButton(LTR("recovery.discard"), QMessageBox::DestructiveRole);
    box.addButton(LTR("recovery.later"), QMessageBox::RejectRole);
    box.setDefaultButton(recoverBtn);
    box.exec();

    if (box.clickedButton() == recoverBtn) {
        QString err;
        auto recovered = std::make_unique<Project>();
        if (!recovered->loadFromFile(s.autosavePath, &err)) {
            QMessageBox::warning(this, LTR("recovery.title"), LTR("recovery.failed").arg(err));
            return;
        }
        // Point the recovered project back at the user's real file (or at
        // nothing, if it was never saved) so Ctrl+S does not write into the
        // recovery directory.
        recovered->filePath = s.originalPath;

        m_project = std::move(recovered);
        rebuildProjectDependentUi();

        // The recovered state is by definition not yet in the user's file.
        m_modified = true;
        updateWindowTitle();

        statusBar()->showMessage(LTR("recovery.done").arg(displayName), 6000);
        AutosaveManager::discardSession(s.sessionId);
    } else if (box.clickedButton() == discardBtn) {
        for (const RecoverySession& other : sessions) {
            AutosaveManager::discardSession(other.sessionId);
        }
    }
    // "Later" leaves everything on disk for the next launch.
}

MainWindow::~MainWindow() {
    if (m_playback) {
        m_playback->pause();
    }
    if (m_timelineWidget) {
        m_timelineWidget->setProject(nullptr);
    }
    if (m_mediaPool) {
        m_mediaPool->setProject(nullptr);
    }
    if (m_propertiesPanel) {
        m_propertiesPanel->clearClipSelection();
    }
}

void MainWindow::buildMenus() {
    // buildMenus() re-runs on every language change (updateUiTexts() clears the
    // menu bar and rebuilds it). Actions that appear in more than one menu are
    // owned by the window rather than by a QMenu, so they must be destroyed
    // explicitly here or each rebuild would leak a duplicate set of shortcuts.
    qDeleteAll(m_sharedMenuActions);
    m_sharedMenuActions.clear();
    m_timelineScopedActions.clear();

    // Creates an action once and reuses the same instance in several menus.
    // Registering the *same* QAction twice is fine; creating two actions with
    // the same QKeySequence is not — Qt detects the collision at trigger time
    // and fires neither, which is what silently broke S, Delete,
    // Shift+Delete, Ctrl+Shift+P and Ctrl+, below.
    const auto makeShared = [this](const QString& text, const QKeySequence& shortcut,
                                   auto&& slot, Qt::ShortcutContext context) {
        auto* act = new QAction(text, this);
        if (!shortcut.isEmpty()) {
            act->setShortcut(shortcut);
            act->setShortcutContext(context);
        }
        connect(act, &QAction::triggered, this, slot);
        m_sharedMenuActions.append(act);
        if (context == Qt::WidgetWithChildrenShortcut) m_timelineScopedActions.append(act);
        return act;
    };

    // Single-key editing shortcuts (S, C) are scoped to the timeline widget.
    // As window-level shortcuts they would steal every plain "s"/"c"
    // keystroke from the Explorer search box and the Text panel's editors.
    auto* splitAction = makeShared(LTR("menu.edit.splitAtPlayhead"), QKeySequence(Qt::Key_S),
                                   &MainWindow::onSplitAtPlayhead, Qt::WidgetWithChildrenShortcut);
    auto* deleteClipAction = makeShared(LTR("menu.edit.deleteClip"), QKeySequence::Delete,
                                        &MainWindow::onDeleteSelectedClip, Qt::WidgetWithChildrenShortcut);
    auto* deleteTrackAction = makeShared(LTR("menu.edit.deleteTrack"), QKeySequence(Qt::SHIFT | Qt::Key_Delete),
                                         &MainWindow::onDeleteSelectedTrack, Qt::WidgetWithChildrenShortcut);
    auto* canvasAction = makeShared(LTR("menu.settings.canvas"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_P),
                                    &MainWindow::onProjectSettings, Qt::WindowShortcut);
    auto* preferencesAction = makeShared(LTR("menu.settings.preferences"), QKeySequence(Qt::CTRL | Qt::Key_Comma),
                                         [this]() { openSettingsDialog(SettingsTab::Window); },
                                         Qt::WindowShortcut);

    auto* fileMenu = menuBar()->addMenu(LTR("menu.file"));
    fileMenu->addAction(LTR("menu.file.new"), QKeySequence::New, this, &MainWindow::onNewProject);
    fileMenu->addAction(LTR("menu.file.open"), QKeySequence::Open, this, &MainWindow::onOpenProject);
    fileMenu->addAction(LTR("menu.file.save"), QKeySequence::Save, this, &MainWindow::onSaveProject);
    fileMenu->addAction(LTR("menu.file.saveas"), QKeySequence::SaveAs, this, &MainWindow::onSaveProjectAs);
    fileMenu->addSeparator();
    fileMenu->addAction(canvasAction);
    fileMenu->addSeparator();
    fileMenu->addAction(LTR("menu.file.import"), QKeySequence(Qt::CTRL | Qt::Key_I), this, &MainWindow::onImportRequested);
    fileMenu->addAction(LTR("menu.file.screenRecord"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_R), this, &MainWindow::onScreenRecord);
    fileMenu->addAction(LTR("menu.file.relinkMedia"), this, &MainWindow::onRelinkMissingMedia);
    fileMenu->addSeparator();
    fileMenu->addAction(LTR("menu.file.export"), QKeySequence(Qt::CTRL | Qt::Key_E), this, &MainWindow::onExport);
    fileMenu->addSeparator();
    fileMenu->addAction(LTR("menu.file.quit"), QKeySequence::Quit, this, &QWidget::close);

    auto* editMenu = menuBar()->addMenu(LTR("menu.edit"));
    m_undoAction = editMenu->addAction(LTR("menu.edit.undo"), QKeySequence::Undo, this, &MainWindow::onUndo);
    m_redoAction = editMenu->addAction(LTR("menu.edit.redo"), QKeySequence::Redo, this, &MainWindow::onRedo);
    m_redoAction->setShortcuts({QKeySequence::Redo, QKeySequence(Qt::CTRL | Qt::Key_Y)});

    editMenu->addSeparator();
    auto* cutToolAct = new QAction(LTR("menu.edit.cutTool"), this);
    cutToolAct->setShortcut(QKeySequence(Qt::Key_C));
    cutToolAct->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(cutToolAct, &QAction::triggered, this, [this]() {
        if (m_cutToolAction) m_cutToolAction->toggle();
    });
    m_sharedMenuActions.append(cutToolAct);
    m_timelineScopedActions.append(cutToolAct);
    editMenu->addAction(cutToolAct);
    cutToolAct->setCheckable(true);
    if (m_cutToolAction) {
        cutToolAct->setChecked(m_cutToolAction->isChecked());
        connect(m_cutToolAction, &QAction::toggled, cutToolAct, &QAction::setChecked);
    }

    editMenu->addAction(splitAction);
    editMenu->addAction(deleteClipAction);
    editMenu->addAction(deleteTrackAction);

    editMenu->addSeparator();
    // Clip clipboard actions are timeline-scoped: as window shortcuts they
    // would override Ctrl+C/Ctrl+V inside the Explorer search box and the Text
    // panel's editors, so copying text out of those fields silently copied the
    // selected clip instead.
    editMenu->addAction(makeShared(LTR("legacy.23eff04a1b692e18"), QKeySequence::Copy, [this]() {
        if (m_timelineWidget) m_timelineWidget->copySelectedClip();
    }, Qt::WidgetWithChildrenShortcut));
    editMenu->addAction(makeShared(LTR("legacy.799053df7c13d3c4"), QKeySequence::Paste, [this]() {
        if (m_timelineWidget) m_timelineWidget->pasteClip();
    }, Qt::WidgetWithChildrenShortcut));
    editMenu->addAction(makeShared(LTR("legacy.8121e7734b7c975c"), QKeySequence(Qt::CTRL | Qt::Key_D), [this]() {
        if (m_timelineWidget) m_timelineWidget->duplicateSelectedClip();
    }, Qt::WidgetWithChildrenShortcut));
    editMenu->addSeparator();
    editMenu->addAction(LTR("legacy.66416402a17c78e5"), this, [this]() {
        if (m_timelineWidget) m_timelineWidget->rippleDeleteSelectedClip();
    });
    editMenu->addAction(LTR("legacy.b1f3958eab0e2e2d"), this, [this]() {
        if (m_timelineWidget) m_timelineWidget->nudgeSelectedClip(-m_timelineWidget->frameStepTicks());
    });
    editMenu->addAction(LTR("legacy.59298e4fe2fa749c"), this, [this]() {
        if (m_timelineWidget) m_timelineWidget->nudgeSelectedClip(m_timelineWidget->frameStepTicks());
    });

    editMenu->addSeparator();
    // Likewise Ctrl+A ("select first clip") must not shadow select-all in a
    // text field, and Escape must not be consumed window-wide (it is also how
    // dialogs and the search box's clear button are expected to behave).
    editMenu->addAction(makeShared(LTR("legacy.e1e72fce735799c4"), QKeySequence(Qt::CTRL | Qt::Key_A),
                                   &MainWindow::onSelectFirstClip, Qt::WidgetWithChildrenShortcut));
    editMenu->addAction(makeShared(LTR("legacy.fa61578e9a57ba2d"), QKeySequence(Qt::Key_Escape),
                                   &MainWindow::onDeselectAll, Qt::WidgetWithChildrenShortcut));

    editMenu->addSeparator();
    editMenu->addAction(preferencesAction);

    updateUndoRedoActions();

    auto* timelineMenu = menuBar()->addMenu(LTR("dock.timeline"));
    auto* addLayerMenu = buildAddLayerMenu();
    addLayerMenu->setTitle(LTR("menu.track"));
    timelineMenu->addMenu(addLayerMenu);
    timelineMenu->addAction(LTR("menu.track.addText"), QKeySequence(Qt::CTRL | Qt::Key_T), this, &MainWindow::onAddTextTrack);
    timelineMenu->addAction(LTR("menu.track.addEffectLayer"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_L),
                            this, &MainWindow::onAddEffectLayer);
    timelineMenu->addSeparator();
    timelineMenu->addAction(splitAction);
    timelineMenu->addAction(deleteClipAction);
    timelineMenu->addAction(deleteTrackAction);

    m_viewMenu = menuBar()->addMenu(LTR("menu.view"));
    m_viewMenu->addAction(LTR("menu.view.zoomin"), QKeySequence::ZoomIn, this, &MainWindow::onZoomIn);
    m_viewMenu->addAction(LTR("menu.view.zoomout"), QKeySequence::ZoomOut, this, &MainWindow::onZoomOut);
    m_viewMenu->addAction(LTR("menu.view.zoomfit"), QKeySequence(Qt::SHIFT | Qt::Key_Z), this, &MainWindow::onZoomToFit);
    m_viewMenu->addSeparator();

    // Snap toggle: when on (default), clip edges/keyframes/playhead magnetize
    // to each other during drags. Persisted and re-applied to every newly
    // created TimelineWidget (see rebuildProjectDependentUi).
    {
        QSettings snapPrefs("HyggshiCut", "Preferences");
        m_snapAction = m_viewMenu->addAction(LTR("legacy.4d53640d8dbe2707"));
        m_snapAction->setCheckable(true);
        m_snapAction->setChecked(snapPrefs.value("timeline/snapEnabled", true).toBool());
        connect(m_snapAction, &QAction::toggled, this, [this](bool on) {
            QSettings p("HyggshiCut", "Preferences");
            p.setValue("timeline/snapEnabled", on);
            if (m_timelineWidget) m_timelineWidget->setSnapEnabled(on);
        });
    }

    m_viewMenu->addSeparator();

    auto* meterAct = m_viewMenu->addAction(LTR("legacy.91fc73435c699939"));
    meterAct->setCheckable(true);
    meterAct->setChecked(false);
    connect(meterAct, &QAction::toggled, this, [this](bool checked) {
        if (m_preview) m_preview->setAudioMeterVisible(checked);
    });
    m_viewMenu->addSeparator();
    m_viewMenu->addAction(LTR("windowSettings.resetLayout"), this, &MainWindow::resetDockLayout);
    m_viewMenu->addSeparator();

    // --- Settings & Extensions Menu ---
    auto* settingsMenu = menuBar()->addMenu(LTR("menu.settings"));
    settingsMenu->addAction(preferencesAction);
    settingsMenu->addAction(canvasAction);
    settingsMenu->addSeparator();

    // Theme / Appearance Submenu (Dark, Light, System)
    auto* themeSubMenu = settingsMenu->addMenu(LTR("menu.settings.theme"));
    auto* themeGroup = new QActionGroup(this);
    themeGroup->setExclusive(true);
    const QString curTheme = ThemeManager::currentTheme();
    struct ThemeItem { QString key; QString code; };
    const ThemeItem themeItems[] = {
        { "menu.settings.theme.dark", "dark" },
        { "menu.settings.theme.light", "light" },
        { "menu.settings.theme.system", "system" }
    };
    for (const auto& item : themeItems) {
        auto* act = themeSubMenu->addAction(LTR(item.key));
        act->setCheckable(true);
        act->setChecked(curTheme == item.code);
        themeGroup->addAction(act);
        const QString code = item.code;
        connect(act, &QAction::triggered, this, [this, code]() {
            onThemeSelected(code);
        });
    }

    // Graphics Backend Submenu (OpenGL 3.3, Latest OpenGL, Vulkan)
    auto* backendSubMenu = settingsMenu->addMenu(LTR("menu.settings.graphicsBackend"));
    auto* backendGroup = new QActionGroup(this);
    backendGroup->setExclusive(true);

    QSettings prefSettings("HyggshiCut", "Preferences");
    const QString curBackend = prefSettings.value("graphicsBackend", "opengl33").toString();

    struct BackendItem {
        QString key;
        QString code;
    };
    const BackendItem backendItems[] = {
        { "menu.settings.backend.gl33", "opengl33" },
        { "menu.settings.backend.glLatest", "opengl_latest" },
        { "menu.settings.backend.vulkan", "vulkan" }
    };

    for (const auto& item : backendItems) {
        QString text = LTR(item.key);
        auto* act = backendSubMenu->addAction(text);
        act->setCheckable(true);
        act->setChecked(curBackend == item.code);
        backendGroup->addAction(act);
        const QString code = item.code;
        connect(act, &QAction::triggered, this, [this, code]() {
            onGraphicsBackendSelected(code);
        });
    }

    // Language Submenu
    auto* langSubMenu = settingsMenu->addMenu(LTR("menu.settings.language"));
    const auto availableLangs = LanguageManager::instance().availableLanguages();
    const QString curLang = LanguageManager::instance().currentLanguage();

    for (const auto& l : availableLangs) {
        auto* act = langSubMenu->addAction(l.nativeName);
        act->setCheckable(true);
        act->setChecked(l.languageCode == curLang);
        const QString code = l.languageCode;
        connect(act, &QAction::triggered, this, [this, code]() {
            onLanguageSelected(code);
        });
    }
    langSubMenu->addSeparator();
    langSubMenu->addAction(LTR("lang.loadFile"), this, &MainWindow::onLoadCustomLanguage);

    // Proxy Submenu
    auto* proxySubMenu = settingsMenu->addMenu(LTR("menu.settings.proxy"));
    m_useProxyAction = proxySubMenu->addAction(LTR("menu.view.useProxy"));
    m_useProxyAction->setCheckable(true);
    m_useProxyAction->setChecked(prefSettings.value("proxy/useProxy", true).toBool());
    connect(m_useProxyAction, &QAction::toggled, this, &MainWindow::onToggleUseProxy);

    proxySubMenu->addAction(LTR("menu.settings.generateProxies"), this, &MainWindow::onGenerateProxiesForAll);
    proxySubMenu->addAction(LTR("menu.settings.proxy.openSettings"), this, [this]() {
        openSettingsDialog(SettingsTab::Proxy);
    });

    settingsMenu->addSeparator();
    settingsMenu->addAction(LTR("menu.settings.checkEnvironment"), this, [this]() {
        openSettingsDialog(SettingsTab::Environment);
    });
    settingsMenu->addAction(LTR("menu.settings.plugins"), this, &MainWindow::onOpenPluginManager);
    settingsMenu->addSeparator();
    settingsMenu->addAction(LTR("menu.settings.about"), this, &MainWindow::onAbout);

    // --- Performance Menu ---
    auto* perfMenu = menuBar()->addMenu(LTR("menu.perf"));
    perfMenu->addAction(LTR("menu.settings.generateProxies"), this, &MainWindow::onGenerateProxiesForAll);
    auto* perfProxyAct = perfMenu->addAction(LTR("menu.view.useProxy"));
    perfProxyAct->setCheckable(true);
    perfProxyAct->setChecked(m_useProxyAction->isChecked());
    connect(perfProxyAct, &QAction::toggled, m_useProxyAction, &QAction::setChecked);

    // --- Help Menu ---
    auto* helpMenu = menuBar()->addMenu(LTR("menu.help"));
    helpMenu->addAction(LTR("menu.settings.checkEnvironment"), this, [this]() {
        openSettingsDialog(SettingsTab::Environment);
    });
    helpMenu->addSeparator();
    helpMenu->addAction(LTR("menu.help.about"), this, &MainWindow::onAbout);

    // The timeline-scoped shortcuts only work once their actions are added to
    // the widget they are scoped to.
    attachTimelineShortcuts();
}

void MainWindow::attachTimelineShortcuts() {
    if (!m_timelineWidget) return;
    for (QAction* act : m_timelineScopedActions) {
        if (!act) continue;
        if (!m_timelineWidget->actions().contains(act)) {
            m_timelineWidget->addAction(act);
        }
    }
}

void MainWindow::buildToolbar() {
    if (!m_mainToolbar) {
        m_mainToolbar = addToolBar(tr("Toolbar"));
        m_mainToolbar->setObjectName("MainToolbar");
        m_mainToolbar->setMovable(false);
    }
    m_mainToolbar->clear();
    m_mainToolbar->setIconSize(QSize(16, 16));
    m_mainToolbar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_mainToolbar->setMinimumHeight(50);
    m_mainToolbar->setMaximumHeight(54);

    auto* brand = new QLabel(QStringLiteral("HC  HyggshiCut"), this);
    brand->setObjectName(QStringLiteral("appBrand"));
    brand->setMargin(8);
    m_mainToolbar->addWidget(brand);
    m_mainToolbar->addSeparator();

    const bool wasCutChecked = m_cutToolAction ? m_cutToolAction->isChecked() : false;

    QAction* saveAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_DialogSaveButton),
                                                   LTR("toolbar.save"), this, [this]() { onSaveProject(); });
    saveAction->setToolTip(LTR("toolbar.save"));
    QAction* importAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_FileDialogNewFolder),
                                                     LTR("toolbar.import"), this, &MainWindow::onImportRequested);
    importAction->setToolTip(LTR("toolbar.import"));
    m_mainToolbar->addSeparator();

    if (m_undoAction) {
        m_undoAction->setIcon(style()->standardIcon(QStyle::SP_ArrowBack));
        m_mainToolbar->addAction(m_undoAction);
    }
    if (m_redoAction) {
        m_redoAction->setIcon(style()->standardIcon(QStyle::SP_ArrowForward));
        m_mainToolbar->addAction(m_redoAction);
    }
    m_mainToolbar->addSeparator();

    m_cutToolAction = new QAction(LTR("menu.edit.cutTool"), this);
    m_cutToolAction->setText(LTR("menu.edit.cutTool"));
    m_cutToolAction->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    m_cutToolAction->setToolTip(LTR("menu.edit.cutTool"));
    m_cutToolAction->setCheckable(true);
    m_cutToolAction->setChecked(wasCutChecked);
    connect(m_cutToolAction, &QAction::toggled, this, &MainWindow::onToggleCutTool);
    m_mainToolbar->addAction(m_cutToolAction);

    m_mainToolbar->addSeparator();
    auto* splitAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_MediaSeekForward),
                                                 LTR("menu.edit.splitAtPlayhead"), this, &MainWindow::onSplitAtPlayhead);
    splitAction->setToolTip(LTR("menu.edit.splitAtPlayhead"));
    auto* deleteClipAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_TrashIcon),
                                                       LTR("menu.edit.deleteClip"), this, &MainWindow::onDeleteSelectedClip);
    deleteClipAction->setToolTip(LTR("menu.edit.deleteClip"));
    auto* deleteTrackAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_DialogDiscardButton),
                                                        LTR("menu.edit.deleteTrack"), this, &MainWindow::onDeleteSelectedTrack);
    deleteTrackAction->setToolTip(LTR("menu.edit.deleteTrack"));
    m_mainToolbar->addSeparator();
    auto* addLayerBtn = new QToolButton(this);
    addLayerBtn->setText("+ " + LTR("menu.track"));
    addLayerBtn->setPopupMode(QToolButton::InstantPopup);
    addLayerBtn->setMenu(buildAddLayerMenu());
    m_mainToolbar->addWidget(addLayerBtn);
    m_mainToolbar->addSeparator();
    auto* zoomInAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_ArrowUp),
                                                  LTR("menu.view.zoomin"), this, &MainWindow::onZoomIn);
    zoomInAction->setToolTip(LTR("menu.view.zoomin"));
    auto* zoomOutAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_ArrowDown),
                                                   LTR("menu.view.zoomout"), this, &MainWindow::onZoomOut);
    zoomOutAction->setToolTip(LTR("menu.view.zoomout"));
    auto* zoomFitAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_DesktopIcon),
                                                   LTR("menu.view.zoomfit"), this, &MainWindow::onZoomToFit);
    zoomFitAction->setToolTip(LTR("menu.view.zoomfit"));
    m_mainToolbar->addSeparator();
    auto* spacer = new QWidget(this);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_mainToolbar->addWidget(spacer);
    QAction* exportAction = m_mainToolbar->addAction(style()->standardIcon(QStyle::SP_DialogApplyButton),
                                                      LTR("toolbar.export"), this, &MainWindow::onExport);
    if (QWidget* exportButton = m_mainToolbar->widgetForAction(exportAction)) {
        exportButton->setProperty("accentAction", true);
        if (auto* toolButton = qobject_cast<QToolButton*>(exportButton)) {
            toolButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        }
    }
}

QMenu* MainWindow::buildAddLayerMenu() {
    auto* menu = new QMenu(this);
    menu->addAction(LTR("menu.track.addVideo"), this, &MainWindow::onAddVideoTrack);
    menu->addAction(LTR("menu.track.addImage"), this, &MainWindow::onAddImageTrack);
    menu->addAction(LTR("menu.track.addAudio"), this, &MainWindow::onAddAudioTrack);
    menu->addAction(LTR("menu.track.addText"), this, &MainWindow::onAddTextTrack);
    menu->addAction(LTR("menu.track.addEffectLayer"), this, &MainWindow::onAddEffectLayer);
    menu->addSeparator();
    menu->addAction(LTR("menu.track.deleteSelected"), this, &MainWindow::onDeleteSelectedTrack);
    return menu;
}

void MainWindow::ensureDocks() {
    // Docks are created a single time for the whole window and then kept
    // alive; only their contents are swapped by rebuildProjectDependentUi().
    // This is deliberate: deleting and re-adding QDockWidgets on every
    // project (re)build can leave a stale layout inside QMainWindow that
    // crashes in Qt's own dock code on some setups.
    if (m_mediaDock) return;

    setCorner(Qt::BottomLeftCorner, Qt::BottomDockWidgetArea);
    setCorner(Qt::BottomRightCorner, Qt::BottomDockWidgetArea);
    setCorner(Qt::TopLeftCorner, Qt::LeftDockWidgetArea);
    setCorner(Qt::TopRightCorner, Qt::RightDockWidgetArea);

    m_mediaDock = new QDockWidget(LTR("dock.mediaPool"), this);
    m_mediaDock->setObjectName("MediaPoolDock");
    m_mediaDock->setMinimumWidth(320);
    m_mediaDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::LeftDockWidgetArea, m_mediaDock);

    m_timelineDock = new QDockWidget(LTR("dock.timeline"), this);
    m_timelineDock->setObjectName("TimelineDock");
    m_timelineDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::BottomDockWidgetArea, m_timelineDock);

    // Single right-hand Inspector dock. Its content (PropertiesPanel) hosts
    // the tabbed Transform / Effects / Text / Audio editors plus the Media
    // info page, replacing the four previously tabified docks.
    m_propertiesDock = new QDockWidget(LTR("dock.properties"), this);
    m_propertiesDock->setObjectName("PropertiesDock");
    m_propertiesDock->setMinimumWidth(330);
    m_propertiesDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::RightDockWidgetArea, m_propertiesDock);
}
void MainWindow::rebuildProjectDependentUi() {
    // PlaybackController owns a raw Project* because it is tightly coupled to
    // the currently displayed timeline. When New/Open replaces m_project,
    // the old Project is destroyed; keeping the old controller alive leaves
    // a dangling pointer and the first seek/render can segfault. Always tear
    // the controller down before rebuilding project-dependent UI, then create
    // a fresh controller below for the new Project instance.
    // The controller owns decoders/timers tied to the previous Project.
    // Tear it down before replacing any project-dependent widgets.
    if (m_playback) {
        m_playback->pause();
        m_playback.reset();
    }

    // PreviewWidget is session-owned and survives New/Open. Clear its visual
    // selection before rebinding the timeline, or the previous project's
    // transform box can remain over an empty project with no selected clip.
    if (m_preview) m_preview->clearTransformOverlay();

    // Selection IDs belong to the old project and must never leak into a
    // newly opened project.
    m_selectedTrackId.clear();
    m_selectedClipId.clear();
    m_lastSelectedAssetId.clear();

    // The three QDockWidget shells are created once (ensureDocks) and reused
    // for the whole window session. Here we only (re)create each dock's
    // content for the (possibly new) Project and bind it into the existing
    // dock — we do NOT remove/delete/re-add the docks (see ensureDocks).
    ensureDocks();

    m_mediaPool = new MediaPoolWidget(m_project.get(), m_proxyManager.get(), this);
    m_mediaDock->setWidget(m_mediaPool);

    m_timelineWidget = new TimelineWidget(m_project.get(), this);
    m_timelineWidget->setCutToolActive(m_cutToolAction && m_cutToolAction->isChecked());
    if (m_snapAction) m_timelineWidget->setSnapEnabled(m_snapAction->isChecked());
    // The timeline is recreated for every New/Open project, so the
    // timeline-scoped shortcuts (S, C, Delete, Shift+Delete) have to be
    // re-registered on the new widget or they stop working after the first
    // project switch.
    attachTimelineShortcuts();
    auto* scrollArea = new TimelineScrollArea(m_timelineWidget, this);
    scrollArea->setWidget(m_timelineWidget);
    scrollArea->setWidgetResizable(false);
    scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_timelineDock->setWidget(scrollArea);

    m_propertiesPanel = new PropertiesPanel(this);
    m_propertiesDock->setWidget(m_propertiesPanel);

    // Non-owning pointers into the Inspector's sub-panels, kept so the
    // existing signal wiring and per-frame update calls below are unchanged.
    m_transformPanel = m_propertiesPanel->transformPanel();
    m_textPanel = m_propertiesPanel->textPanel();
    m_audioFilterPanel = m_propertiesPanel->audioFilterPanel();
    m_effectsPanel = m_propertiesPanel->effectsPanel();

    connect(m_transformPanel, &TransformPanel::transformEdited, this, &MainWindow::onTransformEdited);
    connect(m_textPanel, &TextPanel::textEdited, this, &MainWindow::onTextEdited);
    connect(m_audioFilterPanel, &AudioFilterPanel::audioFiltersEdited, this, &MainWindow::onAudioFiltersEdited);
    connect(m_effectsPanel, &EffectsPanel::effectsEdited, this, &MainWindow::onEffectsEdited);

    m_playback = std::make_unique<PlaybackController>(m_project.get(), m_preview->glWidget(),
                                                        m_proxyManager.get(), this);
    m_playback->setUseProxy(m_useProxyAction ? m_useProxyAction->isChecked() : true);
    m_preview->setCanvasSize(m_project->timeline().videoWidth, m_project->timeline().videoHeight);

    connect(m_mediaPool, &MediaPoolWidget::importRequested, this, &MainWindow::onImportRequested);
    connect(m_mediaPool, &MediaPoolWidget::recordScreenRequested, this, &MainWindow::onScreenRecord);
    connect(m_project.get(), &Project::assetsChanged, m_mediaPool, &MediaPoolWidget::refresh);
    connect(m_mediaPool, &MediaPoolWidget::assetSelected, this, &MainWindow::onMediaAssetSelected);
    connect(m_mediaPool, &MediaPoolWidget::textPresetRequested, this, &MainWindow::onTextPresetRequested);
    connect(m_mediaPool, &MediaPoolWidget::effectPresetRequested, this, &MainWindow::onEffectPresetRequested);
    connect(m_mediaPool, &MediaPoolWidget::transitionPresetRequested, this, &MainWindow::onTransitionPresetRequested);
    connect(m_mediaPool, &MediaPoolWidget::soundPresetRequested, this, &MainWindow::onSoundPresetRequested);
    connect(m_mediaPool, &MediaPoolWidget::assetActivated, this, [this](QString assetId) {
        auto asset = m_project->findAsset(assetId);
        if (!asset) return;
        // Real audio+video playback of the raw source file via libmpv — the
        // timeline preview (PlaybackController/GLVideoWidget) only ever
        // draws silent frames, so this is the one place HyggshiCut can
        // actually let you *listen* to a clip before dragging it in.
        auto* dlg = new SourcePreviewDialog(asset->filePath, asset->displayName, this);
        dlg->setModal(false);
        dlg->show();
    });

    connect(m_timelineWidget, &TimelineWidget::seekRequested, this, &MainWindow::onSeekRequested);
    connect(m_timelineWidget, &TimelineWidget::timelineEdited, this, &MainWindow::onTimelineEdited);
    connect(m_timelineWidget, &TimelineWidget::selectionChanged, this, &MainWindow::onTimelineSelectionChanged);
    connect(m_timelineWidget, &TimelineWidget::togglePlaybackRequested, m_playback.get(),
            &PlaybackController::togglePlay);
    connect(m_timelineWidget, &TimelineWidget::zoomChanged, this, &MainWindow::updateZoomLabel);
    updateZoomLabel(m_timelineWidget->zoom());

    connect(m_preview, &PreviewWidget::playPauseClicked, m_playback.get(), &PlaybackController::togglePlay);
    connect(m_preview, &PreviewWidget::seekRequested, this, &MainWindow::onSeekRequested);
    connect(m_preview, &PreviewWidget::scrubStarted, this, [this]() {
        // Scrubbing the preview seek bar should be silent and deterministic
        // (CapCut-style): remember the play state and pause so the playhead
        // and audio don't fight the cursor mid-drag. Before this, seeking
        // while playing re-seeded audio output on every movement, producing
        // stutter and a jittery preview.
        m_scrubWasPlaying = m_playback && m_playback->isPlaying();
        if (m_scrubWasPlaying) m_playback->pause();
    });
    connect(m_preview, &PreviewWidget::scrubFinished, this, [this]() {
        if (m_scrubWasPlaying && m_playback) m_playback->play();
        m_scrubWasPlaying = false;
    });
    connect(m_preview, &PreviewWidget::previewTransformDragStarted, this, &MainWindow::onPreviewTransformDragStarted);
    connect(m_preview, &PreviewWidget::previewTransformChanged, this, &MainWindow::onPreviewTransformChanged);
    connect(m_preview, &PreviewWidget::previewTransformCommitted, this, &MainWindow::onPreviewTransformCommitted);

    connect(m_playback.get(), &PlaybackController::positionChanged, this, [this](Ticks t) {
        m_preview->setPosition(t);
        m_timelineWidget->setPlayheadTime(t);
        if (m_transformPanel) m_transformPanel->setCurrentTime(t);
        if (!m_selectedTrackId.isEmpty() && !m_selectedClipId.isEmpty()) {
            Track* track = m_project->timeline().findTrack(m_selectedTrackId);
            Clip* clip = track ? track->findClip(m_selectedClipId) : nullptr;
            if (clip && (clip->type == ClipType::Video || clip->type == ClipType::Image)) {
                m_preview->updateOverlayTransform(clip->transformAt(t));
            }
        }
    });
    connect(m_playback.get(), &PlaybackController::playingChanged, m_preview, &PreviewWidget::setPlaying);
    connect(m_playback.get(), &PlaybackController::audioLevelsChanged, m_preview, &PreviewWidget::setAudioLevels);

    m_mediaPool->refresh();
    m_timelineWidget->refresh();
    m_preview->setDuration(m_project->timeline().totalDuration());
    m_preview->setPosition(0);

    // QOpenGLWidget may not have an initialized context yet. Rendering here
    // synchronously is unsafe when this function is called while replacing a
    // project. Defer the first seek/render until the event loop has returned.
    PlaybackController* playbackForInitialFrame = m_playback.get();
    QTimer::singleShot(0, this, [this, playbackForInitialFrame]() {
        if (m_playback.get() != playbackForInitialFrame || !m_project) return;
        m_playback->seek(0);
    });

    // Proportional initial sizing for docks
    resizeDocks({m_mediaDock, m_propertiesDock}, {350, 370}, Qt::Horizontal);
    const int initTimelineH = std::clamp(height() * 28 / 100, 220, 340);
    resizeDocks({m_timelineDock}, {initTimelineH}, Qt::Vertical);

    m_modified = false;
    updateWindowTitle();
    updateUndoRedoActions();
    refreshTextPreview();
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    if (!m_initialLayoutDone) {
        m_initialLayoutDone = true;
        WindowSettings ws = WindowSettings::loadFromPreferences();
        applyWindowSettings(ws);

        if (ws.startupMode == "maximized") {
            setWindowState(windowState() | Qt::WindowMaximized);
        } else if (ws.startupMode == "fullscreen") {
            setWindowState(windowState() | Qt::WindowFullScreen);
        } else if (ws.startupMode == "default") {
            resize(1400, 900);
        } else {
            QSettings prefSettings("HyggshiCut", "Preferences");
            if (prefSettings.contains("window/geometry")) {
                restoreGeometry(prefSettings.value("window/geometry").toByteArray());
            }
            if (prefSettings.contains("window/state")) {
                restoreState(prefSettings.value("window/state").toByteArray());
            }
        }

        QTimer::singleShot(50, this, [this]() {
            if (m_timelineDock) {
                const int timelineH = std::clamp(height() * 28 / 100, 220, 340);
                resizeDocks({m_timelineDock}, {timelineH}, Qt::Vertical);
            }
            if (m_mediaDock && m_propertiesDock) {
                resizeDocks({m_mediaDock, m_propertiesDock}, {350, 370}, Qt::Horizontal);
            }
        });
    }
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    if (m_timelineDock && isVisible()) {
        if (m_timelineDock->height() < 150) {
            const int timelineH = std::clamp(height() * 28 / 100, 220, 340);
            resizeDocks({m_timelineDock}, {timelineH}, Qt::Vertical);
        }
    }
}

void MainWindow::updateWindowTitle() {
    const QString name = m_project->name;
    const QString path = m_project->filePath.isEmpty() ? LTR("legacy.e445864fc0fadc1b") : m_project->filePath;
    setWindowTitle(QString("%1HyggshiCut — %2 [%3]").arg(m_modified ? "* " : "", name, path));
}

void MainWindow::generateThumbnail(const MediaAssetPtr& asset) {
    if (!asset || !asset->hasVideo()) return;
    Decoder d;
    QString err;
    if (!d.open(asset->filePath, &err)) return;
    const Ticks probeAt = std::min<Ticks>(asset->duration / 10, secondsToTicks(1.0));
    asset->thumbnail = d.grabThumbnail(probeAt);
}

void MainWindow::generateWaveform(const MediaAssetPtr& asset) {
    if (!asset || !asset->hasAudio()) return;
    Decoder d;
    QString err;
    if (!d.open(asset->filePath, &err)) return;
    asset->waveformPeaks = d.computeWaveformPeaks(MediaAsset::kWaveformBucketsPerSecond);
}

void MainWindow::onImportRequested() {
    const QStringList files = QFileDialog::getOpenFileNames(
        this, LTR("legacy.8537b0df1d224a32"), QString(),
        LTR("legacy.0f578b71802d774a"));
    if (files.isEmpty()) return;

    QStringList failures;
    for (const auto& file : files) {
        QString err;
        auto asset = m_project->importMedia(file, &err);
        if (!asset) {
            failures << QString("%1: %2").arg(file, err);
            continue;
        }
        generateThumbnail(asset);
        generateWaveform(asset);
        QSettings pref("HyggshiCut", "Preferences");
        if (pref.value("proxy/autoGenerate", false).toBool() && m_proxyManager && asset->hasVideo()) {
            m_proxyManager->requestProxy(asset);
        }
    }
    m_mediaPool->refresh();
    m_modified = true;
    updateWindowTitle();

    if (!failures.isEmpty()) {
        QMessageBox::warning(this, LTR("legacy.9d54eb68746fae95"), failures.join("\n"));
    }
}

void MainWindow::onScreenRecord() {
    ScreenRecordDialog dlg(this);
    connect(&dlg, &ScreenRecordDialog::recordingCompleted, this,
            [this](const QString& filePath, bool autoImport, bool insertTimeline) {
        if (autoImport) {
            importFileAndAddToProject(filePath, insertTimeline);
        }
    });
    dlg.exec();
}

void MainWindow::importFileAndAddToProject(const QString& filePath, bool addToTimeline) {
    if (filePath.isEmpty() || !QFile::exists(filePath)) return;

    QString err;
    auto asset = m_project->importMedia(filePath, &err);
    if (!asset) {
        QMessageBox::warning(this, LTR("legacy.09c8dfc1f93ed83a"), err);
        return;
    }
    generateThumbnail(asset);
    generateWaveform(asset);
    QSettings pref("HyggshiCut", "Preferences");
    if (pref.value("proxy/autoGenerate", false).toBool() && m_proxyManager && asset->hasVideo()) {
        m_proxyManager->requestProxy(asset);
    }
    m_mediaPool->refresh();
    m_modified = true;
    updateWindowTitle();

    if (addToTimeline && m_timelineWidget) {
        m_project->pushUndoSnapshot();
        // Find or create a visual track
        Track* targetTrack = nullptr;
        for (auto& track : m_project->timeline().tracks()) {
            if (track.type == TrackType::Visual && !track.locked) {
                targetTrack = &track;
                break;
            }
        }
        if (!targetTrack) {
            const QString name = QString("Visual %1").arg(m_project->timeline().tracks().size() + 1);
            targetTrack = &m_project->timeline().addTrack(TrackType::Visual, name);
        }

        Clip clip;
        clip.assetId = asset->id;
        clip.type = ClipType::Video;
        clip.sourceIn = 0;
        clip.sourceOut = asset->duration > 0 ? asset->duration : secondsToTicks(5.0);

        // Place at current playhead position without overlapping existing clips
        Ticks placedStart = m_playback ? m_playback->currentTime() : 0;
        const Ticks duration = clip.timelineDuration();
        const auto& existing = targetTrack->clips();
        for (size_t guard = 0; guard < existing.size() + 1; ++guard) {
            bool collided = false;
            for (const auto& other : existing) {
                const Ticks oStart = other.timelineStart;
                const Ticks oEnd = other.timelineStart + other.timelineDuration();
                if (placedStart < oEnd && (placedStart + duration) > oStart) {
                    placedStart = oEnd;
                    collided = true;
                    break;
                }
            }
            if (!collided) break;
        }
        clip.timelineStart = placedStart;
        targetTrack->addClip(std::move(clip));
        onTimelineEdited();
        if (m_playback) m_playback->seek(placedStart);
    }
}

void MainWindow::onNewProject() {
    if (!maybeSaveUnsavedChanges()) return;
    auto newProj = std::make_unique<Project>();
    ProjectSettingsDialog dlg(newProj.get(), true, this);
    if (dlg.exec() != QDialog::Accepted) return;

    m_project = std::move(newProj);
    // Autosave holds a raw Project*; re-point it or it would keep
    // snapshotting the destroyed previous project.
    startAutosaveForCurrentProject();
    m_project->name = dlg.projectName();
    m_project->timeline().videoWidth = dlg.videoWidth();
    m_project->timeline().videoHeight = dlg.videoHeight();
    m_project->timeline().frameRate = dlg.frameRate();

    m_project->timeline().addTrack(TrackType::Visual, tr("Visual 1"));
    m_project->timeline().addTrack(TrackType::Audio, tr("Audio 1"));
    rebuildProjectDependentUi();
    updateWindowTitle();
}

void MainWindow::onProjectSettings() {
    if (!m_project) return;
    ProjectSettingsDialog dlg(m_project.get(), false, this);
    if (dlg.exec() == QDialog::Accepted) {
        m_project->name = dlg.projectName();
        m_project->timeline().videoWidth = dlg.videoWidth();
        m_project->timeline().videoHeight = dlg.videoHeight();
        m_project->timeline().frameRate = dlg.frameRate();
        m_preview->setCanvasSize(dlg.videoWidth(), dlg.videoHeight());
        m_modified = true;
        updateWindowTitle();
        if (m_playback) m_playback->seek(m_playback->currentTime());
    }
}

void MainWindow::onOpenProject() {
    if (!maybeSaveUnsavedChanges()) return;
    const QString path = QFileDialog::getOpenFileName(
        this, LTR("legacy.f990c9d8fdb1e547"), QString(),
        LTR("legacy.c3863be0bbedad5f"));
    if (path.isEmpty()) return;

    QString err;
    if (!openProjectFromFile(path, &err)) {
        QMessageBox::critical(this, LTR("legacy.e35cebfb3d0bf57d"), err);
    }
}

bool MainWindow::openProjectFromFile(const QString& path, QString* errorOut) {
    auto newProject = std::make_unique<Project>();
    if (!newProject->loadFromFile(path, errorOut)) {
        return false;
    }

    // Thumbnails and audio waveforms are derived in-memory data produced at
    // import time and are deliberately NOT stored in the .hcproj file (they
    // would bloat it and go stale). loadFromFile() re-probes each asset's
    // metadata but not its preview image, so without this pass the media
    // pool would reopen with every image/video row blank. Regenerate them
    // now so reopening a project looks exactly like the session it was
    // saved in. Missing/unlinkable media is handled inside each helper
    // (the decoder simply fails to open and we skip it).
    for (const auto& asset : newProject->assets()) {
        generateThumbnail(asset);
        generateWaveform(asset);
    }

    m_project = std::move(newProject);
    // Autosave holds a raw Project*; re-point it or it would keep
    // snapshotting the destroyed previous project.
    startAutosaveForCurrentProject();
    m_modified = false;
    rebuildProjectDependentUi();
    updateWindowTitle();
    return true;
}

bool MainWindow::onSaveProject() {
    if (m_project->filePath.isEmpty()) {
        return onSaveProjectAs();
    }
    QString err;
    if (!m_project->saveToFile(m_project->filePath, &err)) {
        QMessageBox::critical(this, LTR("legacy.3c0a5f2fe2b6e614"), err);
        return false;
    } else {
        m_modified = false;
        updateWindowTitle();
        statusBar()->showMessage(LTR("legacy.05e9d06f7025adaf").arg(m_project->filePath), 3000);
        return true;
    }
}

bool MainWindow::onSaveProjectAs() {
    QString initialPath = m_project->filePath;
    if (initialPath.isEmpty()) {
        initialPath = m_project->name.isEmpty() ? "Untitled.hcproj" : (m_project->name + ".hcproj");
    }
    QString path = QFileDialog::getSaveFileName(
        this, LTR("legacy.29db109dc4763793"), initialPath,
        LTR("legacy.c3863be0bbedad5f"));
    if (path.isEmpty()) return false;

    if (!path.endsWith(".hcproj", Qt::CaseInsensitive)) {
        path += ".hcproj";
    }

    m_project->name = QFileInfo(path).completeBaseName();
    QString err;
    if (!m_project->saveToFile(path, &err)) {
        QMessageBox::critical(this, LTR("legacy.3c0a5f2fe2b6e614"), err);
        return false;
    } else {
        m_modified = false;
        updateWindowTitle();
        statusBar()->showMessage(LTR("legacy.05e9d06f7025adaf").arg(path), 3000);
        return true;
    }
}

void MainWindow::onExport() {
    ExportDialog dialog(m_project.get(), this);
    dialog.exec();
}

void MainWindow::onAddVideoTrack() {
    m_project->pushUndoSnapshot();
    m_project->timeline().addTrack(TrackType::Visual,
        tr("Video %1").arg(m_project->timeline().tracks().size() + 1));
    onTimelineEdited();
}

void MainWindow::onAddImageTrack() {
    // Image layers live on a Visual track (same compositing/overlay rules
    // as video); only the display name differs so the timeline reads clearly.
    m_project->pushUndoSnapshot();
    m_project->timeline().addTrack(TrackType::Visual,
        LTR("legacy.dc43f95f8cfd8f99").arg(m_project->timeline().tracks().size() + 1));
    onTimelineEdited();
}

void MainWindow::onAddAudioTrack() {
    m_project->pushUndoSnapshot();
    m_project->timeline().addTrack(TrackType::Audio,
        tr("Audio %1").arg(m_project->timeline().tracks().size() + 1));
    onTimelineEdited();
}

void MainWindow::onAddTextTrack() {
    // Adds a Text track with one title clip spanning the current timeline
    // (or 5s if the timeline is still empty). Double-click the Text clip on
    // the timeline to edit its label afterwards.
    m_project->pushUndoSnapshot();
    auto& tl = m_project->timeline();
    Track& textTrack = tl.addTrack(TrackType::Visual,
        LTR("legacy.e5c0ffc31d8a7451").arg(tl.tracks().size() + 1));

    Clip clip;
    clip.type = ClipType::Text;
    clip.displayLabel = LTR("legacy.df5a00098bccde73");
    clip.sourceIn = 0;
    const Ticks tlDur = tl.totalDuration();
    clip.sourceOut = tlDur > 0 ? tlDur : secondsToTicks(5.0);
    clip.timelineStart = 0;
    textTrack.addClip(std::move(clip));

    onTimelineEdited();
}

void MainWindow::onAddEffectLayer() {
    // The heavy lifting (track choice, undo snapshot, selection, re-render)
    // lives in TimelineWidget so the menu action, the timeline's right-click
    // menu and the Explorer's drag & drop all behave identically.
    if (!m_timelineWidget) return;
    m_timelineWidget->addEffectLayer();
    statusBar()->showMessage(LTR("legacy.96a0d14be2833bc0"), 4000);
}

void MainWindow::onSplitAtPlayhead() { m_timelineWidget->splitAtPlayhead(); }
void MainWindow::onDeleteSelectedClip() { m_timelineWidget->deleteSelectedClip(); }
void MainWindow::onDeleteSelectedTrack() { m_timelineWidget->deleteSelectedTrack(); }
void MainWindow::onZoomIn() { if (m_timelineWidget) m_timelineWidget->zoomBy(1.25); }
void MainWindow::onZoomOut() { if (m_timelineWidget) m_timelineWidget->zoomBy(1.0 / 1.25); }
void MainWindow::onZoomToFit() { if (m_timelineWidget) m_timelineWidget->zoomToFit(); }

void MainWindow::updateZoomLabel(double pixelsPerSecond) {
    if (!m_zoomLabel) return;
    // Report zoom relative to the default (60 px/s = 100%).
    const int pct = static_cast<int>(std::lround(pixelsPerSecond / 60.0 * 100.0));
    m_zoomLabel->setText(LTR("status.zoom").arg(pct));
}

void MainWindow::onToggleCutTool(bool checked) {
    if (m_timelineWidget) m_timelineWidget->setCutToolActive(checked);
    statusBar()->showMessage(checked
        ? LTR("legacy.7b8642e28c1f6348")
        : QString(), checked ? 0 : 1);
}

void MainWindow::onUndo() {
    if (!m_project || !m_project->canUndo()) {
        statusBar()->showMessage(LTR("legacy.8c8cc9807e375b54"), 2500);
        return;
    }
    if (!m_project->undo()) return;
    if (m_playback) m_playback->pause();
    if (m_timelineWidget) m_timelineWidget->clearSelection();
    m_selectedTrackId.clear();
    m_selectedClipId.clear();
    if (m_preview) m_preview->clearTransformOverlay();
    onTimelineEdited();
    updateUndoRedoActions();
    statusBar()->showMessage(LTR("legacy.e2481fef88e673c5"), 1500);
}

void MainWindow::onRedo() {
    if (!m_project || !m_project->canRedo()) {
        statusBar()->showMessage(LTR("legacy.0c409a1c20d0e535"), 2500);
        return;
    }
    if (!m_project->redo()) return;
    if (m_playback) m_playback->pause();
    if (m_timelineWidget) m_timelineWidget->clearSelection();
    m_selectedTrackId.clear();
    m_selectedClipId.clear();
    if (m_preview) m_preview->clearTransformOverlay();
    onTimelineEdited();
    updateUndoRedoActions();
    statusBar()->showMessage(LTR("legacy.2afb1a39989b71fd"), 1500);
}

void MainWindow::onSelectFirstClip() {
    if (!m_project) return;
    for (const auto& track : m_project->timeline().tracks()) {
        if (!track.clips().empty()) {
            m_selectedTrackId = track.id;
            m_selectedClipId = track.clips().front().id;
            onTimelineSelectionChanged(m_selectedClipId, m_selectedTrackId);
            statusBar()->showMessage(LTR("legacy.f046d6d2331f6c12").arg(track.clips().front().displayLabel.isEmpty() ? track.clips().front().id : track.clips().front().displayLabel), 2000);
            return;
        }
    }
    statusBar()->showMessage(LTR("legacy.905142187382b794"), 2000);
}

void MainWindow::onDeselectAll() {
    if (m_timelineWidget) m_timelineWidget->clearSelection();
    m_selectedTrackId.clear();
    m_selectedClipId.clear();
    if (m_preview) m_preview->clearTransformOverlay();
    if (m_propertiesPanel) m_propertiesPanel->clearClipSelection();
    statusBar()->showMessage(LTR("legacy.4187a21497136040"), 2000);
}

void MainWindow::onRelinkMissingMedia() {
    int missingCount = 0;
    for (const auto& asset : m_project->assets()) {
        if (QFileInfo::exists(asset->filePath)) continue;
        ++missingCount;
    }
    if (missingCount == 0) {
        statusBar()->showMessage(LTR("legacy.b36e84b13e29aba0"), 2500);
        return;
    }

    // Walk each missing asset; let the user pick a replacement file (or skip).
    for (const auto& asset : m_project->assets()) {
        if (QFileInfo::exists(asset->filePath)) continue;
        const auto choice = QMessageBox::question(this,
            LTR("legacy.3031c0b077cf595f"),
            LTR("legacy.7faf9cf1a5b52c0b")
                .arg(asset->filePath),
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel);
        if (choice == QMessageBox::Cancel) return;
        if (choice == QMessageBox::No) continue;

        const QString newPath = QFileDialog::getOpenFileName(
            this, LTR("legacy.f7ba07122e5db49b"), QFileInfo(asset->filePath).path(),
            LTR("legacy.0f578b71802d774a"));
        if (newPath.isEmpty()) continue;

        QString err;
        auto relinked = m_project->relinkAsset(asset->id, newPath, &err);
        if (!relinked) {
            QMessageBox::warning(this, LTR("legacy.7b47bc01e3e8765d"), err);
            continue;
        }
        generateThumbnail(relinked);
        generateWaveform(relinked);
    }
    m_mediaPool->refresh();
    m_modified = true;
    updateWindowTitle();
    statusBar()->showMessage(LTR("legacy.df8823b2e7a3d45b"), 2500);
}

void MainWindow::onMediaAssetSelected(QString assetId) {
    // Ignore re-selection of the same asset: proxy status changes (and other
    // pool refreshes) restore the current item, which re-emits this signal.
    // Without this guard the Inspector would jump back to the Media tab and
    // steal focus while the user is mid-edit on a clip.
    if (assetId == m_lastSelectedAssetId) return;
    m_lastSelectedAssetId = assetId;

    if (assetId.isEmpty() || !m_project) {
        if (m_propertiesPanel) m_propertiesPanel->clearAssetInfo();
        return;
    }
    auto asset = m_project->findAsset(assetId);
    if (m_propertiesPanel) {
        m_propertiesPanel->showAssetInfo(asset);
    }
}

// Places a clip referencing `asset` on a compatible (new or existing) track
// at the current playhead, nudging forward past any overlapping clips.
Clip* MainWindow::placeAssetClip(const MediaAssetPtr& asset, ClipType type) {
    if (!m_project || !asset) return nullptr;

    auto& tl = m_project->timeline();
    const TrackType wantType = (type == ClipType::Audio) ? TrackType::Audio : TrackType::Visual;

    Track* target = nullptr;
    for (auto& track : tl.tracks()) {
        if (track.type == wantType && !track.locked) {
            target = &track;
            break;
        }
    }
    if (!target) {
        const QString name = QString("%1 %2")
            .arg(wantType == TrackType::Audio ? tr("Audio") : tr("Video"))
            .arg(tl.tracks().size() + 1);
        target = &tl.addTrack(wantType, name);
    }

    Clip clip;
    clip.assetId = asset->id;
    clip.type = type;
    clip.sourceIn = 0;
    clip.sourceOut = asset->duration > 0 ? asset->duration : secondsToTicks(5.0);

    Ticks placedStart = std::max<Ticks>(0, m_playback ? m_playback->currentTime() : 0);
    const Ticks duration = clip.timelineDuration();
    const auto& existing = target->clips();
    for (size_t guard = 0; guard < existing.size() + 1; ++guard) {
        bool collided = false;
        for (const auto& other : existing) {
            if (placedStart < other.timelineEnd() && placedStart + duration > other.timelineStart) {
                placedStart = other.timelineEnd();
                collided = true;
                break;
            }
        }
        if (!collided) break;
    }
    clip.timelineStart = placedStart;
    return target->addClip(std::move(clip));
}

void MainWindow::onTextPresetRequested(QString presetId) {
    if (!m_project) return;
    const TextPreset* preset = findTextPreset(presetId);
    if (!preset) return;

    m_project->pushUndoSnapshot();
    auto& tl = m_project->timeline();
    Track& textTrack = tl.addTrack(TrackType::Visual,
        LTR("legacy.e5c0ffc31d8a7451").arg(tl.tracks().size() + 1));

    Clip clip;
    clip.type = ClipType::Text;
    clip.displayLabel = preset->sample;
    clip.textFontSize = preset->fontSize;
    clip.textFontColor = preset->fontColor;
    clip.textBold = preset->bold;
    clip.textAlignment = preset->alignment;
    clip.textOutlineEnabled = preset->outlineEnabled;
    clip.textOutlineColor = preset->outlineColor;
    clip.textOutlineWidth = preset->outlineWidth;
    clip.textBackgroundEnabled = preset->backgroundEnabled;
    clip.textBackgroundColor = preset->backgroundColor;
    clip.textPadding = preset->padding;
    clip.sourceIn = 0;
    clip.sourceOut = secondsToTicks(5.0);
    clip.timelineStart = std::max<Ticks>(0, m_playback ? m_playback->currentTime() : 0);

    Clip* added = textTrack.addClip(std::move(clip));

    onTimelineEdited();
    if (added && m_timelineWidget) {
        m_timelineWidget->selectClip(textTrack.id, added->id);
    }
    if (m_playback) m_playback->seek(added ? added->timelineStart : 0);
    statusBar()->showMessage(LTR("legacy.36a9b9cb37590e45").arg(LTR(preset->nameKey)), 2500);
}

void MainWindow::onEffectPresetRequested(QString effectTypeId) {
    if (!m_project) return;

    // The Explorer's first Effects card is not an effect type at all: it asks
    // for a media-less Effect Layer (adjustment layer) on the timeline, whose
    // stack every clip below inherits.
    if (effectTypeId == EffectsPanel::effectLayerCardId()) {
        onAddEffectLayer();
        return;
    }

    Track* track = m_project->timeline().findTrack(m_selectedTrackId);
    Clip* clip = track ? track->findClip(m_selectedClipId) : nullptr;
    // Effects can go on any visual clip — and on an Effect Layer, which is
    // exactly what it is for.
    if (!clip || (clip->type != ClipType::Video && clip->type != ClipType::Image &&
                  clip->type != ClipType::Text && !clip->isEffectLayer())) {
        statusBar()->showMessage(LTR("legacy.ebd3ca9a26ed5d9c"), 3000);
        return;
    }

    m_project->pushUndoSnapshot();
    clip->effects.push_back(EffectsPanel::buildEffect(effectTypeId));
    m_project->timeline().notifyClipChanged(m_selectedTrackId);

    // Show the newly added effect in the Inspector's Effects tab.
    if (m_effectsPanel) m_effectsPanel->setClip(clip);
    if (m_propertiesPanel) m_propertiesPanel->showEffectsEditor();

    onEffectsEdited();
    statusBar()->showMessage(LTR("legacy.0157c30eac77925a").arg(EffectsPanel::effectTypeName(effectTypeId)), 2500);
}

void MainWindow::onTransitionPresetRequested(QString transitionId) {
    if (!m_project) return;
    const TransitionPreset* preset = findTransitionPreset(transitionId);
    if (!preset) return;

    Track* track = m_project->timeline().findTrack(m_selectedTrackId);
    if (!track || track->type != TrackType::Visual) {
        statusBar()->showMessage(LTR("legacy.18f84020cc750c21"), 3000);
        return;
    }
    Clip* cur = track->findClip(m_selectedClipId);
    if (!cur) {
        statusBar()->showMessage(LTR("legacy.695b929226fed4ad"), 3000);
        return;
    }

    // Previous clip on the same track (in time order).
    const Clip* prev = nullptr;
    for (const auto& other : track->clips()) {
        if (other.id == cur->id) continue;
        if (other.timelineEnd() <= cur->timelineStart) {
            if (!prev || other.timelineEnd() > prev->timelineEnd()) prev = &other;
        }
    }

    if (cur->transitionInDuration > 0) {
        // Already has a transition: keep its overlap/duration, just restyle.
        m_project->pushUndoSnapshot();
        cur->transitionType = preset->type;
        cur->transitionDirection = preset->direction;
        cur->transitionColor = preset->color;
    } else if (prev) {
        m_project->pushUndoSnapshot();
        constexpr Ticks kDefaultTransitionTicks = 500'000; // 0.5s
        const Ticks maxByPrev = prev->timelineDuration() / 2;
        const Ticks maxByCur = cur->timelineDuration() / 2;
        const Ticks duration = std::clamp<Ticks>(kDefaultTransitionTicks, 1,
            std::max<Ticks>(1, std::min(maxByPrev, maxByCur)));
        cur->transitionInDuration = duration;
        cur->timelineStart -= duration;
        cur->transitionType = preset->type;
        cur->transitionDirection = preset->direction;
        cur->transitionColor = preset->color;
    } else {
        statusBar()->showMessage(LTR("legacy.8280c14d849d66bf"), 3000);
        return;
    }

    m_project->timeline().notifyClipChanged(m_selectedTrackId);
    onTimelineEdited();
    statusBar()->showMessage(LTR("legacy.699ab1a882293984").arg(LTR(preset->nameKey)), 2500);
}

void MainWindow::onSoundPresetRequested(QString sfxId) {
    if (!m_project) return;
    const SfxPreset* sfx = findSfxPreset(sfxId);
    if (!sfx) return;

    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
        + QStringLiteral("/hyggshicut/sfx");
    const QString path = ensureSfxFile(*sfx, dir);
    if (path.isEmpty()) {
        statusBar()->showMessage(LTR("legacy.bb65512c7a628d1f"), 3000);
        return;
    }

    // Reuse an already-imported copy if we generated it before.
    MediaAssetPtr asset;
    for (const auto& a : m_project->assets()) {
        if (a->filePath == path) { asset = a; break; }
    }
    if (!asset) {
        QString err;
        asset = m_project->importMedia(path, &err);
        if (!asset) {
            statusBar()->showMessage(LTR("legacy.8851462e5643d40d").arg(err), 4000);
            return;
        }
        generateThumbnail(asset);   // no-op for audio
        generateWaveform(asset);
        m_mediaPool->refresh();
        m_modified = true;
        updateWindowTitle();
    }

    m_project->pushUndoSnapshot();
    Clip* added = placeAssetClip(asset, ClipType::Audio);
    if (added && m_timelineWidget) {
        QString trackId;
        for (auto& track : m_project->timeline().tracks()) {
            if (track.findClip(added->id)) { trackId = track.id; break; }
        }
        if (!trackId.isEmpty()) m_timelineWidget->selectClip(trackId, added->id);
    }
    onTimelineEdited();
    if (m_playback) m_playback->seek(added ? added->timelineStart : 0);
    statusBar()->showMessage(LTR("legacy.ed5a917457e5c151").arg(LTR(sfx->nameKey)), 2500);
}

void MainWindow::onTimelineEdited() {
    m_modified = true;
    m_timelineWidget->refresh();
    if (m_preview) m_preview->setDuration(m_project->timeline().totalDuration());
    updateUndoRedoActions();
    refreshTextPreview();
    updateWindowTitle();
}

void MainWindow::onSeekRequested(hc::Ticks t) {
    if (m_playback) m_playback->seek(t);
    if (m_timelineWidget) m_timelineWidget->setPlayheadTime(t);
    if (m_transformPanel) m_transformPanel->setCurrentTime(t);
    if (m_preview && !m_selectedTrackId.isEmpty() && !m_selectedClipId.isEmpty()) {
        Track* track = m_project->timeline().findTrack(m_selectedTrackId);
        Clip* clip = track ? track->findClip(m_selectedClipId) : nullptr;
        if (clip && (clip->type == ClipType::Video || clip->type == ClipType::Image)) {
            m_preview->updateOverlayTransform(clip->transformAt(t));
        }
    }
}

void MainWindow::onTimelineSelectionChanged(QString clipId, QString trackId) {
    m_selectedTrackId = trackId;
    m_selectedClipId = clipId;

    Clip* clip = nullptr;
    if (m_project && !trackId.isEmpty() && !clipId.isEmpty()) {
        Track* track = m_project->timeline().findTrack(trackId);
        if (track) clip = track->findClip(clipId);
    }

    // Route the selection into the unified Inspector (which forwards it to
    // the Transform / Effects / Text / Audio editors and switches to the tab
    // that is relevant for the clip's type).
    if (m_propertiesPanel) {
        m_propertiesPanel->setSelectedClip(m_project.get(), trackId, clipId);
    }
    if (m_transformPanel && m_playback) {
        m_transformPanel->setCurrentTime(m_playback->currentTime());
    }

    if (m_preview) {
        if (clip && (clip->type == ClipType::Video || clip->type == ClipType::Image || clip->type == ClipType::Text)) {
            auto asset = m_project->findAsset(clip->assetId);
            int srcW = asset ? asset->width : 1920;
            int srcH = asset ? asset->height : 1080;
            if (srcW <= 0) srcW = 1920;
            if (srcH <= 0) srcH = 1080;
            // For text clips use the timeline canvas as source dimensions
            if (clip->type == ClipType::Text) {
                srcW = m_project->timeline().videoWidth > 0 ? m_project->timeline().videoWidth : 1920;
                srcH = m_project->timeline().videoHeight > 0 ? m_project->timeline().videoHeight : 1080;
            }
            Transform tf = clip->transformAt(m_playback ? m_playback->currentTime() : 0);
            m_preview->setSelectedTransform(tf, srcW, srcH,
                                            m_project->timeline().videoWidth,
                                            m_project->timeline().videoHeight);
        } else {
            m_preview->clearTransformOverlay();
        }
    }
}

void MainWindow::onTransformEdited() {
    // The clip's Transform changed in place; re-render the current frame
    // (topmost-covers-all no longer applies, so this can reveal/hide layers
    // beneath the edited clip) without touching playhead/undo state.
    m_modified = true;
    if (m_preview && !m_selectedTrackId.isEmpty() && !m_selectedClipId.isEmpty()) {
        Track* track = m_project->timeline().findTrack(m_selectedTrackId);
        Clip* clip = track ? track->findClip(m_selectedClipId) : nullptr;
        if (clip && (clip->type == ClipType::Video || clip->type == ClipType::Image || clip->type == ClipType::Text)) {
            Transform tf = clip->transformAt(m_playback ? m_playback->currentTime() : 0);
            m_preview->updateOverlayTransform(tf);
        }
    }
    if (m_playback) m_playback->seek(m_playback->currentTime());
    updateWindowTitle();
}

void MainWindow::onPreviewTransformDragStarted() {
    // Snapshot the undo state once per drag gesture, BEFORE any transform is
    // applied, so Undo restores the pre-drag position instead of the
    // post-drag one.
    if (m_project) {
        m_project->pushUndoSnapshot();
        updateUndoRedoActions();
    }
    m_transformSeekThrottle.invalidate(); // first move re-renders immediately
}

void MainWindow::onPreviewTransformChanged(hc::Transform transform) {
    if (!m_project || m_selectedTrackId.isEmpty() || m_selectedClipId.isEmpty()) return;
    Track* track = m_project->timeline().findTrack(m_selectedTrackId);
    Clip* clip = track ? track->findClip(m_selectedClipId) : nullptr;
    if (!clip) return;

    if (clip->hasTransformKeyframes()) {
        Ticks curTime = m_playback ? m_playback->currentTime() : 0;
        Ticks rel = std::clamp<Ticks>(curTime - clip->timelineStart, 0, std::max<Ticks>(0, clip->timelineDuration()));
        clip->setTransformKeyframe(rel, transform);
    } else {
        clip->transform = transform;
    }

    m_project->timeline().notifyClipChanged(m_selectedTrackId);
    if (m_transformPanel) {
        m_transformPanel->setTransformExternal(transform);
    }
    m_modified = true;

    // Throttle the preview re-composite during a bounding-box drag: the
    // overlay box tracks the mouse instantly, but re-rendering the GL frame
    // (and, for video, re-decoding) on every mouse-move used to stall the UI
    // thread and make the image visibly lag behind — then lurch forward to
    // catch up, looking like it "moved on its own". ~40 re-renders/s is enough
    // to stay smooth without the stall.
    if (m_playback &&
        (!m_transformSeekThrottle.isValid() || m_transformSeekThrottle.elapsed() >= 25)) {
        m_transformSeekThrottle.restart();
        m_playback->seek(m_playback->currentTime());
    }
    updateWindowTitle();
}

void MainWindow::onPreviewTransformCommitted(hc::Transform transform) {
    onPreviewTransformChanged(transform);
    // Final, un-throttled re-render so the image lands exactly where the box
    // is. (The undo snapshot was already pushed on drag start.)
    m_transformSeekThrottle.invalidate();
    if (m_playback) m_playback->seek(m_playback->currentTime());
}

void MainWindow::onTextEdited() {
    // Text clip content or styling changed — re-render current frame and
    // update bounding-box overlay dimensions from the new rendered text.
    m_modified = true;
    if (m_playback) m_playback->seek(m_playback->currentTime());
    // Update overlay size for the new text extents
    if (m_preview && m_project && !m_selectedTrackId.isEmpty() && !m_selectedClipId.isEmpty()) {
        Track* track = m_project->timeline().findTrack(m_selectedTrackId);
        Clip* clip = track ? track->findClip(m_selectedClipId) : nullptr;
        if (clip && clip->type == ClipType::Text) {
            int canvasW = m_project->timeline().videoWidth > 0 ? m_project->timeline().videoWidth : 1920;
            int canvasH = m_project->timeline().videoHeight > 0 ? m_project->timeline().videoHeight : 1080;
            Transform tf = clip->transformAt(m_playback ? m_playback->currentTime() : 0);
            m_preview->setSelectedTransform(tf, canvasW, canvasH, canvasW, canvasH);
        }
    }
    updateWindowTitle();
    if (m_project) {
        m_project->pushUndoSnapshot();
        updateUndoRedoActions();
    }
}

void MainWindow::onAudioFiltersEdited() {
    // Nothing needs a visual re-render, but seeking re-primes PlaybackController's
    // audio pipeline (including any AudioFilterChain) so the change is
    // audible immediately instead of only from the next seek/play.
    m_modified = true;
    if (m_playback) m_playback->seek(m_playback->currentTime());
    updateWindowTitle();
}

void MainWindow::onEffectsEdited() {
    m_modified = true;
    if (m_playback) m_playback->seek(m_playback->currentTime());
    // Repaint the timeline so the "Fx N" badge on the edited clip (and on an
    // Effect Layer, whose badge is the only visible trace of its stack)
    // reflects the new effect count immediately.
    if (m_timelineWidget) m_timelineWidget->update();
    updateWindowTitle();
}

void MainWindow::onGenerateProxiesForAll() {
    if (!m_proxyManager) return;
    int alreadyReady = 0, queued = 0, noVideo = 0;
    for (const auto& asset : m_project->assets()) {
        if (!asset->hasVideo()) { ++noVideo; continue; }
        if (m_proxyManager->statusForAsset(asset) == hc::ProxyStatus::Ready) { ++alreadyReady; continue; }
        ++queued;
    }
    m_proxyManager->requestProxiesForAssets(m_project->assets());

    if (queued == 0) {
        statusBar()->showMessage(
            alreadyReady > 0
                ? LTR("legacy.7950a21f9aaae273").arg(alreadyReady)
                : LTR("legacy.a7d5f12df3146be6"),
            3000);
    } else {
        statusBar()->showMessage(
            LTR("legacy.d151e1bcccec0a69").arg(queued).arg(alreadyReady));
    }
    if (m_mediaPool) m_mediaPool->refresh();
}

void MainWindow::onToggleUseProxy(bool checked) {
    if (m_playback) m_playback->setUseProxy(checked);
    statusBar()->showMessage(
        checked ? LTR("legacy.fe8ee1d07eafa9f5")
                : LTR("legacy.9038420e86a777c1"),
        2500);
}

void MainWindow::onProxyStatusChanged(QString assetId, hc::ProxyStatus status) {
    Q_UNUSED(assetId);
    Q_UNUSED(status);
    // Cheap enough to just refresh the whole pool — it's a handful of
    // items and this only fires on state transitions, not per-frame.
    if (m_mediaPool) m_mediaPool->refresh();
}

void MainWindow::onProxyReady(QString assetId, QString proxyPath) {
    Q_UNUSED(proxyPath);
    if (m_playback) m_playback->onProxyReady(assetId);
    if (m_mediaPool) m_mediaPool->refresh();
}

void MainWindow::onProxyFailed(QString assetId, QString error) {
    auto asset = m_project->findAsset(assetId);
    const QString name = asset ? asset->displayName : assetId;
    statusBar()->showMessage(LTR("legacy.0ce99e4e164725e9").arg(name, error), 5000);
    if (m_mediaPool) m_mediaPool->refresh();
}

void MainWindow::onProxyQueueProgress(int done, int total) {
    if (total <= 0) return;
    if (done >= total) {
        statusBar()->showMessage(LTR("legacy.9678dd1722e704d8").arg(total), 3000);
    } else {
        statusBar()->showMessage(LTR("legacy.8adfa092a7e9b8cc").arg(done).arg(total));
    }
}

void MainWindow::updateUndoRedoActions() {
    if (m_undoAction) {
        m_undoAction->setEnabled(true);
        if (m_project && m_project->canUndo()) {
            m_undoAction->setToolTip(LTR("legacy.3ba7755c60ab78be"));
        } else {
            m_undoAction->setToolTip(LTR("legacy.7e1f7bd39931652a"));
        }
    }
    if (m_redoAction) {
        m_redoAction->setEnabled(true);
        if (m_project && m_project->canRedo()) {
            m_redoAction->setToolTip(LTR("legacy.e308648b59e3663c"));
        } else {
            m_redoAction->setToolTip(LTR("legacy.757c03c0fa66eb6b"));
        }
    }
}

void MainWindow::refreshTextPreview() {
    if (!m_preview || !m_project) return;
    const Ticks t = m_playback ? m_playback->currentTime() : 0;
    const Clip* textClip = m_project->timeline().topmostVisualClipAt(t);
    m_preview->setTextOverlay(textClip ? textClip->displayLabel : QString());
}

bool MainWindow::maybeSaveUnsavedChanges() {
    if (!m_modified) return true;
    const auto choice = QMessageBox::question(this, LTR("legacy.fb901ddd265b87e5"),
        LTR("legacy.5e7aa154be467553"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (choice == QMessageBox::Cancel) return false;
    if (choice == QMessageBox::Save) {
        if (!onSaveProject()) {
            return false;
        }
    }
    m_modified = false;
    return true;
}

void MainWindow::onLanguageSelected(const QString& langCode) {
    if (LanguageManager::instance().setLanguage(langCode)) {
        updateUiTexts();
        statusBar()->showMessage(LTR("status.langChanged").arg(langCode), 2500);
    }
}

void MainWindow::onLoadCustomLanguage() {
    const QString path = QFileDialog::getOpenFileName(
        this,
        LTR("lang.loadFile"),
        QString(),
        "HyggshiCut Language Pack (*.langhc);;All Files (*)");
    if (path.isEmpty()) return;

    QString err;
    if (LanguageManager::instance().loadFromFile(path, &err)) {
        QFileInfo fi(path);
        statusBar()->showMessage(LTR("lang.loadSuccess") + fi.fileName(), 3000);
        updateUiTexts();
    } else {
        QMessageBox::warning(this, LTR("legacy.e68991b7854214b0"), LTR("lang.loadFail") + err);
    }
}

void MainWindow::onOpenPluginManager() {
    PluginManagerDialog dlg(this);
    dlg.exec();
}

void MainWindow::onGraphicsBackendSelected(const QString& backend) {
    QSettings prefSettings("HyggshiCut", "Preferences");
    prefSettings.setValue("graphicsBackend", backend);

    QString name = "OpenGL 3.3 Core";
    if (backend == "opengl_latest") name = LTR("legacy.5d79269a79b21f2d");
    else if (backend == "vulkan") name = "Vulkan (Experimental)";

    QString msg = LTR("menu.settings.backend.restartNotice").arg(name);

    QMessageBox::information(this, LTR("menu.settings.graphicsBackend"), msg);
}

void MainWindow::updateUiTexts() {
    menuBar()->clear();
    buildMenus();
    buildToolbar();
    if (m_mediaDock) m_mediaDock->setWindowTitle(LTR("dock.mediaPool"));
    if (m_timelineDock) m_timelineDock->setWindowTitle(LTR("dock.timeline"));
    if (m_propertiesDock) m_propertiesDock->setWindowTitle(LTR("dock.properties"));
    if (m_mediaPool) m_mediaPool->retranslateUi();
    if (m_propertiesPanel) m_propertiesPanel->retranslateUi();
    updateWindowTitle();
}

void MainWindow::onWindowSettings() {
    openSettingsDialog(SettingsTab::Window);
}

void MainWindow::openSettingsDialog(SettingsTab tab) {
    // A QDialog::exec() runs its own nested event loop, but QTimer-driven
    // repaints elsewhere in the app (notably the preview's playback timer,
    // which keeps calling GLVideoWidget::update()/paintGL on its own clock)
    // still fire *during* that nested loop, because they belong to the same
    // thread. If playback is running when the dialog is shown, paintGL can
    // end up racing the dialog's own window-activation/backing-store setup
    // for the shared GL context — on some drivers (real GPU, not the
    // software llvmpipe path) this segfaults inside Qt's own repaint code.
    // Pausing first removes the race entirely; it costs nothing when
    // playback wasn't running.
    if (m_playback) m_playback->pause();

    WindowSettingsDialog dlg(this, tab);
    connect(&dlg, &WindowSettingsDialog::applySettings, this, &MainWindow::applyWindowSettings);
    connect(&dlg, &WindowSettingsDialog::resetLayoutRequested, this, &MainWindow::resetDockLayout);
    connect(&dlg, &WindowSettingsDialog::generateProxiesRequested, this, &MainWindow::onGenerateProxiesForAll);
    connect(&dlg, &WindowSettingsDialog::proxyUsageToggled, this, &MainWindow::onToggleUseProxy);
    connect(&dlg, &WindowSettingsDialog::languageChanged, this, &MainWindow::onLanguageSelected);
    connect(&dlg, &WindowSettingsDialog::themeChanged, this, &MainWindow::onThemeSelected);
    dlg.exec();

    // Pick up an autosave interval/enable change straight away, rather than
    // leaving the old timer running until the next restart.
    if (m_autosave) m_autosave->reloadSettings();
}

void MainWindow::onThemeSelected(const QString& theme) {
    ThemeManager::setTheme(theme);
    updateUiTexts();
    statusBar()->showMessage(QString(LTR("legacy.30f26446e234f2d8")).arg(theme), 2500);
}

void MainWindow::onAbout() {
    openSettingsDialog(SettingsTab::About);
}

void MainWindow::applyWindowSettings(const hc::WindowSettings& settings) {
    // 1. Always on top
    Qt::WindowFlags flags = windowFlags();
    if (settings.alwaysOnTop) {
        flags |= Qt::WindowStaysOnTopHint;
    } else {
        flags &= ~Qt::WindowStaysOnTopHint;
    }
    if (flags != windowFlags()) {
        const bool wasVisible = isVisible();
        setWindowFlags(flags);
        if (wasVisible) show();
    }

    // 2. Opacity
    setWindowOpacity(settings.opacityPercent / 100.0);

    // 3. Lock docks
    QDockWidget::DockWidgetFeatures features = QDockWidget::NoDockWidgetFeatures;
    if (!settings.lockDocks) {
        features = QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable;
    }
    if (m_mediaDock) m_mediaDock->setFeatures(features);
    if (m_timelineDock) m_timelineDock->setFeatures(features);
    if (m_propertiesDock) m_propertiesDock->setFeatures(features);

    // 4. Bars visibility
    if (m_mainToolbar) m_mainToolbar->setVisible(settings.showToolbar);
    if (statusBar()) statusBar()->setVisible(settings.showStatusBar);
}

void MainWindow::resetDockLayout() {
    ensureDocks();
    addDockWidget(Qt::LeftDockWidgetArea, m_mediaDock);
    addDockWidget(Qt::BottomDockWidgetArea, m_timelineDock);
    addDockWidget(Qt::RightDockWidgetArea, m_propertiesDock);

    m_mediaDock->show();
    m_timelineDock->show();
    m_propertiesDock->show();
    m_propertiesDock->raise();

    const int timelineH = std::clamp(height() * 28 / 100, 220, 340);
    resizeDocks({m_timelineDock}, {timelineH}, Qt::Vertical);
    resizeDocks({m_mediaDock, m_propertiesDock}, {350, 370}, Qt::Horizontal);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    WindowSettings ws = WindowSettings::loadFromPreferences();
    if (ws.confirmExit && !maybeSaveUnsavedChanges()) {
        event->ignore();
        return;
    }
    if (ws.startupMode == "remember") {
        QSettings prefSettings("HyggshiCut", "Preferences");
        prefSettings.setValue("window/geometry", saveGeometry());
        prefSettings.setValue("window/state", saveState());
    }

    // Clean exit: drop this session's recovery snapshot so the next launch
    // does not offer to restore a project that was closed deliberately.
    // Only reached once the user has confirmed above, so a cancelled close
    // keeps autosaving.
    if (m_autosave) m_autosave->stop();

    event->accept();
}

} // namespace hc
