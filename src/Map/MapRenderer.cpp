#include "MapRenderer.h"

#include <cassert>
#include <algorithm>
#include <cmath>

#include <OsmAndCore/QtExtensions.h>
#include <QMutableHashIterator>

#include "ignore_warnings_on_external_includes.h"
#include <SkImage.h>
#include "restore_internal_warnings.h"

#include "IMapRenderer_Metrics.h"
#include "MapRendererInternalState.h"
#include "MapRendererResourcesManager.h"
#include "IMapLayerProvider.h"
#include "MapRasterLayerProvider_Software.h"
#include "IMapElevationDataProvider.h"
#include "MapSymbol.h"
#include "GPUAPI.h"
#include "Utilities.h"
#include "Map3DObjectsProvider.h"
#include "Logging.h"
#include "Stopwatch.h"
#include "MapRendererPerformanceMetrics.h"
#include "QKeyValueIterator.h"

#include <SqliteHeightmapTileProvider.h>
#include <VectorLinesCollection.h>
#include <VectorLineArrowsProvider.h>
#include <AtlasMapRenderer_Metrics.h>

//#define OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE 1
#ifndef OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
#   define OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE 0
#endif // !defined(OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE)

//#define OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY 1
#ifndef OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
#   define OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY 0
#endif // !defined(OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY)

namespace
{
    // With a flattened terrain mesh (displacementScaleFactor 0 — the topo
    // print) no elevation is drawn anywhere, yet the heightmap (needed for
    // shading) stays bound. Every height-based camera computation must then
    // see a zero-height world: compensating the camera for heights that
    // render as flat ground displaces the view away from the requested
    // target (observed as a two-state camera flip with ~3 km drift).
    bool isElevationNotDrawn(const OsmAnd::MapRendererState& state)
    {
        return state.elevationConfiguration.displacementScaleFactor == 0.0f;
    }
}


OsmAnd::MapRenderer::MapRenderer(
    GPUAPI* const gpuAPI_,
    const std::unique_ptr<const MapRendererConfiguration>& baseConfiguration_,
    const std::unique_ptr<const MapRendererDebugSettings>& baseDebugSettings_)
    : _isRenderingInitialized(false)
    , _currentConfiguration(baseConfiguration_->createCopy())
    , _currentConfigurationAsConst(_currentConfiguration)
    , _requestedConfiguration(baseConfiguration_->createCopy())
    , _suspendSymbolsUpdateCounter(0)
    , _updateSymbols(false)
	, _symbolsUpdateInterval(0)
	, _symbolsFadeDuration(0.0f)
	, _symbolsFadeClock(-1.0)
    , _symbolsLoading(false)
	, _targetIsElevated(false)
	, _ignoreTargetElevation(false)
	, _idleCallbackInFrame(0)
    , _gpuWorkerThreadId(nullptr)
    , _gpuWorkerThreadIsAlive(false)
    , _gpuWorkerIsSuspended(0)
    , _gpuWorkerYieldRequested(0)
    , _renderThreadId(nullptr)
    , _currentDebugSettings(baseDebugSettings_->createCopy())
    , _currentDebugSettingsAsConst(_currentDebugSettings)
    , _requestedDebugSettings(baseDebugSettings_->createCopy())
    , gpuContextIsLost(false)
    , gpuAPI(gpuAPI_)
    , setupOptions(_setupOptions)
    , currentConfiguration(_currentConfigurationAsConst)
    , currentState(_currentState)
    , publishedMapSymbolsByOrderLock(_publishedMapSymbolsByOrderLock)
    , publishedMapSymbolsByOrder(_publishedMapSymbolsByOrder)
    , currentDebugSettings(_currentDebugSettingsAsConst)
    , _jsonEnabled(false)
    , _maxResourceThreadsLimit(0)
    , _buildings3DAlpha(0.8f)
    , _buildings3DDetalization(1)
{
}

OsmAnd::MapRenderer::~MapRenderer()
{
    // Drop the idle-transition callback first: it binds a raw pointer to
    // the registrant's director, which may already be gone (e.g. a view
    // destroyed mid-print). A dangling call here would be use-after-free.
    clearIdleStateChangedCallback();
    detachFromArrowProviders();
    if (_isRenderingInitialized)
    {
        LogPrintf(LogSeverityLevel::Error, "MapRenderer is destroyed before releaseRendering() was called");
        assert(false);
    }
    for (const auto& provider : constOf(_requestedState.mapLayersProviders))
        if (const auto raster = std::dynamic_pointer_cast<MapRasterLayerProvider_Software>(provider))
            raster->detachFromRenderer();
}

bool OsmAnd::MapRenderer::isRenderingInitialized() const
{
    return _isRenderingInitialized;
}

bool OsmAnd::MapRenderer::hasGpuWorkerThread() const
{
    return (_gpuWorkerThreadId != nullptr);
}

bool OsmAnd::MapRenderer::isInGpuWorkerThread() const
{
    return (_gpuWorkerThreadId == QThread::currentThreadId());
}

bool OsmAnd::MapRenderer::isInRenderThread() const
{
    return (_renderThreadId == QThread::currentThreadId());
}

int OsmAnd::MapRenderer::frameInvalidates() const
{
    return _frameInvalidatesToBeProcessed;
}

OsmAnd::MapRendererSetupOptions OsmAnd::MapRenderer::getSetupOptions() const
{
    QReadLocker scopedLocker(&_setupOptionsLock);

    return _setupOptions;
}

bool OsmAnd::MapRenderer::setup(const MapRendererSetupOptions& setupOptions)
{
    QWriteLocker scopedLocker(&_setupOptionsLock);
    _setupOptions = setupOptions;

    return true;
}

std::shared_ptr<OsmAnd::MapRendererConfiguration> OsmAnd::MapRenderer::getConfiguration() const
{
    QReadLocker scopedLocker(&_configurationLock);

    return _requestedConfiguration->createCopy();
}

void OsmAnd::MapRenderer::setConfiguration(
    const std::shared_ptr<const MapRendererConfiguration>& configuration,
    bool forcedUpdate /*= false*/)
{
    QWriteLocker scopedLocker(&_configurationLock);

    const auto mask = getConfigurationChangeMask(_requestedConfiguration, configuration);
    if (mask == 0 && !forcedUpdate)
        return;

    configuration->copyTo(*_requestedConfiguration);

    invalidateCurrentConfiguration(mask);
}

uint32_t OsmAnd::MapRenderer::getConfigurationChangeMask(
    const std::shared_ptr<const MapRendererConfiguration>& current,
    const std::shared_ptr<const MapRendererConfiguration>& updated) const
{
    const bool colorDepthForcingChanged = (current->limitTextureColorDepthBy16bits != updated->limitTextureColorDepthBy16bits);
    const bool texturesFilteringChanged = (current->texturesFilteringQuality != updated->texturesFilteringQuality);

    uint32_t mask = 0;
    if (colorDepthForcingChanged)
        mask |= enumToBit(ConfigurationChange::ColorDepthForcing);
    if (texturesFilteringChanged)
        mask |= enumToBit(ConfigurationChange::TexturesFilteringMode);

    return mask;
}

void OsmAnd::MapRenderer::invalidateCurrentConfiguration(const uint32_t changesMask)
{
    // Since our current configuration is invalid, frame is also invalidated
    _currentConfigurationInvalidatedMask.fetchAndOrOrdered(changesMask);

    if (isRenderingInitialized())
        invalidateFrame();
}

bool OsmAnd::MapRenderer::updateCurrentConfiguration(const unsigned int currentConfigurationInvalidatedMask_)
{
    uint32_t changeIndex = 0;
    unsigned int currentConfigurationInvalidatedMask = currentConfigurationInvalidatedMask_;
    while (currentConfigurationInvalidatedMask != 0)
    {
        if (currentConfigurationInvalidatedMask & 0x1)
            validateConfigurationChange(static_cast<ConfigurationChange>(changeIndex));

        changeIndex++;
        currentConfigurationInvalidatedMask >>= 1;
    }

    return true;
}

void OsmAnd::MapRenderer::notifyRequestedStateWasUpdated(const MapRendererStateChange change)
{
    const auto changeMask = (1u << static_cast<uint32_t>(change));
    const unsigned int newChangesMask = _requestedStateUpdatedMask.fetchAndOrOrdered(changeMask) | changeMask;

    // Notify all observers
    stateChangeObservable.postNotify(this, change, MapRendererStateChanges(newChangesMask));

    // Since our current state is invalid, frame is also invalidated
    invalidateFrame();
}

void OsmAnd::MapRenderer::validateConfigurationChange(const ConfigurationChange& change)
{
    bool invalidateMapLayers = false;
    invalidateMapLayers = invalidateMapLayers || (change == ConfigurationChange::ColorDepthForcing);
    if (invalidateMapLayers)
        getResources().invalidateResourcesOfType(MapRendererResourceType::MapLayer);

    bool invalidateSymbols = false;
    invalidateSymbols = invalidateSymbols || (change == ConfigurationChange::ColorDepthForcing);
    if (invalidateSymbols)
        getResources().invalidateResourcesOfType(MapRendererResourceType::Symbols);
}

bool OsmAnd::MapRenderer::updateInternalState(
    MapRendererInternalState& outInternalState,
    const MapRendererState& state,
    const MapRendererConfiguration& configuration,
    const CalculationSteps neededSteps /* = Complete */) const
{
    return true;
}

void OsmAnd::MapRenderer::invalidateFrame()
{
    // Increment frame-invalidated counter by 1
    _frameInvalidatesCounter.fetchAndAddOrdered(1);

    QReadLocker scopedLocker(&_setupOptionsLock);

    // Request frame, if such callback is defined
    if (_setupOptions.frameUpdateRequestCallback)
        _setupOptions.frameUpdateRequestCallback(this);
}

void OsmAnd::MapRenderer::gpuWorkerThreadProcedure()
{
    // Capture thread ID
    _gpuWorkerThreadId = QThread::currentThreadId();

    {
        QReadLocker scopedLocker(&_setupOptionsLock);

        // Call prologue if such exists
        if (_setupOptions.gpuWorkerThreadPrologue)
            _setupOptions.gpuWorkerThreadPrologue(this);
    }

    _gpuWorkerThreadStarted.release();

    for (;;)
    {
        {
            // Check for shutdown under the wakeup mutex so the final wake cannot be missed.
            QMutexLocker scopedLocker(&_gpuWorkerThreadWakeupMutex);
            if (!_gpuWorkerThreadIsAlive)
                break;
            REPEAT_UNTIL(_gpuWorkerThreadWakeup.wait(&_gpuWorkerThreadWakeupMutex));
            if (!_gpuWorkerThreadIsAlive)
                break;
        }

        QMutexLocker scopedLocker(&_gpuWorkerThreadActiveMutex);

        if (_gpuWorkerIsSuspended.loadAcquire() < 1)
            processGpuWorker();
    }

    {
        QReadLocker scopedLocker(&_setupOptionsLock);

        // Call epilogue
        if (_setupOptions.gpuWorkerThreadEpilogue)
            _setupOptions.gpuWorkerThreadEpilogue(this);
    }

    _gpuWorkerThreadId = nullptr;
}

void OsmAnd::MapRenderer::processGpuWorker()
{
    if (isInGpuWorkerThread())
    {
        if (OsmAnd::isPerformanceMetricsEnabled())
            OsmAnd::getPerformanceMetrics().syncStart();

        unsigned int resourcesUploadedCount = 0u;
        unsigned int resourcesUnloadedCount = 0u;

        // Upload pending resources to GPU. Draining the whole queue in one call keeps
        // _gpuWorkerThreadActiveMutex held for as long as that takes, and a frame that wants to
        // suspend the worker before encoding then waits for all of it. Slicing lets the worker be
        // stopped between resources - but every slice costs a full walk of all resource
        // collections, so it stays off (0) unless the platform asked for it.
        const auto uploadsPerSlice = _setupOptions.gpuWorkerUploadSliceSize;
        int unprocessedRequests = 0;
        do
        {
            const auto requestsToProcess = _resourcesGpuSyncRequestsCounter.fetchAndAddOrdered(0);
            unsigned int resourcesUploaded = 0u;
            unsigned int resourcesUnloaded = 0u;
            bool moreThanSliceAvailable = false;
            do
            {
                unsigned int slicedUploaded = 0u;
                unsigned int slicedUnloaded = 0u;
                moreThanSliceAvailable = false;
                _resources->syncResourcesInGPU(
                    uploadsPerSlice, &moreThanSliceAvailable, &slicedUploaded, &slicedUnloaded);
                resourcesUploaded += slicedUploaded;
                resourcesUnloaded += slicedUnloaded;
            } while (uploadsPerSlice > 0
                && moreThanSliceAvailable
                && _gpuWorkerThreadIsAlive
                && _gpuWorkerYieldRequested.loadAcquire() < 1);
            if (resourcesUploaded > 0 || resourcesUnloaded > 0)
            {
                invalidateFrame();
                resourcesUploadedCount += resourcesUploaded;
                resourcesUnloadedCount += resourcesUnloaded;
            }
            unprocessedRequests = _resourcesGpuSyncRequestsCounter.fetchAndAddOrdered(-requestsToProcess) - requestsToProcess;

        } while (_gpuWorkerThreadIsAlive
            && unprocessedRequests > 0
            && _gpuWorkerYieldRequested.loadAcquire() < 1);

        if (OsmAnd::isPerformanceMetricsEnabled())
            OsmAnd::getPerformanceMetrics().syncFinish(resourcesUploadedCount, resourcesUnloadedCount);
    }
    else if (isInRenderThread())
    {
        // To reduce FPS drop, upload not more than 1 resource per frame.
        const auto requestsToProcess = _resourcesGpuSyncRequestsCounter.fetchAndAddOrdered(0);
        bool moreUploadThanLimitAvailable = false;
        unsigned int resourcesUploaded = 0u;
        unsigned int resourcesUnloaded = 0u;
        _resources->syncResourcesInGPU(1u, &moreUploadThanLimitAvailable, &resourcesUploaded, &resourcesUnloaded);
        const auto unprocessedRequests =
            _resourcesGpuSyncRequestsCounter.fetchAndAddOrdered(-requestsToProcess) - requestsToProcess;

        // If any resource was uploaded or there is more resources to uploaded, invalidate frame
        // to use that resource
        if (resourcesUploaded > 0 || moreUploadThanLimitAvailable || resourcesUnloaded > 0 || unprocessedRequests > 0)
            invalidateFrame();
    }
    else
    {
        LogPrintf(LogSeverityLevel::Error, "MapRenderer::processGpuWorker() was called from invalid thread");
        assert(false);
    }

    // Process GPU dispatcher
    _gpuThreadDispatcher.runAll();
}

OsmAnd::MapRendererState OsmAnd::MapRenderer::getFreshState(bool& isFresh) const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (isFresh = _requestedState.isChanged)
        _requestedState.isChanged = false;

    return _requestedState;
}

bool OsmAnd::MapRenderer::initializeRendering(bool fresh /* = true */)
{
    QMutexLocker scopedLocker(&_initializationLock);

    if (_isRenderingInitialized)
    {
        if (fresh)
            return false;
        else
        {
            // Don't reinitialize already initialized renderer - remove this block if reinitialized renderer is needed
            _renderThreadId = QThread::currentThreadId();
            invalidateFrame();
            return true;
        }
    }

    bool ok;

    if (_isRenderingInitialized)
    {
        _renderThreadId = QThread::currentThreadId();

        ok = doReleaseRendering(false);
        if (!ok)
            return false;

        ok = gpuAPI->release(false);
        if (!ok)
            return false;
    }
    else
        _resourcesGpuSyncRequestsCounter.storeRelaxed(0);

    ok = gpuAPI->initialize();
    if (!ok)
        return false;

    if (!_isRenderingInitialized)
    {
        ok = preInitializeRendering();
        if (!ok)
            return false;
    }

    ok = doInitializeRendering(_isRenderingInitialized);
    if (!ok)
        return false;

    if (!_isRenderingInitialized)
    {
        ok = postInitializeRendering();
        if (!ok)
            return false;
    }

    // Once rendering is initialized, invalidate frame
    invalidateFrame();

    return true;
}

