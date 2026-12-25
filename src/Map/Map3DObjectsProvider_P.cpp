#include "Map3DObjectsProvider_P.h"

#include <mapbox/earcut.hpp>
#include <limits>
#include <Polyline2D/LineSegment.h>
#include <Polyline2D/Vec2.h>

#include "MapDataProviderHelpers.h"
#include "Utilities.h"
#include "MapRenderer.h"
#include "MapPresentationEnvironment.h"
#include "MapStyleBuiltinValueDefinitions.h"

#include "IMapTiledSymbolsProvider.h"

// Coordinate precision when filter out buildings by parts inside
#define MAX_COORDINATE_DELTA 60 // ~120cm

// Height precision when filter out buildings by parts inside
#define MAX_HEIGHT_DELTA 0.3f // 30cm

// Minimum allowed distance between corners
#define MIN_ALLOWED_SQR_DISTANCE 100.0 // ~20cm

// Maximum allowed inaccuracy of passage coordinates
#define PASSAGE_MAX_WALL_GAP 50.0 // ~1m

// Minimum cosine of the angle between adjacent walls that must be drawn seamlessly
#define MIN_COSINE_CURVED_WALL 0.76 // ~40deg

// Maximum number of segments for roof to be drawn pyramidal
#define MAX_SEGMENTS_FOR_PYRAMIDAL_ROOF 9 // ~40deg

// Roof shape parameters
#define BOTTOM_PART_HEIGHT 0.6f
#define ONION_ROOF_ANGLE_SPAN 4.188790321f // 240deg
#define ONION_ROOF_ANGLE_OFFSET 0.7853981853f // 45deg
#define ONION_ROOF_RADIUS_SCALE 0.66f

#define PASSAGE_DEFAULT_WIDTH 6.0f
#define PASSAGE_DEFAULT_HEIGHT 6.0f

using namespace OsmAnd;

namespace OsmAnd
{
    inline uint qHash(const std::shared_ptr<const MapPrimitiviser::Primitive>& primitive) Q_DECL_NOTHROW
    {
        if (!primitive || !primitive->sourceObject)
            return 0;

        const auto& obfMapObject = std::dynamic_pointer_cast<const ObfMapObject>(primitive->sourceObject);
        if (obfMapObject)
        {
            return ::qHash(static_cast<uint64_t>(obfMapObject->id));
        }

        return ::qHash(primitive->sourceObject.get());
    }

    inline bool operator==(const std::shared_ptr<const MapPrimitiviser::Primitive>& lhs,
                           const std::shared_ptr<const MapPrimitiviser::Primitive>& rhs) Q_DECL_NOTHROW
    {
        if (lhs.get() == rhs.get())
            return true;
        if (!lhs || !rhs)
            return false;
        if (!lhs->sourceObject || !rhs->sourceObject)
            return false;

        const auto& lhsObj = std::dynamic_pointer_cast<const ObfMapObject>(lhs->sourceObject);
        const auto& rhsObj = std::dynamic_pointer_cast<const ObfMapObject>(rhs->sourceObject);

        if (lhsObj && rhsObj)
        {
            return lhsObj->id == rhsObj->id;
        }

        return lhs->sourceObject.get() == rhs->sourceObject.get();
    }

    inline uint qHash(const OsmAnd::Map3DObjectsTiledProvider_P::BuildingPrimitive& primitive) Q_DECL_NOTHROW
    {
        return qHash(primitive.primitive);
    }

    inline bool operator==(const OsmAnd::Map3DObjectsTiledProvider_P::BuildingPrimitive& lhs,
                           const OsmAnd::Map3DObjectsTiledProvider_P::BuildingPrimitive& rhs) Q_DECL_NOTHROW
    {
        return lhs.primitive == rhs.primitive;
    }

    inline uint qHash(const OsmAnd::Map3DObjectsTiledProvider_P::PassagePrimitive& primitive) Q_DECL_NOTHROW
    {
        return qHash(primitive.primitive);
    }

    inline bool operator==(const OsmAnd::Map3DObjectsTiledProvider_P::PassagePrimitive& lhs,
                           const OsmAnd::Map3DObjectsTiledProvider_P::PassagePrimitive& rhs) Q_DECL_NOTHROW
    {
        return lhs.primitive == rhs.primitive;
    }

}

Map3DObjectsTiledProvider_P::Map3DObjectsTiledProvider_P(
    Map3DObjectsTiledProvider* const owner_,
    const std::shared_ptr<MapPrimitivesProvider>& tiledProvider,
    const std::shared_ptr<MapPresentationEnvironment>& environment,
    const bool useCustomColor,
    const FColorRGB& customColor)
    : _tiledProvider(tiledProvider)
    , _environment(environment)
    , _useCustomColor(useCustomColor)
    , _customColor(customColor)
    , _elevationProvider(nullptr)
    , owner(owner_)
{
    std::vector<std::vector<std::array<float, 2>>> polygon;

    std::vector<std::array<float, 2>> side = {
        {1.0f, 0.0f},
        {1.0f, -1.0f},
        {0.0f, -1.0f},
        {0.0f, 0.0f}
    };

    polygon.push_back(side);
    fullSideIndices = mapbox::earcut<uint16_t>(polygon);
}

Map3DObjectsTiledProvider_P::~Map3DObjectsTiledProvider_P()
{
}

ZoomLevel Map3DObjectsTiledProvider_P::getMinZoom() const
{
    return ZoomLevel16;
}

ZoomLevel Map3DObjectsTiledProvider_P::getMaxZoom() const
{
    return _tiledProvider ? _tiledProvider->getMaxZoom() : MaxZoomLevel;
}

bool Map3DObjectsTiledProvider_P::obtainTiledData(
    const IMapTiledDataProvider::Request& request,
    std::shared_ptr<IMapTiledDataProvider::Data>& outTiledData,
    std::shared_ptr<Metric>* const pOutMetric)
{
    Q_UNUSED(pOutMetric);

    if (!_tiledProvider)
        return false;

    MapPrimitivesProvider::Request tileRequest;
    tileRequest.tileId = request.tileId;
    tileRequest.zoom = request.zoom;
    tileRequest.visibleArea31 = request.visibleArea31;
    tileRequest.areaTime = request.areaTime;
    tileRequest.queryController = request.queryController;

    std::shared_ptr<MapPrimitivesProvider::Data> tileData;
    if (!_tiledProvider->obtainTiledPrimitives(tileRequest, tileData))
        return false;

    const bool show3DbuildingParts = _environment ? _environment->getShow3DBuildingParts() : false;

    QVector<BuildingVertex> vertices;
    QVector<uint16_t> indices;
    QVector<int32_t> parts;
    if (tileData && tileData->primitivisedObjects)
    {
        QSet<BuildingPrimitive> buildings;
        QSet<BuildingPrimitive> buildingParts;
        QSet<PassagePrimitive> buildingPassages;
        QList<const BuildingPrimitive*> primaryBuildings;

        for (const auto& primitive : tileData->primitivisedObjects->polygons)
        {
            collectFromPolygons(primitive, show3DbuildingParts, buildings, buildingParts);
        }

        for (const auto& primitive : tileData->primitivisedObjects->polylines)
        {
            collectFromPolyline(primitive, show3DbuildingParts, buildings, buildingParts, buildingPassages);
        }

        if (show3DbuildingParts && !buildings.isEmpty())
            filterBuildings(buildings, buildingParts);

        QHash<TileId, std::shared_ptr<IMapElevationDataProvider::Data>> elevationDataMap;
        std::shared_ptr<IMapElevationDataProvider> elevationProvider;
        {
            QReadLocker scopedLocker(&_elevationProviderLock);
            elevationProvider = _elevationProvider;
        }
        if (elevationProvider)
        {
            AreaI commonBbox31;
            commonBbox31.top() = INT32_MAX;
            commonBbox31.left() = INT32_MAX;
            for (const auto& buildingPart : buildingParts)
            {
                if (buildingPart.hidden)
                    continue;
                if (const auto& sourceObject =
                    std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(buildingPart.primitive->sourceObject))
                {
                    commonBbox31.enlargeToInclude(sourceObject->bbox31);
                }
            }
            for (const auto& building : buildings)
            {
                if (building.hidden)
                    continue;
                if (const auto& sourceObject =
                    std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(building.primitive->sourceObject))
                {
                    commonBbox31.enlargeToInclude(sourceObject->bbox31);
                }
            }
            int zoomShift = MaxZoomLevel - request.zoom;
            const auto top = commonBbox31.top() >> zoomShift;
            const auto left = commonBbox31.left() >> zoomShift;
            const auto bottom = (commonBbox31.bottom() >> zoomShift) + 1;
            const auto right = (commonBbox31.right() >> zoomShift) + 1;
            for (int col = top; col < bottom; col++)
            {
                for (int row = left; row < right; row++)
                {
                    std::shared_ptr<IMapElevationDataProvider::Data> elevationData;
                    IMapElevationDataProvider::Request elevationRequest;
                    elevationRequest.tileId = TileId::fromXY(row, col);
                    elevationRequest.zoom = request.zoom;
                    elevationRequest.queryController = request.queryController;
                    elevationProvider->obtainElevationData(elevationRequest, elevationData, nullptr);
                    elevationDataMap.insert(elevationRequest.tileId, elevationData);
                }
            }
        }

        QHash<TileId, FColorRGB> colors;
        {
            QReadLocker scopedLocker(&_objectColorsLock);

            colors = _objectColors;
            colors.detach();
        }

        for (const auto& buildingPart : buildingParts)
        {
            if (buildingPart.hidden)
                continue;
            processPrimitive(buildingPart, vertices, indices, elevationDataMap, request.tileId, request.zoom,
                buildingPassages, colors, &primaryBuildings);
        }

        for (const auto& building : buildings)
        {
            if (building.hidden)
                continue;
            processPrimitive(building, vertices, indices, elevationDataMap, request.tileId, request.zoom,
                buildingPassages, colors, &primaryBuildings);
        }

        if (!primaryBuildings.isEmpty())
            parts.append(indices.size());

        for (const auto& primaryBuilding : primaryBuildings)
        {
            processPrimitive(*primaryBuilding, vertices, indices, elevationDataMap, request.tileId, request.zoom,
                buildingPassages, colors);
        }
    }

    outTiledData = std::make_shared<Map3DObjectsTiledProvider::Data>(
        request.tileId, request.zoom, vertices, indices, parts, show3DbuildingParts);
    return true;
}

void Map3DObjectsTiledProvider_P::filterBuildings(
    QSet<BuildingPrimitive>& buildings,
    QSet<BuildingPrimitive>& buildingParts) const
{
    const int64_t maxDelta = MAX_COORDINATE_DELTA;
    const int64_t maxInt = INT32_MAX;
    for (auto& building : buildings)
    {
        if (const auto& buildingSource =
            std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(building.primitive->sourceObject))
        {
            bool isHidden = false;
            bool withRoof = building.roofHeight > 0.0f;
            bool isOutline = buildingSource->containsTag(QStringLiteral("role_outline"), true) && !withRoof;
            const AreaI buildingArea(
                building.bbox31.top() - MAX_COORDINATE_DELTA,
                building.bbox31.left() - MAX_COORDINATE_DELTA,
                static_cast<int>(qMin(maxDelta + building.bbox31.bottom(), maxInt)),
                static_cast<int>(qMin(maxDelta + building.bbox31.right(), maxInt)));
            for (auto& buildingPart : buildingParts)
            {
                const auto& buildingPartSource =
                    std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(buildingPart.primitive->sourceObject);
                if (buildingArea.contains(buildingPartSource->bbox31) && Utilities::includes(
                    buildingSource->points31, buildingPartSource->points31, MAX_COORDINATE_DELTA))
                {
                    buildingPart.bbox31.enlargeToInclude(buildingSource->bbox31);
                    buildingPart.parentSourceObject = buildingSource;
                    if (building.polygonColor != 0)
                        buildingPart.polygonColor = building.polygonColor;
                    if (building.levelsFound && building.heightFound
                        && !buildingPart.heightFound && buildingPart.levelsFound)
                        buildingPart.height = buildingPart.levels * building.levelHeight + buildingPart.roofHeight;
                    if (buildingPart.isEmbedded && !buildingPart.heightFound && !buildingPart.levelsFound)
                    {
                        buildingPart.height = building.height;
                        if (buildingPart.roofHeight == 0.0f && building.roofHeightFound)
                            buildingPart.roofHeight = building.roofHeight;
                    }
                    if (!isOutline && !isHidden && !buildingPart.isEmbedded)
                    {
                        if (building.heightFound || building.levelsFound)
                        {
                            const auto height = building.height > building.roofHeight
                                ? building.height - building.roofHeight : building.height;
                            if ((building.heightFound || !buildingPart.levelsFound
                                ? buildingPart.height < height + MAX_HEIGHT_DELTA
                                && buildingPart.minHeight < height - MAX_HEIGHT_DELTA
                                : buildingPart.levels <= building.levels
                                && buildingPart.minLevels < building.levels)
                                && buildingPart.minHeight > building.minHeight - MAX_HEIGHT_DELTA)
                                isHidden = true;
                        }
                        else if (buildingPart.minHeight == 0.0f)
                            isHidden = true;
                    }
                }
            }
            if ((isOutline || isHidden)
                && (building.isNotPart
                || !buildingSource->innerPolygonsPoints31.isEmpty()
                || buildingSource->containsTag(QStringLiteral("role_outer"), true)
                || buildingSource->containsTag(QStringLiteral("role_inner"), true)))
                building.hidden = true;
        }
    }
}

