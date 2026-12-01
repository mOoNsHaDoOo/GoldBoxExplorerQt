#include "MainWindow.h"

#include "ExportDialog.h"
#include "core/adf.h"
#include "core/archive.h"
#include "core/tempfolder.h"
#include "core/zip.h"
#include "plugins/containerplugin.h"
#include "plugins/pluginfactory.h"
#include "plugins/plugins.h"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QScrollBar>
#include <QSplitter>
#include <QStatusBar>
#include <QTableWidget>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <cmath>

namespace {

QString formatSize(qint64 length)
{
    constexpr qint64 scale = 1024;
    static const char *orders[] = {"GB", "MB", "KB", "Bytes"};
    qint64 max = scale * scale * scale;

    for (const char *order : orders) {
        if (length > max) {
            double value = static_cast<double>(length) / static_cast<double>(max);
            QString formatted = QString::number(value, 'f', 2);
            while (formatted.endsWith(QLatin1Char('0')))
                formatted.chop(1);
            if (formatted.endsWith(QLatin1Char('.')))
                formatted.chop(1);
            return QStringLiteral("%1 %2").arg(formatted, QString::fromLatin1(order));
        }
        max /= scale;
    }
    return QStringLiteral("0 Bytes");
}

QString fileType(const QFileInfo &info)
{
    const QString suffix = info.suffix().toUpper();
    if (suffix.isEmpty())
        return QStringLiteral("File");
    return suffix + QStringLiteral(" File");
}

class SortableItem : public QTableWidgetItem
{
public:
    using QTableWidgetItem::QTableWidgetItem;

    bool operator<(const QTableWidgetItem &other) const override
    {
        const QVariant a = data(Qt::UserRole);
        const QVariant b = other.data(Qt::UserRole);
        if (a.isValid() && b.isValid()) {
            if (a.typeId() == QMetaType::QDateTime && b.typeId() == QMetaType::QDateTime)
                return a.toDateTime() < b.toDateTime();
            if (a.typeId() == QMetaType::LongLong && b.typeId() == QMetaType::LongLong)
                return a.toLongLong() < b.toLongLong();
        }
        return QString::localeAwareCompare(text().toUpper(), other.text().toUpper()) < 0;
    }
};

} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , m_settings(QStringLiteral("GoldBoxExplorer"), QStringLiteral("GoldBoxExplorerQt"))
{
    setWindowTitle(QStringLiteral("Gold Box Explorer %1")
                       .arg(qApp->applicationVersion()));
    resize(1000, 720);
    buildUi();
    buildMenus();

    qApp->installEventFilter(this);

    QString root = m_settings.value(QStringLiteral("rootFolder")).toString();
    if (root.isEmpty() || !QDir(root).exists())
        root = QDir::homePath();
    m_rootFolder = root;
    initDirectory(root);
    updateZoomLabel();
}

MainWindow::~MainWindow()
{
    qApp->removeEventFilter(this);
}

void MainWindow::openForTesting(const QString &path)
{
    const QFileInfo info(path);
    loadDirectory(info.absolutePath());
    loadFile(path);
}

bool MainWindow::selectContainerRowForTesting(int row)
{
    auto *container = dynamic_cast<ContainerPlugin *>(m_plugin.get());
    if (!container)
        return false;
    container->selectRow(row);
    return true;
}

