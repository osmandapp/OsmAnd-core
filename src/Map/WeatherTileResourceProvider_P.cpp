#include "WeatherTileResourceProvider_P.h"
#include "WeatherTileResourceProvider.h"
#include "WeatherTileResourcesManager.h"
#include "GeoTileRasterizer.h"

#include "ignore_warnings_on_external_includes.h"
#include <QDataStream>
#include <QRegularExpression>
#include <cpl_vsi.h>
#include "restore_internal_warnings.h"

#include "Logging.h"
#include "Utilities.h"
#include "SkiaUtilities.h"
#include "GlobalMercator.h"
#include "ArchiveReader.h"
#include "FunctorQueryController.h"
#include "GeoTileEvaluator.h"
#include "MapDataProviderHelpers.h"

static const QString GFS_WEATHER_TILES_URL_PREFIX = QStringLiteral("https://osmand.net/weather/gfs/tiff/");
static const QString ECMWF_WEATHER_TILES_URL_PREFIX = QStringLiteral("https://osmand.net/weather/ecmwf/tiff/");

// During this time period geotiff data in cache don't need to be updated (6 hours)
static const int64_t GEOTIFF_RELEVANCE_PERIOD = 21600000;

// During this time period geotiff data in cache will represent an actual online data (15 min)
static const int64_t GEOTIFF_FRESHNESS_PERIOD = 900000;

// During this time period raster data in cache will represent an actual online data (5 min)
static const int64_t RASTER_FRESHNESS_PERIOD = 300000;

static const OsmAnd::WeatherSource weatherSources[] = {OsmAnd::WeatherSource::GFS, OsmAnd::WeatherSource::ECMWF};

// Keep forecast times ordered for removePreviousTilesData. The low 16 bits hold
// either a band number or the existing combination mask (band bits shifted by 8).
static int64_t rasterSpecification(int64_t dateTime, OsmAnd::BandIndex band = 0)
{
    if (dateTime > (INT64_MAX >> 16))
        return INT64_MAX;
    return (std::max<int64_t>(0, dateTime) << 16) | band;
}

OsmAnd::WeatherTileResourceProvider_P::WeatherTileResourceProvider_P(
    WeatherTileResourceProvider* const owner_,
    const QHash<BandIndex, std::shared_ptr<const GeoBandSettings>>& bandSettings_,
    const QString& localCachePath_,
    const QString& projResourcesPath_,
    const uint32_t tileSize_ /*= 256*/,
    const float densityFactor_ /*= 1.0f*/,
    const std::shared_ptr<const IWebClient>& webClient_ /*= std::shared_ptr<const IWebClient>(new WebClient())*/,
    const WeatherSource weatherSource_ /*= WeatherSource::GFS*/)
    : owner(owner_)
    , _obtainValueThreadPool(new QThreadPool())
    , _obtainCacheDataThreadPool(new QThreadPool())
    , _obtainOnlineDataThreadPool(new QThreadPool())
    , _bandSettings(bandSettings_)
    , _priority(0)
    , _obtainValuePriority(0)
    , _lastRequestedZoom(ZoomLevel::InvalidZoomLevel)
    , _requestVersion(0)
    , webClient(webClient_)
    , localCachePath(localCachePath_)
    , projResourcesPath(projResourcesPath_)
    , tileSize(tileSize_)
    , densityFactor(densityFactor_)
    , _weatherSource(weatherSource_)
{
    _requestsCount.storeRelease(0);

    // Create GDAL color configuration files to use them when rasterized wind vectors are needed
    auto windColorConfig = QStringLiteral(
        "-79.999996,0,0,0,255\n"
        "-70.0,255,0,0,255\n"
        "-69.999996,0,1,0,255\n"
        "-60.0,255,1,0,255\n"
        "-59.999996,0,2,0,255\n"
        "-50.0,255,2,0,255\n"
        "-49.999996,0,3,0,255\n"
        "-40.0,255,3,0,255\n"
        "-39.999996,0,4,0,255\n"
        "-30.0,255,4,0,255\n"
        "-29.999998,0,5,0,255\n"
        "-20.0,255,5,0,255\n"
        "-19.999998,0,6,0,255\n"
        "-10.0,255,6,0,255\n"
        "-9.999999,0,7,0,255\n"
        "-1.17549e-38,255,7,0,255\n"
        "0.0,0,8,0,255\n"
        "9.999999,255,8,0,255\n"
        "10.0,0,9,0,255\n"
        "19.999998,255,9,0,255\n"
        "20.0,0,10,0,255\n"
        "29.999998,255,10,0,255\n"
        "30.0,0,11,0,255\n"
        "39.999996,255,11,0,255\n"
        "40.0,0,12,0,255\n"
        "49.999996,255,12,0,255\n"
        "50.0,0,13,0,255\n"
        "59.999996,255,13,0,255\n"
        "60.0,0,14,0,255\n"
        "69.999996,255,14,0,255\n"
        "70.0,0,15,0,255\n"
        "79.999996,255,15,0,255\n").toLocal8Bit();

    auto colorBufferSize = windColorConfig.size();
    auto colorBuffer = new char[colorBufferSize];
    memcpy(colorBuffer, windColorConfig.constData(), colorBufferSize);
    if (const auto file = VSIFileFromMemBuffer(qPrintable(WeatherTileResourceProvider::_windColorProfile),
        reinterpret_cast<GByte*>(colorBuffer), colorBufferSize, TRUE))
    {
        VSIFCloseL(file);
    }
    else
    {
        delete[] colorBuffer;
    }

    _obtainValueThreadPool->setMaxThreadCount(1);
    _obtainCacheDataThreadPool->setMaxThreadCount(4);
    _obtainOnlineDataThreadPool->setMaxThreadCount(4);

    const QDir cacheDir(localCachePath);
    const auto legacyFiles = cacheDir.entryList({QStringLiteral("*_weather_cache_*.db"),
        QStringLiteral("weather_cache_*.db")}, QDir::Files);
    for (const auto& name : legacyFiles)
        QFile::remove(cacheDir.filePath(name));
    removePartialDownloads();

    for (const auto source : weatherSources)
        getGeoTilesDatabase(source);
}

OsmAnd::WeatherTileResourceProvider_P::~WeatherTileResourceProvider_P()
{
    MapDataProviderHelpers::deleteThreadPool(_obtainValueThreadPool);
    MapDataProviderHelpers::deleteThreadPool(_obtainCacheDataThreadPool);
    MapDataProviderHelpers::deleteThreadPool(_obtainOnlineDataThreadPool);
}

int OsmAnd::WeatherTileResourceProvider_P::getAndIncreasePriority()
{
    QWriteLocker scopedLocker(&_lock);
    
    return ++_priority;
}

int OsmAnd::WeatherTileResourceProvider_P::getAndIncreaseObtainValuePriority(const ObtainValueRequestId& requestId)
{
    QWriteLocker scopedLocker(&_lock);
    
    _obtainValuePriority++;
    _recentObtainValuePriorities[requestId] = _obtainValuePriority;
    return _obtainValuePriority;
}