void Map3DObjectsTiledProvider_P::insertOrUpdateBuildingPrimitive(
    const std::shared_ptr<const MapPrimitiviser::Primitive>& primitive, const OsmAnd::ObfMapObject& sourceObject,
    bool isPart, bool isHighDetail, QSet<BuildingPrimitive>& outCollection) const
{
    bool isEmbedded = false;
    const auto partTag = QStringLiteral("building:part");
    const auto partValue = sourceObject.getResolvedAttribute(QStringRef(&partTag));
    const bool isNotPart = partValue.isEmpty() || partValue == QStringLiteral("no");
    if (isPart)
    {
        if (isNotPart)
            return;
        if (partValue == QStringLiteral("tower")
            || sourceObject.containsAttribute(QStringLiteral("man_made"), QStringLiteral("tower")))
            isEmbedded = true;
    }

    float levelHeight = getDefaultBuildingsLevelHeight();
    float height = getDefaultBuildingsHeight();
    float minHeight = 0.0f;

    float levels = 0.0f;
    float minLevels = 0.0f;

    float roofLevels = 0.0f;
    float roofHeight = 0.0f;
    float roofAngle = NAN;
    float roofDirection = NAN;

    auto roofShape = RoofShape::Flat;
    auto roofOrientation = RoofOrientation::Along;
    if (isHighDetail)
    {
        const auto shapeTag = QStringLiteral("roof:shape");
        const auto shapeValue = sourceObject.getResolvedAttribute(QStringRef(&shapeTag));
        if (shapeValue == QStringLiteral("pyramidal"))
            roofShape = RoofShape::Pyramidal;
        else if (shapeValue == QStringLiteral("cone"))
            roofShape = RoofShape::Cone;
        else if (shapeValue == QStringLiteral("dome"))
            roofShape = RoofShape::Dome;
        else if (shapeValue == QStringLiteral("onion"))
            roofShape = RoofShape::Onion;
        else if (shapeValue == QStringLiteral("saltbox"))
            roofShape = RoofShape::Saltbox;
        else if (shapeValue == QStringLiteral("skillion"))
            roofShape = RoofShape::Skillion;
        else if (shapeValue == QStringLiteral("sawtooth"))
            roofShape = RoofShape::Sawtooth;
        else
        {
            if (shapeValue == QStringLiteral("gabled"))
                roofShape = RoofShape::Gabled;
            else if (shapeValue == QStringLiteral("gambrel"))
                roofShape = RoofShape::Gambrel;
            else if (shapeValue == QStringLiteral("round"))
                roofShape = RoofShape::Round;
            else if (shapeValue == QStringLiteral("hipped"))
                roofShape = RoofShape::Hipped;
            else if (shapeValue == QStringLiteral("half-hipped"))
                roofShape = RoofShape::HalfHipped;
            else if (shapeValue == QStringLiteral("mansard"))
                roofShape = RoofShape::Mansard;
            if (roofShape != RoofShape::Flat)
            {
                const auto orientationTag = QStringLiteral("roof:orientation");
                const auto orientationValue = sourceObject.getResolvedAttribute(QStringRef(&orientationTag));
                if (orientationValue == QStringLiteral("across"))
                    roofOrientation = RoofOrientation::Across;
            }
        }
    }

    bool heightFound = false;
    bool minHeightFound = false;
    bool levelsFound = false;
    bool minLevelFound = false;
    bool roofLevelsFound = false;
    bool roofHeightFound = false;
    bool roofAngleFound = false;
    bool roofDirectionFound = false;

    for (const auto& captionAttributeId : constOf(sourceObject.captionsOrder))
    {
        const auto& caption = constOf(sourceObject.captions)[captionAttributeId];
        const auto& captionTag = sourceObject.attributeMapping->decodeMap[captionAttributeId].tag;

        if (!heightFound && captionTag == QStringLiteral("height"))
        {
            heightFound = true;
            height = OsmAnd::Utilities::parseLength(caption, height, &heightFound);
            continue;
        }

        if (!minHeightFound && captionTag == QStringLiteral("min_height"))
        {
            minHeightFound = true;
            minHeight = OsmAnd::Utilities::parseLength(caption, height, &minHeightFound);
            continue;
        }

        if (!levelsFound && captionTag == QStringLiteral("building:levels"))
        {
            levelsFound = true;
            levels = caption.toFloat();
            continue;
        }

        if (!minLevelFound && captionTag == QStringLiteral("building:min_level"))
        {
            minLevelFound = true;
            minLevels = caption.toFloat();
        }

        if (isHighDetail && !roofLevelsFound && captionTag == QStringLiteral("roof:levels"))
        {
            roofLevelsFound = true;
            roofLevels = caption.toFloat();
            continue;
        }

        if (isHighDetail && !roofHeightFound && captionTag == QStringLiteral("roof:height"))
        {
            roofHeightFound = true;
            roofHeight = OsmAnd::Utilities::parseLength(caption, roofHeight, &roofHeightFound);
            continue;
        }

        if (isHighDetail && !roofAngleFound && captionTag == QStringLiteral("roof:angle"))
        {
            roofAngleFound = true;
            roofAngle = caption.toFloat();
            continue;
        }

        if (isHighDetail && !roofDirectionFound && captionTag == QStringLiteral("roof:direction"))
        {
            roofDirectionFound = true;
            bool isNumeric = false;
            roofDirection = caption.toFloat(&isNumeric);
            if (!isNumeric)
            {
                roofDirection = 0.0f;
                const auto direction = caption.trimmed().toUpper();
                static const QString compassDirections[] = {
                    QStringLiteral("N"), QStringLiteral("NNE"), QStringLiteral("NE"), QStringLiteral("ENE"),
                    QStringLiteral("E"), QStringLiteral("ESE"), QStringLiteral("SE"), QStringLiteral("SSE"),
                    QStringLiteral("S"), QStringLiteral("SSW"), QStringLiteral("SW"), QStringLiteral("WSW"),
                    QStringLiteral("W"), QStringLiteral("WNW"), QStringLiteral("NW"), QStringLiteral("NNW")
                };
                for (int directionIndex = 0; directionIndex < 16; directionIndex++)
                {
                    if (direction == compassDirections[directionIndex])
                    {
                        roofDirection = directionIndex * 22.5f;
                        break;
                    }
                }
            }
        }
    }

    if (heightFound && height == 0.0f)
        return;

    roofAngleFound = roofAngleFound && roofAngle >= 10.0f && roofAngle <= 80.0f;

    if (isPart && !heightFound && !levelsFound)
    {
        if (roofAngleFound && !roofHeightFound && !roofLevelsFound)
        {
            height = 0.0f;
            isEmbedded = true;
        }
        else
            return;
    }

    if (heightFound && roofShape != RoofShape::Flat)
    {
        if (roofHeightFound && roofHeight > 0.0f)
            height -= roofHeight;
        else if (roofLevelsFound && roofLevels > 0.0f && levelsFound && levels > 0.0f)
            height /= roofLevels / levels + 1.0f;
    }

    if (levelsFound)
    {
        if (!heightFound)
        {
            if (levels > 0.0f)
                height = levels * levelHeight;
            else
                return;
        }
        else if (levels > 0.0f)
            levelHeight = height / levels;
    }

    if (!roofHeightFound || roofHeight <= 0.0f)
    {
        if (roofLevelsFound && roofLevels > 0.0f)
            roofHeight = levelHeight * roofLevels;
        else if (roofAngleFound)
            roofHeight = 0.0f;
        else if (roofShape != RoofShape::Flat)
            roofHeight = levelHeight;
    }

    if (!minHeightFound && minLevelFound)
        minHeight = minLevels * levelHeight;

    BuildingPrimitive buildingPrimitive;
    buildingPrimitive.primitive = primitive;
    buildingPrimitive.height = height + roofHeight;
    buildingPrimitive.minHeight = minHeight;
    buildingPrimitive.levels = levels;
    buildingPrimitive.minLevels = minLevels;
    buildingPrimitive.levelHeight = levelHeight;
    buildingPrimitive.roofHeight = roofHeight;
    buildingPrimitive.roofAngle = roofAngleFound ? roofAngle : NAN;
    buildingPrimitive.roofDirection = roofDirection;
    buildingPrimitive.roofShape = roofShape;
    buildingPrimitive.roofOrientation = roofOrientation;
    buildingPrimitive.heightFound = heightFound;
    buildingPrimitive.levelsFound = levelsFound;
    buildingPrimitive.roofHeightFound = roofHeightFound || roofLevelsFound;
    buildingPrimitive.isNotPart = isNotPart;
    buildingPrimitive.isEmbedded = isEmbedded;

    buildingPrimitive.polygonColor = getPolygonColor(buildingPrimitive.primitive);
    buildingPrimitive.bbox31 = sourceObject.bbox31;
    buildingPrimitive.hidden = false;

    auto primitiveIt = outCollection.find(buildingPrimitive);

    if (primitiveIt == outCollection.end())
        outCollection.insert(buildingPrimitive);
    else if (primitiveIt->polygonColor == 0)
    {
        outCollection.remove(*primitiveIt);
        outCollection.insert(buildingPrimitive);
    }
}

void Map3DObjectsTiledProvider_P::insertOrUpdatePassage(
    const PassagePrimitive& primitive, QSet<PassagePrimitive>& outCollection) const
{
    auto primitiveIt = outCollection.find(primitive);

    if (primitiveIt == outCollection.end())
        outCollection.insert(primitive);
}

void Map3DObjectsTiledProvider_P::collectFromPolyline(
    const std::shared_ptr<const MapPrimitiviser::Primitive>& polylinePrimitive,
    const bool isHighDetail,
    QSet<BuildingPrimitive>& outBuildings,
    QSet<BuildingPrimitive>& outBuildingParts,
    QSet<PassagePrimitive>& outBuildingPassages) const
{
    const auto& sourceObject = std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(polylinePrimitive->sourceObject);
    if (!sourceObject || sourceObject->points31.size() < 2)
        return;

    if (polylinePrimitive->type == MapPrimitiviser::PrimitiveType::Polygon && sourceObject->points31.size() > 2)
    {
        if (sourceObject->containsTag(QStringLiteral("building")))
        {
            const auto layer = QStringLiteral("layer");
            const auto layerValue = sourceObject->getResolvedAttribute(QStringRef(&layer));
            if (!layerValue.startsWith(QLatin1Char('-')))
                insertOrUpdateBuildingPrimitive(polylinePrimitive, *sourceObject, false, isHighDetail, outBuildings);
        }
        else if (isHighDetail && sourceObject->containsTag(QStringLiteral("building:part")))
            insertOrUpdateBuildingPrimitive(polylinePrimitive, *sourceObject, true, isHighDetail, outBuildingParts);
    }
    else if (polylinePrimitive->type == MapPrimitiviser::PrimitiveType::Polyline
        && (sourceObject->containsAttribute(QStringLiteral("tunnel"), QStringLiteral("building_passage"))
        || sourceObject->containsAttribute(QStringLiteral("tunnel"), QStringLiteral("building_passage"), true)))
    {
        PassagePrimitive passagePrimitive;
        passagePrimitive.primitive = polylinePrimitive;
        passagePrimitive.startingPoint = sourceObject->points31.first();
        passagePrimitive.endingPoint = sourceObject->points31.last();
        passagePrimitive.centerPoint = passagePrimitive.startingPoint / 2 + passagePrimitive.endingPoint / 2;
        const auto startingSegment = sourceObject->points31[1] - passagePrimitive.startingPoint;
        const auto endingSegment =
            passagePrimitive.endingPoint - sourceObject->points31[sourceObject->points31.size() - 2];
        passagePrimitive.endingSegment = glm::normalize(glm::dvec2(endingSegment.x, endingSegment.y));
        passagePrimitive.startingSegment = glm::normalize(glm::dvec2(startingSegment.x, startingSegment.y));
        const auto width = QStringLiteral("width");
        const auto height = QStringLiteral("height");
        passagePrimitive.height = Utilities::parseLength(sourceObject->getResolvedAttribute(QStringRef(&height)),
            PASSAGE_DEFAULT_HEIGHT);
        const auto widthValue = Utilities::parseLength(sourceObject->getResolvedAttribute(QStringRef(&width)),
            PASSAGE_DEFAULT_WIDTH);
        passagePrimitive.halfWidth31 =
            qRound(widthValue / (2.0f * Utilities::getMetersPer31Coordinate(passagePrimitive.centerPoint)));
        passagePrimitive.putStart = false;
        passagePrimitive.putEnd = false;
        passagePrimitive.withStart = false;
        passagePrimitive.withEnd = false;
        passagePrimitive.preStart = false;
        passagePrimitive.preEnd = false;
        passagePrimitive.useWide = true;
        insertOrUpdatePassage(passagePrimitive, outBuildingPassages);
    }
}

