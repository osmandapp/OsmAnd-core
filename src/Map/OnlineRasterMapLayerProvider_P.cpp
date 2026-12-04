#include "OnlineRasterMapLayerProvider_P.h"
#include "OnlineRasterMapLayerProvider.h"

#include <cassert>

#include "QtExtensions.h"
#include <QCoreApplication>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QFile>
#include <QDateTime>

#include "ignore_warnings_on_external_includes.h"
#include <SkData.h>
#include <SkImage.h>
#include "restore_internal_warnings.h"

#include "MapDataProviderHelpers.h"
#include "SkiaUtilities.h"
#include "Logging.h"
#include "Utilities.h"

OsmAnd::OnlineRasterMapLayerProvider_P::OnlineRasterMapLayerProvider_P(
    OnlineRasterMapLayerProvider* owner_,
    const std::shared_ptr<const IWebClient>& downloadManager_)
    : owner(owner_)
    , _downloadManager(downloadManager_)
    , _networkAccessAllowed(true)
{
}

OsmAnd::OnlineRasterMapLayerProvider_P::~OnlineRasterMapLayerProvider_P()
{
}

bool OsmAnd::OnlineRasterMapLayerProvider_P::obtainData(
    const IMapDataProvider::Request& request_,
    std::shared_ptr<IMapDataProvider::Data>& outData,
    std::shared_ptr<Metric>* const pOutMetric)
{
    const auto& request = MapDataProviderHelpers::castRequest<OnlineRasterMapLayerProvider::Request>(request_);

    if (pOutMetric)
        pOutMetric->reset();

    // Check provider can supply this zoom level
    if (request.zoom > owner->getMaxZoom() || request.zoom < owner->getMinZoom())
    {
        outData.reset();
        return true;
    }

    auto tileId = request.tileId;
    auto zoom = request.zoom;
    double offsetY = 0;
    const auto& source = owner->_tileSource;
    if (source->ellipticYTile)
    {
        double latitude = OsmAnd::Utilities::getLatitudeFromTile(zoom, tileId.y);
        auto numberOffset = OsmAnd::Utilities::getTileEllipsoidNumberAndOffsetY(zoom, latitude, source->tileSize);
        tileId.y = numberOffset.x + (outData ? 1 : 0);
        offsetY = numberOffset.y;
    }
    bool shiftedTile = offsetY > 0;

    // Check if requested tile is already being processed, and wait until that's done
    // to mark that as being processed.
    lockTile(tileId, zoom);
    
    const auto tileLocalRelativePath =
        QString::number(zoom) + QDir::separator() +
        QString::number(tileId.x) + QDir::separator() +
        QString::number(tileId.y) + QLatin1String(".tile");
    
    QFileInfo localFile;
    {
        QMutexLocker scopedLocker(&_localCachePathMutex);
        localFile.setFile(QDir(_localCachePath).absoluteFilePath(tileLocalRelativePath));
    }
    
    bool isExpired = false;
    bool isExists = localFile.exists();
    if (isExists && source->expirationTimeMillis != -1)
    {
        long currentTime = QDateTime::currentMSecsSinceEpoch();
        long lastModifiedTime = localFile.lastModified().toUTC().toMSecsSinceEpoch();
        long expirationTime = source->expirationTimeMillis;
        if (currentTime - lastModifiedTime > expirationTime)
            isExpired = true;
    }
    
    if (isExists && !isExpired)
    {
        // Since tile is in local storage, it's safe to unmark it as being processed
        unlockTile(tileId, zoom);

        // If local file is empty, it means that requested tile does not exist (has no data)
        if (localFile.size() == 0)
        {
            outData.reset();
            return true;
        }

        auto image = OsmAnd::SkiaUtilities::createImageFromFile(localFile);
        if (!image)
        {
            QFile(localFile.absoluteFilePath()).remove();
            return false;
        }

        assert(image->width() == image->height());

        bool shouldRequestNextTile = shiftedTile && !outData;
        if (shiftedTile && outData)
        {
            if (auto data = std::dynamic_pointer_cast<OnlineRasterMapLayerProvider::Data>(outData))
            {
                const auto itImage = data->images.constFind(0);
                if (itImage != data->images.constEnd())
                    image = OsmAnd::SkiaUtilities::createTileImage(itImage.value(), image, offsetY);
            }
        }
        
        // Return tile
        outData.reset(new OnlineRasterMapLayerProvider::Data(
            request.tileId,
            request.zoom,
            owner->alphaChannelPresence,
            owner->getTileDensityFactor(),
            image));

        if (shouldRequestNextTile)
            return obtainData(request, outData, pOutMetric);

        return true;
    }

    // Since tile is not in local cache (or cache is disabled, which is the same),
    // the tile must be downloaded from network:

    // The renderer repeats a cache-only request with network access when it gets no data
    if (request.cacheOnly)
    {
        unlockTile(tileId, zoom);
        outData.reset();
        return true;
    }

    // If network access is disallowed, return failure
    if (!_networkAccessAllowed)
    {
        // Before returning, unlock tile
        unlockTile(tileId, zoom);
        return false;
    }

    // Perform synchronous download
    const auto tileUrl = getUrlToLoad(tileId.x, tileId.y, zoom);
    IWebClient::DataRequest dataRequest;
    dataRequest.queryController = request.queryController;
    const auto& downloadResult = _downloadManager->downloadData(tileUrl, dataRequest, source->userAgent);

    // Ensure that all directories are created in path to local tile
    localFile.dir().mkpath(QLatin1String("."));

    // If there was error, check what the error was
    if (dataRequest.requestResult && !dataRequest.requestResult->isSuccessful())
    {
        const auto httpStatus = std::dynamic_pointer_cast<const IWebClient::IHttpRequestResult>(
            dataRequest.requestResult)->getHttpStatusCode();

        LogPrintf(LogSeverityLevel::Warning,
            "Failed to download tile from %s (HTTP status %d)",
            qPrintable(tileUrl),
            httpStatus);

        // 404 means that this tile does not exist, so create a zero file
        if (httpStatus == 404)
        {
            // Save to a file
            QFile tileFile(localFile.absoluteFilePath());
            if (tileFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
            {
                tileFile.close();

                // Unlock the tile
                unlockTile(tileId, zoom);
                return true;
            }
            else
            {
                LogPrintf(LogSeverityLevel::Error,
                    "Failed to mark tile as non-existent with empty file '%s'",
                    qPrintable(localFile.absoluteFilePath()));

                // Unlock the tile
                unlockTile(tileId, zoom);
                return false;
            }
        }

        // Unlock the tile
        unlockTile(tileId, zoom);

        if (request.queryController && request.queryController->isAborted())
            return false;

        // A failed request makes the renderer request the tile again at once, so report no data instead
        outData.reset();
        return true;
    }

    if (downloadResult.isEmpty())
    {
        // Unlock the tile
        unlockTile(tileId, zoom);

        if (request.queryController && request.queryController->isAborted())
            return false;

        // An empty response is no data, the same as a failed request
        outData.reset();
        return true;
    }
    
    // Obtain all data
    LogPrintf(LogSeverityLevel::Verbose,
        "Downloaded tile from %s",
        qPrintable(tileUrl));

    // Decode in-memory
    auto image = SkiaUtilities::createImageFromData(downloadResult);
    if (!image)
    {
        unlockTile(tileId, zoom);

        LogPrintf(LogSeverityLevel::Error,
            "Failed to decode tile file from '%s'",
            qPrintable(tileUrl));

        // Not an image (e.g. a login page of a captive portal): neither cache it nor request it again at once
        outData.reset();
        return true;
    }

    // Save to a file
    QFile tileFile(localFile.absoluteFilePath());
    if (tileFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        tileFile.write(downloadResult);
        tileFile.close();

        LogPrintf(LogSeverityLevel::Verbose,
            "Saved tile from %s to %s",
            qPrintable(tileUrl),
            qPrintable(localFile.absoluteFilePath()));
    }
    else
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed to save tile to '%s'",
            qPrintable(localFile.absoluteFilePath()));
    }

    // Unlock tile, since local storage work is done
    unlockTile(tileId, zoom);

    assert(image->width() == image->height());

    bool shouldRequestNextTile = shiftedTile && !outData;
    if (shiftedTile && outData)
    {
        if (auto data = std::dynamic_pointer_cast<OnlineRasterMapLayerProvider::Data>(outData))
        {
            const auto itImage = data->images.constFind(0);
            if (itImage != data->images.constEnd())
                image = OsmAnd::SkiaUtilities::createTileImage(itImage.value(), image, offsetY);
        }
    }

    // Return tile
    outData.reset(new OnlineRasterMapLayerProvider::Data(
        request.tileId,
        request.zoom,
        owner->alphaChannelPresence,
        owner->getTileDensityFactor(),
        image));

    if (shouldRequestNextTile)
        return obtainData(request, outData, pOutMetric);

    return true;
}