const QHash<OsmAnd::BandIndex,
    std::shared_ptr<const OsmAnd::GeoBandSettings>> OsmAnd::WeatherTileResourceProvider_P::getBandSettings() const
{
    QReadLocker scopedLocker(&_lock);
    
    return _bandSettings;
}

void OsmAnd::WeatherTileResourceProvider_P::setBandSettings(
    const QHash<BandIndex, std::shared_ptr<const GeoBandSettings>>& bandSettings)
{
    {
        QWriteLocker scopedLocker(&_lock);

        _bandSettings = bandSettings;
    }
    getAndUpdateRequestVersion();
}

int OsmAnd::WeatherTileResourceProvider_P::getCurrentRequestVersion() const
{
    QWriteLocker scopedLocker(&_lock);
    
    return _requestVersion;
}

int OsmAnd::WeatherTileResourceProvider_P::getAndUpdateRequestVersion(
    const std::shared_ptr<WeatherTileResourceProvider::TileRequest>& request /*= nullptr*/)
{
    QWriteLocker scopedLocker(&_lock);
    
    if (request)
    {
        if (_lastRequestedZoom != request->zoom || _lastRequestedBands != request->bands
            || _lastRequestedLocalData != request->localData)
        {
            _lastRequestedZoom = request->zoom;
            _lastRequestedBands = request->bands;
            _lastRequestedLocalData = request->localData;
            _priority = 0;
            return ++_requestVersion;
        }
    }
    else
    {
        _priority = 0;
        return ++_requestVersion;
    }
    return _requestVersion;
}

bool OsmAnd::WeatherTileResourceProvider_P::isDownloadingTiles() const
{
    QReadLocker scopedLocker(&_lock);

    return !_currentDownloads.isEmpty();
}

bool OsmAnd::WeatherTileResourceProvider_P::isEvaluatingTiles() const
{
    QReadLocker scopedLocker(&_lock);

    return _currentEvaluatingTileIds.size() > 0;
}

bool OsmAnd::WeatherTileResourceProvider_P::isProcessingTiles() const
{
    return _requestsCount.loadAcquire() > 0;
}

QList<OsmAnd::TileId> OsmAnd::WeatherTileResourceProvider_P::getCurrentDownloadingTileIds() const
{
    QReadLocker scopedLocker(&_lock);

    return _currentDownloads.values();
}

QList<OsmAnd::TileId> OsmAnd::WeatherTileResourceProvider_P::getCurrentEvaluatingTileIds() const
{
    QReadLocker scopedLocker(&_lock);

    return _currentEvaluatingTileIds;
}

std::shared_ptr<OsmAnd::TileSqliteDatabase> OsmAnd::WeatherTileResourceProvider_P::createGeoTilesDatabase(
    WeatherSource weatherSource)
{
    auto geoDbCachePath = localCachePath
        + QDir::separator()
        + getWeatherSourcePrefix(weatherSource)
        + QStringLiteral("weather_tiffs.db");

    auto db = std::make_shared<TileSqliteDatabase>(geoDbCachePath);
    if (db->open(true))
    {
        TileSqliteDatabase::Meta meta;
        if (!db->obtainMeta(meta))
        {
            meta.setMinZoom(WeatherTileResourceProvider::getGeoTileZoom());
            meta.setMaxZoom(WeatherTileResourceProvider::getGeoTileZoom());
            meta.setTileNumbering(QStringLiteral(""));
            meta.setSpecificated(QStringLiteral("yes"));
            db->storeMeta(meta);
            db->enableTileTimeSupport();
            db->enableTileTimestampSupport();
        }
        return db;
    }
    return nullptr;
}

std::shared_ptr<OsmAnd::TileSqliteDatabase> OsmAnd::WeatherTileResourceProvider_P::createRasterTilesDatabase(
    WeatherSource source, bool create)
{
    const auto rasterDbCachePath = QDir(localCachePath).filePath(getWeatherSourcePrefix(source)
        + QStringLiteral("weather_raster.db"));
    if (!create && !QFile::exists(rasterDbCachePath))
        return nullptr;

    auto db = std::make_shared<TileSqliteDatabase>(rasterDbCachePath);
    if (db->open(true))
    {
        TileSqliteDatabase::Meta meta;
        if (!db->obtainMeta(meta))
        {
            meta.setMinZoom(WeatherTileResourceProvider::getTileZoom(WeatherLayer::Low));
            meta.setMaxZoom(WeatherTileResourceProvider::getTileZoom(WeatherLayer::High));
            meta.setTileNumbering(QStringLiteral(""));
            meta.setTileSize(tileSize);
            meta.setSpecificated(QStringLiteral("yes"));
            db->storeMeta(meta);
            db->enableTileTimeSupport();
            db->enableTileTimestampSupport();
        }
        db->setSizeLimit(256ull * 1024 * 1024);
        return db;
    }
    return nullptr;
}

void OsmAnd::WeatherTileResourceProvider_P::removePartialDownloads()
{
    const QDir cacheDir(localCachePath);
    const auto files = cacheDir.entryList({QStringLiteral("*.tiff"), QStringLiteral("*.tiff.gz")}, QDir::Files);
    const QRegularExpression tileName(QStringLiteral("^([0-9]{8}_[0-9]{4}_[0-9]+_[0-9]+_[0-9]+[.]tiff)([.]gz)?$"));
    QReadLocker locker(&_lock);
    for (const auto& name : files)
    {
        const auto match = tileName.match(name);
        if (match.hasMatch() && !_currentDownloads.contains(match.captured(1)))
            QFile::remove(cacheDir.filePath(name));
    }
}

