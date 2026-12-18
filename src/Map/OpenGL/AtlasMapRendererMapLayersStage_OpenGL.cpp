#include "AtlasMapRendererMapLayersStage_OpenGL.h"

#include <cassert>
#include <algorithm>

#include "ignore_warnings_on_external_includes.h"
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include "restore_internal_warnings.h"

#include "ignore_warnings_on_external_includes.h"
#include <SkColor.h>
#include "restore_internal_warnings.h"

#include "AtlasMapRenderer_OpenGL.h"
#include "AtlasMapRenderer_Metrics.h"
#include "IMapTiledDataProvider.h"
#include "IRasterMapLayerProvider.h"
#include "IMapElevationDataProvider.h"
#include "QKeyValueIterator.h"
#include "Utilities.h"

// Size of wind particle in pixels (default is 5.0f)
const float OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::_particleSize = 5.0f;

// Minimum zoom level for constant speed of particles on screen (if less - speed is constant on map)
const OsmAnd::ZoomLevel OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::_particleConstantSpeedMinZoom = ZoomLevel6;

// Factor for speed of wind particles (default is 1.0f - for 1 hour per second on _particleConstantSpeedMinZoom)
const float OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::_particleSpeedFactor = 1.0f;

// Wind particles change cycle (default is 3600.0 that is 1 cycle per second for hourly periods)
const double OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::_particleCycleTime = 1800.0;

OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::AtlasMapRendererMapLayersStage_OpenGL(AtlasMapRenderer_OpenGL* renderer_)
    : AtlasMapRendererMapLayersStage(renderer_)
    , AtlasMapRendererStageHelper_OpenGL(this)
    , _maxNumberOfRasterMapLayersInBatch(0)
    , _supportedMaxNumberOfRasterMapLayersInBatch(0)
    , _numberOfProgramsToLink(0)
    , _rasterTileIndicesCount(-1)
{
}

OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::~AtlasMapRendererMapLayersStage_OpenGL() = default;

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::initialize()
{
    bool ok = true;
    ok = ok && initializeRasterLayers();
    _supportedMaxNumberOfRasterMapLayersInBatch = _maxNumberOfRasterMapLayersInBatch;
    _numberOfProgramsToLink = _maxNumberOfRasterMapLayersInBatch * (RenderingFeatures::All + 1);
    if (_rasterLayerTilePrograms.size() != _maxNumberOfRasterMapLayersInBatch)
        _rasterLayerTilePrograms.clear();
    return ok;
}