void Map3DObjectsTiledProvider_P::collectFromPolygons(
    const std::shared_ptr<const MapPrimitiviser::Primitive>& polygonPrimitive,
    const bool isHighDetail,
    QSet<BuildingPrimitive>& outBuildings,
    QSet<BuildingPrimitive>& outBuildingParts) const
{
    const auto& sourceObject = std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(polygonPrimitive->sourceObject);
    if (!sourceObject || sourceObject->points31.size() < 3)
        return;

    // TODO: only "building" tag should be checked here!
    if (sourceObject->containsTag(QStringLiteral("building"))
        || sourceObject->containsAttribute(QStringLiteral("man_made"), QStringLiteral("tower")))
    {
        const auto layer = QStringLiteral("layer");
        const auto layerValue = sourceObject->getResolvedAttribute(QStringRef(&layer));
        if (!layerValue.startsWith(QLatin1Char('-')))
            insertOrUpdateBuildingPrimitive(polygonPrimitive, *sourceObject, false, isHighDetail, outBuildings);
    }
    else if (isHighDetail && sourceObject->containsTag(QStringLiteral("building:part")))
        insertOrUpdateBuildingPrimitive(polygonPrimitive, *sourceObject, true, isHighDetail, outBuildingParts);
}

bool Map3DObjectsTiledProvider_P::obtainData(
    const IMapDataProvider::Request& request,
    std::shared_ptr<IMapDataProvider::Data>& outData,
    std::shared_ptr<Metric>* const pOutMetric)
{
    const auto& tiledRequest = static_cast<const IMapTiledDataProvider::Request&>(request);
    std::shared_ptr<IMapTiledDataProvider::Data> tiledData;

    const bool success = obtainTiledData(tiledRequest, tiledData, pOutMetric);
    outData = tiledData;

    return success;
}

bool Map3DObjectsTiledProvider_P::supportsNaturalObtainData() const
{
    return true;
}

bool Map3DObjectsTiledProvider_P::supportsNaturalObtainDataAsync() const
{
    return false;
}

bool Map3DObjectsTiledProvider_P::getUseDefaultBuildingsColor() const
{
    return _environment ? _environment->getUseDefaultBuildingColor() : false;
}

float Map3DObjectsTiledProvider_P::getDefaultBuildingsHeight() const
{
    return _environment ? _environment->getDefault3DBuildingHeight() : 3.0f;
}

float Map3DObjectsTiledProvider_P::getDefaultBuildingsLevelHeight() const
{
    return _environment ? _environment->getDefault3DBuildingLevelHeight() : 3.0f;
}

FColorARGB Map3DObjectsTiledProvider_P::getDefaultBuildingsColor() const
{
    return _environment ? _environment->get3DBuildingsColor() : FColorARGB(1.0f, 0.4f, 0.4f, 0.4f);
}