bool OsmAnd::MapRenderer::preInitializeRendering()
{
    if (_isRenderingInitialized)
        return false;

    gpuContextIsLost = false;

    // Capture render thread ID, since rendering must be performed from
    // same thread where it was initialized
    _renderThreadId = QThread::currentThreadId();

    // Initialize various values
    _gpuWorkerThreadId = nullptr;
    _currentConfigurationInvalidatedMask = std::numeric_limits<uint32_t>::max();
    _requestedStateUpdatedMask = std::numeric_limits<uint32_t>::max();

    // Create resources
    assert(!static_cast<bool>(_resources));
    // A manager left to the process exit keeps its resources, so it is never destructed
    _resources.reset(new MapRendererResourcesManager(this),
        []
        (MapRendererResourcesManager* const resources)
        {
            if (!resources->isLeftToProcessExit)
                delete resources;
        });
    if (!_resources->initializeDefaultResources())
        return false;

    auto maxResourceThreadsLimit = _maxResourceThreadsLimit;
    if (maxResourceThreadsLimit > 0)
        _resources->setResourceWorkerThreadsLimit(maxResourceThreadsLimit);

    return true;
}

bool OsmAnd::MapRenderer::doInitializeRendering(bool reinitialize)
{
    if (reinitialize)
        return true;

    QReadLocker scopedLocker(&_setupOptionsLock);

    // Create GPU worker thread
    if (_setupOptions.gpuWorkerThreadEnabled)
    {
        const auto thread = new Concurrent::Thread(std::bind(&MapRenderer::gpuWorkerThreadProcedure, this));
        _gpuWorkerThread.reset(thread);
    }

    return true;
}

bool OsmAnd::MapRenderer::postInitializeRendering()
{
    _isRenderingInitialized = true;

    // GPU worker should not be suspended initially
    _gpuWorkerIsSuspended.storeRelease(0);

    // Start GPU worker (if it exists)
    if (_gpuWorkerThread)
    {
        _gpuWorkerThreadIsAlive = true;
        _gpuWorkerThread->start();
        _gpuWorkerThreadStarted.acquire();
    }

    return true;
}

bool OsmAnd::MapRenderer::update(IMapRenderer_Metrics::Metric_update* const metric /*= nullptr*/)
{
    assert(_renderThreadId == QThread::currentThreadId());

    bool ok = true;

    Stopwatch totalStopwatch(metric != nullptr);

    ok = ok && preUpdate(metric);
    ok = ok && doUpdate(metric);
    ok = ok && postUpdate(metric);

    if (metric)
        metric->elapsedTime = totalStopwatch.elapsed();

    return ok;
}

bool OsmAnd::MapRenderer::preUpdate(IMapRenderer_Metrics::Metric_update* const metric)
{
    // Check for resources updates
    Stopwatch updatesStopwatch(metric != nullptr);
    const auto& mapState = getMapState();
    if (_resources->checkForUpdatesAndApply(mapState))
        invalidateFrame();
    if (metric)
        metric->elapsedTimeForUpdatesProcessing = updatesStopwatch.elapsed();

    return true;
}

bool OsmAnd::MapRenderer::doUpdate(IMapRenderer_Metrics::Metric_update* const metric)
{
    // If GPU worker thread is not enabled, upload resource to GPU from render thread.
    if (!_gpuWorkerThread)
    {
        QMutexLocker scopedLocker(&_gpuWorkerThreadActiveMutex);

        if (_gpuWorkerIsSuspended.loadAcquire() < 1)
            processGpuWorker();
    }

    // Process render thread dispatcher
    Stopwatch renderThreadDispatcherStopwatch(metric != nullptr);
    _renderThreadDispatcher.runAll();
    if (metric)
        metric->elapsedTimeForRenderThreadDispatcher = renderThreadDispatcherStopwatch.elapsed();

    return true;
}

bool OsmAnd::MapRenderer::postUpdate(IMapRenderer_Metrics::Metric_update* const metric)
{
    return true;
}

bool OsmAnd::MapRenderer::prepareFrame(IMapRenderer_Metrics::Metric_prepareFrame* const metric /*= nullptr*/)
{
    assert(_renderThreadId == QThread::currentThreadId());

    bool ok = true;

    Stopwatch totalStopwatch(metric != nullptr);

    ok = ok && prePrepareFrame();
    ok = ok && doPrepareFrame();
    ok = ok && postPrepareFrame();

    if (metric)
        metric->elapsedTime = totalStopwatch.elapsed();

    if (ok)
        framePreparedObservable.postNotify(this);

    return ok;
}

bool OsmAnd::MapRenderer::prePrepareFrame()
{
    if (!_isRenderingInitialized)
        return false;

    bool ok = true;

    // Update debug settings if needed
    const auto currentDebugSettingsInvalidatedCounter = _currentDebugSettingsInvalidatedCounter.fetchAndAddOrdered(0);
    if (currentDebugSettingsInvalidatedCounter > 0)
    {
        updateCurrentDebugSettings();

        _currentDebugSettingsInvalidatedCounter.fetchAndAddOrdered(-currentDebugSettingsInvalidatedCounter);
    }

    // If we have current configuration invalidated, we need to update it
    // and invalidate frame
    const unsigned int currentConfigurationInvalidatedMask = _currentConfigurationInvalidatedMask.fetchAndStoreOrdered(0);
    if (currentConfigurationInvalidatedMask != 0)
    {
        // Capture configuration
        QReadLocker scopedLocker(&_configurationLock);

        _requestedConfiguration->copyTo(*_currentConfiguration);
    }

    // Update configuration
    if (currentConfigurationInvalidatedMask != 0)
    {
        ok = updateCurrentConfiguration(currentConfigurationInvalidatedMask);
        if (!ok)
        {
            _currentConfigurationInvalidatedMask.fetchAndOrOrdered(currentConfigurationInvalidatedMask);
            invalidateFrame();
            return false;
        }
    }

    // Set corrected map target in case heightmap data became available
    {
        QMutexLocker scopedLocker(&_requestedStateMutex);

        // The re-anchoring is perspective parallax compensation: with a
        // flattened mesh (displacementScaleFactor 0 — the topo print) the
        // rendered terrain has no displacement, so compensating the camera
        // for heights that are not drawn only moves the target away from
        // what the scene shows.
        bool adjustTarget =
        _requestedState.fixedPixel.x >= 0 && _requestedState.fixedPixel.y >= 0
            && _requestedState.elevationConfiguration.displacementScaleFactor != 0.0f
            && (!_targetIsElevated || _requestedState.fixedHeight == 0.0f)
            && _requestedState.elevationDataProvider && _requestedState.fixedLocation31 == _requestedState.target31
            && isLocationHeightAvailable(_requestedState, _requestedState.target31);
        if (adjustTarget)
        {
            _targetIsElevated = true;
            setMapTarget(_requestedState);
        }
    }

    // Deal with state
    bool isNew = false;
    unsigned int requestedStateUpdatedMask;
    if ((requestedStateUpdatedMask = _requestedStateUpdatedMask.fetchAndStoreOrdered(0)) != 0)
    {
        QMutexLocker scopedLocker(&_requestedStateMutex);

        // Update internal state, that is derived from requested state and configuration
        isNew = updateInternalState(*getInternalStateRef(), _requestedState, *currentConfiguration);

        // Elevate and zoom out if camera is too close to the ground.
        // Same flattened-mesh exemption as the re-anchoring above: with
        // displacementScaleFactor 0 there is no drawn elevation to make
        // room for, and the zoom-out only traded against the print's
        // target writes into a two-state oscillation.
        PointF zoomAndTilt;
        if (isNew && !_ignoreTargetElevation
            && _requestedState.elevationConfiguration.displacementScaleFactor != 0.0f
            && getExtraZoomAndTiltForRelief(_requestedState, zoomAndTilt))
        {
            _requestedState.isChanged = true;
            const auto zoom = zoomAndTilt.x +
                _requestedState.zoomLevel + Utilities::visualZoomToFraction(_requestedState.visualZoom);
            const auto elevationAngle = zoomAndTilt.y + _requestedState.elevationAngle;
            float minVisualZoom;
            const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);
            const auto zoomLevel = qBound(
                minZoomLevelLimit,
                static_cast<ZoomLevel>(qRound(zoom)),
                _requestedState.maxZoomLimit);
            const auto zoomFraction = zoom - zoomLevel;
            if (zoomFraction >= -0.5f && zoomFraction <= 0.5f && elevationAngle <= 90.0f)
            {
                const auto visualZoom = Utilities::zoomFractionToVisual(zoomFraction);
                _requestedState.zoomLevel = zoomLevel;
                _requestedState.visualZoom =
                    zoomLevel == minZoomLevelLimit ? qMax(visualZoom, minVisualZoom) : visualZoom;
                _requestedState.elevationAngle = elevationAngle;
                setMapTargetOnly(_requestedState, _requestedState.fixedLocation31, 0.0f, false, true);
                _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
                const auto changeMask = (1u << static_cast<uint32_t>(MapRendererStateChange::Zoom));
                _requestedStateUpdatedMask.fetchAndOrOrdered(changeMask);
                isNew = false;
                _hitSurface.storeRelease(1);
            }
        }

        // Capture new state
        _currentState = _requestedState;
    }

    if (requestedStateUpdatedMask != 0)
    {
        ok = handleStateChange(_currentState, requestedStateUpdatedMask);
        if (!ok)
        {
            _requestedStateUpdatedMask.fetchAndOrOrdered(requestedStateUpdatedMask);
            invalidateFrame();
            return false;
        }
    }

    // Update internal state, that is derived from current state and configuration
    if (requestedStateUpdatedMask != 0 || currentConfigurationInvalidatedMask != 0)
    {
        if (!isNew)
            isNew = updateInternalState(*getInternalStateRef(), _currentState, *currentConfiguration);

        // Anyways, invalidate the frame
        invalidateFrame();

        if (!isNew)
        {
            // In case updating internal state failed, restore changes as not-applied
            if (requestedStateUpdatedMask != 0)
                _requestedStateUpdatedMask.fetchAndOrOrdered(requestedStateUpdatedMask);
            if (currentConfigurationInvalidatedMask != 0)
                _currentConfigurationInvalidatedMask.fetchAndOrOrdered(currentConfigurationInvalidatedMask);

            return false;
        }

        _currentState.metersPerPixel = getPixelsToMetersScaleFactor(_currentState, getInternalState());
        _currentState.visibleBBox31 = getVisibleBBox31(getInternalState());
        _currentState.visibleBBoxShifted = getVisibleBBoxShifted(getInternalState());

        const auto detailedZoomLevel = static_cast<int>(setTileZoomLevel(_currentState, getInternalState()));
        if (_detailedZoomLevel.fetchAndStoreAcquire(detailedZoomLevel) != detailedZoomLevel)
        {
            const auto changeMask = (1u << static_cast<uint32_t>(MapRendererStateChange::DetailLevel));
            _requestedStateUpdatedMask.fetchAndOrOrdered(changeMask);
        }
    }

    return true;
}

bool OsmAnd::MapRenderer::doPrepareFrame()
{
    // Validate resources:
    // If any resources were validated, they will be updated by worker thread during postPrepareFrame
    _resources->validateResources();

    return true;
}

bool OsmAnd::MapRenderer::postPrepareFrame()
{
    // Tell resources to update snapshots of resources collections
    if (!_resources->updateCollectionsSnapshots())
        invalidateFrame();

    return true;
}

bool OsmAnd::MapRenderer::renderFrame(IMapRenderer_Metrics::Metric_renderFrame* const metric /*= nullptr*/)
{
    assert(_renderThreadId == QThread::currentThreadId());

    bool ok = true;

    Stopwatch totalStopwatch(metric != nullptr);

    if (currentDebugSettings->debugStageEnabled && metric == nullptr)
    {
        auto atlasRendererMetrics = std::make_shared<AtlasMapRenderer_Metrics::Metric_renderFrame>();
        ok = ok && preRenderFrame(atlasRendererMetrics.get());
        ok = ok && doRenderFrame(atlasRendererMetrics.get());
        ok = ok && postRenderFrame(atlasRendererMetrics.get());
    }
    else
    {
        ok = ok && preRenderFrame(metric);
        ok = ok && doRenderFrame(metric);
        ok = ok && postRenderFrame(metric);
    }

    if (metric)
        metric->elapsedTime = totalStopwatch.elapsed();

    if (!ok && _isRenderingInitialized)
        invalidateFrame();

    // Frame boundary: the work queues and the resources manager reflect the
    // just-rendered state — the right place to detect idle transitions for
    // the offscreen-completion callback (fires only on true/false flips).
    notifyIdleStateTransitionIfNeeded();

    return ok;
}

bool OsmAnd::MapRenderer::preRenderFrame(IMapRenderer_Metrics::Metric_renderFrame* const metric)
{
    if (!_isRenderingInitialized)
        return false;

    // Capture how many "frame-invalidates" are going to be processed
    _frameInvalidatesToBeProcessed = _frameInvalidatesCounter.fetchAndAddOrdered(0);

    return true;
}

bool OsmAnd::MapRenderer::postRenderFrame(IMapRenderer_Metrics::Metric_renderFrame* const metric)
{
    // Decrement "frame-invalidates" counter by amount of processed "frame-invalidates"
    _frameInvalidatesCounter.fetchAndAddOrdered(-_frameInvalidatesToBeProcessed);
    _frameInvalidatesToBeProcessed = 0;

    // Flush all pending GPU commands
    flushRenderCommands();

    return true;
}

bool OsmAnd::MapRenderer::releaseRendering(bool gpuContextLost)
{
    if (!gpuContextLost)
        assert(_renderThreadId == QThread::currentThreadId());

    // The rendering lifecycle is over: a callback registered by a previous
    // consumer must not observe (or fire into) a reused renderer.
    clearIdleStateChangedCallback();

    QMutexLocker scopedLocker(&_initializationLock);

    if (gpuContextLost)
        gpuContextIsLost = true;

    {
        QWriteLocker scopedLocker(&_setupOptionsLock);

        _setupOptions.gpuWorkerThreadEnabled = false;
        _setupOptions.frameUpdateRequestCallback = nullptr;
    }

    if (!_isRenderingInitialized)
        return false;

    bool ok;

    ok = preReleaseRendering(gpuContextLost);
    if (!ok)
        return false;

    ok = doReleaseRendering(gpuContextLost);
    if (!ok)
        return false;

    ok = postReleaseRendering(gpuContextLost);
    if (!ok)
        return false;

    // After all release procedures, release render API
    ok = gpuAPI->release(gpuContextLost);
    if (!ok)
        return false;

    return true;
}

bool OsmAnd::MapRenderer::preReleaseRendering(const bool gpuContextLost)
{
    return true;
}

bool OsmAnd::MapRenderer::doReleaseRendering(const bool gpuContextLost)
{
    return true;
}

void OsmAnd::MapRenderer::waitForGpuWorkerSync(const int timeoutMs)
{
    // The dispatcher runs after GPU sync and can outlive the timed wait.
    const auto completed = std::make_shared<QSemaphore>();
    _gpuThreadDispatcher.invokeAsync([completed]() { completed->release(); });
    requestResourcesUploadOrUnload();
    completed->tryAcquire(1, timeoutMs);
}

bool OsmAnd::MapRenderer::postReleaseRendering(const bool gpuContextLost)
{
    // Resume the worker before anything waits on it: a suspended one skips processGpuWorker(), and
    // with it the dispatcher that the wait below expects to be run
    {
        QMutexLocker scopedLocker(&_gpuWorkerThreadActiveMutex);

        _gpuWorkerIsSuspended.storeRelease(0);
    }

    if (_gpuWorkerThread)
        waitForGpuWorkerSync(2000);

    const bool leaveResources = _setupOptions.leaveResourcesToProcessExit;

    // Release resources (to let all resources be released)
    if (leaveResources)
        _resources->stopResourceWorkers();
    else
        _resources->releaseAllResources(gpuContextLost);

    // Stop GPU worker if it exists
    if (_gpuWorkerThread)
    {
        {
            QMutexLocker scopedLocker(&_gpuWorkerThreadWakeupMutex);
            _gpuWorkerThreadIsAlive = false;
            _gpuWorkerThreadWakeup.wakeAll();
        }

        // Wait until thread will exit
        REPEAT_UNTIL(_gpuWorkerThread->wait());

        // And destroy thread object
        _gpuWorkerThread.reset();
    }

    // Keep the worker callbacks until its epilogue has completed.
    {
        QWriteLocker scopedLocker(&_setupOptionsLock);

        _setupOptions.gpuWorkerThreadPrologue = nullptr;
        _setupOptions.gpuWorkerThreadEpilogue = nullptr;
    }

    // With every worker gone nothing runs against the resources, so their GPU references can be
    // dropped without unloading and the rest left for the process exit to reclaim
    if (leaveResources)
        _resources->leaveAllResources();

    _resources->releaseDefaultResources(gpuContextLost);
    _resources.reset();
    // The manager unlocks this from its destructor, which a left one never runs
    if (!leaveResources && resourcesAreInUse.try_lock_for(std::chrono::seconds(2)))
        resourcesAreInUse.unlock();

    _isRenderingInitialized = false;

    return true;
}