int64_t OsmAnd::WeatherTileResourceProvider_P::obtainGeoTile(
        WeatherSource source,
        const TileId tileId,
        const ZoomLevel zoom,
        const int64_t dateTime,
        QByteArray& outData,
        bool forceDownload /*= false*/,
        bool localData /*= false*/)
{
    auto dateTimeStr = Utilities::getDateTimeString(dateTime);
    const auto& urlPrefix = source == WeatherSource::ECMWF ? ECMWF_WEATHER_TILES_URL_PREFIX : GFS_WEATHER_TILES_URL_PREFIX;
    auto geoTileUrl = urlPrefix + dateTimeStr + "/"
        + QString::number(zoom) + QStringLiteral("_")
        + QString::number(tileId.x) + QStringLiteral("_")
        + QString::number(15 - tileId.y) + QStringLiteral(".tiff.gz");

    int64_t obtainedTime = 0;

    bool withLock = false;
    
    if (forceDownload || !localData)
        withLock = preLockGeoTile(tileId, zoom);

    auto geoDb = getGeoTilesDatabase(source);
    if (geoDb && geoDb->isOpened())
    {
        int64_t timestamp = 0;
        const auto currentTime = QDateTime::currentMSecsSinceEpoch();
        const bool hasData =
            geoDb->retrieveTileData(tileId, zoom, dateTime, outData, &obtainedTime, &timestamp) && !outData.isEmpty();
        const bool isFresh = currentTime - timestamp < GEOTIFF_FRESHNESS_PERIOD;
        const bool isExpired = currentTime - obtainedTime > GEOTIFF_RELEVANCE_PERIOD;
        if (forceDownload || (!localData && !isFresh && isExpired))
        {
            if (!withLock)
            {
                lockGeoTile(tileId, zoom);
                withLock = true;
            }
            const auto fileName = dateTimeStr + QStringLiteral("_")
                + QString::number(zoom) + QStringLiteral("_")
                + QString::number(tileId.x) + QStringLiteral("_")
                + QString::number(15 - tileId.y)
                + QStringLiteral(".tiff");

            const auto filePath = QDir(localCachePath).filePath(fileName);
            const auto filePathGz = filePath + QStringLiteral(".gz");

            {
                QWriteLocker scopedLocker(&_lock);

                _currentDownloads.insert(fileName, tileId);
            }

            // Other tiles and widgets may be waiting for this GeoTIFF. Finish caching it
            // before the individual consumers handle their own cancellation.
            IWebClient::DataRequest dataRequest;
            const auto generatedTime = webClient->downloadFile(geoTileUrl, filePathGz, obtainedTime, dataRequest);
            if (generatedTime > 0)
            {
                ArchiveReader archive(filePathGz);
                bool ok = false;
                const auto archiveItems = archive.getItems(&ok, true);
                if (ok)
                {
                    ArchiveReader::Item tiffArchiveItem;
                    for (const auto& archiveItem : constOf(archiveItems))
                    {
                        if (!archiveItem.isValid() || (!archiveItem.name.endsWith(QStringLiteral(".tiff"))))
                            continue;

                        tiffArchiveItem = archiveItem;
                        break;
                    }
                    if (tiffArchiveItem.isValid() && archive.extractItemToFile(tiffArchiveItem.name, filePath, true))
                    {
                        auto tileFile = QFile(filePath);
                        if (tileFile.open(QIODevice::ReadOnly))
                        {
                            outData = tileFile.readAll();
                            tileFile.close();
                            if (!outData.isEmpty())
                            {
                                geoDb->storeTileData(tileId, zoom, dateTime, outData, generatedTime, currentTime);
                                obtainedTime = generatedTime;
                            }
                        }
                    }
                }
            }
            else if (hasData)
                geoDb->updateTileTimestamp(tileId, zoom, dateTime, currentTime);

            QFile::remove(filePathGz);
            QFile::remove(filePath);

            {
                QWriteLocker scopedLocker(&_lock);

                _currentDownloads.remove(fileName);
            }
        }
    }

    if (withLock)
        unlockGeoTile(tileId, zoom);
    
    return outData.isEmpty() ? -1 : obtainedTime;
}

bool OsmAnd::WeatherTileResourceProvider_P::preLockGeoTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_geoTilesInProcessMutex);

    bool lock = true;

    while(_geoTilesInProcess[zoom].contains(tileId))
    {
        lock = false;
        _waitUntilAnyGeoTileIsProcessed.wait(&_geoTilesInProcessMutex);
    }

    if (lock)
        _geoTilesInProcess[zoom].insert(tileId);

    return lock;
}

void OsmAnd::WeatherTileResourceProvider_P::lockGeoTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_geoTilesInProcessMutex);

    while(_geoTilesInProcess[zoom].contains(tileId))
        _waitUntilAnyGeoTileIsProcessed.wait(&_geoTilesInProcessMutex);

    _geoTilesInProcess[zoom].insert(tileId);
}

void OsmAnd::WeatherTileResourceProvider_P::unlockGeoTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_geoTilesInProcessMutex);

    _geoTilesInProcess[zoom].remove(tileId);

    _waitUntilAnyGeoTileIsProcessed.wakeAll();
}

void OsmAnd::WeatherTileResourceProvider_P::lockContourTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_contourTilesInProcessMutex);

    while(_contourTilesInProcess[zoom].contains(tileId))
        _waitUntilAnyContourTileIsProcessed.wait(&_contourTilesInProcessMutex);

    _contourTilesInProcess[zoom].insert(tileId);
}

void OsmAnd::WeatherTileResourceProvider_P::unlockContourTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_contourTilesInProcessMutex);

    _contourTilesInProcess[zoom].remove(tileId);

    _waitUntilAnyContourTileIsProcessed.wakeAll();
}

bool OsmAnd::WeatherTileResourceProvider_P::getCachedValues(
    const PointI point31, const ZoomLevel zoom, const QString& dateTimeStr, QList<double>& values)
{
    QReadLocker scopedLocker(&_cachedValuesLock);

    if (_cachedValuesPoint31 == point31 && _cachedValuesZoom == zoom && _cachedValuesDateTimeStr == dateTimeStr)
    {
        values = _cachedValues;
        return true;
    }
    return false;
}

void OsmAnd::WeatherTileResourceProvider_P::setCachedValues(
    const PointI point31, const ZoomLevel zoom, const QString& dateTimeStr, const QList<double>& values)
{
    QWriteLocker scopedLocker(&_cachedValuesLock);

    _cachedValuesPoint31 = point31;
    _cachedValuesZoom = zoom;
    _cachedValuesDateTimeStr = dateTimeStr;
    _cachedValues = values;
}

void OsmAnd::WeatherTileResourceProvider_P::clearCachedValues()
{
    QWriteLocker scopedLocker(&_cachedValuesLock);
    
    _cachedValuesPoint31 = PointI();
    _cachedValuesZoom = InvalidZoomLevel;
    _cachedValuesDateTimeStr.clear();
    _cachedValues.clear();
}

void OsmAnd::WeatherTileResourceProvider_P::obtainValue(
    const WeatherTileResourceProvider::ValueRequest& request,
    const WeatherTileResourceProvider::ObtainValueAsyncCallback callback,
    const bool collectMetric /*= false*/)
{
    const auto requestClone = request.clone();
    ObtainValueTask *task = new ObtainValueTask(shared_from_this(), requestClone, callback, collectMetric);
    task->run();
    delete task;
}

void OsmAnd::WeatherTileResourceProvider_P::obtainValueAsync(
    const WeatherTileResourceProvider::ValueRequest& request,
    const WeatherTileResourceProvider::ObtainValueAsyncCallback callback,
    const bool collectMetric /*= false*/)
{
    const auto requestClone = request.clone();
    const ObtainValueRequestId requestId = request.clientId + "_" + QString::number(request.band);
    const auto priority = getAndIncreaseObtainValuePriority(requestId);
    ObtainValueTask *task = new ObtainValueTask(shared_from_this(), requestClone, callback, collectMetric);
    task->setAutoDelete(true);
    task->setPriority(priority);
    _obtainValueThreadPool->start(task, priority);
}

void OsmAnd::WeatherTileResourceProvider_P::obtainData(
    const WeatherTileResourceProvider::TileRequest& request,
    const WeatherTileResourceProvider::ObtainTileDataAsyncCallback callback,
    const bool collectMetric /*= false*/)
{
    const auto requestClone = request.clone();
    if (requestClone->weatherType == WeatherType::Raster)
        requestClone->version = getAndUpdateRequestVersion(requestClone);

    ObtainTileTask *task = new ObtainTileTask(shared_from_this(), requestClone, callback, collectMetric);
    task->run();
    delete task;
}