void Map3DObjectsTiledProvider_P::processPrimitive(
    const BuildingPrimitive& primitive,
    QVector<BuildingVertex>& vertices,
    QVector<uint16_t>& indices,
    const QHash<TileId, std::shared_ptr<IMapElevationDataProvider::Data>>& elevationDataMap,
    const TileId& tileId,
    const ZoomLevel zoom,
    const QSet<PassagePrimitive>& buildingPassages,
    const QHash<TileId, FColorRGB>& objectColors,
    QList<const BuildingPrimitive*>* primaryBuildings /* = nullptr */) const
{
    const auto& sourceObject =
        std::dynamic_pointer_cast<const OsmAnd::ObfMapObject>(primitive.primitive->sourceObject);
    if (!sourceObject)
        return;

    float height = qMax(primitive.height - primitive.roofHeight, 0.0f);
    float minHeight = primitive.minHeight;
    float terrainHeight = 0.0f;
    float baseTerrainHeight = 0.0f;

    if (!elevationDataMap.isEmpty())
    {
        float maxElevationMeters = 0.0f;
        float minElevationMeters = 0.0f;
        bool hasElevationSample = false;

        for (const auto& point : constOf(sourceObject->points31))
        {
            accumulateElevationForPoint(
                point, zoom, elevationDataMap, maxElevationMeters, minElevationMeters, hasElevationSample);
        }

        if (hasElevationSample)
        {
            terrainHeight = maxElevationMeters;
            baseTerrainHeight = minElevationMeters;
        }
    }

    auto color = _useCustomColor ? _customColor : FColorRGB(getUseDefaultBuildingsColor()
        || primitive.polygonColor == 0 ? getDefaultBuildingsColor() : FColorARGB(primitive.polygonColor));

    // Set an individual color to a particular (selected) building
    if (primaryBuildings)
    {
        const auto& source = primitive.parentSourceObject ? primitive.parentSourceObject : sourceObject;
        // Keep selected buildings separately to draw them first
        auto end = objectColors.end();
        for (auto it = objectColors.begin(); it != end; it++)
        {
            auto tileId = it.key();
            const PointI location31(tileId.x, tileId.y);
            if (primitive.bbox31.contains(location31))
            {
                if (Utilities::includes(source->points31, location31))
                {
                    bool inside = true;
                    if (!source->innerPolygonsPoints31.isEmpty())
                    {
                        for (const auto& innerPolygon : constOf(source->innerPolygonsPoints31))
                        {
                            if (innerPolygon.isEmpty())
                                continue;

                            if (Utilities::includes(innerPolygon, location31))
                            {
                                inside = false;
                                break;
                            }
                        }
                    }
                    if (inside)
                    {
                        primitive.color = it.value();
                        primaryBuildings->append(&primitive);
                        return;
                    }
                }
            }
        }
    }
    else
        color = primitive.color;

    glm::vec4 colorVec(color.r, color.g, color.b, 0.0f);

    const auto wallTag = QStringLiteral("wall");
    const bool withWalls = sourceObject->getResolvedAttribute(QStringRef(&wallTag)) != QStringLiteral("no")
        || (!sourceObject->containsAttribute(QStringLiteral("building:part"), QStringLiteral("roof"))
        && !sourceObject->containsAttribute(QStringLiteral("building"), QStringLiteral("roof")));

    QList<PassagePrimitive*> passages;
    if (minHeight > 0.0f)
        baseTerrainHeight = terrainHeight;
    else if (withWalls)
    {
        for (auto& passagePrimitive : buildingPassages)
        {
            if (sourceObject->bbox31.contains(passagePrimitive.centerPoint))
                passages.append(const_cast<PassagePrimitive*>(&passagePrimitive));
        }
    }

    // Calculate pseudo-random seed value to produce slightly different colors for equally-lit walls of building
    const auto centerPoint = sourceObject->bbox31.center();
    int b = (centerPoint.x ^ centerPoint.y) & 255;
    b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
    b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
    b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
    colorVec.a = static_cast<float>(b) / 255.0f;

    QVector<PointI> points31 = sourceObject->points31;

    // Reverse points if needed
    if (!Utilities::isNegativeSignedArea(points31))
        std::reverse(points31.begin(), points31.end());

    QVector<QVector<PointI>> innerPolygons;
    if (!sourceObject->innerPolygonsPoints31.isEmpty())
    {
        for (const auto& innerPolygon : constOf(sourceObject->innerPolygonsPoints31))
        {
            if (innerPolygon.isEmpty())
            {
                continue;
            }

            QVector<PointI> innerPoints = innerPolygon;
            if (Utilities::isNegativeSignedArea(innerPoints))
                std::reverse(innerPoints.begin(), innerPoints.end());

            innerPolygons.append(innerPoints);
        }
    }

    const int edgePointsCount = points31.size();
    uint16_t currentVertexOffset = vertices.size();
    const auto firstRoofIndex = indices.size();
    const auto zoomLevelDelta = MaxZoomLevel - zoom;
    const PointD minTile31(tileId.x << zoomLevelDelta, tileId.y << zoomLevelDelta);
    const PointD maxTile31((tileId.x + 1) << zoomLevelDelta, (tileId.y + 1) << zoomLevelDelta);

    glm::vec4 zV(0.0f);
    glm::vec3 upV(0.0f, 1.0f, 0.0f);
    glm::vec2 ridgeN;
    PointI base;
    float factor = 0.0f;
    auto roofHeight = primitive.roofHeight;
    const auto roofAngle = primitive.roofAngle;
    const auto roofDirection = primitive.roofDirection;
    const auto roofOrientation = primitive.roofOrientation;
    bool isPyramidal = primitive.roofShape == RoofShape::Pyramidal;
    bool isCone = primitive.roofShape == RoofShape::Cone;
    bool isDome = primitive.roofShape == RoofShape::Dome;
    bool isOnion = primitive.roofShape == RoofShape::Onion;
    bool isSaltbox = primitive.roofShape == RoofShape::Saltbox;
    bool isSkillion = primitive.roofShape == RoofShape::Skillion;
    bool isSawtooth = primitive.roofShape == RoofShape::Sawtooth;
    bool isGabled = primitive.roofShape == RoofShape::Gabled;
    bool isGambrel = primitive.roofShape == RoofShape::Gambrel;
    bool isRound = primitive.roofShape == RoofShape::Round;
    bool isHipped = primitive.roofShape == RoofShape::Hipped;
    bool isHalfHipped = primitive.roofShape == RoofShape::HalfHipped;
    bool isMansard = primitive.roofShape == RoofShape::Mansard;
    if (isPyramidal && edgePointsCount > MAX_SEGMENTS_FOR_PYRAMIDAL_ROOF)
    {
        isPyramidal = false;
        isCone = true;
    }
    const bool useAngle = roofHeight <= 0.0f && !qIsNaN(roofAngle);
    bool withRoof = (roofHeight > 0.0f || useAngle) && primitive.roofShape != RoofShape::Flat;
    const bool withSeparateRoof = withRoof && !isSkillion && innerPolygons.isEmpty();
    if (withSeparateRoof || isSkillion)
    {
        std::vector<uint16_t> roofIndices;
        uint16_t vertexIndex = 0;
        auto p0 = sourceObject->bbox31.center();
        glm::vec3 prevSlope, nextSlope, n1, n2;
        float sqRadius1, sqRadius2;
        float ridgeOffset = 0.0f;
        glm::vec2 ridge(0.0f);
        glm::vec2 ridgeShift(0.0f);
        auto maxDistance = NAN;
        auto minDistance = NAN;
        const float metersPer31 = static_cast<float>(Utilities::getMetersPer31Coordinate(p0));
        const auto isCentric = isPyramidal || isCone || isDome || isOnion;
        const auto isClipped = isHipped || isHalfHipped || isMansard;
        if (useAngle || !isCentric)
        {
            PointI longest;
            if (isCentric)
                ridge = glm::vec2(1.0f, 0.0f);
            else if (qIsNaN(roofDirection))
            {
                const auto topLeft = sourceObject->bbox31.topLeft;
                const auto bottomRight = sourceObject->bbox31.bottomRight;
                const auto boxWidth = bottomRight.x - topLeft.x;
                const auto boxHeight = bottomRight.y - topLeft.y;
                const bool alongY = boxHeight > boxWidth;
                ridge = alongY ? glm::vec2(0.0f, 1.0f) : glm::vec2(1.0f, 0.0f);
                PointI top(-1, -1);
                PointI left(-1, -1);
                PointI bottom(-1, -1);
                PointI right(-1, -1);
                PointI prevSeg, nextSeg, old;
                bool skip = false;
                auto p1 = points31[0];
                uint64_t maxSqLength = 0;
                for (int i = 0; i < edgePointsCount; ++i)
                {
                    const auto& p2 = points31[(i + 1) % edgePointsCount];
                    if (p2 == p1)
                        continue;
                    auto seg = p2 - p1;
                    const auto sqLength = static_cast<uint64_t>(seg.x) * seg.x + static_cast<uint64_t>(seg.y) * seg.y;
                    if (sqLength > maxSqLength)
                    {
                        maxSqLength = sqLength;
                        longest = seg;
                    }
                    if (!skip)
                    {
                        if ((alongY && abs(seg.y) == boxHeight) || (!alongY && abs(seg.x) == boxWidth))
                        {
                            ridge = glm::normalize(glm::vec2(static_cast<float>(seg.x) , static_cast<float>(seg.y)));
                            skip = true;
                        }
                        if (p1.x == topLeft.x)
                        {
                            if (left.y == -1)
                            {
                                left = p1;
                                prevSeg = old;
                                nextSeg = seg;
                            }
                            else
                                skip = true;
                        }
                        else if (p1.x == bottomRight.x)
                        {
                            if (right.y == -1)
                            {
                                right = p1;
                                prevSeg = old;
                                nextSeg = seg;
                            }
                            else
                                skip = true;
                        }
                        if (p1.y == topLeft.y)
                        {
                            if (top.y == -1)
                            {
                                top = p1;
                                prevSeg = old;
                                nextSeg = seg;
                            }
                            else
                                skip = true;
                        }
                        else if (p1.y == bottomRight.y)
                        {
                            if (bottom.y == -1)
                            {
                                bottom = p1;
                                prevSeg = old;
                                nextSeg = seg;
                            }
                            else
                                skip = true;
                        }
                        old = seg;
                    }
                    p1 = p2;
                }
                if (!skip)
                {
                    if ((top.x == left.x && bottom.x != right.x)
                        || (top.x == right.x && bottom.x != left.x)
                        || (bottom.x == right.x && top.x != left.x)
                        || (bottom.x == left.x && top.x != right.x))
                    {
                        PointF v(alongY ? right - left : bottom - top);
                        ridge = glm::normalize(glm::vec2(v.x , v.y));
                    }
                    else
                    {
                        if ((top.x == left.x && bottom.x == right.x)
                            || (top.x == right.x && bottom.x == left.x))
                        {
                            PointF v1 = PointF(prevSeg);
                            PointF v2 = PointF(nextSeg);
                            const auto s1 = v1.x * v1.x + v1.y * v1.y;
                            const auto s2 = v2.x * v2.x + v2.y * v2.y;
                            ridge = s1 > s2 ? glm::vec2(v1.x , v1.y) / sqrt(s1) : glm::vec2(v2.x , v2.y) / sqrt(s2);
                        }
                        else
                        {
                            const bool toBottomLeft = (alongY && left.y < p0.y && right.y > p0.y)
                                || (!alongY && top.x < p0.x && bottom.x > p0.x);
                            auto v = PointF(toBottomLeft ? bottom - left : top - left)
                                + PointF(toBottomLeft ? right - top : right - bottom);
                            ridge = glm::normalize(glm::vec2(v.x , v.y));
                        }
                    }
                }
            }
            else
            {
                const auto directionAngle = qDegreesToRadians(roofDirection);
                ridge = glm::vec2(-std::cos(directionAngle), -std::sin(directionAngle));
            }
            const auto altR = glm::normalize(glm::vec2(static_cast<float>(longest.x) , static_cast<float>(longest.y)));
            glm::vec2 altN(-altR.y, altR.x);
            ridgeN.x = -ridge.y;
            ridgeN.y = ridge.x;
            auto minL = std::numeric_limits<float>::infinity();
            auto maxL = -minL;
            auto minS = minL;
            auto maxS = maxL;
            auto minAltL = minL;
            auto maxAltL = maxL;
            auto minAltS = minL;
            auto maxAltS = maxL;
            float d;
            glm::vec2 v;
            for (int i = 0; i < edgePointsCount; ++i)
            {
                const auto& p = points31[i];
                v.x = p.x - p0.x;
                v.y = p.y - p0.y;
                d = glm::dot(ridge, v);
                if (d < minL)
                    minL = d;
                if (d > maxL)
                    maxL = d;
                d = glm::dot(ridgeN, v);
                if (d < minS)
                    minS = d;
                if (d > maxS)
                    maxS = d;
                d = glm::dot(altR, v);
                if (d < minAltL)
                    minAltL = d;
                if (d > maxAltL)
                    maxAltL = d;
                d = glm::dot(altN, v);
                if (d < minAltS)
                    minAltS = d;
                if (d > maxAltS)
                    maxAltS = d;
            }
            const auto altL = maxAltL - minAltL;
            const auto altS = maxAltS - minAltS;
            const bool useAlt = altL * altS < (maxS - minS) * (maxL - minL);
            bool r = roofOrientation == RoofOrientation::Across;
            if (useAlt && altL < altS)
                r = !r;
            if (useAlt)
            {
                ridge = r ? altN : altR;
                ridgeN = r ? altR : altN;
            }
            else if (r)
            {
                altN = ridgeN;
                ridgeN = ridge;
                ridge = altN;
            }
            const auto maxSpan = useAlt ? (r ? maxAltL : maxAltS) : (r ? maxL : maxS);
            const auto minSpan = useAlt ? (r ? minAltL : minAltS) : (r ? minL : minS);
            auto shiftedCenter = glm::dvec2(p0.x, p0.y) + glm::dvec2(ridgeN.x, ridgeN.y) * (0.5 * (maxSpan + minSpan));
            p0.x = qRound(shiftedCenter.x);
            p0.y = qRound(shiftedCenter.y);
            const auto span = (minSpan - maxSpan) / 2.0;
            auto incline = useAngle ? -static_cast<float>(qTan(qDegreesToRadians(roofAngle))) : 1.0f;
            if (useAngle)
                roofHeight = span * incline * metersPer31;
            if (isSaltbox || isSkillion || isSawtooth)
            {
                ridgeOffset = isSaltbox ? span / 3.0f : span;
                ridgeShift = ridgeN * ridgeOffset;
                if (isSkillion)
                {
                    incline = useAngle ? incline / 2.0 : roofHeight / (metersPer31 * ridgeOffset * 2.0);
                    factor = metersPer31 * incline;
                    shiftedCenter -= glm::dvec2(ridgeShift.x, ridgeShift.y);
                    base.x = qRound(shiftedCenter.x);
                    base.y = qRound(shiftedCenter.y);
                    upV = glm::normalize(glm::vec3(-ridgeN.x * incline, 1.0f, -ridgeN.y * incline));
                }
            }
            else if (isClipped)
            {
                PointI pp;
                float pd;
                glm::vec2 pv;
                for (int i = 0; i < edgePointsCount + 1; ++i)
                {
                    const auto& p = points31[i % edgePointsCount];
                    v.x = p.x - p0.x;
                    v.y = p.y - p0.y;
                    d = glm::dot(ridgeN, v);
                    if (i > 0)
                    {
                        if (p == pp)
                            continue;
                        if (pd * d < 0.0f)
                        {
                            auto s = pd - d;
                            const auto xv = pv + (v - pv) * (pd / s);
                            s = fabs(s) / (isHalfHipped ? 4.0f : 2.0f);
                            const auto l = glm::dot(xv, ridge);
                            if (l > 0.0f)
                                maxDistance = qMax(qIsNaN(maxDistance) ? 0.0f : maxDistance, qMax(0.0f, l - s));
                            else
                                minDistance = qMin(qIsNaN(minDistance) ? 0.0f : minDistance, qMin(0.0f, l + s));
                        }
                    }
                    pp = p;
                    pv = v;
                    pd = d;
                }
            }
        }
        const auto vSize = roofHeight / metersPer31;
        const auto total = height + roofHeight;
        if (isCone || isDome || isOnion)
        {
            vertices.append({glm::ivec2(p0.x, p0.y),
                zV, glm::vec2(total, terrainHeight), isCone ? zV.xyz() : upV, colorVec});
            vertexIndex++;
        }
        const auto pointsCount = isSkillion ? 0 : (isCentric ? edgePointsCount : edgePointsCount + 1);
        bool wasCut = false;
        glm::vec2 cutApex;
        float apexOffset;
        for (int i = 0; i < pointsCount; i++)
        {
            auto p1 = points31[i % edgePointsCount];
            auto p2 = points31[(i + 1) % edgePointsCount];
            if (i == 0 && isCentric)
            {
                prevSlope = glm::vec3(static_cast<float>(p0.x - p1.x), vSize, static_cast<float>(p0.y - p1.y));
                sqRadius1 = prevSlope.x * prevSlope.x + prevSlope.z * prevSlope.z;
                if (isCone)
                {
                    if (sqRadius1 > 0.0f)
                    {
                        const auto len = sqrt(sqRadius1 + vSize * vSize);
                        const auto f = vSize / sqrt(sqRadius1);
                        const auto fXY = f / len;
                        n1 = glm::vec3(-prevSlope.x * fXY, prevSlope.y / (f * len), -prevSlope.z * fXY);
                    }
                    else
                        n1 = upV;
                }
            }
            if (p2 == p1)
                continue;
            if (isCentric)
                nextSlope = glm::vec3(static_cast<float>(p0.x - p2.x), vSize, static_cast<float>(p0.y - p2.y));
            auto lowerY = height;
            if (isPyramidal)
            {
                glm::vec3 edge(static_cast<float>(p2.x - p1.x), 0.0f, static_cast<float>(p2.y - p1.y));
                n1 = glm::cross(edge, prevSlope);
                const auto sqLen = glm::dot(n1, n1);
                if (sqLen > 0.0f)
                    n1 /= sqrt(sqLen);
                else
                {
                    const auto sqSize = glm::dot(edge, edge);
                    n1 = sqSize > 0.0f ? glm::vec3(-edge.z, 0.0f, edge.x) / sqrt(sqSize) : upV;
                }
                n2 = n1;
                vertices.append({glm::ivec2(p0.x, p0.y), zV, glm::vec2(total, terrainHeight), n2, colorVec});
                roofIndices.push_back(vertexIndex++);
            }
            else if (isDome || isOnion)
            {
                n1 = isOnion ? -upV : glm::vec3(-prevSlope.x * vSize, 0.0f, -prevSlope.z * vSize);
                auto sqLen = glm::dot(n1, n1);
                n1 = sqLen > 0.0f ? n1 / sqrt(sqLen) : upV;
                sqRadius2 = nextSlope.x * nextSlope.x + nextSlope.z * nextSlope.z;
                n2 = isOnion ? -upV : glm::vec3(-nextSlope.x * vSize, 0.0f, -nextSlope.z * vSize);
                sqLen = glm::dot(n2, n2);
                n2 = sqLen > 0.0f ? n2 / sqrt(sqLen) : upV;
                const auto roundCount = qRound(roofHeight);
                const auto ringCount = roundCount - 1;
                for (int j = 0; j < ringCount; j++)
                {
                    const auto factorY = static_cast<float>(j + 1) / roundCount;
                    const auto onionAngle = factorY * ONION_ROOF_ANGLE_SPAN - ONION_ROOF_ANGLE_OFFSET;
                    const auto factorP = isOnion
                        ? ONION_ROOF_RADIUS_SCALE * (1.0f + std::cos(onionAngle))
                        : sqrt(1.0f - factorY * factorY);
                    const auto factorN = isOnion
                        ? factorP * ONION_ROOF_RADIUS_SCALE * ONION_ROOF_ANGLE_SPAN * std::sin(onionAngle)
                        : factorY;
                    const auto upperY = factorY * roofHeight + height;
                    const auto p3 = p0 - PointI(qRound(prevSlope.x * factorP), qRound(prevSlope.z * factorP));
                    const auto p4 = p0 - PointI(qRound(nextSlope.x * factorP), qRound(nextSlope.z * factorP));
                    glm::vec3 n3(-prevSlope.x * vSize * factorP, sqRadius1 * factorN, -prevSlope.z * vSize * factorP);
                    sqLen = glm::dot(n3, n3);
                    n3 = sqLen > 0.0f ? n3 / sqrt(sqLen) : upV;
                    glm::vec3 n4(-nextSlope.x * vSize * factorP, sqRadius2 * factorN, -nextSlope.z * vSize * factorP);
                    sqLen = glm::dot(n4, n4);
                    n4 = sqLen > 0.0f ? n4 / sqrt(sqLen) : upV;
                    
                    vertices.append({glm::ivec2(p4.x, p4.y), zV, glm::vec2(upperY, terrainHeight), n4, colorVec});
                    const auto idx4 = vertexIndex++;
                    vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(upperY, terrainHeight), n3, colorVec});
                    const auto idx3 = vertexIndex++;
                    vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(lowerY, terrainHeight), n2, colorVec});
                    const auto idx2 = vertexIndex++;
                    vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                    const auto idx1 = vertexIndex++;
                    
                    roofIndices.push_back(idx3);
                    roofIndices.push_back(idx2);
                    roofIndices.push_back(idx1);
                    
                    roofIndices.push_back(idx4);
                    roofIndices.push_back(idx2);
                    roofIndices.push_back(idx3);

                    p1 = p3;
                    p2 = p4;
                    n1 = n3;
                    n2 = n4;
                    lowerY = upperY;
                }
                roofIndices.push_back(0);
            }
            else if (isCone)
            {
                sqRadius2 = nextSlope.x * nextSlope.x + nextSlope.z * nextSlope.z;
                if (sqRadius2 > 0.0f)
                {
                    const auto len = sqrt(sqRadius2 + vSize * vSize);
                    const auto f = vSize / sqrt(sqRadius2);
                    const auto fXY = f / len;
                    n2 = glm::vec3(-nextSlope.x * fXY, nextSlope.y / (f * len), -nextSlope.z * fXY);
                }
                else
                    n2 = upV;
                roofIndices.push_back(0);
            }
            else // Roof shapes with ridge
            {
                glm::vec2 n(-ridge.y, ridge.x);
                const glm::vec2 pt1(static_cast<float>(p1.x - p0.x), static_cast<float>(p1.y - p0.y));
                const glm::vec2 pt2(static_cast<float>(p2.x - p0.x), static_cast<float>(p2.y - p0.y));
                const auto shift = isSawtooth ? glm::vec2(0.0f) : ridgeShift;
                const auto d1 = glm::dot(pt1, n);
                const auto d2 = glm::dot(pt2, n);
                const bool isCut = d1 * d2 < 0.0f;
                const bool isSawBack = isSawtooth && (d1 * ridgeOffset) < 0.0f && (d2 * ridgeOffset) < 0.0f;
                glm::vec2 pt3 = wasCut ? cutApex : ridge * glm::dot(pt1, ridge) + shift;
                glm::vec2 pt4 = ridge * glm::dot(pt2, ridge) + shift;
                float offset3 = wasCut ? apexOffset : 0.0f;
                float offset4 = 0.0f;
                bool willCut = false;
                const auto prevApex = cutApex;
                if (isCut)
                {
                    const auto s = d1 - d2;
                    cutApex = pt3 + (pt4 - pt3) * ((d1 - ridgeOffset) / s);
                    if (isClipped)
                    {
                        apexOffset = s / (isHalfHipped ? 4.0f : 2.0f);
                        cutApex -= ridge * apexOffset;
                    }
                    else
                        apexOffset = 0.0f;
                }
                if (i == 0)
                {
                    wasCut = isCut;
                    continue;
                }
                if (isCut)
                {
                    if (wasCut)
                    {
                        const auto p3 = p0 + PointI(qRound(prevApex.x), qRound(prevApex.y));
                        const auto p4 = p0 + PointI(qRound(cutApex.x), qRound(cutApex.y));
                        glm::vec3 slope(static_cast<float>(p3.x - p1.x), vSize, static_cast<float>(p3.y - p1.y));
                        glm::vec3 edge(static_cast<float>(p4.x - p3.x), 0.0f, static_cast<float>(p4.y - p3.y));
                        n1 = glm::cross(edge, slope);
                        const auto sqLen = glm::dot(n1, n1);
                        n1 = sqLen > 0.0f ? n1 / sqrt(sqLen) : upV;
                        vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(total, terrainHeight), n1, colorVec});
                        roofIndices.push_back(vertexIndex++);
                        vertices.append({glm::ivec2(p4.x, p4.y), zV, glm::vec2(total, terrainHeight), n1, colorVec});
                        roofIndices.push_back(vertexIndex++);
                        vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        roofIndices.push_back(vertexIndex++);
                    }
                    pt3 = cutApex;
                    pt4 = cutApex;
                }
                else
                {
                    auto pt5 = points31[(i + 2) % edgePointsCount];
                    if (pt5 == p2)
                        pt5 = points31[(i + 3) % edgePointsCount];
                    const glm::vec2 v3(static_cast<float>(pt5.x - p0.x), static_cast<float>(pt5.y - p0.y));
                    const auto d4 = glm::dot(pt2, n);
                    const auto d5 = glm::dot(v3, n);
                    if (d4 * d5 < 0.0f)
                    {
                        const auto s = d4 - d5;
                        pt4 = pt4 + (ridge * glm::dot(v3, ridge) + shift - pt4) * ((d4 - ridgeOffset) / s);
                        if (isClipped)
                        {
                            offset4 = s / (isHalfHipped ? 4.0f : 2.0f);
                            pt4 -= ridge * offset4;
                            willCut = true;
                        }
                    }
                }
                if (isClipped && !isCut)
                {
                    if (!wasCut)
                    {
                        const auto s = glm::dot(pt3, ridge);
                        pt3 -= ridge * (s - qBound(minDistance, s, maxDistance));
                    }
                    if (!willCut)
                    {
                        const auto s = glm::dot(pt4, ridge);
                        pt4 -= ridge * (s - qBound(minDistance, s, maxDistance));
                    }
                }
                wasCut = isCut;

                // Unclipped ridges end in a vertical face at the footprint edge.
                if (!withWalls && isCut && !isClipped)
                    continue;

                const auto p3 = p0 + PointI(qRound(pt3.x), qRound(pt3.y));
                const auto p4 = p0 + PointI(qRound(pt4.x), qRound(pt4.y));
                prevSlope = glm::vec3(static_cast<float>(p3.x - p1.x), vSize, static_cast<float>(p3.y - p1.y));
                glm::vec3 edge(static_cast<float>(p2.x - p1.x), 0.0f, static_cast<float>(p2.y - p1.y));

                // Prepare initial normals
                if ((isCut && !isMansard) || isRound)
                    n1 = isHipped ? glm::cross(edge, prevSlope) : glm::vec3(-edge.z, 0.0f, edge.x);
                else if (isSawBack)
                    n1 = glm::cross(edge, glm::vec3(prevSlope.x, -vSize, prevSlope.z));
                else if (isGambrel || isHalfHipped || isMansard)
                {
                    // Roof surface with two vertically equal parts
                    const auto factorY = BOTTOM_PART_HEIGHT;
                    const auto factorP = 1.0f - sqrt(1.0f - factorY * factorY);
                    const glm::vec3 slope(prevSlope.x * factorP, vSize * factorY, prevSlope.z * factorP);
                    n1 = glm::cross(edge, slope);
                }
                else
                    n1 = glm::cross(edge, prevSlope);
                const auto sqLen = glm::dot(n1, n1);
                if (sqLen > 0.0f)
                    n1 /= sqrt(sqLen);
                else
                {
                    const auto sqSize = glm::dot(edge, edge);
                    n1 = sqSize > 0.0f ? glm::vec3(-edge.z, 0.0f, edge.x) / sqrt(sqSize) : upV;
                }
                n2 = n1;

                if (isGambrel || isRound || isMansard)
                {
                    if (!isCut && isRound)
                    {
                        n = n1.xz();
                        sqRadius1 = glm::dot(pt1, n) - glm::dot((pt3 + pt4) / 2.0f, n);
                        n *= sqRadius1;
                        sqRadius1 *= sqRadius1;
                    }
                    nextSlope = glm::vec3(static_cast<float>(p4.x - p2.x), vSize, static_cast<float>(p4.y - p2.y));
                    const auto stepCount = isRound ? qRound(roofHeight) : 2;
                    const auto stripeCount = stepCount - 1;
                    for (int j = 0; j < stripeCount; j++)
                    {
                        const auto factorY = isRound ? static_cast<float>(j + 1) / stepCount : BOTTOM_PART_HEIGHT;
                        const auto factorP = sqrt(1.0f - factorY * factorY);
                        const auto upperY = factorY * roofHeight + height;
                        const auto t3 = p3 - PointI(qRound(prevSlope.x * factorP), qRound(prevSlope.z * factorP));
                        const auto t4 = p4 - PointI(qRound(nextSlope.x * factorP), qRound(nextSlope.z * factorP));
                        if (!isCut && isRound)
                        {
                            n2 = glm::vec3(n.x * vSize * factorP, sqRadius1 * factorY, n.y * vSize * factorP);
                            const auto sqLen = glm::dot(n2, n2);
                            n2 = sqLen > 0.0f ? n2 / sqrt(sqLen) : upV;
                        }
                        
                        vertices.append({glm::ivec2(t4.x, t4.y), zV, glm::vec2(upperY, terrainHeight), n2, colorVec});
                        const auto idx4 = vertexIndex++;
                        vertices.append({glm::ivec2(t3.x, t3.y), zV, glm::vec2(upperY, terrainHeight), n2, colorVec});
                        const auto idx3 = vertexIndex++;
                        vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idx2 = vertexIndex++;
                        vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idx1 = vertexIndex++;
                        
                        roofIndices.push_back(idx3);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx1);
                        
                        roofIndices.push_back(idx4);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx3);

                        if ((!isCut && !isRound) || isMansard)
                        {
                            const glm::vec3 slope(prevSlope.x * factorP, vSize * factorY, prevSlope.z * factorP);
                            n2 = glm::cross(edge, slope);
                            const auto sqLen = glm::dot(n2, n2);
                            n2 = sqLen > 0.0f ? n2 / sqrt(sqLen) : upV;
                            n1 = n2;
                        }

                        p1 = t3;
                        p2 = t4;
                        lowerY = upperY;
                        if (!isCut)
                            n1 = n2;
                    }
                    if (isRound && !isCut)
                        n2 = upV;
                }
                else if (isHalfHipped)
                {
                    const auto factorY = BOTTOM_PART_HEIGHT;
                    const auto factorP = sqrt(1.0f - factorY * factorY);
                    const auto upperY = factorY * roofHeight + height;
                    PointI t3, t4;
                    if (isCut)
                    {
                        const auto factor3 = (1.0f - factorP) * d1 / (d1 - d2);
                        const auto factor4 = factorP + factor3;
                        t3 = p1 + PointI(qRound(edge.x * factor3), qRound(edge.z * factor3));
                        t4 = p1 + PointI(qRound(edge.x * factor4), qRound(edge.z * factor4));
                        n1 = glm::vec3(-edge.z, 0.0f, edge.x);
                    }
                    else
                    {
                        pt3 += ridge * offset3;
                        pt4 += ridge * offset4;
                        const auto p5 = p0 + PointI(qRound(pt3.x), qRound(pt3.y));
                        const auto p6 = p0 + PointI(qRound(pt4.x), qRound(pt4.y));
                        const auto h = vSize * factorY;
                        const auto s1 = glm::vec3(static_cast<float>(p5.x - p1.x), h, static_cast<float>(p5.y - p1.y));
                        const auto s2 = glm::vec3(static_cast<float>(p6.x - p2.x), h, static_cast<float>(p6.y - p2.y));
                        t3 = p5 - PointI(qRound(s1.x * factorP), qRound(s1.z * factorP));
                        t4 = p6 - PointI(qRound(s2.x * factorP), qRound(s2.z * factorP));
                        const glm::vec3 slope(static_cast<float>(t3.x - p1.x), h, static_cast<float>(t3.y - p1.y));
                        n1 = glm::cross(edge, slope);
                        const auto sqLen = glm::dot(n1, n1);
                        n1 = sqLen > 0.0f ? n1 / sqrt(sqLen) : upV;
                    }

                    if (withWalls || !isCut)
                    {
                        vertices.append({glm::ivec2(t4.x, t4.y), zV, glm::vec2(upperY, terrainHeight), n1, colorVec});
                        const auto idx4 = vertexIndex++;
                        vertices.append({glm::ivec2(t3.x, t3.y), zV, glm::vec2(upperY, terrainHeight), n1, colorVec});
                        const auto idx3 = vertexIndex++;
                        vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idx2 = vertexIndex++;
                        vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idx1 = vertexIndex++;

                        roofIndices.push_back(idx3);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx1);

                        roofIndices.push_back(idx4);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx3);
                    }

                    const auto h = vSize * (1.0f - factorY);
                    const glm::vec3 slope(static_cast<float>(p3.x - t3.x), h, static_cast<float>(p3.y - t3.y));
                    n2 = glm::cross(edge, slope);
                    const auto sqLen = glm::dot(n2, n2);
                    n2 = sqLen > 0.0f ? n2 / sqrt(sqLen) : upV;

                    p1 = t3;
                    p2 = t4;
                    lowerY = upperY;
                    n1 = n2;
                }
                else if (isSawtooth)
                {
                    if (isCut)
                    {
                        vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idxCenter = vertexIndex++;
                        vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idx2 = vertexIndex++;
                        vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
                        const auto idx1 = vertexIndex++;
                        vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(total, terrainHeight), n1, colorVec});
                        const auto idxCenterTop = vertexIndex++;
                        const auto& hp = d1 > 0.0f ? p1 : p2;
                        vertices.append({glm::ivec2(hp.x, hp.y), zV, glm::vec2(total, terrainHeight), n1, colorVec});
                        const auto idxSideTop = vertexIndex++;

                        roofIndices.push_back(d1 < 0.0f ? idxCenterTop : idxSideTop);
                        roofIndices.push_back(idxCenter);
                        roofIndices.push_back(idx1);

                        roofIndices.push_back(d2 < 0.0f ? idxCenterTop : idxSideTop);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idxCenter);

                        continue;
                    }
                    else if (isSawBack && withWalls)
                    {
                        const auto n3 = glm::vec3(-edge.z, 0.0f, edge.x);
                        vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(total, terrainHeight), n3, colorVec});
                        auto idx4 = vertexIndex++;
                        vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(total, terrainHeight), n3, colorVec});
                        auto idx3 = vertexIndex++;
                        vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(lowerY, terrainHeight), n3, colorVec});
                        auto idx2 = vertexIndex++;
                        vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n3, colorVec});
                        auto idx1 = vertexIndex++;
                        
                        roofIndices.push_back(idx3);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx1);
                        
                        roofIndices.push_back(idx4);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx3);

                        vertices.append({glm::ivec2(p4.x, p4.y), zV, glm::vec2(total, terrainHeight), n3, colorVec});
                        idx4 = vertexIndex++;
                        vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(total, terrainHeight), n3, colorVec});
                        idx3 = vertexIndex++;
                        vertices.append({glm::ivec2(p4.x, p4.y), zV, glm::vec2(lowerY, terrainHeight), n3, colorVec});
                        idx2 = vertexIndex++;
                        vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(lowerY, terrainHeight), n3, colorVec});
                        idx1 = vertexIndex++;
                        
                        roofIndices.push_back(idx3);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx1);
                        
                        roofIndices.push_back(idx4);
                        roofIndices.push_back(idx2);
                        roofIndices.push_back(idx3);
                    }
                }

                const auto top = isSawBack ? lowerY : total;
                const auto bottom = isSawBack ? total : lowerY;
                vertices.append({glm::ivec2(p4.x, p4.y), zV, glm::vec2(top, terrainHeight), n2, colorVec});
                const auto idx4 = vertexIndex++;
                vertices.append({glm::ivec2(p3.x, p3.y), zV, glm::vec2(top, terrainHeight), n2, colorVec});
                const auto idx3 = vertexIndex++;
                vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(bottom, terrainHeight), n1, colorVec});
                const auto idx2 = vertexIndex++;
                vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(bottom, terrainHeight), n1, colorVec});
                const auto idx1 = vertexIndex++;
                
                roofIndices.push_back(idx3);
                roofIndices.push_back(idx2);
                roofIndices.push_back(idx1);
                
                roofIndices.push_back(idx4);
                roofIndices.push_back(idx2);
                roofIndices.push_back(idx3);

                continue;
            }
            vertices.append({glm::ivec2(p2.x, p2.y), zV, glm::vec2(lowerY, terrainHeight), n2, colorVec});
            roofIndices.push_back(vertexIndex++);
            vertices.append({glm::ivec2(p1.x, p1.y), zV, glm::vec2(lowerY, terrainHeight), n1, colorVec});
            roofIndices.push_back(vertexIndex++);
            prevSlope = nextSlope;
            sqRadius1 = sqRadius2;
            n1 = n2;
        }
        cutMeshForTile(
            roofIndices,
            vertices,
            indices,
            currentVertexOffset,
            minTile31,
            maxTile31);
    }

    withRoof = withRoof && isSkillion && roofHeight > 0.0f;

    if (!withSeparateRoof || isSkillion)
    {
        // Construct flat top side of the mesh
        std::vector<std::vector<std::array<int32_t, 2>>> topPolygon;
        std::vector<std::array<int32_t, 2>> outerRing;
        for (const auto& p : points31)
        {
            const auto h = withRoof ? height + getSkillionHeight(p, base, ridgeN, factor) : height;
            vertices.append({glm::ivec2(p.x, p.y), zV, glm::vec2(h, terrainHeight), upV, colorVec});
            outerRing.push_back({p.x, p.y});
        }
        topPolygon.push_back(std::move(outerRing));
        for (const auto& innerPoly : innerPolygons)
        {
            std::vector<std::array<int32_t, 2>> innerRing;
            for (const auto& p : innerPoly)
            {
                const auto h = withRoof ? height + getSkillionHeight(p, base, ridgeN, factor) : height;
                vertices.append({glm::ivec2(p.x, p.y), zV, glm::vec2(h, terrainHeight), upV, colorVec});
                innerRing.push_back({p.x, p.y});
            }
            topPolygon.push_back(std::move(innerRing));
        }
        cutMeshForTile(
            mapbox::earcut<uint16_t>(topPolygon),
            vertices,
            indices,
            currentVertexOffset,
            minTile31,
            maxTile31);
    }

    if (!withWalls)
    {
        // Reverse the clipped roof indices to draw each triangle with both windings.
        for (auto i = indices.size(); i > firstRoofIndex; --i)
        {
            const auto index = indices.at(i - 1);
            indices.append(index);
        }
        return;
    }

    if (height <= 0.0f && !withRoof)
        return;

    // Construct walls of the mesh
    const bool withPassages = !passages.isEmpty();
    const auto stageCount = withPassages ? 2 : 1;
    for (int stage = 0; stage < stageCount; stage++)
    {
        for (int polyIdx = -1; polyIdx < innerPolygons.size(); polyIdx++)
        {
            const auto& points = polyIdx < 0 ? points31 : innerPolygons[polyIdx];

            int count = polyIdx < 0 ? edgePointsCount : points.size();
            if (count < 3)
                continue;

            glm::vec3 prevNormal, nextNormal;
            bool prevCurved = false;
            bool nextCurved = false;
            for (int i = 0; i < count + 1; i++)
            {
                const auto& point31_i = points[i % count];
                auto point31_next = points[(i + 1) % count];
                auto point31_future = points[(i + 2) % count];
                auto nextSide = glm::dvec2(point31_future.x - point31_next.x, point31_future.y - point31_next.y);
                auto nextSideLengthSqr = nextSide.x * nextSide.x + nextSide.y * nextSide.y;
                if (i > 0 && nextSideLengthSqr < MIN_ALLOWED_SQR_DISTANCE)
                {
                    i++;
                    point31_next = points[(i + 1) % count];
                    point31_future = points[(i + 2) % count];
                    nextSide = glm::dvec2(point31_future.x - point31_next.x, point31_future.y - point31_next.y);
                    nextSideLengthSqr = nextSide.x * nextSide.x + nextSide.y * nextSide.y;
                }
                const auto nextSideN = nextSide / qSqrt(nextSideLengthSqr);
                const auto side = glm::dvec2(point31_next.x - point31_i.x, point31_next.y - point31_i.y);
                const auto sideLengthSqr = side.x * side.x + side.y * side.y;
                if (qFuzzyIsNull(sideLengthSqr))
                    continue;
                const auto sideLength = qSqrt(sideLengthSqr);
                const auto sideN = side / sideLength;
                prevCurved = nextCurved;
                if (prevCurved)
                    prevNormal = nextNormal;
                nextNormal = calculateNormalFrom2Points(point31_i, point31_next);
                if (!prevCurved)
                    prevNormal = nextNormal;
                nextCurved = glm::dot(sideN, nextSideN) >= MIN_COSINE_CURVED_WALL;
                if (nextCurved)
                {
                    const auto avgLine = glm::normalize(sideN + nextSideN);
                    nextNormal = glm::vec3(-avgLine.y, 0.0f, avgLine.x);
                }

                if (i == 0)
                    continue;

                const auto width31 = static_cast<float>(sideLength);

                QList<PassagePrimitive*> passagePrimitives;
                if (withPassages)
                {
                    const auto hSize = prevCurved || nextCurved ? -width31 * 2.0f : width31;
                    const auto vSize = height - minHeight;

                    for (auto passage : passages)
                    {
                        const auto minTop = passage->height / PASSAGE_DEFAULT_HEIGHT;
                        if (height <= minTop)
                            continue;
                        if (!passage->preStart || stage > 0)
                        {
                            const auto halfN = static_cast<double>(passage->halfWidth31) / sideLength;
                            const auto minGapN = halfN / PASSAGE_DEFAULT_WIDTH;
                            const auto distN = glm::dot(glm::dvec2(
                                passage->startingPoint.x - point31_i.x,
                                passage->startingPoint.y - point31_i.y), side) / sideLengthSqr;
                            if (distN > 0.0 && distN < 1.0 && distN > minGapN && 1.0 - distN > minGapN)
                            {
                                const auto inaccuracy = glm::dot(glm::dvec2(sideN.y, -sideN.x), glm::dvec2(
                                    passage->startingSegment.x, passage->startingSegment.y)) * PASSAGE_MAX_WALL_GAP;
                                auto proj = side * distN;
                                auto proj31 = PointI(qRound(proj.x), qRound(proj.y));
                                const auto point31 = point31_i + proj31;
                                const auto dist = (point31 - passage->startingPoint).norm();
                                if (dist < inaccuracy && (stage < 1 || (passage->preStart && !passage->withStart)))
                                {
                                    if (stage < 1 || !passage->useWide)
                                    {
                                        const bool useWide = distN > halfN && 1.0 - distN > halfN && passage->useWide;
                                        passage->useWide = useWide;
                                        if (!useWide)
                                            passage->height = qMin(passage->height, PASSAGE_DEFAULT_HEIGHT / 2.0f);
                                        const auto passageHeight = qMin(passage->height,
                                            height - passage->height < minTop ? height - minTop : passage->height);
                                        passage->height = passageHeight;
                                        const auto vOffset = passageHeight / height;
                                        const auto backDistance = useWide ? halfN : minGapN;
                                        proj = side * backDistance;
                                        proj31 = PointI(qRound(proj.x), qRound(proj.y));
                                        const auto pointLeft = point31 - proj31;
                                        const auto leftN =
                                            prevCurved ? 0.5f : static_cast<float>(distN - backDistance);
                                        const auto leftNormal = prevCurved ? glm::normalize(
                                            prevNormal + (nextNormal - prevNormal) * leftN) : prevNormal;
                                        passage->startBottomLeft =
                                            BuildingVertex{glm::ivec2(pointLeft.x, pointLeft.y),
                                            glm::vec4(leftN, 0.0f, hSize, vSize),
                                            glm::vec2(minHeight, baseTerrainHeight), leftNormal, colorVec};
                                        passage->startTopLeft =
                                            BuildingVertex{glm::ivec2(pointLeft.x, pointLeft.y),
                                            glm::vec4(leftN, vOffset, hSize, vSize),
                                            glm::vec2(passageHeight, terrainHeight), leftNormal, colorVec};
                                        const auto forthDistance = useWide ? halfN : minGapN;
                                        proj = side * forthDistance;
                                        proj31 = PointI(qRound(proj.x), qRound(proj.y));
                                        const auto pointRight = point31 + proj31;
                                        const auto rightN =
                                            nextCurved ? 0.5f : static_cast<float>(distN + forthDistance);
                                        const auto rightNormal = nextCurved ? glm::normalize(
                                            prevNormal + (nextNormal - prevNormal) * rightN) : nextNormal;
                                        passage->startBottomRight =
                                            BuildingVertex{glm::ivec2(pointRight.x, pointRight.y),
                                            glm::vec4(rightN, 0.0f, hSize, vSize),
                                            glm::vec2(minHeight, baseTerrainHeight), rightNormal, colorVec};
                                        passage->startTopRight =
                                            BuildingVertex{glm::ivec2(pointRight.x, pointRight.y),
                                            glm::vec4(rightN, vOffset, hSize, vSize),
                                            glm::vec2(passageHeight, terrainHeight), rightNormal, colorVec};
                                        passage->gapStartingPoint.x = qRound((distN - backDistance) * sideLength);
                                        passage->gapStartingPoint.y = qRound((distN + forthDistance) * sideLength);
                                        passage->preStart = true;
                                    }
                                    if (stage > 0)
                                    {
                                        passage->putStart = true;
                                        passage->withStart = true;
                                        passagePrimitives.append(passage);
                                    }
                                    continue;
                                }
                            }
                        }
                        if (!passage->preEnd || stage > 0)
                        {
                            const auto halfN = static_cast<double>(passage->halfWidth31) / sideLength;
                            const auto minGapN = halfN / PASSAGE_DEFAULT_WIDTH;
                            const auto distN = glm::dot(glm::dvec2(
                                passage->endingPoint.x - point31_i.x,
                                passage->endingPoint.y - point31_i.y), side) / sideLengthSqr;
                            if (distN > 0.0 && distN < 1.0 && distN > minGapN && 1.0 - distN > minGapN)
                            {
                                const auto inaccuracy = glm::dot(glm::dvec2(-sideN.y, sideN.x), glm::dvec2(
                                    passage->endingSegment.x, passage->endingSegment.y)) * PASSAGE_MAX_WALL_GAP;
                                auto proj = side * distN;
                                auto proj31 = PointI(qRound(proj.x), qRound(proj.y));
                                const auto point31 = point31_i + proj31;
                                const auto dist = (point31 - passage->endingPoint).norm();
                                if (dist < inaccuracy && (stage < 1 || (passage->preEnd && !passage->withEnd)))
                                {
                                    if (stage < 1 || !passage->useWide)
                                    {
                                        const bool useWide = distN > halfN && 1.0 - distN > halfN && passage->useWide;
                                        passage->useWide = useWide;
                                        if (!useWide)
                                            passage->height = qMin(passage->height, PASSAGE_DEFAULT_HEIGHT / 2.0f);
                                        const auto passageHeight = qMin(passage->height,
                                            height - passage->height < minTop ? height - minTop : passage->height);
                                        passage->height = passageHeight;
                                        const auto vOffset = passageHeight / height;
                                        const auto backDistance = useWide ? halfN : minGapN;
                                        proj = side * backDistance;
                                        proj31 = PointI(qRound(proj.x), qRound(proj.y));
                                        const auto pointLeft = point31 - proj31;
                                        const auto leftN =
                                            prevCurved ? 0.5f : static_cast<float>(distN - backDistance);
                                        const auto leftNormal = prevCurved ? glm::normalize(
                                            prevNormal + (nextNormal - prevNormal) * leftN) : prevNormal;
                                        passage->endBottomLeft =
                                            BuildingVertex{glm::ivec2(pointLeft.x, pointLeft.y),
                                            glm::vec4(leftN, 0.0f, hSize, vSize),
                                            glm::vec2(minHeight, baseTerrainHeight), leftNormal, colorVec};
                                        passage->endTopLeft =
                                            BuildingVertex{glm::ivec2(pointLeft.x, pointLeft.y),
                                            glm::vec4(leftN, vOffset, hSize, vSize),
                                            glm::vec2(passageHeight, terrainHeight), leftNormal, colorVec};
                                        const auto forthDistance = useWide ? halfN : minGapN;
                                        proj = side * forthDistance;
                                        proj31 = PointI(qRound(proj.x), qRound(proj.y));
                                        const auto pointRight = point31 + proj31;
                                        const auto rightN =
                                            nextCurved ? 0.5f : static_cast<float>(distN + forthDistance);
                                        const auto rightNormal = nextCurved ? glm::normalize(
                                            prevNormal + (nextNormal - prevNormal) * rightN) : nextNormal;
                                        passage->endBottomRight =
                                            BuildingVertex{glm::ivec2(pointRight.x, pointRight.y),
                                            glm::vec4(rightN, 0.0f, hSize, vSize),
                                            glm::vec2(minHeight, baseTerrainHeight), rightNormal, colorVec};
                                        passage->endTopRight =
                                            BuildingVertex{glm::ivec2(pointRight.x, pointRight.y),
                                            glm::vec4(rightN, vOffset, hSize, vSize),
                                            glm::vec2(passageHeight, terrainHeight), rightNormal, colorVec};
                                        passage->gapEndingPoint.x = qRound((distN - backDistance) * sideLength);
                                        passage->gapEndingPoint.y = qRound((distN + forthDistance) * sideLength);
                                        passage->preEnd = true;
                                    }
                                    if (stage > 0)
                                    {
                                        passage->putEnd = true;
                                        passage->withEnd = true;
                                        passagePrimitives.append(passage);
                                    }
                                }
                            }
                        }
                    }
                    if (stage < 1)
                        continue;
                }

                generateBuildingWall(
                    vertices,
                    indices,
                    point31_i,
                    point31_next,
                    prevNormal,
                    nextNormal,
                    prevCurved,
                    nextCurved,
                    withSeparateRoof,
                    minHeight,
                    withRoof ? height + getSkillionHeight(point31_i, base, ridgeN, factor) : height,
                    withRoof ? height + getSkillionHeight(point31_next, base, ridgeN, factor) : height,
                    baseTerrainHeight,
                    terrainHeight,
                    width31,
                    minTile31,
                    maxTile31,
                    colorVec,
                    passagePrimitives);
            }
        }
    }

    for (auto passage : passages)
    {
        if (!passage->withStart || !passage->withEnd || passage->putStart || passage->putEnd)
            continue;

        auto& points31 = passage->primitive->sourceObject->points31;
        int segCount = points31.size() - 1;
        if (segCount == 1)
        {
            uint16_t baseVertexOffset = vertices.size();

            auto n = calculateNormalFrom2Points(
                PointI(passage->startTopLeft.location31.x, passage->startTopLeft.location31.y),
                PointI(passage->endTopRight.location31.x, passage->endTopRight.location31.y));
            vertices.append(passage->endBottomRight);
            vertices.last().normal = n;
            vertices.append(passage->endTopRight);
            vertices.last().normal = n;
            vertices.append(passage->startTopLeft);
            vertices.last().normal = n;
            vertices.append(passage->startBottomLeft);
            vertices.last().normal = n;

            cutMeshForTile(
                fullSideIndices,
                vertices,
                indices,
                baseVertexOffset,
                minTile31,
                maxTile31);

            baseVertexOffset = vertices.size();

            n = calculateNormalFrom2Points(
                PointI(passage->endTopLeft.location31.x, passage->endTopLeft.location31.y),
                PointI(passage->startTopRight.location31.x, passage->startTopRight.location31.y));
            vertices.append(passage->startBottomRight);
            vertices.last().normal = n;
            vertices.append(passage->startTopRight);
            vertices.last().normal = n;
            vertices.append(passage->endTopLeft);
            vertices.last().normal = n;
            vertices.append(passage->endBottomLeft);
            vertices.last().normal = n;

            cutMeshForTile(
                fullSideIndices,
                vertices,
                indices,
                baseVertexOffset,
                minTile31,
                maxTile31);

            baseVertexOffset = vertices.size();

            n = glm::vec3(0.0f, -1.0f, 0.0f);
            vertices.append(passage->endTopRight);
            vertices.last().normal = n;
            vertices.append(passage->endTopLeft);
            vertices.last().normal = n;
            vertices.append(passage->startTopRight);
            vertices.last().normal = n;
            vertices.append(passage->startTopLeft);
            vertices.last().normal = n;

            cutMeshForTile(
                fullSideIndices,
                vertices,
                indices,
                baseVertexOffset,
                minTile31,
                maxTile31);
        }
        else
        {
            auto startBottomRight = passage->startBottomRight;
            auto startTopRight = passage->startTopRight;
            auto startTopLeft = passage->startTopLeft;
            auto startBottomLeft = passage->startBottomLeft;
            BuildingVertex endBottomRight, endTopRight, endTopLeft, endBottomLeft;
            auto prev = PointD(points31[1] - points31[0]).normalized();
            for (int i = 0; i < segCount; i++)
            {
                if (i + 1 == segCount)
                {
                    endBottomRight = passage->endBottomLeft;
                    endTopRight = passage->endTopLeft;
                    endTopLeft = passage->endTopRight;
                    endBottomLeft = passage->endBottomRight;
                }
                else
                {
                    const auto endRange = static_cast<double>(i + 1) / static_cast<double>(segCount);
                    endBottomRight = getIntersection(passage->startBottomRight, passage->endBottomLeft, endRange);
                    endTopRight = getIntersection(passage->startTopRight, passage->endTopLeft, endRange);
                    endTopLeft = getIntersection(passage->startTopLeft, passage->endTopRight, endRange);
                    endBottomLeft = getIntersection(passage->startBottomLeft, passage->endBottomRight, endRange);
                    const auto next = PointD(points31[i + 2] - points31[i + 1]).normalized();
                    const auto mN = (PointD(prev.y, -prev.x) + PointD(next.y, -next.x)).normalized();
                    const auto mid = mN * static_cast<double>(passage->halfWidth31)
                        / qMax(glm::dot(glm::dvec2(mN.x, mN.y), glm::dvec2(prev.y, -prev.x)), 0.1);
                    const auto v = PointI(qRound(mid.x) , qRound(mid.y));
                    const auto leftPoint = points31[i + 1] + v;
                    const auto rightPoint = points31[i + 1] - v;
                    endBottomLeft.location31 = glm::ivec2(leftPoint.x, leftPoint.y);
                    endTopLeft.location31 = endBottomLeft.location31;
                    endBottomRight.location31 = glm::ivec2(rightPoint.x, rightPoint.y);
                    endTopRight.location31 = endBottomRight.location31;
                    prev = next;
                }

                uint16_t baseVertexOffset = vertices.size();

                auto n = calculateNormalFrom2Points(
                    PointI(startTopLeft.location31.x, startTopLeft.location31.y),
                    PointI(endTopLeft.location31.x, endTopLeft.location31.y));
                vertices.append(endBottomLeft);
                vertices.last().normal = n;
                vertices.append(endTopLeft);
                vertices.last().normal = n;
                vertices.append(startTopLeft);
                vertices.last().normal = n;
                vertices.append(startBottomLeft);
                vertices.last().normal = n;

                cutMeshForTile(
                    fullSideIndices,
                    vertices,
                    indices,
                    baseVertexOffset,
                    minTile31,
                    maxTile31);

                baseVertexOffset = vertices.size();

                n = calculateNormalFrom2Points(
                    PointI(endTopRight.location31.x, endTopRight.location31.y),
                    PointI(startTopRight.location31.x, startTopRight.location31.y));
                vertices.append(startBottomRight);
                vertices.last().normal = n;
                vertices.append(startTopRight);
                vertices.last().normal = n;
                vertices.append(endTopRight);
                vertices.last().normal = n;
                vertices.append(endBottomRight);
                vertices.last().normal = n;

                cutMeshForTile(
                    fullSideIndices,
                    vertices,
                    indices,
                    baseVertexOffset,
                    minTile31,
                    maxTile31);

                baseVertexOffset = vertices.size();

                n = glm::vec3(0.0f, -1.0f, 0.0f);
                vertices.append(endTopLeft);
                vertices.last().normal = n;
                vertices.append(endTopRight);
                vertices.last().normal = n;
                vertices.append(startTopRight);
                vertices.last().normal = n;
                vertices.append(startTopLeft);
                vertices.last().normal = n;

                cutMeshForTile(
                    fullSideIndices,
                    vertices,
                    indices,
                    baseVertexOffset,
                    minTile31,
                    maxTile31);

                startBottomRight = endBottomRight;
                startTopRight = endTopRight;
                startTopLeft = endTopLeft;
                startBottomLeft = endBottomLeft;
            }
        }
    }
}

