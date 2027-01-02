#include "TileSqliteDatabase_P.h"
#include "TileSqliteDatabase.h"

#include "ignore_warnings_on_external_includes.h"
#include <QDateTime>
#include <QTime>
#include "restore_internal_warnings.h"

#include "Logging.h"
#include "Map/MapRasterLayerCache.h"

OsmAnd::TileSqliteDatabase_P::TileSqliteDatabase_P(TileSqliteDatabase* owner_, bool updateBoundsAfterEviction)
    : _isOpened(0)
    , _updateBoundsAfterEviction(updateBoundsAfterEviction)
    , owner(owner_)
{
}

OsmAnd::TileSqliteDatabase_P::~TileSqliteDatabase_P()
{
    close();
}

void OsmAnd::TileSqliteDatabase_P::resetCachedInfo()
{
    _cachedInvertedZoom.storeRelease(std::numeric_limits<int>::min());
    _cachedInvertedY.storeRelease(std::numeric_limits<int>::min());
    _cachedMinZoom.storeRelease(ZoomLevel::InvalidZoomLevel);
    _cachedMaxZoom.storeRelease(ZoomLevel::InvalidZoomLevel);
    _cachedIsTileTimeSupported.storeRelease(std::numeric_limits<int>::min());
    _cachedIsTileTimestampSupported.storeRelease(std::numeric_limits<int>::min());
    _cachedIsTileSpecificationSupported.storeRelease(std::numeric_limits<int>::min());
    _cachedIsTileValueRangeSupported.storeRelease(std::numeric_limits<int>::min());

    {
        QWriteLocker scopedLocker(&_cachedBboxes31Lock);
        _cachedBbox31 = AreaI::negative();
        _cachedBboxes31.fill(AreaI::negative());
    }
}

bool OsmAnd::TileSqliteDatabase_P::isOpened() const
{
    return _isOpened.loadAcquire() != 0;
}

bool OsmAnd::TileSqliteDatabase_P::open(const bool withSpecification /* = false */)
{
    if (!isOpened())
    {
        QWriteLocker scopedLocker(&_lock);

        if (isOpened())
            return true;

        int res;
        const auto filename = owner->filename.isEmpty() ? QStringLiteral(":memory:") : owner->filename;

        sqlite3* pDatabase = nullptr;
        res = sqlite3_open16(filename.utf16(), &pDatabase);
        const std::shared_ptr<sqlite3> database(pDatabase, sqlite3_close);

        if (res != SQLITE_OK)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to load '%s': %s (%s)",
                qPrintable(filename),
                database ? sqlite3_errmsg(database.get()) : "N/A",
                sqlite3_errstr(res));

            return false;
        }

#if defined(OSMAND_TARGET_OS_android)
        if (!execStatement(database, QStringLiteral("PRAGMA temp_store = 2")))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to set temporary store: %s",
                sqlite3_errmsg(database.get()));

            return false;
        }