void MainWindow::buildUi()
{
    m_folderView = new QTreeWidget;
    m_folderView->setHeaderHidden(true);
    m_folderView->setMinimumWidth(200);
    m_folderView->setRootIsDecorated(true);

    m_fileView = new QTableWidget;
    m_fileView->setColumnCount(4);
    m_fileView->setHorizontalHeaderLabels({QStringLiteral("Name"),
                                           QStringLiteral("Date modified"),
                                           QStringLiteral("Type"),
                                           QStringLiteral("Size")});
    m_fileView->horizontalHeader()->setStretchLastSection(false);
    m_fileView->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_fileView->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_fileView->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_fileView->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_fileView->verticalHeader()->setVisible(false);
    m_fileView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_fileView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_fileView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_fileView->setAlternatingRowColors(true);
    m_fileView->setSortingEnabled(true);
    m_fileView->sortByColumn(0, Qt::AscendingOrder);
    m_fileView->setContextMenuPolicy(Qt::CustomContextMenu);

    m_viewerHost = new QWidget;
    m_viewerLayout = new QVBoxLayout(m_viewerHost);
    m_viewerLayout->setContentsMargins(0, 0, 0, 0);
    m_viewerLayout->setSpacing(0);

    m_rightSplitter = new QSplitter(Qt::Vertical);
    m_rightSplitter->addWidget(m_viewerHost);
    m_rightSplitter->addWidget(m_fileView);
    m_rightSplitter->setStretchFactor(0, 3);
    m_rightSplitter->setStretchFactor(1, 2);
    m_rightSplitter->setSizes({430, 260});

    m_mainSplitter = new QSplitter(Qt::Horizontal);
    m_mainSplitter->addWidget(m_folderView);
    m_mainSplitter->addWidget(m_rightSplitter);
    m_mainSplitter->setStretchFactor(0, 0);
    m_mainSplitter->setStretchFactor(1, 1);
    m_mainSplitter->setSizes({240, 760});
    setCentralWidget(m_mainSplitter);

    auto *toolbar = addToolBar(QStringLiteral("Main"));
    toolbar->setMovable(false);
    toolbar->setToolButtonStyle(Qt::ToolButtonTextOnly);
    toolbar->addWidget(new QLabel(QStringLiteral("Directory  ")));

    m_directoryEdit = new QLineEdit;
    m_directoryEdit->setReadOnly(true);
    m_directoryEdit->setMinimumWidth(320);
    m_directoryEdit->setToolTip(QStringLiteral("Click to choose a root folder"));
    toolbar->addWidget(m_directoryEdit);
    toolbar->addSeparator();

    QAction *zoomInAction = toolbar->addAction(QStringLiteral("+"));
    zoomInAction->setToolTip(QStringLiteral("Zoom In"));
    QAction *zoomResetAction = toolbar->addAction(QStringLiteral("1:1"));
    zoomResetAction->setToolTip(QStringLiteral("Reset Zoom"));
    QAction *zoomOutAction = toolbar->addAction(QString::fromUtf8("\xE2\x88\x92"));
    zoomOutAction->setToolTip(QStringLiteral("Zoom Out"));

    m_zoomLabel = new QLabel;
    m_zoomLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    statusBar()->addPermanentWidget(m_zoomLabel, 1);

    connect(zoomInAction, &QAction::triggered, this, &MainWindow::zoomIn);
    connect(zoomOutAction, &QAction::triggered, this, &MainWindow::zoomOut);
    connect(zoomResetAction, &QAction::triggered, this, [this] { setZoom(1.0f); });

    connect(m_folderView, &QTreeWidget::itemExpanded, this,
            [this](QTreeWidgetItem *item) {
                const QString path = item->data(0, Qt::UserRole).toString();
                if (!path.isEmpty())
                    addDirectories(item, path);
            });

    connect(m_folderView, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem *current, QTreeWidgetItem *) {
                if (!current)
                    return;
                const QString path = current->data(0, Qt::UserRole).toString();
                if (!path.isEmpty())
                    loadDirectory(path);
            });

    connect(m_fileView, &QTableWidget::currentCellChanged, this,
            [this](int currentRow, int, int, int) {
                if (currentRow < 0)
                    return;
                QTableWidgetItem *item = m_fileView->item(currentRow, 0);
                if (!item)
                    return;
                loadFile(QDir(m_currentDirectory).filePath(item->text()));
            });

    connect(m_fileView, &QWidget::customContextMenuRequested, this,
            [this](const QPoint &pos) {
                QMenu menu(this);
                QAction *exportAction = menu.addAction(QStringLiteral("Export..."));
                exportAction->setEnabled(m_plugin && m_plugin->isImageFile());
                if (menu.exec(m_fileView->viewport()->mapToGlobal(pos)) == exportAction)
                    exportCurrentFile();
            });

    connect(m_mainSplitter, &QSplitter::splitterMoved, this,
            [this] { updateViewerWidth(); });
    connect(m_rightSplitter, &QSplitter::splitterMoved, this,
            [this] { updateViewerWidth(); });
}