bool OsmAnd::MapRenderer::handleStateChange(const MapRendererState& state, MapRendererStateChanges mask)
{
    bool ok = true;

    // Process updating of providers
    ok = ok && _resources->updateBindingsAndTime(state, mask);

    return ok;
}

bool OsmAnd::MapRenderer::isIdle() const
{
    if (_resourcesGpuSyncRequestsCounter.loadAcquire() > 0)
        return false;
    if (_renderThreadDispatcher.queueSize() > 0)
        return false;
    if (_currentDebugSettingsInvalidatedCounter.loadAcquire() > 0)
        return false;
    if (_currentConfigurationInvalidatedMask.loadAcquire() != 0)
        return false;
    if (_requestedStateUpdatedMask.loadAcquire() != 0)
        return false;
    if (_resources->_invalidatedResourcesTypesMask.loadAcquire() != 0)
        return false;
    if (_resources->_resourcesRequestTasksCounter.loadAcquire() > 0)
        return false;
    if (_frameInvalidatesCounter.loadAcquire() > 0)
        return false;
    if (_resources->collectionsSnapshotsInvalidated())
        return false;
    if (!_resources->eachResourceIsUploadedOrUnavailable())
        return false;
    if (_resources->updatesPresent())
        return false;

    return true;
}

QString OsmAnd::MapRenderer::getGpuMemoryStats() const
{
    return gpuAPI->getMemoryStats();
}

OsmAnd::IMapRenderer::ProgressSnapshot OsmAnd::MapRenderer::getProgressSnapshot() const
{
    ProgressSnapshot snapshot;

    const auto resourceCounts = _resources->countResourcesByState();
    snapshot.totalResources = resourceCounts.total;
    snapshot.uploadedResources = resourceCounts.uploaded;
    snapshot.unavailableResources = resourceCounts.unavailable;
    snapshot.pendingResources = resourceCounts.pending;
    snapshot.pendingRequestTasks = _resources->_resourcesRequestTasksCounter.loadAcquire();
    snapshot.dispatcherQueueSize = _renderThreadDispatcher.queueSize();
    snapshot.frameId = _frameInvalidatesCounter.loadAcquire();
    snapshot.idle = isIdle();

    return snapshot;
}

void OsmAnd::MapRenderer::setIdleStateChangedCallback(const IdleStateChangedCallback& callback)
{
    // Compute the baseline before taking any lock: isIdle() walks the whole
    // resources manager under its read lock, and holding the state mutex
    // during that would stall every state setter for the duration.
    const bool idleNow = isIdle();
    QMutexLocker scopedLocker(&_idleCallbackMutex);
    _idleStateChangedCallback = callback;
    // Re-baseline: the next transition is reported relative to the state
    // observed at registration, so a listener that registers while the
    // renderer is already idle does not immediately fire a stale "finished".
    _lastIdleState.storeRelease(idleNow ? 1 : 0);
}

void OsmAnd::MapRenderer::clearIdleStateChangedCallback()
{
    QMutexLocker scopedLocker(&_idleCallbackMutex);
    _idleStateChangedCallback = IdleStateChangedCallback();
}

void OsmAnd::MapRenderer::notifyIdleStateTransitionIfNeeded()
{
    // Copy the callable under the lock and invoke the copy outside: a
    // concurrent registration/clear destroys the previous callable, and the
    // render thread must never read or call a torn std::function.
    _idleCallbackMutex.lock();
    if (!_idleStateChangedCallback)
    {
        _idleCallbackMutex.unlock();
        return;
    }
    const IdleStateChangedCallback callback = _idleStateChangedCallback;
    _idleCallbackMutex.unlock();

    // Only the render thread reports transitions: isIdle() reads the
    // resources manager and the work queues, which is meaningful exactly at
    // the frame boundary where this is called.
    if (!_idleCallbackInFrame.testAndSetOrdered(0, 1))
        return;

    const bool idleNow = isIdle();
    _idleCallbackInFrame.storeRelease(0);

    const bool previous = _lastIdleState.fetchAndStoreOrdered(idleNow ? 1 : 0) != 0;
    if (idleNow != previous)
    {
        callback(idleNow);
    }
}

QString OsmAnd::MapRenderer::getNotIdleReason() const
{
    QStringList notIdleReasons;
    bool shouldDumpResources = false;

    if (_resources->updatesPresent())
        notIdleReasons += QLatin1String("_resources->updatesPresent()");
    if ((_resourcesGpuSyncRequestsCounter.loadAcquire() > 0))
        notIdleReasons += QLatin1String("(_resourcesGpuSyncRequestsCounter.loadAcquire() > 0)");
    if (_renderThreadDispatcher.queueSize() > 0)
        notIdleReasons += QLatin1String("(_renderThreadDispatcher.queueSize() > 0)");
    if (_currentDebugSettingsInvalidatedCounter.loadAcquire() > 0)
        notIdleReasons += QLatin1String("(_currentDebugSettingsInvalidatedCounter.loadAcquire() > 0)");
    if (_currentConfigurationInvalidatedMask.loadAcquire() != 0)
        notIdleReasons += QLatin1String("(_currentConfigurationInvalidatedMask.loadAcquire() != 0)");
    if (_requestedStateUpdatedMask.loadAcquire() != 0)
        notIdleReasons += QLatin1String("(_requestedStateUpdatedMask.loadAcquire() != 0)");
    if (_resources->_invalidatedResourcesTypesMask.loadAcquire() != 0)
        notIdleReasons += QLatin1String("(_resources->_invalidatedResourcesTypesMask.loadAcquire() != 0)");
    if (_resources->_resourcesRequestTasksCounter.loadAcquire() > 0)
        notIdleReasons += QLatin1String("(_resources->_resourcesRequestTasksCounter.loadAcquire() > 0)");
    if (_resources->collectionsSnapshotsInvalidated())
        notIdleReasons += QLatin1String("_resources->collectionsSnapshotsInvalidated()");
    if (_frameInvalidatesCounter.loadAcquire() > 0)
        notIdleReasons += QLatin1String("(_frameInvalidatesCounter.loadAcquire() > 0)");
    if (!_resources->eachResourceIsUploadedOrUnavailable())
    {
        notIdleReasons += QLatin1String("!_resources->eachResourceIsUploadedOrUnavailable()");
        shouldDumpResources = true;
    }

    if (shouldDumpResources)
        dumpResourcesInfo();

    return notIdleReasons.join(QLatin1String("; "));
}

bool OsmAnd::MapRenderer::suspendGpuWorker()
{
    // Ask first, wait second: the worker checks this between upload slices, so by the time the
    // mutex below is free it has stopped at a slice boundary rather than after the whole queue.
    _gpuWorkerYieldRequested.storeRelease(1);

    QMutexLocker scopedLocker(&_gpuWorkerThreadActiveMutex);

    // The worker is now parked and cannot restart while this mutex is held, so the request has
    // served its purpose - leaving it set would stop the worker slicing once it resumes.
    _gpuWorkerYieldRequested.storeRelease(0);

    if (_gpuWorkerIsSuspended.loadAcquire() > 0)
        return false;

    _gpuWorkerIsSuspended.storeRelease(1);

    return true;
}

bool OsmAnd::MapRenderer::resumeGpuWorker()
{
    if (_gpuWorkerIsSuspended.loadAcquire() < 1)
        return false;

    _gpuWorkerIsSuspended.storeRelease(0);

    if (_gpuWorkerThread)
    {
        QMutexLocker scopedLocker(&_gpuWorkerThreadWakeupMutex);
        _gpuWorkerThreadWakeup.wakeAll();
    }
    else
        invalidateFrame();

    return true;
}

void OsmAnd::MapRenderer::reloadEverything()
{
    _resources->invalidateAllResources();
}

const OsmAnd::MapRendererResourcesManager& OsmAnd::MapRenderer::getResources() const
{
    return *_resources.get();
}

OsmAnd::MapRendererResourcesManager& OsmAnd::MapRenderer::getResources()
{
    return *_resources.get();
}

std::shared_ptr<OsmAnd::MapRendererResourcesManager>& OsmAnd::MapRenderer::getResourcesSharedPtr()
{
    return _resources;
}

void OsmAnd::MapRenderer::onValidateResourcesOfType(const MapRendererResourceType type)
{
    // Empty stub
}

void OsmAnd::MapRenderer::requestResourcesUploadOrUnload()
{
    _resourcesGpuSyncRequestsCounter.fetchAndAddOrdered(1);

    if (_gpuWorkerThread)
    {
        QMutexLocker scopedLocker(&_gpuWorkerThreadWakeupMutex);
        _gpuWorkerThreadWakeup.wakeAll();
    }
    else
        invalidateFrame();
}

bool OsmAnd::MapRenderer::adjustImageToConfiguration(
    const sk_sp<const SkImage>& input,
    sk_sp<SkImage>& output,
    const AlphaChannelPresence alphaChannelPresence /*= AlphaChannelPresence::Undefined*/) const
{
    // There's no way to convert empty input
    if (!input)
    {
        return false;
    }

    // Check if we're going to convert
    bool doConvert = false;
    const bool force16bit =
        (currentConfiguration->limitTextureColorDepthBy16bits && input->colorType() == SkColorType::kRGBA_8888_SkColorType);
    const bool unsupportedFormat =
        (input->colorType() != SkColorType::kRGBA_8888_SkColorType) &&
        (input->colorType() != SkColorType::kARGB_4444_SkColorType) &&
        (input->colorType() != SkColorType::kRGB_565_SkColorType);
    doConvert = doConvert || force16bit;
    doConvert = doConvert || unsupportedFormat;

    // Check if we need alpha
    auto convertedAlphaChannelPresence = alphaChannelPresence;
    if (doConvert && (convertedAlphaChannelPresence == AlphaChannelPresence::Unknown))
    {
        SkPixmap pixmap;
        if (input->peekPixels(&pixmap))
        {
            convertedAlphaChannelPresence = pixmap.computeIsOpaque()
                ? AlphaChannelPresence::NotPresent
                : AlphaChannelPresence::Present;
        }
    }

    // If we have limit of 16bits per pixel in bitmaps, convert to ARGB(4444) or RGB(565)
    if (force16bit)
    {
        const auto colorSpace = input->refColorSpace();
        const auto convertedImage = input->makeColorTypeAndColorSpace(
            convertedAlphaChannelPresence == AlphaChannelPresence::Present
                ? SkColorType::kARGB_4444_SkColorType
                : SkColorType::kRGB_565_SkColorType,
            colorSpace ? colorSpace : SkColorSpace::MakeSRGB()
        );
        if (!convertedImage)
        {
            return false;
        }

        output = convertedImage;
        return true;
    }

    // If we have any other unsupported format, convert to proper 16bit or 32bit
    if (unsupportedFormat)
    {
        const auto colorSpace = input->refColorSpace();
        const auto convertedImage = input->makeColorTypeAndColorSpace(
            currentConfiguration->limitTextureColorDepthBy16bits
                ? (convertedAlphaChannelPresence == AlphaChannelPresence::Present
                    ? SkColorType::kARGB_4444_SkColorType
                    : SkColorType::kRGB_565_SkColorType)
                : SkColorType::kRGBA_8888_SkColorType,
            colorSpace ? colorSpace : SkColorSpace::MakeSRGB()
        );
        if (!convertedImage)
        {
            return false;
        }

        output = convertedImage;
        return true;
    }

    return false;
}

sk_sp<const SkImage> OsmAnd::MapRenderer::adjustImageToConfiguration(
    const sk_sp<const SkImage>& input,
    const AlphaChannelPresence alphaChannelPresence /*= AlphaChannelPresence::Undefined*/) const
{
    sk_sp<SkImage> output;
    if (adjustImageToConfiguration(input, output, alphaChannelPresence))
        return output;
    return input;
}

void OsmAnd::MapRenderer::publishMapSymbol(
    const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
    const std::shared_ptr<const MapSymbol>& symbol,
    const std::shared_ptr<MapRendererBaseResource>& resource)
{
    QWriteLocker scopedLocker(&_publishedMapSymbolsByOrderLock);

    doPublishMapSymbol(symbolGroup, symbol, resource);
}

void OsmAnd::MapRenderer::batchPublishMapSymbols(const QList< PublishOrUnpublishMapSymbol >& mapSymbolsToPublish)
{
    QWriteLocker scopedLocker(&_publishedMapSymbolsByOrderLock);

    for (const auto& mapSymbolToPublish : constOf(mapSymbolsToPublish))
        doPublishMapSymbol(mapSymbolToPublish.symbolGroup, mapSymbolToPublish.symbol, mapSymbolToPublish.resource);
}

void OsmAnd::MapRenderer::doPublishMapSymbol(
    const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
    const std::shared_ptr<const MapSymbol>& symbol,
    const std::shared_ptr<MapRendererBaseResource>& resource)
{
#if OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
    // Ensure that this symbol belongs to specified group
    assert(symbolGroup->symbols.contains(std::const_pointer_cast<MapSymbol>(symbol)));
    assert(symbol->groupPtr == symbolGroup.get());
    assert(validatePublishedMapSymbolsIntegrity());
#endif // OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY

    auto& publishedMapSymbols = _publishedMapSymbolsByOrder[symbol->order];
    auto& publishedMapSymbolsByGroup = publishedMapSymbols[symbolGroup];
    auto& publishedSymbolInfo = publishedMapSymbolsByGroup[symbol];
    auto& symbolReferencedResources = publishedSymbolInfo.referenceOrigins;
    if (symbolReferencedResources.isEmpty())
        _publishedMapSymbolsCount.fetchAndAddOrdered(1);
    assert(!symbolReferencedResources.contains(resource));
    symbolReferencedResources.insert(resource);

    _publishedMapSymbolsGroups[symbolGroup] += 1;

#if OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
    LogPrintf(LogSeverityLevel::Debug,
        "Published map symbol %p (group %p, new refs #%d) from %p (new total %d), now referenced from %d resources",
        symbol.get(),
        symbolGroup.get(),
        (unsigned int)_publishedMapSymbolsGroups[symbolGroup],
        resource.get(),
        _publishedMapSymbolsCount.load(),
        symbolReferencedResources.size());
#endif // OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE

#if OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
    assert(validatePublishedMapSymbolsIntegrity());
#endif // OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
}

void OsmAnd::MapRenderer::unpublishMapSymbol(
    const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
    const std::shared_ptr<const MapSymbol>& symbol,
    const std::shared_ptr<MapRendererBaseResource>& resource)
{
    QWriteLocker scopedLocker(&_publishedMapSymbolsByOrderLock);

    doUnpublishMapSymbol(symbolGroup, symbol, resource);
}

void OsmAnd::MapRenderer::batchUnpublishMapSymbols(const QList< PublishOrUnpublishMapSymbol >& mapSymbolsToUnpublish)
{
    QWriteLocker scopedLocker(&_publishedMapSymbolsByOrderLock);

    for (const auto& mapSymbolToUnpublish : constOf(mapSymbolsToUnpublish))
        doUnpublishMapSymbol(mapSymbolToUnpublish.symbolGroup, mapSymbolToUnpublish.symbol, mapSymbolToUnpublish.resource);
}

