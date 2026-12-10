#ifndef _OSMAND_CORE_ATLAS_MAP_RENDERER_MAP3DOBJECTS_STAGE_OPENGL_H_
#define _OSMAND_CORE_ATLAS_MAP_RENDERER_MAP3DOBJECTS_STAGE_OPENGL_H_

#include "stdlib_common.h"

#include "QtExtensions.h"

#include "OsmAndCore.h"
#include "CommonTypes.h"
#include <OsmAndCore/PointsAndAreas.h>
#include <QtCore/QVector>
#include "AtlasMapRendererMap3DObjectsStage.h"
#include "AtlasMapRendererStageHelper_OpenGL.h"

namespace OsmAnd
{
    class AtlasMapRendererMap3DObjectsStage_OpenGL
        : public AtlasMapRendererMap3DObjectsStage
        , private AtlasMapRendererStageHelper_OpenGL
    {
        using AtlasMapRendererStageHelper_OpenGL::getRenderer;

    private:
        GLname _vao;
        GLname _colorVao;
        GLname _depthVao;

        Init3DObjectsType _init3DObjectsType;

        struct Model3DProgram
        {
            GLname id;
            QByteArray binaryCache;
            GLenum cacheFormat;

            // Vertex data
            struct
            {
                // Input data
                struct
                {
                    GLlocation location31;
                    GLlocation sizes;
                    GLlocation heights;
                    GLlocation normal;
                    GLlocation color;
                } in;

                // Params
                struct
                {
                    GLlocation mPerspectiveProjectionView;
                    GLlocation mDirectSunlightProjection;
                    GLlocation resultScale;
                    GLlocation target31;
                    GLlocation zoomLevel;
                    GLlocation metersPerUnit;
                    GLlocation zScaleFactor;
                } param;
            } vs;
            // Vertex data
            struct
            {
                // Params
                struct
                {
                    GLlocation alpha;
                    GLlocation fade;
                    GLlocation cameraPosition;
                    GLlocation lightDirection;
                    GLlocation shadowmap;
                    GLlocation shadowmapTexelSize;
                } param;
            } fs;
        } _program;
        Model3DProgram _colorProgram;
        Model3DProgram _depthProgram;

        bool _showBuildings = true;
        int64_t _frameTime = 0;
        int64_t _tiltFadeProgressMs = 0;
        int64_t _tiltRevealProgressMs = 0;
        QList<std::shared_ptr<const GPUAPI::MeshInGPU>> resourcesInGPU;
        QMap<int, QSet<TileId>> _firstTiles;
        QMap<int, QSet<TileId>> _firstSpace;
        QMap<int, QSet<TileId>> _secondTiles;
        QMap<int, QSet<TileId>> _secondSpace;
        QMap<int, QSet<TileId>>* actualTiles;
        QMap<int, QSet<TileId>>* actualSpace;
        QMap<int, QSet<TileId>>* oldTiles;
        QMap<int, QSet<TileId>>* oldSpace;

        bool initializeSimpleProgram();
        bool initializeColorProgram();
        bool initializeDepthProgram();
        void occupySpace(TileId tileIdN, int zoomLevel, int minZoomLevel,
            QMap<int, QSet<TileId>>& presentTiles, QMap<int, QSet<TileId>>& occupiedSpace) const;
        bool spaceAlreadyOccupied(TileId tileIdN, int zoomLevel, QMap<int, QSet<TileId>>& presentTiles,
            QMap<int, QSet<TileId>>& occupiedSpace, bool* exact = nullptr) const;
        void getResourcesInGPU(const std::shared_ptr<const IMapRendererResourcesCollection>& resourcesCollection,
            const int viewableDetalizationLevel, const int64_t appearTime);
        void renderDepth(bool primaryOnly, bool forShadowmap);
        void configureShadowmap(const Model3DProgram& program, ShadowMode shadowMode);
        void renderSimple(bool primaryOnly, ShadowMode shadowMode);
        void renderColor(bool primaryOnly, int64_t revealTime, ShadowMode shadowMode);
        std::shared_ptr<const GPUAPI::MeshInGPU> captureResourceInGPU(
            const std::shared_ptr<const IMapRendererResourcesCollection>& resourcesCollection,
            TileId normalizedTileId,
            ZoomLevel zoomLevel) const;
    public:
        explicit AtlasMapRendererMap3DObjectsStage_OpenGL(AtlasMapRenderer_OpenGL* renderer);
        ~AtlasMapRendererMap3DObjectsStage_OpenGL() override;

        virtual bool initialize();
        virtual MapRendererStage::StageResult render(
            IMapRenderer_Metrics::Metric_renderFrame* const metric, ShadowMode shadowMode = ShadowMode::None);
        virtual bool release(bool gpuContextLost);
    };
}

#endif // !defined(_OSMAND_CORE_ATLAS_MAP_RENDERER_MAP3DOBJECTS_STAGE_OPENGL_H_)


