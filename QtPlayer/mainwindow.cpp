#include "mainwindow.h"

#include <QAction>
#include <QApplication>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QInputDialog>
#include <QKeySequence>
#include <QLineEdit>
#include <QList>
#include <QListWidget>
#include <QMenu>
#include <QMimeData>
#include <QPair>
#include <QSettings>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QUrl>

#include "./ui_mainwindow.h"
#include "customdockwidget.h"
#include "ffmpegdecoder.h"
#include "videoplayerwidget.h"
#include "videowidget.h"

MainWindow* getMainWindow()
{
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* m = qobject_cast<MainWindow*>(w))
            return m;
    return nullptr;
}

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent), ui(new Ui::MainWindow)
{
    ui->setupUi(this);
    auto p = ui->videoPlayerWidget;
    p->setProgressbar(ui->videoProgress);
    ui->dockWidget->installEventFilter(p);
    ui->dockWidget->setDisplayForFullscreen(p->getCurrentDisplay());
    setCentralWidget(ui->dockWidget);
    connect(p->videoWidget(), &VideoWidget::leaveFullScreen, ui->dockWidget,
            &CustomDockWidget::onLeaveFullScreen);
    connect(ui->actionOpen, &QAction::triggered, this, &MainWindow::onFileOpen);
    connect(ui->actionOpenUrl, &QAction::triggered, this, &MainWindow::onUrlOpen);
    setAcceptDrops(true);
    auto* playlistDock = new QDockWidget(tr("Playlist"), this);
    playlistDock->setObjectName("PlaylistDock");
    m_playlist = new QListWidget(playlistDock);
    m_playlist->setSelectionMode(QAbstractItemView::SingleSelection);
    playlistDock->setWidget(m_playlist);
    addDockWidget(Qt::RightDockWidgetArea, playlistDock);
    playlistDock->hide();
    m_playlistAction = new QAction(tr("Playlist"), this);
    m_playlistAction->setCheckable(true);
    connect(m_playlistAction, &QAction::toggled, playlistDock, &QDockWidget::setVisible);
    connect(playlistDock, &QDockWidget::visibilityChanged, m_playlistAction, &QAction::setChecked);
    buildPlayerMenus();
    connect(p->getDecoder(), &FFmpegDecoderWrapper::onPlayingFinished, this,
            [this]
            {
                // FFmpegDecoder::close() also emits playingFinished(). Suppress it while
                // opening/replacing a file, otherwise openUrls()->close()->playNext()
                // recursively opens files forever.
                if (!m_isOpeningFile && !m_files.isEmpty())
                    playNext();
            });
    connect(m_playlist, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem* item) { playPlaylistRow(m_playlist->row(item)); });
    QSettings s;
    restoreGeometry(s.value("QtPlayer/geometry").toByteArray());
    restoreState(s.value("QtPlayer/state").toByteArray());
}

MainWindow::~MainWindow()
{
    QSettings s;
    s.setValue("QtPlayer/geometry", saveGeometry());
    s.setValue("QtPlayer/state", saveState());
    delete ui;
}