OsmAnd::MapRendererStage::StageResult OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::render(
    IMapRenderer_Metrics::Metric_renderFrame* metric_, ShadowMode shadowMode /* = ShadowMode::None */)
{
    const bool forShadowmap = shadowMode == ShadowMode::Build;
    const auto metric = dynamic_cast<AtlasMapRenderer_Metrics::Metric_renderFrame*>(metric_);

    if (_maxNumberOfRasterMapLayersInBatch < 1)
        return StageResult::Fail;

    // Initialize programs that support [1 ... _maxNumberOfRasterMapLayersInBatch] as number of layers
    if (_numberOfProgramsToLink > 0)
    {
        int leftToLink = _maxNumberOfRasterMapLayersInBatch * (RenderingFeatures::All + 1);
        for (auto layersInBatch = _maxNumberOfRasterMapLayersInBatch; layersInBatch >= 1; layersInBatch--)
        {
            auto& rasterLayerTilePrograms = _rasterLayerTilePrograms[layersInBatch];
            if (rasterLayerTilePrograms.isEmpty())
                rasterLayerTilePrograms.resize(RenderingFeatures::All + 1);
            bool success = true;
            for (int programFeatures = RenderingFeatures::All; programFeatures >= 0; programFeatures--)
            {
                leftToLink--;
                if (leftToLink >= _numberOfProgramsToLink)
                    continue;
                success = initializeRasterLayersProgram(
                    layersInBatch, static_cast<RenderingFeatures>(programFeatures), rasterLayerTilePrograms);
                if (success)
                {
                    _numberOfProgramsToLink = leftToLink;
                    return StageResult::Wait;
                }
                else
                {
                    for (int linked = RenderingFeatures::All; linked > programFeatures; linked--)
                    {
                        leftToLink++;
                        if (rasterLayerTilePrograms[linked].id.isValid())
                        {
                            glDeleteProgram(rasterLayerTilePrograms[linked].id);
                            GL_CHECK_RESULT;

                            rasterLayerTilePrograms[linked].id = 0;
                        }
                    }
                    break;
                }
            }
            if (!success)
            {
                _numberOfProgramsToLink = leftToLink - RenderingFeatures::All;
                _rasterLayerTilePrograms.remove(layersInBatch);
                _supportedMaxNumberOfRasterMapLayersInBatch--;
                return StageResult::Wait;
            }
        }
    }

    if (_numberOfProgramsToLink == 0)
    {
        _numberOfProgramsToLink--;
        if (_supportedMaxNumberOfRasterMapLayersInBatch != _maxNumberOfRasterMapLayersInBatch)
        {
            LogPrintf(LogSeverityLevel::Warning,
                "Seems like buggy driver. "
                "This device should be capable of rendering %d raster map layers in batch, but only %d compile",
                _maxNumberOfRasterMapLayersInBatch,
                _supportedMaxNumberOfRasterMapLayersInBatch);

            _maxNumberOfRasterMapLayersInBatch = _supportedMaxNumberOfRasterMapLayersInBatch;

            if (_maxNumberOfRasterMapLayersInBatch < 1)
            {
                LogPrintf(LogSeverityLevel::Error,
                    "Maximal number of raster map layers in a batch can't be 0");
                return StageResult::Fail;
            }
        }

        initializeRasterTile();
    }

    const auto& internalState = getInternalState();
    const auto gpuAPI = getGPUAPI();

    GL_PUSH_GROUP_MARKER(QLatin1String("mapLayers"));

    // First vector layer or first raster layers batch should be rendered without blending,
    // since blending is performed inside shader itself.
    bool blendingEnabled = false;
    glDisable(GL_BLEND);
    GL_CHECK_RESULT;

    // Initially, configure for premultiplied alpha channel type
    auto currentAlphaChannelType = AlphaChannelType::Premultiplied;
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    GL_CHECK_RESULT;

    // Calculate my location parameters
    PointF offsetInTileN;
    const auto tileId = Utilities::normalizeTileId(Utilities::getTileId(
        currentState.myLocation31, currentState.zoomLevel, &offsetInTileN), currentState.zoomLevel);
    double metersPerUnit;
    if (currentState.flatEarth)
    {
        const auto upperMetersPerUnit =
                Utilities::getMetersPerTileUnit(currentState.zoomLevel, tileId.y, AtlasMapRenderer::TileSize3D);
        const auto lowerMetersPerUnit =
                Utilities::getMetersPerTileUnit(currentState.zoomLevel, tileId.y + 1, AtlasMapRenderer::TileSize3D);
        metersPerUnit = glm::mix(upperMetersPerUnit, lowerMetersPerUnit, offsetInTileN.y);
    }
    else
        metersPerUnit = internalState.metersPerUnit;
    float myLocationHeight = 0.0;
    const auto myLocationHeightInMeters = renderer->getLocationHeightInMeters(currentState, currentState.myLocation31);
    if (myLocationHeightInMeters > -20000.0f)
    {
        float scaleFactor =
            currentState.elevationConfiguration.dataScaleFactor * currentState.elevationConfiguration.zScaleFactor;
        myLocationHeight = scaleFactor * myLocationHeightInMeters / metersPerUnit;
    }
    myLocationRadius = currentState.myLocationRadiusInMeters / metersPerUnit;
    const float cameraHeight = internalState.distanceFromCameraToGround;
    const float sizeScale = cameraHeight > myLocationHeight && !qFuzzyIsNull(cameraHeight)
        ? 1.0f - myLocationHeight / cameraHeight : 1.0f;
    headingRadius = currentState.myDirectionRadius * internalState.pixelInWorldProjectionScale * sizeScale;
    PointD angles;
    glm::dvec3 n;
    myLocation = currentState.flatEarth
        ? Utilities::planeWorldCoordinates(currentState.myLocation31,
            currentState.target31, currentState.zoomLevel, AtlasMapRenderer::TileSize3D, myLocationHeight)
        : Utilities::sphericalWorldCoordinates(currentState.myLocation31,
            internalState.mGlobeRotationPrecise, internalState.globeRadius, myLocationHeight, &angles, &n);
    const auto directionAngle = qDegreesToRadians(qIsNaN(currentState.myDirection)
        ? Utilities::normalizedAngleDegrees(currentState.azimuth + 180.0f) : currentState.myDirection);
    const auto directionVector = glm::dvec3(qSin(directionAngle), 0.0, -qCos(directionAngle));
    if (currentState.flatEarth)
        headingDirection = directionVector;
    else
        headingDirection = internalState.mGlobeRotation * Utilities::getModelRotationMatrix(angles) * directionVector;

    GLname lastUsedProgram;
    bool withElevation = true;
    QMap<ZoomLevel, QSet<TileId>> elevatedTiles;
    const auto frameTimeMs = forShadowmap ? 0 : QDateTime::currentMSecsSinceEpoch();
    auto tilesBegin = internalState.visibleTiles.cbegin();
    layers.clear();
    for (auto itTiles = internalState.visibleTiles.cend(); itTiles != tilesBegin; itTiles--)
    {
        const auto& tilesEntry = itTiles - 1;
        const auto zoomLevel = tilesEntry.key();
        const auto& visibleTilesSet = internalState.visibleTilesSet.constFind(zoomLevel);
        if (visibleTilesSet == internalState.visibleTilesSet.cend())
            continue;
        auto& elevatedTilesSet = elevatedTiles[zoomLevel];
        layers.append(batchLayersByTiles(
            tilesEntry.value(),
            visibleTilesSet.value(),
            zoomLevel,
            elevatedTilesSet,
            withElevation,
            forShadowmap));
        for (const auto& batchedLayersByTile : constOf(layers.last()))
        {
            // Any layer or layers batch after first one has to be rendered using blending,
            // since output color of new batch needs to be blended with destination color.
            if (!batchedLayersByTile->containsOriginLayer != blendingEnabled)
            {
                if (batchedLayersByTile->containsOriginLayer)
                {
                    glDisable(GL_BLEND);
                    GL_CHECK_RESULT;
                }
                else
                {
                    glEnable(GL_BLEND);
                    GL_CHECK_RESULT;
                }

                blendingEnabled = !batchedLayersByTile->containsOriginLayer;
            }

            // Depending on type of first (and all others) batched layer, batch is rendered differently
            if (batchedLayersByTile->layers.first()->type == BatchedLayerType::Raster)
            {
                renderRasterLayersBatch(
                    batchedLayersByTile,
                    currentAlphaChannelType,
                    lastUsedProgram,
                    elevatedTiles,
                    itTiles == internalState.visibleTiles.cend(),
                    withElevation,
                    blendingEnabled,
                    shadowMode,
                    zoomLevel,
                    frameTimeMs);
            }
        }

        // Deactivate program
        if (lastUsedProgram.isValid())
        {
            glUseProgram(0);
            GL_CHECK_RESULT;

            // Also un-use any possibly used VAO
            gpuAPI->unuseVAO();

            lastUsedProgram.reset();
        }
    }

    GL_POP_GROUP_MARKER;

    return StageResult::Success;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::release(bool gpuContextLost)
{
    bool ok = true;
    ok = ok && releaseRasterLayers(gpuContextLost);
    return ok;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::initializeRasterLayers()
{
    const auto gpuAPI = getGPUAPI();

    // Determine maximum number of raster layers in one batch...

    // ... by uniforms
    const auto vsUniformsPerLayer =
        1 /*txOffsetAndScale*/;
    const auto fsUniformsPerLayer =
        1 /*transitionPhase*/ +
        1 /*texOffsetAndScale*/ +
        1 /*texelSize*/ +
        1 /*isPremultipliedAlpha*/ +
        1 /*opacityFactor*/ +
        1 /*sampler*/;
    const auto vsOtherUniforms =
        4 /*param_vs_mPerspectiveProjectionView*/ +
        4 /*param_vs_mDirectSunlightProjection*/ +
        1 /*param_vs_resultScale*/ +
        3 /*param_vs_mGlobeRotation*/ +
        1 /*param_vs_targetInTilePosN*/ +
        1 /*param_vs_objectSizes*/ +
        (!gpuAPI->isSupported_textureLod
            ? 0
            : 1 /*param_vs_distanceFromCameraToTarget*/ +
              1 /*param_vs_cameraElevationAngleN*/ +
              1 /*param_vs_groundCameraPosition*/ +
              1 /*param_vs_scaleToRetainProjectedSize*/) +
        1 /*param_vs_tileCoords31*/ +
        1 /*param_vs_globeTileTL*/ +
        1 /*param_vs_globeTileTR*/ +
        1 /*param_vs_globeTileBL*/ +
        1 /*param_vs_globeTileBR*/ +
        1 /*param_vs_globeTileTLnv*/ +
        1 /*param_vs_globeTileTRnv*/ +
        1 /*param_vs_globeTileBLnv*/ +
        1 /*param_vs_globeTileBRnv*/ +
        1 /*param_vs_primaryGridTileTop*/ +
        1 /*param_vs_primaryGridTileBot*/ +
        1 /*param_vs_secondaryGridTileTop*/ +
        1 /*param_vs_secondaryGridTileBot*/ +
        1 /*param_vs_tileCoordsOffset*/ +
        1 /*param_vs_elevation_scale*/ +
        1 /*param_vs_displacementScale*/ +
        vsUniformsPerLayer /*param_vs_elevationLayer*/ +
        1 /*param_vs_elevationLayerTexelSize*/ +
        1 /*param_vs_elevationLayerDataPlace*/ +
        1 /*param_vs_primaryGridAxisX*/ +
        1 /*param_vs_primaryGridAxisY*/ +
        1 /*param_vs_primaryGridRefLonLat*/ +
        1 /*param_vs_primaryGridBounds*/ +
        1 /*param_vs_primaryGridConstants*/ +
        1 /*param_vs_primaryGridParams*/ +
        1 /*param_vs_primaryGridExtraParams*/ +
        1 /*param_vs_primaryGridHelmertTranslations*/ +
        1 /*param_vs_primaryGridHelmertRotations*/ +
        1 /*param_vs_secondaryGridAxisX*/ +
        1 /*param_vs_secondaryGridAxisY*/ +
        1 /*param_vs_secondaryGridRefLonLat*/ +
        1 /*param_vs_secondaryGridBounds*/ +
        1 /*param_vs_secondaryGridConstants*/ +
        1 /*param_vs_secondaryGridParams*/ +
        1 /*param_vs_secondaryGridExtraParams*/ +
        1 /*param_vs_secondaryGridHelmertTranslations*/ +
        1 /*param_vs_secondaryGridHelmertRotations*/;
    const auto fsOtherUniforms =
        1 /*param_fs_lastBatch*/ +
        1 /*param_fs_blendingEnabled*/ + 
        1 /*param_fs_backgroundColor*/ +
        1 /*param_fs_myLocationColor*/ +
        1 /*param_fs_myLocation*/ +
        1 /*param_fs_myDirection*/ +
        1 /*param_fs_windParticleGrid*/ +
        1 /*param_fs_hillshade*/ +
        1 /*param_fs_elevation_scale*/ +
        1 /*param_fs_gridParameters*/ +
        1 /*param_fs_primaryGridColor*/ +
        1 /*param_fs_secondaryGridColor*/ +
        1 /*param_fs_worldCameraPosition*/ +
        1 /*param_fs_mistConfiguration*/ +
        1 /*param_fs_mistColor*/ +
        1 /*param_fs_shadowmap*/ +
        1 /*param_fs_shadowmapParameters*/ +
        1 /*param_fs_showShadows*/;
    const auto maxBatchSizeByUniforms =
        (gpuAPI->maxVertexUniformVectors - vsOtherUniforms - fsOtherUniforms) /
        (vsUniformsPerLayer + fsUniformsPerLayer);

    // ... by varying floats
    const auto varyingFloatsPerLayer =
        2 /*v2f_texCoordsPerLayer_%rasterLayerIndex%*/;
    const auto otherVaryingFloats =
        1 /*v2f_metersPerUnit*/ +
        4 /*v2f_shadowPosition*/ +
        (gpuAPI->isSupported_textureLod ? 1 : 0) /*v2f_mipmapLOD*/ +
        (setupOptions.elevationVisualizationEnabled
            ? 12 : 0) /*v2f_hsTL + v2f_hsTR + v2f_hsBL + v2f_hsBR + v2f_hsCoordsDir + v2f_hsCoords*/ +
        4 /*v2f_primaryLocation*/ +
        4 /*v2f_secondaryLocation*/ +
        3 /*v2f_position*/ +
        3 /*v2f_normal*/;
    const auto maxBatchSizeByVaryingFloats =
        (gpuAPI->maxVaryingFloats - otherVaryingFloats) / varyingFloatsPerLayer;

    // ... by varying vectors
    const auto varyingVectorsPerLayer =
        1 /*v2f_texCoordsPerLayer_%rasterLayerIndex%*/;
    const auto otherVaryingVectors =
        1 /*v2f_metersPerUnit*/ +
        1 /*v2f_shadowPosition*/ +
        (gpuAPI->isSupported_textureLod ? 1 : 0) /*v2f_mipmapLOD*/ +
        (setupOptions.elevationVisualizationEnabled
            ? 6 : 0) /*v2f_hsTL + v2f_hsTR + v2f_hsBL + v2f_hsBR + v2f_hsCoordsDir + v2f_hsCoords*/ +
        1 /*v2f_primaryLocation*/ +
        1 /*v2f_secondaryLocation*/ +
        1 /*v2f_position*/ +
        1 /*v2f_normal*/;
    const auto maxBatchSizeByVaryingVectors =
        (gpuAPI->maxVaryingVectors - otherVaryingVectors) / varyingVectorsPerLayer;

    // ... by texture units
    const auto maxBatchSizeByTextureUnits = std::min({
        gpuAPI->maxTextureUnitsCombined - 2,
        gpuAPI->maxTextureUnitsInFragmentShader - 1
    });

    // Get minimal and limit further with override if set
    const auto previousMaxNumberOfRasterMapLayersInBatch = _maxNumberOfRasterMapLayersInBatch;
    _maxNumberOfRasterMapLayersInBatch = std::min({
        maxBatchSizeByUniforms,
        maxBatchSizeByVaryingFloats,
        maxBatchSizeByVaryingVectors,
        maxBatchSizeByTextureUnits
    });
    if (setupOptions.maxNumberOfRasterMapLayersInBatch != 0 &&
        _maxNumberOfRasterMapLayersInBatch > setupOptions.maxNumberOfRasterMapLayersInBatch)
    {
        _maxNumberOfRasterMapLayersInBatch = setupOptions.maxNumberOfRasterMapLayersInBatch;
    }
    LogPrintf(LogSeverityLevel::Info,
        "Maximal number of raster map layers in a batch is %d (%d by uniforms, %d by varying floats, %d by varying vectors, %d by texture units)",
        _maxNumberOfRasterMapLayersInBatch,
        maxBatchSizeByUniforms,
        maxBatchSizeByVaryingFloats,
        maxBatchSizeByVaryingVectors,
        maxBatchSizeByTextureUnits
    );

    return true;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::initializeRasterLayersProgram(
    const unsigned int numberOfLayersInBatch,
    const RenderingFeatures programFeatures,
    QVector<RasterLayerTileProgram>& outRasterLayerTilePrograms)
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glDeleteShader);
    GL_CHECK_PRESENT(glDeleteProgram);

    auto variableLocations = QList< std::tuple<GlslVariableType, QString, GLint> >({
        { GlslVariableType::In, QStringLiteral("in_vs_vertexPosition"), 0 },
        { GlslVariableType::In, QStringLiteral("in_vs_vertexTexCoords"), 1 },
    });
    QHash< QString, GPUAPI_OpenGL::GlslProgramVariable > variablesMap;
    auto& outRasterLayerTileProgram = outRasterLayerTilePrograms[programFeatures];
    outRasterLayerTileProgram.id = 0;
    if (!outRasterLayerTileProgram.binaryCache.isEmpty())
    {
        outRasterLayerTileProgram.id = getGPUAPI()->linkProgram(0, nullptr, variableLocations,
            outRasterLayerTileProgram.binaryCache, outRasterLayerTileProgram.cacheFormat, true, &variablesMap);
    }
    if (!outRasterLayerTileProgram.id.isValid())
    {
        auto vertexShader = unindentShader(QStringLiteral(R"GLSL(
            INPUT vec2 in_vs_vertexPosition;
            INPUT vec2 in_vs_vertexTexCoords;
            %UnrolledPerRasterLayerTexCoordsDeclarationCode%
            PARAM_OUTPUT highp float v2f_metersPerUnit;
            PARAM_OUTPUT highp float v2f_colorIntensity;
            #if TEXTURE_LOD_SUPPORTED
            PARAM_OUTPUT float v2f_mipmapLOD;
            #endif // TEXTURE_LOD_SUPPORTED
            %HillshadeInVertexShader_1%
            %GridsInVertexShader_1%
            PARAM_OUTPUT highp vec3 v2f_position;
            PARAM_OUTPUT highp vec3 v2f_normal;

            uniform mat4 param_vs_mPerspectiveProjectionView;
            uniform vec4 param_vs_resultScale;
            uniform mat3 param_vs_mGlobeRotation;
            uniform vec2 param_vs_targetInTilePosN;
            uniform vec3 param_vs_objectSizes;
            #if TEXTURE_LOD_SUPPORTED
            uniform float param_vs_distanceFromCameraToTarget;
            uniform float param_vs_cameraElevationAngleN;
            uniform vec2 param_vs_groundCameraPosition;
            uniform float param_vs_scaleToRetainProjectedSize;
            #endif // TEXTURE_LOD_SUPPORTED
            uniform highp vec4 param_vs_elevationLayerTexelSize;
            %GridsInVertexShader_2%
            uniform ivec4 param_vs_tileCoords31;
            uniform vec3 param_vs_globeTileTL;
            uniform vec3 param_vs_globeTileTR;
            uniform vec3 param_vs_globeTileBL;
            uniform vec3 param_vs_globeTileBR;
            uniform vec3 param_vs_globeTileTLnv;
            uniform vec3 param_vs_globeTileTRnv;
            uniform vec3 param_vs_globeTileBLnv;
            uniform vec3 param_vs_globeTileBRnv;
            uniform vec2 param_vs_tileCoordsOffset;
            uniform vec4 param_vs_elevation_scale;
            uniform float param_vs_displacementScale;

            struct VsRasterLayerTile
            {
                highp vec4 txOffsetAndScale;
            };
            %UnrolledPerRasterLayerParamsDeclarationCode%
            uniform VsRasterLayerTile param_vs_elevationLayer;
            %ElevationVertexShader%
            %ShadowVertexShader%
            float averageHeight(in mat4 h, in int x, in int y)
            {
                int l = max(x - 1, 0);
                int r = x + 1;
                int u = max(y - 1, 0);
                int d = y + 1;
                float e = h[x][y];
                e += (h[l][y] + h[r][y] + h[x][u] + h[x][d]) / 2.0 + (h[l][u] + h[r][u] + h[l][d] + h[r][d]) / 4.0;
                return e / 4.0;
            }

            void calculateTextureCoordinates(in VsRasterLayerTile tileLayer, out vec2 outTexCoords)
            {
                vec2 texCoords = in_vs_vertexTexCoords;
                texCoords = texCoords * tileLayer.txOffsetAndScale.zw + tileLayer.txOffsetAndScale.xy;
                outTexCoords = texCoords;
            }

            vec2 toEllipsoid(in vec2 lonlat, in vec2 semiMajorAxisInvFlat, in vec4 t, in vec4 r)
            {
                vec2 res = lonlat;
                if (t.w > 1.0)
                {
                    vec2 sncslat = vec2(sin(lonlat.y), cos(lonlat.y));
                    float wgse2 = 0.006694379990141316461;
                    float wgsn = 6378.137 / sqrt(1.0 - wgse2 * sncslat.x * sncslat.x);
                    vec3 w = vec3(sncslat.y * cos(lonlat.x), sncslat.y * sin(lonlat.x), (1.0 - wgse2) * sncslat.x) * wgsn;
                    vec3 tgt = vec3(dot(w, vec3(1.0, -r.z, r.y)), dot(w, vec3(r.z, 1.0, -r.x)), dot(w, vec3(-r.y, r.x, 1.0)));
                    tgt *= r.w;
                    tgt += t.xyz;
                    float f = 1.0 / semiMajorAxisInvFlat.y;
                    float s_min_a = semiMajorAxisInvFlat.x * (1.0 - f);
                    float e2 = f * (2.0 - f);
                    float ep2 = e2 / (1.0 - e2);
                    float p = length(tgt.xy);
                    vec2 v = normalize(vec2(tgt.z * semiMajorAxisInvFlat.x, p * s_min_a));
                    v *= v * v;
                    res = vec2(atan(tgt.y, tgt.x), atan(tgt.z + ep2 * s_min_a * v.x, p - e2 * semiMajorAxisInvFlat.x * v.y));
                }
                return res;
            }

            vec2 getCrdTM(in vec2 lonlat, in float refLon, in vec4 semiMAxisIFlatFalEaN, in vec4 a, in vec4 e)
            {
                float sinLat = sin(lonlat.y);
                float t = e.x * sinLat;
                t = 0.5 * log((1.0 + sinLat) / (1.0 - sinLat)) - e.x * 0.5 * log((1.0 + t) / (1.0 - t));
                t = (exp(t) - exp(-t)) / 2.0;
                float xi = lonlat.x - refLon;
                float eta = sin(xi) / sqrt(1.0 + t * t);
                eta = 0.5 * log((1.0 + eta) / (1.0 - eta));
                xi = atan(t / cos(xi));
                float xi2 = 2.0 * xi;
                float eta2 = 2.0 * eta;
                vec3 sinXi = vec3(sin(xi2));
                vec3 cosXi = vec3(cos(xi2));
                sinXi.y = 2.0 * sinXi.x * cosXi.x;
                cosXi.y = 2.0 * cosXi.x * cosXi.x - 1.0;
                sinXi.z = sinXi.y * cosXi.x + cosXi.y * sinXi.x;
                cosXi.z = cosXi.y * cosXi.x - sinXi.y * sinXi.x;
                vec3 sinhEta = vec3((exp(eta2) - exp(-eta2)) / 2.0);
                vec3 coshEta = vec3(sqrt(1.0 + sinhEta * sinhEta));
                sinhEta.y = 2.0 * sinhEta.x * coshEta.x;
                coshEta.y = 2.0 * coshEta.x * coshEta.x - 1.0;
                sinhEta.z = sinhEta.y * coshEta.x + coshEta.y * sinhEta.x;
                coshEta.z = coshEta.y * coshEta.x + sinhEta.y * sinhEta.x;
                vec2 res = vec2(eta + dot(a.xyz, cosXi * sinhEta), xi + dot(a.xyz, sinXi * coshEta));
                res *= a.w * 0.01;
                res += semiMAxisIFlatFalEaN.zw;
                return res;
            }

            vec2 getCrdOS(in vec2 lonlat, in float refLon, in vec4 semiMAxisIFlatFalEaN, in vec4 a, in vec4 e)
            {
                float sinLat = sin(lonlat.y);
                float t = e.x * sinLat;
                t = e.z * pow((1.0 + sinLat) / (1.0 - sinLat) * pow((1.0 - t) / (1.0 + t), e.x), e.y);
                vec2 sincosChi = vec2((t - 1.0) / (t + 1.0));
                sincosChi.y = sqrt(1.0 - sincosChi.x * sincosChi.x);
                float b = e.y * (lonlat.x - refLon);
                vec2 sincosD = vec2(sin(b), cos(b));
                b = 1.0 + dot(sincosChi, a.xy * vec2(1.0, sincosD.y));
                vec2 res = vec2(sincosChi.y * sincosD.x, sincosChi.x * a.y - sincosChi.y * a.x * sincosD.y);
                res *= a.z / b * 0.01;
                res += semiMAxisIFlatFalEaN.zw;
                return res;
            }

            vec2 getCrdHOMV2(in vec2 lonlat, in vec4 semiMAxisIFlatFalEaN, in vec4 a, in vec4 e)
            {
                float sinLat = sin(lonlat.y);
                float eSinLat = e.x * sinLat;
                float cosLat = sqrt(1.0 - sinLat * sinLat);
                float t = pow((cosLat / (1.0 + sinLat)) * pow((1.0 + eSinLat) / (1.0 - eSinLat), e.x * 0.5), e.y);
                vec2 q = vec2(e.z / t, t / e.z);
                float s = 0.5 * (q.x - q.y);
                float d = e.y * (lonlat.x - e.w);
                vec2 sc = vec2(sin(d), cos(d));
                float u = max(min((-sc.x * a.y + s * a.x) / (0.5 * (q.x + q.y)), 0.9999999999), -0.9999999999);
                vec2 raw = vec2(0.5 * log((1.0 - u) / (1.0 + u)), atan(s * a.y + sc.x * a.x, sc.y));
                vec2 res = vec2(raw.y * a.z + raw.x * a.w, raw.y * a.w - raw.x * a.z);
                res *= 0.01;
                res += semiMAxisIFlatFalEaN.zw;
                return res;
            }
        )GLSL"));

        vertexShader.append(unindentShader(QStringLiteral(R"GLSL(
            void main()
            {
                const float M_PI = 3.1415926535897932384626433832795;
                const float M_PI_2 = M_PI / 2.0;
                const float M_2PI = 2.0 * M_PI;

                // Calculate vertex coordinates in the 31-bit tile space.
                int tilePiece = param_vs_tileCoords31.z;
                ivec2 vertexIndex = ivec2(in_vs_vertexPosition * %HeixelsPerTileSide%.0 + 0.5);
                ivec2 loc31 = vertexIndex * tilePiece;
                bool overX = loc31.x - 1 + param_vs_tileCoords31.x == 2147483647;
                bool overY = loc31.y - 1 + param_vs_tileCoords31.y == 2147483647;
                loc31.x = overX ? 0 : loc31.x + param_vs_tileCoords31.x;
                loc31.y = overY ? 0 : loc31.y + param_vs_tileCoords31.y;
                vec2 angles = (vec2(loc31) / 65536.0 / 32768.0 - 0.5) * M_2PI;
                angles.y = M_PI_2 - atan(exp(angles.y)) * 2.0;

                // Keep Mercator coordinates for grid projections.
                vec2 mercMeters = vec2(overX ? 2147483647 : loc31.x, overY ? 2147483647 : loc31.y) / 65536.0 / 32768.0 - 0.5;

                // Calculate the vertex on the globe.
                angles.y = overY ? -M_PI_2 : (loc31.y == 0 ? M_PI_2 : angles.y);
                float csy = cos(angles.y);
                vec3 nv = param_vs_mGlobeRotation * vec3(csy * sin(angles.x), csy * cos(angles.x), -sin(angles.y));
                vec3 cv = vec3(nv.x, nv.y - param_vs_objectSizes.y, nv.z);

                // Scale and shift the vertex on the plane.
                vec2 pv = in_vs_vertexPosition;
                pv = (pv + param_vs_tileCoordsOffset - param_vs_targetInTilePosN) * param_vs_objectSizes.x;
                cv = param_vs_objectSizes.z < 0.0 ? vec3(pv.x, 0.0, pv.y) : cv;
                nv = param_vs_objectSizes.z < 0.0 ? vec3(0.0, 1.0, 0.0) : normalize(nv);

                // Interpolate the vertex and normal within the tile.
                vec3 topVertex = mix(param_vs_globeTileTL, param_vs_globeTileTR, in_vs_vertexPosition.x);
                vec3 bottomVertex = mix(param_vs_globeTileBL, param_vs_globeTileBR, in_vs_vertexPosition.x);
                vec3 midVertex = mix(topVertex, bottomVertex, in_vs_vertexPosition.y);
                vec3 topN = normalize(mix(param_vs_globeTileTLnv, param_vs_globeTileTRnv, in_vs_vertexPosition.x));
                vec3 bottomN = normalize(mix(param_vs_globeTileBLnv, param_vs_globeTileBRnv, in_vs_vertexPosition.x));
                vec3 midN = normalize(mix(topN, bottomN, in_vs_vertexPosition.y));
                midVertex += midN * extraUpToSphere(param_vs_objectSizes.x, in_vs_vertexPosition,
                    param_vs_globeTileTLnv, param_vs_globeTileTRnv, param_vs_globeTileBLnv, param_vs_globeTileBRnv);
                midVertex = overY || loc31.y == 0 ? cv : midVertex;
                midN = overY || loc31.y == 0 ? nv : midN;
                vec4 v = vec4(param_vs_objectSizes.z != 0.0 ? cv : midVertex, 1.0);
                vec3 baseNormal = param_vs_objectSizes.z != 0.0 ? nv : midN;
                v2f_normal = baseNormal;

                // Both stages need meters per unit.
                v2f_metersPerUnit = mix(param_vs_elevation_scale.x, param_vs_elevation_scale.y, in_vs_vertexTexCoords.t);

                // Disable color fading by default.
                v2f_colorIntensity = 1.0;
            %UnrolledPerRasterLayerTexCoordsProcessingCode%
            %HillshadeInVertexShader_2%
                if (abs(param_vs_elevation_scale.w) > 0.0)
                {
                    // [0][0] - TL (0); [1][0] - T (1); [2][0] - TR (2)
                    // [0][1] -  L (3); [1][1] - O (4); [2][1] -  R (5)
                    // [0][2] - BL (6); [1][2] - B (7); [2][2] - BR (8)
                    mat4 height = mat4(0.0);
                    vec2 elevationTexCoordsO;
                    calculateTextureCoordinates(
                        param_vs_elevationLayer,
                        elevationTexCoordsO);
                    height[1][1] = interpolatedHeight(elevationTexCoordsO);

                    vec2 elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords.t -= param_vs_elevationLayerTexelSize.y;
                    height[1][0] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords.s -= param_vs_elevationLayerTexelSize.x;
                    height[0][1] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords.t += param_vs_elevationLayerTexelSize.y;
                    height[1][2] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords.t += param_vs_elevationLayerTexelSize.y;
                    height[1][3] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords.s += param_vs_elevationLayerTexelSize.x;
                    height[2][1] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords.s += param_vs_elevationLayerTexelSize.x;
                    height[3][1] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords -= param_vs_elevationLayerTexelSize.xy;
                    height[0][0] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords.s += param_vs_elevationLayerTexelSize.x;
                    elevationTexCoords.t -= param_vs_elevationLayerTexelSize.y;
                    height[2][0] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords.s += param_vs_elevationLayerTexelSize.x;
                    height[3][0] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords.s -= param_vs_elevationLayerTexelSize.x;
                    elevationTexCoords.t += param_vs_elevationLayerTexelSize.y;
                    height[0][2] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords.t += param_vs_elevationLayerTexelSize.y;
                    height[0][3] = interpolatedHeight(elevationTexCoords);

                    elevationTexCoords = elevationTexCoordsO;
                    elevationTexCoords += param_vs_elevationLayerTexelSize.xy;
                    height[2][2] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords += param_vs_elevationLayerTexelSize.xy;
                    height[3][3] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords.s -= param_vs_elevationLayerTexelSize.x;
                    height[2][3] = interpolatedHeight(elevationTexCoords);
                    elevationTexCoords.s += param_vs_elevationLayerTexelSize.x;
                    elevationTexCoords.t -= param_vs_elevationLayerTexelSize.y;
                    height[3][2] = interpolatedHeight(elevationTexCoords);

                    float elevationScale = param_vs_elevation_scale.w * param_vs_elevation_scale.z;
                    height *= elevationScale;

                    vec2 hsTL;
                    vec2 hsTR;
                    vec2 hsBL;
                    vec2 hsBR;

                    hsTL.x = height[0][0] + height[0][1] + height[0][1] + height[0][2];
                    hsTL.x -= height[2][0] + height[2][1] + height[2][1] + height[2][2];
                    hsTL.y = height[0][2] + height[1][2] + height[1][2] + height[2][2];
                    hsTL.y -= height[0][0] + height[1][0] + height[1][0] + height[2][0];
                    hsTR.x = height[1][0] + height[1][1] + height[1][1] + height[1][2];
                    hsTR.x -= height[3][0] + height[3][1] + height[3][1] + height[3][2];
                    hsTR.y = height[1][2] + height[2][2] + height[2][2] + height[3][2];
                    hsTR.y -= height[1][0] + height[2][0] + height[2][0] + height[3][0];
                    hsBL.x = height[0][1] + height[0][2] + height[0][2] + height[0][3];
                    hsBL.x -= height[2][1] + height[2][2] + height[2][2] + height[2][3];
                    hsBL.y = height[0][3] + height[1][3] + height[1][3] + height[2][3];
                    hsBL.y -= height[0][1] + height[1][1] + height[1][1] + height[2][1];
                    hsBR.x = height[1][1] + height[1][2] + height[1][2] + height[1][3];
                    hsBR.x -= height[3][1] + height[3][2] + height[3][2] + height[3][3];
                    hsBR.y = height[1][3] + height[2][3] + height[2][3] + height[3][3];
                    hsBR.y -= height[1][1] + height[2][1] + height[2][1] + height[3][1];

                    float nextHeixel = in_vs_vertexTexCoords.t + 1.0 / %HeixelsPerTileSide%.0;
                    float hf = 16.0 * param_vs_objectSizes.x / %HeixelsPerTileSide%.0;
                    float td = hf * v2f_metersPerUnit;
                    float bd = hf * mix(param_vs_elevation_scale.x, param_vs_elevation_scale.y, nextHeixel);

                    vec3 east = param_vs_objectSizes.z < 0.0 ? vec3(1.0, 0.0, 0.0)
                        : normalize(param_vs_mGlobeRotation * vec3(cos(angles.x), -sin(angles.x), 0.0));
                    if (param_vs_objectSizes.z > 0.0)
                    {
                        vec3 e = cross(topN, bottomN);
                        if (length(e) > 0.0)
                            east = normalize(e);
                    }
                    east = normalize(east - dot(east, baseNormal) * baseNormal);
                    vec3 south = normalize(cross(east, baseNormal));
                    v2f_normal = normalize(baseNormal + (east * hsTL.x - south * hsTL.y) * (2.0 / td));
            %HillshadeInVertexShader_3%
                    float elev = height[1][1] / v2f_metersPerUnit;
                    bool noElev = false;
                    noElev = noElev || vertexIndex.y == 0 && (param_vs_tileCoords31.w & 3) == 2;
                    noElev = noElev || vertexIndex.x == 0 && (param_vs_tileCoords31.w & 12) == 8;
                    noElev = noElev || vertexIndex.y == %HeixelsPerTileSide% && (param_vs_tileCoords31.w & 48) == 32;
                    noElev = noElev || vertexIndex.x == %HeixelsPerTileSide% && (param_vs_tileCoords31.w & 192) == 128;
                    bool bitLower = false;
                    bitLower = bitLower || vertexIndex.y == 0 && (param_vs_tileCoords31.w & 3) == 3;
                    bitLower = bitLower || vertexIndex.x == 0 && (param_vs_tileCoords31.w & 12) == 12;
                    bitLower = bitLower || vertexIndex.y == %HeixelsPerTileSide% && (param_vs_tileCoords31.w & 48) == 48;
                    bitLower = bitLower || vertexIndex.x == %HeixelsPerTileSide% && (param_vs_tileCoords31.w & 192) == 192;
                    bool avgHorElev = vertexIndex.y == 0 && (param_vs_tileCoords31.w & 3) == 1;
                    bool avgVerElev = vertexIndex.x == 0 && (param_vs_tileCoords31.w & 12) == 4;
                    avgHorElev = avgHorElev || vertexIndex.y == %HeixelsPerTileSide% && (param_vs_tileCoords31.w & 48) == 16;
                    avgVerElev = avgVerElev || vertexIndex.x == %HeixelsPerTileSide% && (param_vs_tileCoords31.w & 192) == 64;
                    bool avgMidElev = avgHorElev && (vertexIndex.x & 1) == 0 || avgVerElev && (vertexIndex.y & 1) == 0;
                    elev = avgMidElev ? averageHeight(height, 1, 1) / v2f_metersPerUnit : elev;
                    elev = avgHorElev && (vertexIndex.x & 1) > 0 ? (averageHeight(height, 0, 1)
                        + averageHeight(height, 2, 1)) / 2.0 / v2f_metersPerUnit : elev;
                    elev = avgVerElev && (vertexIndex.y & 1) > 0 ? (averageHeight(height, 1, 0)
                        + averageHeight(height, 1, 2)) / 2.0 / v2f_metersPerUnit : elev;
                    v2f_colorIntensity = noElev ? 0.0 : 1.0;
                    v.xyz += param_vs_displacementScale * (noElev ? 0.0 : (bitLower ? elev - 0.25 : elev)) * baseNormal;
                }

            #if TEXTURE_LOD_SUPPORTED
                // Calculate the mipmap level.
                vec2 groundVertex = v.xz;
                vec2 groundCameraToVertex = groundVertex - param_vs_groundCameraPosition;
                float mipmapK = log(1.0 + 10.0 * log2(1.0 + param_vs_cameraElevationAngleN));
                float mipmapBaseLevelEndDistance = mipmapK * param_vs_distanceFromCameraToTarget;
                v2f_mipmapLOD = 1.0 + (length(groundCameraToVertex) - mipmapBaseLevelEndDistance)
                    / (param_vs_scaleToRetainProjectedSize * param_vs_objectSizes.x);
            #endif // TEXTURE_LOD_SUPPORTED
            %GridsInVertexShader_3%
                v2f_position = v.xyz;
                setShadowPosition(v);
                v = param_vs_mPerspectiveProjectionView * v;
                gl_Position = v * param_vs_resultScale;
            }
        )GLSL")));

        static const QString hillshadeInVertexShader_1 = unindentShader(QStringLiteral(R"GLSL(
            PARAM_FLAT_OUTPUT highp vec2 v2f_hsTL;
            PARAM_FLAT_OUTPUT highp vec2 v2f_hsTR;
            PARAM_FLAT_OUTPUT highp vec2 v2f_hsBL;
            PARAM_FLAT_OUTPUT highp vec2 v2f_hsBR;
            PARAM_FLAT_OUTPUT highp vec2 v2f_hsCoordsDir;
            PARAM_OUTPUT highp vec2 v2f_hsCoords;
        )GLSL"));

        static const QString hillshadeInVertexShader_2 = unindentShader(QStringLiteral(R"GLSL(
                v2f_hsTL = vec2(0.0);
                v2f_hsTR = vec2(0.0);
                v2f_hsBL = vec2(0.0);
                v2f_hsBR = vec2(0.0);
                v2f_hsCoordsDir = vec2(0.0);
                v2f_hsCoords = vec2(0.0);
        )GLSL"));

        static const QString hillshadeInVertexShader_3 = unindentShader(QStringLiteral(R"GLSL(
                    v2f_hsTL = atan(hsTL / td);
                    v2f_hsTR = atan(hsTR / td);
                    v2f_hsBL = atan(hsBL / bd);
                    v2f_hsBR = atan(hsBR / bd);

                    ivec2 bitIndex = ivec2(vertexIndex.x & 1, vertexIndex.y & 1);
                    v2f_hsCoordsDir.x = bitIndex.x > 0 ? -1.0 : 1.0;
                    v2f_hsCoordsDir.y = bitIndex.y > 0 ? -1.0 : 1.0;
                    v2f_hsCoords = vec2(bitIndex);
        )GLSL"));

        static const QString gridsInVertexShader_1 = unindentShader(QStringLiteral(R"GLSL(
            PARAM_OUTPUT highp vec4 v2f_primaryLocation;
            PARAM_OUTPUT highp vec4 v2f_secondaryLocation;
        )GLSL"));

        static const QString gridsInVertexShader_2 = unindentShader(QStringLiteral(R"GLSL(
            uniform vec4 param_vs_primaryGridAxisX;
            uniform vec4 param_vs_primaryGridAxisY;
            uniform vec4 param_vs_primaryGridRefLonLat;
            uniform vec4 param_vs_primaryGridBounds;
            uniform vec4 param_vs_primaryGridConstants;
            uniform vec4 param_vs_primaryGridParams;
            uniform vec4 param_vs_primaryGridExtraParams;
            uniform vec4 param_vs_primaryGridHelmertTranslations;
            uniform vec4 param_vs_primaryGridHelmertRotations;
            uniform vec4 param_vs_secondaryGridAxisX;
            uniform vec4 param_vs_secondaryGridAxisY;
            uniform vec4 param_vs_secondaryGridRefLonLat;
            uniform vec4 param_vs_secondaryGridBounds;
            uniform vec4 param_vs_secondaryGridConstants;
            uniform vec4 param_vs_secondaryGridParams;
            uniform vec4 param_vs_secondaryGridExtraParams;
            uniform vec4 param_vs_secondaryGridHelmertTranslations;
            uniform vec4 param_vs_secondaryGridHelmertRotations;
            uniform vec4 param_vs_primaryGridTileTop;
            uniform vec4 param_vs_primaryGridTileBot;
            uniform vec4 param_vs_secondaryGridTileTop;
            uniform vec4 param_vs_secondaryGridTileBot;
        )GLSL"));

        static const QString gridsInVertexShader_3 = unindentShader(QStringLiteral(R"GLSL(
                // Calculate the location in the selected grid projection.
                vec2 lonlat = mercMeters * M_2PI;
                lonlat.y = M_PI_2 - atan(exp(lonlat.y)) * 2.0;
                mercMeters.y = -mercMeters.y;
                mercMeters *= M_2PI * 63.78137;
                vec4 primary;
                vec4 secondary;
                vec2 zUTM = lonlat * 180.0 / M_PI;
                zUTM = zUTM / vec2(6.0, 8.0) + vec2(31.0, 13.0);
                float refLonUTM = (floor(zUTM.x) - 31.0) * 6.0 + 3.0;
                float s = zUTM.x < 32.5 ? 31.0 : (zUTM.x < 34.5 ? 33.0 : (zUTM.x < 36.5 ? 35.0 : 37.0));
                if (zUTM.y >= 23.5 || zUTM.y < 3.0)
                    zUTM.y = (zUTM.y - 4.0) * 2.0;
                else if (zUTM.y >= 22.0 && zUTM.x >= 31.0 && zUTM.x < 38.0)
                {
                    zUTM.y = (zUTM.y - 22.0) / 1.5 + 22.0;
                    zUTM.x = s + (zUTM.x - (zUTM.x < 32.5 ? s : s - 0.5)) / (zUTM.x >= 32.5 && zUTM.x < 36.5 ? 2.0 : 1.5);
                    refLonUTM = zUTM.x >= 37.0 ? 39.0 : (zUTM.x >= 35.0 ? 27.0 : (zUTM.x >= 33.0 ? 15.0 : 3.0));
                }
                else if (zUTM.y >= 20.0 && zUTM.y < 21.0 && zUTM.x >= 31.0 && zUTM.x < 33.0)
                {
                    zUTM.x = zUTM.x < 31.5 ? 31.0 + (zUTM.x - 31.0) / 0.5 : 32.0 + (zUTM.x - 31.5) / 1.5;
                    refLonUTM = zUTM.x >= 32.0 ? 9.0 : 3.0;
                }
                zUTM.y = zUTM.x < 31.0 || zUTM.x >= 38.0 || (zUTM.y >= 3.0 && zUTM.y < 20.0) ? 0.0 : zUTM.y;
                zUTM.y = zUTM.y >= 21.0 && zUTM.y < 22.0 ? 0.0 : zUTM.y;
                zUTM.y = zUTM.y >= 20.0 && zUTM.y < 21.0 && zUTM.x >= 33.0 ? 0.0 : zUTM.y;
                zUTM -= vec2(param_vs_tileCoords31.w >> 12 & 63, param_vs_tileCoords31.w >> 18);
                bool isOut = zUTM.x < 0.0 || zUTM.x >= 1.0 || zUTM.y < 0.0 || zUTM.y >= 1.0;
                zUTM.x = isOut ? (zUTM.x < 0.5 ? -1e38 : 1e38) : 0.0;
                zUTM.y = isOut ? (zUTM.y < 0.5 ? -1e38 : 1e38) : 0.0;
                refLonUTM *= M_PI / 180.0;
                vec2 pCut;
                isOut = lonlat.x < param_vs_primaryGridBounds.x || lonlat.x > param_vs_primaryGridBounds.y;
                isOut = isOut || lonlat.y < param_vs_primaryGridBounds.z || lonlat.y > param_vs_primaryGridBounds.w;
                pCut.x = lonlat.x < (param_vs_primaryGridBounds.x + param_vs_primaryGridBounds.y) / 2.0 ? -1e38 : 1e38;
                pCut.y = lonlat.y < (param_vs_primaryGridBounds.z + param_vs_primaryGridBounds.w) / 2.0 ? -1e38 : 1e38;
                pCut = param_vs_primaryGridRefLonLat.w > 0.0 ? zUTM : (isOut ? pCut : vec2(0.0));
                vec2 coords = toEllipsoid(lonlat, param_vs_primaryGridConstants.xy,
                    param_vs_primaryGridHelmertTranslations, param_vs_primaryGridHelmertRotations);
                vec2 crd;
                if (param_vs_primaryGridHelmertTranslations.w > 3.0)
                {
                    crd = getCrdHOMV2(coords, param_vs_primaryGridConstants,
                        param_vs_primaryGridParams, param_vs_primaryGridExtraParams);
                }
                else if (param_vs_primaryGridHelmertTranslations.w > 2.0)
                {
                    crd = getCrdOS(coords, param_vs_primaryGridRefLonLat.x, param_vs_primaryGridConstants,
                        param_vs_primaryGridParams, param_vs_primaryGridExtraParams);
                }
                else if (param_vs_primaryGridHelmertTranslations.w > 0.0)
                {
                    vec2 r = param_vs_primaryGridRefLonLat.xy;
                    r.x = param_vs_primaryGridRefLonLat.w > 0.0 ? refLonUTM : r.x;
                    crd = getCrdTM(coords, r.x, param_vs_primaryGridConstants,
                        param_vs_primaryGridParams, param_vs_primaryGridExtraParams);
                    vec2 oTM = getCrdTM(r, r.x, vec4(param_vs_primaryGridConstants.xy, 0.0, 0.0),
                        param_vs_primaryGridParams, param_vs_primaryGridExtraParams);
                    crd.y -= param_vs_primaryGridRefLonLat.w > 0.0 || r.y == 0.0 ? 0.0 : oTM.y;
                }
                else
                    crd = coords;
                vec4 axisX = vec4(lonlat.x, crd.x, mercMeters.x, 1.0);
                vec4 axisY = vec4(lonlat.y, crd.y, mercMeters.y, 1.0);
                axisX.y += param_vs_primaryGridAxisX.y != 0.0 ? pCut.x : 0.0;
                axisY.y += param_vs_primaryGridAxisY.y != 0.0 ? pCut.y : 0.0;
                primary.xy = vec2(dot(axisX, param_vs_primaryGridAxisX), dot(axisY, param_vs_primaryGridAxisY));
                vec2 sCut;
                isOut = lonlat.x < param_vs_secondaryGridBounds.x || lonlat.x > param_vs_secondaryGridBounds.y;
                isOut = isOut || lonlat.y < param_vs_secondaryGridBounds.z || lonlat.y > param_vs_secondaryGridBounds.w;
                sCut.x = lonlat.x < (param_vs_secondaryGridBounds.x + param_vs_secondaryGridBounds.y) / 2.0 ? -1e38 : 1e38;
                sCut.y = lonlat.y < (param_vs_secondaryGridBounds.z + param_vs_secondaryGridBounds.w) / 2.0 ? -1e38 : 1e38;
                sCut = param_vs_secondaryGridRefLonLat.w > 0.0 ? zUTM : (isOut ? sCut : vec2(0.0));
                coords = toEllipsoid(lonlat, param_vs_secondaryGridConstants.xy,
                    param_vs_secondaryGridHelmertTranslations, param_vs_secondaryGridHelmertRotations);
                if (param_vs_secondaryGridHelmertTranslations.w > 3.0)
                {
                    crd = getCrdHOMV2(coords, param_vs_secondaryGridConstants,
                        param_vs_secondaryGridParams, param_vs_secondaryGridExtraParams);
                }
                else if (param_vs_secondaryGridHelmertTranslations.w > 2.0)
                {
                    crd = getCrdOS(coords, param_vs_secondaryGridRefLonLat.x, param_vs_secondaryGridConstants,
                        param_vs_secondaryGridParams, param_vs_secondaryGridExtraParams);
                }
                else if (param_vs_secondaryGridHelmertTranslations.w > 0.0)
                {
                    vec2 r = param_vs_secondaryGridRefLonLat.xy;
                    r.x = param_vs_secondaryGridRefLonLat.w > 0.0 ? refLonUTM : r.x;
                    crd = getCrdTM(coords, r.x, param_vs_secondaryGridConstants,
                        param_vs_secondaryGridParams, param_vs_secondaryGridExtraParams);
                    vec2 oTM = getCrdTM(r, r.x, vec4(param_vs_secondaryGridConstants.xy, 0.0, 0.0),
                        param_vs_secondaryGridParams, param_vs_secondaryGridExtraParams);
                    crd.y -= param_vs_secondaryGridRefLonLat.w > 0.0 || r.y == 0.0 ? 0.0 : oTM.y;
                }
                else
                    crd = coords;
                axisX = vec4(lonlat.x, crd.x, mercMeters.x, 1.0);
                axisY = vec4(lonlat.y, crd.y, mercMeters.y, 1.0);
                axisX.y += param_vs_secondaryGridAxisX.y != 0.0 ? sCut.x : 0.0;
                axisY.y += param_vs_secondaryGridAxisY.y != 0.0 ? sCut.y : 0.0;
                secondary.xy = vec2(dot(axisX, param_vs_secondaryGridAxisX), dot(axisY, param_vs_secondaryGridAxisY));
                vec2 intp;
                intp.x = mix(param_vs_primaryGridTileTop.x, param_vs_primaryGridTileBot.x, in_vs_vertexPosition.y);
                intp.y = mix(param_vs_primaryGridTileTop.z, param_vs_primaryGridTileBot.z, in_vs_vertexPosition.y);
                primary.z = mix(intp.x, intp.y, in_vs_vertexPosition.x);
                intp.x = mix(param_vs_primaryGridTileTop.y, param_vs_primaryGridTileTop.w, in_vs_vertexPosition.x);
                intp.y = mix(param_vs_primaryGridTileBot.y, param_vs_primaryGridTileBot.w, in_vs_vertexPosition.x);
                primary.w = mix(intp.x, intp.y, in_vs_vertexPosition.y);
                intp.x = mix(param_vs_secondaryGridTileTop.x, param_vs_secondaryGridTileBot.x, in_vs_vertexPosition.y);
                intp.y = mix(param_vs_secondaryGridTileTop.z, param_vs_secondaryGridTileBot.z, in_vs_vertexPosition.y);
                secondary.z = mix(intp.x, intp.y, in_vs_vertexPosition.x);
                intp.x = mix(param_vs_secondaryGridTileTop.y, param_vs_secondaryGridTileTop.w, in_vs_vertexPosition.x);
                intp.y = mix(param_vs_secondaryGridTileBot.y, param_vs_secondaryGridTileBot.w, in_vs_vertexPosition.x);
                secondary.w = mix(intp.x, intp.y, in_vs_vertexPosition.y);
                primary.zw += param_vs_primaryGridAxisX.y != 0.0 ? pCut : vec2(0.0);
                secondary.zw += param_vs_secondaryGridAxisX.y != 0.0 ? sCut : vec2(0.0);
                int gridConf = param_vs_tileCoords31.w >> 8;
                if ((gridConf & 3) == 0)
                    primary.xy = vec2(1e38);
                else if ((gridConf & 3) == 1)
                    primary.zw = primary.xy;
                else if ((gridConf & 3) == 3)
                    primary.xy = primary.zw;
                if ((gridConf & 12) == 0)
                    secondary.xy = vec2(1e38);
                else if ((gridConf & 12) == 4)
                    secondary.zw = secondary.xy;
                else if ((gridConf & 12) == 12)
                    secondary.xy = secondary.zw;

                v2f_primaryLocation = primary;
                v2f_secondaryLocation = secondary;
        )GLSL"));

        static const QString vertexShader_perRasterLayerTexCoordsDeclaration = unindentShader(QStringLiteral(R"GLSL(
            PARAM_OUTPUT highp vec2 v2f_texCoordsPerLayer_%rasterLayerIndex%;)GLSL"));

        static const QString vertexShader_perRasterLayerParamsDeclaration = unindentShader(QStringLiteral(R"GLSL(
            uniform VsRasterLayerTile param_vs_rasterTileLayer_%rasterLayerIndex%;)GLSL"));

        static const QString vertexShader_perRasterLayerTexCoordsProcessing = unindentShader(QStringLiteral(R"GLSL(
                calculateTextureCoordinates(
                    param_vs_rasterTileLayer_%rasterLayerIndex%,
                    v2f_texCoordsPerLayer_%rasterLayerIndex%);
        )GLSL"));

        auto fragmentShader = unindentShader(QStringLiteral(R"GLSL(
            %UnrolledPerRasterLayerTexCoordsDeclarationCode%
            PARAM_INPUT highp float v2f_metersPerUnit;
            PARAM_INPUT highp float v2f_colorIntensity;
            #if TEXTURE_LOD_SUPPORTED
            PARAM_INPUT highp float v2f_mipmapLOD;
            #endif // TEXTURE_LOD_SUPPORTED
            %HillshadeInFragmentShader_1%
            %GridsInFragmentShader_1%
            PARAM_INPUT highp vec3 v2f_position;
            PARAM_INPUT highp vec3 v2f_normal;

            uniform lowp float param_fs_lastBatch;
            uniform lowp float param_fs_blendingEnabled;
            uniform lowp vec4 param_fs_backgroundColor;
            uniform lowp vec4 param_fs_myLocationColor;
            uniform vec4 param_fs_myLocation;
            uniform vec4 param_fs_myDirection;
            uniform highp ivec3 param_fs_windParticleGrid;
            uniform vec4 param_fs_hillshade;
            %GridsInFragmentShader_2%
            uniform vec4 param_fs_worldCameraPosition;
            uniform vec4 param_fs_mistConfiguration;
            uniform vec4 param_fs_mistColor;
            uniform vec3 param_fs_shadowmapParameters;
            uniform lowp float param_fs_showShadows;

            struct FsRasterLayerTile
            {
                highp vec4 transitionPhase;
                highp vec4 texOffsetAndScale;
                highp float texelSize;
                lowp float isPremultipliedAlpha;
                lowp float opacityFactor;
                lowp sampler2D sampler;
            };
            %UnrolledPerRasterLayerParamsDeclarationCode%

            void addExtraAlpha(inout lowp vec4 color, in lowp float alpha, in lowp float isPremultipliedAlpha)
            {
                lowp float colorAlpha = 1.0 - isPremultipliedAlpha + isPremultipliedAlpha * alpha;
                color *= vec4(colorAlpha, colorAlpha, colorAlpha, alpha);
            }

            void mixColors(inout lowp vec4 destColor, in lowp vec4 srcColor)
            {
                destColor = destColor * (1.0 - srcColor.a) + srcColor * vec4(srcColor.a, srcColor.a, srcColor.a, 1.0);
            }

            void mixColors(inout lowp vec4 destColor, in lowp vec4 srcColor, in lowp float isPremultipliedAlpha)
            {
                lowp float srcColorMultiplier =
                    isPremultipliedAlpha + (1.0 - isPremultipliedAlpha) * srcColor.a;
                destColor *= 1.0 - srcColor.a;
                destColor += srcColor * vec4(srcColorMultiplier, srcColorMultiplier, srcColorMultiplier, 1.0);
            }

            float getRandPixel(in vec2 pixCoords, in uint seed)
            {
                // Find the tile that owns the cell, wrapping at the edge of the world.
                ivec2 cell = ivec2(floor(pixCoords));
                int cellsPerTile = param_fs_windParticleGrid.z;
                ivec2 tileOffset = ivec2(floor(vec2(cell) / float(cellsPerTile)));
                uint packedTile = uint(param_fs_windParticleGrid.x);
                uvec2 tile = uvec2(packedTile & 0xffu, packedTile >> 8u);
                tile = (tile + uvec2(tileOffset)) & uint(param_fs_windParticleGrid.y);
                uvec2 worldCell = tile * uint(cellsPerTile) + uvec2(cell - tileOffset * cellsPerTile);
                // Mix the cell and animation seed, then select 2% of cells for particles.
                uint hash = worldCell.x * 0x9e3779b9u + worldCell.y + seed * 0x85ebca6bu;
                hash = (hash ^ (hash >> 16u)) * 0x85ebca6bu;
                hash = (hash ^ (hash >> 13u)) * 0xc2b2ae35u;
                return (hash ^ (hash >> 16u)) < 85899346u ? 1.0 : 0.0;
            }

            void getParticleColor(in vec2 coords, in vec2 windVector, in uint seed, out lowp vec4 color)
            {
                float windMagnitude = length(windVector);
                vec2 shift = windMagnitude >= 0.5 ? windVector / windMagnitude : vec2(0.0);
                vec2 center = coords + shift;
                float nextPixel = 0.5 * getRandPixel(center, seed);
                float prevPixel = getRandPixel(coords - shift, seed);
                center = prevPixel > 0.0 ? coords - shift : center;
                float actPixel = 0.8 * getRandPixel(coords, seed);
                center = actPixel > 0.0 ? coords : center;
                float alpha = max(max(actPixel, nextPixel), prevPixel);
                vec2 norm = vec2(shift.y, -shift.x);
                alpha *= clamp(1.0 - 2.0 * abs(dot(norm, coords - (floor(center) + 0.5))), 0.0, 1.0);
                color = vec4(1.0, 1.0, 1.0, alpha);
            }

            #if TEXTURE_LOD_SUPPORTED
            #define SAMPLE_TEX(layer, coords) SAMPLE_TEXTURE_2D_LOD((layer).sampler, coords, v2f_mipmapLOD)
            #else
            #define SAMPLE_TEX(layer, coords) SAMPLE_TEXTURE_2D((layer).sampler, coords)
            #endif
        )GLSL"));

        // PowerVR needs the texture fetches in a macro. GLSL 1.20 requires a single physical line.
        // The weather texture uses 80% of each quadrant. Convert wind displacement back to tile units
        // using 0.8 * 0.5 for the texture scale and 100 for TileSize3D.
        static const QString transitionColorMacro = unindentShader(QStringLiteral(R"GLSL(
            #define TRANS_COLOR(layer, texCoords, resultColor) do {
                vec4 transitionPhase = (layer).transitionPhase;
                vec4 texCoordsOffsetAndScale = (layer).texOffsetAndScale;
                vec2 leftCoords = texCoords;
                vec2 rightCoords;
                lowp vec4 windColor = vec4(0.0);
                float halfTexelSize = (layer).texelSize / 2.0;
                leftCoords = leftCoords * 0.4 + 0.05;
                leftCoords.x = clamp(leftCoords.x, halfTexelSize, 0.5 - halfTexelSize);
                leftCoords.y = clamp(leftCoords.y, halfTexelSize, 0.5 - halfTexelSize);
                rightCoords = leftCoords + 0.5;
                lowp vec4 rightWindSample = SAMPLE_TEX(layer, rightCoords);
                vec2 rightWind = (rightWindSample.rb + rightWindSample.ga * 255.0 - 8.0) * vec2(10.0, -10.0);
                float factor = transitionPhase.y / (v2f_metersPerUnit * 250.0);
                vec2 texShift = rightWind * texCoordsOffsetAndScale.zw * factor;
                if (transitionPhase.z >= 0.0)
                {
                    uint seed = uint(transitionPhase.z);
                    uint nextSeed = (seed + 1u) % 10u;
                    float phase = fract(transitionPhase.z);
                    float cellsPerTile = float(param_fs_windParticleGrid.z);
                    vec2 tileCoords = (texCoords - texCoordsOffsetAndScale.xy) / texCoordsOffsetAndScale.zw;
                    rightCoords.x -= 0.5;
                    lowp vec4 leftWindSample = SAMPLE_TEX(layer, rightCoords);
                    vec2 leftWind = (leftWindSample.rb + leftWindSample.ga * 255.0 - 8.0) * vec2(10.0, -10.0);
                    vec2 windVector = mix(leftWind, rightWind, transitionPhase.x);
                    vec2 windShift = windVector * (factor * transitionPhase.w / 0.4);
                    vec2 leftCells = (tileCoords - windShift * phase) * cellsPerTile;
                    vec2 rightCells = (tileCoords + windShift * (1.0 - phase)) * cellsPerTile;
                    lowp vec4 tmpColor;
                    lowp vec4 leftColor;
                    lowp vec4 rightColor;
                    getParticleColor(leftCells, windVector, seed, leftColor);
                    getParticleColor(leftCells, windVector, nextSeed, tmpColor);
                    leftColor = mix(tmpColor, leftColor, clamp(phase + 0.5, 0.0, 1.0));
                    getParticleColor(rightCells, windVector, nextSeed, rightColor);
                    getParticleColor(rightCells, windVector, (seed + 2u) % 10u, tmpColor);
                    rightColor = mix(rightColor, tmpColor, clamp(phase - 0.5, 0.0, 1.0));
                    windColor = mix(leftColor, rightColor, phase);
                }
                rightCoords = leftCoords;
                rightCoords.x += 0.5;
                leftCoords -= texShift * transitionPhase.x;
                leftCoords.x = clamp(leftCoords.x, halfTexelSize, 0.5 - halfTexelSize);
                leftCoords.y = clamp(leftCoords.y, halfTexelSize, 0.5 - halfTexelSize);
                rightCoords += texShift * (1.0 - transitionPhase.x);
                rightCoords.x = clamp(rightCoords.x, 0.5 + halfTexelSize, 1.0 - halfTexelSize);
                rightCoords.y = clamp(rightCoords.y, halfTexelSize, 0.5 - halfTexelSize);
                lowp vec4 texColorLeft = SAMPLE_TEX(layer, leftCoords);
                lowp vec4 texColorRight = SAMPLE_TEX(layer, rightCoords);
                lowp vec4 texColor = mix(texColorLeft, texColorRight, clamp(transitionPhase.x, 0.0, 1.0));
                resultColor = vec4(mix(texColor.rgb, windColor.rgb, windColor.a), texColor.a);
            } while (false)
        )GLSL")).remove(QLatin1Char('\n'));
        fragmentShader.append(transitionColorMacro);

        fragmentShader.append(unindentShader(QStringLiteral(R"GLSL(
            %ShadowFragmentShader%
            void main()
            {
                if (param_fs_shadowmapParameters.x > 0.5)
                {
                    FRAGMENT_COLOR_OUTPUT = vec4(0.0);
                    return;
                }
                lowp vec4 finalColor;

                // Accuracy circle
                lowp vec4 circle = param_fs_myLocationColor;
                vec3 vMyToPos = v2f_position - param_fs_myLocation.xyz;
                float dist = length(vMyToPos);
                float fdist = min(pow(min(dist / param_fs_myLocation.w, 1.0), 100.0), 1.0);
                circle.a = (1.0 - fdist) * (1.0 + 2.0 * fdist) * circle.a;

                // Heading sector
                lowp vec4 sector = param_fs_myLocationColor;
                float fdir = dot(vMyToPos / dist, param_fs_myDirection.xyz);
                fdir = pow(min(max(fdir / 0.7071, 0.0), 1.0), 10.0);
                sector.a = dist >= param_fs_myDirection.w ? 0.0 : fdir * (1.0 - dist / param_fs_myDirection.w);
            %GridsInFragmentShader_3%
                // Mist
                lowp vec4 mistColor = param_fs_mistColor;
                vec3 infrontPosition = v2f_position;
                infrontPosition.xz = v2f_position.xz * param_fs_mistConfiguration.xy;
                infrontPosition.xz = v2f_position.xz - (infrontPosition.x + infrontPosition.z) * param_fs_mistConfiguration.xy;
                float toFog = param_fs_mistConfiguration.z - distance(infrontPosition, param_fs_worldCameraPosition.xyz);
                float expScale = (3.0 - param_fs_mistColor.w) / param_fs_mistConfiguration.w;
                float expOffset = 2.354 - param_fs_mistColor.w * 0.5;
                float farMist = max(0.0, expOffset - toFog * expScale);
                farMist = clamp(1.0 - 1.0 / exp(farMist * farMist), 0.0, 1.0);
                float globeMist = 1.0 - dot(v2f_normal, normalize(param_fs_worldCameraPosition.xyz));
                float mistFactor = min(param_fs_worldCameraPosition.w * 1.5, 1.0);
                mistColor.a = mix(globeMist * globeMist * globeMist, farMist, mistFactor * mistFactor * mistFactor);

                // Always process the first layer and convert its color to premultiplied alpha.
                if (param_fs_rasterTileLayer_0.transitionPhase.x >= 0.0)
                    TRANS_COLOR(param_fs_rasterTileLayer_0, v2f_texCoordsPerLayer_0, finalColor);
                else
                    finalColor = SAMPLE_TEX(param_fs_rasterTileLayer_0, v2f_texCoordsPerLayer_0);
                addExtraAlpha(finalColor, param_fs_rasterTileLayer_0.opacityFactor,
                    param_fs_rasterTileLayer_0.isPremultipliedAlpha);
                lowp float firstLayerColorFactor = param_fs_rasterTileLayer_0.isPremultipliedAlpha +
                    (1.0 - param_fs_rasterTileLayer_0.isPremultipliedAlpha) * finalColor.a;
                finalColor *= vec4(firstLayerColorFactor, firstLayerColorFactor, firstLayerColorFactor, 1.0);
                lowp vec4 firstColor = mix(vec4(param_fs_backgroundColor.rgb, 1.0), finalColor, finalColor.a);
                firstColor.a = 1.0;
                finalColor = mix(firstColor, finalColor, param_fs_blendingEnabled);
            %UnrolledPerRasterLayerProcessingCode%
                float sunlight = dot(normalize(v2f_normal), -param_fs_hillshade.xyz);
                float hsFactor = 0.0;
                bool withHillshade = param_fs_hillshade.w > 0.0;
            %HillshadeInFragmentShader_2%
        )GLSL")));

#if 0
        fragmentShader.append(unindentShader(QStringLiteral(R"GLSL(
                // Visualize mipmap levels.
                {
                    vec4 mipmapDebugColor;
                    mipmapDebugColor.a = 1.0;
                    float value = v2f_mipmapLOD;
                    // float value = textureQueryLod(param_vs_rasterTileLayer[0].sampler, v2f_texCoordsPerLayer[0]).x;
                    mipmapDebugColor.r = clamp(value, 0.0, 1.0);
                    value -= 1.0;
                    mipmapDebugColor.g = clamp(value, 0.0, 1.0);
                    value -= 1.0;
                    mipmapDebugColor.b = clamp(value, 0.0, 1.0);
                    finalColor = mix(finalColor, mipmapDebugColor, 0.5);
                }
        )GLSL")));
#endif

        fragmentShader.append(unindentShader(QStringLiteral(R"GLSL(
                if (param_fs_lastBatch > 0.0)
                {
                    bool withShadows = param_fs_showShadows > 0.0 && param_fs_shadowmapParameters.y < 1.0;
                    if (withShadows || withHillshade)
                    {
                        float a;
                        if (withShadows)
                        {
                            bool isLit = sunlight > 0.0;
                            float shadow = getSunShadow(isLit, param_fs_shadowmapParameters.y, param_fs_shadowmapParameters.z);
                            shadow *= 0.4;
                            float hillshade = hsFactor * param_fs_hillshade.w;
                            if (!withHillshade)
                                hillshade = min((0.7 - sunlight) / (sunlight < 0.7 ? 0.7 : 1.5), 1.0) * 0.4;
                            a = shadow > 0.0 ? max(shadow, hillshade) : hillshade;
                        }
                        else
                            a = hsFactor * param_fs_hillshade.w;
                        if (withHillshade)
                        {
                            float q = 1.0 - clamp(-param_fs_hillshade.y, 0.0, 1.0);
                            q *= q;
                            float distFactor = param_fs_worldCameraPosition.w * param_fs_worldCameraPosition.w;
                            a *= mix(1.0, 1.0 - q, distFactor);
                            a += mix(0.0, q * q * q * q * 0.4, distFactor);
                        }
                        vec4 shadowColor = a < 0.0 ? vec4(1.0, 1.0, 1.0, -a) : vec4(0.0, 0.0, 0.0, a);
                        mixColors(finalColor, shadowColor);
                    }
                }
            %GridsInFragmentShader_4%
                mixColors(finalColor, circle * param_fs_lastBatch);
                mixColors(finalColor, sector * param_fs_lastBatch);
                mixColors(finalColor, mistColor * param_fs_lastBatch);
                mixColors(finalColor, vec4(param_fs_backgroundColor.rgb, 1.0 - v2f_colorIntensity) * param_fs_lastBatch);
                FRAGMENT_COLOR_OUTPUT = finalColor;
            }
        )GLSL")));

        static const QString hillshadeInFragmentShader_1 = unindentShader(QStringLiteral(R"GLSL(
            PARAM_FLAT_INPUT highp vec2 v2f_hsTL;
            PARAM_FLAT_INPUT highp vec2 v2f_hsTR;
            PARAM_FLAT_INPUT highp vec2 v2f_hsBL;
            PARAM_FLAT_INPUT highp vec2 v2f_hsBR;
            PARAM_FLAT_INPUT highp vec2 v2f_hsCoordsDir;
            PARAM_INPUT highp vec2 v2f_hsCoords;
            uniform float param_fs_elevation_scale;
        )GLSL"));

        static const QString hillshadeInFragmentShader_2 = unindentShader(QStringLiteral(R"GLSL(
                if (param_fs_lastBatch > 0.0 && withHillshade)
                {
            #if __VERSION__ >= 140
                    vec2 c = v2f_hsCoords;
                    c.x = v2f_hsCoordsDir.x < 0.0 ? 1.0 - c.x : c.x;
                    c.y = v2f_hsCoordsDir.y < 0.0 ? 1.0 - c.y : c.y;
                    vec2 slopes = 2.0 * tan(mix(mix(v2f_hsTL, v2f_hsTR, c.x), mix(v2f_hsBL, v2f_hsBR, c.x), c.y));
            #else
                    vec2 slopes = 2.0 * tan(v2f_hsTL);
            #endif
                    float M_PI = 3.1415926535897932384626433832795;
                    float lsl = length(slopes);
                    vec3 hillshadeNormal = normalize(vec3(slopes.x, 1.0, -slopes.y));
                    float sunFactor = dot(hillshadeNormal, -param_fs_hillshade.xyz);
                    float hsLight = sunlight;
                    if (abs(param_fs_elevation_scale) > 0.0)
                    {
                        hsLight = sunFactor * (1.0 - atan(lsl) / M_PI);
                        sunlight = sunFactor;
                    }
                    hsFactor = min((0.7 - hsLight) / (hsLight < 0.7 ? 0.7 : 1.5), 1.0);
                }
        )GLSL"));

        static const QString gridsInFragmentShader_1 = unindentShader(QStringLiteral(R"GLSL(
            PARAM_INPUT highp vec4 v2f_primaryLocation;
            PARAM_INPUT highp vec4 v2f_secondaryLocation;
        )GLSL"));

        static const QString gridsInFragmentShader_2 = unindentShader(QStringLiteral(R"GLSL(
            uniform vec4 param_fs_gridParameters;
            uniform lowp vec4 param_fs_primaryGridColor;
            uniform lowp vec4 param_fs_secondaryGridColor;
        )GLSL"));

        static const QString gridsInFragmentShader_3 = unindentShader(QStringLiteral(R"GLSL(
                lowp vec4 primaryColor = param_fs_primaryGridColor;
                primaryColor *= v2f_primaryLocation.x > -1e30 && v2f_primaryLocation.x < 1e30 ? 1.0 : 0.0;
                primaryColor *= v2f_primaryLocation.y > -1e30 && v2f_primaryLocation.y < 1e30 ? 1.0 : 0.0;
                vec2 c = fract(v2f_primaryLocation.xy / param_fs_gridParameters.x);
                vec2 d = fract(v2f_primaryLocation.zw / param_fs_gridParameters.x);
                d = vec2(abs(c.x - d.x) < 0.1 ? (c.x + d.x) / 2.0 : c.x, abs(c.y - d.y) < 0.1 ? (c.y + d.y) / 2.0 : c.y);
                vec2 limit;
                limit.x = length(vec2(dFdx(v2f_primaryLocation.z), dFdy(v2f_primaryLocation.z)));
                limit.y = length(vec2(dFdx(v2f_primaryLocation.w), dFdy(v2f_primaryLocation.w)));
                primaryColor *= limit.x > -1e30 && limit.x < 1e30 ? 1.0 : 0.0;
                primaryColor *= limit.y > -1e30 && limit.y < 1e30 ? 1.0 : 0.0;
                limit /= param_fs_gridParameters.x;
                vec2 n = limit * param_fs_gridParameters.y;
                vec2 f = limit * (param_fs_gridParameters.y + 1.0);
                lowp vec4 halfColor = primaryColor;
                lowp float halfAlfa = halfColor.a / 2.0;
                halfColor.a = halfAlfa;
                primaryColor = d.x > f.x && d.x < 1.0 - f.x && d.y > f.y && d.y < 1.0 - f.y ? vec4(0.0) : halfColor;
                primaryColor.a += d.x > n.x && d.x < 1.0 - n.x && d.y > n.y && d.y < 1.0 - n.y ? 0.0 : halfAlfa;
                lowp vec4 secondaryColor = param_fs_secondaryGridColor;
                secondaryColor *= v2f_secondaryLocation.x > -1e30 && v2f_secondaryLocation.x < 1e30 ? 1.0 : 0.0;
                secondaryColor *= v2f_secondaryLocation.y > -1e30 && v2f_secondaryLocation.y < 1e30 ? 1.0 : 0.0;
                c = fract(v2f_secondaryLocation.xy / param_fs_gridParameters.z);
                d = fract(v2f_secondaryLocation.zw / param_fs_gridParameters.z);
                d = vec2(abs(c.x - d.x) < 0.1 ? (c.x + d.x) / 2.0 : c.x, abs(c.y - d.y) < 0.1 ? (c.y + d.y) / 2.0 : c.y);
                limit.x = length(vec2(dFdx(v2f_secondaryLocation.z), dFdy(v2f_secondaryLocation.z)));
                limit.y = length(vec2(dFdx(v2f_secondaryLocation.w), dFdy(v2f_secondaryLocation.w)));
                secondaryColor *= limit.x > -1e30 && limit.x < 1e30 ? 1.0 : 0.0;
                secondaryColor *= limit.y > -1e30 && limit.y < 1e30 ? 1.0 : 0.0;
                limit /= param_fs_gridParameters.z;
                n = limit * param_fs_gridParameters.w;
                f = limit * (param_fs_gridParameters.w + 1.0);
                halfColor = secondaryColor;
                halfAlfa = halfColor.a / 2.0;
                halfColor.a = halfAlfa;
                secondaryColor = d.x > f.x && d.x < 1.0 - f.x && d.y > f.y && d.y < 1.0 - f.y ? vec4(0.0) : halfColor;
                secondaryColor.a += d.x > n.x && d.x < 1.0 - n.x && d.y > n.y && d.y < 1.0 - n.y ? 0.0 : halfAlfa;
                secondaryColor.a = primaryColor.a < param_fs_primaryGridColor.a ? secondaryColor.a : 0.0;
                float dF = distance(param_fs_worldCameraPosition.xyz, v2f_position) / length(param_fs_worldCameraPosition.xyz);
                float aF = 3.0 - clamp(dF, 2.0, 3.0);
                primaryColor.a *= aF;
                secondaryColor.a *= aF;
        )GLSL"));

        static const QString gridsInFragmentShader_4 = unindentShader(QStringLiteral(R"GLSL(
                mixColors(finalColor, secondaryColor * param_fs_lastBatch);
                mixColors(finalColor, primaryColor * param_fs_lastBatch);
        )GLSL"));

        static const QString fragmentShader_perRasterLayer = unindentShader(QStringLiteral(R"GLSL(
                {
                    lowp vec4 tc;
                    if (param_fs_rasterTileLayer_%rasterLayerIndex%.transitionPhase.x >= 0.0)
                        TRANS_COLOR(param_fs_rasterTileLayer_%rasterLayerIndex%, v2f_texCoordsPerLayer_%rasterLayerIndex%, tc);
                    else
                        tc = SAMPLE_TEX(param_fs_rasterTileLayer_%rasterLayerIndex%, v2f_texCoordsPerLayer_%rasterLayerIndex%);
                    addExtraAlpha(tc, param_fs_rasterTileLayer_%rasterLayerIndex%.opacityFactor,
                        param_fs_rasterTileLayer_%rasterLayerIndex%.isPremultipliedAlpha);
                    mixColors(finalColor, tc, param_fs_rasterTileLayer_%rasterLayerIndex%.isPremultipliedAlpha);
                }
        )GLSL"));

        static const QString fragmentShader_perRasterLayerTexCoordsDeclaration = unindentShader(QStringLiteral(R"GLSL(
            PARAM_INPUT highp vec2 v2f_texCoordsPerLayer_%rasterLayerIndex%;)GLSL"));

        static const QString fragmentShader_perRasterLayerParamsDeclaration = unindentShader(QStringLiteral(R"GLSL(
            uniform FsRasterLayerTile param_fs_rasterTileLayer_%rasterLayerIndex%;)GLSL"));

        // Prepare vertex shader
        auto preprocessedVertexShader = vertexShader;
        QString preprocessedVertexShader_UnrolledPerRasterLayerTexCoordsProcessingCode;
        QString preprocessedVertexShader_UnrolledPerRasterLayerParamsDeclarationCode;
        QString preprocessedVertexShader_UnrolledPerRasterLayerTexCoordsDeclarationCode;
        for (auto layerIndex = 0u; layerIndex < numberOfLayersInBatch; layerIndex++)
        {
            preprocessedVertexShader_UnrolledPerRasterLayerTexCoordsProcessingCode +=
                detachedOf(vertexShader_perRasterLayerTexCoordsProcessing)
                .replace("%rasterLayerIndex%", QString::number(layerIndex));

            preprocessedVertexShader_UnrolledPerRasterLayerParamsDeclarationCode +=
                detachedOf(vertexShader_perRasterLayerParamsDeclaration)
                .replace("%rasterLayerIndex%", QString::number(layerIndex));

            preprocessedVertexShader_UnrolledPerRasterLayerTexCoordsDeclarationCode +=
                detachedOf(vertexShader_perRasterLayerTexCoordsDeclaration)
                .replace("%rasterLayerIndex%", QString::number(layerIndex));
        }
        preprocessedVertexShader.replace("%UnrolledPerRasterLayerTexCoordsProcessingCode%",
            preprocessedVertexShader_UnrolledPerRasterLayerTexCoordsProcessingCode);
        preprocessedVertexShader.replace("%UnrolledPerRasterLayerParamsDeclarationCode%",
            preprocessedVertexShader_UnrolledPerRasterLayerParamsDeclarationCode);
        preprocessedVertexShader.replace("%UnrolledPerRasterLayerTexCoordsDeclarationCode%",
            preprocessedVertexShader_UnrolledPerRasterLayerTexCoordsDeclarationCode);
        if ((programFeatures & RenderingFeatures::Hillshade) > 0)
        {

            preprocessedVertexShader.replace("%HillshadeInVertexShader_1%", hillshadeInVertexShader_1);
            preprocessedVertexShader.replace("%HillshadeInVertexShader_2%", hillshadeInVertexShader_2);
            preprocessedVertexShader.replace("%HillshadeInVertexShader_3%", hillshadeInVertexShader_3);
        }
        else
        {
            const auto emptyString = QString();
            preprocessedVertexShader.replace("%HillshadeInVertexShader_1%", emptyString);
            preprocessedVertexShader.replace("%HillshadeInVertexShader_2%", emptyString);
            preprocessedVertexShader.replace("%HillshadeInVertexShader_3%", emptyString);
        }

        if ((programFeatures & RenderingFeatures::Grids) > 0)
        {

            preprocessedVertexShader.replace("%GridsInVertexShader_1%", gridsInVertexShader_1);
            preprocessedVertexShader.replace("%GridsInVertexShader_2%", gridsInVertexShader_2);
            preprocessedVertexShader.replace("%GridsInVertexShader_3%", gridsInVertexShader_3);
        }
        else
        {
            const auto emptyString = QString();
            preprocessedVertexShader.replace("%GridsInVertexShader_1%", emptyString);
            preprocessedVertexShader.replace("%GridsInVertexShader_2%", emptyString);
            preprocessedVertexShader.replace("%GridsInVertexShader_3%", emptyString);
        }
        preprocessedVertexShader.replace("%ElevationVertexShader%", elevationVertexShader);
        preprocessedVertexShader.replace("%ShadowVertexShader%", shadowVertexShader);
        preprocessedVertexShader.replace("%HeixelsPerTileSide%",
            QString::number(AtlasMapRenderer::HeixelsPerTileSide - 1));
        gpuAPI->preprocessVertexShader(preprocessedVertexShader);
        gpuAPI->optimizeVertexShader(preprocessedVertexShader);

        // Prepare fragment shader
        auto preprocessedFragmentShader = fragmentShader;
        preprocessedFragmentShader.replace("%ShadowFragmentShader%", shadowFragmentShader);
        QString preprocessedFragmentShader_UnrolledPerRasterLayerTexCoordsDeclarationCode;
        QString preprocessedFragmentShader_UnrolledPerRasterLayerParamsDeclarationCode;
        QString preprocessedFragmentShader_UnrolledPerRasterLayerProcessingCode;
        for (auto layerIndex = 0u; layerIndex < numberOfLayersInBatch; layerIndex++)
        {
            preprocessedFragmentShader_UnrolledPerRasterLayerTexCoordsDeclarationCode +=
                detachedOf(fragmentShader_perRasterLayerTexCoordsDeclaration)
                .replace("%rasterLayerIndex%", QString::number(layerIndex));

            preprocessedFragmentShader_UnrolledPerRasterLayerParamsDeclarationCode +=
                detachedOf(fragmentShader_perRasterLayerParamsDeclaration)
                .replace("%rasterLayerIndex%", QString::number(layerIndex));

            if (layerIndex > 0)
            {
                preprocessedFragmentShader_UnrolledPerRasterLayerProcessingCode +=
                    detachedOf(fragmentShader_perRasterLayer).replace("%rasterLayerIndex%", QString::number(layerIndex));
            }
        }
        preprocessedFragmentShader.replace(
            "%UnrolledPerRasterLayerTexCoordsDeclarationCode%",
            preprocessedFragmentShader_UnrolledPerRasterLayerTexCoordsDeclarationCode);
        preprocessedFragmentShader.replace(
            "%UnrolledPerRasterLayerParamsDeclarationCode%",
            preprocessedFragmentShader_UnrolledPerRasterLayerParamsDeclarationCode);
        preprocessedFragmentShader.replace(
            "%UnrolledPerRasterLayerProcessingCode%",
            preprocessedFragmentShader_UnrolledPerRasterLayerProcessingCode);
        if ((programFeatures & RenderingFeatures::Hillshade) > 0)
        {
            preprocessedFragmentShader.replace("%HillshadeInFragmentShader_1%", hillshadeInFragmentShader_1);
            preprocessedFragmentShader.replace("%HillshadeInFragmentShader_2%", hillshadeInFragmentShader_2);
        }
        else
        {
            const auto emptyString = QString();
            preprocessedFragmentShader.replace("%HillshadeInFragmentShader_1%", emptyString);
            preprocessedFragmentShader.replace("%HillshadeInFragmentShader_2%", emptyString);
        }
        if ((programFeatures & RenderingFeatures::Grids) > 0)
        {
            preprocessedFragmentShader.replace("%GridsInFragmentShader_1%", gridsInFragmentShader_1);
            preprocessedFragmentShader.replace("%GridsInFragmentShader_2%", gridsInFragmentShader_2);
            preprocessedFragmentShader.replace("%GridsInFragmentShader_3%", gridsInFragmentShader_3);
            preprocessedFragmentShader.replace("%GridsInFragmentShader_4%", gridsInFragmentShader_4);
        }
        else
        {
            const auto emptyString = QString();
            preprocessedFragmentShader.replace("%GridsInFragmentShader_1%", emptyString);
            preprocessedFragmentShader.replace("%GridsInFragmentShader_2%", emptyString);
            preprocessedFragmentShader.replace("%GridsInFragmentShader_3%", emptyString);
            preprocessedFragmentShader.replace("%GridsInFragmentShader_4%", emptyString);
        }
        gpuAPI->preprocessFragmentShader(preprocessedFragmentShader);
        gpuAPI->optimizeFragmentShader(preprocessedFragmentShader);

        // Read precompiled shaders if available or otherwise compile them and put the binary code in cache if possible
        outRasterLayerTileProgram.binaryCache = gpuAPI->readProgramBinary(preprocessedVertexShader,
            preprocessedFragmentShader, setupOptions.pathToOpenGLShadersCache, outRasterLayerTileProgram.cacheFormat);

        if (!outRasterLayerTileProgram.binaryCache.isEmpty())
        {
            outRasterLayerTileProgram.id = getGPUAPI()->linkProgram(0, nullptr, variableLocations,
                outRasterLayerTileProgram.binaryCache, outRasterLayerTileProgram.cacheFormat, true, &variablesMap);
        }
        if (outRasterLayerTileProgram.binaryCache.isEmpty() || !outRasterLayerTileProgram.id.isValid())
        {
            LogPrintf(LogSeverityLevel::Info,
                "Starting shader compilation for AtlasMapRendererMapLayersStage_OpenGL (%u raster map layers, features %d)",
                numberOfLayersInBatch, static_cast<int>(programFeatures));
            const auto vsId = gpuAPI->compileShader(GL_VERTEX_SHADER, qPrintable(preprocessedVertexShader));
            if (vsId == 0)
            {
                LogPrintf(LogSeverityLevel::Error,
                    "Failed to compile AtlasMapRendererMapLayersStage_OpenGL vertex shader for %d raster map layers",
                    numberOfLayersInBatch);
                return false;
            }
            const auto fsId = gpuAPI->compileShader(GL_FRAGMENT_SHADER, qPrintable(preprocessedFragmentShader));
            if (fsId == 0)
            {
                glDeleteShader(vsId);
                GL_CHECK_RESULT;
                LogPrintf(LogSeverityLevel::Error,
                    "Failed to compile AtlasMapRendererMapLayersStage_OpenGL fragment shader for %d raster map layers",
                    numberOfLayersInBatch);
                return false;
            }
            LogPrintf(LogSeverityLevel::Info,
                "Finished shader compilation for AtlasMapRendererMapLayersStage_OpenGL (%u raster map layers, features %d)",
                numberOfLayersInBatch, static_cast<int>(programFeatures));
            GLuint shaders[] = { vsId, fsId };
            outRasterLayerTileProgram.id = getGPUAPI()->linkProgram(2, shaders, variableLocations,
                outRasterLayerTileProgram.binaryCache, outRasterLayerTileProgram.cacheFormat, true, &variablesMap);
            if (outRasterLayerTileProgram.id.isValid() && !outRasterLayerTileProgram.binaryCache.isEmpty())
            {
                gpuAPI->writeProgramBinary(
                    preprocessedVertexShader,
                    preprocessedFragmentShader,
                    setupOptions.pathToOpenGLShadersCache,
                    outRasterLayerTileProgram.binaryCache,
                    outRasterLayerTileProgram.cacheFormat);
            }
        }
    }
    if (!outRasterLayerTileProgram.id.isValid())
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed to link AtlasMapRendererMapLayersStage_OpenGL program for %d raster map layers", numberOfLayersInBatch);
        return false;
    }

    bool ok = true;
    const auto& lookup = gpuAPI->obtainVariablesLookupContext(outRasterLayerTileProgram.id, variablesMap);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.in.vertexPosition,
        "in_vs_vertexPosition",
        GlslVariableType::In);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.in.vertexTexCoords,
        "in_vs_vertexTexCoords",
        GlslVariableType::In);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.mPerspectiveProjectionView,
        "param_vs_mPerspectiveProjectionView",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.mDirectSunlightProjection,
        "param_vs_mDirectSunlightProjection",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.resultScale,
        "param_vs_resultScale",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.mGlobeRotation,
        "param_vs_mGlobeRotation",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.targetInTilePosN,
        "param_vs_targetInTilePosN",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.objectSizes,
        "param_vs_objectSizes",
        GlslVariableType::Uniform);
    if (gpuAPI->isSupported_textureLod)
    {
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.distanceFromCameraToTarget,
            "param_vs_distanceFromCameraToTarget",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.cameraElevationAngleN,
            "param_vs_cameraElevationAngleN",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.groundCameraPosition,
            "param_vs_groundCameraPosition",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.scaleToRetainProjectedSize,
            "param_vs_scaleToRetainProjectedSize",
            GlslVariableType::Uniform);
    }
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.elevationLayerTexelSize,
        "param_vs_elevationLayerTexelSize",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.tileCoords31,
        "param_vs_tileCoords31",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileTL,
        "param_vs_globeTileTL",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileTR,
        "param_vs_globeTileTR",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileBL,
        "param_vs_globeTileBL",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileBR,
        "param_vs_globeTileBR",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileTLnv,
        "param_vs_globeTileTLnv",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileTRnv,
        "param_vs_globeTileTRnv",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileBLnv,
        "param_vs_globeTileBLnv",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.globeTileBRnv,
        "param_vs_globeTileBRnv",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.tileCoordsOffset,
        "param_vs_tileCoordsOffset",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.elevation_scale,
        "param_vs_elevation_scale",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.displacementScale,
        "param_vs_displacementScale",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.elevation_dataSampler,
        "param_vs_elevation_dataSampler",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.elevationLayer.txOffsetAndScale,
        "param_vs_elevationLayer.txOffsetAndScale",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.vs.param.elevationLayerDataPlace,
        "param_vs_elevationLayerDataPlace",
        GlslVariableType::Uniform);
    if ((programFeatures & RenderingFeatures::Grids) > 0)
    {
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridAxisX,
            "param_vs_primaryGridAxisX",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridAxisY,
            "param_vs_primaryGridAxisY",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridRefLonLat,
            "param_vs_primaryGridRefLonLat",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridBounds,
            "param_vs_primaryGridBounds",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridConstants,
            "param_vs_primaryGridConstants",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridParams,
            "param_vs_primaryGridParams",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridExtraParams,
            "param_vs_primaryGridExtraParams",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridHelmertTranslations,
            "param_vs_primaryGridHelmertTranslations",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridHelmertRotations,
            "param_vs_primaryGridHelmertRotations",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridAxisX,
            "param_vs_secondaryGridAxisX",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridAxisY,
            "param_vs_secondaryGridAxisY",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridRefLonLat,
            "param_vs_secondaryGridRefLonLat",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridBounds,
            "param_vs_secondaryGridBounds",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridConstants,
            "param_vs_secondaryGridConstants",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridParams,
            "param_vs_secondaryGridParams",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridExtraParams,
            "param_vs_secondaryGridExtraParams",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridHelmertTranslations,
            "param_vs_secondaryGridHelmertTranslations",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridHelmertRotations,
            "param_vs_secondaryGridHelmertRotations",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridTileTop,
            "param_vs_primaryGridTileTop",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.primaryGridTileBot,
            "param_vs_primaryGridTileBot",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridTileTop,
            "param_vs_secondaryGridTileTop",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.vs.param.secondaryGridTileBot,
            "param_vs_secondaryGridTileBot",
            GlslVariableType::Uniform);
    }
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.lastBatch,
        "param_fs_lastBatch",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.blendingEnabled,
        "param_fs_blendingEnabled",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.backgroundColor,
        "param_fs_backgroundColor",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.myLocationColor,
        "param_fs_myLocationColor",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.myLocation,
        "param_fs_myLocation",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.myDirection,
        "param_fs_myDirection",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.windParticleGrid,
        "param_fs_windParticleGrid",
        GlslVariableType::Uniform);
    if ((programFeatures & RenderingFeatures::Hillshade) > 0)
    {
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.fs.param.elevation_scale,
            "param_fs_elevation_scale",
            GlslVariableType::Uniform);
    }
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.hillshade,
        "param_fs_hillshade",
        GlslVariableType::Uniform);
    if ((programFeatures & RenderingFeatures::Grids) > 0)
    {
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.fs.param.gridParameters,
            "param_fs_gridParameters",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.fs.param.primaryGridColor,
            "param_fs_primaryGridColor",
            GlslVariableType::Uniform);
        ok = ok && lookup->lookupLocation(
            outRasterLayerTileProgram.fs.param.secondaryGridColor,
            "param_fs_secondaryGridColor",
            GlslVariableType::Uniform);
    }
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.worldCameraPosition,
        "param_fs_worldCameraPosition",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.mistConfiguration,
        "param_fs_mistConfiguration",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.mistColor,
        "param_fs_mistColor",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.shadowmap,
        "param_fs_shadowmap",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.shadowmapParameters,
        "param_fs_shadowmapParameters",
        GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(
        outRasterLayerTileProgram.fs.param.showShadows,
        "param_fs_showShadows",
        GlslVariableType::Uniform);
    outRasterLayerTileProgram.vs.param.rasterTileLayers.resize(numberOfLayersInBatch);
    outRasterLayerTileProgram.fs.param.rasterTileLayers.resize(numberOfLayersInBatch);
    for (auto layerIndex = 0u; layerIndex < numberOfLayersInBatch; layerIndex++)
    {
        // Vertex shader
        {
            auto layerStructName = QString::fromLatin1("param_vs_rasterTileLayer_%layerIndex%")
                .replace(QLatin1String("%layerIndex%"), QString::number(layerIndex));
            auto& layerStruct = outRasterLayerTileProgram.vs.param.rasterTileLayers[layerIndex];

            ok = ok && lookup->lookupLocation(
                layerStruct.txOffsetAndScale,
                layerStructName + ".txOffsetAndScale",
                GlslVariableType::Uniform);
        }

        // Fragment shader
        {
            auto layerStructName = QString::fromLatin1("param_fs_rasterTileLayer_%layerIndex%")
                .replace(QLatin1String("%layerIndex%"), QString::number(layerIndex));
            auto& layerStruct = outRasterLayerTileProgram.fs.param.rasterTileLayers[layerIndex];

            ok = ok && lookup->lookupLocation(
                layerStruct.transitionPhase,
                layerStructName + ".transitionPhase",
                GlslVariableType::Uniform);
            ok = ok && lookup->lookupLocation(
                layerStruct.texOffsetAndScale,
                layerStructName + ".texOffsetAndScale",
                GlslVariableType::Uniform);
            ok = ok && lookup->lookupLocation(
                layerStruct.texelSize,
                layerStructName + ".texelSize",
                GlslVariableType::Uniform);
            ok = ok && lookup->lookupLocation(
                layerStruct.isPremultipliedAlpha,
                layerStructName + ".isPremultipliedAlpha",
                GlslVariableType::Uniform);
            ok = ok && lookup->lookupLocation(
                layerStruct.opacityFactor,
                layerStructName + ".opacityFactor",
                GlslVariableType::Uniform);
            ok = ok && lookup->lookupLocation(
                layerStruct.sampler,
                layerStructName + ".sampler",
                GlslVariableType::Uniform);
        }
    }

    if (!ok)
    {
        glDeleteProgram(outRasterLayerTileProgram.id);
        GL_CHECK_RESULT;

        outRasterLayerTileProgram.id = 0;
    }

    return ok;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::renderRasterLayersBatch(
    const Ref<PerTileBatchedLayers>& batch,
    AlphaChannelType& currentAlphaChannelType,
    GLname& lastUsedProgram,
    const QMap<ZoomLevel, QSet<TileId>>& elevatedTiles,
    const bool isHighDetail,
    const bool withElevation,
    const bool blendingEnabled,
    const ShadowMode shadowMode,
    const ZoomLevel zoomLevel,
    const int64_t frameTimeMs)
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glUniformMatrix4fv);
    GL_CHECK_PRESENT(glUniform1f);
    GL_CHECK_PRESENT(glUniform2f);
    GL_CHECK_PRESENT(glUniform3i);
    GL_CHECK_PRESENT(glUniform2fv);
    GL_CHECK_PRESENT(glUniform3f);
    GL_CHECK_PRESENT(glUniform4i);
    GL_CHECK_PRESENT(glUniform4f);
    GL_CHECK_PRESENT(glActiveTexture);
    GL_CHECK_PRESENT(glEnableVertexAttribArray);
    GL_CHECK_PRESENT(glVertexAttribPointer);
    GL_CHECK_PRESENT(glDisableVertexAttribArray);

    const auto& currentConfiguration = getCurrentConfiguration();
    const auto& internalState = getInternalState();

    const auto batchedLayersCount = batch->layers.size();
    const auto elevationDataSamplerIndex = batchedLayersCount;
    auto subtilesPerTile = batch->layers.first()->resourcesInGPU.size();

    GL_PUSH_GROUP_MARKER(QStringLiteral("%1x%2@%3").arg(batch->tileId.x).arg(batch->tileId.y).arg(zoomLevel));

    // Activate proper program depending on number of captured layers
    const bool withHillshade = currentState.elevationDataProvider
        && currentState.elevationConfiguration.visualizationStyle != ElevationConfiguration::VisualizationStyle::None
        && currentState.elevationConfiguration.visualizationAlpha > 0.0f;
    const bool withGrids = currentState.gridConfiguration.primaryGrid || currentState.gridConfiguration.secondaryGrid;
    const auto programFeatures = (withHillshade ? static_cast<int>(RenderingFeatures::Hillshade) : 0)
        | (withGrids ? static_cast<int>(RenderingFeatures::Grids) : 0);
    const auto wasActivated = activateRasterLayersProgram(
        batchedLayersCount,
        programFeatures,
        elevationDataSamplerIndex,
        lastUsedProgram,
        shadowMode,
        zoomLevel);
    const auto& program = _rasterLayerTilePrograms[batchedLayersCount][programFeatures];
    const auto& vao = _rasterTileVAOs[batchedLayersCount][programFeatures];

    // Set tile coordinates
    const auto tileIdN = Utilities::normalizeTileId(batch->tileId, zoomLevel);

    // Fit whole particle cells in each tile so both sides of an edge use the same grid.
    const auto cellsPerTile = std::max(1, qRound(internalState.referenceTileSizeOnScreenInPixels / _particleSize));
    const auto packedTile = (tileIdN.x & 255) | ((tileIdN.y & 255) << 8);
    const auto tileMask = static_cast<int>(std::min((1u << zoomLevel) - 1u, 255u));
    glUniform3i(program.fs.param.windParticleGrid,
        packedTile,
        tileMask,
        cellsPerTile);
    GL_CHECK_RESULT;

    const auto zoomShift = MaxZoomLevel - zoomLevel;
    const PointI tile31(tileIdN.x << zoomShift, tileIdN.y << zoomShift);
    auto tileSize31 = 1u << zoomShift;
    bool isOverX = tileSize31 + static_cast<uint32_t>(tile31.x) > INT32_MAX;
    bool isOverY = tileSize31 + static_cast<uint32_t>(tile31.y) > INT32_MAX;
    PointI nextTile31(isOverX ? INT32_MAX : tile31.x + tileSize31, isOverY ? INT32_MAX : tile31.y + tileSize31);
    PointI nextTile31N(isOverX ? 0 : nextTile31.x, isOverY ? 0 : nextTile31.y);

    // Calculate world coordinates and normal vectors of tile on globe
    const auto globeTileTLnv = internalState.mGlobeRotationPrecise * Utilities::getGlobeRadialVector(tile31);
    auto globeTileTL = globeTileTLnv * internalState.globeRadius;
    globeTileTL.y -= internalState.globeRadius;
    const auto globeTileTRnv =
        internalState.mGlobeRotationPrecise * Utilities::getGlobeRadialVector(PointI(nextTile31N.x, tile31.y));
    auto globeTileTR = globeTileTRnv * internalState.globeRadius;
    globeTileTR.y -= internalState.globeRadius;
    const auto globeTileBLnv =
        internalState.mGlobeRotationPrecise * Utilities::getGlobeRadialVector(PointI(tile31.x, nextTile31N.y));
    auto globeTileBL = globeTileBLnv * internalState.globeRadius;
    globeTileBL.y -= internalState.globeRadius;
    const auto globeTileBRnv =
        internalState.mGlobeRotationPrecise * Utilities::getGlobeRadialVector(nextTile31N);
    auto globeTileBR = globeTileBRnv * internalState.globeRadius;
    globeTileBR.y -= internalState.globeRadius;
    glUniform3f(program.vs.param.globeTileTL,
        static_cast<float>(globeTileTL.x),
        static_cast<float>(globeTileTL.y),
        static_cast<float>(globeTileTL.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileTR,
        static_cast<float>(globeTileTR.x),
        static_cast<float>(globeTileTR.y),
        static_cast<float>(globeTileTR.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileBL,
        static_cast<float>(globeTileBL.x),
        static_cast<float>(globeTileBL.y),
        static_cast<float>(globeTileBL.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileBR,
        static_cast<float>(globeTileBR.x),
        static_cast<float>(globeTileBR.y),
        static_cast<float>(globeTileBR.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileTLnv,
        static_cast<float>(globeTileTLnv.x),
        static_cast<float>(globeTileTLnv.y),
        static_cast<float>(globeTileTLnv.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileTRnv,
        static_cast<float>(globeTileTRnv.x),
        static_cast<float>(globeTileTRnv.y),
        static_cast<float>(globeTileTRnv.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileBLnv,
        static_cast<float>(globeTileBLnv.x),
        static_cast<float>(globeTileBLnv.y),
        static_cast<float>(globeTileBLnv.z));
    GL_CHECK_RESULT;
    glUniform3f(program.vs.param.globeTileBRnv,
        static_cast<float>(globeTileBRnv.x),
        static_cast<float>(globeTileBRnv.y),
        static_cast<float>(globeTileBRnv.z));
    GL_CHECK_RESULT;
    
    int elevatedSides = 0;
    bool withWaterfall = currentState.surfaceZoomLevel < ZoomLevel18;
    if (!currentState.flatEarth && withElevation)
    {
        // Encode special elevation on the edges of a tile if needed
        bool isUpperVisible = true;
        bool isLeftVisible = true;
        bool isLowerVisible = true;
        bool isRightVisible = true;
        const auto cameraPosition = glm::dvec3(internalState.worldCameraPosition);
        auto planeV = glm::cross(globeTileTLnv, cameraPosition - globeTileTL);
        if (glm::length(planeV) > 0.0)
        {
            const auto planeD = glm::dot(planeV, globeTileTL);
            isUpperVisible = glm::dot(planeV, globeTileTR) < planeD;
            isLeftVisible = glm::dot(planeV, globeTileBL) > planeD;
        }
        planeV = glm::cross(globeTileBRnv, cameraPosition - globeTileBR);
        if (glm::length(planeV) > 0.0)
        {
            const auto planeD = glm::dot(planeV, globeTileBR);
            isLowerVisible = glm::dot(planeV, globeTileBL) < planeD;
            isRightVisible = glm::dot(planeV, globeTileTR) > planeD;
        }
        const auto upperTileIdN = Utilities::normalizeTileId(TileId::fromXY(tileIdN.x, tileIdN.y - 1), zoomLevel);
        const auto leftTileIdN = Utilities::normalizeTileId(TileId::fromXY(tileIdN.x - 1, tileIdN.y), zoomLevel);
        const auto lowerTileIdN = Utilities::normalizeTileId(TileId::fromXY(tileIdN.x, tileIdN.y + 1), zoomLevel);
        const auto rightTileIdN = Utilities::normalizeTileId(TileId::fromXY(tileIdN.x + 1, tileIdN.y), zoomLevel);
        bool isOtherDetail;
        elevatedSides |= isNearElevatedTile(PointI(0, -1), upperTileIdN, elevatedTiles, zoomLevel, isOtherDetail)
            ? (isUpperVisible && isOtherDetail ? 3 : 0) : (isUpperVisible ? (withWaterfall ? 2 : 0) : 1);
        elevatedSides |= isNearElevatedTile(PointI(-1, 0), leftTileIdN, elevatedTiles, zoomLevel, isOtherDetail)
            ? (isLeftVisible && isOtherDetail ? 12 : 0) : (isLeftVisible ? (withWaterfall ? 8 : 0) : 4);
        elevatedSides |= isNearElevatedTile(PointI(0, 1), lowerTileIdN, elevatedTiles, zoomLevel, isOtherDetail)
            ? (isLowerVisible && isOtherDetail ? 48 : 0) : (isLowerVisible ? (withWaterfall ? 32 : 0) : 16);
        elevatedSides |= isNearElevatedTile(PointI(1, 0), rightTileIdN, elevatedTiles, zoomLevel, isOtherDetail)
            ? (isRightVisible && isOtherDetail ? 192 : 0) : (isRightVisible ? (withWaterfall ? 128 : 0) : 64);
    }

    int primaryZoom = 0;
    int secondaryZoom = 0;
    int zone = 0;

    if (withGrids)
    {
        const auto zoom = static_cast<int32_t>(zoomLevel);
        PointI minZoom(
            currentState.gridConfiguration.gridParameters[0].minZoom,
            currentState.gridConfiguration.gridParameters[1].minZoom);
        PointI maxZoomForFloat(
            currentState.gridConfiguration.gridParameters[0].maxZoomForFloat,
            currentState.gridConfiguration.gridParameters[1].maxZoomForFloat);
        PointI maxZoomForMixed(
            currentState.gridConfiguration.gridParameters[0].maxZoomForMixed,
            currentState.gridConfiguration.gridParameters[1].maxZoomForMixed);
        primaryZoom = zoom > maxZoomForFloat.x ? (zoom > maxZoomForMixed.x ? 3 : 2) : (zoom < minZoom.x ? 0 : 1);
        secondaryZoom = zoom > maxZoomForFloat.y ? (zoom > maxZoomForMixed.y ? 3 : 2) : (zoom < minZoom.y ? 0 : 1);
        zone = Utilities::getCodedZoneUTM(currentState.target31);

        auto refLonLat = currentState.gridConfiguration.getPrimaryGridReference(currentState.target31);
        PointI pointTR(nextTile31.x, tile31.y);
        PointI pointBL(tile31.x, nextTile31.y);
        auto refLonLatTL = currentState.gridConfiguration.getPrimaryGridReference(tile31);
        auto refLonLatBR = currentState.gridConfiguration.getPrimaryGridReference(nextTile31);
        auto refLonLatTR = currentState.gridConfiguration.getPrimaryGridReference(pointTR);
        auto refLonLatBL = currentState.gridConfiguration.getPrimaryGridReference(pointBL);
        auto isSmall = currentState.gridConfiguration.primaryGranularity != 0.0f
            || currentState.gridConfiguration.primaryGap <= 1.0f;
        if (!currentState.gridConfiguration.primaryGrid
            || zoomLevel < currentState.gridConfiguration.primaryMinZoomLevel
            || zoomLevel > currentState.gridConfiguration.primaryMaxZoomLevel
            || (primaryZoom > 2 && !isSmall)
            || (refLonLatTL != refLonLat && refLonLatBR != refLonLat
                && refLonLatTR != refLonLat && refLonLatBL != refLonLat))
            primaryZoom = 0;
        else
        {
            auto gridTileTL = currentState.gridConfiguration.getPrimaryGridLocation(tile31, &refLonLat);
            auto gridTileBR = currentState.gridConfiguration.getPrimaryGridLocation(nextTile31, &refLonLat);
            auto gridTileTR = currentState.gridConfiguration.getPrimaryGridLocation(pointTR, &refLonLat);
            auto gridTileBL = currentState.gridConfiguration.getPrimaryGridLocation(pointBL, &refLonLat);
            auto tileTX = getGridFractions(gridTileTL.x, gridTileTR.x);
            auto tileBX = getGridFractions(gridTileBL.x, gridTileBR.x);
            auto tileLY = getGridFractions(gridTileTL.y, gridTileBL.y);
            auto tileRY = getGridFractions(gridTileTR.y, gridTileBR.y);
            auto shiftX = getFloatShift(tileTX.x, tileTX.y, tileBX.x, tileBX.y);
            auto shiftY = getFloatShift(tileLY.x, tileLY.y, tileRY.x, tileRY.y);
            glUniform4f(program.vs.param.primaryGridTileTop,
                static_cast<float>(tileTX.x + shiftX.x),
                static_cast<float>(tileLY.x + shiftY.x),
                static_cast<float>(tileTX.y + shiftX.x),
                static_cast<float>(tileRY.x + shiftY.y));
            GL_CHECK_RESULT;
            glUniform4f(program.vs.param.primaryGridTileBot,
                static_cast<float>(tileBX.x + shiftX.y),
                static_cast<float>(tileLY.y + shiftY.x),
                static_cast<float>(tileBX.y + shiftX.y),
                static_cast<float>(tileRY.y + shiftY.y));
            GL_CHECK_RESULT;
        }

        refLonLat = currentState.gridConfiguration.getSecondaryGridReference(currentState.target31);
        refLonLatTL = currentState.gridConfiguration.getSecondaryGridReference(tile31);
        refLonLatBR = currentState.gridConfiguration.getSecondaryGridReference(nextTile31);
        refLonLatTR = currentState.gridConfiguration.getSecondaryGridReference(pointTR);
        refLonLatBL = currentState.gridConfiguration.getSecondaryGridReference(pointBL);
        isSmall = currentState.gridConfiguration.secondaryGranularity != 0.0f
            || currentState.gridConfiguration.secondaryGap <= 1.0f;
        if (!currentState.gridConfiguration.secondaryGrid
            || zoomLevel < currentState.gridConfiguration.secondaryMinZoomLevel
            || zoomLevel > currentState.gridConfiguration.secondaryMaxZoomLevel
            || (secondaryZoom > 2 && !isSmall)
            || (refLonLatTL != refLonLat && refLonLatBR != refLonLat
                && refLonLatTR != refLonLat && refLonLatBL != refLonLat))
            secondaryZoom = 0;
        else
        {
            auto gridTileTL = currentState.gridConfiguration.getSecondaryGridLocation(tile31, &refLonLat);
            auto gridTileBR = currentState.gridConfiguration.getSecondaryGridLocation(nextTile31, &refLonLat);
            auto gridTileTR = currentState.gridConfiguration.getSecondaryGridLocation(pointTR, &refLonLat);
            auto gridTileBL = currentState.gridConfiguration.getSecondaryGridLocation(pointBL, &refLonLat);
            auto tileTX = getGridFractions(gridTileTL.x, gridTileTR.x);
            auto tileBX = getGridFractions(gridTileBL.x, gridTileBR.x);
            auto tileLY = getGridFractions(gridTileTL.y, gridTileBL.y);
            auto tileRY = getGridFractions(gridTileTR.y, gridTileBR.y);
            auto shiftX = getFloatShift(tileTX.x, tileTX.y, tileBX.x, tileBX.y);
            auto shiftY = getFloatShift(tileLY.x, tileLY.y, tileRY.x, tileRY.y);
            glUniform4f(program.vs.param.secondaryGridTileTop,
                static_cast<float>(tileTX.x + shiftX.x),
                static_cast<float>(tileLY.x + shiftY.x),
                static_cast<float>(tileTX.y + shiftX.x),
                static_cast<float>(tileRY.x + shiftY.y));
            GL_CHECK_RESULT;
            glUniform4f(program.vs.param.secondaryGridTileBot,
                static_cast<float>(tileBX.x + shiftX.y),
                static_cast<float>(tileLY.y + shiftY.x),
                static_cast<float>(tileBX.y + shiftX.y),
                static_cast<float>(tileRY.y + shiftY.y));
            GL_CHECK_RESULT;
        }
    }

    glUniform4i(program.vs.param.tileCoords31,
        tile31.x,
        tile31.y,
        static_cast<int>((1u << zoomShift) / (AtlasMapRenderer::HeixelsPerTileSide - 1u)),
        zone << 12 | secondaryZoom << 10 | primaryZoom << 8 | elevatedSides);
    GL_CHECK_RESULT;

    // Set tile coordinates offset
    const auto tileId = Utilities::getTileId(currentState.target31, zoomLevel);
    glUniform2f(program.vs.param.tileCoordsOffset,
        batch->tileId.x - tileId.x,
        batch->tileId.y - tileId.y);
    GL_CHECK_RESULT;

    // Subtile factors to apply raster/elevation resources of different size
    int subtileRasterFactor = 1;
    int subtileElevationFactor = 1;

    // Configure elevation data
    bool useElevation = false;
    const auto elevationResources = batch->elevationResourcesInGPU;
    auto tileSize = static_cast<double>(AtlasMapRenderer::TileSize3D * (1 << currentState.zoomLevel - zoomLevel));
    const auto upperMetersPerUnit = currentState.flatEarth ?
        Utilities::getMetersPerTileUnit(zoomLevel, tileIdN.y, tileSize) : internalState.metersPerUnit;
    const auto lowerMetersPerUnit = currentState.flatEarth ?
        Utilities::getMetersPerTileUnit(zoomLevel, tileIdN.y + 1, tileSize) : internalState.metersPerUnit;
    float zScaleFactor = 0.0f;
    float dataScaleFactor = 0.0f;
    if (withElevation && currentState.elevationDataProvider && elevationResources && !elevationResources->empty())
    {
        const auto subtilesCount = batch->elevationResourcesInGPU->size();
        if (subtilesCount > subtilesPerTile)
        {
            subtileRasterFactor = subtilesCount / subtilesPerTile;
            subtilesPerTile = subtilesCount;
        }
        else if (subtilesCount < subtilesPerTile)
            subtileElevationFactor = subtilesPerTile / subtilesCount;
        zScaleFactor = currentState.elevationConfiguration.zScaleFactor;
        dataScaleFactor = currentState.elevationConfiguration.dataScaleFactor;
        useElevation = true;
    }

    // Shader expects blending to be premultiplied, since output color of fragment shader is premultiplied by alpha
    if (currentAlphaChannelType != AlphaChannelType::Premultiplied)
    {
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        GL_CHECK_RESULT;

        currentAlphaChannelType = AlphaChannelType::Premultiplied;
    }

    // Indicate the last batch to enable elevation colouring in shader
    glUniform1f(program.fs.param.lastBatch, batch->lastBatch ? 1.0f : 0.0f);
    GL_CHECK_RESULT;

    // Fragment shader needs to know if it's drawing on top of previous layers or the background
    glUniform1f(program.fs.param.blendingEnabled, (blendingEnabled ? 1.0f : 0.0f));
    GL_CHECK_RESULT;

    bool shouldElevate = withElevation && currentState.elevationDataProvider
        && elevatedTiles.value(zoomLevel).contains(tileIdN);

    const auto zoomDelta = std::max(0, currentState.zoomLevel - _particleConstantSpeedMinZoom);
    const auto windParticleSpeedFactor = _particleSpeedFactor / (1u << zoomDelta);

    // Perform rendering of exact-scale, overscale and underscale cases. All cases support batching
    const auto indicesPerSubtile = _rasterTileIndicesCount / subtilesPerTile;
    for (auto subtileIndex = 0; subtileIndex < subtilesPerTile; subtileIndex++)
    {
        bool hasElevation = false;
        if (useElevation)
        {
            const auto& elevationResource = (*elevationResources)[subtileIndex / subtileElevationFactor];
            if (elevationResource->resourceInGPU)
            {
                hasElevation = true;
                configureElevationData(elevationResource->resourceInGPU, program,
                    elevationResource->tileIdN,
                    elevationResource->zoomLevel,
                    elevationResource->texCoordsOffset,
                    elevationResource->texCoordsScale,
                    elevationResource->tileSize,
                    elevationDataSamplerIndex);
            }
            else
                cancelElevation(program, elevationDataSamplerIndex);
        }

        // Missing subtiles must not sample an unbound heightmap or advertise hillshade angles.
        glUniform4f(program.vs.param.elevation_scale,
            (float)upperMetersPerUnit,
            (float)lowerMetersPerUnit,
            zScaleFactor,
            hasElevation ? dataScaleFactor : 0.0f);
        GL_CHECK_RESULT;
        glUniform1f(program.vs.param.displacementScale,
            currentState.elevationConfiguration.displacementScaleFactor);
        GL_CHECK_RESULT;
        if (withHillshade)
        {
            glUniform1f(program.fs.param.elevation_scale, hasElevation ? dataScaleFactor : 0.0f);
            GL_CHECK_RESULT;
        }
        glUniform1f(program.fs.param.showShadows, hasElevation || !shouldElevate ? 1.0f : 0.0f);
        GL_CHECK_RESULT;

        for (int layerIndexInBatch = 0; layerIndexInBatch < batchedLayersCount; layerIndexInBatch++)
        {
            const auto& layer = batch->layers[layerIndexInBatch];
            const auto samplerIndex = layerIndexInBatch;

            const auto& perTile_vs = program.vs.param.rasterTileLayers[layerIndexInBatch];
            const auto& perTile_fs = program.fs.param.rasterTileLayers[layerIndexInBatch];

            const auto citMapLayerConfiguration = currentState.mapLayersConfigurations.constFind(layer->layerIndex);
            if (citMapLayerConfiguration == currentState.mapLayersConfigurations.cend() ||
                layer->layerIndex == currentState.mapLayersProviders.firstKey())
            {
                glUniform1f(perTile_fs.opacityFactor, 1.0f);
                GL_CHECK_RESULT;
            }
            else
            {
                const auto& layerConfiguration = *citMapLayerConfiguration;
                glUniform1f(perTile_fs.opacityFactor, layerConfiguration.opacityFactor);
                GL_CHECK_RESULT;
            }

            glActiveTexture(GL_TEXTURE0 + samplerIndex);
            GL_CHECK_RESULT;

            bool withWindAnimation = false;
            const auto& batchedResourceInGPU = layer->resourcesInGPU[subtileIndex / subtileRasterFactor];
            switch (gpuAPI->getGpuResourceAlphaChannelType(batchedResourceInGPU->resourceInGPU))
            {
                case AlphaChannelType::Opaque:
                    withWindAnimation = true;
                case AlphaChannelType::Premultiplied:
                    glUniform1f(perTile_fs.isPremultipliedAlpha, 1.0f);
                    GL_CHECK_RESULT;
                    break;
                case AlphaChannelType::Straight:
                    glUniform1f(perTile_fs.isPremultipliedAlpha, 0.0f);
                    GL_CHECK_RESULT;
                    break;
                default:
                    break;
            }

            // Calculate texture part-to-part transition phase
            auto dateTimePrevious = batchedResourceInGPU->resourceInGPU->dateTimePrevious;
            auto dateTimeNext = batchedResourceInGPU->resourceInGPU->dateTimeNext;
            auto dateTimeStep = dateTimeNext - dateTimePrevious;
            auto step = static_cast<double>(dateTimeStep);
            float transitionTime = static_cast<float>(step / 1000.0); // Transition time in seconds
            float transitionStage = -1.0; // If no transition is needed
            float animationStage = -1.0f; // If no animation is needed
            if (dateTimeStep > 0)
            {
                if (currentState.dateTime <= dateTimePrevious)
                    transitionStage = 0.0f;
                else if (currentState.dateTime >= dateTimeNext)
                    transitionStage = 1.0f;
                else
                {
                    transitionStage =
                        static_cast<float>(static_cast<double>(currentState.dateTime - dateTimePrevious) / step);
                }
                if (withWindAnimation)
                {
                    const auto realTimeStage = static_cast<double>(frameTimeMs % dateTimeStep)
                        / (step * 10.0) * _particleCycleTime;
                    animationStage = static_cast<float>((realTimeStage - qFloor(realTimeStage)) * 10.0);
                    if (animationStage >= 10.0f)
                        animationStage = 9.999999f;
                    invalidateFrame();
                }
            }

            glUniform4f(perTile_fs.transitionPhase,
                transitionStage,
                transitionTime,
                animationStage,
                windParticleSpeedFactor);
            GL_CHECK_RESULT;

            auto texelSize = gpuAPI->getGpuResourceTexelSize(batchedResourceInGPU->resourceInGPU);
            glUniform1f(perTile_fs.texelSize, texelSize);
            GL_CHECK_RESULT;

            glBindTexture(GL_TEXTURE_2D,
                static_cast<GLuint>(reinterpret_cast<intptr_t>(batchedResourceInGPU->resourceInGPU->refInGPU)));
            GL_CHECK_RESULT;

            gpuAPI->applyTextureBlockToTexture(GL_TEXTURE_2D, GL_TEXTURE0 + samplerIndex);

            if (batchedResourceInGPU->resourceInGPU->type == GPUAPI::ResourceInGPU::Type::SlotOnAtlasTexture)
            {
                const auto tileOnAtlasTexture =
                    std::static_pointer_cast<const GPUAPI::SlotOnAtlasTextureInGPU>(batchedResourceInGPU->resourceInGPU);
                const auto rowIndex = tileOnAtlasTexture->slotIndex / tileOnAtlasTexture->atlasTexture->slotsPerSide;
                const auto colIndex = tileOnAtlasTexture->slotIndex - rowIndex * tileOnAtlasTexture->atlasTexture->slotsPerSide;
                const auto tileSizeN = tileOnAtlasTexture->atlasTexture->tileSizeN;
                const auto tilePaddingN = tileOnAtlasTexture->atlasTexture->tilePaddingN;
                const auto nSizeInAtlas = tileSizeN - 2.0f * tilePaddingN;
                PointF texCoordsOffset(
                    colIndex * tileSizeN + tilePaddingN,
                    rowIndex * tileSizeN + tilePaddingN);

                texCoordsOffset += batchedResourceInGPU->texCoordsOffset * nSizeInAtlas;
                const auto texCoordsScale = batchedResourceInGPU->texCoordsScale * nSizeInAtlas;

                glUniform4f(perTile_vs.txOffsetAndScale,
                    texCoordsOffset.x,
                    texCoordsOffset.y,
                    texCoordsScale.x,
                    texCoordsScale.y);
                GL_CHECK_RESULT;

                glUniform4f(perTile_fs.texOffsetAndScale,
                    texCoordsOffset.x,
                    texCoordsOffset.y,
                    texCoordsScale.x,
                    texCoordsScale.y);
                GL_CHECK_RESULT;
            }
            else // if (batchedResourceInGPU->resourceInGPU->type == GPUAPI::ResourceInGPU::Type::Texture)
            {
                const auto& texture = std::static_pointer_cast<const GPUAPI::TextureInGPU>(batchedResourceInGPU->resourceInGPU);

                glUniform4f(perTile_vs.txOffsetAndScale,
                    batchedResourceInGPU->texCoordsOffset.x,
                    batchedResourceInGPU->texCoordsOffset.y,
                    batchedResourceInGPU->texCoordsScale.x,
                    batchedResourceInGPU->texCoordsScale.y);
                GL_CHECK_RESULT;

                glUniform4f(perTile_fs.texOffsetAndScale,
                    batchedResourceInGPU->texCoordsOffset.x,
                    batchedResourceInGPU->texCoordsOffset.y,
                    batchedResourceInGPU->texCoordsScale.x,
                    batchedResourceInGPU->texCoordsScale.y);
                GL_CHECK_RESULT;
            }
        }      
        // Perform drawing of a subtile
        glDrawElements(
            GL_TRIANGLES,
            indicesPerSubtile,
            GL_UNSIGNED_SHORT,
            reinterpret_cast<const void*>(sizeof(uint16_t) * indicesPerSubtile * subtileIndex));
        GL_CHECK_RESULT;
    }

    // Unbind textures from texture samplers, that were used
    const auto usedSamplersCount = batchedLayersCount + 1;
    for (int samplerIndex = 0; samplerIndex < usedSamplersCount; samplerIndex++)
    {
        glActiveTexture(GL_TEXTURE0 + samplerIndex);
        GL_CHECK_RESULT;

        glBindTexture(GL_TEXTURE_2D, 0);
        GL_CHECK_RESULT;
    }

    // Unbind any binded buffer
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    GL_CHECK_RESULT;

    GL_POP_GROUP_MARKER;

    return true;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::activateRasterLayersProgram(
    const unsigned int numberOfLayersInBatch,
    const int programFeatures,
    const int elevationDataSamplerIndex,
    GLname& lastUsedProgram,
    const ShadowMode shadowMode,
    const ZoomLevel zoomLevel)
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glUseProgram);
    GL_CHECK_PRESENT(glUniformMatrix4fv);
    GL_CHECK_PRESENT(glUniformMatrix3fv);
    GL_CHECK_PRESENT(glUniform1f);
    GL_CHECK_PRESENT(glUniform1i);
    GL_CHECK_PRESENT(glUniform2f);
    GL_CHECK_PRESENT(glUniform2fv);
    GL_CHECK_PRESENT(glUniform4f);
    GL_CHECK_PRESENT(glUniform4fv);

    const auto& currentConfiguration = getCurrentConfiguration();
    const auto& internalState = getInternalState();

    const bool forShadowmap = shadowMode == ShadowMode::Build;
    const bool withHillshade = currentState.elevationDataProvider
        && currentState.elevationConfiguration.visualizationStyle != ElevationConfiguration::VisualizationStyle::None
        && currentState.elevationConfiguration.visualizationAlpha > 0.0f;
    const bool withGrids = currentState.gridConfiguration.primaryGrid || currentState.gridConfiguration.secondaryGrid;
    const auto& program = _rasterLayerTilePrograms[numberOfLayersInBatch][programFeatures];
    const auto& vao = _rasterTileVAOs[numberOfLayersInBatch][programFeatures];

    if (lastUsedProgram == program.id)
        return false;

    GL_PUSH_GROUP_MARKER(QString("use '%1-batched-raster-map-layers' program").arg(numberOfLayersInBatch));

    // Set symbol VAO
    gpuAPI->useVAO(vao);

    // Activate program
    glUseProgram(program.id);
    GL_CHECK_RESULT;

    // Set matrices
    glUniformMatrix4fv(program.vs.param.mPerspectiveProjectionView, 1, GL_FALSE, glm::value_ptr(
        forShadowmap ? internalState.mDirectSunlightProjection : internalState.mPerspectiveProjectionView));
    GL_CHECK_RESULT;

    // Configure the common shadowmap on a texture unit after the raster layers and elevation data.
    const auto shadowmapTexture = gpuAPI->getShadowmapDepthTexture();
    const auto shadowmapResolution = gpuAPI->getShadowmapResolution();
    const bool withShadows = shadowMode == ShadowMode::Use
        && currentState.castSunShadows && shadowmapTexture != 0 && shadowmapResolution > 0;
    const auto sunlightProjection = withShadows ? internalState.mDirectSunlightProjection : glm::mat4(1.0f);
    glUniformMatrix4fv(program.vs.param.mDirectSunlightProjection, 1, GL_FALSE, glm::value_ptr(sunlightProjection));
    GL_CHECK_RESULT;
    const auto shadowmapSamplerIndex = elevationDataSamplerIndex + 1;
    glUniform1i(program.fs.param.shadowmap, shadowmapSamplerIndex);
    GL_CHECK_RESULT;
    glUniform3f(program.fs.param.shadowmapParameters,
        forShadowmap ? 1.0f : 0.0f,
        withShadows ? 1.0f / shadowmapResolution : 1.0f,
        currentState.map3DObjectsProvider ? renderer->get3DBuildingsAlpha() : 0.0f);
    GL_CHECK_RESULT;
    glActiveTexture(GL_TEXTURE0 + shadowmapSamplerIndex);
    GL_CHECK_RESULT;
    glBindTexture(GL_TEXTURE_2D, withShadows ? shadowmapTexture : 0);
    GL_CHECK_RESULT;
    if (withShadows)
    {
        gpuAPI->setTextureBlockSampler(GL_TEXTURE0 + shadowmapSamplerIndex, GPUAPI_OpenGL::SamplerType::DepthBuffer);
        gpuAPI->applyTextureBlockToTexture(GL_TEXTURE_2D, GL_TEXTURE0 + shadowmapSamplerIndex);
    }

    // Scale the result
    glUniform4f(program.vs.param.resultScale,
        1.0f,
        currentState.flip ? -1.0f : 1.0f,
        1.0f,
        1.0f);
    GL_CHECK_RESULT;

    // Set globe positioning matrix
    glUniformMatrix3fv(program.vs.param.mGlobeRotation,
        1, GL_FALSE, glm::value_ptr(internalState.mGlobeRotationWithRadius));
    GL_CHECK_RESULT;

    // Set center offset
    PointF offsetInTileN;
    Utilities::getTileId(currentState.target31, zoomLevel, &offsetInTileN);
    glUniform2f(program.vs.param.targetInTilePosN, offsetInTileN.x, offsetInTileN.y);
    GL_CHECK_RESULT;

    // Set tile and globe sizes
    glUniform3f(program.vs.param.objectSizes,
        AtlasMapRenderer::TileSize3D * (1 << currentState.zoomLevel - zoomLevel),
        static_cast<float>(internalState.globeRadius),
        currentState.flatEarth ? -1.0f : (currentState.zoomLevel < ZoomLevel9 ? 1.0f : 0.0f));
    GL_CHECK_RESULT;

    if (gpuAPI->isSupported_textureLod)
    {
        // Set distance from camera to target
        glUniform1f(program.vs.param.distanceFromCameraToTarget, internalState.distanceFromCameraToTarget);
        GL_CHECK_RESULT;

        // Set normalized [0.0 .. 1.0] angle of camera elevation
        glUniform1f(program.vs.param.cameraElevationAngleN, currentState.elevationAngle / 90.0f);
        GL_CHECK_RESULT;

        // Set position of camera in ground place
        glUniform2fv(program.vs.param.groundCameraPosition, 1, glm::value_ptr(internalState.groundCameraPosition));
        GL_CHECK_RESULT;

        // Set scale to retain projected size
        glUniform1f(program.vs.param.scaleToRetainProjectedSize, internalState.scaleToRetainProjectedSize);
        GL_CHECK_RESULT;
    }

    const auto zenith = glm::radians(currentState.sunAngle);
    const auto azimuth = glm::radians(currentState.sunAzimuth);
    const auto cosZenith = qCos(zenith);
    glUniform4f(program.fs.param.hillshade,
        -qSin(azimuth) * cosZenith,
        -qSin(zenith),
        qCos(azimuth) * cosZenith,
        withHillshade ? currentState.elevationConfiguration.visualizationAlpha : 0.0f);
    GL_CHECK_RESULT;

    glUniform4f(program.fs.param.backgroundColor,
        currentState.backgroundColor.r,
        currentState.backgroundColor.g,
        currentState.backgroundColor.b,
        1.0f);
    GL_CHECK_RESULT;

    // Set color, location and size of accuracy circle
    glUniform4f(program.fs.param.myLocationColor,
        currentState.myLocationColor.r,
        currentState.myLocationColor.g,
        currentState.myLocationColor.b,
        currentState.myLocationColor.a);
    GL_CHECK_RESULT;
    glUniform4f(program.fs.param.myLocation,
        myLocation.x,
        myLocation.y,
        myLocation.z,
        myLocationRadius);
    GL_CHECK_RESULT;

    // Set direction and radius of heading sector
    glUniform4f(program.fs.param.myDirection,
        headingDirection.x,
        headingDirection.y,
        headingDirection.z,
        headingRadius);
    GL_CHECK_RESULT;

    // Set parameters for grids
    if (withGrids)
    {
        bool isGlobalGrid = currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::WGS84
            || currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::UTM
            || currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::MGRS
            || currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::Mercator;
        glUniform4f(program.vs.param.primaryGridAxisX,
            currentState.gridConfiguration.gridParameters[0].factorX1,
            currentState.gridConfiguration.gridParameters[0].factorX2,
            currentState.gridConfiguration.gridParameters[0].factorX3,
            currentState.gridConfiguration.gridParameters[0].offsetX);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridAxisY,
            currentState.gridConfiguration.gridParameters[0].factorY1,
            currentState.gridConfiguration.gridParameters[0].factorY2,
            currentState.gridConfiguration.gridParameters[0].factorY3,
            currentState.gridConfiguration.gridParameters[0].offsetY);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridRefLonLat,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].refLonLat.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].refLonLat.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].scaleFactor),
            isGlobalGrid ? 1.0f : 0.0f);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridBounds,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].lonBounds.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].lonBounds.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].latBounds.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].latBounds.y));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridConstants,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].semiMajorAxisAndInverseFlattening.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].semiMajorAxisAndInverseFlattening.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].falseEastingAndNorthing.x / 100.0),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].falseEastingAndNorthing.y / 100.0));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridParams,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants1.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants1.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants1.z),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants1.w));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridExtraParams,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants2.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants2.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants2.z),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].constants2.w));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridHelmertTranslations,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertTranslations.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertTranslations.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertTranslations.z),
            currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::HOMV2 ? 4.0f
                : (currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::OSTEREO ? 3.0f
                : (currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::TM ? 2.0f
                : (currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::UTM
                    || currentState.gridConfiguration.primaryProjection == GridConfiguration::Projection::MGRS ? 1.0f
                        : 0.0f))));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.primaryGridHelmertRotations,
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertRotations.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertRotations.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertRotations.z),
            static_cast<float>(currentState.gridConfiguration.gridParameters[0].helmertScale));
        GL_CHECK_RESULT;
        isGlobalGrid = currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::WGS84
            || currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::UTM
            || currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::MGRS
            || currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::Mercator;
        glUniform4f(program.vs.param.secondaryGridAxisX,
            currentState.gridConfiguration.gridParameters[1].factorX1,
            currentState.gridConfiguration.gridParameters[1].factorX2,
            currentState.gridConfiguration.gridParameters[1].factorX3,
            currentState.gridConfiguration.gridParameters[1].offsetX);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridAxisY,
            currentState.gridConfiguration.gridParameters[1].factorY1,
            currentState.gridConfiguration.gridParameters[1].factorY2,
            currentState.gridConfiguration.gridParameters[1].factorY3,
            currentState.gridConfiguration.gridParameters[1].offsetY);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridRefLonLat,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].refLonLat.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].refLonLat.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].scaleFactor),
            isGlobalGrid ? 1.0f : 0.0f);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridBounds,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].lonBounds.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].lonBounds.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].latBounds.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].latBounds.y));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridConstants,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].semiMajorAxisAndInverseFlattening.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].semiMajorAxisAndInverseFlattening.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].falseEastingAndNorthing.x / 100.0),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].falseEastingAndNorthing.y / 100.0));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridParams,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants1.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants1.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants1.z),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants1.w));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridExtraParams,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants2.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants2.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants2.z),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].constants2.w));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridHelmertTranslations,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertTranslations.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertTranslations.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertTranslations.z),
            currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::HOMV2 ? 4.0f
                : (currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::OSTEREO ? 3.0f
                : (currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::TM ? 2.0f
                : (currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::UTM
                    || currentState.gridConfiguration.secondaryProjection == GridConfiguration::Projection::MGRS ? 1.0f
                        : 0.0f))));
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.secondaryGridHelmertRotations,
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertRotations.x),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertRotations.y),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertRotations.z),
            static_cast<float>(currentState.gridConfiguration.gridParameters[1].helmertScale));
        GL_CHECK_RESULT;
        float minVisualZoom;
        const auto minZoomLevel = renderer->getMinZoomLimit(currentState, PointI(0, INT32_MAX / 2 + 1), minVisualZoom);
        auto currentGaps = currentState.gridConfiguration.getCurrentGaps(
            currentState.target31, qMax(currentState.surfaceZoomLevel, minZoomLevel));
        auto density = renderer->getSetupOptions().displayDensityFactor;
        glUniform4f(program.fs.param.gridParameters,
            static_cast<float>(currentGaps.x),
            currentState.gridConfiguration.primaryThickness * density / 2.0f,
            static_cast<float>(currentGaps.y),
            currentState.gridConfiguration.secondaryThickness * density / 2.0f);
        GL_CHECK_RESULT;
        glUniform4f(program.fs.param.primaryGridColor,
            currentState.gridConfiguration.primaryColor.r,
            currentState.gridConfiguration.primaryColor.g,
            currentState.gridConfiguration.primaryColor.b,
            currentState.gridConfiguration.primaryColor.a);
        GL_CHECK_RESULT;
        glUniform4f(program.fs.param.secondaryGridColor,
            currentState.gridConfiguration.secondaryColor.r,
            currentState.gridConfiguration.secondaryColor.g,
            currentState.gridConfiguration.secondaryColor.b,
            currentState.gridConfiguration.secondaryColor.a);
        GL_CHECK_RESULT;
    }

    // Set camera position for mist calculations
    glUniform4f(program.fs.param.worldCameraPosition,
        internalState.worldCameraPosition.x,
        internalState.worldCameraPosition.y,
        internalState.worldCameraPosition.z,
        internalState.factorOfDistance);
    GL_CHECK_RESULT;

    // Set mist parameters
    glm::vec2 leftDirection = (internalState.mAzimuthInv * glm::vec4(1.0f, 0.0f, 0.0f, 1.0f)).xz();
    glUniform4f(program.fs.param.mistConfiguration,
        leftDirection.x,
        leftDirection.y,
        internalState.distanceFromCameraToFog,
        internalState.distanceFromTargetToFog);
    GL_CHECK_RESULT;
    glUniform4f(program.fs.param.mistColor,
        currentState.fogColor.r,
        currentState.fogColor.g,
        currentState.fogColor.b,
        currentState.flatEarth ? 1.0f : internalState.fogShiftFactor);
    GL_CHECK_RESULT;

    // Configure samplers
    auto bitmapTileSamplerType = GPUAPI_OpenGL::SamplerType::BitmapTile_Bilinear;
    if (gpuAPI->isSupported_textureLod)
    {
        switch (currentConfiguration.texturesFilteringQuality)
        {
            case TextureFilteringQuality::Good:
                bitmapTileSamplerType = GPUAPI_OpenGL::SamplerType::BitmapTile_BilinearMipmap;
                break;
            case TextureFilteringQuality::Best:
                bitmapTileSamplerType = GPUAPI_OpenGL::SamplerType::BitmapTile_TrilinearMipmap;
                break;
        }
    }
    for (auto layerIndexInBatch = 0u; layerIndexInBatch < numberOfLayersInBatch; layerIndexInBatch++)
    {
        const auto samplerIndex = layerIndexInBatch;

        glActiveTexture(GL_TEXTURE0 + samplerIndex);
        GL_CHECK_RESULT;

        glUniform1i(program.fs.param.rasterTileLayers[layerIndexInBatch].sampler, samplerIndex);
        GL_CHECK_RESULT;

        gpuAPI->setTextureBlockSampler(GL_TEXTURE0 + samplerIndex, bitmapTileSamplerType);
    }
    glActiveTexture(GL_TEXTURE0 + elevationDataSamplerIndex);
    GL_CHECK_RESULT;

    glUniform1i(program.vs.param.elevation_dataSampler, elevationDataSamplerIndex);
    GL_CHECK_RESULT;

    gpuAPI->setTextureBlockSampler(GL_TEXTURE0 + elevationDataSamplerIndex, GPUAPI_OpenGL::SamplerType::ElevationDataTile);

    lastUsedProgram = program.id;

    GL_POP_GROUP_MARKER;

    return true;
}