void MainWindow::buildMenus()
{
    QMenu *fileMenu = menuBar()->addMenu(QStringLiteral("&File"));

    QAction *openFolder = fileMenu->addAction(QStringLiteral("&Open Folder..."));
    connect(openFolder, &QAction::triggered, this, &MainWindow::selectRootFolder);

    // The folder chooser above shows files disabled (macOS greys them out):
    // disk images and ZIP archives are picked here instead.
    QAction *openArchiveAction = fileMenu->addAction(QStringLiteral("Open &Disk Image or ZIP..."));
    openArchiveAction->setShortcut(QKeySequence::Open);
    connect(openArchiveAction, &QAction::triggered, this, &MainWindow::selectArchive);

    QAction *exportAction = fileMenu->addAction(QStringLiteral("&Export..."));
    connect(exportAction, &QAction::triggered, this, &MainWindow::exportCurrentFile);

    // DAX / DAA / GLIB: one file per block, and back (see core/archive.h)
    fileMenu->addSeparator();
    QAction *unpackAction = fileMenu->addAction(QStringLiteral("&Unpack (Decompile) to Folder..."));
    connect(unpackAction, &QAction::triggered, this, &MainWindow::unpackCurrentFile);
    QAction *packAction = fileMenu->addAction(QStringLiteral("&Pack (Compile) Folder into File..."));
    connect(packAction, &QAction::triggered, this, &MainWindow::packFolder);

    fileMenu->addSeparator();
    QAction *exitAction = fileMenu->addAction(QStringLiteral("E&xit"));
    exitAction->setShortcut(QKeySequence::Quit);
    connect(exitAction, &QAction::triggered, this, &QWidget::close);

    QMenu *viewMenu = menuBar()->addMenu(QStringLiteral("&View"));
    QMenu *zoomMenu = viewMenu->addMenu(QStringLiteral("Zoom"));

    QAction *zoomInAction = zoomMenu->addAction(QStringLiteral("Zoom In"));
    zoomInAction->setShortcut(QKeySequence::ZoomIn);
    connect(zoomInAction, &QAction::triggered, this, &MainWindow::zoomIn);

    QAction *zoomOutAction = zoomMenu->addAction(QStringLiteral("Zoom Out"));
    zoomOutAction->setShortcut(QKeySequence::ZoomOut);
    connect(zoomOutAction, &QAction::triggered, this, &MainWindow::zoomOut);

    zoomMenu->addSeparator();
    const QList<int> percentages = {400, 200, 150, 125, 100, 75, 50};
    for (int percent : percentages) {
        QAction *action = zoomMenu->addAction(QStringLiteral("%1%").arg(percent));
        connect(action, &QAction::triggered, this, [this, percent] {
            setZoom(percent / 100.0f);
        });
    }

    zoomMenu->addSeparator();
    QAction *custom = zoomMenu->addAction(QStringLiteral("Custom..."));
    connect(custom, &QAction::triggered, this, [this] {
        bool ok = false;
        const int percent = QInputDialog::getInt(
            this, QStringLiteral("Set Custom Zoom Level"),
            QStringLiteral("Zoom Level (in percent)"), qRound(m_zoom * 100.0f),
            10, 6400, 10, &ok);
        if (ok)
            setZoom(percent / 100.0f);
    });

    QMenu *helpMenu = menuBar()->addMenu(QStringLiteral("&Help"));
    QAction *about = helpMenu->addAction(QStringLiteral("About Gold Box Explorer"));
    connect(about, &QAction::triggered, this, &MainWindow::showAbout);
}

void MainWindow::selectRootFolder()
{
    const QString folder = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Choose the root folder"), m_rootFolder);
    if (folder.isEmpty())
        return;

    m_rootFolder = folder;
    m_settings.setValue(QStringLiteral("rootFolder"), folder);
    initDirectory(folder);
}