void OsmAnd::OnlineRasterMapLayerProvider_P::lockTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_tilesInProcessMutex);

    while(_tilesInProcess[zoom].contains(tileId))
        _waitUntilAnyTileIsProcessed.wait(&_tilesInProcessMutex);

    _tilesInProcess[zoom].insert(tileId);
}

void OsmAnd::OnlineRasterMapLayerProvider_P::unlockTile(const TileId tileId, const ZoomLevel zoom)
{
    QMutexLocker scopedLocker(&_tilesInProcessMutex);

    _tilesInProcess[zoom].remove(tileId);

    _waitUntilAnyTileIsProcessed.wakeAll();
}

const QString OsmAnd::OnlineRasterMapLayerProvider_P::getUrlToLoad(int32_t x, int32_t y, const ZoomLevel zoom) const
{
    const auto& source = owner->_tileSource;
    if (source->urlToLoad.isNull() || source->urlToLoad.isEmpty()) {
        return QString();
    }
    if (source->invertedYTile)
        y = (1 << zoom) - 1 - y;
    
    return buildUrlToLoad(source->urlToLoad, source->randomsArray, x, y, zoom);
}

const QString OsmAnd::OnlineRasterMapLayerProvider_P::buildUrlToLoad(const QString& urlToLoad, const QList<QString> randomsArray, int32_t x, int32_t y, const ZoomLevel zoom)
{
    QString finalUrl = QString(urlToLoad);
    if (randomsArray.count() > 0)
    {
        QString rand;
        if (randomsArray[0] == QStringLiteral("wikimapia"))
            rand = QString::number(x % 4 + (y % 4) * 4);
        else
            rand = randomsArray[(x + y) % randomsArray.count()];
        
        finalUrl = finalUrl.replace(QLatin1String("{rnd}"), rand);
    }
    else if (urlToLoad.contains(QLatin1String("{rnd}")))
    {
        LogPrintf(LogSeverityLevel::Error,
                  "Failed to resolve randoms for url '%s'",
                  qPrintable(urlToLoad));
        return QString();
    }
    
    int bingQuadKeyParamIndex = urlToLoad.indexOf(QStringLiteral("{q}"));
    if (bingQuadKeyParamIndex != -1)
        return finalUrl.replace(QStringLiteral("{q}"), eqtBingQuadKey(zoom, x, y));
    
    int bbKeyParamIndex = urlToLoad.indexOf(QStringLiteral("{bbox}"));
    if (bbKeyParamIndex != -1)
        return finalUrl.replace(QStringLiteral("{bbox}"), calcBoundingBoxForTile(zoom, x, y));
    
    if (urlToLoad.contains(QLatin1String("{bbox_3857}")))
        return finalUrl.replace(QLatin1String("{bbox_3857}"), calcBoundingBox3857ForTile(zoom, x, y));
    
    // ArcGIS exploded cache layout: L{zz}/R{yhex}/C{xhex}.png
    return finalUrl
        .replace(QLatin1String("{zz}"), QStringLiteral("%1").arg(static_cast<int>(zoom), 2, 10, QLatin1Char('0')))
        .replace(QLatin1String("{xhex}"), QStringLiteral("%1").arg(x, 8, 16, QLatin1Char('0')))
        .replace(QLatin1String("{yhex}"), QStringLiteral("%1").arg(y, 8, 16, QLatin1Char('0')))
        .replace(QLatin1String("{0}"), QString::number(zoom))
        .replace(QLatin1String("{1}"), QString::number(x))
        .replace(QLatin1String("{2}"), QString::number(y))
        .replace(QLatin1String("{z}"), QString::number(zoom))
        .replace(QLatin1String("{x}"), QString::number(x))
        .replace(QLatin1String("{y}"), QString::number(y));
}

