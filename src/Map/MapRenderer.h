#ifndef _OSMAND_CORE_MAP_RENDERER_H_
#define _OSMAND_CORE_MAP_RENDERER_H_

#include "stdlib_common.h"
#include <atomic>
#include <functional>
#include <map>

#include "QtExtensions.h"
#include "ignore_warnings_on_external_includes.h"
#include <QAtomicInt>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QReadWriteLock>
#include <QSemaphore>
#include <QSet>
#include <QJsonDocument>
#include "restore_internal_warnings.h"

#include "OsmAndCore.h"
#include "CommonTypes.h"
#include "MapCommonTypes.h"
#include "MapRendererTypes_private.h"
#include "Thread.h"
#include "Dispatcher.h"
#include "IMapRenderer.h"
#include "GPUAPI.h"
#include "IMapTiledDataProvider.h"
#include "TiledEntriesCollection.h"
#include "MapRendererInternalState.h"
#include "MapRendererResourcesManager.h"
#include "MapSymbolsGroup.h"
#include "Stopwatch.h"
#include "MapMarkersCollection.h"
#include "AmenitySymbolsProvider.h"

namespace OsmAnd
{
    class MapRendererTiledResources;
    class MapSymbol;
    class MapRendererStage;
    class AtlasMapRendererSymbolsStage;
    class AtlasMapRendererSymbolsStageModel3D;
    struct MapRendererInternalState;

    class MapRenderer : public IMapRenderer, public std::enable_shared_from_this<MapRenderer>
    {
        Q_DISABLE_COPY_AND_MOVE(MapRenderer);

    public:
        typedef QSet< std::shared_ptr<MapRendererBaseResource> > MapSymbolReferenceOrigins;
        typedef QList< std::shared_ptr<const MapSymbolsGroup::AdditionalSymbolInstanceParameters> > MapSymbolAdditionalInstances;

        struct PublishedMapSymbolInfo
        {
            MapSymbolReferenceOrigins referenceOrigins;
            MapSymbolAdditionalInstances plottedInstances;
        };

        typedef QHash< std::shared_ptr<const MapSymbol>, PublishedMapSymbolInfo > PublishedMapSymbols;
        typedef std::map< std::shared_ptr<const MapSymbolsGroup>, PublishedMapSymbols, MapSymbolsGroup::Comparator > PublishedMapSymbolsByGroup;
        typedef QMap< int, PublishedMapSymbolsByGroup > PublishedMapSymbolsByOrder;

        enum {
            MaxMissingDataZoomShift = 5,
            MaxMissingDataUnderZoomShift = 2,
            HeixelsPerTileSide = (1 << MapRenderer::MaxMissingDataZoomShift) + 1,
            ElevationDataTileSize = HeixelsPerTileSide + 2,
            MaxNumberOfTilesSuitable = 64,
            MaxNumberOfTilesToUseUnderscaledOnce = MaxNumberOfTilesSuitable >> 2,
            MaxNumberOfTilesToUseUnderscaledTwice = MaxNumberOfTilesToUseUnderscaledOnce >> 2,
            MaxNumberOfTilesAllowed = 96,
            MaxNumberOfTilesUnderscaledOnce = MaxNumberOfTilesAllowed >> 2,
            MaxNumberOfTilesUnderscaledTwice = MaxNumberOfTilesUnderscaledOnce >> 2
        };

    private:
        // General:
        bool _isRenderingInitialized;
        mutable QMutex _initializationLock;
        mutable QReadWriteLock _setupOptionsLock;
        MapRendererSetupOptions _setupOptions;

        // Configuration-related:
        mutable QReadWriteLock _configurationLock;
        std::shared_ptr<MapRendererConfiguration> _currentConfiguration;
        std::shared_ptr<const MapRendererConfiguration> _currentConfigurationAsConst;
        std::shared_ptr<MapRendererConfiguration> _requestedConfiguration;
        QAtomicInt _currentConfigurationInvalidatedMask;
        bool updateCurrentConfiguration(const unsigned int currentConfigurationInvalidatedMask);

