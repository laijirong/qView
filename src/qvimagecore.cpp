#include "qvimagecore.h"
#include "qvapplication.h"
#include "qvwin32functions.h"
#include "qvcocoafunctions.h"
#include "qvlinuxx11functions.h"
#include <cstring>
#include <random>
#include <QMessageBox>
#include <QDir>
#include <QUrl>
#include <QSettings>
#include <QCollator>
#include <QtConcurrent/QtConcurrentRun>
#include <QPainter>
#include <QSvgRenderer>
#include <QGuiApplication>
#include <QScreen>

QCache<QString, QVImageCore::ReadData> QVImageCore::imageCache;

QVImageCore::QVImageCore(QObject *parent) : QObject(parent)
{
// Set allocation limit to 8 GiB on Qt6
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QImageReader::setAllocationLimit(8192);
#endif

    currentRotation = 0;

    connect(&loadedMovie, &QMovie::updated, this, &QVImageCore::animatedFrameChanged);

    connect(&loadFutureWatcher, &QFutureWatcher<ReadData>::finished, this,
            [this]() { loadPixmap(loadFutureWatcher.result()); });

    connect(&fullLoadFutureWatcher, &QFutureWatcher<ReadData>::finished, this,
            [this]() { upgradePixmap(fullLoadFutureWatcher.result()); });

    largestDimension = 0;
    const auto screenList = QGuiApplication::screens();
    for (auto const &screen : screenList) {
        int largerDimension;
        if (screen->size().height() > screen->size().width()) {
            largerDimension = screen->size().height();
        } else {
            largerDimension = screen->size().width();
        }

        if (largerDimension > largestDimension) {
            largestDimension = largerDimension;
        }
    }

    waitingOnLoad = false;

    // Connect to settings signal
    connect(&qvApp->getSettingsManager(), &SettingsManager::settingsUpdated, this,
            &QVImageCore::settingsUpdated);
    settingsUpdated();
}

void QVImageCore::loadFile(const QString &fileName, bool isReloading)
{
    if (waitingOnLoad) {
        // Keep the newest request instead of dropping it; dispatched when the
        // in-flight load finishes
        pendingFilePath = fileName;
        isPendingReload = isReloading;
        return;
    }

    QString sanitaryFileName = fileName;

    // sanitize file name if necessary
    QUrl sanitaryUrl = QUrl(fileName);
    if (sanitaryUrl.isLocalFile())
        sanitaryFileName = sanitaryUrl.toLocalFile();

    QFileInfo fileInfo(sanitaryFileName);
    sanitaryFileName = fileInfo.absoluteFilePath();

    if (fileInfo.isDir()) {
        updateFolderInfo(sanitaryFileName);
        if (currentFileDetails.folderFileInfoList.isEmpty())
            closeImage();
        else
            loadFile(currentFileDetails.folderFileInfoList.at(0).absoluteFilePath);
        return;
    }

    // Pause playing movie because it feels better that way
    setPaused(true);

    currentFileDetails.isLoadRequested = true;
    waitingOnLoad = true;
    requestedFilePath = sanitaryFileName;

    QColorSpace targetColorSpace = getTargetColorSpace();
    QString cacheKey =
            getPixmapCacheKey(sanitaryFileName, fileInfo.size(),
                              fileInfo.lastModified().toMSecsSinceEpoch(), targetColorSpace);

    // Files large enough to benefit from it are shown as a downscaled preview first;
    // the full-size decode then replaces it in the background.
    const QSize previewTargetSize = isReloading ? QSize() : getPreviewTargetSize(sanitaryFileName);

    // check if cached already before loading the long way
    auto *cachedData = isReloading ? nullptr : QVImageCore::imageCache.take(cacheKey);
    if (cachedData != nullptr) {
        ReadData readData = *cachedData;
        delete cachedData;
        loadPixmap(readData);
        if (readData.isPreview && previewTargetSize.isValid())
            startFullDecode(sanitaryFileName, targetColorSpace);
    }
    // or see if the preloader is already working on it
    else if (preloadFilesInProgress.contains(sanitaryFileName)) {
        waitingOnPreloadFile = sanitaryFileName;
    } else {
        loadFutureWatcher.setFuture(QtConcurrent::run(&QVImageCore::readFile, sanitaryFileName,
                                                      targetColorSpace, previewTargetSize,
                                                      largestDimension));
        if (previewTargetSize.isValid())
            startFullDecode(sanitaryFileName, targetColorSpace);
    }
}