void OsmAnd::MapRenderer::doUnpublishMapSymbol(
    const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
    const std::shared_ptr<const MapSymbol>& symbol,
    const std::shared_ptr<MapRendererBaseResource>& resource)
{
#if OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
    // Ensure that this symbol belongs to specified group
    assert(symbolGroup->symbols.contains(std::const_pointer_cast<MapSymbol>(symbol)));
    assert(symbol->groupPtr == symbolGroup.get());
    assert(validatePublishedMapSymbolsIntegrity());
#endif // OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY

    const auto itPublishedMapSymbolsByGroup = _publishedMapSymbolsByOrder.find(symbol->order);
    if (itPublishedMapSymbolsByGroup == _publishedMapSymbolsByOrder.end())
    {
        assert(false);
        return;
    }
    auto& publishedMapSymbolsByGroup = *itPublishedMapSymbolsByGroup;

    const auto itPublishedMapSymbols = publishedMapSymbolsByGroup.find(symbolGroup);
    if (itPublishedMapSymbols == publishedMapSymbolsByGroup.end())
    {
        assert(false);
        return;
    }
    auto& publishedMapSymbols = itPublishedMapSymbols->second;

    const auto itPublishedSymbolInfo = publishedMapSymbols.find(symbol);
    if (itPublishedSymbolInfo == publishedMapSymbols.end())
    {
        assert(false);
        return;
    }
    auto& symbolReferencedResources = itPublishedSymbolInfo->referenceOrigins;

    if (!symbolReferencedResources.remove(resource))
    {
        assert(false);
        return;
    }
#if OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
    const auto symbolReferencedResourcesSize = symbolReferencedResources.size();
#endif // OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
    if (symbolReferencedResources.isEmpty())
    {
        _publishedMapSymbolsCount.fetchAndAddOrdered(-1);
        publishedMapSymbols.erase(itPublishedSymbolInfo);
    }
    if (publishedMapSymbols.isEmpty())
        publishedMapSymbolsByGroup.erase(itPublishedMapSymbols);
    if (publishedMapSymbolsByGroup.size() == 0)
        _publishedMapSymbolsByOrder.erase(itPublishedMapSymbolsByGroup);

    // The counter is missing if an exception interrupted doPublishMapSymbol() before it was added
    const auto itGroupRefsCounter = _publishedMapSymbolsGroups.find(symbolGroup);
    if (itGroupRefsCounter == _publishedMapSymbolsGroups.end())
    {
        assert(false);
        return;
    }
    auto& groupRefsCounter = *itGroupRefsCounter;
    groupRefsCounter -= 1;
#if OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
    const auto newGroupRefsCounter = (unsigned int)groupRefsCounter;
#endif // OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
    if (groupRefsCounter == 0)
        _publishedMapSymbolsGroups.erase(itGroupRefsCounter);

#if OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE
    LogPrintf(LogSeverityLevel::Debug,
        "Unpublished map symbol %p (group %p, new refs #%d) from %p (new total %d), now referenced from %d resources",
        symbol.get(),
        symbolGroup.get(),
        newGroupRefsCounter,
        resource.get(),
        _publishedMapSymbolsCount.load(),
        symbolReferencedResourcesSize);
#endif // OSMAND_LOG_MAP_SYMBOLS_REGISTRATION_LIFECYCLE

#if OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
    assert(validatePublishedMapSymbolsIntegrity());
#endif // OSMAND_VERIFY_PUBLISHED_MAP_SYMBOLS_INTEGRITY
}

bool OsmAnd::MapRenderer::validatePublishedMapSymbolsIntegrity()
{
    bool integrityValid = true;

    for (const auto& publishedMapSymbolsEntry : rangeOf(constOf(publishedMapSymbolsByOrder)))
    {
        const auto order = publishedMapSymbolsEntry.key();
        const auto& publishedMapSymbols = publishedMapSymbolsEntry.value();

        for (const auto& publishedMapSymbolsEntry : constOf(publishedMapSymbols))
        {
            const auto& mapSymbolsGroup = publishedMapSymbolsEntry.first;
            const auto& publishedMapSymbolsFromGroup = publishedMapSymbolsEntry.second;

            // Check that all published map symbols belong to specified group
            for (const auto& publishedMapSymbolEntry : rangeOf(constOf(publishedMapSymbolsFromGroup)))
            {
                const auto& publishedMapSymbol = publishedMapSymbolEntry.key();

                bool validated = true;

                if (publishedMapSymbol->groupPtr != mapSymbolsGroup.get())
                    validated = false;

                if (!mapSymbolsGroup->symbols.contains(std::const_pointer_cast<MapSymbol>(publishedMapSymbol)))
                    validated = false;

                if (!validated)
                    integrityValid = false;
            }
        }
    }

    return integrityValid;
}

unsigned int OsmAnd::MapRenderer::getSymbolsCount() const
{
    return _publishedMapSymbolsCount.loadAcquire();
}

bool OsmAnd::MapRenderer::isSymbolsUpdateSuspended(int* const pOutSuspendsCounter /*= nullptr*/) const
{
    const auto suspendsCounter = _suspendSymbolsUpdateCounter.loadAcquire();

    if (pOutSuspendsCounter != nullptr)
        *pOutSuspendsCounter = suspendsCounter;

    return (suspendsCounter > 0);
}

bool OsmAnd::MapRenderer::suspendSymbolsUpdate()
{
    const auto prevCounter = _suspendSymbolsUpdateCounter.fetchAndAddOrdered(+1);
    if (prevCounter == 0)
        invalidateFrame();

    return (prevCounter >= 0);
}

bool OsmAnd::MapRenderer::resumeSymbolsUpdate()
{
    auto prevCounter = _suspendSymbolsUpdateCounter.loadAcquire();
    while (prevCounter > 0)
    {
        if (_suspendSymbolsUpdateCounter.testAndSetOrdered(prevCounter, prevCounter - 1))
            break;

        prevCounter = _suspendSymbolsUpdateCounter.loadAcquire();
    }

    if (prevCounter == 1)
        invalidateFrame();

    return (prevCounter <= 1);
}

int OsmAnd::MapRenderer::getSymbolsUpdateInterval()
{
    return _symbolsUpdateInterval;
}

void OsmAnd::MapRenderer::setSymbolsUpdateInterval(int interval)
{
    _symbolsUpdateInterval = interval;
    invalidateFrame();
}

void OsmAnd::MapRenderer::setSymbolsFade(float durationMs, double clockMs /*= -1.0*/)
{
    _symbolsFadeDuration = durationMs;
    _symbolsFadeClock = clockMs;
}

void OsmAnd::MapRenderer::setUpdateSymbols(bool update)
{
    _updateSymbols = update;
}

bool OsmAnd::MapRenderer::needUpdatedSymbols()
{
    return _updateSymbols;
}

void OsmAnd::MapRenderer::updateSubsection(int subsection)
{
    QMutexLocker scopedLocker(&_subsectionUpdateLock);

    _subsectionsToUpdate.insert(subsection);
}

void OsmAnd::MapRenderer::refreshSubsections(const QSet<int>& subsections)
{
    {
        QMutexLocker scopedLocker(&_subsectionUpdateLock);

        _subsectionsToUpdate.unite(subsections);
    }
    invalidateFrame();
}

QSet<int> OsmAnd::MapRenderer::getSubsectionsToUpdate()
{
    QMutexLocker scopedLocker(&_subsectionUpdateLock);

    auto result = _subsectionsToUpdate;
    _subsectionsToUpdate.clear();
    return result;
}

void OsmAnd::MapRenderer::setSymbolsLoading(bool active)
{
    if (currentDebugSettings->debugStageEnabled || OsmAnd::isPerformanceMetricsEnabled())
    {
        if (_symbolsLoading == false && active == true)
        {
            symbolsLoadingStart.start();
            if (OsmAnd::isPerformanceMetricsEnabled())
                OsmAnd::getPerformanceMetrics().startSymbolsLoading(getState().zoomLevel);
        }
        else if (_symbolsLoading == true && active == false)
        {
            symbolsLoadingTime = symbolsLoadingStart.elapsed();
            if (OsmAnd::isPerformanceMetricsEnabled())
                OsmAnd::getPerformanceMetrics().stopSymbolsLoading(getState().zoomLevel);
        }
    }

    _symbolsLoading = active;
}

bool OsmAnd::MapRenderer::isSymbolsLoadingActive()
{
    return _symbolsLoading;
}

OsmAnd::MapRendererState OsmAnd::MapRenderer::getState() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState;
}

OsmAnd::MapState OsmAnd::MapRenderer::getMapState() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return currentState.getMapState();
}

OsmAnd::MapState OsmAnd::MapRenderer::getFutureState() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState.getMapState();
}

void OsmAnd::MapRenderer::getGridConfiguration(GridConfiguration* gridConfiguration) const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    currentState.getGridConfiguration(gridConfiguration);
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getVisibleArea(AreaI* visibleBBoxShifted, PointI* target31) const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    float minVisualZoom;
    const auto result = qMax(currentState.getVisibleArea(visibleBBoxShifted, target31),
        getMinZoomLimit(currentState, PointI(0, INT32_MAX / 2 + 1), minVisualZoom));
    return result;
}

bool OsmAnd::MapRenderer::isFrameInvalidated() const
{
    return (_frameInvalidatesCounter.loadAcquire() > 0);
}

void OsmAnd::MapRenderer::forcedFrameInvalidate()
{
    invalidateFrame();
}

void OsmAnd::MapRenderer::forcedGpuProcessingCycle()
{
    requestResourcesUploadOrUnload();
}

OsmAnd::Concurrent::Dispatcher& OsmAnd::MapRenderer::getRenderThreadDispatcher()
{
    return _renderThreadDispatcher;
}

OsmAnd::Concurrent::Dispatcher& OsmAnd::MapRenderer::getGpuThreadDispatcher()
{
    return _gpuThreadDispatcher;
}

bool OsmAnd::MapRenderer::setMapLayerProvider(
    const int layerIndex,
    const std::shared_ptr<IMapLayerProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    const auto itMapLayerProvider = _requestedState.mapLayersProviders.find(layerIndex);
    const auto isSet = (itMapLayerProvider != _requestedState.mapLayersProviders.end());

    bool update = forcedUpdate || (!isSet || *itMapLayerProvider != provider);
    if (!update)
        return false;

    if (!isSet || *itMapLayerProvider != provider)
    {
        if (isSet)
            if (const auto raster = std::dynamic_pointer_cast<MapRasterLayerProvider_Software>(*itMapLayerProvider))
                raster->detachFromRenderer();
        if (const auto raster = std::dynamic_pointer_cast<MapRasterLayerProvider_Software>(provider))
            raster->attachToRenderer();
    }

    if (isSet)
        *itMapLayerProvider = provider;
    else
        _requestedState.mapLayersProviders[layerIndex] = provider;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MapLayers_Providers);

    return true;
}

bool OsmAnd::MapRenderer::resetMapLayerProvider(const int layerIndex, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto itMapLayerProvider = _requestedState.mapLayersProviders.find(layerIndex);

    bool update = forcedUpdate || (itMapLayerProvider != _requestedState.mapLayersProviders.end());
    if (!update)
        return false;

    if (itMapLayerProvider != _requestedState.mapLayersProviders.end())
    {
        if (const auto raster = std::dynamic_pointer_cast<MapRasterLayerProvider_Software>(*itMapLayerProvider))
            raster->detachFromRenderer();
        _requestedState.mapLayersProviders.erase(itMapLayerProvider);
    }

    notifyRequestedStateWasUpdated(MapRendererStateChange::MapLayers_Providers);

    return true;
}

bool OsmAnd::MapRenderer::setMapLayerConfiguration(
    const int layerIndex,
    const MapLayerConfiguration& configuration,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!configuration.isValid())
        return false;

    const auto itMapLayerConfiguration = _requestedState.mapLayersConfigurations.find(layerIndex);
    const auto isSet = (itMapLayerConfiguration != _requestedState.mapLayersConfigurations.end());

    bool update = forcedUpdate || (!isSet || *itMapLayerConfiguration != configuration);
    if (!update)
        return false;

    if (isSet)
        *itMapLayerConfiguration = configuration;
    else
        _requestedState.mapLayersConfigurations[layerIndex] = configuration;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MapLayers_Configuration);

    return true;
}

bool OsmAnd::MapRenderer::setElevationDataProvider(
    const std::shared_ptr<IMapElevationDataProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    if (provider->getTileSize() != getElevationDataTileSize())
        return false;

    bool update = forcedUpdate || (_requestedState.elevationDataProvider != provider);
    if (!update)
        return false;

    _requestedState.elevationDataProvider = provider;

    setMapTarget(_requestedState, forcedUpdate);

    if (isRenderingInitialized())
    {
        getResources().invalidateResourcesOfType(MapRendererResourceType::Map3DObjects);
        if (const auto map3DObjectsProvider = std::dynamic_pointer_cast<Map3DObjectsTiledProvider>(_currentState.map3DObjectsProvider))
        {
            map3DObjectsProvider->setElevationDataProvider(provider);
        }
    }

    notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_DataProvider);

    return true;
}

bool OsmAnd::MapRenderer::resetElevationDataProvider(bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || static_cast<bool>(_requestedState.elevationDataProvider);
    if (!update)
        return false;

    // Check there are vector symbols that need elevation provider to be present
    bool withVolumetricSymbols = false;
    for (const auto& keyedSymbolsSubsection : constOf(_requestedState.keyedSymbolsProviders))
    {
        for (const auto& provider : constOf(keyedSymbolsSubsection))
        {
            if (const auto vectorLinesCollection = std::dynamic_pointer_cast<VectorLinesCollection>(provider))
                withVolumetricSymbols = withVolumetricSymbols || vectorLinesCollection->hasVolumetricSymbols;
        }
    }

    if (withVolumetricSymbols)
        _requestedState.elevationDataProvider.reset(new SqliteHeightmapTileProvider());
    else
        _requestedState.elevationDataProvider.reset();

    _requestedState.fixedHeight = 0.0f;

    _requestedState.aimHeight = 0.0f;

    setMapTarget(_requestedState, forcedUpdate);

    if (isRenderingInitialized())
    {
        getResources().invalidateResourcesOfType(MapRendererResourceType::Map3DObjects);
        if (const auto map3DObjectsProvider = std::dynamic_pointer_cast<Map3DObjectsTiledProvider>(currentState.map3DObjectsProvider))
        {
            map3DObjectsProvider->setElevationDataProvider(nullptr);
        }
    }

    notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_DataProvider);

    return true;
}

bool OsmAnd::MapRenderer::setMap3DObjectsProvider(
    const std::shared_ptr<IMapTiledDataProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    bool update = forcedUpdate || (_requestedState.map3DObjectsProvider != provider);
    if (!update)
        return false;

    _requestedState.map3DObjectsProvider = provider;

    if (const auto map3DObjectsProvider = std::dynamic_pointer_cast<Map3DObjectsTiledProvider>(provider))
    {
        map3DObjectsProvider->setElevationDataProvider(_requestedState.elevationDataProvider);
    }

    notifyRequestedStateWasUpdated(MapRendererStateChange::Map3DObjects_Provider);

    return true;
}

bool OsmAnd::MapRenderer::resetMap3DObjectsProvider(bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || static_cast<bool>(_requestedState.map3DObjectsProvider);
    if (!update)
        return false;

    _requestedState.map3DObjectsProvider.reset();
    notifyRequestedStateWasUpdated(MapRendererStateChange::Map3DObjects_Provider);

    return true;
}

bool OsmAnd::MapRenderer::add3DObjectColor(const PointI& location31, const FColorRGB& color)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.map3DObjectsProvider)
    {
        const auto map3DObjectsProvider =
            std::static_pointer_cast<Map3DObjectsTiledProvider>(_requestedState.map3DObjectsProvider);
        map3DObjectsProvider->addObjectColor(TileId::fromXY(location31.x, location31.y), color);
        notifyRequestedStateWasUpdated(MapRendererStateChange::Map3DObjects_Configuration);
        return true;
    }

    return false;
}

bool OsmAnd::MapRenderer::remove3DObjectColor(const PointI& location31)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.map3DObjectsProvider)
    {
        const auto map3DObjectsProvider =
            std::static_pointer_cast<Map3DObjectsTiledProvider>(_requestedState.map3DObjectsProvider);
        if (map3DObjectsProvider->removeObjectColor(TileId::fromXY(location31.x, location31.y)))
            notifyRequestedStateWasUpdated(MapRendererStateChange::Map3DObjects_Configuration);
        return true;
    }

    return false;
}

bool OsmAnd::MapRenderer::removeAll3DObjectColors()
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.map3DObjectsProvider)
    {
        const auto map3DObjectsProvider =
            std::static_pointer_cast<Map3DObjectsTiledProvider>(_requestedState.map3DObjectsProvider);
        if (map3DObjectsProvider->removeAllObjectColors())
            notifyRequestedStateWasUpdated(MapRendererStateChange::Map3DObjects_Configuration);
        return true;
    }

    return false;
}

bool OsmAnd::MapRenderer::setElevationConfiguration(
    const ElevationConfiguration& configuration,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!configuration.isValid())
        return false;

    bool update = forcedUpdate || (_requestedState.elevationConfiguration != configuration);
    if (!update)
        return false;

    _requestedState.elevationConfiguration = configuration;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_Configuration);

    return true;
}

bool OsmAnd::MapRenderer::setElevationScaleFactor(const float scaleFactor, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!_requestedState.elevationConfiguration.isValid())
        return false;

    bool update = forcedUpdate || (_requestedState.elevationConfiguration.zScaleFactor != scaleFactor);
    if (!update)
        return false;

    _requestedState.elevationConfiguration.setZScaleFactor(scaleFactor);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_Configuration);

    return true;
}

