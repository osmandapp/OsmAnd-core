#include "VectorLineArrowsProvider_P.h"
#include "VectorLineArrowsProvider.h"

#include "MapDataProviderHelpers.h"
#include "MapMarker.h"

namespace
{
    bool sameArrowValue(float a, float b)
    {
        return a == b || (qIsNaN(a) && qIsNaN(b));
    }
}

OsmAnd::VectorLineArrowsProvider_P::VectorLineArrowsProvider_P(
    VectorLineArrowsProvider* const owner_,
    const std::shared_ptr<VectorLinesCollection>& collection)
	: _linesCollection(collection)
	, _markersCollection(std::make_shared<MapMarkersCollection>())
	, owner(owner_)
{
}

OsmAnd::VectorLineArrowsProvider_P::~VectorLineArrowsProvider_P()
{
    for (const auto& line : _linesCollection->getLines())
        line->updatedObservable.detach(reinterpret_cast<IObservable::Tag>(this));
}

void OsmAnd::VectorLineArrowsProvider_P::init()
{
    const auto selfWeak = std::weak_ptr<VectorLineArrowsProvider_P>(shared_from_this());
    for (const auto& line : _linesCollection->getLines())
    {
        line->updatedObservable.attach(reinterpret_cast<IObservable::Tag>(this),
            [selfWeak]
            (const VectorLine* const vectorLine)
            {
                const auto self = selfWeak.lock();
                if (self)
                    self->rebuildArrows();
            });
    }
    rebuildArrows();
}

void OsmAnd::VectorLineArrowsProvider_P::removeLineMarkers(int lineId)
{
    QWriteLocker scopedLocker(&_markersLock);
    if (_markersCollection->getMarkersCountByGroupId(lineId) == 0)
        return;
    _markersCollection->removeMarkersByGroupId(lineId);
    publishProvidedDataKeys();
    scopedLocker.unlock();
    arrowsChanged.notify();
}

void OsmAnd::VectorLineArrowsProvider_P::removeAllMarkers()
{
    QWriteLocker scopedLocker(&_markersLock);
    if (_providedDataKeys.isEmpty())
        return;
    _markersCollection->removeAllMarkers();
    publishProvidedDataKeys();
    scopedLocker.unlock();
    arrowsChanged.notify();
}

void OsmAnd::VectorLineArrowsProvider_P::rebuildArrows()
{
    QWriteLocker scopedLocker(&_markersLock);
    bool keysChanged = false;
    bool propertiesChanged = false;
    const auto markerKey = reinterpret_cast<MapMarker::OnSurfaceIconKey>(1);

    for (const auto& line : _linesCollection->getLines())
    {
        if (!line)
            continue;

        int lineId = line->lineId;
        const int previousCount = _markersCollection->getMarkersCountByGroupId(lineId);
        if (line->isHidden())
        {
            if (previousCount > 0)
            {
                _markersCollection->removeMarkersByGroupId(lineId);
                keysChanged = true;
            }
            continue;
        }

        const auto& symbolsData = line->getArrowsOnPath();
/*
#if defined(OSMAND_TARGET_OS_macosx) || defined(OSMAND_TARGET_OS_ios)
        int baseOrder = -206000;
#else
        int baseOrder = -599000;
#endif
*/
        int baseOrder = line->baseOrder - 100;

        int i = 0;
        for (const auto& symbolInfo : symbolsData)
        {
            const auto start = line->getStartingDistance() + line->getArrowStartingGap();
            const bool hidden = symbolInfo.distance < start;
            const float direction = line->pathIconOnSurface
                ? OsmAnd::Utilities::normalizedAngleDegrees(symbolInfo.direction) : 0.0f;
            int markerId = i++;
            const auto& marker = _markersCollection->getMarkerById(markerId, lineId);
            if (marker)
            {
                if (marker->isHidden() == hidden && marker->getPosition() == symbolInfo.position31
                    && sameArrowValue(marker->getHeight(), symbolInfo.elevation)
                    && sameArrowValue(marker->getElevationScaleFactor(), symbolInfo.elevationScaleFactor)
                    && marker->getAdjustElevationToVectorObject()
                    && (!line->pathIconOnSurface || sameArrowValue(marker->getOnMapSurfaceIconDirection(markerKey), direction)))
                    continue;

                propertiesChanged = true;
                marker->setIsHidden(hidden);
                marker->setPosition(symbolInfo.position31);
                marker->setHeight(symbolInfo.elevation);
                marker->setElevationScaleFactor(symbolInfo.elevationScaleFactor);
                marker->setAdjustElevationToVectorObject(true);
                if (line->pathIconOnSurface)
                    marker->setOnMapSurfaceIconDirection(markerKey, direction);
            }
            else
            {
                OsmAnd::MapMarkerBuilder builder;
                const auto pointImage = SingleSkImage(line->getPointImage());
                if (line->pathIconOnSurface)
                    builder.addOnMapSurfaceIcon(markerKey, pointImage);
                else
                    builder.setPinIcon(pointImage);
                
                builder.setMarkerId(markerId);
                builder.setGroupId(lineId);
                builder.setUpdateAfterCreated(true);
                builder.setBaseOrder(baseOrder);
                builder.setIsHidden(hidden);
                builder.setPosition(symbolInfo.position31);
                builder.setHeight(symbolInfo.elevation);
                builder.setElevationScaleFactor(symbolInfo.elevationScaleFactor);
                builder.setIsAccuracyCircleVisible(false);
                const auto newMarker = builder.buildAndAddToCollection(_markersCollection);
                newMarker->setAdjustElevationToVectorObject(true);
                if (line->pathIconOnSurface)
                    newMarker->setOnMapSurfaceIconDirection(markerKey, direction);
                keysChanged = true;
            }
        }
        for (int markerId = i; markerId < previousCount; markerId++)
        {
            _markersCollection->removeMarkerById(markerId, lineId);
            keysChanged = true;
        }
    }
    if (keysChanged)
        publishProvidedDataKeys();
    scopedLocker.unlock();
    if (keysChanged || propertiesChanged)
        arrowsChanged.notify();
}

// Called with _markersLock held for writing, after the full batch of marker changes.
void OsmAnd::VectorLineArrowsProvider_P::publishProvidedDataKeys()
{
    auto keys = _markersCollection->getProvidedDataKeys();
    QMutexLocker scopedLocker(&_providedDataKeysMutex);
    _providedDataKeys.swap(keys);
}

QList<OsmAnd::IMapKeyedSymbolsProvider::Key> OsmAnd::VectorLineArrowsProvider_P::getProvidedDataKeys() const
{
    QMutexLocker scopedLocker(&_providedDataKeysMutex);
    return _providedDataKeys;
}

bool OsmAnd::VectorLineArrowsProvider_P::obtainData(
    const IMapDataProvider::Request& request,
    std::shared_ptr<IMapDataProvider::Data>& outData)
{
    QReadLocker scopedLocker(&_markersLock);

    return _markersCollection->obtainData(request, outData);
}

OsmAnd::ZoomLevel OsmAnd::VectorLineArrowsProvider_P::getMinZoom() const
{
    return _linesCollection->getMinZoom();
}

OsmAnd::ZoomLevel OsmAnd::VectorLineArrowsProvider_P::getMaxZoom() const
{
    return _linesCollection->getMaxZoom();
}