void MainWindow::selectArchive()
{
    const QString start = m_settings.value(QStringLiteral("archiveFolder"), m_rootFolder).toString();
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Open a disk image or ZIP archive"), start,
        QStringLiteral("Amiga disk images and ZIP archives (*.adf *.ADF *.zip *.ZIP);;"
                       "Amiga disk images (*.adf *.ADF);;ZIP archives (*.zip *.ZIP);;All files (*)"));
    if (path.isEmpty())
        return;
    m_settings.setValue(QStringLiteral("archiveFolder"), QFileInfo(path).absolutePath());
    if (!AdfImage::looksLikeAdf(path) && !ZipArchive::looksLikeZip(path)) {
        QMessageBox::information(this, QStringLiteral("Open"),
                                 QStringLiteral("%1 is not an Amiga disk image (.adf) or a ZIP archive.")
                                     .arg(QFileInfo(path).fileName()));
        return;
    }
    openArchive(path);
}

void MainWindow::initDirectory(const QString &path)
{
    QDir dir(path);
    if (!dir.exists())
        return;

    const QString absolute = dir.absolutePath();
    m_folderView->clear();

    auto *root = new QTreeWidgetItem(QStringList(absolute.toUpper()));
    root->setData(0, Qt::UserRole, absolute);
    new QTreeWidgetItem(root); // placeholder so the expand arrow appears
    m_folderView->addTopLevelItem(root);
    root->setExpanded(true);
    addDirectories(root, absolute);
    for (auto it = m_archiveFolders.cbegin(); it != m_archiveFolders.cend(); ++it)
        addArchiveTreeItem(it.key(), it.value());
    m_folderView->setCurrentItem(root);
}

namespace {

// A new folder in the temporary folder, named after the archive.
QString newTempFolder(const QString &archivePath)
{
    const QString base = QFileInfo(archivePath).fileName(); // "disk.adf", "game.zip"
    QString folder = QDir(TempFolder::path()).filePath(base);
    for (int n = 2; QFileInfo::exists(folder); ++n)
        folder = QDir(TempFolder::path()).filePath(QStringLiteral("%1 (%2)").arg(base).arg(n));
    return folder;
}

} // namespace

QTreeWidgetItem *MainWindow::addArchiveTreeItem(const QString &archivePath, const QString &folder)
{
    const QString tag = AdfImage::looksLikeAdf(archivePath) ? QStringLiteral("[ADF] ") : QStringLiteral("[ZIP] ");
    auto *item = new QTreeWidgetItem(QStringList(tag + QFileInfo(archivePath).fileName().toUpper()));
    item->setData(0, Qt::UserRole, folder);
    item->setToolTip(0, QStringLiteral("%1\nextracted to %2").arg(archivePath, folder));
    new QTreeWidgetItem(item);
    m_folderView->addTopLevelItem(item);
    return item;
}

void MainWindow::selectTreeFolder(const QString &folder)
{
    for (int i = 0; i < m_folderView->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_folderView->topLevelItem(i);
        if (item->data(0, Qt::UserRole).toString() == folder) {
            item->setExpanded(true);
            m_folderView->setCurrentItem(item); // loads the folder into the file list
            return;
        }
    }
}

QString MainWindow::extractAdf(const QString &path, QString *error)
{
    const QString key = QFileInfo(path).absoluteFilePath();
    const QString known = m_archiveFolders.value(key);
    if (!known.isEmpty() && QDir(known).exists())
        return known;
    AdfImage image;
    if (!image.load(path)) {
        *error = QStringLiteral("%1: %2").arg(QFileInfo(path).fileName(), image.errorString());
        return {};
    }
    const QString folder = newTempFolder(path);
    if (!image.extractTo(folder)) {
        *error = image.errorString();
        return {};
    }
    m_archiveFolders.insert(key, folder);
    addArchiveTreeItem(key, folder);
    statusBar()->showMessage(QStringLiteral("%1: %2 volume \"%3\", %4 entries%5")
                                 .arg(QFileInfo(path).fileName(), image.fileSystem(), image.volumeName())
                                 .arg(image.entries().size())
                                 .arg(image.warnings().isEmpty()
                                          ? QString()
                                          : QStringLiteral(", %1 warning(s)").arg(image.warnings().size())),
                             10000);
    return folder;
}