float OsmAnd::MapRenderer::getElevationScaleFactor()
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!_requestedState.elevationConfiguration.isValid())
        return NAN;

    return _requestedState.elevationConfiguration.zScaleFactor;
}

bool OsmAnd::MapRenderer::setGridConfiguration(
    const GridConfiguration& configuration,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!configuration.isValid())
        return false;

    bool update = forcedUpdate || (_requestedState.gridConfiguration != configuration);
    if (!update)
        return false;

    _requestedState.gridConfiguration = configuration;

    _requestedState.gridConfiguration.setProjectionParameters();

    notifyRequestedStateWasUpdated(MapRendererStateChange::Grid_Configuration);

    return true;
}

bool OsmAnd::MapRenderer::addSymbolsProvider(
    const int subsectionIndex,
    const std::shared_ptr<IMapTiledSymbolsProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    const auto itTiledSymbolSubsection = _requestedState.tiledSymbolsProviders.find(subsectionIndex);
    const auto isSet = (itTiledSymbolSubsection != _requestedState.tiledSymbolsProviders.end());

    bool update = forcedUpdate || (!isSet || !itTiledSymbolSubsection->contains(provider));
    if (!update)
        return false;

    if (isSet)
        itTiledSymbolSubsection->insert(provider);
    else
    {
        QSet< std::shared_ptr<IMapTiledSymbolsProvider> > providers;
        providers.insert(provider);
        _requestedState.tiledSymbolsProviders[subsectionIndex] = providers;
    }
    _requestedState.tiledSymbolsSubsections.insert(provider, subsectionIndex);

    if (auto amenitySymbolsProvider = std::dynamic_pointer_cast<AmenitySymbolsProvider>(provider))
        amenitySymbolsProvider->subsection = subsectionIndex;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Symbols_Providers);

    return true;
}

bool OsmAnd::MapRenderer::addSymbolsProvider(
    const std::shared_ptr<IMapTiledSymbolsProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    return addSymbolsProvider(0, provider, forcedUpdate);
}

bool OsmAnd::MapRenderer::addSymbolsProvider(
    const int subsectionIndex,
    const std::shared_ptr<IMapKeyedSymbolsProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    const auto itKeyedSymbolSubsection = _requestedState.keyedSymbolsProviders.find(subsectionIndex);
    const auto isSet = (itKeyedSymbolSubsection != _requestedState.keyedSymbolsProviders.end());

    bool update = forcedUpdate || (!isSet || !itKeyedSymbolSubsection->contains(provider));
    if (!update)
        return false;

    // Check elevation provider is needed
    if (!_requestedState.elevationDataProvider)
    {
        bool hasVolumetricSymbols = false;
        if (const auto vectorLinesCollection = std::dynamic_pointer_cast<VectorLinesCollection>(provider))
            hasVolumetricSymbols = vectorLinesCollection->hasVolumetricSymbols;
        if (hasVolumetricSymbols)
        {
            _requestedState.elevationDataProvider.reset(new SqliteHeightmapTileProvider());

            notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_DataProvider);
        }
    }

    if (isSet)
        itKeyedSymbolSubsection->insert(provider);
    else
    {
        QSet< std::shared_ptr<IMapKeyedSymbolsProvider> > providers;
        providers.insert(provider);
        _requestedState.keyedSymbolsProviders[subsectionIndex] = providers;
    }
    _requestedState.keyedSymbolsSubsections.insert(provider, subsectionIndex);

    if (auto mapMarkersCollection = std::dynamic_pointer_cast<MapMarkersCollection>(provider))
        mapMarkersCollection->subsection = subsectionIndex;

    if (const auto arrows = std::dynamic_pointer_cast<VectorLineArrowsProvider>(provider))
    {
        arrows->arrowsChanged().attach(reinterpret_cast<IObservable::Tag>(this), [weakRenderer = weak_from_this()]()
        {
            if (const auto renderer = weakRenderer.lock())
                renderer->invalidateFrame();
        });
    }

    notifyRequestedStateWasUpdated(MapRendererStateChange::Symbols_Providers);

    return true;
}

bool OsmAnd::MapRenderer::addSymbolsProvider(
    const std::shared_ptr<IMapKeyedSymbolsProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    return addSymbolsProvider(0, provider, forcedUpdate);
}

bool OsmAnd::MapRenderer::hasSymbolsProvider(
    const std::shared_ptr<IMapTiledSymbolsProvider>& provider)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    if (_requestedState.tiledSymbolsSubsections.contains(provider))
        return true;

    return false;
}

bool OsmAnd::MapRenderer::hasSymbolsProvider(
    const std::shared_ptr<IMapKeyedSymbolsProvider>& provider)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    if (_requestedState.keyedSymbolsSubsections.contains(provider))
        return true;

    return false;
}

int OsmAnd::MapRenderer::getSymbolsProviderSubsection(
    const std::shared_ptr<IMapTiledSymbolsProvider>& provider)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return 0;

    if (_requestedState.tiledSymbolsSubsections.contains(provider))
        return _requestedState.tiledSymbolsSubsections.value(provider);

    return 0;
}

int OsmAnd::MapRenderer::getSymbolsProviderSubsection(
    const std::shared_ptr<IMapKeyedSymbolsProvider>& provider)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return 0;

    if (_requestedState.keyedSymbolsSubsections.contains(provider))
        return _requestedState.keyedSymbolsSubsections.value(provider);

    return 0;
}

bool OsmAnd::MapRenderer::removeSymbolsProvider(
    const std::shared_ptr<IMapTiledSymbolsProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    bool update = forcedUpdate;
    for (auto& tiledSymbolsSubsection : _requestedState.tiledSymbolsProviders)
    {
        if (tiledSymbolsSubsection.contains(provider))
        {
            tiledSymbolsSubsection.remove(provider);
            update = true;
        }
    }
    _requestedState.tiledSymbolsSubsections.remove(provider);

    if (!update)
        return false;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Symbols_Providers);

    return true;
}

bool OsmAnd::MapRenderer::removeSymbolsProvider(
    const std::shared_ptr<IMapKeyedSymbolsProvider>& provider,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!provider)
        return false;

    // Check there is elevation provider without heightmap collections
    bool withoutHeightmaps = false;
    if (const auto heightmapProvider =
        std::dynamic_pointer_cast<SqliteHeightmapTileProvider>(_requestedState.elevationDataProvider))
    {
        if (!heightmapProvider->sourcesCollection && !heightmapProvider->filesCollection)
            withoutHeightmaps = true;
    }

    bool withVolumetricSymbols = false;
    bool update = forcedUpdate;
    for (auto& keyedSymbolsSubsection : _requestedState.keyedSymbolsProviders)
    {
        if (keyedSymbolsSubsection.contains(provider))
        {
            keyedSymbolsSubsection.remove(provider);
            update = true;
        }
        if (withoutHeightmaps)
        {
            // Check there are vector symbols that need elevation provider to be present
            for (const auto& provider : constOf(keyedSymbolsSubsection))
            {
                if (const auto vectorLinesCollection = std::dynamic_pointer_cast<VectorLinesCollection>(provider))
                    withVolumetricSymbols = withVolumetricSymbols || vectorLinesCollection->hasVolumetricSymbols;
            }
        }
    }
    _requestedState.keyedSymbolsSubsections.remove(provider);

    if (const auto arrows = std::dynamic_pointer_cast<VectorLineArrowsProvider>(provider))
        arrows->arrowsChanged().detach(reinterpret_cast<IObservable::Tag>(this));

    if (!update)
        return false;

    // Remove elevation provider if it isn't needed anymore
    if (withoutHeightmaps && !withVolumetricSymbols)
    {
        _requestedState.elevationDataProvider.reset();

        notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_DataProvider);
    }

    notifyRequestedStateWasUpdated(MapRendererStateChange::Symbols_Providers);

    return true;
}

void OsmAnd::MapRenderer::detachFromArrowProviders()
{
    const auto& providers = _requestedState.keyedSymbolsSubsections;
    for (auto it = providers.keyBegin(); it != providers.keyEnd(); ++it)
    {
        if (const auto arrows = std::dynamic_pointer_cast<VectorLineArrowsProvider>(*it))
            arrows->arrowsChanged().detach(reinterpret_cast<IObservable::Tag>(this));
    }
}

bool OsmAnd::MapRenderer::removeAllSymbolsProviders(bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto update =
        forcedUpdate ||
        !_requestedState.tiledSymbolsProviders.isEmpty() ||
        !_requestedState.tiledSymbolsSubsections.isEmpty() ||
        !_requestedState.keyedSymbolsProviders.isEmpty() ||
        !_requestedState.keyedSymbolsSubsections.isEmpty();
    if (!update)
        return false;

    // Remove elevation provider if it has no heightmap collections
    if (const auto heightmapProvider =
        std::dynamic_pointer_cast<SqliteHeightmapTileProvider>(_requestedState.elevationDataProvider))
    {
        if (!heightmapProvider->sourcesCollection && !heightmapProvider->filesCollection)
        {
            _requestedState.elevationDataProvider.reset();

            notifyRequestedStateWasUpdated(MapRendererStateChange::Elevation_DataProvider);
        }
    }

    _requestedState.tiledSymbolsProviders.clear();
    _requestedState.tiledSymbolsSubsections.clear();
    detachFromArrowProviders();
    _requestedState.keyedSymbolsProviders.clear();
    _requestedState.keyedSymbolsSubsections.clear();

    notifyRequestedStateWasUpdated(MapRendererStateChange::Symbols_Providers);

    return true;
}

bool OsmAnd::MapRenderer::setSymbolSubsectionConfiguration(
    const int subsectionIndex,
    const SymbolSubsectionConfiguration& configuration,
    bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!configuration.isValid())
        return false;

    const auto itSymbolSubsectionConfiguration = _requestedState.symbolSubsectionConfigurations.find(subsectionIndex);
    const auto isSet = (itSymbolSubsectionConfiguration != _requestedState.symbolSubsectionConfigurations.end());

    bool update = forcedUpdate || (!isSet || *itSymbolSubsectionConfiguration != configuration);
    if (!update)
        return false;

    if (isSet)
        *itSymbolSubsectionConfiguration = configuration;
    else
        _requestedState.symbolSubsectionConfigurations[subsectionIndex] = configuration;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Symbols_Configuration);

    return true;
}

bool OsmAnd::MapRenderer::setWindowSize(const PointI& windowSize, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (windowSize.x <= 0 || windowSize.y <= 0)
        return false;

    bool update = forcedUpdate || (_requestedState.windowSize != windowSize);
    if (!update)
        return false;

    _requestedState.windowSize = windowSize;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::WindowSize);

    return true;
}

bool OsmAnd::MapRenderer::setViewport(const AreaI& viewport, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || (_requestedState.viewport != viewport);
    if (!update)
        return false;

    _requestedState.viewport = viewport;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Viewport);

    return true;
}

bool OsmAnd::MapRenderer::setViewportScale(double scale, bool forcedUpdate /*= false*/)
{
    scale = std::max(scale, 1.0);

    QMutexLocker scopedLocker(&_requestedStateMutex);

    const bool update = forcedUpdate || qFuzzyCompare(glViewportScale, scale) || scale <= getMaxViewportScale();
    if (!update)
        return false;

    glViewportScale = scale;

    return true;
}

bool OsmAnd::MapRenderer::setViewportShift(int x, int y, bool forcedUpdate /*= false*/)
{
    const bool update = forcedUpdate || glViewportShift != glm::vec2(x, y);
    if (!update)
        return false;

    glViewportShift = glm::vec2(x, y);

    return true;
}

double OsmAnd::MapRenderer::getViewportScale() const
{
    return glViewportScale;
}

glm::vec2 OsmAnd::MapRenderer::getViewportShift() const
{
    return glViewportShift;
}

bool OsmAnd::MapRenderer::setFlip(bool flip, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || (_requestedState.flip != flip);
    if (!update)
        return false;

    _requestedState.flip = flip;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Flip);

    return true;
}

bool OsmAnd::MapRenderer::setFlatEarth(bool flatEarth, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || (_requestedState.flatEarth != flatEarth);
    if (!update)
        return false;

    _requestedState.flatEarth = flatEarth;

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);

    if (_requestedState.zoomLevel < minZoomLevelLimit)
    {
        _requestedState.zoomLevel = minZoomLevelLimit;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.surfaceZoomLevel < minZoomLevelLimit)
    {
        _requestedState.surfaceZoomLevel = minZoomLevelLimit;
        _requestedState.surfaceZoomLevelToBe = minZoomLevelLimit;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.zoomLevel == minZoomLevelLimit && _requestedState.visualZoom < minVisualZoom)
    {
        _requestedState.visualZoom = minVisualZoom;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.surfaceZoomLevel == minZoomLevelLimit && _requestedState.surfaceVisualZoom < minVisualZoom)
    {
        _requestedState.surfaceVisualZoom = minVisualZoom;
        _requestedState.surfaceVisualZoomToBe = minVisualZoom;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::FlatEarth);

    return true;
}

bool OsmAnd::MapRenderer::setFieldOfView(const float fieldOfView, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (fieldOfView <= 0.0f || fieldOfView >= 90.0f)
        return false;

    bool update = forcedUpdate || !qFuzzyCompare(_requestedState.fieldOfView, fieldOfView);
    if (!update)
        return false;

    _requestedState.fieldOfView = fieldOfView;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::FieldOfView);

    return true;
}

bool OsmAnd::MapRenderer::setVisibleDistance(const float visibleDistance, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (visibleDistance < 0.0f)
        return false;

    bool update = forcedUpdate || !qFuzzyCompare(_requestedState.visibleDistance, visibleDistance);
    if (!update)
        return false;

    _requestedState.visibleDistance = visibleDistance;
    _requestedState.isChanged = true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::VisibleDistance);

    return true;
}

bool OsmAnd::MapRenderer::setDetailedDistance(const float detailedDistance, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (detailedDistance < 0.0f)
        return false;

    bool update = forcedUpdate || !qFuzzyCompare(_requestedState.detailedDistance, detailedDistance);
    if (!update)
        return false;

    _requestedState.detailedDistance = detailedDistance;
    _requestedState.isChanged = true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::DetailedDistance);

    return true;
}

bool OsmAnd::MapRenderer::setSkyColor(const FColorRGB& color, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.skyColor != color;
    if (!update)
        return false;

    _requestedState.skyColor = color;

    notifyRequestedStateWasUpdated(MapRendererStateChange::SkyColor);

    return true;
}

bool OsmAnd::MapRenderer::setAzimuth(const float azimuth,
    bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return setAzimuthToState(_requestedState, azimuth, forcedUpdate, disableUpdate);
}

float OsmAnd::MapRenderer::getAzimuth() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState.azimuth;
}

float OsmAnd::MapRenderer::getElevationAngle() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState.elevationAngle;
}

bool OsmAnd::MapRenderer::setElevationAngle(const float elevationAngle, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (elevationAngle <= 0.0f || elevationAngle > 90.0f)
        return false;

    bool update = forcedUpdate || !qFuzzyCompare(_requestedState.elevationAngle, elevationAngle);
    if (!update)
        return false;

    if (_requestedState.elevationAngleToBe == elevationAngle)
        return true;

    _requestedState.elevationAngleToBe = elevationAngle;

    _requestedState.elevationAngle = elevationAngle;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::ElevationAngle);

    return true;
}

static void updateSunAngles(OsmAnd::MapRendererState& state)
{
    if (state.sunTime < 0)
        return;

    const auto sun = OsmAnd::Utilities::getSunAnglesFromTarget31(state.target31, state.sunTime);
    constexpr double angleThreshold = 360.0 * 100000.0 / (1ULL << 31);
    if (fabs(sun.x - state.sunAngle) > angleThreshold)
        state.sunAngle = static_cast<float>(sun.x);

    const auto azimuthDelta = fabs(sun.y - state.sunAzimuth);
    if (azimuthDelta <= angleThreshold || fabs(sun.x) >= 90.0 - angleThreshold)
        return;

    const auto arc = azimuthDelta <= 180.0 ? azimuthDelta : fabs(std::remainder(azimuthDelta, 360.0));
    if (arc > 90.0 || qCos(qDegreesToRadians(sun.x)) * qSin(qDegreesToRadians(arc))
        > qSin(qDegreesToRadians(angleThreshold)))
    {
        state.sunAzimuth = static_cast<float>(sun.y);
    }
}

static void setTarget31(OsmAnd::MapRendererState& state, const OsmAnd::PointI& target31)
{
    state.target31 = target31;
    updateSunAngles(state);
}