#endif

        if (!execStatement(database, QStringLiteral("PRAGMA encoding = 'UTF-8'")))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to set encoding for the new database to UTF-8: %s",
                sqlite3_errmsg(database.get()));

            return false;
        }

        const auto statement = prepareStatement(database,
            QStringLiteral("SELECT name FROM sqlite_master WHERE type='table' AND name='tiles'"));
        if (!statement || (res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to check table presence: %s",
                sqlite3_errmsg(database.get()));

            return false;
        }        

        const auto meta = readMeta(database);

        const auto sqlHead = QStringLiteral(
            "CREATE TABLE IF NOT EXISTS tiles("
            "   x INTEGER NOT NULL,"
            "   y INTEGER NOT NULL,"
            "   z INTEGER NOT NULL,");
        const auto sqlTail = withSpecification ? QStringLiteral(
            "   s INTEGER NOT NULL,"
            "   image BLOB,"
            "   PRIMARY KEY (x, y, z, s)"
            ")") : QStringLiteral(
            "   image BLOB,"
            "   PRIMARY KEY (x, y, z)"
            ")");
        if (!execStatement(database, sqlHead + sqlTail))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to create tiles table: %s",
                sqlite3_errmsg(database.get()));

            return false;
        }

        if (res < 1)
        {
            if (!withSpecification)
            {
                if (!execStatement(database, QStringLiteral("CREATE INDEX IF NOT EXISTS IND ON tiles(x,y,z)")))
                {
                    LogPrintf(
                        LogSeverityLevel::Error,
                        "Failed to create index on tiles(x,y,z): %s",
                        sqlite3_errmsg(database.get()));

                    return false;
                }
            }
            else
            {
                if (!execStatement(database, QStringLiteral("CREATE INDEX IF NOT EXISTS IND ON tiles(x,y,z,s)")))
                {
                    LogPrintf(
                        LogSeverityLevel::Error,
                        "Failed to create index on tiles(x,y,z,s): %s",
                        sqlite3_errmsg(database.get()));

                    return false;
                }
            }
        }
        resetCachedInfo();
        _database = database;
        _meta = meta;
        _isOpened.storeRelease(1);
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::close(bool compact, bool saveMeta)
{
    if (isOpened())
    {
        const bool onlineTileSource = compact && isOnlineTileSource();
        
        QWriteLocker scopedLocker(&_lock);

        if (!isOpened())
            return true;

        if (saveMeta && _meta && !writeMeta(_database, *_meta))
        {
            return false;
        }

        if (compact && onlineTileSource && !vacuum(_database))
        {
            return false;
        }

        resetCachedInfo();
        _database.reset();
        _meta.reset();
        _isOpened.storeRelease(0);
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::isOnlineTileSource() const
{
    Meta meta;
    if (obtainMeta(meta))
    {
        return !meta.getUrl().isEmpty();
    }
    return false;
}

uint64_t OsmAnd::TileSqliteDatabase_P::getSizeLimit() const
{
    QReadLocker lock(&_lock);
    return _sizeLimit;
}

void OsmAnd::TileSqliteDatabase_P::setSizeLimit(uint64_t maxBytes)
{
    QWriteLocker lock(&_lock);
    _sizeLimit = maxBytes;
}

int OsmAnd::TileSqliteDatabase_P::getInvertedZoomValue() const
{
    int invertedZoomValue;
    if ((invertedZoomValue = _cachedInvertedZoom.loadAcquire()) >= 0)
    {
        return invertedZoomValue;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedInvertedZoom.storeRelease(17);
        return 17;
    }

    bool ok = false;
    const auto tileNumberingValue = meta.getTileNumbering(&ok);

    // BigPlanet by default
    if (!ok || tileNumberingValue == QStringLiteral("BigPlanet"))
    {
        invertedZoomValue = 17;
    }
    else
    {
        invertedZoomValue = 0;
    }

    _cachedInvertedZoom.storeRelease(invertedZoomValue);
    return invertedZoomValue;
}
                                                                                         
bool OsmAnd::TileSqliteDatabase_P::isInvertedY() const
{
    int invertedY;
    if ((invertedY = _cachedInvertedY.loadAcquire()) >= 0)
    {
        return invertedY > 0;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedInvertedY.storeRelease(0);
        return false;
    }

    bool ok = false;
    invertedY = meta.getInvertedY(&ok);
    if (!ok)
    {
        _cachedInvertedY.storeRelease(0);
        return false;
    }

    _cachedInvertedY.storeRelease(invertedY);
    return invertedY > 0;
}

bool OsmAnd::TileSqliteDatabase_P::isTileTimeSupported() const
{
    int isSupported;
    if ((isSupported = _cachedIsTileTimeSupported.loadAcquire()) >= 0)
    {
        return isSupported > 0;
    }

    if (!isOpened())
    {
        return false;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedIsTileTimeSupported.storeRelease(0);
        return false;
    }

    bool ok = false;
    const auto timeColumn = meta.getTimeColumn(&ok);
    if (!ok)
    {
        _cachedIsTileTimeSupported.storeRelease(0);
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    isSupported = QString::compare(timeColumn, QStringLiteral("yes"), Qt::CaseInsensitive) == 0;
    isSupported = isSupported && execStatement(_database, QStringLiteral("SELECT time FROM tiles LIMIT 1"), true);
    
    _cachedIsTileTimeSupported.storeRelease(isSupported);
    return isSupported > 0;
}

bool OsmAnd::TileSqliteDatabase_P::hasTimeColumn() const
{
    if (!isOpened())
    {
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    return execStatement(_database, QStringLiteral("SELECT time FROM tiles LIMIT 1"), true);
 }

bool OsmAnd::TileSqliteDatabase_P::enableTileTimeSupport(bool force /* = false */)
{
    if (!isOpened())
    {
        return false;
    }

    if (isTileTimeSupported() && !force)
    {
        return true;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        if (!execStatement(_database, QStringLiteral("SELECT time FROM tiles LIMIT 1"), true))
        {
            if (!execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN time INTEGER")))
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to add time column: %s",
                    sqlite3_errmsg(_database.get()));
                return false;
            }
        }
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        return false;
    }

    meta.setTimeColumn(QStringLiteral("yes"));

    if (!storeMeta(meta))
    {
        return false;
    }

    _cachedIsTileTimeSupported.storeRelease(1);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::isTileTimestampSupported() const
{
    int isSupported;
    if ((isSupported = _cachedIsTileTimestampSupported.loadAcquire()) >= 0)
    {
        return isSupported > 0;
    }

    if (!isOpened())
    {
        return false;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedIsTileTimestampSupported.storeRelease(0);
        return false;
    }

    bool ok = false;
    const auto timestampColumn = meta.getTimestamp(&ok);
    if (!ok)
    {
        _cachedIsTileTimestampSupported.storeRelease(0);
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    isSupported = QString::compare(timestampColumn, QStringLiteral("yes"), Qt::CaseInsensitive) == 0;
    isSupported = isSupported && execStatement(_database, QStringLiteral("SELECT timestamp FROM tiles LIMIT 1"), true);
    
    _cachedIsTileTimestampSupported.storeRelease(isSupported);
    return isSupported > 0;
}

bool OsmAnd::TileSqliteDatabase_P::hasTimestampColumn() const
{
    if (!isOpened())
    {
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    return execStatement(_database, QStringLiteral("SELECT timestamp FROM tiles LIMIT 1"), true);
 }

bool OsmAnd::TileSqliteDatabase_P::enableTileTimestampSupport(bool force /* = false */)
{
    if (!isOpened())
    {
        return false;
    }

    if (isTileTimestampSupported() && !force)
    {
        return true;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        if (!execStatement(_database, QStringLiteral("SELECT timestamp FROM tiles LIMIT 1"), true))
        {
            if (!execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN timestamp INTEGER")))
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to add timestamp column: %s",
                    sqlite3_errmsg(_database.get()));
                return false;
            }
        }
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        return false;
    }

    meta.setTimestamp(QStringLiteral("yes"));

    if (!storeMeta(meta))
    {
        return false;
    }

    _cachedIsTileTimestampSupported.storeRelease(1);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::enableRasterTileSupport()
{
    if (!isOpened())
        return false;
    QWriteLocker lock(&_lock);
    if (!execStatement(_database, QStringLiteral("SELECT primitives FROM tiles LIMIT 0"), true)
        && !execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN primitives BLOB")))
        return false;
    if (!execStatement(_database, QStringLiteral("SELECT detailed_zoom FROM tiles LIMIT 0"), true)
        && !execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN detailed_zoom INTEGER")))
        return false;
    if (!execStatement(_database, QStringLiteral("SELECT cache_key FROM tiles LIMIT 0"), true)
        && !execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN cache_key BLOB")))
        return false;
    if (!execStatement(_database, QStringLiteral("SELECT weight FROM tiles LIMIT 0"), true)
        && !execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN weight INTEGER NOT NULL DEFAULT 0")))
        return false;
    if (!execStatement(_database, QStringLiteral("CREATE INDEX IF NOT EXISTS raster_tile_weight ON tiles(weight)")))
        return false;

    auto initialized = prepareStatement(_database,
        QStringLiteral("SELECT 1 FROM raster_tile_size WHERE id=1 AND "
            "(SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND name IN "
            "('raster_tile_size_insert','raster_tile_size_update'))=2"), true);
    if (initialized && stepStatement(initialized) > 0)
        return true;
    initialized.reset();
    if (!execStatement(_database, QStringLiteral("BEGIN IMMEDIATE")))
        return false;
    const auto bytes = QStringLiteral("COALESCE(length(image),0) + COALESCE(length(primitives),0)"
        " + COALESCE(length(cache_key),0)");
    const auto added = QStringLiteral("COALESCE(length(NEW.image),0) + COALESCE(length(NEW.primitives),0)"
        " + COALESCE(length(NEW.cache_key),0)");
    // Count all newly written bytes, including replacements. Ignoring removed bytes
    // keeps this an upper bound even when SQLite does not fire REPLACE delete triggers.
    const bool initializedSize = execStatement(_database, QString::fromLatin1(CreateRasterSizeTable))
        && execStatement(_database, QStringLiteral("INSERT OR REPLACE INTO raster_tile_size "
            "SELECT 1, COALESCE(SUM(%1),0), 0 FROM tiles").arg(bytes))
        && execStatement(_database, QStringLiteral("CREATE TRIGGER IF NOT EXISTS raster_tile_size_insert "
            "AFTER INSERT ON tiles BEGIN UPDATE raster_tile_size SET added=added+(%1) WHERE id=1; END").arg(added))
        && execStatement(_database, QStringLiteral("CREATE TRIGGER IF NOT EXISTS raster_tile_size_update "
            "AFTER UPDATE OF image,primitives,cache_key ON tiles BEGIN "
            "UPDATE raster_tile_size SET added=added+(%1) WHERE id=1; END").arg(added));
    if (!initializedSize || !execStatement(_database, QStringLiteral("COMMIT")))
    {
        execStatement(_database, QStringLiteral("ROLLBACK"));
        return false;
    }
    return true;
}

bool OsmAnd::TileSqliteDatabase_P::isTileSpecificationSupported() const
{
    int isSupported;
    if ((isSupported = _cachedIsTileSpecificationSupported.loadAcquire()) >= 0)
    {
        return isSupported > 0;
    }

    if (!isOpened())
    {
        return false;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedIsTileSpecificationSupported.storeRelease(0);
        return false;
    }

    bool ok = false;
    const auto specificationColumn = meta.getSpecificated(&ok);
    if (!ok)
    {
        _cachedIsTileSpecificationSupported.storeRelease(0);
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    isSupported = QString::compare(specificationColumn, QStringLiteral("yes"), Qt::CaseInsensitive) == 0;
    isSupported = isSupported && execStatement(_database, QStringLiteral("SELECT s FROM tiles LIMIT 1"), true);
    
    _cachedIsTileSpecificationSupported.storeRelease(isSupported);
    return isSupported > 0;
}

bool OsmAnd::TileSqliteDatabase_P::hasSpecificationColumn() const
{
    if (!isOpened())
    {
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    return execStatement(_database, QStringLiteral("SELECT s FROM tiles LIMIT 1"), true);
}

bool OsmAnd::TileSqliteDatabase_P::isTileValueRangeSupported() const
{
    int isSupported;
    if ((isSupported = _cachedIsTileValueRangeSupported.loadAcquire()) >= 0)
    {
        return isSupported > 0;
    }

    if (!isOpened())
    {
        return false;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedIsTileValueRangeSupported.storeRelease(0);
        return false;
    }

    bool ok = false;
    const auto valueRangeColumn = meta.getValueRange(&ok);
    if (!ok)
    {
        _cachedIsTileValueRangeSupported.storeRelease(0);
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    isSupported = QString::compare(valueRangeColumn, QStringLiteral("yes"), Qt::CaseInsensitive) == 0;
    isSupported = isSupported && execStatement(_database, QStringLiteral("SELECT maxvalue FROM tiles LIMIT 1"), true);
    
    _cachedIsTileValueRangeSupported.storeRelease(isSupported);
    return isSupported > 0;
}

bool OsmAnd::TileSqliteDatabase_P::hasValueRangeColumn() const
{
    if (!isOpened())
    {
        return false;
    }

    QReadLocker scopedLocker(&_lock);

    return execStatement(_database, QStringLiteral("SELECT maxvalue FROM tiles LIMIT 1"), true);
}

bool OsmAnd::TileSqliteDatabase_P::enableValueRangeSupport(bool force /* = false */)
{
    if (!isOpened())
    {
        return false;
    }

    if (isTileValueRangeSupported() && !force)
    {
        return true;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        if (!execStatement(_database, QStringLiteral("SELECT minvalue FROM tiles LIMIT 1"), true))
        {
            if (!execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN minvalue REAL")))
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to add minvalue column: %s",
                    sqlite3_errmsg(_database.get()));
                return false;
            }
        }
        if (!execStatement(_database, QStringLiteral("SELECT maxvalue FROM tiles LIMIT 1"), true))
        {
            if (!execStatement(_database, QStringLiteral("ALTER TABLE tiles ADD COLUMN maxvalue REAL")))
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to add maxvalue column: %s",
                    sqlite3_errmsg(_database.get()));
                return false;
            }
        }
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        return false;
    }

    meta.setValueRange(QStringLiteral("yes"));

    if (!storeMeta(meta))
    {
        return false;
    }

    _cachedIsTileValueRangeSupported.storeRelease(1);

    return true;
}

OsmAnd::ZoomLevel OsmAnd::TileSqliteDatabase_P::getMinZoom() const
{
    ZoomLevel minZoom;
    if ((minZoom = static_cast<ZoomLevel>(_cachedMinZoom.loadAcquire())) != ZoomLevel::InvalidZoomLevel)
    {
        return minZoom;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedMinZoom.storeRelease(ZoomLevel::MinZoomLevel);
        return ZoomLevel::MinZoomLevel;
    }

    bool ok = false;
    auto minZoomValue = meta.getMinZoom(&ok);
    if (!ok)
    {
        _cachedMinZoom.storeRelease(ZoomLevel::MinZoomLevel);
        return ZoomLevel::MinZoomLevel;
    }
    auto maxZoomValue = meta.getMaxZoom(&ok);
    if (!ok)
    {
        _cachedMinZoom.storeRelease(ZoomLevel::MinZoomLevel);
        return ZoomLevel::MinZoomLevel;
    }

    int invertedZoomValue;
    if ((invertedZoomValue = getInvertedZoomValue()) > 0)
    {
        minZoomValue = invertedZoomValue - maxZoomValue;
    }

    if (minZoomValue < ZoomLevel::MinZoomLevel || minZoomValue > ZoomLevel::MaxZoomLevel)
    {
        _cachedMinZoom.storeRelease(ZoomLevel::MinZoomLevel);
        return ZoomLevel::MinZoomLevel;
    }

    _cachedMinZoom.storeRelease(minZoomValue);
    return static_cast<ZoomLevel>(minZoomValue);
}

OsmAnd::ZoomLevel OsmAnd::TileSqliteDatabase_P::getMaxZoom() const
{
    ZoomLevel maxZoom;
    if ((maxZoom = static_cast<ZoomLevel>(_cachedMaxZoom.loadAcquire())) != ZoomLevel::InvalidZoomLevel)
    {
        return maxZoom;
    }

    Meta meta;
    if (!obtainMeta(meta))
    {
        _cachedMaxZoom.storeRelease(ZoomLevel::MaxZoomLevel);
        return ZoomLevel::MaxZoomLevel;
    }

    bool ok = false;
    auto maxZoomValue = meta.getMaxZoom(&ok);
    if (!ok)
    {
        _cachedMaxZoom.storeRelease(ZoomLevel::MaxZoomLevel);
        return ZoomLevel::MaxZoomLevel;
    }
    auto minZoomValue = meta.getMinZoom(&ok);
    if (!ok)
    {
        _cachedMaxZoom.storeRelease(ZoomLevel::MaxZoomLevel);
        return ZoomLevel::MaxZoomLevel;
    }

    int invertedZoomValue;
    if ((invertedZoomValue = getInvertedZoomValue()) > 0)
    {
        maxZoomValue = invertedZoomValue - minZoomValue;
    }

    if (maxZoomValue < ZoomLevel::MinZoomLevel || maxZoomValue > ZoomLevel::MaxZoomLevel)
    {
        _cachedMaxZoom.storeRelease(ZoomLevel::MaxZoomLevel);
        return ZoomLevel::MaxZoomLevel;
    }

    _cachedMaxZoom.storeRelease(maxZoomValue);
    return static_cast<ZoomLevel>(maxZoomValue);
}

bool OsmAnd::TileSqliteDatabase_P::recomputeMinMaxZoom()
{
    // For an online source, minZoom/maxZoom describe what the remote server supports, not what
    // happens to be cached locally right now. Deriving them from the (typically sparse, still
    // growing) local "tiles" table would keep shrinking/expanding the declared zoom range as
    // tiles are fetched or evicted, which is wrong for a live cache - only offline (no URL)
    // sources, where minZoom/maxZoom must reflect the actual baked-in tile inventory, need this.
    if (isOnlineTileSource())
        return true;

    auto minZoom = ZoomLevel::InvalidZoomLevel;
    auto maxZoom = ZoomLevel::InvalidZoomLevel;

    {
        QReadLocker scopedLocker(&_lock);
        int res;

        const auto statement = prepareStatement(_database, QStringLiteral("SELECT MIN(z), MAX(z) FROM tiles"));
        if (!statement || (res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                      LogSeverityLevel::Error,
                      "Failed to query min-max zoom: %s",
                      sqlite3_errmsg(_database.get()));
            
            return false;
        }

        if (res > 0 && sqlite3_column_type(statement.get(), 0) != SQLITE_NULL)
        {
            bool ok = false;

            const auto minZoomValue = readStatementValue(statement, 0).toLongLong(&ok);
            if (!ok || minZoomValue < ZoomLevel::MinZoomLevel || minZoomValue > ZoomLevel::MaxZoomLevel)
            {
                return false;
            }
            minZoom = static_cast<ZoomLevel>(minZoomValue);

            const auto maxZoomValue = readStatementValue(statement, 1).toLongLong(&ok);
            if (!ok || maxZoomValue < ZoomLevel::MinZoomLevel || maxZoomValue > ZoomLevel::MaxZoomLevel)
            {
                return false;
            }
            maxZoom = static_cast<ZoomLevel>(maxZoomValue);
        }
        else
        {
            minZoom = ZoomLevel::MinZoomLevel;
            maxZoom = ZoomLevel::MaxZoomLevel;
        }
    }
    
    Meta meta;
    if (!obtainMeta(meta))
    {
        return false;
    }
    
    if (meta.getMinZoom() == minZoom && meta.getMaxZoom() == maxZoom)
        return true;

    // Metadata uses database zooms. Let the getters convert them to map zooms
    // after storeMeta() invalidates the cache (BigPlanet inverts the range).
    meta.setMinZoom(minZoom);
    meta.setMaxZoom(maxZoom);
    return storeMeta(meta);
}

OsmAnd::AreaI OsmAnd::TileSqliteDatabase_P::getBBox31() const
{
    QReadLocker scopedLocker(&_cachedBboxes31Lock);

    return _cachedBbox31;
}

bool OsmAnd::TileSqliteDatabase_P::recomputeBBox31(AreaI* pOutBBox31 /* = nullptr */)
{
    return recomputeBBoxes31(nullptr, pOutBBox31);
}

OsmAnd::AreaI OsmAnd::TileSqliteDatabase_P::getBBox31(ZoomLevel zoom) const
{
    QReadLocker scopedLocker(&_cachedBboxes31Lock);

    return _cachedBboxes31[zoom];
}

bool OsmAnd::TileSqliteDatabase_P::recomputeBBox31(ZoomLevel zoom, AreaI* pOutBBox31 /* = nullptr */)
{
    AreaI bbox31 = AreaI::negative();

    bool inverted = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, QStringLiteral("SELECT MIN(x), MAX(x), MIN(y), MAX(y) FROM tiles WHERE z=:z"));
        if (!statement || !configureStatement(
            invertedZoomValue, statement, zoom) || (res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query bbox@%d: %s",
                zoom,
                sqlite3_errmsg(_database.get()));

            return false;
        }

        if (res > 0 && sqlite3_column_type(statement.get(), 0) != SQLITE_NULL)
        {
            bool ok = false;

            auto minX = readStatementValue(statement, 0).toLongLong(&ok);
            if (!ok || minX < 0)
            {
                return false;
            }

            auto maxX = readStatementValue(statement, 1).toLongLong(&ok);
            if (!ok || maxX < 0)
            {
                return false;
            }

            auto minY = readStatementValue(statement, 2).toLongLong(&ok);
            if (!ok || minY < 0)
            {
                return false;
            }

            auto maxY = readStatementValue(statement, 3).toLongLong(&ok);
            if (!ok || maxY < 0)
            {
                return false;
            }

            if (inverted)
            {
                minY = (1 << zoom) - 1 - minY;
                maxY = (1 << zoom) - 1 - maxY;
            }

            bbox31 = AreaI(
                minY << (31 - zoom),
                minX << (31 - zoom),
                ((maxY + 1) << (31 - zoom)) - 1,
                ((maxX + 1) << (31 - zoom)) - 1
            );
        }
    }

    const auto minZoom = getMinZoom();
    const auto maxZoom = getMaxZoom();

    {
        QWriteLocker scopedLocker(&_cachedBboxes31Lock);

        _cachedBboxes31[zoom] = bbox31;

        _cachedBbox31 = AreaI::negative();
        for (int zoom = minZoom; zoom <= maxZoom; zoom++)
        {
            const auto& zoomBbox31 = _cachedBboxes31[zoom];
            if (!zoomBbox31.isNegative())
            {
                _cachedBbox31.enlargeToInclude(zoomBbox31);
            }
        }
    }

    if (pOutBBox31)
    {
        *pOutBBox31 = bbox31;
    }

    return true;
}

std::array<OsmAnd::AreaI, OsmAnd::ZoomLevelsCount> OsmAnd::TileSqliteDatabase_P::getBBoxes31() const
{
    QReadLocker scopedLocker(&_cachedBboxes31Lock);

    return _cachedBboxes31;
}

bool OsmAnd::TileSqliteDatabase_P::recomputeBBoxes31(
    std::array<OsmAnd::AreaI, OsmAnd::ZoomLevelsCount>* pOutBBoxes31 /* = nullptr */,
    AreaI* pOutBBox31 /* = nullptr*/)
{
    std::array<AreaI, ZoomLevelsCount> bboxes31;
    bboxes31.fill(AreaI::negative());

    AreaI bbox31 = AreaI::negative();

    int minZ, maxZ;

    int res = 0;

    {
        QReadLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(_database, QStringLiteral("SELECT MIN(z), MAX(z) FROM tiles"));
        if (!statement || (res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query bboxes by zoom: %s",
                sqlite3_errmsg(_database.get()));

            return false;
        }

        if (res > 0 && sqlite3_column_type(statement.get(), 0) == SQLITE_NULL)
            res = 0;
        if (res > 0)
        {
            bool ok = false;

            minZ = readStatementValue(statement, 0).toLongLong(&ok);
            if (!ok || minZ < ZoomLevel::MinZoomLevel || minZ > ZoomLevel::MaxZoomLevel)
            {
                return false;
            }

            maxZ = readStatementValue(statement, 1).toLongLong(&ok);
            if (!ok || maxZ < ZoomLevel::MinZoomLevel || maxZ > ZoomLevel::MaxZoomLevel)
            {
                return false;
            }

        }

    }

    if (res > 0)
    {

        const auto invertedZoomValue = getInvertedZoomValue();

        auto minZoom = static_cast<ZoomLevel>(minZ);
        auto maxZoom = static_cast<ZoomLevel>(maxZ);
        if (invertedZoomValue > 0)
        {
            minZoom = static_cast<ZoomLevel>(invertedZoomValue - minZoom);
            maxZoom = static_cast<ZoomLevel>(invertedZoomValue - maxZoom);
        }
        if (minZoom > maxZoom)
            std::swap(minZoom, maxZoom);

        ZoomLevel zoom = minZoom;
        AreaI zoomBbox31;
        while (zoom <= maxZoom)
        {
            if (recomputeBBox31(zoom, &zoomBbox31))
            {
                bboxes31[zoom] = zoomBbox31;
                bbox31.enlargeToInclude(zoomBbox31);
            }
            zoom = static_cast<ZoomLevel>(static_cast<unsigned>(zoom) + 1);
        }

    }

    {
        QWriteLocker scopedLocker(&_cachedBboxes31Lock);

        _cachedBboxes31 = bboxes31;
        _cachedBbox31 = bbox31;
    }

    if (pOutBBoxes31)
    {
        *pOutBBoxes31 = bboxes31;
    }
    if (pOutBBox31)
    {
        *pOutBBox31 = bbox31;
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::obtainMeta(OsmAnd::TileSqliteDatabase_P::Meta& outMeta) const
{
    if (!isOpened())
    {
        return false;
    }

    {
        QMutexLocker scopedLocker(&_metaLock);

        if (!_meta)
        {
            QReadLocker scopedLocker2(&_lock);

            _meta = readMeta(_database);
        }
        if (!_meta)
        {
            return false;
        }

        outMeta = *_meta;
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::storeMeta(const OsmAnd::TileSqliteDatabase_P::Meta& meta)
{
    if (!isOpened())
    {
        return false;
    }

    {
        QMutexLocker scopedLocker(&_metaLock);

        QWriteLocker scopedLocker2(&_lock);

        if (!writeMeta(_database, meta))
        {
            return false;
        }
        _meta = std::make_shared<Meta>(meta);
        resetCachedInfo();
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::isEmpty() const
{
    if (!isOpened())
    {
        return false;
    }
    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, QStringLiteral("SELECT COUNT(*) FROM tiles"));
        if (!statement || (res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to query existence: %s",
                    sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            int64_t count = 0;
            const auto countValue = readStatementValue(statement, 0);
            if (!countValue.isNull())
            {
                bool ok = false;
                const auto countI = countValue.toInt(&ok);
                if (!ok)
                {
                    return false;
                }
                count = static_cast<int64_t>(countI);
            }
            return count == 0;
        }

        return false;
    }
}

bool OsmAnd::TileSqliteDatabase_P::getTileIds(
    QList<TileId>& tileIds,
    ZoomLevel zoom,
    int64_t specification /* = 0 */)
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    int invertedZoomValue = getInvertedZoomValue();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto query = QStringLiteral("SELECT DISTINCT x, y FROM tiles WHERE z=:z");
        const auto statement =
            prepareStatement(_database, specification > 0 ? query + QStringLiteral(" AND s=:s") : query);

        if (!statement || !configureStatement(invertedZoomValue, statement, zoom)
            || (specification > 0 && !configureStatementSpecification(statement, specification)))
        {
            LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to configure tile ids query for zoom : %d table : %s",
                    zoom,
                    qPrintable(owner->filename));
            return false;
        }

        res = stepStatement(statement);
        while (res > 0)
        {
            int32_t x = readStatementValue(statement, 0).toInt();
            int32_t y = readStatementValue(statement, 1).toInt();

            TileId tileId = TileId::fromXY(x, y);
            tileIds.append(tileId);

            res = stepStatement(statement);
        }

        if (res < 0)
        {
            LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to query for %d data %s: %s",
                    zoom,
                    qPrintable(owner->filename),
                    sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::getTilesSize(
    QList<TileId> tileIds,
    uint64_t& size, ZoomLevel zoom,
    int64_t specification /* = 0 */)
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();
    uint64_t outSize = 0;
    {
        QReadLocker scopedLocker(&_lock);

        int res;

        int batchSize = 500;
        int batchesCount = qCeil(tileIds.count() / (double)batchSize);
        for (int batch = 0; batch < batchesCount; batch++)
        {
            QList<TileId> batchTileIds(tileIds.mid(batch * batchSize, batchSize));

            QString query = QStringLiteral("SELECT sum(length(image)) FROM tiles WHERE z=:z");
            query += specification > 0 ? QStringLiteral(" AND s=:s AND (") : QStringLiteral(" AND (");
            int tileIdsCount = batchTileIds.count();
            for (int i = 0; i < tileIdsCount; i++)
            {
                query += QStringLiteral("(x=:x%1 AND y=:y%1)").arg(i);
                query += i < tileIdsCount - 1 ? QStringLiteral(" OR ") : QStringLiteral(")");
            }

            const auto statement = prepareStatement(_database, query);
            if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, batchTileIds, zoom, specification))
            {
                LogPrintf(
                          LogSeverityLevel::Error,
                          "Failed to configure tile size query for zoom %d table : %s",
                          zoom,
                          qPrintable(owner->filename));
                return false;
            }

            if ((res = stepStatement(statement)) < 0)
            {
                LogPrintf(
                          LogSeverityLevel::Error,
                          "Failed to query for zoom %d data %s: %s",
                          zoom,
                          qPrintable(owner->filename),
                          sqlite3_errmsg(_database.get()));
                return false;
            }

            if (res > 0)
            {
                const auto sizeValue = readStatementValue(statement, 0);
                if (!sizeValue.isNull())
                {
                    bool ok = false;
                    const auto sizeRes = sizeValue.toULongLong(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    outSize += sizeRes;
                }
            }
        }
        size = outSize;
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::containsTileData(OsmAnd::TileId tileId, OsmAnd::ZoomLevel zoom,
    int64_t specification /* = 0 */) const
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto sql = QStringLiteral("SELECT COUNT(*) FROM tiles WHERE x=:x AND y=:y AND z=:z");
        const auto statement =
            prepareStatement(_database, specification > 0 ? sql + QStringLiteral(" AND s=:s") : sql);
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d,%lld existence: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            int64_t count = 0;
            const auto countValue = readStatementValue(statement, 0);
            if (!countValue.isNull())
            {
                bool ok = false;
                const auto countI = countValue.toInt(&ok);
                if (!ok)
                {
                    return false;
                }
                count = static_cast<int64_t>(countI);
            }
            return count > 0;
        }

        return false;
    }
}

bool OsmAnd::TileSqliteDatabase_P::obtainTileTime(
    TileId tileId,
    ZoomLevel zoom,
    int64_t& outTime,
    int64_t specification /* = 0 */) const
{
    if (!isOpened())
    {
        return false;
    }

    if (!isTileTimeSupported())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto sql = QStringLiteral("SELECT time FROM tiles WHERE x=:x AND y=:y AND z=:z");
        const auto statement =
            prepareStatement(_database, specification > 0 ? sql + QStringLiteral(" AND s=:s") : sql);
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d,%lld time: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            int64_t time = 0;
            const auto timeValue = readStatementValue(statement, 0);
            if (!timeValue.isNull())
            {
                bool ok = false;
                const auto timeLL = timeValue.toLongLong(&ok);
                if (!ok)
                {
                    return false;
                }
                time = static_cast<int64_t>(timeLL);
            }
            
            outTime = time;
            return true;
        }
    }

    return false;
}

bool OsmAnd::TileSqliteDatabase_P::retrieveTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    QByteArray& outData,
    int64_t* pOutTime /* = nullptr */) const
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto timeSupported = isTileTimeSupported();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, timeSupported
            ? QStringLiteral("SELECT image, time FROM tiles WHERE x=:x AND y=:y AND z=:z")
            : QStringLiteral("SELECT image FROM tiles WHERE x=:x AND y=:y AND z=:z")
        );
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d",
                tileId.x,
                tileId.y,
                zoom);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d data: %s",
                tileId.x,
                tileId.y,
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            outData = readStatementValue(statement, 0).toByteArray();

            if (timeSupported && pOutTime)
            {
                int64_t time = 0;
                const auto timeValue = readStatementValue(statement, 1);
                if (!timeValue.isNull())
                {
                    bool ok = false;
                    const auto timeLL = timeValue.toLongLong(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    time = static_cast<int64_t>(timeLL);
                }
                *pOutTime = time;
            }
        }
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::retrieveTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    int64_t specification,
    QByteArray& outData,
    int64_t* pOutTime /* = nullptr */,
    int64_t* pOutTimestamp /* = nullptr */) const
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto timeSupported = isTileTimeSupported();
    const auto timestampSupported = isTileTimestampSupported();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, QStringLiteral("SELECT image")
            + (timeSupported ? QStringLiteral(", time") : QStringLiteral(""))
            + (timestampSupported ? QStringLiteral(", timestamp") : QStringLiteral(""))
            + QStringLiteral(" FROM tiles WHERE x=:x AND y=:y AND z=:z AND s=:s"));
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d,%lld data: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            outData = readStatementValue(statement, 0).toByteArray();

            if (timeSupported && pOutTime)
            {
                int64_t time = 0;
                const auto timeValue = readStatementValue(statement, 1);
                if (!timeValue.isNull())
                {
                    bool ok = false;
                    const auto timeLL = timeValue.toLongLong(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    time = static_cast<int64_t>(timeLL);
                }
                *pOutTime = time;
            }

            if (timestampSupported && pOutTimestamp)
            {
                int64_t timestamp = 0;
                const auto timestampValue = readStatementValue(statement, 1 + int(timeSupported));
                if (!timestampValue.isNull())
                {
                    bool ok = false;
                    const auto timestampLL = timestampValue.toLongLong(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    timestamp = static_cast<int64_t>(timestampLL);
                }
                *pOutTimestamp = timestamp;
            }
        }
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::retrieveRasterPayload(
    TileId tileId, ZoomLevel zoom, int64_t specification, TileSqliteDatabase::RasterPayload payload,
    ZoomLevel detailedZoom, const QByteArray& cacheKey, int maxBytes, QByteArray& outData)
{
    if (!isOpened() || zoom < getMinZoom() || zoom > getMaxZoom())
        return false;
    const auto invertedY = isInvertedY();
    const auto invertedZoom = getInvertedZoomValue();
    const auto column = payload == TileSqliteDatabase::RasterPayload::Image
        ? QStringLiteral("image") : QStringLiteral("primitives");

    qint64 rowId;
    qint64 weight;
    {
        QReadLocker lock(&_lock);
        const auto statement = prepareStatement(_database, QStringLiteral(
            "SELECT %1, rowid, weight FROM tiles WHERE x=:x AND y=:y AND z=:z AND s=:s "
            "AND detailed_zoom=:detail AND cache_key=:key AND typeof(%1)='blob' "
            "AND length(%1) BETWEEN 1 AND :max").arg(column));
        if (!statement || !configureStatement(invertedY, invertedZoom, statement, tileId, zoom, specification)
            || !bindStatementParameter(statement, QStringLiteral(":detail"), int(detailedZoom))
            || !bindStatementParameter(statement, QStringLiteral(":key"), cacheKey)
            || !bindStatementParameter(statement, QStringLiteral(":max"), maxBytes))
            return false;
        const auto result = stepStatement(statement);
        if (result < 0)
            LogPrintf(LogSeverityLevel::Error, "Failed to read raster payload for %dx%d@%d: %s",
                tileId.x, tileId.y, zoom, sqlite3_errmsg(_database.get()));
        if (result <= 0)
            return false;
        outData = readStatementValue(statement, 0).toByteArray();
        rowId = sqlite3_column_int64(statement.get(), 1);
        weight = sqlite3_column_int64(statement.get(), 2);
    }
    if (outData.isEmpty())
        return false;
    const auto hour = TileSqliteDatabase::rasterWeightHour(QDateTime::currentMSecsSinceEpoch());
    if ((weight & 0xfffff) == hour)
        return true;

    // Concurrent image and primitives reads may both observe the old weight.
    // Refresh it once and keep the payload usable if another writer holds the database.
    QWriteLocker lock(&_lock);
    const auto update = prepareStatement(_database, QStringLiteral(
        "UPDATE tiles SET weight = (((weight >> 20) + (:hour - (weight & 1048575)) * %1 "
        "+ CASE WHEN :hour > (weight & 1048575) THEN %2 ELSE 0 END) << 20) | :hour "
        "WHERE rowid=:rowid AND cache_key=:key AND weight=:weight")
        .arg(qBound(0, OSMAND_RASTER_CACHE_HOUR_WEIGHT, 1048576))
        .arg(qBound(0, OSMAND_RASTER_CACHE_HIT_WEIGHT, 1048576)));
    if (update && bindStatementParameter(update, QStringLiteral(":rowid"), rowId)
        && bindStatementParameter(update, QStringLiteral(":key"), cacheKey)
        && bindStatementParameter(update, QStringLiteral(":weight"), weight)
        && bindStatementParameter(update, QStringLiteral(":hour"), hour))
        stepStatement(update);
    return true;
}

bool OsmAnd::TileSqliteDatabase_P::obtainTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    void* outData,
    int64_t* pOutTime /* = nullptr */) const
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto timeSupported = isTileTimeSupported();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, timeSupported
            ? QStringLiteral("SELECT image, time FROM tiles WHERE x=:x AND y=:y AND z=:z")
            : QStringLiteral("SELECT image FROM tiles WHERE x=:x AND y=:y AND z=:z")
        );
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d",
                tileId.x,
                tileId.y,
                zoom);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d data: %s",
                tileId.x,
                tileId.y,
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            readStatementValue(statement, 0, outData);

            if (timeSupported && pOutTime)
            {
                int64_t time = 0;
                const auto timeValue = readStatementValue(statement, 1);
                if (!timeValue.isNull())
                {
                    bool ok = false;
                    const auto timeLL = timeValue.toLongLong(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    time = static_cast<int64_t>(timeLL);
                }
                *pOutTime = time;
            }

            return true;
        }
    }

    return false;
}