void MainWindow::buildPlayerMenus()
{
    auto* file = ui->menuFile;
    file->addSeparator();
    auto* add = new QAction(tr("Add to Playlist…"), this);
    add->setShortcut(QKeySequence("Ctrl+Shift+O"));
    file->addAction(add);
    connect(add, &QAction::triggered, this,
            [this]
            {
                auto f = QFileDialog::getOpenFileNames(this, tr("Add videos"));
                addFiles(f, false);
            });
    auto* playMenu = menuBar()->addMenu(tr("Playback"));
    auto* prev = playMenu->addAction(tr("Previous"));
    prev->setShortcut(QKeySequence("Alt+Left"));
    connect(prev, &QAction::triggered, this, &MainWindow::playPrevious);
    auto* next = playMenu->addAction(tr("Next"));
    next->setShortcut(QKeySequence("Alt+Right"));
    connect(next, &QAction::triggered, this, &MainWindow::playNext);
    auto* toggle = playMenu->addAction(tr("Play / Pause"));
    toggle->setShortcut(QKeySequence(Qt::Key_Space));
    connect(toggle, &QAction::triggered, getPlayer(), &VideoPlayerWidget::playPauseButtonAction);
    auto* stop = playMenu->addAction(tr("Stop"));
    stop->setShortcut(QKeySequence(Qt::Key_S));
    connect(stop, &QAction::triggered, this,
            [this]
            {
                m_isOpeningFile = true;
                getPlayer()->stopVideo();
                m_isOpeningFile = false;
            });
    //auto* toolbar = addToolBar(tr("Player"));
    //toolbar->setObjectName("PlayerToolbar");
    //toolbar->setMovable(true);
    //toolbar->addAction(ui->actionOpen);
    //toolbar->addAction(ui->actionOpenUrl);
    //toolbar->addAction(prev);
    //toolbar->addAction(toggle);
    //toolbar->addAction(stop);
    //toolbar->addAction(next);
    auto* av = menuBar()->addMenu(tr("Audio/Video"));
    auto* audio = av->addMenu(tr("Audio track"));
    connect(audio, &QMenu::aboutToShow, audio,
            [this, audio]
            {
                audio->clear();
                auto* d = getPlayer()->getDecoder()->getFrameDecoder();
                const int count = d->getNumAudioTracks();
                for (int i = 0; i < count; ++i)
                {
                    auto* a = audio->addAction(tr("Track %1").arg(i + 1));
                    a->setCheckable(true);
                    a->setChecked(d->getAudioTrack() == i);
                    connect(a, &QAction::triggered, audio, [d, i] { d->setAudioTrack(i); });
                }
                if (!count)
                    audio->addAction(tr("No audio tracks"))->setEnabled(false);
            });
    auto* speed = av->addMenu(tr("Playback speed"));
    const QList<QPair<QString, RationalNumber>> rates{{"0.5x", {1, 2}}, {"0.75x", {3, 4}},
                                                      {"1x", {1, 1}},   {"1.25x", {5, 4}},
                                                      {"1.5x", {3, 2}}, {"2x", {2, 1}}};
    for (const auto& rate : rates)
    {
        auto* a = speed->addAction(rate.first);
        connect(a, &QAction::triggered, this, [this, r = rate.second]
                { getPlayer()->getDecoder()->getFrameDecoder()->setSpeedRational(r); });
    }
    auto* hw = av->addAction(tr("Hardware acceleration"));
    hw->setCheckable(true);
    connect(hw, &QAction::triggered, this,
            [this, hw]
            {
                auto* d = getPlayer()->getDecoder()->getFrameDecoder();
                d->setHwAccelerated(hw->isChecked());
            });
    auto* frame = av->addAction(tr("Next frame"));
    frame->setShortcut(QKeySequence("Right"));
    connect(frame, &QAction::triggered, this,
            [this] { getPlayer()->getDecoder()->getFrameDecoder()->nextFrame(); });
    auto* back = av->addAction(tr("Previous frame"));
    back->setShortcut(QKeySequence("Left"));
    connect(back, &QAction::triggered, this,
            [this] { getPlayer()->getDecoder()->getFrameDecoder()->prevFrame(); });
    auto* view = menuBar()->addMenu(tr("View"));
    view->addAction(m_playlistAction);
}

CustomDockWidget* MainWindow::dockWidget() { return ui->dockWidget; }
QWidget* MainWindow::videoControlWidget() { return ui->videoControl; }
VideoPlayerWidget* MainWindow::getPlayer() { return ui->videoPlayerWidget; }

void MainWindow::onFileOpen()
{
    auto f = QFileDialog::getOpenFileNames(this, tr("Open media"));
    if (!f.isEmpty())
        addFiles(f, true);
}

void MainWindow::onUrlOpen()
{
    bool ok = false;
    auto url = QInputDialog::getText(this, tr("Open URL"), tr("URL:"), QLineEdit::Normal, {}, &ok);
    if (ok && !url.trimmed().isEmpty())
        addFiles({url.trimmed()}, true);
}

void MainWindow::addFiles(const QStringList& files, bool playFirst)
{
    for (const auto& f : files)
    {
        if (f.isEmpty())
            continue;
        if (!m_files.contains(f))
        {
            m_files << f;
            m_playlist->addItem(f);
        }
    }
    if (playFirst && !files.isEmpty())
    {
        int idx = m_files.indexOf(files.first());
        playPlaylistRow(idx);
    }
}

void MainWindow::playPlaylistRow(int row)
{
    if (row < 0 || row >= m_files.size())
        return;
    m_currentIndex = row;
    m_playlist->setCurrentRow(row);
    m_isOpeningFile = true;
    getPlayer()->playFile(m_files.at(row));
    m_isOpeningFile = false;
    statusBar()->showMessage(m_files.at(row));
}

void MainWindow::playNext()
{
    if (m_files.isEmpty())
        return;
    playPlaylistRow((m_currentIndex + 1) % m_files.size());
}

void MainWindow::playPrevious()
{
    if (m_files.isEmpty())
        return;
    playPlaylistRow(m_currentIndex <= 0 ? m_files.size() - 1 : m_currentIndex - 1);
}

void MainWindow::togglePlaylist() {}

void MainWindow::dragEnterEvent(QDragEnterEvent* e)
{
    if (e->mimeData()->hasUrls())
        e->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent* e)
{
    QStringList paths;
    for (const auto& u : e->mimeData()->urls()) paths << u.toString(QUrl::PreferLocalFile);
    addFiles(paths, true);
    e->acceptProposedAction();
}