bool OsmAnd::MapRenderer::setTarget(
    const PointI& target31_, bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto target31 = Utilities::normalizeCoordinates(target31_, ZoomLevel31);
    bool update = forcedUpdate || (_requestedState.target31 != target31);
    if (!update)
        return false;

    setTarget31(_requestedState, target31);
    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    _requestedState.isChanged = true;

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

bool OsmAnd::MapRenderer::setTargetWithFlatZoom(const PointI& target31_, const ZoomLevel zoomLevel,
    const float visualZoom, bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto target31 = Utilities::normalizeCoordinates(target31_, ZoomLevel31);
    bool update = forcedUpdate
        || _requestedState.target31 != target31
        || _requestedState.zoomLevel != zoomLevel
        || !qFuzzyCompare(_requestedState.visualZoom, visualZoom);
    if (!update)
        return false;

    setTarget31(_requestedState, target31);
    _requestedState.zoomLevel = zoomLevel;
    _requestedState.visualZoom = visualZoom;
    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    _requestedState.isChanged = true;

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);
    notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);

    return true;
}

bool OsmAnd::MapRenderer::setMapTarget(const PointI& screenPoint_, const PointI& location31_,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (screenPoint_.x < 0 || screenPoint_.y < 0)
    {
        _requestedState.fixedPixel = screenPoint_;
        return false;
    }

    const auto location31 = Utilities::normalizeCoordinates(location31_, ZoomLevel31);
    bool sameHeight = !isElevationNotDrawn(_requestedState)
        && _requestedState.fixedHeight != 0.0f && _requestedState.fixedLocation31 == location31 &&
        _requestedState.fixedZoomLevel == _requestedState.zoomLevel;
    auto height = sameHeight ? _requestedState.fixedHeight : getTargetHeight(_requestedState, location31);
    auto target31 = _requestedState.target31;
    auto zoomLevel = _requestedState.zoomLevel;
    auto visualZoom = _requestedState.visualZoom;
    auto screenPoint = screenPoint_;
    bool haveTarget = getNewTargetAndZoom(
        _requestedState, location31, height, target31, zoomLevel, visualZoom, screenPoint);
    if (!haveTarget || target31.x < 0)
        return false;

    bool update = forcedUpdate
        || _requestedState.fixedPixel != screenPoint
        || _requestedState.fixedLocation31 != location31
        || _requestedState.fixedHeight != height
        || _requestedState.fixedZoomLevel != _requestedState.zoomLevel
        || _requestedState.target31 != target31;
    if (!update)
        return false;

    _requestedState.fixedPixel = screenPoint;
    _requestedState.fixedLocation31 = location31;
    _requestedState.fixedHeight = height;
    _requestedState.fixedZoomLevel = _requestedState.zoomLevel;
    setTarget31(_requestedState, target31);

    if (forcedUpdate || _requestedState.zoomLevel != zoomLevel
        || _requestedState.visualZoom != visualZoom)
    {
        _requestedState.zoomLevel = zoomLevel;
        _requestedState.visualZoom = visualZoom;
        if (!disableUpdate)
            notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    _requestedState.isChanged = true;

    setSecondaryTarget(_requestedState, forcedUpdate, disableUpdate);

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

bool OsmAnd::MapRenderer::setMapTargetLocationToState(MapRendererState& state,
    const PointI& location31_, const bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    const auto location31 = Utilities::normalizeCoordinates(location31_, ZoomLevel31);
    const bool toTarget = state.fixedPixel.x < 0 || state.fixedPixel.y < 0;
    bool update = forcedUpdate ||
        (location31 != (toTarget ? state.target31 : state.fixedLocation31));
    if (!update)
        return false;

    if (toTarget)
    {
        setTarget31(state, location31);
        state.surfaceZoomLevel = state.zoomLevel;
        state.surfaceVisualZoom = state.visualZoom;
        state.surfaceZoomLevelToBe = state.surfaceZoomLevel;
        state.surfaceVisualZoomToBe = state.surfaceVisualZoom;
        state.isChanged = true;

        if (!disableUpdate)
            notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

        return true;
    }
    else
    {
        auto result = setMapTargetOnly(state, location31, 0.0f, forcedUpdate, disableUpdate);
        if (result)
        {
            state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
            state.surfaceZoomLevelToBe = state.surfaceZoomLevel;
            state.surfaceVisualZoomToBe = state.surfaceVisualZoom;
            state.isChanged = true;
            setSecondaryTarget(state, forcedUpdate, disableUpdate);
        }
        return result;
    }
}

bool OsmAnd::MapRenderer::setMapTarget(MapRendererState& state,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/, bool ignoreSecondaryTarget /*= false*/)
{
    auto zoomLevel = state.surfaceZoomLevel;
    auto visualZoom = state.surfaceVisualZoom;
    if (state.fixedPixel.x >= 0 && state.fixedPixel.y >= 0)
    {
        auto height = isElevationNotDrawn(state) ? 0.0f : state.fixedHeight;
        zoomLevel = state.fixedZoomLevel;
        if (height == 0.0f)
        {
            zoomLevel = state.zoomLevel;
            height = getTargetHeight(state, state.fixedLocation31);
        }
        const auto pointElevation = static_cast<double>(height) / static_cast<double>(1u << zoomLevel);
        zoomLevel = getFlatZoom(state, state.surfaceZoomLevel, state.surfaceVisualZoom, pointElevation, visualZoom);
    }
    bool update = forcedUpdate || state.zoomLevel != zoomLevel || state.visualZoom != visualZoom;
    if (update)
    {
        state.zoomLevel = zoomLevel;
        state.visualZoom = visualZoom;
        state.isChanged = true;
        if (!disableUpdate)
            notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }
    auto result = setMapTargetOnly(state, state.fixedLocation31, 0.0f, forcedUpdate, disableUpdate);
    if (result && !state.flatEarth)
    {
        state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
        state.surfaceZoomLevelToBe = state.surfaceZoomLevel;
        state.surfaceVisualZoomToBe = state.surfaceVisualZoom;
        state.isChanged = true;
    }
    if (!ignoreSecondaryTarget && (result || update))
        setSecondaryTarget(state, forcedUpdate, disableUpdate);

    return result;
}

bool OsmAnd::MapRenderer::setIgnoreTargetElevation(bool ignore)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_ignoreTargetElevation == ignore)
        return false;

    _ignoreTargetElevation = ignore;
    _requestedState.fixedHeight = 0.0f;
    return true;
}

float OsmAnd::MapRenderer::getTargetHeight(const MapRendererState& state, const PointI& location31) const
{
    if (_ignoreTargetElevation || isElevationNotDrawn(state))
        return 0.0f;
    return getHeightOfLocation(state, location31);
}