QString MainWindow::extractZip(const QString &path, QStringList *disks, QString *error)
{
    const QString key = QFileInfo(path).absoluteFilePath();
    const QString known = m_archiveFolders.value(key);
    if (!known.isEmpty() && QDir(known).exists())
        return known;
    ZipArchive zip;
    if (!zip.load(path)) {
        *error = QStringLiteral("%1: %2").arg(QFileInfo(path).fileName(), zip.errorString());
        return {};
    }
    const QString folder = newTempFolder(path);
    const QStringList written = zip.extractTo(folder);
    m_archiveFolders.insert(key, folder);
    addArchiveTreeItem(key, folder);
    for (const QString &file : written) {
        const QString full = QDir(folder).filePath(file);
        if (AdfImage::looksLikeAdf(full))
            disks->append(full);
    }
    QString message = QStringLiteral("%1: %2 file(s) extracted").arg(QFileInfo(path).fileName()).arg(written.size());
    if (!zip.warnings().isEmpty())
        message += QStringLiteral(", not extracted: %1").arg(zip.warnings().join(QStringLiteral("; ")));
    statusBar()->showMessage(message, 15000);
    if (written.isEmpty() && !zip.warnings().isEmpty())
        *error = QStringLiteral("%1\n\nNothing could be extracted:\n%2")
                     .arg(QFileInfo(path).fileName(), zip.warnings().join(QLatin1Char('\n')));
    return folder;
}

void MainWindow::openArchive(const QString &path)
{
    QString error;
    QString show;
    QStringList failed;
    if (AdfImage::looksLikeAdf(path)) {
        show = extractAdf(path, &error);
    } else {
        QStringList disks;
        show = extractZip(path, &disks, &error);
        // The disk images in the archive are extracted as well; the first
        // one is shown.
        QString firstDisk;
        for (const QString &disk : disks) {
            QString diskError;
            const QString folder = extractAdf(disk, &diskError);
            if (folder.isEmpty())
                failed.append(diskError);
            else if (firstDisk.isEmpty())
                firstDisk = folder;
        }
        if (!firstDisk.isEmpty())
            show = firstDisk;
    }
    if (!error.isEmpty() || !failed.isEmpty()) {
        QStringList lines;
        if (!error.isEmpty())
            lines.append(error);
        lines += failed;
        auto *message = new QPlainTextEdit(lines.join(QStringLiteral("\n\n")));
        message->setReadOnly(true);
        if (show.isEmpty()) {
            showViewer(message);
            return;
        }
        QMessageBox::information(this, QStringLiteral("Archive"), lines.join(QStringLiteral("\n\n")));
        delete message;
    }
    if (!show.isEmpty())
        selectTreeFolder(show);
}

void MainWindow::addDirectories(QTreeWidgetItem *item, const QString &path)
{
    if (item->data(0, Qt::UserRole + 1).toBool())
        return;
    item->setData(0, Qt::UserRole + 1, true);

    qDeleteAll(item->takeChildren());

    const QFileInfoList dirs = QDir(path).entryInfoList(
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase);
    for (const QFileInfo &info : dirs) {
        auto *child = new QTreeWidgetItem(QStringList(info.fileName().toUpper()));
        child->setData(0, Qt::UserRole, info.absoluteFilePath());
        new QTreeWidgetItem(child);
        item->addChild(child);
    }
}