QVImageCore::ReadData QVImageCore::readFile(const QString &fileName,
                                            const QColorSpace &targetColorSpace,
                                            const QSize &previewTargetSize, int largestDimension)
{
    QImageReader imageReader;
    imageReader.setAutoTransform(true);

    imageReader.setFileName(fileName);

    if (previewTargetSize.isValid())
        imageReader.setScaledSize(previewTargetSize);

    QImage readImage;
    if (imageReader.format() == "svg" || imageReader.format() == "svgz") {
        // Render vectors into a high resolution; QSvgRenderer draws into a QImage so
        // this stays safe on the worker thread (QIcon/QPixmap are GUI-thread only)
        QSvgRenderer renderer(fileName);
        QSize svgSize = renderer.defaultSize();
        if (renderer.isValid() && !svgSize.isEmpty()) {
            svgSize.scale(QSize(largestDimension, largestDimension), Qt::KeepAspectRatio);
            QImage svgImage(svgSize, QImage::Format_ARGB32_Premultiplied);
            svgImage.fill(Qt::transparent);
            QPainter painter(&svgImage);
            renderer.render(&painter);
            painter.end();
            readImage = svgImage;
        }
        // If this fails, try reading the normal way so that a proper error message is given
        if (readImage.isNull())
            readImage = imageReader.read();
    } else {
        readImage = imageReader.read();
    }

    if (readImage.format() != QImage::Format::Format_ARGB32_Premultiplied) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
        readImage.convertTo(QImage::Format::Format_ARGB32_Premultiplied);
#else
        readImage = readImage.convertToFormat(QImage::Format::Format_ARGB32_Premultiplied);
#endif
    }
    // Handle color space information

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0) && QT_VERSION < QT_VERSION_CHECK(6, 7, 2)
    // Work around Qt ICC profile parsing bug
    if (!readImage.colorSpace().isValid() && !readImage.colorSpace().iccProfile().isEmpty()) {
        QByteArray profileData = readImage.colorSpace().iccProfile();
        if (removeTinyDataTagsFromIccProfile(profileData))
            readImage.setColorSpace(QColorSpace::fromIccProfile(profileData));
    }
#endif

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    // Assume image is sRGB if it doesn't specify
    if (!readImage.colorSpace().isValid())
        readImage.setColorSpace(QColorSpace::SRgb);

    // Convert image color space if we have a target that's different
    if (targetColorSpace.isValid() && readImage.colorSpace() != targetColorSpace)
        readImage.convertToColorSpace(targetColorSpace);
#endif

    QFileInfo fileInfo(fileName);

    ReadData readData = { readImage,
                          fileInfo.absoluteFilePath(),
                          fileInfo.size(),
                          imageReader.size(),
                          targetColorSpace,
                          {},
                          previewTargetSize.isValid(),
                          fileInfo.lastModified().toMSecsSinceEpoch() };

    if (readImage.isNull()) {
        readData.errorData = { true, imageReader.error(), imageReader.errorString() };
    }

    return readData;
}