bool OsmAnd::TileSqliteDatabase_P::obtainTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    void* outData,
    float& minValue,
    float& maxValue) const
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto valueRangeSupported = isTileValueRangeSupported();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, valueRangeSupported
            ? QStringLiteral("SELECT image, minvalue, maxvalue FROM tiles WHERE x=:x AND y=:y AND z=:z")
            : QStringLiteral("SELECT image FROM tiles WHERE x=:x AND y=:y AND z=:z")
        );
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d",
                tileId.x,
                tileId.y,
                zoom);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d data: %s",
                tileId.x,
                tileId.y,
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            readStatementValue(statement, 0, outData);

            if (valueRangeSupported)
            {
                auto sqlValue = readStatementValue(statement, 1);
                if (!sqlValue.isNull())
                {
                    bool ok = false;
                    const auto value = sqlValue.toDouble(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    minValue = static_cast<float>(value);
                }
                sqlValue = readStatementValue(statement, 2);
                if (!sqlValue.isNull())
                {
                    bool ok = false;
                    const auto value = sqlValue.toDouble(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    maxValue = static_cast<float>(value);
                }
            }

            return true;
        }
    }

    return false;
}

bool OsmAnd::TileSqliteDatabase_P::obtainTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    int64_t specification,
    void* outData,
    int64_t* pOutTime /* = nullptr */) const
{
    if (!isOpened())
    {
        return false;
    }

    if (zoom < getMinZoom() || zoom > getMaxZoom())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto timeSupported = isTileTimeSupported();

    {
        QReadLocker scopedLocker(&_lock);

        int res;

        const auto statement = prepareStatement(_database, timeSupported
            ? QStringLiteral("SELECT image, time FROM tiles WHERE x=:x AND y=:y AND z=:z AND s=:s")
            : QStringLiteral("SELECT image FROM tiles WHERE x=:x AND y=:y AND z=:z AND s=:s")
        );
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if ((res = stepStatement(statement)) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to query for %dx%d@%d,%lld data: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (res > 0)
        {
            readStatementValue(statement, 0, outData);

            if (timeSupported && pOutTime)
            {
                int64_t time = 0;
                const auto timeValue = readStatementValue(statement, 1);
                if (!timeValue.isNull())
                {
                    bool ok = false;
                    const auto timeLL = timeValue.toLongLong(&ok);
                    if (!ok)
                    {
                        return false;
                    }
                    time = static_cast<int64_t>(timeLL);
                }
                *pOutTime = time;
            }

            return true;
        }
    }

    return false;
}

bool OsmAnd::TileSqliteDatabase_P::storeTileLocked(
    const std::shared_ptr<sqlite3_stmt>& statement, bool timeSupported, bool& removed)
{
    if (_sizeLimit == 0)
        return stepStatement(statement) >= 0;

    // A limited write must not commit if its eviction fails.
    if (!execStatement(_database, QStringLiteral("BEGIN IMMEDIATE")))
        return false;
    if (stepStatement(statement) >= 0 && enforceSizeLimitLocked(timeSupported, removed)
        && execStatement(_database, QStringLiteral("COMMIT")))
        return true;
    execStatement(_database, QStringLiteral("ROLLBACK"));
    return false;
}

bool OsmAnd::TileSqliteDatabase_P::enforceSizeLimitLocked(bool timeSupported, bool& removed)
{
    const TrimLimits limits(_sizeLimit);
    // Live pages include indexes and overhead. Only scan the payloads if
    // this upper bound exceeds the eviction threshold.
    auto pages = prepareStatement(_database, QStringLiteral(
        "SELECT (page_count - freelist_count) * page_size "
        "FROM pragma_page_count, pragma_freelist_count, pragma_page_size"));
    if (pages && stepStatement(pages) > 0 && readStatementValue(pages, 0).toULongLong() <= limits.thresholdBytes)
        return true;
    pages.reset();

    const bool raster = execStatement(_database,
        QStringLiteral("SELECT primitives, cache_key FROM tiles LIMIT 0"), true);
    const auto order = timeSupported ? QStringLiteral("time, rowid") : QStringLiteral("rowid");
    return trimTilesLocked(limits, order, raster, removed);
}

void OsmAnd::TileSqliteDatabase_P::refreshBoundsAfterStore(ZoomLevel zoom, bool removed, bool updateTileBounds)
{
    if (removed && _updateBoundsAfterEviction)
    {
        refreshBoundsAfterEviction();
        return;
    }
    if (zoom < getMinZoom() || zoom > getMaxZoom())
        recomputeMinMaxZoom();
    if (updateTileBounds)
        recomputeBBox31(zoom);
}

bool OsmAnd::TileSqliteDatabase_P::storeTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    const QByteArray& data,
    int64_t time /* = 0 */)
{
    if (!isOpened())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto timeSupported = isTileTimeSupported();
    bool removed = false;

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(_database, timeSupported
            ? QStringLiteral("INSERT OR REPLACE INTO tiles(x, y, z, image, time) VALUES(:x, :y, :z, :data, :time)")
            : QStringLiteral("INSERT OR REPLACE INTO tiles(x, y, z, image) VALUES(:x, :y, :z, :data)")
        );
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d",
                tileId.x,
                tileId.y,
                zoom);
            return false;
        }
        if (!bindStatementParameter(statement, QStringLiteral(":data"), data))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind data for %dx%d@%d",
                tileId.x,
                tileId.y,
                zoom);
            return false;
        }
        if (timeSupported && !bindStatementParameter(
            statement, QStringLiteral(":time"), QVariant(static_cast<qint64>(time))))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind time for %dx%d@%d",
                tileId.x,
                tileId.y,
                zoom);
            return false;
        }
        
        if (!storeTileLocked(statement, timeSupported, removed))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to store data for %dx%d@%d: %s",
                tileId.x,
                tileId.y,
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    refreshBoundsAfterStore(zoom, removed, true);
    return true;
}