void OsmAnd::WeatherTileResourceProvider_P::obtainDataAsync(
    const WeatherTileResourceProvider::TileRequest& request,
    const WeatherTileResourceProvider::ObtainTileDataAsyncCallback callback,
    const bool collectMetric /*= false*/)
{
    const auto requestClone = request.clone();
    if (requestClone->weatherType == WeatherType::Raster)
        requestClone->version = getAndUpdateRequestVersion(requestClone);

    ObtainTileTask *task = new ObtainTileTask(shared_from_this(), requestClone, callback, collectMetric);
    task->setAutoDelete(true);
    if (requestClone->cacheOnly)
        _obtainCacheDataThreadPool->start(task);
    else
        _obtainOnlineDataThreadPool->start(task, getAndIncreasePriority());
}

void OsmAnd::WeatherTileResourceProvider_P::downloadGeoTiles(
    const WeatherTileResourceProvider::DownloadGeoTileRequest& request,
    const WeatherTileResourceProvider::DownloadGeoTilesAsyncCallback callback,
    const bool collectMetric /*= false*/)
{
    const auto requestClone = request.clone();
    DownloadGeoTileTask *task = new DownloadGeoTileTask(shared_from_this(), requestClone, callback, collectMetric);
    task->run();
    delete task;
}

void OsmAnd::WeatherTileResourceProvider_P::downloadGeoTilesAsync(
    const WeatherTileResourceProvider::DownloadGeoTileRequest& request,
    const WeatherTileResourceProvider::DownloadGeoTilesAsyncCallback callback,
    const bool collectMetric /*= false*/)
{
    const auto requestClone = request.clone();
    DownloadGeoTileTask *task = new DownloadGeoTileTask(shared_from_this(), requestClone, callback, collectMetric);
    task->setAutoDelete(true);
    QThreadPool::globalInstance()->start(task, -1);
}

std::shared_ptr<OsmAnd::TileSqliteDatabase> OsmAnd::WeatherTileResourceProvider_P::getGeoTilesDatabase(WeatherSource source)
{
    {
        QReadLocker locker(&_dbLock);
        if (const auto db = _geoTilesDbMap.value(source))
            return db;
    }
    QWriteLocker locker(&_dbLock);
    auto& db = _geoTilesDbMap[source];
    if (!db)
        db = createGeoTilesDatabase(source);
    return db;
}

std::shared_ptr<OsmAnd::TileSqliteDatabase> OsmAnd::WeatherTileResourceProvider_P::getRasterTilesDatabase(
    WeatherSource source, bool create)
{
    {
        QReadLocker locker(&_dbLock);
        if (const auto db = _rasterTilesDbMap.value(source))
            return db;
    }
    QWriteLocker locker(&_dbLock);
    auto& db = _rasterTilesDbMap[source];
    if (!db)
        db = createRasterTilesDatabase(source, create);
    return db;
}

bool OsmAnd::WeatherTileResourceProvider_P::isEmpty()
{
    for (const auto source : weatherSources)
    {
        const auto geoDb = getGeoTilesDatabase(source);
        const auto rasterDb = getRasterTilesDatabase(source, false);
        if (!geoDb || !geoDb->isEmpty() || (rasterDb && !rasterDb->isEmpty()))
            return false;
    }
    return true;
}

bool OsmAnd::WeatherTileResourceProvider_P::importTileData(const QString& dbFilePath)
{
    auto geoDb = getGeoTilesDatabase(getStorageWeatherSource());
    if (geoDb)
    {
        const auto specName = QStringLiteral("forecastdate");
        if (!geoDb->updateTileDataFrom(dbFilePath, &specName))
            return false;
    }
    return true;
}

uint64_t OsmAnd::WeatherTileResourceProvider_P::calculateTilesSize(
    const QList<TileId>& tileIds,
    const QList<TileId>& excludeTileIds,
    const ZoomLevel zoom,
    const int64_t dateTime)
{
    uint64_t size = 0;
    calculateOrRemoveTiles(tileIds, excludeTileIds, zoom, dateTime, &size);
    return size;
}

bool OsmAnd::WeatherTileResourceProvider_P::removeTileDataBefore(const int64_t dateTime)
{
    removePartialDownloads();
    // A future cutoff applies only to the selected source.
    const auto selected = getStorageWeatherSource();
    const auto now = QDateTime::currentMSecsSinceEpoch();
    bool res = true;
    for (const auto source : weatherSources)
    {
        const auto geoDb = getGeoTilesDatabase(source);
        const auto rasterDb = getRasterTilesDatabase(source, false);
        const auto cutoff = source == selected ? dateTime : std::min<int64_t>(dateTime, now);
        res &= geoDb && geoDb->removePreviousTilesData(cutoff);
        if (rasterDb)
            res &= rasterDb->removePreviousTilesData(rasterSpecification(cutoff));
    }
    return res;
}

bool OsmAnd::WeatherTileResourceProvider_P::removeTileData(
    const QList<TileId>& tileIds,
    const QList<TileId>& excludeTileIds,
    const ZoomLevel zoom,
    const int64_t dateTime)
{
    return calculateOrRemoveTiles(tileIds, excludeTileIds, zoom, dateTime, nullptr);
}

bool OsmAnd::WeatherTileResourceProvider_P::calculateOrRemoveTiles(
    const QList<TileId>& tileIds,
    const QList<TileId>& excludeTileIds,
    ZoomLevel zoom,
    int64_t dateTime,
    uint64_t* size)
{
    const auto source = getStorageWeatherSource();
    const auto geoDb = getGeoTilesDatabase(source);
    const auto rasterDb = getRasterTilesDatabase(source, false);
    const auto highZoom = WeatherTileResourceProvider::getTileZoom(WeatherLayer::High);
    bool res = true;
    for (const auto& db : {geoDb, rasterDb})
    {
        if (!db)
            continue;

        QList<int64_t> specifications;
        if (db == geoDb || dateTime == 0)
            specifications << dateTime; // Zero matches every forecast and layer.
        else
        {
            for (BandIndex band = 1; band <= static_cast<BandIndex>(WeatherBand::WindSouthToNorth); ++band)
                specifications << rasterSpecification(dateTime, band);
            // Combinations contain any subset of Cloud through Precipitation, including wind alone.
            const auto firstBit = 1u << static_cast<BandIndex>(WeatherBand::Cloud);
            const auto lastBit = 1u << static_cast<BandIndex>(WeatherBand::Precipitation);
            for (BandIndex mask = 0; mask < 2 * lastBit; mask += firstBit)
                specifications << rasterSpecification(dateTime, mask << 8);
        }

        QList<ZoomLevel> levels{zoom};
        if (db == rasterDb && highZoom > zoom)
            levels << highZoom;
        bool removed = false;
        for (const auto level : constOf(levels))
        {
            if (level < db->getMinZoom() || level > db->getMaxZoom())
                continue;

            // A high-zoom raster can be cached without its low-zoom parent.
            QList<TileId> ids;
            if (!db->getTileIds(ids, level))
                return false;
            QList<TileId> matches;
            for (const auto& id : constOf(ids))
            {
                const auto parent = Utilities::getTileIdOverscaledByZoomShift(id, level - zoom);
                if ((tileIds.isEmpty() || tileIds.contains(parent)) && !excludeTileIds.contains(parent))
                    matches.append(id);
            }
            if (matches.isEmpty())
                continue;

            for (const auto spec : constOf(specifications))
            {
                if (size)
                {
                    uint64_t bytes = 0;
                    res &= db->getTilesSize(matches, bytes, level, spec);
                    *size += bytes;
                }
                else
                {
                    res &= db->removeTilesData(matches, level, spec);
                    removed = true;
                }
            }
        }
        if (removed)
            res &= db->compact();
    }
    return res;
}