const QString OsmAnd::OnlineRasterMapLayerProvider_P::eqtBingQuadKey(ZoomLevel z, int32_t x, int32_t y)
{
    char NUM_CHAR[] = {'0', '1', '2', '3'};
    char tn[z];
    for (int i = z - 1; i >= 0; i--)
    {
        int num = (x % 2) | ((y % 2) << 1);
        tn[i] = NUM_CHAR[num];
        x >>= 1;
        y >>= 1;
    }
    QString res;
    for (char &ch : tn)
        res = res.append(ch);
    return res;
}

const QString OsmAnd::OnlineRasterMapLayerProvider_P::calcBoundingBoxForTile(ZoomLevel zoom, int32_t x, int32_t y)
{
    double xmin = Utilities::getLongitudeFromTile(zoom, x);
    double xmax = Utilities::getLongitudeFromTile(zoom, x+1);
    double ymin = Utilities::getLatitudeFromTile(zoom, y+1);
    double ymax = Utilities::getLatitudeFromTile(zoom, y);
    return QStringLiteral("%1,%2,%3,%4").arg(xmin, 0, 'f', 8)
                                 .arg(ymin, 0, 'f', 8)
                                 .arg(xmax, 0, 'f', 8)
                                 .arg(ymax, 0, 'f', 8);
}

// Tile bounds in EPSG:3857 meters: square, so WMS servers do not have to stretch the image
const QString OsmAnd::OnlineRasterMapLayerProvider_P::calcBoundingBox3857ForTile(ZoomLevel zoom, int32_t x, int32_t y)
{
    const double halfSize = 20037508.342789244;
    const double tileSize = 2.0 * halfSize / static_cast<double>(1u << zoom);
    double xmin = -halfSize + x * tileSize;
    double xmax = -halfSize + (x + 1) * tileSize;
    double ymin = halfSize - (y + 1) * tileSize;
    double ymax = halfSize - y * tileSize;
    return QStringLiteral("%1,%2,%3,%4").arg(xmin, 0, 'f', 4)
                                 .arg(ymin, 0, 'f', 4)
                                 .arg(xmax, 0, 'f', 4)
                                 .arg(ymax, 0, 'f', 4);
}