bool OsmAnd::TileSqliteDatabase_P::storeTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    int64_t specification,
    const QByteArray& data,
    int64_t time /* = 0 */,
    int64_t timestamp /* = 0 */,
    float minValue /* = 0 */,
    float maxValue /* = 0 */,
    const RasterTileData* pRasterData /* = nullptr */,
    bool updateTileBounds /* = true */,
    int64_t staticWeight /* = 0 */)
{
    if (pRasterData && (data.isEmpty() || pRasterData->primitives.isEmpty()
        || pRasterData->cacheKey.size() != 32
        || pRasterData->detailedZoom < MinZoomLevel || pRasterData->detailedZoom > MaxZoomLevel))
        return false;
    if (!isOpened())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    const auto timeSupported = isTileTimeSupported();
    const auto timestampSupported = isTileTimestampSupported();

    const auto valueRangeSupported = isTileValueRangeSupported();
    bool removed = false;

    {
        QWriteLocker scopedLocker(&_lock);

        QString head =
            QStringLiteral("INSERT OR REPLACE INTO tiles(x, y, z, s, image");
        QString tail =
            QStringLiteral(") VALUES(:x, :y, :z, :s, :data");
        if (timeSupported)
        {
            head += QStringLiteral(", time");
            tail += QStringLiteral(", :time");
        }
        if (timestampSupported)
        {
            head += QStringLiteral(", timestamp");
            tail += QStringLiteral(", :timestamp");
        }
        if (valueRangeSupported)
        {
            head += QStringLiteral(", minvalue, maxvalue");
            tail += QStringLiteral(", :minvalue, :maxvalue");
        }
        if (pRasterData)
        {
            head += QStringLiteral(", primitives, detailed_zoom, cache_key, weight");
            tail += QStringLiteral(", :primitives, :detailed_zoom, :cache_key, "
                "((:hour * %1 + %2 + :static_weight) << 20) | :hour")
                .arg(qBound(0, OSMAND_RASTER_CACHE_HOUR_WEIGHT, 1048576))
                .arg(qBound(0, OSMAND_RASTER_CACHE_HIT_WEIGHT, 1048576));
        }
        const auto statement = prepareStatement(_database, head + tail + QStringLiteral(")"));
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if (!bindStatementParameter(statement, QStringLiteral(":data"), data))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind data for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if (pRasterData && (!bindStatementParameter(statement, QStringLiteral(":primitives"), pRasterData->primitives)
            || !bindStatementParameter(statement, QStringLiteral(":detailed_zoom"), int(pRasterData->detailedZoom))
            || !bindStatementParameter(statement, QStringLiteral(":cache_key"), pRasterData->cacheKey)
            || !bindStatementParameter(statement, QStringLiteral(":hour"), TileSqliteDatabase::rasterWeightHour(time))
            || !bindStatementParameter(statement, QStringLiteral(":static_weight"),
                static_cast<qint64>(staticWeight))))
            return false;
        if (timeSupported && !bindStatementParameter(
            statement, QStringLiteral(":time"), QVariant(static_cast<qint64>(time))))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind time for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if (timestampSupported && !bindStatementParameter(
            statement, QStringLiteral(":timestamp"), QVariant(static_cast<qint64>(timestamp))))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind timestamp for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if (valueRangeSupported && !bindStatementParameter(
            statement, QStringLiteral(":minvalue"), QVariant(static_cast<double>(minValue))))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind minvalue for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if (valueRangeSupported && !bindStatementParameter(
            statement, QStringLiteral(":maxvalue"), QVariant(static_cast<double>(maxValue))))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind maxvalue for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        
        if (!storeTileLocked(statement, timeSupported, removed))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to store data for %dx%d@%d,%lld: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    refreshBoundsAfterStore(zoom, removed, updateTileBounds);
    return true;
}

bool OsmAnd::TileSqliteDatabase_P::updateTileTimestamp(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    int64_t specification,
    int64_t timestamp)
{
    if (!isOpened())
    {
        return false;
    }

    if (!isTileTimestampSupported())
        return false;

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(_database,
            QStringLiteral("UPDATE tiles SET timestamp=:timestamp WHERE x=:x AND y=:y AND z=:z AND s=:s"));
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        if (!bindStatementParameter(
            statement, QStringLiteral(":timestamp"), QVariant(static_cast<qint64>(timestamp))))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to bind timestamp for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }
        
        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to update timestamp for %dx%d@%d,%lld: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::updateTileDataFrom(
    const QString& dbFilePath,
    const QString* specName /* = nullptr */)
{
    if (!isOpened())
    {
        return false;
    }

    const auto timeSupported = isTileTimeSupported();

    {
        QWriteLocker scopedLocker(&_lock);

        // This import path only copies image/time; raster companion columns must stay in sync.
        if (execStatement(_database, QStringLiteral("SELECT primitives FROM tiles LIMIT 0"), true))
            return false;

        const auto statement = prepareStatement(_database, QStringLiteral("ATTACH DATABASE :importdb AS importdb"));
        if (!statement
            || !bindStatementParameter(statement, QStringLiteral(":importdb"), dbFilePath)
            || stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to attach database %s: %s",
                qPrintable(dbFilePath),
                sqlite3_errmsg(_database.get()));
            return false;
        }
        if (!execStatement(_database, QStringLiteral("BEGIN")))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to begin update from %s: %s",
                qPrintable(dbFilePath),
                sqlite3_errmsg(_database.get()));
            return false;
        }

        if (timeSupported)
        {
            const auto sql = QStringLiteral(
                "UPDATE tiles SET image=external.image, time=external.time FROM (SELECT x, y, z, ")
                + (specName ? *specName + QStringLiteral(", image, time") : QStringLiteral("image, time"))
                + QStringLiteral(" FROM importdb.tiles) AS external WHERE"
                    " tiles.x=external.x AND"
                    " tiles.y=external.y AND"
                    " tiles.z=external.z AND")
                + (specName
                    ? QStringLiteral(" tiles.s=external.") + *specName + QStringLiteral(" AND ")
                    : QStringLiteral(" "))
                + QStringLiteral("tiles.time<=external.time");
            if (!execStatement(_database, sql))
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to update tile data from %s: %s",
                    qPrintable(dbFilePath),
                    sqlite3_errmsg(_database.get()));
                return false;
            }
        }

        const auto sqlMode = timeSupported ? QStringLiteral("IGNORE") : QStringLiteral("REPLACE");
        const auto sqlHead = specName
            ? QStringLiteral("INSERT OR ") + sqlMode + QStringLiteral(" INTO tiles(x, y, z, s, image")
            : QStringLiteral("INSERT OR ") + sqlMode + QStringLiteral(" INTO tiles(x, y, z, image");
        const auto sqlTail = specName
            ? QStringLiteral("SELECT x, y, z, ") + *specName + QStringLiteral(", image")
            : QStringLiteral("SELECT x, y, z, image");
  
        const auto sql = sqlHead + (timeSupported ? QStringLiteral(", time) ") : QStringLiteral(") ")) +
            sqlTail + (timeSupported
                ? QStringLiteral(", time FROM importdb.tiles")
                : QStringLiteral(" FROM importdb.tiles"));
        if (!execStatement(_database, sql))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to append tile data from %s: %s",
                qPrintable(dbFilePath),
                sqlite3_errmsg(_database.get()));
            return false;
        }
        
        if (!execStatement(_database, QStringLiteral("COMMIT")))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to commit updates from %s: %s",
                qPrintable(dbFilePath),
                sqlite3_errmsg(_database.get()));
            return false;
        }
        if (!execStatement(_database, QStringLiteral("DETACH importdb")))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to detach database %s: %s",
                qPrintable(dbFilePath),
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    recomputeMinMaxZoom();
    recomputeBBoxes31();

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeTileData(
    OsmAnd::TileId tileId,
    OsmAnd::ZoomLevel zoom,
    int64_t specification /* = 0 */)
{
    if (!isOpened())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        const auto sql = QStringLiteral("DELETE FROM tiles WHERE x=:x AND y=:y AND z=:z");
        const auto statement =
            prepareStatement(_database, specification > 0 ? sql + QStringLiteral(" AND s=:s") : sql);
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, tileId, zoom, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for %dx%d@%d,%lld",
                tileId.x,
                tileId.y,
                zoom,
                specification);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for %dx%d@%d,%lld: %s",
                tileId.x,
                tileId.y,
                zoom,
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }
    
    recomputeMinMaxZoom();
    recomputeBBox31(zoom);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeTilesData(
    QList<TileId>& tileIds,
    ZoomLevel zoom,
    int64_t specification /* = 0 */)
{
    if (tileIds.isEmpty())
    {
        return true;
    }
    
    if (!isOpened())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        QList<TileId> tileIdsBuff;
        for (auto& tileId : tileIds)
        {
            tileIdsBuff.push_back(tileId);
            // Keep the OR expression below SQLite's default depth limit of 1000.
            if (tileIdsBuff.size() >= 500 || tileId == tileIds.last())
            {
                auto sql = QStringLiteral("DELETE FROM tiles WHERE (");
                for (int i = 0; i < tileIdsBuff.size(); i++)
                {
                    if (i > 0)
                    {
                        sql.append(QStringLiteral(" OR "));
                    }
                    sql.append(QStringLiteral("(x=:x%1 AND y=:y%1)").arg(i));
                }
                sql.append(QStringLiteral(") AND z=:z"));

                const auto statement =
                    prepareStatement(_database, specification > 0 ? sql + QStringLiteral(" AND s=:s") : sql);
                if (!statement || !configureStatement(
                    invertedY, invertedZoomValue, statement, tileIdsBuff, zoom, specification))
                {
                    LogPrintf(
                        LogSeverityLevel::Error,
                        "Failed to configure query for %dx%d@%d,%lld",
                        tileId.x,
                        tileId.y,
                        zoom,
                        specification);
                    return false;
                }

                if (stepStatement(statement) < 0)
                {
                    LogPrintf(
                        LogSeverityLevel::Error,
                        "Failed to remove data for %dx%d@%d,%lld: %s",
                        tileId.x,
                        tileId.y,
                        zoom,
                        specification,
                        sqlite3_errmsg(_database.get()));
                    return false;
                }
                tileIdsBuff.clear();
            }
        }
    }

    recomputeMinMaxZoom();
    recomputeBBox31(zoom);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeTilesData()
{
    if (!isOpened())
    {
        return false;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles")
        );
        if (!statement || stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data: %s",
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    refreshBoundsAfterEviction();

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeTilesData(ZoomLevel zoom)
{
    if (!isOpened())
    {
        return false;
    }

    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles WHERE z=:z")
        );
        if (!statement || !configureStatement(invertedZoomValue, statement, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for @%d",
                zoom);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for @%d: %s",
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    recomputeMinMaxZoom();
    recomputeBBox31(zoom);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeBiggerTilesData(ZoomLevel zoom)
{
    if (!isOpened())
    {
        return false;
    }

    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles WHERE z<:z")
        );
        if (!statement || !configureStatement(invertedZoomValue, statement, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for @%d",
                zoom);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for @%d: %s",
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    recomputeMinMaxZoom();
    recomputeBBox31(zoom);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeSpecificTilesData(int64_t specification)
{
    if (!isOpened())
    {
        return false;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles WHERE s=:s")
        );
        if (!statement || !configureStatementSpecification(statement, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for @%lld",
                specification);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for @%lld: %s",
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    recomputeMinMaxZoom();
    recomputeBBoxes31();

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removePreviousTilesData(int64_t specification)
{
    if (!isOpened())
    {
        return false;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles WHERE s<:s")
        );
        if (!statement || !configureStatementSpecification(statement, specification))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for @%lld",
                specification);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for @%lld: %s",
                specification,
                sqlite3_errmsg(_database.get()));
            return false;
        }
        if (sqlite3_changes(_database.get()) == 0)
            return true;
    }

    recomputeMinMaxZoom();
    recomputeBBoxes31();

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::trimTilesLocked(
    const TrimLimits& limits, const QString& order,
    bool raster, bool& removed, bool updateRasterSize)
{
    const auto bytes = raster
        ? QStringLiteral("COALESCE(length(image),0) + COALESCE(length(primitives),0)"
            " + COALESCE(length(cache_key),0)")
        : QStringLiteral("COALESCE(length(image),0)");
    auto total = prepareStatement(_database,
        QStringLiteral("SELECT COALESCE(SUM(%1), 0) FROM tiles").arg(bytes));
    if (!total || stepStatement(total) <= 0)
        return false;
    auto size = readStatementValue(total, 0).toULongLong();
    total.reset();
    if (size > limits.thresholdBytes)
    {
        auto victims = prepareStatement(_database, QStringLiteral("SELECT rowid, %1 FROM tiles ORDER BY ")
            .arg(bytes) + order);
        if (!victims)
            return false;
        QStringList rows;
        while (size > limits.targetBytes)
        {
            if (stepStatement(victims) <= 0)
                return false;
            rows.append(QString::number(readStatementValue(victims, 0).toLongLong()));
            size -= qMin(size, readStatementValue(victims, 1).toULongLong());
        }
        victims.reset();
        // Keep SQL statements bounded even for caches containing many tiny tiles.
        for (int i = 0; i < rows.size(); i += 256)
        {
            const auto batch = rows.mid(i, 256);
            if (!execStatement(_database, QStringLiteral("DELETE FROM tiles WHERE rowid IN (%1)")
                .arg(batch.join(QStringLiteral(",")))) || sqlite3_changes(_database.get()) != batch.size())
                return false;
        }
        removed = true;
    }
    return !updateRasterSize || execStatement(_database,
        QStringLiteral("UPDATE raster_tile_size SET size=%1,added=0 WHERE id=1").arg(size));
}

bool OsmAnd::TileSqliteDatabase_P::trimToSize(
    uint64_t maxBytes, uint64_t checkIntervalBytes /* = 0 */)
{
    if (!isOpened())
        return false;
    const TrimLimits limits(maxBytes);
    const auto order = isTileTimestampSupported() ? QStringLiteral("timestamp, rowid")
        : (isTileTimeSupported() ? QStringLiteral("time, rowid") : QStringLiteral("rowid"));
    bool removed = false;
    {
        QWriteLocker lock(&_lock);
        const bool raster = execStatement(_database,
            QStringLiteral("SELECT primitives, cache_key FROM tiles LIMIT 0"), true);
        bool tracked = false;
        if (raster)
        {
            auto accounting = prepareStatement(_database,
                QStringLiteral("SELECT size,added FROM raster_tile_size WHERE id=1"), true);
            tracked = accounting && stepStatement(accounting) > 0;
            if (tracked && sqlite3_column_type(accounting.get(), 0) == SQLITE_INTEGER
                && sqlite3_column_type(accounting.get(), 1) == SQLITE_INTEGER)
            {
                const auto size = sqlite3_column_int64(accounting.get(), 0);
                const auto added = sqlite3_column_int64(accounting.get(), 1);
                if (size >= 0 && added >= 0 && uint64_t(size) <= limits.thresholdBytes
                    && (uint64_t(added) <= limits.thresholdBytes - uint64_t(size)
                        || uint64_t(added) < checkIntervalBytes))
                    return true;
            }
        }
        // Reconcile and reset the shared counter in the same write transaction as
        // eviction, so concurrent connections cannot lose newly accounted writes.
        if (!execStatement(_database, QStringLiteral("BEGIN IMMEDIATE")))
            return false;
        const bool trimmed = trimTilesLocked(limits,
            raster ? QStringLiteral("weight, rowid") : order, raster, removed, tracked);
        if (!trimmed || !execStatement(_database, QStringLiteral("COMMIT")))
        {
            execStatement(_database, QStringLiteral("ROLLBACK"));
            return false;
        }
    }
    if (removed)
        refreshBoundsAfterEviction();
    return true;
}

void OsmAnd::TileSqliteDatabase_P::refreshBoundsAfterEviction()
{
    if (_updateBoundsAfterEviction)
    {
        recomputeMinMaxZoom();
        recomputeBBoxes31();
    }
}

bool OsmAnd::TileSqliteDatabase_P::removeOlderTilesData(int64_t time)
{
    if (!isOpened())
    {
        return false;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles WHERE time<:time")
        );
        if (!statement || !configureStatement(statement, time))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for @%lld",
                time);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for @%lld: %s",
                time,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    refreshBoundsAfterEviction();

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeTilesData(AreaI bbox31, bool strict /* = true */ )
{
    if (!isOpened())
    {
        return false;
    }

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        for (int zoom = ZoomLevel::MinZoomLevel; zoom <= ZoomLevel::MaxZoomLevel; zoom++)
        {
            const auto shift = ZoomLevel31 - zoom;
            const AreaI bbox(
                (bbox31.top() >> shift) + (strict ? 1 : 0),
                (bbox31.left() >> shift) + (strict ? 1 : 0),
                (bbox31.bottom() >> shift) + (strict ? 0 : 1),
                (bbox31.right() >> shift) + (strict ? 0 : 1)
            );

            const auto statement = prepareStatement(
                _database,
                QStringLiteral("DELETE FROM tiles WHERE y>=:t AND x>=:l AND y<=:b AND x<=:r AND z=:z")
            );
            if (!statement || configureStatement(invertedY, invertedZoomValue,
                statement, bbox, static_cast<ZoomLevel>(zoom)))
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to configure query for [%d, %d, %d, %d]@%d",
                    bbox.top(), bbox.left(), bbox.bottom(), bbox.right(),
                    zoom);
                return false;
            }
            
            if (stepStatement(statement) < 0)
            {
                LogPrintf(
                    LogSeverityLevel::Error,
                    "Failed to remove data for [%d, %d, %d, %d]@%d: %s",
                    bbox.top(), bbox.left(), bbox.bottom(), bbox.right(),
                    zoom,
                    sqlite3_errmsg(_database.get()));
                return false;
            }
        }
    }

    recomputeMinMaxZoom();
    recomputeBBoxes31();

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::removeTilesData(AreaI bbox31, ZoomLevel zoom, bool strict /* = true */)
{
    if (!isOpened())
    {
        return false;
    }

    const auto shift = ZoomLevel31 - zoom;
    const AreaI bbox(
        (bbox31.top() >> shift) + (strict ? 1 : 0),
        (bbox31.left() >> shift) + (strict ? 1 : 0),
        (bbox31.bottom() >> shift) + (strict ? 0 : 1),
        (bbox31.right() >> shift) + (strict ? 0 : 1)
    );

    bool invertedY = isInvertedY();
    int invertedZoomValue = getInvertedZoomValue();

    {
        QWriteLocker scopedLocker(&_lock);

        const auto statement = prepareStatement(
            _database,
            QStringLiteral("DELETE FROM tiles WHERE y>=:t AND x>=:l AND y<=:b AND x<=:r AND z=:z")
        );
        if (!statement || !configureStatement(invertedY, invertedZoomValue, statement, bbox, zoom))
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to configure query for [%d, %d, %d, %d]@%d",
                bbox.top(), bbox.left(), bbox.bottom(), bbox.right(),
                zoom);
            return false;
        }

        if (stepStatement(statement) < 0)
        {
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to remove data for [%d, %d, %d, %d]@%d: %s",
                bbox.top(), bbox.left(), bbox.bottom(), bbox.right(),
                zoom,
                sqlite3_errmsg(_database.get()));
            return false;
        }
    }

    recomputeMinMaxZoom();
    recomputeBBox31(zoom);

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::compact()
{
    if (!isOpened())
    {
        return false;
    }

    {
        QWriteLocker scopedLocker(&_lock);

        if (!vacuum(_database))
        {
            return false;
        }
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::configureStatement(
        bool invertedY,
        int invertedZoomValue,
        const std::shared_ptr<sqlite3_stmt>& statement,
        OsmAnd::AreaI bbox,
        OsmAnd::ZoomLevel zoom) const
{
    auto t = bbox.top();
    auto l = bbox.left();
    auto b = bbox.bottom();
    auto r = bbox.right();

    if (invertedY)
    {
        t = (1 << zoom) - 1 - t;
        b = (1 << zoom) - 1 - b;

        qSwap(t, b);
    }

    return configureStatement(invertedZoomValue, statement, zoom)
        && bindStatementParameter(statement, QStringLiteral(":t"), t)
        && bindStatementParameter(statement, QStringLiteral(":l"), l)
        && bindStatementParameter(statement, QStringLiteral(":b"), b)
        && bindStatementParameter(statement, QStringLiteral(":r"), r);
}

bool OsmAnd::TileSqliteDatabase_P::configureStatement(
        bool invertedY,
        int invertedZoomValue,
        const std::shared_ptr<sqlite3_stmt>& statement,
        OsmAnd::TileId tileId,
        OsmAnd::ZoomLevel zoom,
        const int64_t specification /*= 0*/) const
{
    if (invertedY)
    {
        tileId.y = (1 << zoom) - 1 - tileId.y;
    }

    return configureStatement(invertedZoomValue, statement, zoom)
        && bindStatementParameter(statement, QStringLiteral(":x"), tileId.x)
        && bindStatementParameter(statement, QStringLiteral(":y"), tileId.y)
        && (specification == 0
            || bindStatementParameter(statement, QStringLiteral(":s"), static_cast<qlonglong>(specification)));
}

bool OsmAnd::TileSqliteDatabase_P::configureStatement(
        bool invertedY,
        int invertedZoomValue,
        const std::shared_ptr<sqlite3_stmt>& statement,
        QList<TileId>& tileIds,
        OsmAnd::ZoomLevel zoom,
        const int64_t specification /*= 0*/) const
{
    bool res = configureStatement(invertedZoomValue, statement, zoom);
    int i = 0;
    for (auto& tileId : tileIds)
    {
        if (invertedY)
        {
            tileId.y = (1 << zoom) - 1 - tileId.y;
        }

        if (!(bindStatementParameter(statement, QStringLiteral(":x%1").arg(i), tileId.x)
                && bindStatementParameter(statement, QStringLiteral(":y%1").arg(i), tileId.y)))
            res = false;
        i++;
    }

    res = res && (specification == 0
        || bindStatementParameter(statement, QStringLiteral(":s"), static_cast<qlonglong>(specification)));
    
    return res;
}

bool OsmAnd::TileSqliteDatabase_P::configureStatement(
        int invertedZoomValue,
        const std::shared_ptr<sqlite3_stmt>& statement,
        OsmAnd::ZoomLevel zoom) const
{
    if (invertedZoomValue > 0)
    {
        zoom = static_cast<ZoomLevel>(invertedZoomValue - zoom);
    }

    return bindStatementParameter(statement, QStringLiteral(":z"), static_cast<int>(zoom));
}

bool OsmAnd::TileSqliteDatabase_P::configureStatementSpecification(
        const std::shared_ptr<sqlite3_stmt>& statement,
        int64_t specification) const
{
    return bindStatementParameter(statement, QStringLiteral(":s"), static_cast<qlonglong>(specification));
}

bool OsmAnd::TileSqliteDatabase_P::configureStatement(
        const std::shared_ptr<sqlite3_stmt>& statement,
        int64_t time) const
{
    return bindStatementParameter(statement, QStringLiteral(":time"), static_cast<qlonglong>(time));
}

std::shared_ptr<sqlite3_stmt> OsmAnd::TileSqliteDatabase_P::prepareStatement(
    const std::shared_ptr<sqlite3>& db,
    QString sql,
    bool suppressErrorLogging /* = false */)
{
    sqlite3_stmt* pStatement = nullptr;
    const auto res = sqlite3_prepare16_v2(db.get(), sql.utf16(), -1, &pStatement, nullptr);
    const std::shared_ptr<sqlite3_stmt> statement(pStatement, sqlite3_finalize);
    if (res != SQLITE_OK)
    {
        if (!suppressErrorLogging)
            LogPrintf(
                LogSeverityLevel::Error,
                "Failed to prepare statement from '%s': %s (%s)",
                qPrintable(sql),
                sqlite3_errmsg(db.get()),
                sqlite3_errstr(res)
            );

        return nullptr;
    }
    return statement;
}

QVariant OsmAnd::TileSqliteDatabase_P::readStatementValue(
    const std::shared_ptr<sqlite3_stmt>& statement,
    int index,
    void* data /* = nullptr */)
{
    switch (sqlite3_column_type(statement.get(), index))
    {
        case SQLITE_BLOB:
            if (data)
            {
                memcpy(data,
                    static_cast<const char *>(sqlite3_column_blob(statement.get(), index)),
                    sqlite3_column_bytes(statement.get(), index));
                return QVariant(true);
            }
            else
                return QByteArray(
                    static_cast<const char *>(sqlite3_column_blob(statement.get(), index)),
                    sqlite3_column_bytes(statement.get(), index));
        case SQLITE_INTEGER:
            return sqlite3_column_int64(statement.get(), index);
        case SQLITE_FLOAT:
            return sqlite3_column_double(statement.get(), index);
        case SQLITE_NULL:
            return QVariant();
        default:
            return QString(
                reinterpret_cast<const QChar *>(sqlite3_column_text16(statement.get(), index)),
                sqlite3_column_bytes16(statement.get(), index) / sizeof(QChar));
    }
}

bool OsmAnd::TileSqliteDatabase_P::bindStatementParameter(
    const std::shared_ptr<sqlite3_stmt>& statement,
    QString name,
    QVariant value)
{
    const auto index = sqlite3_bind_parameter_index(statement.get(), name.toUtf8().constData());
    if (index == 0)
    {
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to resolve parameter '%s'",
            qPrintable(name)
        );
        return false;
    }

    return bindStatementParameter(statement, index, value);
}

bool OsmAnd::TileSqliteDatabase_P::bindStatementParameter(
    const std::shared_ptr<sqlite3_stmt>& statement,
    int index,
    QVariant value)
{
    int res;
    switch (value.userType())
    {
        case QVariant::ByteArray:
        {
            const auto data = static_cast<const QByteArray*>(value.constData());
            res = sqlite3_bind_blob(statement.get(), index, data->constData(), data->size(), SQLITE_STATIC);
            break;
        }
        case QVariant::Int:
        case QVariant::Bool:
            res = sqlite3_bind_int(statement.get(), index, value.toInt());
            break;
        case QVariant::Double:
            res = sqlite3_bind_double(statement.get(), index, value.toDouble());
            break;
        case QVariant::UInt:
        case QVariant::LongLong:
            res = sqlite3_bind_int64(statement.get(), index, value.toLongLong());
            break;
        case QVariant::DateTime:
        {
            const auto dateTime = value.toDateTime();
            const auto str = dateTime.toString(Qt::ISODateWithMs);
            res = sqlite3_bind_text16(statement.get(), index, str.utf16(), str.size() * sizeof(QChar), SQLITE_TRANSIENT);
            break;
        }
        case QVariant::Time:
        {
            const auto time = value.toTime();
            const auto str = time.toString(u"hh:mm:ss.zzz");
            res = sqlite3_bind_text16(statement.get(), index, str.utf16(), str.size() * sizeof(QChar), SQLITE_TRANSIENT);
            break;
        }
        case QVariant::String:
        {
            // lifetime of string == lifetime of its qvariant
            const auto pStr = static_cast<const QString*>(value.constData());
            res = sqlite3_bind_text16(statement.get(), index, pStr->utf16(), pStr->size() * sizeof(QChar), SQLITE_STATIC);
            break;
        }
        default:
        {
            const auto str = value.toString();
            // SQLITE_TRANSIENT makes sure that sqlite buffers the data
            res = sqlite3_bind_text16(statement.get(), index, str.utf16(), str.size() * sizeof(QChar), SQLITE_TRANSIENT);
            break;
        }
    }
    if (res != SQLITE_OK)
    {
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to bind parameter #%d value '%s'",
            index,
            qPrintable(value.toString())
        );

        return false;
    }

    return true;
}