bool OsmAnd::WeatherTileResourceProvider_P::closeProvider()
{
    QWriteLocker locker(&_dbLock);
    for (const auto& db : constOf(_geoTilesDbMap))
        if (db)
            db->close();
    for (const auto& db : constOf(_rasterTilesDbMap))
        if (db)
            db->close();
    return true;
}

OsmAnd::WeatherTileResourceProvider_P::ObtainValueTask::ObtainValueTask(
    const std::shared_ptr<WeatherTileResourceProvider_P>& provider,
    const std::shared_ptr<WeatherTileResourceProvider::ValueRequest> request_,
    const WeatherTileResourceProvider::ObtainValueAsyncCallback callback_,
    const bool collectMetric_ /*= false*/)
    : _provider(provider)
    , request(request_)
    , callback(callback_)
    , collectMetric(collectMetric_)
{
}

OsmAnd::WeatherTileResourceProvider_P::ObtainValueTask::~ObtainValueTask()
{
}

void OsmAnd::WeatherTileResourceProvider_P::ObtainValueTask::run()
{
    const auto provider = _provider.lock();
    if (!provider)
        return;

    const auto& clientId = request->clientId;
    const auto dateTime = request->dateTime;
    const auto& dateTimeStr = Utilities::getDateTimeString(dateTime);
    PointI point31 = request->point31;
    ZoomLevel zoom = request->zoom;
    const auto band = request->band;
    bool localData = request->localData;
    bool abortIfNotRecent = request->abortIfNotRecent;

    QList<double> values;
    if (request->queryController && request->queryController->isAborted())
    {
        callback(false, values, nullptr);
        return;
    }
    if (provider->getCachedValues(point31, zoom, dateTimeStr, values))
    {
        callback(true, values, nullptr);
        return;
    }

    // Abort task without callback if band priority is outdated
    if (abortIfNotRecent && _priority.isSet())
    {
        QReadLocker scopedLocker(&provider->_lock);

        const ObtainValueRequestId requestId = clientId + "_" + QString::number(band);
        const auto& recentPriorities = provider->_recentObtainValuePriorities;
        const auto citRecentPriority = recentPriorities.find(requestId);
        const auto priority = *_priority;
        if (citRecentPriority != recentPriorities.cend() && citRecentPriority.value() != priority)
            return;
    }

    const auto geoTileZoom = WeatherTileResourceProvider::getGeoTileZoom();
    const auto latLon = Utilities::convert31ToLatLon(point31);
    const auto geoTileId = TileId::fromXY(
        Utilities::getTileNumberX(geoTileZoom, latLon.longitude),
        Utilities::getTileNumberY(geoTileZoom, latLon.latitude)
    );

    QByteArray geoTileData;
    if (provider->obtainGeoTile(provider->getStorageWeatherSource(),
        geoTileId, geoTileZoom, dateTime, geoTileData, false, localData) > 0
        && (!request->queryController || !request->queryController->isAborted()))
    {
        GeoTileEvaluator *evaluator = new GeoTileEvaluator(
            geoTileId,
            geoTileData,
            zoom,
            provider->projResourcesPath
        );

        {
            QWriteLocker scopedLocker(&provider->_lock);

            provider->_currentEvaluatingTileIds << geoTileId;
        }

        if (evaluator->evaluate(latLon, values))
        {
            provider->setCachedValues(point31, zoom, dateTimeStr, values);
            callback(true, values, nullptr);
        }
        else
        {
            callback(false, QList<double>(), nullptr);
        }
        delete evaluator;

        {
            QWriteLocker scopedLocker(&provider->_lock);

            provider->_currentEvaluatingTileIds.removeOne(geoTileId);
        }
    }
    else
    {
        callback(false, QList<double>(), nullptr);
    }
}

void OsmAnd::WeatherTileResourceProvider_P::ObtainValueTask::setPriority(int priority)
{
    _priority = priority;
}

OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::ObtainTileTask(
    const std::shared_ptr<WeatherTileResourceProvider_P>& provider,
    const std::shared_ptr<WeatherTileResourceProvider::TileRequest> request_,
    const WeatherTileResourceProvider::ObtainTileDataAsyncCallback callback_,
    const bool collectMetric_ /*= false*/)
    : _provider(provider)
    , request(request_)
    , callback(callback_)
    , collectMetric(collectMetric_)
{
}

OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::~ObtainTileTask()
{
}

sk_sp<const SkImage> OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::createTileImage(
    const QHash<BandIndex, sk_sp<const SkImage>>& bandImages,
    const QList<BandIndex>& bands,
    const QHash<BandIndex, std::shared_ptr<const GeoBandSettings>>& bandSettings,
    const bool withWindAnimation)
{
    if (bandImages.empty() || bands.empty())
        return nullptr;

    QList<sk_sp<const SkImage>> topImages;
    QList<sk_sp<const SkImage>> bottomImages;
    QList<float> alphas;
    for (auto band : bands)
    {
        const auto citImage = bandImages.constFind(band);
        if (citImage != bandImages.cend())
        {
            if (band != static_cast<BandIndex>(WeatherBand::WindWestToEast)
                && band != static_cast<BandIndex>(WeatherBand::WindSouthToNorth))
            {
                const auto citSettings = bandSettings.constFind(band);
                if (citSettings == bandSettings.cend() || !*citSettings)
                {
                    LogPrintf(LogSeverityLevel::Error,
                        "Failed to create tile image of weather tile. Band %d has no settings.", band);
                    return nullptr;
                }
                topImages << *citImage;
                alphas << (*citSettings)->opacity;
            }
            else
                bottomImages << *citImage;
        }
        else
        {
            LogPrintf(LogSeverityLevel::Error,
                "Failed to create tile image of weather tile. Band %d is not rasterized.", band);
            if (band == static_cast<BandIndex>(WeatherBand::WindWestToEast)
                || band == static_cast<BandIndex>(WeatherBand::WindSouthToNorth))
            {
                return nullptr;
            }
        }
    }

    const auto top = SkiaUtilities::mergeImages(topImages, alphas);

    const auto result = bottomImages.size() == 2
        ? SkiaUtilities::stackImages(top, bottomImages[0], bottomImages[1],  // add wind vector data
            // opaque alpha works the same way but turns wind animation on in shader
            withWindAnimation ? SkAlphaType::kOpaque_SkAlphaType : SkAlphaType::kPremul_SkAlphaType)
        : SkiaUtilities::cropImage(top, 5); // remove overlap from tile data

    return result;
}

void OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::run()
{
    switch (request->weatherType)
    {
        case WeatherType::Raster:
            obtainRasterTile();
            break;
        case WeatherType::Contour:
            obtainContourTile();
            break;
        default:
            break;
    }
}

sk_sp<const SkImage> OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::obtainRasterImage(
    int64_t dateTime, bool withWindVectors, bool& success)
{
    success = false;
    const auto provider = _provider.lock();
    if (!provider)
        return nullptr;

    TileId tileId = request->tileId;
    ZoomLevel zoom = request->zoom;
    auto bands = request->bands;

    bool withWindAnimation = false;
    if (bands.contains(static_cast<BandIndex>(WeatherBand::WindAnimation)))
    {
        bands.removeOne(static_cast<BandIndex>(WeatherBand::WindAnimation));
        withWindAnimation = withWindVectors;
    }

    bool cacheOnly = request->cacheOnly;
    bool localData = request->localData || cacheOnly;

    if (request->version != provider->getCurrentRequestVersion() && !request->ignoreVersion)
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Stop creating tile image of weather tile %dx%dx%d. Version changed %d:%d",
            tileId.x, tileId.y, zoom, request->version, provider->getCurrentRequestVersion());

        return nullptr;
    }
    if (request->queryController && request->queryController->isAborted())
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Stop creating tile image of weather tile %dx%dx%d.", tileId.x, tileId.y, zoom);

        return nullptr;
    }

    ZoomLevel geoTileZoom = WeatherTileResourceProvider::getGeoTileZoom();
    TileId geoTileId;
    if (zoom < geoTileZoom)
    {
        // Underzoom for geo tiles currently not supported
        LogPrintf(LogSeverityLevel::Error,
            "Failed to resolve geoTileId for weather tile %dx%dx%d. Geo tile zoom (%d) > tile zoom (%d).",
            tileId.x, tileId.y, zoom, geoTileZoom, zoom);
        return nullptr;
    }
    else if (zoom > geoTileZoom)
        geoTileId = Utilities::getTileIdOverscaledByZoomShift(tileId, zoom - geoTileZoom);
    else
        geoTileId = tileId;

    const auto bandSettings = provider->getBandSettings();
    BandIndex combination = 0;
    QByteArray styleKey;
    if (withWindVectors)
    {
        // Keep one row per forecast and mask. Tag its pixels with the exact draw order
        // and opacities used to compose them, even if settings change during the write.
        styleKey = QByteArrayLiteral("opacity-v1");
        QDataStream style(&styleKey, QIODevice::Append);
        style.setFloatingPointPrecision(QDataStream::SinglePrecision);
        for (auto band : bands)
        {
            const auto settings = bandSettings.value(band);
            if (!settings)
                return nullptr;
            combination |= 1u << (band + 8);
            style << band << settings->opacity;
        }
        bands.append(static_cast<BandIndex>(WeatherBand::WindWestToEast));
        bands.append(static_cast<BandIndex>(WeatherBand::WindSouthToNorth));
    }

    QList<BandIndex> missingBands;
    QHash<BandIndex, sk_sp<const SkImage>> images;
    int64_t minTimeOfRaster = INT64_MAX;
    int64_t minTimestampOfRaster = INT64_MAX;
    const auto currentTime = QDateTime::currentMSecsSinceEpoch();

    const auto source = provider->getStorageWeatherSource();
    const auto db = provider->getRasterTilesDatabase(source);
    const auto geoDb = provider->getGeoTilesDatabase(source);
    int64_t cachedGeoTime = 0;
    if (geoDb)
        geoDb->obtainTileTime(geoTileId, geoTileZoom, cachedGeoTime, dateTime);

    const auto combinationSpec = rasterSpecification(dateTime, combination);
    if (withWindVectors && db)
    {
        QByteArray data;
        int64_t rasterTime = 0;
        int64_t rasterTimestamp = 0;
        if (db->retrieveTileData(tileId, zoom, combinationSpec, data, &rasterTime, &rasterTimestamp)
            && rasterTime >= cachedGeoTime && data.endsWith(styleKey))
        {
            data.chop(styleKey.size());
            bool isFreshRaster = currentTime - rasterTimestamp < RASTER_FRESHNESS_PERIOD;
            const auto image = SkiaUtilities::createImageFromRawData(data,
                withWindAnimation ? SkAlphaType::kOpaque_SkAlphaType : SkAlphaType::kPremul_SkAlphaType);
            if (image && (localData || isFreshRaster))
            {
                success = isFreshRaster;
                return image;
            }
        }
    }

    for (auto band : bands)
    {
        QByteArray data;
        int64_t rasterTime = 0;
        int64_t rasterTimestamp = 0;
        if (db && db->retrieveTileData(tileId, zoom, rasterSpecification(dateTime, band), data, &rasterTime, &rasterTimestamp)
            && !data.isEmpty() && rasterTime >= cachedGeoTime)
        {
            if (const auto image = SkiaUtilities::createImageFromData(data))
            {
                minTimeOfRaster = std::min(minTimeOfRaster, rasterTime);
                minTimestampOfRaster = std::min(minTimestampOfRaster, rasterTimestamp);
                images.insert(band, image);
                continue;
            }
        }
        missingBands << band;
    }

    bool isFreshRaster = currentTime - minTimestampOfRaster < RASTER_FRESHNESS_PERIOD;

    if (!images.empty() && missingBands.empty() && (localData || isFreshRaster))
    {
        auto image = createTileImage(images, bands, bandSettings, withWindAnimation);

        if (image && withWindVectors)
        {
            auto data = SkiaUtilities::getRawDataFromImage(image);
            if (!data.isEmpty() && !db->storeTileData(tileId, zoom, combinationSpec,
                data.append(styleKey), minTimeOfRaster, currentTime))
            {
                LogPrintf(LogSeverityLevel::Error,
                    "Failed to store tile image of combined weather tile %dx%dx%d for time %lld",
                    tileId.x, tileId.y, zoom, dateTime);
            }
        }

        if (image)
        {
            success = isFreshRaster; // without "success" to initiate second reqiuest for a fresh data
            return image;
        }
        else
        {
            LogPrintf(LogSeverityLevel::Error,
                "Failed to create tile image of weather tile %dx%dx%d", tileId.x, tileId.y, zoom);
            return nullptr;
        }
    }

    QByteArray geoTileData;

    const auto geoTileTime = provider->obtainGeoTile(source, geoTileId, geoTileZoom, dateTime, geoTileData, false, localData);
    if (request->queryController && request->queryController->isAborted())
        return nullptr;
    if (geoTileTime <= 0)
    {
        if (!cacheOnly)
        {
            LogPrintf(LogSeverityLevel::Error,
                "GeoTile %dx%dx%d is empty", geoTileId.x, geoTileId.y, geoTileZoom);
        }
        success = cacheOnly; // without "success" to initiate second reqiuest for a fresh data
        return nullptr;
    }

    if (!images.empty() && missingBands.empty() && minTimeOfRaster >= geoTileTime)
    {
        // Refresh timestamp in raster cache
        for (auto band : bands)
            db->updateTileTimestamp(tileId, zoom, rasterSpecification(dateTime, band), currentTime);
        if (withWindVectors)
            db->updateTileTimestamp(tileId, zoom, combinationSpec, currentTime);

        auto image = createTileImage(images, bands, bandSettings, withWindAnimation);
        if (image)
        {
            success = true;
            return image;
        }
        else
        {
            LogPrintf(LogSeverityLevel::Error,
                "Failed to create tile image of weather tile %dx%dx%d", tileId.x, tileId.y, zoom);
            return nullptr;
        }
    }

    GeoTileRasterizer *rasterizer = new GeoTileRasterizer(
        geoTileData,
        request->tileId,
        request->zoom,
        missingBands,
        bandSettings,
        provider->tileSize,
        provider->densityFactor,
        provider->projResourcesPath
    );

    QHash<BandIndex, QByteArray> encImgData;
    const auto rasterizeQueryController = std::make_shared<FunctorQueryController>(
        [this, provider]
        (const FunctorQueryController* const queryController) -> bool
        {
            return request->version != provider->getCurrentRequestVersion()
            || (request->queryController && request->queryController->isAborted());
        });
    const auto rasterizedImages = rasterizer->rasterize(encImgData, nullptr, rasterizeQueryController);
    delete rasterizer;

    auto itBandImageData = iteratorOf(encImgData);
    while (itBandImageData.hasNext())
    {
        const auto& bandImageDataEntry = itBandImageData.next();
        const auto& band = bandImageDataEntry.key();
        const auto& data = bandImageDataEntry.value();
        if (db && !db->storeTileData(tileId, zoom, rasterSpecification(dateTime, band), data, geoTileTime, currentTime))
        {
            LogPrintf(LogSeverityLevel::Error,
                "Failed to store tile image of rasterized weather tile %dx%dx%d for time %lld",
                tileId.x, tileId.y, zoom, dateTime);
        }
    }

    if (request->queryController && request->queryController->isAborted())
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Stop requesting tile image of weather tile %dx%dx%d.", tileId.x, tileId.y, zoom);

        return nullptr;
    }

    if (request->version != provider->getCurrentRequestVersion())
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Cancel rasterization tile image of weather tile %dx%dx%d. Version changed %d:%d",
            tileId.x, tileId.y, zoom, request->version, provider->getCurrentRequestVersion());

        return nullptr;
    }
    if (rasterizedImages.empty())
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed rasterize weather tile %dx%dx%d", tileId.x, tileId.y, zoom);
    }
    images.insert(rasterizedImages);
    if (!images.empty())
    {
        auto image = createTileImage(images, bands, bandSettings, withWindAnimation);
        if (image)
            return image; // without "success" to initiate second reqiuest for a fresh data
        else
        {
            LogPrintf(LogSeverityLevel::Error,
                "Failed to create tile image of rasterized weather tile %dx%dx%d", tileId.x, tileId.y, zoom);
            return nullptr;
        }
    }
    else
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed to create tile image of non rasterized weather tile %dx%dx%d", tileId.x, tileId.y, zoom);
        return nullptr;
    }
}

void OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::obtainRasterTile()
{
    const auto provider = _provider.lock();
    if (!provider)
        return;
    provider->_requestsCount.fetchAndAddOrdered(1);
    auto dateTime = std::min(request->dateTimeFirst, request->dateTimeLast);
    auto dateTimeLast = std::max(request->dateTimeFirst, request->dateTimeLast);
    auto timeGap = request->dateTimeStep;
    timeGap = timeGap > 0 ? timeGap : 1;
    TileId tileId = request->tileId;
    ZoomLevel zoom = request->zoom;
    bool cacheOnly = request->cacheOnly;
    QMap<int64_t, sk_sp<const SkImage>> images;
    bool success;
    bool withWindVectors = dateTime + timeGap <= dateTimeLast;
    while (dateTime <= dateTimeLast)
    {
        auto image = obtainRasterImage(dateTime, withWindVectors, success);
        if (image)
        {
            images.insert(dateTime, image);
            if (cacheOnly && !success)
                zoom = InvalidZoomLevel; // indicate, that recent data should be requested
        }
        else if (!success)
        {
            callback(false, nullptr, nullptr);
            provider->_requestsCount.fetchAndSubOrdered(1);
            return;
        }
        else if (cacheOnly)
        {
            /* Don't provide incomplete set of images from cache
            zoom = InvalidZoomLevel; // indicate, that recent data should be requested
            auto emptyImage = SkiaUtilities::getEmptyImage(provider->tileSize, provider->tileSize);
            if (emptyImage)
                images.insert(dateTime, emptyImage);
            */
            callback(true, nullptr, nullptr);
            provider->_requestsCount.fetchAndSubOrdered(1);
            return;
        }
        dateTime += timeGap;
    }
    if (images.size() > 0)
    {
        auto data = std::make_shared<OsmAnd::WeatherTileResourceProvider::Data>(
            tileId,
            zoom,
            AlphaChannelPresence::Present,
            provider->densityFactor,
            images
        );
        callback(true, data, nullptr);
    }
    else
        callback(false, nullptr, nullptr);
    provider->_requestsCount.fetchAndSubOrdered(1);
}

