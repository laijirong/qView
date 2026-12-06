#ifndef QVIMAGECORE_H
#define QVIMAGECORE_H

#include <QObject>
#include <QImageReader>
#include <QPixmap>
#include <QMovie>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QTimer>
#include <QCache>
#include <QElapsedTimer>

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
#  include <QColorSpace>
#else
typedef QString QColorSpace;
#endif

class QVImageCore : public QObject
{
    Q_OBJECT

public:
    struct CompatibleFile
    {
        QString absoluteFilePath;
        QString fileName;

        // Only populated if needed for sorting
        qint64 lastModified;
        qint64 lastCreated;
        qint64 size;
        QString mimeType;
    };

    struct ErrorData
    {
        bool hasError = false;
        int errorNum = 0;
        QString errorString;
    };

    struct FileDetails
    {
        QFileInfo fileInfo;
        QList<CompatibleFile> folderFileInfoList;
        int loadedIndexInFolder = -1;
        bool isLoadRequested = false;
        bool isPixmapLoaded = false;
        bool isMovieLoaded = false;
        QSize baseImageSize;
        QSize loadedPixmapSize;
        QElapsedTimer timeSinceLoaded;
        ErrorData errorData;

        void updateLoadedIndexInFolder();
    };

    struct DirInfo
    {
        QString dirPath;
        qsizetype fileCount;
        int sortMode;
        bool sortDescending;

        bool operator!=(const DirInfo &other) const
        {
            return dirPath != other.dirPath || fileCount != other.fileCount
                    || sortMode != other.sortMode || sortDescending != other.sortDescending;
        }
    };

    struct ReadData
    {
        QImage image;
        QString absoluteFilePath;
        qint64 fileSize;
        QSize imageSize;
        QColorSpace targetColorSpace;
        ErrorData errorData;
        // True if this was decoded at a reduced preview size
        bool isPreview = false;
        // File modification time in ms since epoch; part of the cache key
        qint64 lastModified = 0;
    };

    explicit QVImageCore(QObject *parent = nullptr);

    void loadFile(const QString &fileName, bool isReloading = false);
    static ReadData readFile(const QString &fileName, const QColorSpace &targetColorSpace,
                             const QSize &previewTargetSize = QSize(), int largestDimension = 0);
    void loadPixmap(const ReadData &readData);
    void closeImage();
    QList<CompatibleFile> getCompatibleFiles(const QString &dirPath) const;
    void updateFolderInfo(QString dirPath = QString());
    void requestCaching();
    void requestCachingFile(const QString &filePath, const QColorSpace &targetColorSpace);
    QSize getPreviewTargetSize(const QString &fileName) const;
    void startFullDecode(const QString &fileName, const QColorSpace &targetColorSpace);
    void upgradePixmap(const ReadData &readData);
    void setPreloadDirection(int direction) { preloadDirection = direction; }
    void addToCache(const ReadData &readImageAndFileInfo);
    static QString getPixmapCacheKey(const QString &absoluteFilePath, const qint64 &fileSize,
                                     const qint64 &lastModified,
                                     const QColorSpace &targetColorSpace);
    QColorSpace getTargetColorSpace() const;
    QColorSpace detectDisplayColorSpace() const;
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0) && QT_VERSION < QT_VERSION_CHECK(6, 7, 2)
    static bool removeTinyDataTagsFromIccProfile(QByteArray &profile);
#endif

    void settingsUpdated();

    void jumpToNextFrame();
    void setPaused(bool desiredState);
    void setSpeed(int desiredSpeed);

    void rotateImage(int rotation);
    QImage matchCurrentRotation(const QImage &imageToRotate);
    QPixmap matchCurrentRotation(const QPixmap &pixmapToRotate);

    // Maximum texture dimension in pixels for the display pixmap; 0 disables capping
    void setTextureLimit(int limit)
    {
        if (textureLimit == limit)
            return;
        textureLimit = limit;
        updateDisplayPixmap();
        emit displayPixmapUpdated();
    }

    QPixmap scaleExpensively(const int desiredWidth, const int desiredHeight);
    QPixmap scaleExpensively(const QSizeF desiredSize);

    // returned const reference is read-only
    const QPixmap &getLoadedPixmap() const { return loadedPixmap; }
    const QPixmap &getDisplayPixmap() const { return displayPixmap; }
    const QMovie &getLoadedMovie() const { return loadedMovie; }
    const FileDetails &getCurrentFileDetails() const { return currentFileDetails; }
    int getCurrentRotation() const { return currentRotation; }

signals:
    void animatedFrameChanged(QRect rect);

    void updateLoadedPixmapItem();

    // Emitted when a background full-size decode replaces a preview pixmap
    void loadedPixmapUpgraded();

    // Emitted when the display pixmap changes because the texture limit changed
    void displayPixmapUpdated();

    void fileChanged();

protected:
    void loadEmptyPixmap();
    FileDetails getEmptyFileDetails();
    void updateDisplayPixmap();

private:
    QPixmap loadedPixmap;
    // Capped-size copy of loadedPixmap used for display; matches loadedPixmap when
    // no texture limit is set
    QPixmap displayPixmap;
    int textureLimit = 0;
    QMovie loadedMovie;

    void dispatchPendingLoad();

    FileDetails currentFileDetails;
    int currentRotation;

    QFutureWatcher<ReadData> loadFutureWatcher;
    QFutureWatcher<ReadData> fullLoadFutureWatcher;

    int colorSpaceConversion = 0;

    static QCache<QString, ReadData> imageCache;

    DirInfo lastDirInfo;
    unsigned randomSortSeed = 0;

    QStringList lastFilesPreloaded;
    QStringList preloadFilesInProgress;
    QString waitingOnPreloadFile;
    // File whose load was last requested; results for any other file are stale
    QString requestedFilePath;
    // Latest load request made while another load was in progress
    QString pendingFilePath;
    bool isPendingReload = false;
    // 1 = browsing forwards, -1 = backwards, 0 = unknown
    int preloadDirection = 0;

    int largestDimension;

    bool waitingOnLoad;
};

#endif // QVIMAGECORE_H