bool OsmAnd::MapRenderer::setMapTargetOnly(MapRendererState& state,
    const PointI& location31, const float heightInMeters,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    if (state.fixedPixel.x < 0 || state.fixedPixel.y < 0)
        return false;

    bool sameHeight = !isElevationNotDrawn(state) && state.fixedHeight != 0.0f &&
        state.fixedLocation31 == location31 && state.fixedZoomLevel == state.zoomLevel;
    auto height = sameHeight ? state.fixedHeight : getTargetHeight(state, location31);
    // Same flattened-mesh exemption as getTargetHeight: an explicit
    // heightInMeters must not resurrect the elevation camera placement
    // on a flattened mesh either.
    if (height == 0.0f && heightInMeters != 0.0f && !isElevationNotDrawn(state))
        height = getWorldElevationOfLocation(state, heightInMeters, location31);
    if (height == 0.0f && state.fixedLocation31 == location31)
    {
        const float zoomDelta = state.zoomLevel - state.fixedZoomLevel;
        if (zoomDelta >= -1.0f && zoomDelta <= 1.0f)
            height = state.fixedHeight * (zoomDelta * 0.75f + (zoomDelta == 0.0f ? 1.0f : 1.25f));
        sameHeight = true;
    }
    else
        sameHeight = false;

    auto target31 = state.target31;
    auto zoomLevel = state.zoomLevel;
    auto visualZoom = state.visualZoom;
    bool haveTarget = getNewTargetAndZoom(
        state, state.fixedPixel, location31, height, target31, zoomLevel, visualZoom);
    if(!haveTarget)
        return false;

    if (target31.x < 0)
    {
        height = 0.0f;
        target31 = location31;
        sameHeight = false;
    }

    if (!sameHeight)
    {
        state.fixedHeight = height;
        state.fixedZoomLevel = state.zoomLevel;
    }

    state.fixedLocation31 = location31;

    bool update = forcedUpdate || state.target31 != target31;
    if (!update)
        return false;

    setTarget31(state, target31);
    state.isChanged = true;

    if (forcedUpdate || state.zoomLevel != zoomLevel
        || state.visualZoom != visualZoom)
    {
        state.zoomLevel = zoomLevel;
        state.visualZoom = visualZoom;
        if (!disableUpdate)
            notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

bool OsmAnd::MapRenderer::setZoomToState(MapRendererState& state,
    const float zoom, const bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    const auto zoomLevel = qBound(
        ZoomLevel0,
        static_cast<ZoomLevel>(qRound(zoom)),
        state.maxZoomLimit);

    const auto zoomFraction = zoom - zoomLevel;
    if (zoomFraction < -0.5f || zoomFraction > 0.5f)
        return false;
    const auto visualZoom = Utilities::zoomFractionToVisual(zoomFraction);

    return setZoomToState(state, zoomLevel, visualZoom, forcedUpdate, disableUpdate);
}

bool OsmAnd::MapRenderer::setZoomToState(MapRendererState& state, const ZoomLevel zoomLevel, const float visualZoom,
    const bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(state, state.target31, minVisualZoom);

    if (zoomLevel < minZoomLevelLimit || zoomLevel > state.maxZoomLimit)
        return false;

    bool update =
        forcedUpdate ||
        (state.surfaceZoomLevel != zoomLevel) ||
        !qFuzzyCompare(state.surfaceVisualZoom, visualZoom);
    if (!update)
        return false;

    if (state.surfaceZoomLevelToBe == zoomLevel && state.surfaceVisualZoomToBe == visualZoom)
        return true;

    state.surfaceZoomLevelToBe = zoomLevel;
    state.surfaceVisualZoomToBe =
        zoomLevel == minZoomLevelLimit ? qMax(visualZoom, minVisualZoom) : clampVisualZoom(visualZoom);

    state.surfaceZoomLevel = zoomLevel;
    state.surfaceVisualZoom = state.surfaceVisualZoomToBe;
    state.isChanged = true;

    setMapTarget(state, forcedUpdate, disableUpdate);

    return true;
}

bool OsmAnd::MapRenderer::setFlatZoomToState(MapRendererState& state,
    const float zoom, const bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    const auto zoomLevel = qBound(
        ZoomLevel0,
        static_cast<ZoomLevel>(qRound(zoom)),
        state.maxZoomLimit);

    const auto zoomFraction = zoom - zoomLevel;
    if (zoomFraction < -0.5f || zoomFraction > 0.5f)
        return false;
    const auto visualZoom = Utilities::zoomFractionToVisual(zoomFraction);

    return setFlatZoomToState(state, zoomLevel, visualZoom, forcedUpdate, disableUpdate);
}

bool OsmAnd::MapRenderer::setFlatZoomToState(MapRendererState& state, const ZoomLevel zoomLevel,
    const float visualZoom, const bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(state, state.target31, minVisualZoom);

    if (zoomLevel < minZoomLevelLimit || zoomLevel > state.maxZoomLimit)
        return false;

    bool update =
        forcedUpdate ||
        (state.zoomLevel != zoomLevel) ||
        !qFuzzyCompare(state.visualZoom, visualZoom);
    if (!update)
        return false;

    state.zoomLevel = zoomLevel;
    state.visualZoom = zoomLevel == minZoomLevelLimit ? qMax(visualZoom, minVisualZoom) : clampVisualZoom(visualZoom);
    state.isChanged = true;

    setMapTargetOnly(state, state.fixedLocation31, 0.0f, forcedUpdate, disableUpdate);

    state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
    state.surfaceZoomLevelToBe = state.surfaceZoomLevel;
    state.surfaceVisualZoomToBe = state.surfaceVisualZoom;
    if (state.surfaceVisualZoom == minVisualZoom && state.surfaceZoomLevel == minZoomLevelLimit
        || state.surfaceVisualZoom == 1.0f && state.surfaceZoomLevel == state.maxZoomLimit)
        setMapTarget(state, forcedUpdate, disableUpdate, true);

    setSecondaryTarget(state, forcedUpdate, disableUpdate);

    if (!disableUpdate)
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);

    return true;
}

bool OsmAnd::MapRenderer::setAzimuthToState(MapRendererState& state,
    const float azimuth, const bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    const float normalizedAzimuth = Utilities::normalizedAngleDegrees(azimuth);

    bool update = forcedUpdate || !qFuzzyCompare(state.azimuth, normalizedAzimuth);
    if (!update)
        return false;

    state.azimuth = normalizedAzimuth;
    state.isChanged = true;

    setMapTarget(state, forcedUpdate, disableUpdate);

    if (!disableUpdate)
        notifyRequestedStateWasUpdated(MapRendererStateChange::Azimuth);

    return true;
}

bool OsmAnd::MapRenderer::resetMapTarget()
{
    PointI location31;
    PointI screenPoint;
    {
        QMutexLocker scopedLocker(&_requestedStateMutex);

        if (_requestedState.fixedPixel.x < 0 || _requestedState.fixedPixel.y < 0)
            return false;

        location31 = _requestedState.fixedLocation31;
        screenPoint = _requestedState.fixedPixel;
    }
    float height = 0.0f;
    bool found = getLocationFromElevatedPoint(screenPoint, location31, &height);

    QMutexLocker scopedLocker(&_requestedStateMutex);

    _requestedState.fixedLocation31 = location31;
    _requestedState.fixedHeight = found && !isElevationNotDrawn(_requestedState)
        ? getWorldElevationOfLocation(_requestedState, height, location31) : 0.0f;
    _requestedState.fixedZoomLevel = _requestedState.zoomLevel;
    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;

    return true;
}

bool OsmAnd::MapRenderer::resetMapTargetPixelCoordinates(const PointI& screenPoint_)
{
    PointI location31;
    if (screenPoint_.x < 0 || screenPoint_.y < 0)
        return false;
    else
    {
        QMutexLocker scopedLocker(&_requestedStateMutex);

        if (_requestedState.fixedPixel == screenPoint_)
            return true;

        location31 = _requestedState.fixedLocation31;
    }
    float height = 0.0f;
    bool found = getLocationFromElevatedPoint(screenPoint_, location31, &height);

    QMutexLocker scopedLocker(&_requestedStateMutex);

    _requestedState.fixedPixel = screenPoint_;
    _requestedState.fixedLocation31 = location31;
    _requestedState.fixedHeight = found && !isElevationNotDrawn(_requestedState)
        ? getWorldElevationOfLocation(_requestedState, height, location31) : 0.0f;
    _requestedState.fixedZoomLevel = _requestedState.zoomLevel;
    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;

    return true;
}

bool OsmAnd::MapRenderer::setMapTargetPixelCoordinates(const PointI& screenPoint_,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (screenPoint_.x < 0 || screenPoint_.y < 0)
    {
        _requestedState.fixedPixel = screenPoint_;
        return false;
    }

    auto target31 = _requestedState.target31;
    auto zoomLevel = _requestedState.zoomLevel;
    auto visualZoom = _requestedState.visualZoom;
    auto screenPoint = screenPoint_;
    bool haveTarget = getNewTargetAndZoom(_requestedState, _requestedState.fixedLocation31,
        _requestedState.fixedHeight, target31, zoomLevel, visualZoom, screenPoint);
    if(!haveTarget || target31.x < 0)
        return false;

    _requestedState.fixedPixel = screenPoint;

    bool update = forcedUpdate || _requestedState.target31 != target31;
    if (!update)
        return false;

    setTarget31(_requestedState, target31);

    if (forcedUpdate || _requestedState.zoomLevel != zoomLevel
        || _requestedState.visualZoom != visualZoom)
    {
        _requestedState.zoomLevel = zoomLevel;
        _requestedState.visualZoom = visualZoom;
        if (!disableUpdate)
            notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    _requestedState.isChanged = true;

    setSecondaryTarget(_requestedState, forcedUpdate, disableUpdate);

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

bool OsmAnd::MapRenderer::setMapTargetLocation(const PointI& location31_,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return setMapTargetLocationToState(_requestedState, location31_, forcedUpdate, disableUpdate);
}

bool OsmAnd::MapRenderer::setSecondaryTarget(MapRendererState& state,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    if (state.fixedPixel.x < 0 || state.fixedPixel.y < 0 || state.aimPixel.x < 0 || state.aimPixel.y < 0)
        return false;

    auto startAzimuth = state.azimuth;
    auto startElevationAngle = state.elevationAngle;

    auto azimuth = state.azimuth;
    auto zoomLevel = state.zoomLevel;
    auto visualZoom = state.visualZoom;
    auto elevationAngle = state.elevationAngle;

    const auto aimingActions = state.aimingActions;
    if (aimingActions.none())
        return false;

    bool isTiltAndRotation = false;
    bool isZoomAndRotation = false;
    PointD tiltAndRotation;
    PointD zoomAndRotation;
    if (!aimingActions[AimingAction::Zoom])
        isTiltAndRotation = getTiltAndRotationForAiming(
            state,
            state.fixedLocation31,
            state.fixedHeight,
            state.fixedPixel,
            state.aimLocation31,
            state.aimHeight,
            state.aimPixel,
            tiltAndRotation);
    else if (!aimingActions[AimingAction::Elevation])
        isZoomAndRotation = getExtraZoomAndRotationForAiming(
            state,
            state.fixedLocation31,
            getElevationOfLocationInMeters(state, state.fixedHeight, state.fixedZoomLevel, state.fixedLocation31),
            state.fixedPixel,
            state.aimLocation31,
            getElevationOfLocationInMeters(state, state.aimHeight, state.aimZoomLevel, state.aimLocation31),
            state.aimPixel,
            zoomAndRotation);
    else
    {
        isTiltAndRotation = getTiltAndRotationForAiming(
            state,
            state.fixedLocation31,
            state.fixedHeight,
            state.fixedPixel,
            state.aimLocation31,
            state.aimHeight,
            state.aimPixel,
            tiltAndRotation);
        if (isTiltAndRotation)
        {
            const auto halfTilt = (tiltAndRotation.x - state.elevationAngle) / 2.0 + state.elevationAngle;
            const auto halfRotation =
                Utilities::normalizedAngleDegrees((tiltAndRotation.y - state.azimuth) / 2.0 + state.azimuth);
            const auto elevAngle = static_cast<float>(halfTilt);
            if (state.elevationAngleToBe != elevAngle)
            {
                state.elevationAngleToBe = elevAngle;
                state.elevationAngle = elevAngle;
            }
            state.azimuth = static_cast<float>(halfRotation);
            state.isChanged = true;
            setMapTarget(state, forcedUpdate, disableUpdate, true);
            state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
            state.surfaceZoomLevelToBe = state.surfaceZoomLevel;
            state.surfaceVisualZoomToBe = state.surfaceVisualZoom;

        }
        isZoomAndRotation = getExtraZoomAndRotationForAiming(
            state,
            state.fixedLocation31,
            getElevationOfLocationInMeters(state, state.fixedHeight, state.fixedZoomLevel, state.fixedLocation31),
            state.fixedPixel,
            state.aimLocation31,
            getElevationOfLocationInMeters(state, state.aimHeight, state.aimZoomLevel, state.aimLocation31),
            state.aimPixel,
            zoomAndRotation);
    }

    if (isTiltAndRotation)
    {
        if (aimingActions[AimingAction::Elevation])
            elevationAngle = static_cast<float>(tiltAndRotation.x);
        if (aimingActions[AimingAction::Azimuth])
            azimuth = static_cast<float>(tiltAndRotation.y);
    }

    float minVisualZoom;
    ZoomLevel minZoomLevelLimit;

    if (isZoomAndRotation)
    {
        float zoom = visualZoom - 1.0f;
        if (zoom < 0.0f)
            zoom *= 2.0f;
        zoom += static_cast<float>(zoomLevel) + static_cast<float>(zoomAndRotation.x);

        minZoomLevelLimit = getMinZoomLimit(state, state.target31, minVisualZoom);

        zoomLevel = qBound(
            minZoomLevelLimit,
            static_cast<ZoomLevel>(qRound(zoom)),
            state.maxZoomLimit);
        const auto zoomFraction = qBound(
            zoomLevel > minZoomLevelLimit ? -0.5f : 0.0f,
            zoom - zoomLevel,
            zoomLevel < state.maxZoomLimit ? 0.5f : 0.0f);
        visualZoom = 1.0f + (zoomFraction >= 0.0f ? zoomFraction : zoomFraction * 0.5f);
        visualZoom = zoomLevel == minZoomLevelLimit ? qMax(visualZoom, minVisualZoom) : visualZoom;
        if (aimingActions[AimingAction::Azimuth])
            azimuth = static_cast<float>(Utilities::normalizedAngleDegrees(state.azimuth + zoomAndRotation.y));
    }

    bool azimuthIsModified = startAzimuth != azimuth;
    bool zoomIsModified = state.zoomLevel != zoomLevel || !qFuzzyCompare(state.visualZoom, visualZoom);
    bool elevationAngleIsModified = startElevationAngle != elevationAngle;

    bool result = azimuthIsModified || zoomIsModified || elevationAngleIsModified;
    bool update = forcedUpdate || result;
    if (!update)
        return false;

    if (azimuthIsModified)
        state.azimuth = azimuth;
    if (zoomIsModified)
    {
        state.zoomLevel = zoomLevel;
        state.visualZoom = visualZoom;
    }
    if (elevationAngleIsModified && state.elevationAngleToBe != elevationAngle)
    {
        state.elevationAngleToBe = elevationAngle;
        state.elevationAngle = elevationAngle;
    }

    if (result)
    {
        state.isChanged = true;
        result = setMapTargetOnly(state, state.fixedLocation31, 0.0f, forcedUpdate, disableUpdate);
        state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
        state.surfaceZoomLevelToBe = state.surfaceZoomLevel;
        state.surfaceVisualZoomToBe = state.surfaceVisualZoom;
        if (!isZoomAndRotation)
            minZoomLevelLimit = getMinZoomLimit(state, state.target31, minVisualZoom);
        if (state.surfaceVisualZoom == minVisualZoom && state.surfaceZoomLevel == minZoomLevelLimit
            || state.surfaceVisualZoom == 1.0f && state.surfaceZoomLevel == state.maxZoomLimit)
            setMapTarget(state, forcedUpdate, disableUpdate, true);
    }

    if (disableUpdate)
        return result;

    if (azimuthIsModified)
        notifyRequestedStateWasUpdated(MapRendererStateChange::Azimuth);
    if (zoomIsModified)
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    if (elevationAngleIsModified)
        notifyRequestedStateWasUpdated(MapRendererStateChange::ElevationAngle);

    return result;
}

bool OsmAnd::MapRenderer::setSecondaryTarget(const PointI& screenPoint_, const PointI& location31_,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (screenPoint_.x < 0 || screenPoint_.y < 0)
    {
        _requestedState.aimPixel = screenPoint_;
        return false;
    }

    const auto location31 = Utilities::normalizeCoordinates(location31_, ZoomLevel31);
    bool sameHeight = !isElevationNotDrawn(_requestedState) && _requestedState.aimHeight != 0.0f &&
        _requestedState.aimLocation31 == location31 && _requestedState.aimZoomLevel == _requestedState.zoomLevel;
    auto height = sameHeight ? _requestedState.aimHeight
        : (isElevationNotDrawn(_requestedState) ? 0.0f : getHeightOfLocation(_requestedState, location31));

    bool update = forcedUpdate
        || _requestedState.aimPixel != screenPoint_
        || _requestedState.aimLocation31 != location31
        || _requestedState.aimHeight != height
        || _requestedState.aimZoomLevel != _requestedState.zoomLevel;
    if (!update)
        return false;

    _requestedState.aimPixel = screenPoint_;
    _requestedState.aimLocation31 = location31;
    _requestedState.aimHeight = height;
    _requestedState.aimZoomLevel = _requestedState.zoomLevel;

    setSecondaryTarget(_requestedState, forcedUpdate, disableUpdate);

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

bool OsmAnd::MapRenderer::setSecondaryTargetPixelCoordinates(const PointI& screenPoint_,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (screenPoint_.x < 0 || screenPoint_.y < 0)
    {
        _requestedState.aimPixel = screenPoint_;
        return false;
    }

    bool update = forcedUpdate || _requestedState.aimPixel != screenPoint_;
    if (!update)
        return false;

    _requestedState.aimPixel = screenPoint_;

    setSecondaryTarget(_requestedState, forcedUpdate, disableUpdate);

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

bool OsmAnd::MapRenderer::setSecondaryTargetLocation(const PointI& location31_,
    bool forcedUpdate /*= false*/, bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.aimPixel.x < 0 || _requestedState.aimPixel.y < 0)
        return false;

    const auto location31 = Utilities::normalizeCoordinates(location31_, ZoomLevel31);

    bool update = forcedUpdate || _requestedState.aimLocation31 != location31;
    if (!update)
        return false;

    _requestedState.aimLocation31 = location31;

    setSecondaryTarget(_requestedState, forcedUpdate, disableUpdate);

    if (disableUpdate)
        return true;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Target);

    return true;
}

int OsmAnd::MapRenderer::getAimingActions()
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return static_cast<int>(_requestedState.aimingActions.to_ulong());
}

bool OsmAnd::MapRenderer::setAimingActions(const int actionBits, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto aimingActions = AimingActions(actionBits);

    bool update = forcedUpdate || _requestedState.aimingActions != aimingActions;
    if (!update)
        return false;

    _requestedState.aimingActions = aimingActions;

    setSecondaryTarget(_requestedState, forcedUpdate);

    return true;
}

bool OsmAnd::MapRenderer::setFlatZoom(const float zoom, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return setFlatZoomToState(_requestedState, zoom, forcedUpdate);
}

bool OsmAnd::MapRenderer::setFlatZoom(const ZoomLevel zoomLevel, const float visualZoom,
    bool forcedUpdate /*= false*/, const bool disableUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return setFlatZoomToState(_requestedState, zoomLevel, visualZoom, forcedUpdate, disableUpdate);
}

bool OsmAnd::MapRenderer::setFlatZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update =
        forcedUpdate ||
        (_requestedState.zoomLevel != zoomLevel);
    if (!update)
        return false;

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);

    if (zoomLevel < minZoomLevelLimit || zoomLevel > _requestedState.maxZoomLimit)
        return false;

    _requestedState.zoomLevel = zoomLevel;
    if (zoomLevel == minZoomLevelLimit && _requestedState.visualZoom < minVisualZoom)
        _requestedState.visualZoom = minVisualZoom;
    else if (zoomLevel == _requestedState.maxZoomLimit && _requestedState.visualZoom > 1.0f)
        _requestedState.visualZoom = 1.0f;
    _requestedState.isChanged = true;

    setMapTargetOnly(_requestedState, _requestedState.fixedLocation31, 0.0f, forcedUpdate);

    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    if (_requestedState.surfaceVisualZoom == minVisualZoom && _requestedState.surfaceZoomLevel == minZoomLevelLimit ||
        _requestedState.surfaceVisualZoom == 1.0f && _requestedState.surfaceZoomLevel == _requestedState.maxZoomLimit)
        setMapTarget(_requestedState, forcedUpdate, false, true);

    setSecondaryTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);

    return true;
}

bool OsmAnd::MapRenderer::setFlatVisualZoom(const float visualZoom, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update =
        forcedUpdate ||
        !qFuzzyCompare(_requestedState.visualZoom, visualZoom);
    if (!update)
        return false;

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);

    if (visualZoom < minZoomLevelLimit && _requestedState.zoomLevel == minZoomLevelLimit)
        _requestedState.visualZoom = minZoomLevelLimit;
    else if (visualZoom > 1.0f && _requestedState.zoomLevel == _requestedState.maxZoomLimit)
        _requestedState.visualZoom = 1.0f;
    else
        _requestedState.visualZoom = visualZoom;
    _requestedState.isChanged = true;

    setMapTargetOnly(_requestedState, _requestedState.fixedLocation31, 0.0f, forcedUpdate);

    _requestedState.surfaceZoomLevel = getSurfaceZoom(_requestedState, _requestedState.surfaceVisualZoom);
    _requestedState.surfaceZoomLevelToBe = _requestedState.surfaceZoomLevel;
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    if (_requestedState.surfaceVisualZoom == minVisualZoom && _requestedState.surfaceZoomLevel == minZoomLevelLimit ||
        _requestedState.surfaceVisualZoom == 1.0f && _requestedState.surfaceZoomLevel == _requestedState.maxZoomLimit)
        setMapTarget(_requestedState, forcedUpdate, false, true);

    setSecondaryTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);

    return true;
}

float OsmAnd::MapRenderer::getZoom()
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    auto result = static_cast<float>(_requestedState.surfaceZoomLevel)
        + Utilities::visualZoomToFraction(_requestedState.surfaceVisualZoom);

    return result;
}

bool OsmAnd::MapRenderer::setZoom(const float zoom, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return setZoomToState(_requestedState, zoom, forcedUpdate);
}

bool OsmAnd::MapRenderer::setZoom(const ZoomLevel zoomLevel, const float visualZoom, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return setZoomToState(_requestedState, zoomLevel, visualZoom, forcedUpdate);
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getZoomLevel()
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState.surfaceZoomLevel;
}

bool OsmAnd::MapRenderer::setZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update =
        forcedUpdate ||
        (_requestedState.surfaceZoomLevel != zoomLevel);
    if (!update)
        return false;

    if (_requestedState.surfaceZoomLevelToBe == zoomLevel)
        return true;

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);

    if (zoomLevel < minZoomLevelLimit || zoomLevel > _requestedState.maxZoomLimit)
        return false;

    _requestedState.surfaceZoomLevelToBe = zoomLevel;
    _requestedState.surfaceZoomLevel = zoomLevel;
    if (zoomLevel == minZoomLevelLimit && _requestedState.surfaceVisualZoom < minVisualZoom)
        _requestedState.surfaceVisualZoom = minVisualZoom;
    else if (zoomLevel == _requestedState.maxZoomLimit && _requestedState.surfaceVisualZoom > 1.0f)
        _requestedState.surfaceVisualZoom = 1.0f;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    return true;
}

float OsmAnd::MapRenderer::getVisualZoom()
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState.surfaceVisualZoom;
}

bool OsmAnd::MapRenderer::setVisualZoom(const float visualZoom, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update =
        forcedUpdate ||
        !qFuzzyCompare(_requestedState.visualZoom, visualZoom);
    if (!update)
        return false;

    if (_requestedState.surfaceVisualZoomToBe == visualZoom)
        return true;

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);

    if (visualZoom < minZoomLevelLimit && _requestedState.surfaceZoomLevel == minZoomLevelLimit)
        _requestedState.surfaceVisualZoom = minZoomLevelLimit;
    else if (visualZoom > 1.0f && _requestedState.surfaceZoomLevel == _requestedState.maxZoomLimit)
        _requestedState.surfaceVisualZoom = 1.0f;
    else
        _requestedState.surfaceVisualZoom = clampVisualZoom(visualZoom);
    _requestedState.surfaceVisualZoomToBe = _requestedState.surfaceVisualZoom;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    return true;
}

bool OsmAnd::MapRenderer::setVisualZoomShift(const float visualZoomShift, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update =
        forcedUpdate ||
        !qFuzzyCompare(_requestedState.visualZoomShift, visualZoomShift);
    if (!update)
        return false;

    _requestedState.visualZoomShift = visualZoomShift;
    _requestedState.isChanged = true;

    setMapTarget(_requestedState, forcedUpdate);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);

    return true;
}

bool OsmAnd::MapRenderer::restoreFlatZoom(const float heightInMeters, bool forcedUpdate /*= false*/)
{
    bool result = true;

    if (_requestedState.elevationDataProvider)
    {
        QMutexLocker scopedLocker(&_requestedStateMutex);

        // Store current zoom level
        const auto zoom = _requestedState.zoomLevel;

        // Set the safe zoom level
        _requestedState.zoomLevel = qMax(ZoomLevel10, _requestedState.elevationDataProvider->getMinZoom());

        // Set target pixel elevation
        setMapTargetOnly(_requestedState, _requestedState.fixedLocation31, heightInMeters, forcedUpdate);

        // Restore current zoom level
        _requestedState.zoomLevel = zoom;

        // Restore flat zoom
        result = setMapTarget(_requestedState, forcedUpdate, false, true);

        // Restore target pixel elevation
        if (result)
            setMapTargetOnly(_requestedState, _requestedState.fixedLocation31, heightInMeters, forcedUpdate);
    }

    return result;
}