std::shared_ptr<const OsmAnd::GPUAPI::ResourceInGPU> OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::captureLayerResource(
    const std::shared_ptr<const IMapRendererResourcesCollection>& resourcesCollection_,
    const TileId normalizedTileId,
    const ZoomLevel zoomLevel,
    MapRendererResourceState* const outState /*= nullptr*/)
{
    if (outState != nullptr)
        *outState = MapRendererResourceState::Unknown;

    const auto& resourcesCollection =
        std::static_pointer_cast<const MapRendererTiledResourcesCollection::Snapshot>(resourcesCollection_);

    // Obtain tile entry by normalized tile coordinates, since tile may repeat several times
    std::shared_ptr<MapRendererBaseTiledResource> resource_;
    if (resourcesCollection->obtainResource(normalizedTileId, zoomLevel, resource_))
    {
        const auto resource = std::static_pointer_cast<MapRendererRasterMapLayerResource>(resource_);

        // Check state and obtain GPU resource
        std::shared_ptr<const GPUAPI::ResourceInGPU> gpuResource;
        auto state = resource->getState();
        if (state == MapRendererResourceState::Uploaded
            || state == MapRendererResourceState::PreparingRenew
            || state == MapRendererResourceState::PreparedRenew
            || state == MapRendererResourceState::Outdated
            || state == MapRendererResourceState::Renewing
            || state == MapRendererResourceState::Updating
            || state == MapRendererResourceState::RequestedUpdate
            || state == MapRendererResourceState::ProcessingUpdate
            || state == MapRendererResourceState::ProcessingUpdateWhileRenewing
            || state == MapRendererResourceState::UpdatingCancelledWhileBeingProcessed)
        {
            // Capture GPU resource (if any)
            resource->captureResourceInGPU(gpuResource);

            if (outState != nullptr)
                *outState = state;
        }

        if (gpuResource
            && (gpuResource->dateTimeFirst == 0 || currentState.dateTime >= gpuResource->dateTimeFirst)
            && (gpuResource->dateTimeLast == 0 || currentState.dateTime <= gpuResource->dateTimeLast))
            return gpuResource;
        else if (outState != nullptr)
            *outState = resource->getState();
    }

    return nullptr;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::releaseRasterLayers(bool gpuContextLost)
{
    GL_CHECK_PRESENT(glDeleteProgram);

    _maxNumberOfRasterMapLayersInBatch = 0;

    releaseRasterTile(gpuContextLost);

    for (auto& rasterLayerTilePrograms : _rasterLayerTilePrograms)
    {
        for (int programFeature = 0; programFeature <= RenderingFeatures::All; programFeature++)
        {
            if (!rasterLayerTilePrograms[programFeature].id.isValid())
                continue;

            if (!gpuContextLost)
            {
                glDeleteProgram(rasterLayerTilePrograms[programFeature].id);
                GL_CHECK_RESULT;
            }
            rasterLayerTilePrograms[programFeature].id = 0;
        }
    }

    return true;
}

void OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::initializeRasterTile()
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glGenBuffers);
    GL_CHECK_PRESENT(glBindBuffer);
    GL_CHECK_PRESENT(glBufferData);
    GL_CHECK_PRESENT(glEnableVertexAttribArray);
    GL_CHECK_PRESENT(glDisableVertexAttribArray);
    GL_CHECK_PRESENT(glVertexAttribPointer);

