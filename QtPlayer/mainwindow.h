#pragma once
#include <QMainWindow>
#include <QStringList>

QT_BEGIN_NAMESPACE
namespace Ui { class MainWindow; }
QT_END_NAMESPACE
class CustomDockWidget;
class VideoPlayerWidget;
class QListWidget;
class QAction;
class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;
    CustomDockWidget* dockWidget();
    QWidget* videoControlWidget();
    VideoPlayerWidget* getPlayer();
protected:
    void dragEnterEvent(QDragEnterEvent*) override;
    void dropEvent(QDropEvent*) override;
private:
    void onFileOpen(); void onUrlOpen();
    void addFiles(const QStringList& files, bool playFirst);
    void playPlaylistRow(int row); void playNext(); void playPrevious();
    void togglePlaylist(); void buildPlayerMenus();
    Ui::MainWindow *ui;
    QListWidget* m_playlist{};
    QStringList m_files;
    int m_currentIndex{-1};
    bool m_isOpeningFile{false};
    QAction* m_playlistAction{};
};
MainWindow* getMainWindow();