inline OsmAnd::BuildingVertex Map3DObjectsTiledProvider_P::getIntersection(
    const BuildingVertex& startVertex,
    const BuildingVertex& endVertex,
    const double range,
    const int startIndex /* = 0 */,
    const int endIndex /* = 0 */,
    QVector<PointD>* coords /* = nullptr */) const
{
    BuildingVertex vertex = startVertex;
    if (coords)
    {
        auto startPoint = coords->value(startIndex, PointD(startVertex.location31));
        auto endPoint = coords->value(endIndex, PointD(endVertex.location31));
        auto location31(startPoint + (endPoint - startPoint) * range);
        coords->append(location31);
        vertex.location31.x = qRound(location31.x);
        vertex.location31.y = qRound(location31.y);
    }
    else
    {
        vertex.location31.x += qRound(static_cast<double>(endVertex.location31.x - startVertex.location31.x) * range);
        vertex.location31.y += qRound(static_cast<double>(endVertex.location31.y - startVertex.location31.y) * range);
    }
    vertex.sizes = glm::dvec4(vertex.sizes) + glm::dvec4(endVertex.sizes - startVertex.sizes) * range;
    if (startVertex.heights.x != 0.0f && endVertex.heights.x != 0.0f)
        vertex.heights = glm::dvec2(vertex.heights) + glm::dvec2(endVertex.heights - startVertex.heights) * range;
    else
    {
        vertex.sizes.y = 0.0f;
        vertex.heights.x = 0.0f;
        vertex.heights.y = startVertex.heights.x == 0.0f ? startVertex.heights.y : endVertex.heights.y;
    }
    const auto factor = static_cast<float>(range);
    vertex.normal = glm::normalize(startVertex.normal + (endVertex.normal - startVertex.normal) * factor);
    vertex.color += (endVertex.color - startVertex.color) * factor;
    return vertex;
}