        // State-related:
        mutable QAtomicInt _hitSurface;
        mutable QAtomicInt _frameInvalidatesCounter;
        int _frameInvalidatesToBeProcessed;
        mutable QMutex _requestedStateMutex;
        MapRendererState _requestedState;
        MapRendererState _currentState;
        QAtomicInt _requestedStateUpdatedMask;
        void notifyRequestedStateWasUpdated(const MapRendererStateChange change);
        bool setSecondaryTarget(MapRendererState& state, bool forcedUpdate = false, bool disableUpdate = false);
        bool setMapTargetLocationToState(MapRendererState& state,
            const PointI& location31, const bool forcedUpdate = false, const bool disableUpdate = false);
        bool setMapTarget(MapRendererState& state,
            bool forcedUpdate = false, bool disableUpdate = false, bool ignoreSecondaryTarget = false);
        bool setMapTargetOnly(MapRendererState& state, const PointI& location31, const float heightInMeters,
            bool forcedUpdate = false, bool disableUpdate = false);
        bool setZoomToState(MapRendererState& state,
            const float zoom, const bool forcedUpdate = false, const bool disableUpdate = false);
        bool setZoomToState(MapRendererState& state,
            const ZoomLevel zoomLevel, const float visualZoom, const bool forcedUdpate = false, const bool disableUpdate = false);
        bool setFlatZoomToState(MapRendererState& state,
            const float zoom, const bool forcedUpdate = false, const bool disableUpdate = false);
        bool setFlatZoomToState(MapRendererState& state,
            const ZoomLevel zoomLevel, const float visualZoom, const bool forcedUpdate = false, const bool disableUpdate = false);
        bool setAzimuthToState(MapRendererState& state,
            const float azimuth, const bool forcedUdpate = false, const bool disableUpdate = false);

        // Resources-related:
        std::shared_ptr<MapRendererResourcesManager> _resources;
        QAtomicInt _resourcesGpuSyncRequestsCounter;

        // Symbols-related:
        void detachFromArrowProviders();
        QMutex _subsectionUpdateLock;
        QSet<int> _subsectionsToUpdate;
        mutable QReadWriteLock _publishedMapSymbolsByOrderLock;
        PublishedMapSymbolsByOrder _publishedMapSymbolsByOrder;
        QHash< std::shared_ptr<const MapSymbolsGroup>, SmartPOD<unsigned int, 0> > _publishedMapSymbolsGroups;
        QAtomicInt _publishedMapSymbolsCount;
        void doPublishMapSymbol(
            const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
            const std::shared_ptr<const MapSymbol>& symbol,
            const std::shared_ptr<MapRendererBaseResource>& resource);
        void doUnpublishMapSymbol(
            const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
            const std::shared_ptr<const MapSymbol>& symbol,
            const std::shared_ptr<MapRendererBaseResource>& resource);
        bool validatePublishedMapSymbolsIntegrity();
        QAtomicInt _suspendSymbolsUpdateCounter;
        volatile int _symbolsUpdateInterval;
        volatile float _symbolsFadeDuration;
        volatile double _symbolsFadeClock;
        volatile bool _updateSymbols;
        volatile bool _symbolsLoading;
        volatile bool _targetIsElevated;
        volatile bool _ignoreTargetElevation;
        float getTargetHeight(const MapRendererState& state, const PointI& location31) const;

        // GPU worker related:
        Qt::HANDLE _gpuWorkerThreadId;
        std::unique_ptr<Concurrent::Thread> _gpuWorkerThread;
        std::atomic<bool> _gpuWorkerThreadIsAlive;
        QSemaphore _gpuWorkerThreadStarted;
        QMutex _gpuWorkerThreadWakeupMutex;
        QWaitCondition _gpuWorkerThreadWakeup;
        QAtomicInt _gpuWorkerIsSuspended;
        // Asks the worker to stop between upload slices. It holds _gpuWorkerThreadActiveMutex for
        // the whole of processGpuWorker(), so without this anyone waiting on that mutex waits for
        // however many resources happened to be queued - which is what a frame cannot afford.
        QAtomicInt _gpuWorkerYieldRequested;
        mutable QMutex _gpuWorkerThreadActiveMutex;
        void gpuWorkerThreadProcedure();
        void processGpuWorker();
        void waitForGpuWorkerSync(int timeoutMs);

        // General:
        void invalidateFrame();
        Qt::HANDLE _renderThreadId;
        Concurrent::Dispatcher _renderThreadDispatcher;
        Concurrent::Dispatcher _gpuThreadDispatcher;