#pragma pack(push, 1)
    struct Vertex
    {
        GLfloat positionXZ[2];
        GLfloat textureUV[2];
    };
#pragma pack(pop)

    Vertex* pVertices = nullptr;
    GLsizei verticesCount = 0;
    GLushort* pIndices = nullptr;
    GLsizei indicesCount = 0;

    // Complex tile patch, that consists of (heightPrimitivesPerSide*heightPrimitivesPerSide) number of
    // height clusters. Height cluster itself consists of 4 vertices and 6 indices (2 polygons)
    const auto heightPrimitivesPerSide = AtlasMapRenderer::HeixelsPerTileSide - 1;
    const GLfloat clusterSize = 1.0f / static_cast<float>(heightPrimitivesPerSide);
    verticesCount = AtlasMapRenderer::HeixelsPerTileSide * AtlasMapRenderer::HeixelsPerTileSide;
    pVertices = new Vertex[verticesCount];
    indicesCount = (heightPrimitivesPerSide * heightPrimitivesPerSide) * 6;
    pIndices = new GLushort[indicesCount];

    Vertex* pV = pVertices;

    // Form vertices
    assert(verticesCount <= std::numeric_limits<GLushort>::max());
    for (int row = 0, count = AtlasMapRenderer::HeixelsPerTileSide; row < count; row++)
    {
        for (int col = 0, count = AtlasMapRenderer::HeixelsPerTileSide; col < count; col++, pV++)
        {
            pV->positionXZ[0] = static_cast<float>(col) * clusterSize;
            pV->positionXZ[1] = static_cast<float>(row) * clusterSize;

            pV->textureUV[0] = static_cast<float>(col) / static_cast<float>(heightPrimitivesPerSide);
            pV->textureUV[1] = static_cast<float>(row) / static_cast<float>(heightPrimitivesPerSide);
        }
    }

    // Form indices
    for (int row = 0; row < heightPrimitivesPerSide; row++)
    {
        for (int col = 0; col < heightPrimitivesPerSide; col++)
        {
            const auto p0 = (row + 1) * AtlasMapRenderer::HeixelsPerTileSide + col + 0;//BL
            const auto p1 = (row + 0) * AtlasMapRenderer::HeixelsPerTileSide + col + 0;//TL
            const auto p2 = (row + 0) * AtlasMapRenderer::HeixelsPerTileSide + col + 1;//TR
            const auto p3 = (row + 1) * AtlasMapRenderer::HeixelsPerTileSide + col + 1;//BR
            assert(p0 <= verticesCount);
            assert(p1 <= verticesCount);
            assert(p2 <= verticesCount);
            assert(p3 <= verticesCount);

            // Get indices position using Morton code
            const auto tileIndex = Utilities::encodeMortonCode(col, row);
            const auto pTileIndices = pIndices + tileIndex * 6;

            // Triangle 0
            pTileIndices[0] = p3;
            pTileIndices[1] = p0;
            pTileIndices[2] = p1;

            // Triangle 1
            pTileIndices[3] = p2;
            pTileIndices[4] = p3;
            pTileIndices[5] = p1;
        }
    }

    // Create VBO
    glGenBuffers(1, &_rasterTileVBO);
    GL_CHECK_RESULT;
    glBindBuffer(GL_ARRAY_BUFFER, _rasterTileVBO);
    GL_CHECK_RESULT;
    glBufferData(GL_ARRAY_BUFFER, verticesCount * sizeof(Vertex), pVertices, GL_STATIC_DRAW);
    GL_CHECK_RESULT;
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    GL_CHECK_RESULT;

    // Create IBO
    glGenBuffers(1, &_rasterTileIBO);
    GL_CHECK_RESULT;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _rasterTileIBO);
    GL_CHECK_RESULT;
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indicesCount * sizeof(GLushort), pIndices, GL_STATIC_DRAW);
    GL_CHECK_RESULT;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    GL_CHECK_RESULT;

    for (auto numberOfLayersInBatch = _maxNumberOfRasterMapLayersInBatch; numberOfLayersInBatch >= 1; numberOfLayersInBatch--)
    {
        for (int programFeatures = 0; programFeatures <= RenderingFeatures::All; programFeatures++)
        {
            auto& rasterTileVAO = _rasterTileVAOs[numberOfLayersInBatch][programFeatures];
            const auto& rasterLayerTileProgram =
                constOf(_rasterLayerTilePrograms)[numberOfLayersInBatch][programFeatures];

            rasterTileVAO = gpuAPI->allocateUninitializedVAO();

            // Bind IBO to VAO
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _rasterTileIBO);
            GL_CHECK_RESULT;

            // Bind VBO to VAO
            glBindBuffer(GL_ARRAY_BUFFER, _rasterTileVBO);
            GL_CHECK_RESULT;

            glEnableVertexAttribArray(*rasterLayerTileProgram.vs.in.vertexPosition);
            GL_CHECK_RESULT;
            glVertexAttribPointer(*rasterLayerTileProgram.vs.in.vertexPosition,
                2, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<GLvoid*>(offsetof(Vertex, positionXZ)));
            GL_CHECK_RESULT;
            glEnableVertexAttribArray(*rasterLayerTileProgram.vs.in.vertexTexCoords);
            GL_CHECK_RESULT;
            glVertexAttribPointer(*rasterLayerTileProgram.vs.in.vertexTexCoords,
                2, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<GLvoid*>(offsetof(Vertex, textureUV)));
            GL_CHECK_RESULT;

            gpuAPI->initializeVAO(rasterTileVAO);

            glDisableVertexAttribArray(*rasterLayerTileProgram.vs.in.vertexTexCoords);
            GL_CHECK_RESULT;
            glDisableVertexAttribArray(*rasterLayerTileProgram.vs.in.vertexPosition);
            GL_CHECK_RESULT;
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            GL_CHECK_RESULT;
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            GL_CHECK_RESULT;
        }
    }

    _rasterTileIndicesCount = indicesCount;

    delete[] pVertices;
    delete[] pIndices;
}

void OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::releaseRasterTile(bool gpuContextLost)
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glDeleteBuffers);

    for (auto& rasterTileVAOs : _rasterTileVAOs)
    {
        for (int programFeatures = 0; programFeatures <= RenderingFeatures::All; programFeatures++)
        {
            if (rasterTileVAOs[programFeatures].isValid())
            {
                gpuAPI->releaseVAO(rasterTileVAOs[programFeatures], gpuContextLost);
                rasterTileVAOs[programFeatures].reset();
            }
        }
    }

    if (_rasterTileIBO.isValid())
    {
        if (!gpuContextLost)
        {
            glDeleteBuffers(1, &_rasterTileIBO);
            GL_CHECK_RESULT;
        }
        _rasterTileIBO.reset();
    }
    if (_rasterTileVBO.isValid())
    {
        if (!gpuContextLost)
        {
            glDeleteBuffers(1, &_rasterTileVBO);
            GL_CHECK_RESULT;
        }
        _rasterTileVBO.reset();
    }
    _rasterTileIndicesCount = -1;
}

void OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::configureElevationData(
    const std::shared_ptr<const OsmAnd::GPUAPI::ResourceInGPU>& elevationDataResource,
    const RasterLayerTileProgram& program,
    const TileId tileIdN,
    const ZoomLevel zoomLevel,
    const PointF& texCoordsOffsetN,
    const PointF& texCoordsScaleN,
    const double tileSize,
    const int elevationDataSamplerIndex)
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glUniform4f);
    GL_CHECK_PRESENT(glActiveTexture);
    GL_CHECK_PRESENT(glBindTexture);

    const auto& perTile_vs = program.vs.param.elevationLayer;

    glActiveTexture(GL_TEXTURE0 + elevationDataSamplerIndex);
    GL_CHECK_RESULT;

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(reinterpret_cast<intptr_t>(elevationDataResource->refInGPU)));
    GL_CHECK_RESULT;

    gpuAPI->applyTextureBlockToTexture(GL_TEXTURE_2D, GL_TEXTURE0 + elevationDataSamplerIndex);

    if (elevationDataResource->type == GPUAPI::ResourceInGPU::Type::SlotOnAtlasTexture)
    {
        const auto tileOnAtlasTexture =
            std::static_pointer_cast<const GPUAPI::SlotOnAtlasTextureInGPU>(elevationDataResource);
        const auto& texture = tileOnAtlasTexture->atlasTexture;

        const auto rowIndex = tileOnAtlasTexture->slotIndex / texture->slotsPerSide;
        const auto colIndex = tileOnAtlasTexture->slotIndex - rowIndex * texture->slotsPerSide;

        // NOTE: Must be in sync with IMapElevationDataProvider::Data::getValue
        const PointF innerSize(texture->tileSizeN - 3.0f * texture->uTexelSizeN,
            texture->tileSizeN - 3.0f * texture->vTexelSizeN);
        const PointF texCoordsScale(innerSize.x * texCoordsScaleN.x, innerSize.y * texCoordsScaleN.y);
        const PointF texPlace(colIndex * texture->tileSizeN + texture->uHalfTexelSizeN + texture->uTexelSizeN,
            rowIndex * texture->tileSizeN + texture->vHalfTexelSizeN + texture->vTexelSizeN);
        const PointF texCoordsOffset(texPlace.x + innerSize.x * texCoordsOffsetN.x,
            texPlace.y + innerSize.y * texCoordsOffsetN.y);

        glUniform4f(perTile_vs.txOffsetAndScale,
            texCoordsOffset.x,
            texCoordsOffset.y,
            texCoordsScale.x,
            texCoordsScale.y);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.elevationLayerTexelSize,
            texture->uTexelSizeN * texCoordsScaleN.x,
            texture->vTexelSizeN * texCoordsScaleN.y,
            texture->uHalfTexelSizeN * texCoordsScaleN.x,
            texture->vHalfTexelSizeN * texCoordsScaleN.y);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.elevationLayerDataPlace,
            texPlace.x,
            texPlace.y,
            texture->uHalfTexelSizeN,
            texture->vHalfTexelSizeN);
        GL_CHECK_RESULT;
    }
    else // if (elevationDataResource->type == GPUAPI::ResourceInGPU::Type::Texture)
    {
        const auto& texture = std::static_pointer_cast<const GPUAPI::TextureInGPU>(elevationDataResource);

        const PointF innerSize(
            1.0f - 3.0f * texture->uTexelSizeN,
            1.0f - 3.0f * texture->vTexelSizeN
        );
        const PointF texCoordsScale(innerSize.x * texCoordsScaleN.x, innerSize.y * texCoordsScaleN.y);
        const PointF texPlace(texture->uHalfTexelSizeN + texture->uTexelSizeN,
            texture->vHalfTexelSizeN + texture->vTexelSizeN);
        const PointF texCoordsOffset(texPlace.x + innerSize.x * texCoordsOffsetN.x,
            texPlace.y + innerSize.y * texCoordsOffsetN.y);

        glUniform4f(perTile_vs.txOffsetAndScale,
            texCoordsOffset.x,
            texCoordsOffset.y,
            texCoordsScale.x,
            texCoordsScale.y);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.elevationLayerTexelSize,
            texture->uTexelSizeN * texCoordsScaleN.x,
            texture->vTexelSizeN * texCoordsScaleN.y,
            texture->uHalfTexelSizeN * texCoordsScaleN.x,
            texture->vHalfTexelSizeN * texCoordsScaleN.y);
        GL_CHECK_RESULT;
        glUniform4f(program.vs.param.elevationLayerDataPlace,
            texPlace.x,
            texPlace.y,
            texture->uHalfTexelSizeN,
            texture->vHalfTexelSizeN);
        GL_CHECK_RESULT;
    }
}

void OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::cancelElevation(
    const RasterLayerTileProgram& program,
    const int elevationDataSamplerIndex)
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glUniform4f);
    GL_CHECK_PRESENT(glActiveTexture);
    GL_CHECK_PRESENT(glBindTexture);
    GL_CHECK_PRESENT(glBindBuffer);
    GL_CHECK_PRESENT(glDisableVertexAttribArray);

    glActiveTexture(GL_TEXTURE0 + elevationDataSamplerIndex);
    GL_CHECK_RESULT;

    glBindTexture(GL_TEXTURE_2D, 0);
    GL_CHECK_RESULT;
}

inline OsmAnd::PointD OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::getGridFractions(
    const double tile, const double nextTile)
{
    //Make 32-bit float coordinates more precise by using only fraction of values
    auto gridTileFraction = tile - std::floor(tile);
    PointD result(gridTileFraction, nextTile - tile + gridTileFraction);
    return result;
}

inline OsmAnd::PointD OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::getFloatShift(
    const double first1, const double second1, const double first2, const double second2)
{
    //Make 32-bit float coordinates more precise by shifting
    auto min1 = std::min(first1, second1);
    auto max1 = std::max(first1, second1);
    auto shift1 = min1 > 0.0 && max1 > 0.0 && 1.0 - min1 < max1 ? -1.0 : 0.0;
    shift1 = min1 < 0.0 && max1 < 0.0 && max1 + 1.0 < -min1 ? 1.0 : shift1;
    auto min2 = std::min(first2, second2);
    auto max2 = std::max(first2, second2);
    auto shift2 = min2 > 0.0 && max2 > 0.0 && 1.0 - min2 < max2 ? -1.0 : 0.0;
    shift2 = min2 < 0.0 && max2 < 0.0 && max2 + 1.0 < -min2 ? 1.0 : shift2;
    if (shift1 != shift2)
    {
        auto minPrev = std::min(min1, min2);
        auto maxPrev = std::max(max1, max2);
        auto minNext = std::min(min1 + shift1, min2 + shift2);
        auto maxNext = std::max(max1 + shift1, max2 + shift2);
        if (maxNext - minNext > maxPrev - minPrev)
        {
            shift1 = minPrev > 0.0 && maxPrev > 0.0 && 1.0 - minPrev < maxPrev ? -1.0 : 0.0;
            shift1 = minPrev < 0.0 && maxPrev < 0.0 && maxPrev + 1.0 < -minPrev ? 1.0 : shift1;
            shift2 = shift1;
        }
    }
    PointD result(shift1, shift2);
    return result;
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::isNearElevatedTile(
    const PointI& offset,
    const TileId tileIdN,
    const QMap<ZoomLevel, QSet<TileId>>& elevatedTiles,
    const ZoomLevel zoomLevel,
    bool& isOtherDetail) const
{
    if (elevatedTiles.value(zoomLevel).contains(tileIdN))
    {
        isOtherDetail = false;
        return true;
    }

    const auto prevZoom = static_cast<int32_t>(zoomLevel) + 1;
    const auto& itElevatedTileset = elevatedTiles.constFind(static_cast<ZoomLevel>(prevZoom));
    if (itElevatedTileset != elevatedTiles.constEnd())
    {
        const auto& elevatedTileset = itElevatedTileset.value();
        PointI tileId(tileIdN.x << 1, tileIdN.y << 1);
        const auto firstTileId = TileId::fromXY(
            tileId.x + (offset.x != 0 ? (offset.x > 0 ? 0 : 1) : 0),
            tileId.y + (offset.y != 0 ? (offset.y > 0 ? 0 : 1) : 0));
        const auto secondTileId = TileId::fromXY(
            tileId.x + (offset.x != 0 ? (offset.x > 0 ? 0 : 1) : 1),
            tileId.y + (offset.y != 0 ? (offset.y > 0 ? 0 : 1) : 1));
        if (elevatedTileset.contains(firstTileId) || elevatedTileset.contains(secondTileId))
        {
            isOtherDetail = true;
            return true;
        }
    }

    return false;
}

QList< OsmAnd::Ref<OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::PerTileBatchedLayers> >
OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::batchLayersByTiles(
    const QVector<TileId>& tiles,
    const QSet<TileId>& visibleTilesSet,
    const ZoomLevel zoomLevel,
    QSet<TileId>& elevatedTileset,
    bool& withElevation,
    bool elevationOnly)
{
    const auto& internalState = getInternalState();
    const auto gpuAPI = getGPUAPI();

    QList< Ref<PerTileBatchedLayers> > perTileBatchedLayers;
    auto stubsStyle = currentState.stubsStyle;
    for (const auto& mapLayerProvider : constOf(currentState.mapLayersProviders))
    {
        const auto layerStubsStyle = mapLayerProvider->getDesiredStubsStyle();
        if (layerStubsStyle == MapStubStyle::Unspecified)
            continue;

        stubsStyle = layerStubsStyle;
        break;
    }

    bool haveElevation = false;
    for (const auto& tileId : constOf(tiles))
    {
        const auto tileIdN = Utilities::normalizeTileId(tileId, zoomLevel);

        // Don't render invisible tiles
        if (!visibleTilesSet.contains(tileIdN))
            continue;

        // Collect elevation resources
        std::shared_ptr<QList<Ref<ElevationResource>>> elevationResources;
        elevationResources.reset(new QList<Ref<ElevationResource>>());
        bool isNotReady = false;
        if (currentState.elevationDataProvider)
        {
            ZoomLevel elevationZoom = zoomLevel;
            auto tileSize = static_cast<double>(AtlasMapRenderer::TileSize3D) *
                static_cast<double>(1ull << currentState.zoomLevel - elevationZoom);
            auto elevationResource = captureElevationDataResource(tileIdN, zoomLevel, nullptr, &isNotReady);
            if (elevationResource)
            {
                elevationResources->push_back(Ref<ElevationResource>::New(
                    elevationResource,
                    tileIdN,
                    elevationZoom,
                    tileSize));                
            }
            else
            {
                const auto maxMissingDataZoomShift = currentState.elevationDataProvider->getMaxMissingDataZoomShift();
                const auto maxUnderZoomShift = currentState.elevationDataProvider->getMaxMissingDataUnderZoomShift();
                const auto minZoom = currentState.elevationDataProvider->getMinZoom();
                const auto maxZoom = currentState.elevationDataProvider->getMaxZoom();
                for (int absZoomShift = 1; absZoomShift <= maxMissingDataZoomShift; absZoomShift++)
                {
                    // Look for underscaled first. Only full match is accepted.
                    // Don't replace tiles of absent zoom levels by the unserscaled ones
                    const auto underscaledZoom = static_cast<int>(zoomLevel) + absZoomShift;
                    if (underscaledZoom <= maxZoom && absZoomShift <= maxUnderZoomShift && zoomLevel >= minZoom)
                    {
                        elevationZoom = static_cast<ZoomLevel>(underscaledZoom);
                        const auto underscaledTileIdsN = Utilities::getTileIdsUnderscaledByZoomShift(
                            tileIdN,
                            absZoomShift);
                        const auto subtilesCount = underscaledTileIdsN.size();
                        bool atLeastOnePresent = false;
                        QVector< std::shared_ptr<const GPUAPI::ResourceInGPU> > gpuResources(subtilesCount);
                        auto pUnderscaledTileIdN = underscaledTileIdsN.constData();
                        auto pGpuResource = gpuResources.data();
                        for (auto tileIdx = 0; tileIdx < subtilesCount; tileIdx++)
                        {
                            const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                            auto& gpuResource = *(pGpuResource++);
                            gpuResource = captureElevationDataResource(
                                underscaledTileId,
                                elevationZoom,
                                nullptr,
                                &isNotReady);
                            if (gpuResource)
                                atLeastOnePresent = true;
                        }

                        if (atLeastOnePresent)
                        {
                            tileSize = static_cast<double>(AtlasMapRenderer::TileSize3D) *
                                (elevationZoom > currentState.zoomLevel ?
                                1.0 / static_cast<double>(1ull << elevationZoom - currentState.zoomLevel) :
                                static_cast<double>(1ull << currentState.zoomLevel - elevationZoom));
                            const auto subtilesPerSide = (1u << absZoomShift);
                            const PointF texCoordsScale(subtilesPerSide, subtilesPerSide);
                            auto pGpuResource = gpuResources.constData();
                            pUnderscaledTileIdN = underscaledTileIdsN.constData();
                            for (auto subtileIdx = 0; subtileIdx < subtilesCount; subtileIdx++)
                            {
                                const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                                const auto& gpuResource = *(pGpuResource++);
                                if (gpuResource)
                                {
                                    uint16_t xSubtile;
                                    uint16_t ySubtile;
                                    Utilities::decodeMortonCode(subtileIdx, xSubtile, ySubtile);
                                    elevationResources->push_back(Ref<ElevationResource>::New(
                                        gpuResource,
                                        underscaledTileId,
                                        elevationZoom,
                                        tileSize,
                                        PointF(-xSubtile, -ySubtile),
                                        texCoordsScale));
                                }
                                else
                                {
                                    // Stub texture requires no texture offset or scaling
                                    elevationResources->push_back(Ref<ElevationResource>::New(
                                        nullptr,
                                        underscaledTileId,
                                        elevationZoom,
                                        tileSize));
                                }
                            }
                            break;
                        }
                    }

                    // If underscaled was not found, look for overscaled (surely, if such zoom level exists at all)
                    const auto overscaledZoom = static_cast<int>(zoomLevel) - absZoomShift;
                    if (overscaledZoom >= minZoom && overscaledZoom <= maxZoom)
                    {
                        PointF texCoordsOffset;
                        PointF texCoordsScale;
                        const auto overscaledTileIdN = Utilities::getTileIdOverscaledByZoomShift(
                            tileIdN,
                            absZoomShift,
                            &texCoordsOffset,
                            &texCoordsScale);
                        elevationZoom = static_cast<ZoomLevel>(overscaledZoom);
                        if (elevationResource = captureElevationDataResource(
                            overscaledTileIdN,
                            elevationZoom,
                            nullptr,
                            &isNotReady))
                        {
                            tileSize = static_cast<double>(AtlasMapRenderer::TileSize3D) *
                                static_cast<double>(1ull << currentState.zoomLevel - elevationZoom);
                            elevationResources->push_back(Ref<ElevationResource>::New(
                                elevationResource,
                                overscaledTileIdN,
                                elevationZoom,
                                tileSize,
                                texCoordsOffset,
                                texCoordsScale));                
                            break;
                        }
                    }
                }
            }
        }

        bool atLeastOneNotUnavailable = false;
        MapRendererResourceState resourceState;

        auto batch = Ref<PerTileBatchedLayers>::New(tileId, true);
        perTileBatchedLayers.push_back(batch);
        batch->elevationResourcesInGPU = elevationResources;

        if (elevationOnly)
            stubsStyle = MapStubStyle::Empty;
        else for (const auto& mapLayerEntry : rangeOf(constOf(currentState.mapLayersProviders)))
        {
            const auto layerIndex = mapLayerEntry.key();
            const auto& provider = mapLayerEntry.value();
            const auto resourcesCollection = getResources().getCollectionSnapshot(
                MapRendererResourceType::MapLayer,
                std::dynamic_pointer_cast<IMapDataProvider>(provider));

            // In case there's no resources' collection for this provider, there's nothing to do here, move on
            if (!resourcesCollection)
                continue;

            Ref<BatchedLayer> batchedLayer(new BatchedLayer(
                (std::dynamic_pointer_cast<IRasterMapLayerProvider>(provider) != nullptr)
                    ? BatchedLayerType::Raster
                    : BatchedLayerType::Other,
                layerIndex));

            auto maxMissingDataZoomShift = provider->getMaxMissingDataZoomShift();
            auto maxMissingDataUnderZoomShift = provider->getMaxMissingDataUnderZoomShift();

            // Try to obtain more detailed resource (of higher zoom level) if needed and possible
            int neededZoom = internalState.zoomLevelOffset == 0 ? zoomLevel : std::min(static_cast<int>(MaxZoomLevel),
                zoomLevel + std::min(internalState.zoomLevelOffset, maxMissingDataUnderZoomShift));
            neededZoom = internalState.zoomLevelOffset != 0 || internalState.extraDetailedTiles.empty() ? neededZoom
                : std::min(static_cast<int>(MaxZoomLevel), zoomLevel + std::min(1, maxMissingDataUnderZoomShift));
            bool haveMatch = false;
            while (neededZoom > zoomLevel)
            {
                const int absZoomShift = neededZoom - zoomLevel;
                const auto underscaledTileIdsN = Utilities::getTileIdsUnderscaledByZoomShift(
                    tileIdN,
                    absZoomShift);
                const auto subtilesCount = underscaledTileIdsN.size();

                bool allPresent = true;
                QVector< std::shared_ptr<const GPUAPI::ResourceInGPU> > gpuResources(subtilesCount);
                auto pUnderscaledTileIdN = underscaledTileIdsN.constData();
                auto pGpuResource = gpuResources.data();
                for (auto tileIdx = 0; tileIdx < subtilesCount; tileIdx++)
                {
                    const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                    auto& gpuResource = *(pGpuResource++);

                    gpuResource = captureLayerResource(
                        resourcesCollection,
                        underscaledTileId,
                        static_cast<ZoomLevel>(neededZoom));
                    if (!gpuResource)
                        allPresent = false;
                }

                if (allPresent)
                {
                    const auto subtilesPerSide = (1u << absZoomShift);
                    const PointF texCoordsScale(subtilesPerSide, subtilesPerSide);

                    const bool isFirst = batch->containsOriginLayer &&
                        layerIndex == currentState.mapLayersProviders.firstKey();

                    const auto& stubResource = isFirst ? (atLeastOneNotUnavailable
                        ? getResources().processingTileStubs[static_cast<int>(stubsStyle)]
                        : getResources().unavailableTileStubs[static_cast<int>(stubsStyle)])
                        : getResources().unavailableTileStubs[static_cast<int>(MapStubStyle::Empty)];

                    auto pGpuResource = gpuResources.constData();
                    for (auto subtileIdx = 0; subtileIdx < subtilesCount; subtileIdx++)
                    {
                        const auto& gpuResource = *(pGpuResource++);

                        if (gpuResource)
                        {
                            uint16_t xSubtile;
                            uint16_t ySubtile;
                            Utilities::decodeMortonCode(subtileIdx, xSubtile, ySubtile);

                            batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(
                                gpuResource,
                                absZoomShift,
                                PointF(-xSubtile, -ySubtile),
                                texCoordsScale));
                        }
                        else
                        {
                            // Stub texture requires no texture offset or scaling
                            batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(
                                stubResource,
                                absZoomShift));
                        }
                    }

                    haveMatch = true;
                }
                if (haveMatch)
                    break;
                neededZoom--;
            }

            if (!haveMatch)
            {
                // Try to obtain exact match resource
                const auto exactMatchGpuResource = captureLayerResource(
                    resourcesCollection,
                    tileIdN,
                    zoomLevel,
                    &resourceState);
                if (resourceState != MapRendererResourceState::Unavailable)
                    atLeastOneNotUnavailable = true;
                if (exactMatchGpuResource)
                {
                    // Exact match, no zoom shift or offset
                    batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(exactMatchGpuResource));
                    haveMatch = true;
                }
            }
            if (!haveMatch)
            {
                // Exact match was not found, so now try to look for overscaled/underscaled resources, taking into account
                // provider's maxMissingDataZoomShift and current zoom. It's better to show Z-"nearest" resource available,
                // giving preference to underscaled resource
                for (int absZoomShift = 1; absZoomShift <= maxMissingDataZoomShift; absZoomShift++)
                {
                    // Look for underscaled first. Only full match is accepted
                    if (Q_LIKELY(!debugSettings->rasterLayersUnderscaleForbidden))
                    {
                        const auto underscaledZoom = static_cast<int>(zoomLevel) + absZoomShift;
                        if (underscaledZoom <= static_cast<int>(MaxZoomLevel)
                            && absZoomShift <= maxMissingDataUnderZoomShift)
                        {
                            const auto underscaledTileIdsN = Utilities::getTileIdsUnderscaledByZoomShift(
                                tileIdN,
                                absZoomShift);
                            const auto subtilesCount = underscaledTileIdsN.size();

                            bool atLeastOnePresent = false;
                            QVector< std::shared_ptr<const GPUAPI::ResourceInGPU> > gpuResources(subtilesCount);
                            auto pUnderscaledTileIdN = underscaledTileIdsN.constData();
                            auto pGpuResource = gpuResources.data();
                            for (auto tileIdx = 0; tileIdx < subtilesCount; tileIdx++)
                            {
                                const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                                auto& gpuResource = *(pGpuResource++);

                                gpuResource = captureLayerResource(
                                    resourcesCollection,
                                    underscaledTileId,
                                    static_cast<ZoomLevel>(underscaledZoom));
                                if (gpuResource)
                                    atLeastOnePresent = true;
                            }

                            if (atLeastOnePresent)
                            {
                                const auto subtilesPerSide = (1u << absZoomShift);
                                const PointF texCoordsScale(subtilesPerSide, subtilesPerSide);

                                const bool isFirst = batch->containsOriginLayer &&
                                    layerIndex == currentState.mapLayersProviders.firstKey();

                                const auto& stubResource = isFirst ? (atLeastOneNotUnavailable
                                    ? getResources().processingTileStubs[static_cast<int>(stubsStyle)]
                                    : getResources().unavailableTileStubs[static_cast<int>(stubsStyle)])
                                    : getResources().unavailableTileStubs[static_cast<int>(MapStubStyle::Empty)];

                                auto pGpuResource = gpuResources.constData();
                                for (auto subtileIdx = 0; subtileIdx < subtilesCount; subtileIdx++)
                                {
                                    const auto& gpuResource = *(pGpuResource++);

                                    if (gpuResource)
                                    {
                                        uint16_t xSubtile;
                                        uint16_t ySubtile;
                                        Utilities::decodeMortonCode(subtileIdx, xSubtile, ySubtile);

                                        batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(
                                            gpuResource,
                                            absZoomShift,
                                            PointF(-xSubtile, -ySubtile),
                                            texCoordsScale));
                                    }
                                    else
                                    {
                                        // Stub texture requires no texture offset or scaling
                                        batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(
                                            stubResource,
                                            absZoomShift));
                                    }
                                }

                                break;
                            }
                        }
                    }

                    // If underscaled was not found, look for overscaled (surely, if such zoom level exists at all)
                    if (Q_LIKELY(!debugSettings->rasterLayersOverscaleForbidden))
                    {
                        const auto overscaleZoom = static_cast<int>(zoomLevel) - absZoomShift;
                        if (overscaleZoom >= static_cast<int>(MinZoomLevel))
                        {
                            PointF texCoordsOffset;
                            PointF texCoordsScale;
                            const auto overscaledTileIdN = Utilities::getTileIdOverscaledByZoomShift(
                                tileIdN,
                                absZoomShift,
                                &texCoordsOffset,
                                &texCoordsScale);
                            if (const auto gpuResource = captureLayerResource(
                                resourcesCollection,
                                overscaledTileIdN,
                                static_cast<ZoomLevel>(overscaleZoom)))
                            {
                                batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(
                                    gpuResource,
                                    -absZoomShift,
                                    texCoordsOffset,
                                    texCoordsScale));

                                break;
                            }
                        }
                    }
                }
            }
            if (!batchedLayer || batchedLayer->resourcesInGPU.isEmpty())
            {
                // In case this batch contains origin layer, and first layer is unavailable, then add a corresponding
                // stub into the batch
                if (batch->containsOriginLayer && layerIndex == currentState.mapLayersProviders.firstKey())
                {
                    const auto& stubResource = atLeastOneNotUnavailable
                        ? getResources().processingTileStubs[static_cast<int>(stubsStyle)]
                        : getResources().unavailableTileStubs[static_cast<int>(stubsStyle)];

                    auto batchedLayer = Ref<BatchedLayer>::New(BatchedLayerType::Raster, layerIndex);
                    batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(stubResource));
                    batch->layers.push_back(qMove(batchedLayer));
                }

                continue;
            }

            bool canBeBatched = !debugSettings->mapLayersBatchingForbidden;
            if (!batch->layers.isEmpty())
            {
                const auto& lastBatchedLayer = batch->layers.last();

                // Only raster layers can be batched
                canBeBatched = (lastBatchedLayer->type == BatchedLayerType::Raster);

                // Number of batched raster layers is limited
                canBeBatched = canBeBatched && (batch->layers.size() < _maxNumberOfRasterMapLayersInBatch);

                // Batching is possible only if all BatchedLayerResources are compatible
                canBeBatched = canBeBatched && (batchedLayer->resourcesInGPU.size() == lastBatchedLayer->resourcesInGPU.size());
                if (canBeBatched)
                {
                    const auto resourcesCount = batchedLayer->resourcesInGPU.size();
                    auto itResource1 = batchedLayer->resourcesInGPU.cbegin();
                    auto itResource2 = lastBatchedLayer->resourcesInGPU.cbegin();

                    for (auto resourceIndex = 0; resourceIndex < resourcesCount; resourceIndex++)
                    {
                        const auto& resource1 = *(itResource1++);
                        const auto& resource2 = *(itResource2++);

                        if (!resource1->canBeBatchedWith(*resource2) || !resource2->canBeBatchedWith(*resource1))
                        {
                            canBeBatched = false;
                            break;
                        }
                    }
                }
            }

            if (!canBeBatched && !batch->layers.isEmpty())
            {
                batch = new PerTileBatchedLayers(tileId, false);
                perTileBatchedLayers.push_back(batch);
                batch->elevationResourcesInGPU = elevationResources;
            }
            batch->layers.push_back(qMove(batchedLayer));
        }

        // If there are no resources inside batch (and that batch is the only one),
        // insert an "unavailable" or "processing" stub for first provider
        if (batch->layers.isEmpty())
        {
            const auto& stubResource = atLeastOneNotUnavailable
                ? getResources().processingTileStubs[static_cast<int>(stubsStyle)]
                : getResources().unavailableTileStubs[static_cast<int>(stubsStyle)];

            auto batchedLayer = Ref<BatchedLayer>::New(BatchedLayerType::Raster, std::numeric_limits<int>::min());
            batchedLayer->resourcesInGPU.push_back(Ref<BatchedLayerResource>::New(stubResource));
            batch->layers.push_back(qMove(batchedLayer));
        }

        if (!batch->layers.isEmpty())
            batch->lastBatch = true;

        if (!elevationResources->isEmpty() || isNotReady)
        {
            haveElevation = true;
            elevatedTileset.insert(tileIdN);
        }
    }

    withElevation = withElevation && haveElevation;

    // Finally sort per-tile batched layers, so that batches were rendered by layer indices order
    std::sort(perTileBatchedLayers.begin(), perTileBatchedLayers.end(),
        []
        (const Ref<PerTileBatchedLayers>& l, const Ref<PerTileBatchedLayers>& r) -> bool
        {
            return *l < *r;
        });

    return perTileBatchedLayers;
}

OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::ElevationResource::ElevationResource(
    const std::shared_ptr<const GPUAPI::ResourceInGPU>& resourceInGPU_,
    const TileId tileIdN_,
    const ZoomLevel zoomLevel_,
    const double tileSize_,
    const PointF texCoordsOffset_ /*= PointF(0.0f, 0.0f)*/,
    const PointF texCoordsScale_ /*= PointF(1.0f, 1.0f)*/)
    : resourceInGPU(resourceInGPU_)
    , tileIdN(tileIdN_)
    , zoomLevel(zoomLevel_)
    , tileSize(tileSize_)
    , texCoordsOffset(texCoordsOffset_)
    , texCoordsScale(texCoordsScale_)
{
}

OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::BatchedLayerResource::BatchedLayerResource(
    const std::shared_ptr<const GPUAPI::ResourceInGPU>& resourceInGPU_,
    const int zoomShift_ /*= 0*/,
    const PointF texCoordsOffset_ /*= PointF(0.0f, 0.0f)*/,
    const PointF texCoordsScale_ /*= PointF(1.0f, 1.0f)*/)
    : resourceInGPU(resourceInGPU_)
    , zoomShift(zoomShift_)
    , texCoordsOffset(texCoordsOffset_)
    , texCoordsScale(texCoordsScale_)
{
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::BatchedLayerResource::canBeBatchedWith(
    const BatchedLayerResource& that) const
{
    return
        zoomShift == that.zoomShift &&
        texCoordsOffset == that.texCoordsOffset &&
        texCoordsScale == that.texCoordsScale;
}

OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::BatchedLayer::BatchedLayer(
    const BatchedLayerType type_,
    const int layerIndex_)
    : type(type_)
    , layerIndex(layerIndex_)
{
}

OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::PerTileBatchedLayers::PerTileBatchedLayers(
    const TileId tileId_,
    const bool containsOriginLayer_)
    : tileId(tileId_)
    , lastBatch(false)
    , containsOriginLayer(containsOriginLayer_)
{
}

bool OsmAnd::AtlasMapRendererMapLayersStage_OpenGL::PerTileBatchedLayers::operator<(
    const PerTileBatchedLayers& that) const
{
    if (this == &that)
        return false;

    return layers.first()->layerIndex < that.layers.first()->layerIndex;
}