void QVImageCore::loadPixmap(const ReadData &readData)
{
    // Ignore results that no longer match the requested file (closed image or a
    // newer request superseded this one); still cache full-size results
    if (readData.absoluteFilePath != requestedFilePath) {
        if (!readData.isPreview && !readData.errorData.hasError)
            addToCache(readData);
        return;
    }

    if (readData.errorData.hasError) {
        currentFileDetails = getEmptyFileDetails();
        currentFileDetails.errorData = readData.errorData;
    } else {
        currentFileDetails.errorData = {};
    }

    // Do this first so we can keep folder info even when loading errored files
    currentFileDetails.fileInfo = QFileInfo(readData.absoluteFilePath);
    currentFileDetails.updateLoadedIndexInFolder();
    if (currentFileDetails.loadedIndexInFolder == -1)
        updateFolderInfo();

    // Reset mechanism to avoid stalling while loading
    waitingOnLoad = false;

    if (currentFileDetails.errorData.hasError) {
        loadEmptyPixmap();
        dispatchPendingLoad();
        return;
    }

    loadedPixmap = QPixmap::fromImage(matchCurrentRotation(readData.image));
    updateDisplayPixmap();

    // Set file details
    currentFileDetails.isPixmapLoaded = true;
    currentFileDetails.baseImageSize = readData.imageSize;
    currentFileDetails.loadedPixmapSize = loadedPixmap.size();
    if (currentFileDetails.baseImageSize == QSize(-1, -1)) {
        qInfo() << "QImageReader::size gave an invalid size for "
                        + currentFileDetails.fileInfo.fileName()
                        + ", using size from loaded pixmap";
        currentFileDetails.baseImageSize = currentFileDetails.loadedPixmapSize;
    }

    // Previews are not cached; the full-size decode replaces them and gets cached instead
    if (!readData.isPreview) {
        addToCache(std::move(readData));
    } else {
        // The full-size decode may have completed before the preview was shown; apply it
        // now instead of leaving the blurred preview on screen
        const QString cacheKey =
                getPixmapCacheKey(readData.absoluteFilePath, readData.fileSize,
                                  readData.lastModified, readData.targetColorSpace);
        if (const ReadData *cachedFull = imageCache.object(cacheKey)) {
            if (!cachedFull->isPreview) {
                // Copy before upgrading: upgradePixmap re-inserts into the cache and may
                // delete the object the pointer refers to
                const ReadData fullData = *cachedFull;
                upgradePixmap(fullData);
            }
        }
    }

    // Animation detection
    loadedMovie.setFormat("");
    loadedMovie.stop();
    loadedMovie.setFileName(currentFileDetails.fileInfo.absoluteFilePath());

    // APNG workaround
    if (loadedMovie.format() == "png") {
        loadedMovie.setFormat("apng");
        loadedMovie.setFileName(currentFileDetails.fileInfo.absoluteFilePath());
    }

    if (loadedMovie.isValid() && loadedMovie.frameCount() != 1)
        loadedMovie.start();

    currentFileDetails.isMovieLoaded = loadedMovie.state() == QMovie::Running;

    if (!currentFileDetails.isMovieLoaded)
        if (auto device = loadedMovie.device())
            device->close();

    currentFileDetails.timeSinceLoaded.start();

    emit fileChanged();

    requestCaching();

    dispatchPendingLoad();
}

void QVImageCore::dispatchPendingLoad()
{
    if (pendingFilePath.isEmpty())
        return;

    const QString pending = pendingFilePath;
    const bool reload = isPendingReload;
    pendingFilePath.clear();
    isPendingReload = false;
    loadFile(pending, reload);
}

void QVImageCore::closeImage()
{
    requestedFilePath.clear();
    pendingFilePath.clear();
    isPendingReload = false;
    waitingOnPreloadFile.clear();
    currentFileDetails = getEmptyFileDetails();
    loadEmptyPixmap();
}