        // Debug-related:
        mutable QReadWriteLock _debugSettingsLock;
        QAtomicInt _currentDebugSettingsInvalidatedCounter;
        std::shared_ptr<MapRendererDebugSettings> _currentDebugSettings;
        std::shared_ptr<const MapRendererDebugSettings> _currentDebugSettingsAsConst;
        std::shared_ptr<MapRendererDebugSettings> _requestedDebugSettings;
        bool updateCurrentDebugSettings();

        // Optional JSON report:
        mutable QReadWriteLock _jsonDocumentLock;
        std::shared_ptr<const QJsonDocument> _jsonDocument;
        bool _jsonEnabled;

        int _maxResourceThreadsLimit;

        float _buildings3DAlpha;
        int _buildings3DDetalization;

        OsmAnd::Stopwatch symbolsLoadingStart;
        float symbolsLoadingTime = 0;

        double glViewportScale = 1;
        glm::vec2 glViewportShift = glm::vec2(0);

        virtual bool isEdgeVisible(const MapRendererInternalState& internalState,
            const glm::vec3& startPoint, const glm::vec3& endPoint) const = 0;
        virtual AreaI getVisibleBBox31(const MapRendererInternalState& internalState) const = 0;
        virtual AreaI getVisibleBBoxShifted(const MapRendererInternalState& internalState) const = 0;
        virtual double getPixelsToMetersScaleFactor(
            const MapRendererState& state, const MapRendererInternalState& internalState) const = 0;
        virtual ZoomLevel setTileZoomLevel(
            const MapRendererState& state, const MapRendererInternalState& internalState) = 0;
        virtual bool getNewTargetAndZoom(const MapRendererState& state,
            const PointI& screenPoint, const PointI& location31, const float height, PointI& target31,
            ZoomLevel& zoomLevel, float& visualZoom, double* shiftInPixels = nullptr) const = 0;
        virtual bool getNewTargetAndZoom(
            const MapRendererState& state, const PointI& location31, const float height, PointI& target31,
            ZoomLevel& zoomLevel, float& visualZoom, PointI& screenPoint) const = 0;
        virtual bool isLocationHeightAvailable(const MapRendererState& state, const PointI& location31) const = 0;
        virtual bool getExtraZoomAndTiltForRelief(const MapRendererState& state, PointF& zoomAndTilt) const = 0;
        virtual bool getExtraZoomAndRotationForAiming(const MapRendererState& state,
            const PointI& firstLocation31, const float firstHeightInMeters, const PointI& firstPoint,
            const PointI& secondLocation31, const float secondHeightInMeters, const PointI& secondPoint,
            PointD& zoomAndRotate) const = 0;
        virtual bool getTiltAndRotationForAiming(const MapRendererState& state,
            const PointI& firstLocation31, const float firstHeight, const PointI& firstPoint,
            const PointI& secondLocation31, const float secondHeight, const PointI& secondPoint,
            PointD& tiltAndRotate) const = 0;
        virtual bool getProjectedLocation(const MapRendererInternalState& internalState, const MapRendererState& state,
            const PointI& location31, const float height, PointI& outLocation31) const = 0;
        virtual bool getLastProjectablePoint(const MapRendererInternalState& internalState,
            const glm::vec3& startPoint, const glm::vec3& endPoint, glm::vec3& visiblePoint) const = 0;
        virtual bool isPointProjectable(const MapRendererInternalState& internalState, const glm::vec3& point) const = 0;
        virtual bool isPointVisible(const MapRendererInternalState& internalState, const glm::vec3& point, bool skipTop = false,
            bool skipLeft = false, bool skipBottom = false, bool skipRight = false, bool skipFront = false, bool skipBack = false, float tolerance = 0.0) const = 0;
        virtual float getWorldElevationOfLocation(const MapRendererState& state,
            const float elevationInMeters, const PointI& location31) const = 0;
        virtual float getElevationOfLocationInMeters(const MapRendererState& state,
            const float elevation, const ZoomLevel zoom, const PointI& location31) const = 0;
        virtual double getDistanceFactor(const MapRendererState& state, const float tileSize,
            double& baseUnits, float& sinAngleToPlane) const = 0;
        virtual OsmAnd::ZoomLevel getSurfaceZoom(const MapRendererState& state, float& surfaceVisualZoom) const = 0;
        virtual OsmAnd::ZoomLevel getFlatZoom(const MapRendererState& state, const ZoomLevel surfaceZoomLevel,
            const float surfaceVisualZoom, const double pointElevation, float& flatVisualZoom) const = 0;