bool OsmAnd::MapRenderer::setStubsStyle(const MapStubStyle style, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (style == MapStubStyle::Unspecified)
        return false;

    bool update = forcedUpdate || _requestedState.stubsStyle != style;
    if (!update)
        return false;

    _requestedState.stubsStyle = style;

    notifyRequestedStateWasUpdated(MapRendererStateChange::StubsStyle);

    return true;
}

bool OsmAnd::MapRenderer::setBackgroundColor(const FColorRGB& color, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.backgroundColor != color;
    if (!update)
        return false;

    _requestedState.backgroundColor = color;

    notifyRequestedStateWasUpdated(MapRendererStateChange::BackgroundColor);

    return true;
}

bool OsmAnd::MapRenderer::setFogColor(const FColorRGB& color, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.fogColor != color;
    if (!update)
        return false;

    _requestedState.fogColor = color;

    notifyRequestedStateWasUpdated(MapRendererStateChange::FogColor);

    return true;
}

bool OsmAnd::MapRenderer::setMyLocationColor(const FColorARGB& color, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.myLocationColor != color;
    if (!update)
        return false;

    _requestedState.myLocationColor = color;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MyLocation);

    return true;
}

bool OsmAnd::MapRenderer::setMyLocation31(const PointI& location31, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto myLocation31 = Utilities::normalizeCoordinates(location31, ZoomLevel31);
    bool update = forcedUpdate || _requestedState.myLocation31 != myLocation31;
    if (!update)
        return false;

    _requestedState.myLocation31 = myLocation31;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MyLocation);

    return true;
}

bool OsmAnd::MapRenderer::setMyLocationRadiusInMeters(const float radius, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.myLocationRadiusInMeters != radius;
    if (!update)
        return false;

    _requestedState.myLocationRadiusInMeters = radius;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MyLocation);

    return true;
}

bool OsmAnd::MapRenderer::setMyDirection(const float directionAngle, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.myDirection != directionAngle;
    if (!update)
        return false;

    _requestedState.myDirection = directionAngle;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MyLocation);

    return true;
}

bool OsmAnd::MapRenderer::setMyDirectionRadius(const float radius, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.myDirectionRadius != radius;
    if (!update)
        return false;

    _requestedState.myDirectionRadius = radius;

    notifyRequestedStateWasUpdated(MapRendererStateChange::MyLocation);

    return true;
}

bool OsmAnd::MapRenderer::setSymbolsOpacity(const float opacityFactor, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.symbolsOpacity != opacityFactor;
    if (!update)
        return false;

    _requestedState.symbolsOpacity = opacityFactor;

    notifyRequestedStateWasUpdated(MapRendererStateChange::SymbolsOpacity);

    return true;
}

float OsmAnd::MapRenderer::getSymbolsOpacity() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _requestedState.symbolsOpacity;
}

bool OsmAnd::MapRenderer::hitSurface() const
{
    return _hitSurface.fetchAndStoreAcquire(0) > 0;
}

bool OsmAnd::MapRenderer::set3DBuildingsAlpha(const float alpha, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    float clampedAlpha = qBound(0.0f, alpha, 1.0f);

    bool update = forcedUpdate || _buildings3DAlpha != clampedAlpha;
    if (!update)
        return false;

    _buildings3DAlpha = clampedAlpha;

    return true;
}

float OsmAnd::MapRenderer::get3DBuildingsAlpha() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _buildings3DAlpha;
}

bool OsmAnd::MapRenderer::set3DBuildingsDetalization(const int detalization, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    int clampedDetalization = detalization;
    if (clampedDetalization < 0)
        clampedDetalization = 0;
    else if (clampedDetalization > 2)
        clampedDetalization = 2;

    bool update = forcedUpdate || _buildings3DDetalization != clampedDetalization;
    if (!update)
        return false;

    _buildings3DDetalization = clampedDetalization;

    return true;
}

int OsmAnd::MapRenderer::get3DBuildingsDetalization() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    return _buildings3DDetalization;
}

bool OsmAnd::MapRenderer::castShadows(const bool enableShadows)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.castSunShadows == enableShadows)
        return false;

    _requestedState.castSunShadows = enableShadows;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Shadows);

    return true;
}

bool OsmAnd::MapRenderer::setSunAngle(float sunAngle, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!forcedUpdate && qFuzzyCompare(_requestedState.sunAngle, sunAngle))
        return false;

    _requestedState.sunAngle = sunAngle;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Shadows);

    return true;
}

bool OsmAnd::MapRenderer::setSunAzimuth(float sunAzimuth, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (!forcedUpdate && qFuzzyCompare(_requestedState.sunAzimuth, sunAzimuth))
        return false;

    _requestedState.sunAzimuth = sunAzimuth;

    notifyRequestedStateWasUpdated(MapRendererStateChange::Shadows);

    return true;
}

bool OsmAnd::MapRenderer::setSunTime(int64_t sunTime, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);
    if (!forcedUpdate && _requestedState.sunTime == sunTime)
        return false;

    _requestedState.sunTime = sunTime;

    updateSunAngles(_requestedState);

    notifyRequestedStateWasUpdated(MapRendererStateChange::Shadows);

    return true;
}

bool OsmAnd::MapRenderer::setDateTime(const int64_t dateTime, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    bool update = forcedUpdate || _requestedState.dateTime != dateTime;
    if (!update)
        return false;

    _requestedState.dateTime = dateTime;

    notifyRequestedStateWasUpdated(MapRendererStateChange::DateTime);

    return true;
}

bool OsmAnd::MapRenderer::changeTimePeriod()
{
    notifyRequestedStateWasUpdated(MapRendererStateChange::TimePeriod);

    return true;
}

bool OsmAnd::MapRenderer::getMapTargetLocation(PointI& location31) const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.fixedPixel.x < 0 || _requestedState.fixedPixel.y < 0)
        location31 = _requestedState.target31;
    else
        location31 = _requestedState.fixedLocation31;
    return true;
}

bool OsmAnd::MapRenderer::getSecondaryTargetLocation(PointI& location31) const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    location31 = _requestedState.aimLocation31;

    return true;
}

float OsmAnd::MapRenderer::getMapTargetHeightInMeters() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.fixedPixel.x < 0 || _requestedState.fixedPixel.y < 0 || _ignoreTargetElevation)
        return 0.0f;
    else
    {
        return getElevationOfLocationInMeters(_requestedState,
            _requestedState.fixedHeight, _requestedState.fixedZoomLevel, _requestedState.fixedLocation31);
    }
}

float OsmAnd::MapRenderer::getSurfaceZoomAfterPinch(
    const PointI& firstLocation31, const float firstHeightInMeters, const PointI& firstScreenPoint,
    const PointI& secondLocation31, const float secondHeightInMeters, const PointI& secondScreenPoint)
{
    PointD zoomAndRotation;
    bool ok = getZoomAndRotationAfterPinch(
        firstLocation31, firstHeightInMeters, firstScreenPoint,
        secondLocation31, secondHeightInMeters, secondScreenPoint,
        zoomAndRotation);
    if (!ok)
        return -1.0f;

    auto state = getState();
    const float expectedFlatZoom = state.zoomLevel
        + Utilities::visualZoomToFraction(state.visualZoom)
        + static_cast<float>(zoomAndRotation.x);
    setFlatZoomToState(state, expectedFlatZoom, false, true);

    state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
    return state.surfaceZoomLevel + Utilities::visualZoomToFraction(state.surfaceVisualZoom);
}

float OsmAnd::MapRenderer::getSurfaceZoomAfterPinchWithParams(
    const PointI& fixedLocation31, float surfaceZoom, float rotation,
    const PointI& firstLocation31, const float firstHeightInMeters, const PointI& firstScreenPoint,
    const PointI& secondLocation31, const float secondHeightInMeters, const PointI& secondScreenPoint)
{
    auto state = getState();

    setMapTargetLocationToState(state, fixedLocation31, false, true);
    setZoomToState(state, surfaceZoom, false, true);
    setAzimuthToState(state, rotation, false, true);

    PointD zoomAndRotation;
    const bool ok = getExtraZoomAndRotationForAiming(state,
        firstLocation31, firstHeightInMeters, firstScreenPoint,
        secondLocation31, secondHeightInMeters, secondScreenPoint,
        zoomAndRotation);
    if (!ok)
        return -1.0f;

    const auto expectedFlatZoom = state.zoomLevel
        + Utilities::visualZoomToFraction(state.visualZoom)
        + static_cast<float>(zoomAndRotation.x);
    setFlatZoomToState(state, expectedFlatZoom, false, true);

    state.surfaceZoomLevel = getSurfaceZoom(state, state.surfaceVisualZoom);
    return state.surfaceZoomLevel + Utilities::visualZoomToFraction(state.surfaceVisualZoom);
}

float OsmAnd::MapRenderer::getMinZoomLevel() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);
    const auto result = static_cast<float>(minZoomLevelLimit) + Utilities::visualZoomToFraction(minVisualZoom);

    return result;
}

float OsmAnd::MapRenderer::getMaxZoomLevel() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    const auto result = static_cast<float>(_requestedState.maxZoomLimit);

    return result;
}

bool OsmAnd::MapRenderer::setMinZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (zoomLevel < MinZoomLevel || zoomLevel > MaxZoomLevel)
        return false;

    bool update = forcedUpdate || _requestedState.minZoomLimit != zoomLevel;
    if (!update)
        return false;

    _requestedState.minZoomLimit = zoomLevel;

    float minVisualZoom;
    const auto minZoomLevelLimit = getMinZoomLimit(_requestedState, _requestedState.target31, minVisualZoom);

    if (_requestedState.zoomLevel < minZoomLevelLimit)
    {
        _requestedState.zoomLevel = minZoomLevelLimit;
        _requestedState.isChanged = true;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.surfaceZoomLevel < minZoomLevelLimit)
    {
        _requestedState.surfaceZoomLevel = minZoomLevelLimit;
        _requestedState.surfaceZoomLevelToBe = minZoomLevelLimit;
        _requestedState.isChanged = true;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.zoomLevel == minZoomLevelLimit && _requestedState.visualZoom < minVisualZoom)
    {
        _requestedState.visualZoom = minVisualZoom;
        _requestedState.isChanged = true;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.surfaceZoomLevel == minZoomLevelLimit && _requestedState.surfaceVisualZoom < minVisualZoom)
    {
        _requestedState.surfaceVisualZoom = minVisualZoom;
        _requestedState.surfaceVisualZoomToBe = minVisualZoom;
        _requestedState.isChanged = true;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    return true;
}

bool OsmAnd::MapRenderer::setMaxZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate /*= false*/)
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (zoomLevel < MinZoomLevel || zoomLevel > MaxZoomLevel)
        return false;

    bool update = forcedUpdate || _requestedState.maxZoomLimit != zoomLevel;
    if (!update)
        return false;

    _requestedState.maxZoomLimit = zoomLevel;

    if (_requestedState.zoomLevel > zoomLevel)
    {
        _requestedState.zoomLevel = zoomLevel;
        _requestedState.isChanged = true;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    if (_requestedState.surfaceZoomLevel > zoomLevel)
    {
        _requestedState.surfaceZoomLevel = zoomLevel;
        _requestedState.surfaceZoomLevelToBe = zoomLevel;
        notifyRequestedStateWasUpdated(MapRendererStateChange::Zoom);
    }

    return true;
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getDetailedZoomLevel() const
{
    const auto result = _detailedZoomLevel.loadAcquire();

    return static_cast<ZoomLevel>(result);
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getMinimalZoomLevelsRangeLowerBound() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.mapLayersProviders.isEmpty())
        return _requestedState.minZoomLimit;

    auto zoomLevel = _requestedState.minZoomLimit;
    for (const auto& provider : constOf(_requestedState.mapLayersProviders))
        zoomLevel = qMax(zoomLevel, provider->getMinZoom());
    return zoomLevel;
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getMinimalZoomLevelsRangeUpperBound() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.mapLayersProviders.isEmpty())
        return _requestedState.maxZoomLimit;

    auto zoomLevel = _requestedState.maxZoomLimit;
    for (const auto& provider : constOf(_requestedState.mapLayersProviders))
        zoomLevel = qMin(zoomLevel, provider->getMaxZoom());
    return zoomLevel;
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getMaximalZoomLevelsRangeLowerBound() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.mapLayersProviders.isEmpty())
        return _requestedState.minZoomLimit;

    auto zoomLevel = _requestedState.maxZoomLimit;
    for (const auto& provider : constOf(_requestedState.mapLayersProviders))
        zoomLevel = qMin(zoomLevel, provider->getMinZoom());
    return zoomLevel;
}

OsmAnd::ZoomLevel OsmAnd::MapRenderer::getMaximalZoomLevelsRangeUpperBound() const
{
    QMutexLocker scopedLocker(&_requestedStateMutex);

    if (_requestedState.mapLayersProviders.isEmpty())
        return _requestedState.maxZoomLimit;

    auto zoomLevel = _requestedState.minZoomLimit;
    for (const auto& provider : constOf(_requestedState.mapLayersProviders))
        zoomLevel = qMax(zoomLevel, provider->getMaxZoom());
    return zoomLevel;
}

int OsmAnd::MapRenderer::getMaxMissingDataZoomShift() const
{
    return MaxMissingDataZoomShift;
}

int OsmAnd::MapRenderer::getMaxMissingDataUnderZoomShift() const
{
    return MaxMissingDataUnderZoomShift;
}

int OsmAnd::MapRenderer::getHeixelsPerTileSide() const
{
    return HeixelsPerTileSide;
}

int OsmAnd::MapRenderer::getElevationDataTileSize() const
{
    return ElevationDataTileSize;
}

bool OsmAnd::MapRenderer::updateCurrentDebugSettings()
{
    QReadLocker scopedLocker(&_debugSettingsLock);

    _requestedDebugSettings->copyTo(*_currentDebugSettings);

    return true;
}

std::shared_ptr<OsmAnd::MapRendererDebugSettings> OsmAnd::MapRenderer::getDebugSettings() const
{
    QReadLocker scopedLocker(&_debugSettingsLock);

    return _requestedDebugSettings->createCopy();
}

void OsmAnd::MapRenderer::setDebugSettings(const std::shared_ptr<const MapRendererDebugSettings>& debugSettings)
{
    QWriteLocker scopedLocker(&_debugSettingsLock);

    debugSettings->copyTo(*_requestedDebugSettings);
    _currentDebugSettingsInvalidatedCounter.fetchAndAddOrdered(1);

    invalidateFrame();
}

void OsmAnd::MapRenderer::useJSON()
{
    _jsonEnabled = true;
}

bool OsmAnd::MapRenderer::withJSON() const
{
    return _jsonEnabled;
}

void OsmAnd::MapRenderer::setJSON(const QJsonDocument* jsonDocument)
{
    QWriteLocker scopedLocker(&_jsonDocumentLock);

    _jsonDocument.reset(jsonDocument);
}

QByteArray OsmAnd::MapRenderer::getJSON() const
{
    QReadLocker scopedLocker(&_jsonDocumentLock);

    return _jsonDocument ? _jsonDocument->toJson() : QByteArray();
}

int OsmAnd::MapRenderer::getDefaultThreadsLimit()
{
    return QThread::idealThreadCount();
}

int OsmAnd::MapRenderer::getResourceWorkerThreadsLimit()
{
    const auto resources = _resources;
    if (resources)
        return  resources->getResourceWorkerThreadsLimit();

    return _maxResourceThreadsLimit > 0 ? _maxResourceThreadsLimit : getDefaultThreadsLimit();
}

void OsmAnd::MapRenderer::setResourceWorkerThreadsLimit(const unsigned int limit)
{
    _maxResourceThreadsLimit = limit;
    const auto resources = _resources;
    if (resources)
        resources->setResourceWorkerThreadsLimit(limit);
}

void OsmAnd::MapRenderer::resetResourceWorkerThreadsLimit()
{
    _resources->resetResourceWorkerThreadsLimit();
}

unsigned int OsmAnd::MapRenderer::getActiveResourceRequestsCount() const
{
    return static_cast<unsigned int>(_resources->_resourcesRequestTasksCounter.loadAcquire());
}

void OsmAnd::MapRenderer::dumpResourcesInfo() const
{
    getResources().dumpResourcesInfo();
}

float OsmAnd::MapRenderer::getBasicThreadsCPULoad()
{
    const auto resources = _resources;
    if (resources)
        return  resources->getBasicThreadsCPULoad();
    return NAN;
}

int OsmAnd::MapRenderer::getWaitTime() const
{
    return gpuAPI->waitTimeInMicroseconds.fetchAndStoreOrdered(0) / 1000;
}

float OsmAnd::MapRenderer::getPreviousElapsedSymbolsLoadingTime() const
{
    return symbolsLoadingTime;
}