inline void Map3DObjectsTiledProvider_P::appendOneTriangle(
    QVector<BuildingVertex>& vertices,
    QVector<uint16_t>& outIndices,
    QVector<PointD>& coords,
    uint16_t& index,
    const double max,
    const double ad,
    const double bd,
    const double cd,
    const int ai,
    const int bi,
    const int ci,
    const int offset) const
{
    if (vertices[ai].heights.x != 0.0f)
    {
        outIndices.append(ai);
        vertices.append(getIntersection(
            vertices[bi], vertices[ai], (max - bd) / (ad - bd), bi - offset, ai - offset, &coords));
        outIndices.append(index++);
        vertices.append(getIntersection(
            vertices[ci], vertices[ai], (max - cd) / (ad - cd), ci - offset, ai - offset, &coords));
        outIndices.append(index++);
    }
}

inline void Map3DObjectsTiledProvider_P::appendTwoTriangles(
    QVector<BuildingVertex>& vertices,
    QVector<uint16_t>& outIndices,
    QVector<PointD>& coords,
    uint16_t& index,
    const double max,
    const double ad,
    const double bd,
    const double cd,
    const int ai,
    const int bi,
    const int ci,
    const int offset) const
{
    int count = 0;
    if (vertices[ai].heights.x != 0.0f || vertices[bi].heights.x != 0.0f)
    {
        vertices.append(getIntersection(
            vertices[bi], vertices[ai], (max - bd) / (ad - bd), bi - offset, ai - offset, &coords));
        count++;
    }
    if (vertices[ai].heights.x != 0.0f || vertices[ci].heights.x != 0.0f)
    {
        vertices.append(getIntersection(
            vertices[ci], vertices[ai], (max - cd) / (ad - cd), ci - offset, ai - offset, &coords));
        count++;
    }
    if (count > 0)
    {
        outIndices.append(bi);
        outIndices.append(ci);
        outIndices.append(index);
        if (count > 1)
        {
            outIndices.append(index++);
            outIndices.append(ci);
            outIndices.append(index);
        }
        index++;
    }
}