    protected:
        MapRenderer(
            GPUAPI* const gpuAPI,
            const std::unique_ptr<const MapRendererConfiguration>& baseConfiguration,
            const std::unique_ptr<const MapRendererDebugSettings>& baseDebugSettings);

        // General:
        volatile bool gpuContextIsLost;
        mutable QMutex resourcesAreInUse;
        const std::unique_ptr<GPUAPI> gpuAPI;
        const MapRendererSetupOptions& setupOptions;
        bool hasGpuWorkerThread() const;
        bool isInGpuWorkerThread() const;
        bool isInRenderThread() const;
        int frameInvalidates() const;

        // Configuration-related:
        const std::shared_ptr<const MapRendererConfiguration>& currentConfiguration;
        enum class ConfigurationChange
        {
            ColorDepthForcing,
            TexturesFilteringMode,

            __LAST
        };
        enum {
            RegisteredConfigurationChangesCount = static_cast<unsigned int>(ConfigurationChange::__LAST)
        };
        enum CalculationSteps : int32_t
        {
            RequiredToUnproject = 0,
            RequiredToProject,
            LocalGeometry,
            FullGeometry,

            Complete
        };
        virtual uint32_t getConfigurationChangeMask(
            const std::shared_ptr<const MapRendererConfiguration>& current,
            const std::shared_ptr<const MapRendererConfiguration>& updated) const;
        void invalidateCurrentConfiguration(const uint32_t changesMask);
        virtual void validateConfigurationChange(const ConfigurationChange& change);

        // State-related:
        const MapRendererState& currentState;
        mutable QReadWriteLock _internalStateLock;
        virtual const MapRendererInternalState* getInternalStateRef() const = 0;
        virtual MapRendererInternalState* getInternalStateRef() = 0;
        virtual const MapRendererInternalState& getInternalState() const = 0;
        virtual MapRendererInternalState& getInternalState() = 0;
        virtual bool updateInternalState(
            MapRendererInternalState& outInternalState,
            const MapRendererState& state,
            const MapRendererConfiguration& configuration,
            const CalculationSteps neededSteps = Complete) const;

        // Resources-related:
        QAtomicInt _detailedZoomLevel;
        const MapRendererResourcesManager& getResources() const;
        MapRendererResourcesManager& getResources();
        std::shared_ptr<MapRendererResourcesManager>& getResourcesSharedPtr();
        virtual void onValidateResourcesOfType(const MapRendererResourceType type);
        void requestResourcesUploadOrUnload();
        bool adjustImageToConfiguration(
            const sk_sp<const SkImage>& input,
            sk_sp<SkImage>& output,
            const AlphaChannelPresence alphaChannelPresence = AlphaChannelPresence::Unknown) const;
        sk_sp<const SkImage> adjustImageToConfiguration(
            const sk_sp<const SkImage>& input,
            const AlphaChannelPresence alphaChannelPresence = AlphaChannelPresence::Unknown) const;

        // Symbols-related:
        QReadWriteLock& publishedMapSymbolsByOrderLock;
        const PublishedMapSymbolsByOrder& publishedMapSymbolsByOrder;
        void publishMapSymbol(
            const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
            const std::shared_ptr<const MapSymbol>& symbol,
            const std::shared_ptr<MapRendererBaseResource>& resource);
        void unpublishMapSymbol(
            const std::shared_ptr<const MapSymbolsGroup>& symbolGroup,
            const std::shared_ptr<const MapSymbol>& symbol,
            const std::shared_ptr<MapRendererBaseResource>& resource);
        void batchPublishMapSymbols(
            const QList< PublishOrUnpublishMapSymbol >& mapSymbolsToPublish);
        void batchUnpublishMapSymbols(
            const QList< PublishOrUnpublishMapSymbol >& mapSymbolsToUnublish);

        // General:

        // Debug-related:
        const std::shared_ptr<const MapRendererDebugSettings>& currentDebugSettings;

        // Customization points:
        virtual bool preInitializeRendering();
        virtual bool doInitializeRendering(bool reinitialize);
        virtual bool postInitializeRendering();