void QVImageCore::updateDisplayPixmap()
{
    // GPU viewports cannot sample textures larger than the driver limit; display uses
    // a downscaled copy while the full-size pixmap remains the decode source
    if (textureLimit <= 0 || loadedPixmap.isNull()
        || (loadedPixmap.width() <= textureLimit && loadedPixmap.height() <= textureLimit)) {
        displayPixmap = loadedPixmap;
        return;
    }

    const QSize cappedSize =
            loadedPixmap.size().scaled(textureLimit, textureLimit, Qt::KeepAspectRatio);
    displayPixmap = loadedPixmap.scaled(cappedSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

void QVImageCore::loadEmptyPixmap()
{
    loadedPixmap = QPixmap();
    updateDisplayPixmap();
    loadedMovie.stop();
    loadedMovie.setFileName("");

    emit fileChanged();
}

QVImageCore::FileDetails QVImageCore::getEmptyFileDetails()
{
    return { QFileInfo(),
             currentFileDetails.folderFileInfoList,
             currentFileDetails.loadedIndexInFolder,
             false,
             false,
             false,
             QSize(),
             QSize(),
             QElapsedTimer(),
             {} };
}

// All file logic, sorting, etc should be moved to a different class or file
QList<QVImageCore::CompatibleFile> QVImageCore::getCompatibleFiles(const QString &dirPath) const
{
    int sortMode = qvGetSettingInt(SortMode);
    QList<CompatibleFile> fileList;

    QMimeDatabase mimeDb;
    const auto &extensions = qvApp->getFileExtensionList();
    const auto &mimeTypes = qvApp->getMimeTypeNameList();

    QMimeDatabase::MatchMode mimeMatchMode = qvGetSettingBool(AllowMimeContentDetection)
            ? QMimeDatabase::MatchDefault
            : QMimeDatabase::MatchExtension;

    // skip hidden files if user wants to
    QDir::Filters filters = QDir::Files;

    auto &settingsManager = qvApp->getSettingsManager();
    if (!settingsManager.getBool("skiphidden"))
        filters |= QDir::Hidden;

    const QFileInfoList currentFolder = QDir(dirPath).entryInfoList(filters, QDir::Unsorted);
    for (const QFileInfo &fileInfo : currentFolder) {
        bool matched = false;
        const QString absoluteFilePath = fileInfo.absoluteFilePath();
        const QString fileName = fileInfo.fileName();
        for (const QString &extension : extensions) {
            if (fileName.endsWith(extension, Qt::CaseInsensitive)) {
                matched = true;
                break;
            }
        }
        QString mimeType;
        if (!matched || sortMode == 4) {
            mimeType = mimeDb.mimeTypeForFile(absoluteFilePath, mimeMatchMode).name();
            matched |= mimeTypes.contains(mimeType);
        }

        // ignore macOS ._ metadata files
        if (fileName.startsWith("._")) {
            matched = false;
        }

        if (matched) {
            fileList.append({ absoluteFilePath, fileName,
                              sortMode == 1 ? fileInfo.lastModified().toMSecsSinceEpoch() : 0,
#if QT_VERSION >= QT_VERSION_CHECK(5, 12, 0)
                              sortMode == 2 ? fileInfo.birthTime().toMSecsSinceEpoch() : 0,
#else
                              sortMode == 2 ? fileInfo.created().toMSecsSinceEpoch() : 0,
#endif
                              sortMode == 3 ? fileInfo.size() : 0,
                              sortMode == 4 ? mimeType : QString() });
        }
    }

    return fileList;
}

void QVImageCore::updateFolderInfo(QString dirPath)
{
    if (dirPath.isEmpty()) {
        dirPath = currentFileDetails.fileInfo.path();

        // No directory specified and a file is not already loaded from which we can infer one
        if (dirPath.isEmpty())
            return;
    }

    currentFileDetails.folderFileInfoList = getCompatibleFiles(dirPath);

    DirInfo dirInfo = { dirPath, currentFileDetails.folderFileInfoList.count(),
                        qvGetSettingInt(SortMode), qvGetSettingBool(SortDescending) };
    // If the current folder changed since the last image, assign a new seed for random sorting
    if (lastDirInfo != dirInfo)
        randomSortSeed = std::chrono::system_clock::now().time_since_epoch().count();
    lastDirInfo = dirInfo;

    const auto sortFn = [&]() {
        // Sorting
        switch (dirInfo.sortMode) {
        case 0: {
            // Natural sorting
            QCollator collator;
            collator.setNumericMode(true);
            std::sort(currentFileDetails.folderFileInfoList.begin(),
                      currentFileDetails.folderFileInfoList.end(),
                      [&](const CompatibleFile &file1, const CompatibleFile &file2) {
                          if (dirInfo.sortDescending)
                              return collator.compare(file1.fileName, file2.fileName) > 0;
                          else
                              return collator.compare(file1.fileName, file2.fileName) < 0;
                      });
            break;
        }
        case 1:
            // Date modified
            std::sort(currentFileDetails.folderFileInfoList.begin(),
                      currentFileDetails.folderFileInfoList.end(),
                      [&](const CompatibleFile &file1, const CompatibleFile &file2) {
                          if (dirInfo.sortDescending)
                              return file1.lastModified < file2.lastModified;
                          else
                              return file1.lastModified > file2.lastModified;
                      });
            break;
        case 2:
            // Date created
            std::sort(currentFileDetails.folderFileInfoList.begin(),
                      currentFileDetails.folderFileInfoList.end(),
                      [&](const CompatibleFile &file1, const CompatibleFile &file2) {
                          if (dirInfo.sortDescending)
                              return file1.lastCreated < file2.lastCreated;
                          else
                              return file1.lastCreated > file2.lastCreated;
                      });
            break;
        case 3:
            // Size
            std::sort(currentFileDetails.folderFileInfoList.begin(),
                      currentFileDetails.folderFileInfoList.end(),
                      [&](const CompatibleFile &file1, const CompatibleFile &file2) {
                          if (dirInfo.sortDescending)
                              return file1.size < file2.size;
                          else
                              return file1.size > file2.size;
                      });
            break;
        case 4: {
            // Type
            QCollator collator;
            std::sort(currentFileDetails.folderFileInfoList.begin(),
                      currentFileDetails.folderFileInfoList.end(),
                      [&](const CompatibleFile &file1, const CompatibleFile &file2) {
                          if (dirInfo.sortDescending)
                              return collator.compare(file1.mimeType, file2.mimeType) > 0;
                          else
                              return collator.compare(file1.mimeType, file2.mimeType) < 0;
                      });
            break;
        }
        case 5:
            // Random
            std::shuffle(currentFileDetails.folderFileInfoList.begin(),
                         currentFileDetails.folderFileInfoList.end(),
                         std::default_random_engine(randomSortSeed));
            break;
        default:
            Q_ASSERT(false);
            break;
        }
    };

    sortFn();

    // Set current file index variable
    currentFileDetails.updateLoadedIndexInFolder();
}

void QVImageCore::requestCaching()
{
    int preloadingDistance = qvGetSettingInt(PreloadingDistance);
    if (preloadingDistance == 0) {
        QVImageCore::imageCache.clear();
        return;
    }

    QColorSpace targetColorSpace = getTargetColorSpace();

    const int loadedIndex = currentFileDetails.loadedIndexInFolder;
    const int fileCount = currentFileDetails.folderFileInfoList.length();
    if (loadedIndex == -1 || fileCount == 0)
        return;

    QList<int> indexesToPreload;
    if (qvGetSettingBool(PreloadingDirectional) && preloadDirection != 0) {
        // Only preload in the browsing direction
        for (int i = 1; i <= preloadingDistance; i++)
            indexesToPreload.append(loadedIndex + preloadDirection * i);
    } else if (qvGetSettingBool(PreloadingDirectional)) {
        // Direction unknown (e.g. initial load): cover both neighbors
        indexesToPreload.append(loadedIndex - 1);
        indexesToPreload.append(loadedIndex + 1);
    } else {
        for (int i = 1; i <= preloadingDistance; i++) {
            indexesToPreload.append(loadedIndex + i);
            indexesToPreload.append(loadedIndex - i);
        }
    }

    QStringList filesToPreload;
    for (const int unadjustedIndex : indexesToPreload) {
        int index = unadjustedIndex;

        // keep within index range
        if (qvGetSettingBool(LoopFoldersEnabled))
            index = (index % fileCount + fileCount) % fileCount;

        // if still out of range after looping, just cancel the cache for this index
        if (index < 0 || index > fileCount - 1 || index == loadedIndex)
            continue;

        QString filePath = currentFileDetails.folderFileInfoList[index].absoluteFilePath;
        filesToPreload.append(filePath);

        requestCachingFile(filePath, targetColorSpace);
    }
    lastFilesPreloaded = filesToPreload;
}

void QVImageCore::requestCachingFile(const QString &filePath, const QColorSpace &targetColorSpace)
{
    QFileInfo fileInfo(filePath);
    QFile imgFile(filePath);
    QString cacheKey =
            getPixmapCacheKey(filePath, imgFile.size(), fileInfo.lastModified().toMSecsSinceEpoch(),
                              targetColorSpace);

    // check if image is already loaded or requested
    if (QVImageCore::imageCache.contains(cacheKey) || lastFilesPreloaded.contains(filePath)
        || preloadFilesInProgress.contains(filePath))
        return;

    // Limit concurrent decode tasks so several huge images cannot be decoded at once
    constexpr int MAX_CONCURRENT_PRELOADS = 2;
    if (preloadFilesInProgress.size() >= MAX_CONCURRENT_PRELOADS)
        return;

    // Judge the memory cost by the decoded size reported by the header, not by the
    // on-disk size, which is misleading for compressed formats
    QImageReader probe(filePath);
    const QSize decodedSize = probe.size();
    const qint64 estimatedKiB = decodedSize.isValid()
            ? qint64(decodedSize.width()) * decodedSize.height() * 4 / 1024
            : imgFile.size() / 1024;
    const bool tooLarge = estimatedKiB > QVImageCore::imageCache.maxCost() / 2;

    // Files whose decoded size would take up too much cache space are preloaded as
    // downscaled previews instead so paging stays fast; the full decode runs once opened.
    QSize previewTargetSize;
    if (tooLarge)
        previewTargetSize = getPreviewTargetSize(filePath);

    // If the file is too large and cannot be downscaled while decoding, skip it entirely
    if (tooLarge && !previewTargetSize.isValid())
        return;

    preloadFilesInProgress.append(filePath);

    auto *cacheFutureWatcher = new QFutureWatcher<ReadData>(this);
    connect(cacheFutureWatcher, &QFutureWatcher<ReadData>::finished, this,
            [cacheFutureWatcher, this]() {
                const ReadData readData = cacheFutureWatcher->result();
                if (waitingOnPreloadFile == readData.absoluteFilePath) {
                    loadPixmap(readData);
                    if (readData.isPreview)
                        startFullDecode(readData.absoluteFilePath, readData.targetColorSpace);
                    waitingOnPreloadFile = QString();
                } else {
                    addToCache(std::move(readData));
                }
                preloadFilesInProgress.removeAll(readData.absoluteFilePath);
                cacheFutureWatcher->deleteLater();
            });

    cacheFutureWatcher->setFuture(QtConcurrent::run(&QVImageCore::readFile, filePath,
                                                    targetColorSpace, previewTargetSize,
                                                    largestDimension));
}

QSize QVImageCore::getPreviewTargetSize(const QString &fileName) const
{
    QImageReader probe(fileName);
    const QString format = probe.format();
    if (format == "svg" || format == "svgz")
        return QSize();
    if (!probe.supportsOption(QImageIOHandler::ScaledSize))
        return QSize();

    const QSize sourceSize = probe.size();
    if (!sourceSize.isValid())
        return QSize();

    // Keep some headroom for zooming beyond the fit-to-window size
    const QSize targetBox(largestDimension * 2, largestDimension * 2);
    if (sourceSize.width() <= targetBox.width() && sourceSize.height() <= targetBox.height())
        return QSize();

    return sourceSize.scaled(targetBox, Qt::KeepAspectRatio);
}

void QVImageCore::startFullDecode(const QString &fileName, const QColorSpace &targetColorSpace)
{
    fullLoadFutureWatcher.setFuture(QtConcurrent::run(&QVImageCore::readFile, fileName,
                                                      targetColorSpace, QSize(), largestDimension));
}

void QVImageCore::upgradePixmap(const ReadData &readData)
{
    if (readData.isPreview || readData.errorData.hasError)
        return;

    // Cache even if the file has moved on while decoding
    addToCache(readData);

    // Stale, color space changed, or an animated file (which does not use two-tier
    // loading); don't touch the view
    if (readData.absoluteFilePath != requestedFilePath
        || readData.targetColorSpace != getTargetColorSpace() || currentFileDetails.isMovieLoaded)
        return;

    loadedPixmap = QPixmap::fromImage(matchCurrentRotation(readData.image));
    updateDisplayPixmap();
    currentFileDetails.loadedPixmapSize = loadedPixmap.size();
    if (readData.imageSize.isValid())
        currentFileDetails.baseImageSize = readData.imageSize;

    emit loadedPixmapUpgraded();
}

void QVImageCore::addToCache(const ReadData &readData)
{
    if (readData.image.isNull())
        return;

    QString cacheKey = getPixmapCacheKey(readData.absoluteFilePath, readData.fileSize,
                                         readData.lastModified, readData.targetColorSpace);
    qint64 pixmapMemoryBytes = static_cast<qint64>(readData.image.width()) * readData.image.height()
            * readData.image.depth() / 8;

    qint64 pixmapMemoryKiB = qMax(pixmapMemoryBytes / 1024, 1LL);
    QVImageCore::imageCache.insert(cacheKey, new ReadData(std::move(readData)), pixmapMemoryKiB);
}

QString QVImageCore::getPixmapCacheKey(const QString &absoluteFilePath, const qint64 &fileSize,
                                       const qint64 &lastModified,
                                       const QColorSpace &targetColorSpace)
{
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    QString targetColorSpaceHash =
            QCryptographicHash::hash(targetColorSpace.iccProfile(), QCryptographicHash::Md5)
                    .toHex();
#else
    QString targetColorSpaceHash = "";
#endif
    return absoluteFilePath + "\n" + QString::number(fileSize) + "\n"
            + QString::number(lastModified) + "\n" + targetColorSpaceHash;
}

QColorSpace QVImageCore::getTargetColorSpace() const
{
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    return colorSpaceConversion == 1    ? detectDisplayColorSpace()
            : colorSpaceConversion == 2 ? QColorSpace::SRgb
            : colorSpaceConversion == 3 ? QColorSpace::DisplayP3
                                        : QColorSpace();
#else
    return {};
#endif
}

QColorSpace QVImageCore::detectDisplayColorSpace() const
{
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    QWindow *window = static_cast<QWidget *>(parent())->window()->windowHandle();

    QByteArray profileData;
#  ifdef WIN32_LOADED
    profileData = QVWin32Functions::getIccProfileForWindow(window);
#  endif
#  ifdef COCOA_LOADED
    profileData = QVCocoaFunctions::getIccProfileForWindow(window);
#  endif
#  ifdef X11_LOADED
    profileData = QVLinuxX11Functions::getIccProfileForWindow(window);
#  endif

    if (!profileData.isEmpty()) {
        QColorSpace colorSpace = QColorSpace::fromIccProfile(profileData);
#  if QT_VERSION < QT_VERSION_CHECK(6, 7, 2)
        if (!colorSpace.isValid() && removeTinyDataTagsFromIccProfile(profileData))
            colorSpace = QColorSpace::fromIccProfile(profileData);
#  endif
        return colorSpace;
    }
#endif

    return {};
}

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0) && QT_VERSION < QT_VERSION_CHECK(6, 7, 2)
// Workaround for QTBUG-125241
bool QVImageCore::removeTinyDataTagsFromIccProfile(QByteArray &profile)
{
    const int offsetTagCount = 128;
    const qsizetype length = profile.length();
    qsizetype offset = offsetTagCount;
    char *data = profile.data();
    bool foundTinyData = false;
    // read tag count
    if (length - offset < 4)
        return false;
    quint32 tagCount = qFromBigEndian<quint32>(data + offset);
    offset += 4;
    // so we don't have to worry about overflows
    if (tagCount > 99999)
        return false;
    // loop through tags
    if (length - offset < qsizetype(tagCount * 12))
        return false;
    while (tagCount) {
        tagCount -= 1;
        const quint32 dataSize = qFromBigEndian<quint32>(data + offset + 8);
        if (dataSize >= 12) {
            // this tag is fine
            offset += 12;
            continue;
        }
        // qt will fail on this tag, remove it
        foundTinyData = true;
        if (tagCount) {
            // shift subsequent tags back
            std::memmove(data + offset, data + offset + 12, tagCount * 12);
        }
        // zero fill gap at end
        std::memset(data + offset + (tagCount * 12), 0, 12);
        // decrement tag count
        qToBigEndian(qFromBigEndian<quint32>(data + offsetTagCount) - 1, data + offsetTagCount);
    }
    return foundTinyData;
}
#endif

void QVImageCore::jumpToNextFrame()
{
    if (currentFileDetails.isMovieLoaded)
        loadedMovie.jumpToNextFrame();
}

void QVImageCore::setPaused(bool desiredState)
{
    if (currentFileDetails.isMovieLoaded)
        loadedMovie.setPaused(desiredState);
}

void QVImageCore::setSpeed(int desiredSpeed)
{
    if (desiredSpeed < 0)
        desiredSpeed = 0;

    if (desiredSpeed > 1000)
        desiredSpeed = 1000;

    if (currentFileDetails.isMovieLoaded)
        loadedMovie.setSpeed(desiredSpeed);
}

void QVImageCore::rotateImage(int rotation)
{
    currentRotation += rotation;

    // normalize between 360 and 0
    currentRotation = (currentRotation % 360 + 360) % 360;
    QTransform transform;

    QImage transformedImage;
    if (currentFileDetails.isMovieLoaded) {
        transform.rotate(currentRotation);
        transformedImage = loadedMovie.currentImage().transformed(transform);
    } else {
        transform.rotate(rotation);
        transformedImage = loadedPixmap.toImage().transformed(transform);
    }

    loadedPixmap.convertFromImage(transformedImage);
    updateDisplayPixmap();

    currentFileDetails.loadedPixmapSize = QSize(loadedPixmap.width(), loadedPixmap.height());
    emit updateLoadedPixmapItem();
}

QImage QVImageCore::matchCurrentRotation(const QImage &imageToRotate)
{
    if (!currentRotation)
        return imageToRotate;

    QTransform transform;
    transform.rotate(currentRotation);
    return imageToRotate.transformed(transform);
}

// TODO: Remove this function---extremely inefficient
QPixmap QVImageCore::matchCurrentRotation(const QPixmap &pixmapToRotate)
{
    if (!currentRotation)
        return pixmapToRotate;

    return QPixmap::fromImage(matchCurrentRotation(pixmapToRotate.toImage()));
}

QPixmap QVImageCore::scaleExpensively(const int desiredWidth, const int desiredHeight)
{
    return scaleExpensively(QSizeF(desiredWidth, desiredHeight));
}

QPixmap QVImageCore::scaleExpensively(const QSizeF desiredSize)
{
    if (!currentFileDetails.isPixmapLoaded)
        return QPixmap();

    // When a texture limit is set (GPU path), downscaling from the capped copy is much
    // cheaper and visually identical for fit-sized targets
    const QPixmap &sourcePixmap = textureLimit > 0 ? displayPixmap : loadedPixmap;
    if (sourcePixmap.isNull())
        return QPixmap();

    QSize size = QSize(sourcePixmap.width(), sourcePixmap.height());
    size.scale(desiredSize.toSize(), Qt::KeepAspectRatio);

    // Get the current frame of the animation if this is an animation
    QPixmap relevantPixmap;
    if (!currentFileDetails.isMovieLoaded) {
        relevantPixmap = sourcePixmap;
    } else {
        relevantPixmap = loadedMovie.currentPixmap();
        relevantPixmap = matchCurrentRotation(relevantPixmap);
    }

    // If we are really close to the original size, just return the original
    if (abs(desiredSize.width() - relevantPixmap.width()) < 1
        && abs(desiredSize.height() - relevantPixmap.height()) < 1) {
        return relevantPixmap;
    }

    return relevantPixmap.scaled(size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    ;
}

void QVImageCore::settingsUpdated()
{
    auto &settingsManager = qvApp->getSettingsManager();

    // preloading distance
    // Cost is in KiB
    if (qvGetSettingInt(PreloadingDistance) == 0)
        QVImageCore::imageCache.setMaxCost(0);
    else
        QVImageCore::imageCache.setMaxCost(1024000);

    // update folder info to reflect new settings (e.g. sort order)
    updateFolderInfo();

    bool changedImagePreprocessing = false;

    // colorspaceconversion
    if (colorSpaceConversion != qvGetSettingInt(ColorSpaceConversion)) {
        colorSpaceConversion = qvGetSettingInt(ColorSpaceConversion);
        changedImagePreprocessing = true;
    }

    if (changedImagePreprocessing && currentFileDetails.isPixmapLoaded)
        loadFile(currentFileDetails.fileInfo.absoluteFilePath());
}

void QVImageCore::FileDetails::updateLoadedIndexInFolder()
{
    const QString targetPath = fileInfo.absoluteFilePath().normalized(QString::NormalizationForm_D);
    for (int i = 0; i < folderFileInfoList.length(); i++) {
        // Compare absoluteFilePath first because it's way faster, but double-check with
        // QFileInfo::operator== because it respects file system case sensitivity rules
        QString candidatePath =
                folderFileInfoList[i].absoluteFilePath.normalized(QString::NormalizationForm_D);
        if (candidatePath.compare(targetPath, Qt::CaseInsensitive) == 0
            && QFileInfo(folderFileInfoList[i].absoluteFilePath) == fileInfo) {
            loadedIndexInFolder = i;
            return;
        }
    }
    loadedIndexInFolder = -1;
}