template <typename T>
void Map3DObjectsTiledProvider_P::cutMeshAlongMaxEdge(
    const T& indices,
    QVector<BuildingVertex>& vertices,
    uint16_t& index,
    QVector<uint16_t>& outIndices,
    QVector<PointD>& coords,
    const uint16_t baseOffset,
    const int offset,
    const double maxValue,
    const bool getY) const
{
    auto count = indices.size();
    for (int i = 0; i < count; i += 3)
    {
        const int ai = indices[i] + baseOffset;
        const int bi = indices[i + 1] + baseOffset;
        const int ci = indices[i + 2] + baseOffset;
        PointD point = coords.value(ai - offset, PointD(vertices[ai].location31));
        const auto a = getY ? point.y : point.x;
        point = coords.value(bi - offset, PointD(vertices[bi].location31));
        const auto b = getY ? point.y : point.x;
        point = coords.value(ci - offset, PointD(vertices[ci].location31));
        const auto c = getY ? point.y : point.x;
        if (a > maxValue && b > maxValue && c > maxValue)
            continue;
        if (a <= maxValue && b <= maxValue && c <= maxValue)
        {
            outIndices.append(static_cast<uint16_t>(ai));
            outIndices.append(static_cast<uint16_t>(bi));
            outIndices.append(static_cast<uint16_t>(ci));
        }
        else if (b <= maxValue && c <= maxValue)
            appendTwoTriangles(vertices, outIndices, coords, index, maxValue, a, b, c, ai, bi, ci, offset);
        else if (a <= maxValue && c <= maxValue)
            appendTwoTriangles(vertices, outIndices, coords, index, maxValue, b, c, a, bi, ci, ai, offset);
        else if (a <= maxValue && b <= maxValue)
            appendTwoTriangles(vertices, outIndices, coords, index, maxValue, c, a, b, ci, ai, bi, offset);
        else if (a <= maxValue)
            appendOneTriangle(vertices, outIndices, coords, index, maxValue, a, b, c, ai, bi, ci, offset);
        else if (b <= maxValue)
            appendOneTriangle(vertices, outIndices, coords, index, maxValue, b, c, a, bi, ci, ai, offset);
        else
            appendOneTriangle(vertices, outIndices, coords, index, maxValue, c, a, b, ci, ai, bi, offset);
    }
}