        virtual bool preUpdate(IMapRenderer_Metrics::Metric_update* metric);
        virtual bool doUpdate(IMapRenderer_Metrics::Metric_update* metric);
        virtual bool postUpdate(IMapRenderer_Metrics::Metric_update* metric);

        virtual bool prePrepareFrame();
        virtual bool doPrepareFrame();
        virtual bool postPrepareFrame();

        virtual bool preRenderFrame(IMapRenderer_Metrics::Metric_renderFrame* metric);
        virtual bool doRenderFrame(IMapRenderer_Metrics::Metric_renderFrame* metric) = 0;
        virtual bool postRenderFrame(IMapRenderer_Metrics::Metric_renderFrame* metric);

        virtual bool preReleaseRendering(bool gpuContextLost);
        virtual bool doReleaseRendering(bool gpuContextLost);
        virtual bool postReleaseRendering(bool gpuContextLost);

        virtual bool handleStateChange(const MapRendererState& state, MapRendererStateChanges mask);
        virtual void flushRenderCommands() = 0;
    public:
        virtual ~MapRenderer();

        virtual MapRendererSetupOptions getSetupOptions() const Q_DECL_OVERRIDE;
        virtual bool setup(const MapRendererSetupOptions& setupOptions) Q_DECL_OVERRIDE;

        // General:
        virtual bool isRenderingInitialized() const Q_DECL_OVERRIDE;
        virtual float getLocationHeightInMeters(const MapRendererState& state, const PointI& location31) const = 0;
        virtual ZoomLevel getMinZoomLimit(
            const MapRendererState& state, const PointI& target31, float& minVisualZoom) const = 0;
        virtual float clampVisualZoom(const float visualZoom) const = 0;

        // Configuration-related:
        virtual std::shared_ptr<MapRendererConfiguration> getConfiguration() const Q_DECL_OVERRIDE;
        virtual void setConfiguration(
            const std::shared_ptr<const MapRendererConfiguration>& configuration,
            bool forcedUpdate = false) Q_DECL_OVERRIDE;

        MapRendererState getFreshState(bool& isFresh) const;

        bool initializeRendering(bool fresh = true) override;
        bool update(IMapRenderer_Metrics::Metric_update* metric = nullptr) final;
        bool prepareFrame(IMapRenderer_Metrics::Metric_prepareFrame* metric = nullptr) final;
        bool renderFrame(IMapRenderer_Metrics::Metric_renderFrame* metric = nullptr) final;
        bool releaseRendering(bool gpuContextLost) override;

        virtual bool isIdle() const Q_DECL_OVERRIDE;
        virtual QString getNotIdleReason() const Q_DECL_OVERRIDE;
        virtual QString getGpuMemoryStats() const Q_DECL_OVERRIDE;

        ProgressSnapshot getProgressSnapshot() const Q_DECL_OVERRIDE;
        void setIdleStateChangedCallback(const IdleStateChangedCallback& callback) Q_DECL_OVERRIDE;
        void clearIdleStateChangedCallback() Q_DECL_OVERRIDE;

        // Idle-transition detection for setIdleStateChangedCallback: compared
        // at the end of each rendered frame; the callback fires only on
        // true/false flips (single-point debounce). The callable is owned by
        // the registrant; clearing the callback before teardown is expected.
        // _idleCallbackMutex guards the callable itself: the render thread
        // copies it under the lock and invokes the copy outside, so a
        // concurrent registration/clear can never tear or destroy a callable
        // being invoked.
        QMutex _idleCallbackMutex;
        IdleStateChangedCallback _idleStateChangedCallback;
        QAtomicInt _lastIdleState = 1; // true: a fresh renderer starts idle
        QAtomicInt _idleCallbackInFrame;
        void notifyIdleStateTransitionIfNeeded();

        virtual bool suspendGpuWorker() Q_DECL_OVERRIDE;
        virtual bool resumeGpuWorker() Q_DECL_OVERRIDE;

        virtual void reloadEverything() Q_DECL_OVERRIDE;

        virtual MapRendererState getState() const Q_DECL_OVERRIDE;
        virtual MapState getMapState() const Q_DECL_OVERRIDE;
        virtual MapState getFutureState() const Q_DECL_OVERRIDE;
        virtual void getGridConfiguration(GridConfiguration* gridConfiguration) const Q_DECL_OVERRIDE;
        virtual ZoomLevel getVisibleArea(AreaI* visibleBBoxShifted, PointI* target31) const Q_DECL_OVERRIDE;
        virtual bool isFrameInvalidated() const Q_DECL_OVERRIDE;
        virtual void forcedFrameInvalidate() Q_DECL_OVERRIDE;
        virtual void forcedGpuProcessingCycle() Q_DECL_OVERRIDE;