void MainWindow::loadDirectory(const QString &path)
{
    QDir dir(path);
    if (!dir.exists())
        return;

    m_currentDirectory = dir.absolutePath();
    m_currentFile.clear();
    m_plugin.reset();
    showViewer(nullptr);

    m_directoryEdit->setText(m_currentDirectory.toUpper());
    m_directoryEdit->setCursorPosition(0);

    const QFileInfoList files = dir.entryInfoList(
        QDir::Files, QDir::Name | QDir::IgnoreCase);

    const QSignalBlocker blocker(m_fileView);
    m_fileView->setSortingEnabled(false);
    m_fileView->setRowCount(files.size());

    for (int row = 0; row < files.size(); ++row) {
        const QFileInfo &info = files.at(row);

        auto *name = new SortableItem(info.fileName().toUpper());
        auto *date = new SortableItem(QLocale().toString(info.lastModified(), QLocale::ShortFormat));
        date->setData(Qt::UserRole, info.lastModified());
        auto *type = new SortableItem(fileType(info));
        auto *size = new SortableItem(formatSize(info.size()));
        size->setData(Qt::UserRole, static_cast<qlonglong>(info.size()));
        size->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);

        m_fileView->setItem(row, 0, name);
        m_fileView->setItem(row, 1, date);
        m_fileView->setItem(row, 2, type);
        m_fileView->setItem(row, 3, size);
    }

    m_fileView->setSortingEnabled(true);
    m_fileView->sortByColumn(0, Qt::AscendingOrder);
    m_fileView->clearSelection();
    m_fileView->setCurrentCell(-1, -1);
}

void MainWindow::loadFile(const QString &path)
{
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile())
        return;

    m_currentFile = path;
    m_plugin.reset();
    showViewer(nullptr);

    if (AdfImage::looksLikeAdf(path) || ZipArchive::looksLikeZip(path)) {
        // Changing folder rebuilds the file list: leave the selection signal first.
        QTimer::singleShot(0, this, [this, path] { openArchive(path); });
        return;
    }

    m_plugin = PluginFactory::create(path);
    if (!m_plugin)
        return;

    PluginParameters parameters;
    parameters.filename = path;
    parameters.zoom = m_zoom;
    parameters.containerWidth = qMax(1, m_viewerHost->width() - 20);

    QWidget *viewer = m_plugin->createViewer(parameters);
    if (viewer)
        showViewer(viewer);

    m_plugin->setZoom(m_zoom);
    updateViewerWidth();
}

void MainWindow::showViewer(QWidget *viewer)
{
    if (m_currentViewer) {
        m_viewerLayout->removeWidget(m_currentViewer);
        m_currentViewer->deleteLater();
        m_currentViewer = nullptr;
    }

    if (!viewer) {
        auto *placeholder = new QLabel(QStringLiteral("Select a file to view it."));
        placeholder->setAlignment(Qt::AlignCenter);
        placeholder->setStyleSheet(QStringLiteral("color: #777;"));
        viewer = placeholder;
    }

    m_currentViewer = viewer;
    m_viewerLayout->addWidget(viewer);
}

void MainWindow::setZoom(float zoom)
{
    zoom = qBound(0.1f, zoom, 64.0f);
    if (std::fabs(zoom - m_zoom) < 0.0001f)
        return;
    m_zoom = zoom;
    if (m_plugin)
        m_plugin->setZoom(m_zoom);
    updateZoomLabel();
}

void MainWindow::zoomIn()
{
    setZoom(m_zoom + 0.10f);
}

void MainWindow::zoomOut()
{
    const float next = m_zoom - 0.10f;
    if (next <= 0.10f)
        return;
    setZoom(next);
}

void MainWindow::updateZoomLabel()
{
    m_zoomLabel->setText(QStringLiteral("%1%").arg(qRound(m_zoom * 100.0f)));
}

void MainWindow::updateViewerWidth()
{
    if (!m_plugin)
        return;
    m_plugin->setContainerWidth(qMax(1, m_viewerHost->width() - 20));
}

void MainWindow::exportCurrentFile()
{
    if (!m_plugin || m_currentFile.isEmpty())
        return;
    if (!m_plugin->isImageFile()) {
        QMessageBox::information(this, QStringLiteral("Export"),
                                 QStringLiteral("This file does not contain images."));
        return;
    }

    ExportDialog dialog(m_plugin.get(), m_currentFile, this);
    dialog.exec();
}

