#pragma once

#include <QMainWindow>
#include <QMap>
#include <QSettings>

#include <memory>

class QLabel;
class QLineEdit;
class QSplitter;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QVBoxLayout;
class QWidget;
class Plugin;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    // Used by the smoke-test entry point; loads a folder and the given file.
    void openForTesting(const QString &path);
    // Selects a row of the container block browser (0 = all blocks).
    bool selectContainerRowForTesting(int row);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    void buildUi();
    void buildMenus();
    void initDirectory(const QString &path);
    void loadDirectory(const QString &path);
    void loadFile(const QString &path);
    void showViewer(QWidget *viewer);
    void setZoom(float zoom);
    void zoomIn();
    void zoomOut();
    void updateZoomLabel();
    void updateViewerWidth();
    void addDirectories(QTreeWidgetItem *item, const QString &path);
    void selectRootFolder();
    void selectArchive();
    void exportCurrentFile();
    void unpackCurrentFile();
    void packFolder();
    void showAbout();
    // Amiga disk images and ZIP archives: extracted into the temporary
    // folder and shown as extra top-level folders of the tree ([ADF], [ZIP]).
    // The disk images found in a ZIP are extracted too.
    void openArchive(const QString &path);
    QString extractAdf(const QString &path, QString *error);
    QString extractZip(const QString &path, QStringList *disks, QString *error);
    QTreeWidgetItem *addArchiveTreeItem(const QString &archivePath, const QString &folder);
    void selectTreeFolder(const QString &folder);

    QTreeWidget *m_folderView = nullptr;
    QTableWidget *m_fileView = nullptr;
    QSplitter *m_mainSplitter = nullptr;
    QSplitter *m_rightSplitter = nullptr;
    QWidget *m_viewerHost = nullptr;
    QVBoxLayout *m_viewerLayout = nullptr;
    QWidget *m_currentViewer = nullptr;
    QLineEdit *m_directoryEdit = nullptr;
    QLabel *m_zoomLabel = nullptr;

    QString m_currentDirectory;
    QString m_currentFile;
    QString m_rootFolder;
    std::unique_ptr<Plugin> m_plugin;
    QSettings m_settings;
    float m_zoom = 1.0f;
    QMap<QString, QString> m_archiveFolders; // disk image or ZIP -> extraction folder
};