template void Map3DObjectsTiledProvider_P::cutMeshAlongMaxEdge<std::vector<uint16_t>>(
    const std::vector<uint16_t>&,
    QVector<BuildingVertex>&,
    uint16_t&,
    QVector<uint16_t>&,
    QVector<PointD>&,
    const uint16_t,
    const int,
    const double,
    const bool) const;

template void Map3DObjectsTiledProvider_P::cutMeshAlongMaxEdge<QVector<uint16_t>>(
    const QVector<uint16_t>&,
    QVector<BuildingVertex>&,
    uint16_t&,
    QVector<uint16_t>&,
    QVector<PointD>&,
    const uint16_t,
    const int,
    const double,
    const bool) const;

void Map3DObjectsTiledProvider_P::cutMeshAlongMinEdge(
    const QVector<uint16_t>& indices,
    QVector<BuildingVertex>& vertices,
    uint16_t& index,
    QVector<uint16_t>& outIndices,
    QVector<PointD>& coords,
    const int offset,
    const double minValue,
    const bool getY) const
{
    auto count = indices.size();
    for (int i = 0; i < count; i += 3)
    {
        const int ai = indices[i];
        const int bi = indices[i + 1];
        const int ci = indices[i + 2];
        PointD point = coords.value(ai - offset, PointD(vertices[ai].location31));
        const auto a = getY ? point.y : point.x;
        point = coords.value(bi - offset, PointD(vertices[bi].location31));
        const auto b = getY ? point.y : point.x;
        point = coords.value(ci - offset, PointD(vertices[ci].location31));
        const auto c = getY ? point.y : point.x;
        if (a < minValue && b < minValue && c < minValue)
            continue;
        if (a >= minValue && b >= minValue && c >= minValue)
        {
            outIndices.append(static_cast<uint16_t>(ai));
            outIndices.append(static_cast<uint16_t>(bi));
            outIndices.append(static_cast<uint16_t>(ci));
        }
        else if (b >= minValue && c >= minValue)
            appendTwoTriangles(vertices, outIndices, coords, index, minValue, a, b, c, ai, bi, ci, offset);
        else if (a >= minValue && c >= minValue)
            appendTwoTriangles(vertices, outIndices, coords, index, minValue, b, c, a, bi, ci, ai, offset);
        else if (a >= minValue && b >= minValue)
            appendTwoTriangles(vertices, outIndices, coords, index, minValue, c, a, b, ci, ai, bi, offset);
        else if (a >= minValue)
            appendOneTriangle(vertices, outIndices, coords, index, minValue, a, b, c, ai, bi, ci, offset);
        else if (b >= minValue)
            appendOneTriangle(vertices, outIndices, coords, index, minValue, b, c, a, bi, ci, ai, offset);
        else
            appendOneTriangle(vertices, outIndices, coords, index, minValue, c, a, b, ci, ai, bi, offset);
    }
}

void Map3DObjectsTiledProvider_P::cutMeshForTile(
    const std::vector<uint16_t>& indices,
    QVector<BuildingVertex>& vertices,
    QVector<uint16_t>& outIndices,
    const uint16_t baseOffset,
    const PointD& minTile31,
    const PointD& maxTile31) const
{
    auto index = static_cast<uint16_t>(vertices.size());
    QVector<uint16_t> tmpIndices, midIndices;
    QVector<PointD> midCoords;
    int offset = index;
    cutMeshAlongMaxEdge(indices, vertices, index, midIndices, midCoords, baseOffset, offset, maxTile31.x, false);
    tmpIndices.clear();
    cutMeshAlongMinEdge(midIndices, vertices, index, tmpIndices, midCoords, offset, minTile31.x, false);
    midIndices.clear();
    cutMeshAlongMaxEdge(tmpIndices, vertices, index, midIndices, midCoords, 0, offset, maxTile31.y, true);
    cutMeshAlongMinEdge(midIndices, vertices, index, outIndices, midCoords, offset, minTile31.y, true);
}


void Map3DObjectsTiledProvider_P::accumulateElevationForPoint(
    const PointI& point31,
    ZoomLevel zoom,
    const QHash<TileId, std::shared_ptr<IMapElevationDataProvider::Data>>& elevationDataMap,
    float& maxElevationMeters,
    float& minElevationMeters,
    bool& hasElevationSample) const
{
    const auto zoomLevelDelta = MaxZoomLevel - zoom;
    const auto tileId = TileId::fromXY(point31.x >> zoomLevelDelta, point31.y >> zoomLevelDelta);
    const auto& elevationData = elevationDataMap.value(tileId);
    if (!elevationData)
        return;
    const PointI tile31(tileId.x << zoomLevelDelta, tileId.y << zoomLevelDelta);
    const auto offsetInTile = point31 - tile31;
    const auto tileSize31 = 1u << zoomLevelDelta;
    PointF offsetInTileN(
        static_cast<float>(static_cast<double>(offsetInTile.x) / tileSize31),
        static_cast<float>(static_cast<double>(offsetInTile.y) / tileSize31)
    );

    float elevationInMeters = 0.0f;
    if (elevationData->getValue(offsetInTileN, elevationInMeters))
    {
        if (!hasElevationSample)
        {
            maxElevationMeters = elevationInMeters;
            minElevationMeters = elevationInMeters;
            hasElevationSample = true;
        }
        else
        {
            if (elevationInMeters > maxElevationMeters)
            {
                maxElevationMeters = elevationInMeters;
            }
            if (elevationInMeters < minElevationMeters)
            {
                minElevationMeters = elevationInMeters;
            }
        }
    }
}

void Map3DObjectsTiledProvider_P::setElevationDataProvider(
    const std::shared_ptr<IMapElevationDataProvider>& elevationProvider)
{
    QWriteLocker scopedLocker(&_elevationProviderLock);
    _elevationProvider = elevationProvider;
}

void Map3DObjectsTiledProvider_P::addObjectColor(const TileId& location31, const FColorRGB& color)
{
    QWriteLocker scopedLocker(&_objectColorsLock);

    _objectColors.insert(location31, color);
}

bool Map3DObjectsTiledProvider_P::removeObjectColor(const TileId& location31)
{
    QWriteLocker scopedLocker(&_objectColorsLock);

    return _objectColors.remove(location31) > 0;
}

bool Map3DObjectsTiledProvider_P::removeAllObjectColors()
{
    QWriteLocker scopedLocker(&_objectColorsLock);

    if (_objectColors.isEmpty())
        return false;

    _objectColors.clear();

    return true;
}

glm::vec3 Map3DObjectsTiledProvider_P::calculateNormalFrom2Points(PointI point31_i, PointI point31_next) const
{
    const float dx = static_cast<float>(point31_next.x - point31_i.x);
    const float dz = static_cast<float>(point31_next.y - point31_i.y);

    glm::vec3 n(-dz, 0.0f, dx);
    const float sqLen = glm::dot(n, n);
    n = sqLen > 0.0f ? n / sqrt(sqLen) : glm::vec3(0.0f, 0.0f, 1.0f);

    return n;
}

void Map3DObjectsTiledProvider_P::generateBuildingWall(
    QVector<BuildingVertex>& vertices,
    QVector<uint16_t>& indices,
    const PointI& point31_i,
    const PointI& point31_next,
    const glm::vec3& prevNormal,
    const glm::vec3& nextNormal,
    bool prevCurved,
    bool nextCurved,
    bool withRoof,
    float minHeight,
    float height1,
    float height2,
    float baseTerrainHeight,
    float terrainHeight,
    float width31,
    const PointD& minTile31,
    const PointD& maxTile31,
    const glm::vec4& colorVec,
    QList<PassagePrimitive*>& passagePrimitives) const
{
    const uint16_t baseVertexOffset = vertices.size();

    // Should match the side order (counter-clockwise)
    const auto hSize = prevCurved || nextCurved ? -width31 * 2.0f : width31;
    const auto vSize1 = height1 - minHeight;
    const auto vSize2 = height2 - minHeight;
    vertices.append({glm::ivec2(point31_next.x, point31_next.y),
        glm::vec4(nextCurved ? 0.5f : 1.0f, withRoof ? 0.5f : 0.0f, hSize, vSize2),
        glm::vec2(minHeight, baseTerrainHeight), nextNormal, colorVec});
    vertices.append({glm::ivec2(point31_next.x, point31_next.y),
        glm::vec4(nextCurved ? 0.5f : 1.0f, withRoof ? 0.5f : 1.0f, hSize, vSize2),
        glm::vec2(height2, terrainHeight), nextNormal, colorVec});
    vertices.append({glm::ivec2(point31_i.x, point31_i.y),
        glm::vec4(prevCurved ? 0.5f : 0.0f, withRoof ? 0.5f : 1.0f, hSize, vSize1),
        glm::vec2(height1, terrainHeight), prevNormal, colorVec});
    vertices.append({glm::ivec2(point31_i.x, point31_i.y),
        glm::vec4(prevCurved ? 0.5f : 0.0f, withRoof ? 0.5f : 0.0f, hSize, vSize1),
        glm::vec2(minHeight, baseTerrainHeight), prevNormal, colorVec});

    if (!passagePrimitives.isEmpty())
    {
        std::vector<std::vector<std::array<int32_t, 2>>> polygons;
        std::vector<std::array<int32_t, 2>> polygon;

        polygon.push_back({200, 0});
        polygon.push_back({200, -100});
        polygon.push_back({0, -100});
        polygon.push_back({0, 0});

        QMap<int, PassagePrimitive*> passages;
        for (auto passagePrimitive : passagePrimitives)
        {
            if (passagePrimitive->putStart)
            {
                const auto center = (passagePrimitive->gapStartingPoint.x + passagePrimitive->gapStartingPoint.y) / 2;
                passages.insert(center, passagePrimitive);
            }
            else if (passagePrimitive->putEnd)
            {
                const auto center = (passagePrimitive->gapEndingPoint.x + passagePrimitive->gapEndingPoint.y) / 2;
                passages.insert(center, passagePrimitive);
            }
        }
        int x = 10;
        int prevDistance = 0;
        for (auto passage : passages)
        {
            bool withGate = false;
            if (passage->putStart)
            {
                passage->putStart = false;

                if (passage->gapStartingPoint.x > prevDistance)
                {
                    prevDistance = passage->gapStartingPoint.y;

                    // Should match the side order (counter-clockwise)
                    vertices.append(passage->startBottomLeft);
                    vertices.append(passage->startTopLeft);
                    vertices.append(passage->startTopRight);
                    vertices.append(passage->startBottomRight);
                    withGate = true;
                }
            }
            else if (passage->putEnd)
            {
                passage->putEnd = false;

                if (passage->gapEndingPoint.x > prevDistance)
                {
                    prevDistance = passage->gapEndingPoint.y;

                    // Should match the side order (counter-clockwise)
                    vertices.append(passage->endBottomLeft);
                    vertices.append(passage->endTopLeft);
                    vertices.append(passage->endTopRight);
                    vertices.append(passage->endBottomRight);
                    withGate = true;
                }
            }

            if (withGate)
            {
                polygon.push_back({x, 0});
                polygon.push_back({x, -90});
                x += 10;
                polygon.push_back({x, -90});
                polygon.push_back({x, 0});
                x += 10;
            }
        }

        polygons.push_back(std::move(polygon));

        cutMeshForTile(
            mapbox::earcut<uint16_t>(polygons),
            vertices,
            indices,
            baseVertexOffset,
            minTile31,
            maxTile31);
    }
    else
    {
        cutMeshForTile(
            fullSideIndices,
            vertices,
            indices,
            baseVertexOffset,
            minTile31,
            maxTile31);
    }
}

uint32_t Map3DObjectsTiledProvider_P::getPolygonColor(const std::shared_ptr<const MapPrimitiviser::Primitive>& primitive) const
{
    uint32_t colorARGB = 0;
    primitive->evaluationResult.getIntegerValue(_environment->styleBuiltinValueDefs->id_OUTPUT_COLOR, colorARGB);
    return colorARGB;
}

inline float Map3DObjectsTiledProvider_P::getSkillionHeight(
    const PointI& p1, const PointI& p0, const glm::vec2& n, const float& f) const
{
    return f * glm::dot(n, glm::vec2(static_cast<float>(p1.x - p0.x), static_cast<float>(p1.y - p0.y)));
}