int OsmAnd::TileSqliteDatabase_P::stepStatement(const std::shared_ptr<sqlite3_stmt>& statement)
{
    switch(sqlite3_step(statement.get()))
    {
        case SQLITE_ROW:
            return 1;
        case SQLITE_DONE:
            return 0;
        default:
            return -1;
    }
}

bool OsmAnd::TileSqliteDatabase_P::execStatement(
    const std::shared_ptr<sqlite3>& db, QString sql, bool suppressErrorLogging /* = false */)
{
    const auto statement = prepareStatement(db, sql, suppressErrorLogging);
    return statement && stepStatement(statement) >= 0;
}

std::shared_ptr<OsmAnd::TileSqliteDatabase_P::Meta> OsmAnd::TileSqliteDatabase_P::readMeta(
    const std::shared_ptr<sqlite3>& db)
{
    int res;

    const auto statement = prepareStatement(db,
        QStringLiteral("SELECT name FROM sqlite_master WHERE type='table' AND name='info'"));
    if (!statement || (res = stepStatement(statement)) < 0)
    {
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to check table presence: %s",
            sqlite3_errmsg(db.get()));

        return nullptr;
    }

    if (res < 1)
        return nullptr;

    const auto selectStatement = prepareStatement(db, QStringLiteral("SELECT * FROM info LIMIT 1"), true);
    if (!selectStatement)
        return nullptr;

    const auto meta = std::make_shared<Meta>();

    while ((res = stepStatement(selectStatement)) > 0)
    {
        for (auto fieldIndex = 0, fieldsCount = sqlite3_data_count(selectStatement.get()); fieldIndex < fieldsCount; fieldIndex++)
        {
            const auto fieldName = QString::fromUtf16(
                reinterpret_cast<const ushort*>(sqlite3_column_name16(selectStatement.get(), fieldIndex))
            );
            const auto fieldValue = readStatementValue(selectStatement, fieldIndex);

            meta->values.insert(fieldName, fieldValue);
        }
    }
    if (res < 0)
    {
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to query 'info' table: %s",
            sqlite3_errmsg(db.get()));

        return nullptr;
    }

    return meta;
}