void OsmAnd::WeatherTileResourceProvider_P::ObtainTileTask::obtainContourTile()
{
    const auto provider = _provider.lock();
    if (!provider)
        return;

    const auto source = provider->getStorageWeatherSource();
    const auto dateTime = AlignDateTime(request->dateTimeFirst, source);
    TileId tileId = request->tileId;
    ZoomLevel zoom = request->zoom;
    auto bands = request->bands;
    bool cacheOnly = request->cacheOnly;
    bool localData = request->localData || cacheOnly;

    if (bands.contains(static_cast<BandIndex>(WeatherBand::WindAnimation)))
        bands.removeOne(static_cast<BandIndex>(WeatherBand::WindAnimation));

    if (request->queryController && request->queryController->isAborted())
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Stop creating weather contour tile %dx%dx%d.", tileId.x, tileId.y, zoom);

        callback(false, nullptr, nullptr);
        return;
    }
    
    if (!localData)
        provider->lockContourTile(tileId, zoom);

    QHash<BandIndex, QList<std::shared_ptr<GeoContour>>> contourMap;
                
    ZoomLevel geoTileZoom = WeatherTileResourceProvider::getGeoTileZoom();
    QByteArray geoTileData;
    TileId geoTileId;
    if (zoom < geoTileZoom)
    {
        if (!localData)
            provider->unlockContourTile(tileId, zoom);

        // Underzoom for geo tiles currently not supported
        LogPrintf(LogSeverityLevel::Error,
            "Failed to resolve geoTileId for weather contour tile %dx%dx%d. Geo tile zoom (%d) > tile zoom (%d).",
            tileId.x, tileId.y, zoom, geoTileZoom, zoom);
        callback(true, nullptr, nullptr);
        return;
    }
    else if (zoom > geoTileZoom)
    {
        geoTileId = Utilities::getTileIdOverscaledByZoomShift(tileId, zoom - geoTileZoom);
    }
    else
    {
        geoTileId = tileId;
    }
    if (provider->obtainGeoTile(source, geoTileId, geoTileZoom, dateTime, geoTileData, false, localData) <= 0)
    {
        if (!localData)
            provider->unlockContourTile(tileId, zoom);

        if (!cacheOnly)
        {
            LogPrintf(LogSeverityLevel::Error,
                "GeoTile %dx%dx%d is empty", geoTileId.x, geoTileId.y, geoTileZoom);
        }
        callback(cacheOnly, nullptr, nullptr);
        return;
    }
    if (request->queryController && request->queryController->isAborted())
    {
        if (!localData)
            provider->unlockContourTile(tileId, zoom);

        LogPrintf(LogSeverityLevel::Debug,
            "Stop creating weather contour tile %dx%dx%d.", tileId.x, tileId.y, zoom);

        callback(false, nullptr, nullptr);
        return;
    }
    
    GeoTileRasterizer *rasterizer = new GeoTileRasterizer(
        geoTileData,
        request->tileId,
        request->zoom,
        bands,
        provider->getBandSettings(),
        provider->tileSize,
        provider->densityFactor,
        provider->projResourcesPath
    );
    
    const auto rasterizeQueryController = std::make_shared<FunctorQueryController>(
        [this]
        (const FunctorQueryController* const queryController) -> bool
        {
            return request->queryController && request->queryController->isAborted();
        });
    const auto isEvaluated = rasterizer->evaluateContours(contourMap, nullptr, rasterizeQueryController);
    delete rasterizer;

    if (!localData)
        provider->unlockContourTile(tileId, zoom);

    if (request->queryController && request->queryController->isAborted())
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Stop creating weather contour tile %dx%dx%d.", tileId.x, tileId.y, zoom);

        callback(false, nullptr, nullptr);
        return;
    }

    if (!isEvaluated)
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Failed to evaluate weather contour tile %dx%dx%d.", tileId.x, tileId.y, zoom);

        callback(true, nullptr, nullptr);
        return;
    }

    if (contourMap.empty())
    {
        LogPrintf(LogSeverityLevel::Debug,
            "Failed to create weather contour tile %dx%dx%d", tileId.x, tileId.y, zoom);
        callback(true, nullptr, nullptr);
        return;
    }

    auto data = std::make_shared<OsmAnd::WeatherTileResourceProvider::Data>(
        tileId,
        cacheOnly ? InvalidZoomLevel : zoom,
        AlphaChannelPresence::Present,
        provider->densityFactor,
        nullptr,
        contourMap
    );
    callback(true, data, nullptr);
}

OsmAnd::WeatherTileResourceProvider_P::DownloadGeoTileTask::DownloadGeoTileTask(
    const std::shared_ptr<WeatherTileResourceProvider_P>& provider,
    const std::shared_ptr<WeatherTileResourceProvider::DownloadGeoTileRequest> request_,
    const WeatherTileResourceProvider::DownloadGeoTilesAsyncCallback callback_,
    const bool collectMetric_ /*= false*/)
    : _provider(provider)
    , request(request_)
    , callback(callback_)
    , collectMetric(collectMetric_)
{
}

OsmAnd::WeatherTileResourceProvider_P::DownloadGeoTileTask::~DownloadGeoTileTask()
{
}

void OsmAnd::WeatherTileResourceProvider_P::DownloadGeoTileTask::run()
{
    const auto provider = _provider.lock();
    if (!provider)
        return;

    const auto dateTime = request->dateTime;
    LatLon topLeft = request->topLeft;
    LatLon bottomRight = request->bottomRight;
    bool localData = request->localData;
    auto dateTimeStr = Utilities::getDateTimeString(dateTime);

    if (request->queryController && request->queryController->isAborted())
    {
        LogPrintf(LogSeverityLevel::Debug,
                  "Stop downloading weather tiles area %f, %f / %f, %f for %s",
                  topLeft.latitude, topLeft.longitude, bottomRight.latitude, bottomRight.longitude,
                  qPrintable(dateTimeStr));
        callback(false, 0, 0, nullptr);
        return;
    }

    ZoomLevel geoTileZoom = WeatherTileResourceProvider::getGeoTileZoom();
    QVector<TileId> geoTileIds = WeatherTileResourcesManager::generateGeoTileIds(topLeft, bottomRight, geoTileZoom);
    const auto source = provider->getStorageWeatherSource();
    uint64_t downloadedTiles = 0;
    auto tilesCount = geoTileIds.size();
    for (const auto& tileId : constOf(geoTileIds))
    {
        if (request->queryController && request->queryController->isAborted())
        {
            LogPrintf(LogSeverityLevel::Debug,
                    "Cancel downloading weather tiles area %f, %f / %f, %f for %s",
                    topLeft.latitude, topLeft.longitude, bottomRight.latitude, bottomRight.longitude,
                    qPrintable(dateTimeStr));
            return;
        }

        QByteArray data;
        const bool res = provider->obtainGeoTile(source, tileId, geoTileZoom, dateTime, data,
            request->forceDownload, localData) > 0;
        if (request->queryController && request->queryController->isAborted())
            return;

        callback(res, ++downloadedTiles, tilesCount, nullptr);
    }
}

OsmAnd::WeatherSource OsmAnd::WeatherTileResourceProvider_P::getWeatherSource() const
{
    QReadLocker locker(&_lock);
    return _weatherSource;
}

void OsmAnd::WeatherTileResourceProvider_P::setWeatherSource(const WeatherSource weatherSource)
{
    QWriteLocker locker(&_lock);
    _weatherSource = weatherSource;
    clearCachedValues();
}

QString OsmAnd::WeatherTileResourceProvider_P::getWeatherSourcePrefix(WeatherSource weatherSource) const
{
    switch (weatherSource)
    {
        case WeatherSource::GFS:
            return QStringLiteral("gfs_");
        case WeatherSource::ECMWF:
            return QStringLiteral("ecmwf_");
        default:
            return QStringLiteral("gfs_");
    }
}

OsmAnd::WeatherSource OsmAnd::WeatherTileResourceProvider_P::getStorageWeatherSource() const
{
    // Keep in sync with getWeatherSourcePrefix(): every source that shares a cache file prefix
    // has to share the very same database instance, so unknown sources fall back to GFS
    const auto weatherSource = getWeatherSource();
    switch (weatherSource)
    {
        case WeatherSource::GFS:
        case WeatherSource::ECMWF:
            return weatherSource;
        default:
            return WeatherSource::GFS;
    }
}