        Concurrent::Dispatcher& getRenderThreadDispatcher();
        Concurrent::Dispatcher& getGpuThreadDispatcher();

        virtual bool setMapLayerProvider(const int layerIndex, const std::shared_ptr<IMapLayerProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool resetMapLayerProvider(const int layerIndex, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMapLayerConfiguration(const int layerIndex, const MapLayerConfiguration& configuration, bool forcedUpdate = false) Q_DECL_OVERRIDE;

        virtual bool setElevationDataProvider(const std::shared_ptr<IMapElevationDataProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool resetElevationDataProvider(bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setElevationConfiguration(const ElevationConfiguration& configuration, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setElevationScaleFactor(const float scaleFactor, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual float getElevationScaleFactor() Q_DECL_OVERRIDE;

        virtual bool setMap3DObjectsProvider(const std::shared_ptr<IMapTiledDataProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool resetMap3DObjectsProvider(bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool add3DObjectColor(const PointI& location31, const FColorRGB& color) Q_DECL_OVERRIDE;
        virtual bool remove3DObjectColor(const PointI& location31) Q_DECL_OVERRIDE;
        virtual bool removeAll3DObjectColors() Q_DECL_OVERRIDE;

        virtual bool setGridConfiguration(const GridConfiguration& configuration, bool forcedUpdate = false) Q_DECL_OVERRIDE;

        virtual bool addSymbolsProvider(const std::shared_ptr<IMapTiledSymbolsProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool addSymbolsProvider(const int subsectionIndex, const std::shared_ptr<IMapTiledSymbolsProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool addSymbolsProvider(const std::shared_ptr<IMapKeyedSymbolsProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool addSymbolsProvider(const int subsectionIndex, const std::shared_ptr<IMapKeyedSymbolsProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool hasSymbolsProvider(const std::shared_ptr<IMapTiledSymbolsProvider>& provider) Q_DECL_OVERRIDE;
        virtual bool hasSymbolsProvider(const std::shared_ptr<IMapKeyedSymbolsProvider>& provider) Q_DECL_OVERRIDE;
        virtual int getSymbolsProviderSubsection(const std::shared_ptr<IMapTiledSymbolsProvider>& provider) Q_DECL_OVERRIDE;
        virtual int getSymbolsProviderSubsection(const std::shared_ptr<IMapKeyedSymbolsProvider>& provider) Q_DECL_OVERRIDE;
        virtual bool removeSymbolsProvider(const std::shared_ptr<IMapTiledSymbolsProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool removeSymbolsProvider(const std::shared_ptr<IMapKeyedSymbolsProvider>& provider, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool removeAllSymbolsProviders(bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSymbolSubsectionConfiguration(const int subsectionIndex, const SymbolSubsectionConfiguration& configuration, bool forcedUpdate = false) Q_DECL_OVERRIDE;

        virtual bool setWindowSize(const PointI& windowSize, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setViewport(const AreaI& viewport, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setViewportScale(double scale, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setViewportShift(int x, int y, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual double getViewportScale() const Q_DECL_OVERRIDE;
        virtual glm::vec2 getViewportShift() const Q_DECL_OVERRIDE;
        virtual bool setFlip(bool flip, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFlatEarth(bool flatEarth, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFieldOfView(const float fieldOfView, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setVisibleDistance(const float visibleDistance, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setDetailedDistance(const float detailedDistance, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSkyColor(const FColorRGB& color, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setAzimuth(const float azimuth,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setElevationAngle(const float elevationAngle, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual float getAzimuth() const Q_DECL_OVERRIDE;
        virtual float getElevationAngle() const Q_DECL_OVERRIDE;
        virtual bool setTarget(const PointI& target31,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setTargetWithFlatZoom(const PointI& target31, const ZoomLevel zoomLevel, const float visualZoom,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMapTarget(const PointI& screenPoint, const PointI& location31,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setIgnoreTargetElevation(bool ignore) Q_DECL_OVERRIDE;
        virtual bool resetMapTarget() Q_DECL_OVERRIDE;
        virtual bool resetMapTargetPixelCoordinates(const PointI& screenPoint) Q_DECL_OVERRIDE;
        virtual bool setMapTargetPixelCoordinates(const PointI& screenPoint,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMapTargetLocation(const PointI& location31,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSecondaryTarget(const PointI& screenPoint, const PointI& location31,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSecondaryTargetPixelCoordinates(const PointI& screenPoint,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSecondaryTargetLocation(const PointI& location31,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual int getAimingActions() Q_DECL_OVERRIDE;
        virtual bool setAimingActions(const int actionBits, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFlatZoom(const float zoom, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFlatZoom(const ZoomLevel zoomLevel, const float visualZoom,
            bool forcedUpdate = false, bool disableUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFlatZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFlatVisualZoom(const float visualZoom, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual float getZoom() Q_DECL_OVERRIDE;
        virtual bool setZoom(const float zoom, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setZoom(
            const ZoomLevel zoomLevel, const float visualZoom, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual ZoomLevel getZoomLevel() Q_DECL_OVERRIDE;
        virtual bool setZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual float getVisualZoom() Q_DECL_OVERRIDE;
        virtual bool setVisualZoom(const float visualZoom, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setVisualZoomShift(const float visualZoomShift, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool restoreFlatZoom(const float heightInMeters, bool forcedUpdate = false) Q_DECL_OVERRIDE;

        virtual bool setStubsStyle(const MapStubStyle style, bool forcedUpdate = false) Q_DECL_OVERRIDE;

        virtual bool setBackgroundColor(const FColorRGB& color, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setFogColor(const FColorRGB& color, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMyLocationColor(const FColorARGB& color, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMyLocation31(const PointI& location31, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMyLocationRadiusInMeters(const float radius, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMyDirection(const float directionAngle, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMyDirectionRadius(const float radius, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSymbolsOpacity(const float opacityFactor, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual float getSymbolsOpacity() const Q_DECL_OVERRIDE;
        virtual bool hitSurface() const Q_DECL_OVERRIDE;
        virtual bool set3DBuildingsAlpha(const float alpha, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual float get3DBuildingsAlpha() const Q_DECL_OVERRIDE;
        virtual bool set3DBuildingsDetalization(const int detalization, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual int get3DBuildingsDetalization() const Q_DECL_OVERRIDE;
        virtual bool castShadows(bool enableShadows) Q_DECL_OVERRIDE;
        virtual bool setSunAngle(float sunAngle, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSunAzimuth(float sunAzimuth, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setSunTime(int64_t sunTime, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setDateTime(const int64_t dateTime, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool changeTimePeriod() Q_DECL_OVERRIDE;
        virtual bool getMapTargetLocation(PointI& location31) const Q_DECL_OVERRIDE;
        virtual bool getSecondaryTargetLocation(PointI& location31) const Q_DECL_OVERRIDE;
        virtual float getMapTargetHeightInMeters() const Q_DECL_OVERRIDE;
        virtual float getSurfaceZoomAfterPinch(
            const PointI& firstLocation31, const float firstHeightInMeters, const PointI& firstScreenPoint,
            const PointI& secondLocation31, const float secondHeightInMeters, const PointI& secondScreenPoint) Q_DECL_OVERRIDE;
        virtual float getSurfaceZoomAfterPinchWithParams(
            const PointI& fixedLocation31, float surfaceZoom, float rotation,
            const PointI& firstLocation31, const float firstHeightInMeters, const PointI& firstScreenPoint,
            const PointI& secondLocation31, const float secondHeightInMeters, const PointI& secondScreenPoint) Q_DECL_OVERRIDE;
        virtual float getHeightOfLocation(const MapRendererState& state, const PointI& location31) const = 0;

        virtual float getMinZoomLevel() const Q_DECL_OVERRIDE;
        virtual float getMaxZoomLevel() const Q_DECL_OVERRIDE;
        virtual bool setMinZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate = false) Q_DECL_OVERRIDE;
        virtual bool setMaxZoomLevel(const ZoomLevel zoomLevel, bool forcedUpdate = false) Q_DECL_OVERRIDE;

        virtual ZoomLevel getDetailedZoomLevel() const Q_DECL_OVERRIDE;

        virtual ZoomLevel getMinimalZoomLevelsRangeLowerBound() const Q_DECL_OVERRIDE;
        virtual ZoomLevel getMinimalZoomLevelsRangeUpperBound() const Q_DECL_OVERRIDE;
        virtual ZoomLevel getMaximalZoomLevelsRangeLowerBound() const Q_DECL_OVERRIDE;
        virtual ZoomLevel getMaximalZoomLevelsRangeUpperBound() const Q_DECL_OVERRIDE;

        virtual int getMaxMissingDataZoomShift() const Q_DECL_OVERRIDE;
        virtual int getMaxMissingDataUnderZoomShift() const Q_DECL_OVERRIDE;
        virtual int getHeixelsPerTileSide() const Q_DECL_OVERRIDE;
        virtual int getElevationDataTileSize() const Q_DECL_OVERRIDE;

        // Symbols-related:
        virtual unsigned int getSymbolsCount() const Q_DECL_OVERRIDE;
        virtual bool isSymbolsUpdateSuspended(int* const pOutSuspendsCounter = nullptr) const Q_DECL_OVERRIDE;
        virtual bool suspendSymbolsUpdate() Q_DECL_OVERRIDE;
        virtual bool resumeSymbolsUpdate() Q_DECL_OVERRIDE;
        virtual int getSymbolsUpdateInterval() Q_DECL_OVERRIDE;
        virtual void setSymbolsUpdateInterval(int interval) Q_DECL_OVERRIDE;
        virtual void setSymbolsFade(float durationMs, double clockMs = -1.0) Q_DECL_OVERRIDE;
        float getSymbolsFadeDuration() const { return _symbolsFadeDuration; }
        double getSymbolsFadeClock() const { return _symbolsFadeClock; }
        virtual void setUpdateSymbols(bool update) Q_DECL_OVERRIDE;
        virtual bool needUpdatedSymbols() Q_DECL_OVERRIDE;
        virtual void updateSubsection(int subsection) Q_DECL_OVERRIDE;
        virtual void refreshSubsections(const QSet<int>& subsections) Q_DECL_OVERRIDE;
        virtual QSet<int> getSubsectionsToUpdate() Q_DECL_OVERRIDE;
        virtual void setSymbolsLoading(bool active) Q_DECL_OVERRIDE;
        virtual bool isSymbolsLoadingActive() Q_DECL_OVERRIDE;

        // Debug-related:
        virtual std::shared_ptr<MapRendererDebugSettings> getDebugSettings() const Q_DECL_OVERRIDE;
        virtual void setDebugSettings(const std::shared_ptr<const MapRendererDebugSettings>& debugSettings) Q_DECL_OVERRIDE;

        virtual void useJSON() Q_DECL_OVERRIDE;
        virtual bool withJSON() const Q_DECL_OVERRIDE;
        virtual void setJSON(const QJsonDocument* jsonDocument) Q_DECL_OVERRIDE;
        virtual QByteArray getJSON() const Q_DECL_OVERRIDE;

        virtual int getDefaultThreadsLimit() Q_DECL_OVERRIDE;
        virtual int getResourceWorkerThreadsLimit() Q_DECL_OVERRIDE;
        virtual void setResourceWorkerThreadsLimit(const unsigned int limit) Q_DECL_OVERRIDE;
        virtual void resetResourceWorkerThreadsLimit() Q_DECL_OVERRIDE;
        virtual unsigned int getActiveResourceRequestsCount() const Q_DECL_OVERRIDE;
        virtual void dumpResourcesInfo() const Q_DECL_OVERRIDE;
        virtual float getBasicThreadsCPULoad() Q_DECL_OVERRIDE;
        virtual int getWaitTime() const Q_DECL_OVERRIDE;

        float getPreviousElapsedSymbolsLoadingTime() const override;

    friend struct OsmAnd::MapRendererInternalState;
    friend class OsmAnd::MapRendererStage;
    friend class OsmAnd::AtlasMapRendererSymbolsStage;
    friend class OsmAnd::AtlasMapRendererSymbolsStageModel3D;
    friend class OsmAnd::MapRendererResourcesManager;
    friend class OsmAnd::MapRendererTiledSymbolsResource;
    friend class OsmAnd::MapRendererRasterMapLayerResource;
    };
}

#endif // !defined(_OSMAND_MAP_RENDERER_H_)