void MainWindow::unpackCurrentFile()
{
    if (m_currentFile.isEmpty() || !Archive::canUnpack(m_currentFile)) {
        QMessageBox::information(this, QStringLiteral("Unpack"),
                                 QStringLiteral("Select a DAX, DAA, GLB or TLB file (or globals.daa) first."));
        return;
    }
    const QString parent = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Folder for the unpacked blocks"), QFileInfo(m_currentFile).absolutePath());
    if (parent.isEmpty())
        return;
    const QString folder = QDir(parent).filePath(QFileInfo(m_currentFile).fileName() + QStringLiteral(".unpacked"));
    QDir target(folder);
    if (target.exists() && !target.isEmpty()) {
        if (!target.exists(QStringLiteral("manifest.txt"))) {
            QMessageBox::warning(this, QStringLiteral("Unpack"),
                                 QStringLiteral("%1 already exists and is not an unpacked file: "
                                                "choose another folder.").arg(folder));
            return;
        }
        if (QMessageBox::question(this, QStringLiteral("Unpack"),
                                  QStringLiteral("%1 already exists. Replace it?").arg(folder))
            != QMessageBox::Yes)
            return;
        target.removeRecursively();
    }
    QStringList log;
    QString error;
    if (!Archive::unpack(m_currentFile, folder, &log, &error)) {
        QMessageBox::warning(this, QStringLiteral("Unpack"), QStringLiteral("Unpack failed: %1").arg(error));
        return;
    }
    QMessageBox::information(
        this, QStringLiteral("Unpack"),
        QStringLiteral("%1\n\nUnpacked into %2.\nEdit the block files, then use File > Pack (Compile) "
                       "Folder into File to rebuild it; unchanged blocks keep their original bytes.")
            .arg(log.join(QLatin1Char('\n')), folder));
}

void MainWindow::packFolder()
{
    const QString folder = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Unpacked folder (with manifest.txt)"),
        m_currentDirectory.isEmpty() ? QDir::homePath() : m_currentDirectory);
    if (folder.isEmpty())
        return;
    if (!QFileInfo::exists(QDir(folder).filePath(QStringLiteral("manifest.txt")))) {
        QMessageBox::warning(this, QStringLiteral("Pack"),
                             QStringLiteral("%1 has no manifest.txt: it is not an unpacked file.").arg(folder));
        return;
    }
    QString name = QFileInfo(folder).fileName();
    if (name.endsWith(QStringLiteral(".unpacked")))
        name.chop(9);
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Rebuilt file"), QDir(QFileInfo(folder).absolutePath()).filePath(name));
    if (path.isEmpty())
        return;
    QStringList log;
    QString error;
    if (!Archive::pack(folder, path, Archive::Options(), &log, &error)) {
        QMessageBox::warning(this, QStringLiteral("Pack"), QStringLiteral("Pack failed: %1").arg(error));
        return;
    }
    QMessageBox::information(this, QStringLiteral("Pack"), log.join(QLatin1Char('\n')));
}

void MainWindow::showAbout()
{
    QMessageBox::about(
        this, QStringLiteral("About Gold Box Explorer"),
        QStringLiteral(
            "<h3>Gold Box Explorer %1</h3>"
            "<p>A cross-platform Qt port of the Gold Box Explorer by Bil Simser.</p>"
            "<p>Viewer and exporter for SSI Gold Box game files: DAX, TLB, GEO, ECL, "
            "FRUA data files, and more.</p>"
            "<p>Built with Qt %2.</p>")
            .arg(qApp->applicationVersion(), QString::fromLatin1(qVersion())));
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Wheel && watched != m_directoryEdit) {
        auto *wheel = static_cast<QWheelEvent *>(event);
        if (wheel->modifiers() & Qt::ControlModifier) {
            if (wheel->angleDelta().y() > 0)
                zoomIn();
            else if (wheel->angleDelta().y() < 0)
                zoomOut();
            return true;
        }
    }

    if (watched == m_directoryEdit && event->type() == QEvent::MouseButtonRelease) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            selectRootFolder();
            return true;
        }
    }

    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    updateViewerWidth();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    m_settings.setValue(QStringLiteral("rootFolder"), m_rootFolder);
    QMainWindow::closeEvent(event);
}