bool OsmAnd::TileSqliteDatabase_P::writeMeta(
    const std::shared_ptr<sqlite3>& db,
    const OsmAnd::TileSqliteDatabase_P::Meta& meta)
{
    if (!execStatement(db, QStringLiteral("BEGIN IMMEDIATE")))
        return false;
    if (replaceMetaTable(db, meta) && execStatement(db, QStringLiteral("COMMIT")))
        return true;
    execStatement(db, QStringLiteral("ROLLBACK"));
    return false;
}

bool OsmAnd::TileSqliteDatabase_P::replaceMetaTable(
    const std::shared_ptr<sqlite3>& db,
    const OsmAnd::TileSqliteDatabase_P::Meta& meta)
{
    if (!execStatement(db, QStringLiteral("DROP TABLE IF EXISTS info")))
    {   
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to drop 'info' table: %s",
            sqlite3_errmsg(db.get()));
        return false;
    }

    auto typedColumns = QStringList();
    for (auto citEntry = meta.values.cbegin(); citEntry != meta.values.cend(); ++citEntry)
    {
        typedColumns.append(QStringLiteral("%1 TEXT").arg(citEntry.key()));
    }

    if (!execStatement(db, QStringLiteral("CREATE TABLE info (%1)").arg(typedColumns.join(QStringLiteral(", ")))))
    {   
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to create 'info' table: %s",
            sqlite3_errmsg(db.get()));
        return false;
    }

    auto columns = QStringList();
    auto values = QStringList();
    auto valuePlaceholders = QStringList();
    for (auto citEntry = meta.values.cbegin(); citEntry != meta.values.cend(); ++citEntry)
    {
        columns.append(citEntry.key());
        values.append(citEntry.value().toString());
        valuePlaceholders.append(QStringLiteral("?"));
    }

    const auto insertStatement = prepareStatement(
        db,
        QStringLiteral("INSERT INTO info (%1) VALUES (%2)")
            .arg(columns.join(QStringLiteral(", ")))
            .arg(valuePlaceholders.join(QStringLiteral(", ")))
    );
    if (!insertStatement)
    {
        return false;
    }
    int bindStatementParameterIndex = 1;
    for (auto citValue = values.cbegin(); citValue != values.cend(); ++citValue, bindStatementParameterIndex++)
    {
        bindStatementParameter(insertStatement, bindStatementParameterIndex, *citValue);
    }
    if (stepStatement(insertStatement) < 0)
    {   
        LogPrintf(
            LogSeverityLevel::Error,
            "Failed to insert into 'info' table: %s",
            sqlite3_errmsg(db.get()));
        return false;
    }

    return true;
}

bool OsmAnd::TileSqliteDatabase_P::vacuum(const std::shared_ptr<sqlite3>& db)
{
    return execStatement(db, QStringLiteral("VACUUM"));
}
