#include "AtlasMapRendererMap3DObjectsStage_OpenGL.h"

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <QSet>
#include <QHash>

#include "OpenGL/GPUAPI_OpenGL.h"
#include "AtlasMapRenderer_OpenGL.h"
#include "Utilities.h"
#include "MapRendererTiledResourcesCollection.h"
#include "MapRenderer3DObjects.h"
#include "MapRendererDebugSettings.h"
#include <OsmAndCore/Map/Map3DObjectsProvider.h>
#include "Stopwatch.h"
#include "Logging.h"

#define BUILDINGS_FADE_ANIMATION_PERIOD 500
#define BUILDINGS_APPEAR_ELEVATION_ANGLE 69.0f
#define BUILDINGS_DISAPPEAR_ELEVATION_ANGLE 71.0f

using namespace OsmAnd;

namespace
{
    const QString vertexShaderBase = QString(R"(
            INPUT ivec2 in_vs_location31;
            INPUT vec2 in_vs_heights;
            
            %ColorInOutDeclaration%
            %ShadowVertexDeclaration%
            
            uniform mat4 param_vs_mPerspectiveProjectionView;
            uniform vec4 param_vs_resultScale;
            uniform ivec2 param_vs_target31;
            uniform int param_vs_zoomLevel;
            uniform float param_vs_metersPerUnit;
            uniform float param_vs_zScaleFactor;
            
            const int MAX_TILE_NUMBER = (1 << 31) - 1;
            const int MIDDLE_TILE_NUMBER = MAX_TILE_NUMBER / 2 + 1;
            
            ivec2 shortestVector31(ivec2 p0, ivec2 p1)
            {
                ivec2 offset = p1 - p0;
                ivec2 signOffset = sign(offset);
                ivec2 absOffset = abs(offset);
                
                ivec2 needsCorrection = ivec2(
                    absOffset.x >= MIDDLE_TILE_NUMBER ? 1 : 0,
                    absOffset.y >= MIDDLE_TILE_NUMBER ? 1 : 0
                );
                
                offset.x = offset.x - signOffset.x * needsCorrection.x * (MAX_TILE_NUMBER + 1);
                offset.y = offset.y - signOffset.y * needsCorrection.y * (MAX_TILE_NUMBER + 1);
                
                return offset;
            }

            void main()
            {
                float vertexHeight = in_vs_heights.x / param_vs_metersPerUnit;
                float terrainElevation = in_vs_heights.y * param_vs_zScaleFactor / param_vs_metersPerUnit;
                float elevation = terrainElevation + vertexHeight;
        
                ivec2 offset31 = shortestVector31(param_vs_target31, in_vs_location31);
                float tileFactor = 100.0 / float(1 << (31 - param_vs_zoomLevel));
                vec2 offsetFromTarget = vec2(offset31) * tileFactor;
                vec3 worldPos = vec3(offsetFromTarget.x, elevation, offsetFromTarget.y);

                %ColorCalculation%
                %ShadowVertexCalculation%
                
                vec4 v = param_vs_mPerspectiveProjectionView * vec4(worldPos, 1.0);
                gl_Position = v * param_vs_resultScale;
            }
        )");

    const QString shadowVertexDeclaration = QString(R"(
            uniform mat4 param_vs_mDirectSunlightProjection;
            PARAM_OUTPUT highp vec4 v2f_shadowPosition;
        )");

    const QString shadowVertexCalculation = QString(R"(
                v2f_shadowPosition = param_vs_mDirectSunlightProjection * vec4(worldPos, 1.0);
                v2f_shadowPosition.y *= param_vs_resultScale.y;
        )");

    const QString shadowFragmentShader = QString(R"(
            PARAM_INPUT highp vec4 v2f_shadowPosition;
            uniform highp sampler2DShadow param_fs_shadowmap;
            uniform highp float param_fs_shadowmapTexelSize;

            float sampleShadowmap(highp vec3 p, float part)
            {
                highp float halfTexelSize = param_fs_shadowmapTexelSize * 0.5;
                p.xy = clamp(p.xy, vec2(halfTexelSize), vec2(1.0 - halfTexelSize));
                p.y = (p.y + part) / 2.0;
                p.z = clamp(p.z, 0.0, 1.0 - 1e-5);
                return SAMPLE_TEXTURE_2D_SHADOW(param_fs_shadowmap, p);
            }

            float inShadow(float part, bool isLit)
            {
                highp vec3 p = v2f_shadowPosition.xyz / max(v2f_shadowPosition.w, 1e-8);
                p = p * 0.5 + 0.5;
                highp vec3 dx = dFdx(p);
                highp vec3 dy = dFdy(p);
                if (v2f_shadowPosition.w <= 0.0 || !all(greaterThanEqual(p, vec3(0.0))) ||
                    !all(lessThanEqual(p, vec3(1.0))))
                    return 0.0;

                p.z -= 1e-5;
                highp vec3 plane = cross(dx, dy);
                if (plane.z < 0.0 && !isLit)
                    return 1.0;
                highp float scale = dot(dx.xy, dx.xy) + dot(dy.xy, dy.xy);
                if (!(scale > 0.0 && abs(plane.z) > 1e-4 * scale))
                    return sampleShadowmap(p, part);
                highp vec2 gradient = -plane.xy / plane.z;
                if (!all(lessThan(abs(gradient), vec2(1e20))))
                    return sampleShadowmap(p, part);

                p.z -= min(dot(abs(gradient), vec2(param_fs_shadowmapTexelSize)), param_fs_shadowmapTexelSize);

                float shadow = 0.0;
                for (int y = -1; y <= 1; y++)
                {
                    for (int x = -1; x <= 1; x++)
                    {
                        highp vec2 offset = vec2(float(x), float(y)) * param_fs_shadowmapTexelSize;
                        highp float depthCorrection = clamp(dot(gradient, offset),
                            -param_fs_shadowmapTexelSize, param_fs_shadowmapTexelSize);
                        highp float depth = p.z + depthCorrection;
                        shadow += sampleShadowmap(vec3(p.xy + offset, depth), part);
                    }
                }

                return shadow / 9.0;
            }
        )");
}

AtlasMapRendererMap3DObjectsStage_OpenGL::AtlasMapRendererMap3DObjectsStage_OpenGL(AtlasMapRenderer_OpenGL* renderer)
    : AtlasMapRendererMap3DObjectsStage(renderer)
    , AtlasMapRendererStageHelper_OpenGL(this)
    , actualTiles(&_firstTiles)
    , actualSpace(&_firstSpace)
    , oldTiles(&_secondTiles)
    , oldSpace(&_secondSpace)
{
}

AtlasMapRendererMap3DObjectsStage_OpenGL::~AtlasMapRendererMap3DObjectsStage_OpenGL()
{
}

bool AtlasMapRendererMap3DObjectsStage_OpenGL::initializeSimpleProgram()
{
    const auto nextInit3DobjectsType = static_cast<Init3DObjectsType>(static_cast<int>(_init3DObjectsType) + 1);
    _init3DObjectsType = Init3DObjectsType::Incomplete;

    const auto gpuAPI = getGPUAPI();
    
    QHash<QString, GPUAPI_OpenGL::GlslProgramVariable> variablesMap;
    _program.id = 0;

    if (!_program.binaryCache.isEmpty())
    {
        _program.id = gpuAPI->linkProgram(0, nullptr, _program.binaryCache, _program.cacheFormat, true, &variablesMap);
    }

    if (!_program.id.isValid())
    {
        const QString colorInOutDeclaration = QString(R"(
            INPUT vec3 in_vs_normal;
            INPUT vec4 in_vs_color;

            PARAM_OUTPUT highp vec3 v2f_pointNormal;
            PARAM_OUTPUT highp vec4 v2f_pointColor;
        )");
        const QString colorCalculation = QString(R"(
                v2f_pointNormal = in_vs_normal;
                vec3 color = in_vs_color.rgb;
                float b = dot(color, vec3(0.2126, 0.7152, 0.0722)) / 0.2;
                color = b > 1.0 ? color : (b > 0.0 ? color / b : vec3(0.2));
                v2f_pointColor = vec4(clamp(color, 0.0, 1.0), in_vs_color.a);
        )");

        auto vertexShader = vertexShaderBase;
        vertexShader.replace("%ColorInOutDeclaration%", colorInOutDeclaration);
        vertexShader.replace("%ColorCalculation%", colorCalculation);
        vertexShader.replace("%ShadowVertexDeclaration%", shadowVertexDeclaration);
        vertexShader.replace("%ShadowVertexCalculation%", shadowVertexCalculation);

        auto fragmentShader = QString(R"(
            PARAM_INPUT highp vec3 v2f_pointNormal;
            PARAM_INPUT highp vec4 v2f_pointColor;
            
            uniform float param_fs_alpha;
            uniform vec3 param_fs_lightDirection;
            %ShadowFragmentShader%
            
            void main()
            {
                vec3 n = normalize(v2f_pointNormal);
                float d = dot(-param_fs_lightDirection, n);
                bool isLit = d > 0.0;
                float shadow = 0.0;
                if (param_fs_shadowmapTexelSize < 1.0)
                {
                    shadow = inShadow(0.0, isLit);
                    if (param_fs_alpha > 0.0 && param_fs_alpha < 1.0)
                        shadow = max(shadow, inShadow(1.0, isLit) * param_fs_alpha);
                    float q = 1.0 - clamp(-param_fs_lightDirection.y, 0.0, 1.0);
                    q *= q;
                    shadow *= 1.0 - q;
                    shadow += q * q * q * q;
                }
                d = ((isLit ? mix(d * d, 0.0, shadow) : -(d * d)) + 1.0) * 0.5 + 0.1;
                vec3 color = v2f_pointColor.rgb * d;
                FRAGMENT_COLOR_OUTPUT = vec4(clamp(color, 0.0, 1.0), param_fs_alpha);
            }
        )");
        fragmentShader.replace("%ShadowFragmentShader%", shadowFragmentShader);

        auto preprocessedVertexShader = vertexShader;
        gpuAPI->preprocessVertexShader(preprocessedVertexShader);
        gpuAPI->optimizeVertexShader(preprocessedVertexShader);

        auto preprocessedFragmentShader = fragmentShader;
        gpuAPI->preprocessFragmentShader(preprocessedFragmentShader);
        gpuAPI->optimizeFragmentShader(preprocessedFragmentShader);

        _program.binaryCache = gpuAPI->readProgramBinary(preprocessedVertexShader,
            preprocessedFragmentShader, setupOptions.pathToOpenGLShadersCache, _program.cacheFormat);

        if (!_program.binaryCache.isEmpty())
        {
            _program.id = gpuAPI->linkProgram(
                0, nullptr, _program.binaryCache, _program.cacheFormat, true, &variablesMap);
        }
        if (_program.binaryCache.isEmpty() || !_program.id.isValid())
        {
            LogPrintf(LogSeverityLevel::Info,
                "Starting shader compilation for AtlasMapRendererMap3DObjectsStage_OpenGL::Simple");
            const auto vsId = gpuAPI->compileShader(GL_VERTEX_SHADER, qPrintable(preprocessedVertexShader));
            if (vsId == 0)
            {
                LogPrintf(LogSeverityLevel::Error, "Failed to compile Map3DObjects simple vertex shader");
                return false;
            }

            const auto fsId = gpuAPI->compileShader(GL_FRAGMENT_SHADER, qPrintable(preprocessedFragmentShader));
            if (fsId == 0)
            {
                glDeleteShader(vsId);
                GL_CHECK_RESULT;

                LogPrintf(LogSeverityLevel::Error, "Failed to compile Map3DObjects simple fragment shader");
                return false;
            }

            LogPrintf(LogSeverityLevel::Info,
                "Finished shader compilation for AtlasMapRendererMap3DObjectsStage_OpenGL::Simple");
            const GLuint shaders[] = { vsId, fsId };
            _program.id = gpuAPI->linkProgram(
                2, shaders, _program.binaryCache, _program.cacheFormat, true, &variablesMap);
            if (_program.id.isValid() && !_program.binaryCache.isEmpty())
            {
                gpuAPI->writeProgramBinary(
                    preprocessedVertexShader,
                    preprocessedFragmentShader,
                    setupOptions.pathToOpenGLShadersCache,
                    _program.binaryCache,
                    _program.cacheFormat);
            }
        }
    }

    if (!_program.id.isValid())
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed to link Map3DObjects simple shader program");
        return false;
    }

    const auto lookup = gpuAPI->obtainVariablesLookupContext(_program.id, variablesMap);
    bool ok = true;
    ok = ok && lookup->lookupLocation(_program.vs.in.location31, "in_vs_location31", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_program.vs.in.heights, "in_vs_heights", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_program.vs.in.normal, "in_vs_normal", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_program.vs.in.color, "in_vs_color", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_program.vs.param.mPerspectiveProjectionView, "param_vs_mPerspectiveProjectionView", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.vs.param.mDirectSunlightProjection, "param_vs_mDirectSunlightProjection", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.vs.param.resultScale, "param_vs_resultScale", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.vs.param.target31, "param_vs_target31", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.vs.param.zoomLevel, "param_vs_zoomLevel", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.vs.param.metersPerUnit, "param_vs_metersPerUnit", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.vs.param.zScaleFactor, "param_vs_zScaleFactor", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.fs.param.alpha, "param_fs_alpha", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.fs.param.lightDirection, "param_fs_lightDirection", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.fs.param.shadowmap, "param_fs_shadowmap", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_program.fs.param.shadowmapTexelSize, "param_fs_shadowmapTexelSize", GlslVariableType::Uniform);

    if (!ok)
    {
        glDeleteProgram(_program.id);
        GL_CHECK_RESULT;

        _program.id.reset();

        LogPrintf(LogSeverityLevel::Error,
            "Failed to find variable in Map3DObjects simple shader program");
        return false;
    }

    if (_vao.isValid())
    {
        gpuAPI->useVAO(_vao);
        
        glEnableVertexAttribArray(*_program.vs.in.location31);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_program.vs.in.heights);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_program.vs.in.normal);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_program.vs.in.color);
        GL_CHECK_RESULT;
        
        gpuAPI->initializeVAO(_vao);
        gpuAPI->unuseVAO();
    }

    _init3DObjectsType = nextInit3DobjectsType;
    return true;
}

bool AtlasMapRendererMap3DObjectsStage_OpenGL::initializeColorProgram()
{
    const auto nextInit3DobjectsType = static_cast<Init3DObjectsType>(static_cast<int>(_init3DObjectsType) + 1);
    _init3DObjectsType = Init3DObjectsType::Incomplete;

    const auto gpuAPI = getGPUAPI();
    
    QHash<QString, GPUAPI_OpenGL::GlslProgramVariable> variablesMap;
    _colorProgram.id = 0;

    if (!_colorProgram.binaryCache.isEmpty())
    {
        _colorProgram.id = gpuAPI->linkProgram(
            0, nullptr, _colorProgram.binaryCache, _colorProgram.cacheFormat, true, &variablesMap);
    }

    if (!_colorProgram.id.isValid())
    {
        const QString colorInOutDeclaration = QString(R"(
            INPUT vec3 in_vs_normal;
            INPUT vec4 in_vs_color;
            INPUT vec4 in_vs_sizes;

            PARAM_OUTPUT highp vec3 v2f_pointPosition;
            PARAM_OUTPUT highp vec3 v2f_pointNormal;
            PARAM_OUTPUT highp vec4 v2f_pointColor;
            PARAM_OUTPUT highp vec4 v2f_sizes;
            PARAM_OUTPUT highp float v2f_height;
        )");
        const QString colorCalculation = QString(R"(
                v2f_sizes.xy = in_vs_sizes.xy;
                v2f_sizes.z = in_vs_sizes.z * tileFactor;
                v2f_sizes.w = in_vs_sizes.w / param_vs_metersPerUnit;
                v2f_height = in_vs_heights.x;
                v2f_pointPosition = worldPos;
                v2f_pointNormal = in_vs_normal;
                vec3 color = in_vs_color.rgb;
                float b = dot(color, vec3(0.2126, 0.7152, 0.0722)) / 0.2;
                color = b > 1.0 ? color : (b > 0.0 ? color / b : vec3(0.2));
                v2f_pointColor = vec4(clamp(color, 0.0, 1.0), in_vs_color.a);
        )");

        auto vertexShader = vertexShaderBase;
        vertexShader.replace("%ColorInOutDeclaration%", colorInOutDeclaration);
        vertexShader.replace("%ColorCalculation%", colorCalculation);
        vertexShader.replace("%ShadowVertexDeclaration%", shadowVertexDeclaration);
        vertexShader.replace("%ShadowVertexCalculation%", shadowVertexCalculation);

        auto fragmentShader = QString(R"(
            PARAM_INPUT highp vec3 v2f_pointPosition;
            PARAM_INPUT highp vec3 v2f_pointNormal;
            PARAM_INPUT highp vec4 v2f_pointColor;
            PARAM_INPUT highp vec4 v2f_sizes;
            PARAM_INPUT highp float v2f_height;
            
            uniform float param_fs_alpha;
            uniform vec2 param_fs_fade; // Reveal height in meters (x) and opacity multiplier (y).
            uniform vec3 param_fs_cameraPosition;
            uniform vec3 param_fs_lightDirection;
            %ShadowFragmentShader%
            
            void main()
            {
                vec3 v = normalize(param_fs_cameraPosition - v2f_pointPosition);
                vec3 n = normalize(v2f_pointNormal);
                bool top = abs(n.y) > 0.0;
                float a = atan(n.x, n.z);
                vec2 p = abs(v2f_sizes.zw) + 10.0;
                vec2 g = clamp(pow(v2f_sizes.xy, p) - pow(1.0 - v2f_sizes.xy, p), 0.0, 1.0) * 0.4;
                g.x = dot(-param_fs_lightDirection, n) < 0.0 ? -g.x : g.x;
                n = top ? n : normalize(vec3(sin(a + g.x), sin(g.y), cos(a + g.x)));
                vec3 r = reflect(param_fs_lightDirection, n);
                float h = pow((clamp(dot(r, v), 0.5, 1.0) - 0.5) * 2.0, 3.0) * 0.2;
                float qa = floor(a * 2.0) * 0.5;
                vec2 s = top ? vec2(0.0, 0.0) : vec2(sin(qa), cos(qa)) + v2f_pointColor.a;
                float d = dot(-param_fs_lightDirection, n);
                bool isLit = d > 0.0;
                float shadow = 0.0;
                if (param_fs_shadowmapTexelSize < 1.0)
                {
                    shadow = inShadow(0.0, isLit);
                    if (param_fs_alpha > 0.0 && param_fs_alpha < 1.0)
                        shadow = max(shadow, inShadow(1.0, isLit) * param_fs_alpha);
                    float q = 1.0 - clamp(-param_fs_lightDirection.y, 0.0, 1.0);
                    q *= q;
                    shadow *= 1.0 - q;
                    shadow += q * q * q * q;
                }
                d = ((isLit ? mix(d * d, 0.0, shadow) : -(d * d)) + 1.0) * 0.5 + 0.1;
                d *= !top && v2f_sizes.z > 0.0 ? fract(sin(dot(s, vec2(12.9898, 78.233))) * 43758.5453) * 0.14 + 0.93 : 1.0;
                d /= 1.0 + exp(-v2f_height * 0.05) * 0.2;
                d *= 1.0 + pow(1.0 - clamp(dot(n, v), 0.0, 1.0), 3.0) * 0.2;
                vec3 color = mix(v2f_pointColor.rgb * d, vec3(1.0), mix(h, 0.0, shadow));
                float alpha = param_fs_alpha * param_fs_fade.y * min(param_fs_fade.x / max(v2f_height, 0.001), 1.0);
                FRAGMENT_COLOR_OUTPUT = vec4(clamp(color, 0.0, 1.0), alpha);
            }
        )");
        fragmentShader.replace("%ShadowFragmentShader%", shadowFragmentShader);

        auto preprocessedVertexShader = vertexShader;
        gpuAPI->preprocessVertexShader(preprocessedVertexShader);
        gpuAPI->optimizeVertexShader(preprocessedVertexShader);

        auto preprocessedFragmentShader = fragmentShader;
        gpuAPI->preprocessFragmentShader(preprocessedFragmentShader);
        gpuAPI->optimizeFragmentShader(preprocessedFragmentShader);

        _colorProgram.binaryCache = gpuAPI->readProgramBinary(preprocessedVertexShader,
            preprocessedFragmentShader, setupOptions.pathToOpenGLShadersCache, _colorProgram.cacheFormat);

        if (!_colorProgram.binaryCache.isEmpty())
        {
            _colorProgram.id = gpuAPI->linkProgram(
                0, nullptr, _colorProgram.binaryCache, _colorProgram.cacheFormat, true, &variablesMap);
        }
        if (_colorProgram.binaryCache.isEmpty() || !_colorProgram.id.isValid())
        {
            LogPrintf(LogSeverityLevel::Info,
                "Starting shader compilation for AtlasMapRendererMap3DObjectsStage_OpenGL::Color");
            const auto vsId = gpuAPI->compileShader(GL_VERTEX_SHADER, qPrintable(preprocessedVertexShader));
            if (vsId == 0)
            {
                LogPrintf(LogSeverityLevel::Error, "Failed to compile Map3DObjects color vertex shader");
                return false;
            }

            const auto fsId = gpuAPI->compileShader(GL_FRAGMENT_SHADER, qPrintable(preprocessedFragmentShader));
            if (fsId == 0)
            {
                glDeleteShader(vsId);
                GL_CHECK_RESULT;

                LogPrintf(LogSeverityLevel::Error, "Failed to compile Map3DObjects color fragment shader");
                return false;
            }

            LogPrintf(LogSeverityLevel::Info,
                "Finished shader compilation for AtlasMapRendererMap3DObjectsStage_OpenGL::Color");
            const GLuint shaders[] = { vsId, fsId };
            _colorProgram.id = gpuAPI->linkProgram(
                2, shaders, _colorProgram.binaryCache, _colorProgram.cacheFormat, true, &variablesMap);
            if (_colorProgram.id.isValid() && !_colorProgram.binaryCache.isEmpty())
            {
                gpuAPI->writeProgramBinary(
                    preprocessedVertexShader,
                    preprocessedFragmentShader,
                    setupOptions.pathToOpenGLShadersCache,
                    _colorProgram.binaryCache,
                    _colorProgram.cacheFormat);
            }
        }
    }

    if (!_colorProgram.id.isValid())
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed to link Map3DObjects color shader program");
        return false;
    }

    const auto lookup = gpuAPI->obtainVariablesLookupContext(_colorProgram.id, variablesMap);
    bool ok = true;
    ok = ok && lookup->lookupLocation(_colorProgram.vs.in.location31, "in_vs_location31", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.in.heights, "in_vs_heights", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.in.normal, "in_vs_normal", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.in.color, "in_vs_color", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.in.sizes, "in_vs_sizes", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.mPerspectiveProjectionView, "param_vs_mPerspectiveProjectionView", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.mDirectSunlightProjection, "param_vs_mDirectSunlightProjection", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.resultScale, "param_vs_resultScale", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.target31, "param_vs_target31", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.zoomLevel, "param_vs_zoomLevel", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.metersPerUnit, "param_vs_metersPerUnit", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.vs.param.zScaleFactor, "param_vs_zScaleFactor", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.fs.param.alpha, "param_fs_alpha", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.fs.param.fade, "param_fs_fade", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.fs.param.cameraPosition, "param_fs_cameraPosition", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.fs.param.lightDirection, "param_fs_lightDirection", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.fs.param.shadowmap, "param_fs_shadowmap", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_colorProgram.fs.param.shadowmapTexelSize, "param_fs_shadowmapTexelSize", GlslVariableType::Uniform);

    if (!ok)
    {
        glDeleteProgram(_colorProgram.id);
        GL_CHECK_RESULT;

        _colorProgram.id.reset();

        LogPrintf(LogSeverityLevel::Error,
            "Failed to find variable in Map3DObjects color shader program");
        return false;
    }

    if (_colorVao.isValid())
    {
        gpuAPI->useVAO(_colorVao);
        
        glEnableVertexAttribArray(*_colorProgram.vs.in.location31);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_colorProgram.vs.in.heights);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_colorProgram.vs.in.sizes);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_colorProgram.vs.in.normal);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_colorProgram.vs.in.color);
        GL_CHECK_RESULT;
        
        gpuAPI->initializeVAO(_colorVao);
        gpuAPI->unuseVAO();
    }

    _init3DObjectsType = nextInit3DobjectsType;
    return true;
}

bool AtlasMapRendererMap3DObjectsStage_OpenGL::initializeDepthProgram()
{
    const auto nextInit3DobjectsType = static_cast<Init3DObjectsType>(static_cast<int>(_init3DObjectsType) + 1);
    _init3DObjectsType = Init3DObjectsType::Incomplete;

    const auto gpuAPI = getGPUAPI();
    
    QHash<QString, GPUAPI_OpenGL::GlslProgramVariable> variablesMap;
    _depthProgram.id = 0;

    if (!_depthProgram.binaryCache.isEmpty())
    {
        _depthProgram.id = gpuAPI->linkProgram(
            0, nullptr, _depthProgram.binaryCache, _depthProgram.cacheFormat, true, &variablesMap);
    }

    if (!_depthProgram.id.isValid())
    {
        auto vertexShader = vertexShaderBase;
        vertexShader.replace("%ColorInOutDeclaration%", "");
        vertexShader.replace("%ColorCalculation%", "");
        vertexShader.replace("%ShadowVertexDeclaration%", "");
        vertexShader.replace("%ShadowVertexCalculation%", "");

        const QString fragmentShader = R"(
            void main()
            {
            }
        )";

        auto preprocessedVertexShader = vertexShader;
        gpuAPI->preprocessVertexShader(preprocessedVertexShader);
        gpuAPI->optimizeVertexShader(preprocessedVertexShader);

        auto preprocessedFragmentShader = fragmentShader;
        gpuAPI->preprocessFragmentShader(preprocessedFragmentShader);
        gpuAPI->optimizeFragmentShader(preprocessedFragmentShader);

        _depthProgram.binaryCache = gpuAPI->readProgramBinary(preprocessedVertexShader,
            preprocessedFragmentShader, setupOptions.pathToOpenGLShadersCache, _depthProgram.cacheFormat);

        if (!_depthProgram.binaryCache.isEmpty())
        {
            _depthProgram.id = gpuAPI->linkProgram(
                0, nullptr, _depthProgram.binaryCache, _depthProgram.cacheFormat, true, &variablesMap);
        }
        if (_depthProgram.binaryCache.isEmpty() || !_depthProgram.id.isValid())
        {
            LogPrintf(LogSeverityLevel::Info,
                "Starting shader compilation for AtlasMapRendererMap3DObjectsStage_OpenGL::Depth");
            const auto vsId = gpuAPI->compileShader(GL_VERTEX_SHADER, qPrintable(preprocessedVertexShader));
            if (vsId == 0)
            {
                LogPrintf(LogSeverityLevel::Error, "Failed to compile Map3DObjects depth vertex shader");
                return false;
            }

            const auto fsId = gpuAPI->compileShader(GL_FRAGMENT_SHADER, qPrintable(preprocessedFragmentShader));
            if (fsId == 0)
            {
                glDeleteShader(vsId);
                GL_CHECK_RESULT;

                LogPrintf(LogSeverityLevel::Error, "Failed to compile Map3DObjects depth fragment shader");
                return false;
            }

            LogPrintf(LogSeverityLevel::Info,
                "Finished shader compilation for AtlasMapRendererMap3DObjectsStage_OpenGL::Depth");
            const GLuint shaders[] = { vsId, fsId };
            _depthProgram.id = gpuAPI->linkProgram(
                2, shaders, _depthProgram.binaryCache, _depthProgram.cacheFormat, true, &variablesMap);
            if (_depthProgram.id.isValid() && !_depthProgram.binaryCache.isEmpty())
            {
                gpuAPI->writeProgramBinary(
                    preprocessedVertexShader,
                    preprocessedFragmentShader,
                    setupOptions.pathToOpenGLShadersCache,
                    _depthProgram.binaryCache,
                    _depthProgram.cacheFormat);
            }
        }
    }

    if (!_depthProgram.id.isValid())
    {
        LogPrintf(LogSeverityLevel::Error,
            "Failed to link Map3DObjects depth shader program");
        return false;
    }

    const auto lookup = gpuAPI->obtainVariablesLookupContext(_depthProgram.id, variablesMap);
    bool ok = true;
    ok = ok && lookup->lookupLocation(_depthProgram.vs.in.location31, "in_vs_location31", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.in.heights, "in_vs_heights", GlslVariableType::In);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.param.mPerspectiveProjectionView, "param_vs_mPerspectiveProjectionView", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.param.resultScale, "param_vs_resultScale", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.param.target31, "param_vs_target31", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.param.zoomLevel, "param_vs_zoomLevel", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.param.metersPerUnit, "param_vs_metersPerUnit", GlslVariableType::Uniform);
    ok = ok && lookup->lookupLocation(_depthProgram.vs.param.zScaleFactor, "param_vs_zScaleFactor", GlslVariableType::Uniform);

    if (!ok)
    {
        glDeleteProgram(_depthProgram.id);
        GL_CHECK_RESULT;

        _depthProgram.id.reset();

        LogPrintf(LogSeverityLevel::Error,
            "Failed to find variable in Map3DObjects depth shader program");
        return false;
    }

    if (_depthVao.isValid())
    {
        gpuAPI->useVAO(_depthVao);
        
        glEnableVertexAttribArray(*_depthProgram.vs.in.location31);
        GL_CHECK_RESULT;
        glEnableVertexAttribArray(*_depthProgram.vs.in.heights);
        GL_CHECK_RESULT;

        gpuAPI->initializeVAO(_depthVao);
        gpuAPI->unuseVAO();
    }

    _init3DObjectsType = nextInit3DobjectsType;
    return true;
}

bool AtlasMapRendererMap3DObjectsStage_OpenGL::initialize()
{
    const auto gpuAPI = getGPUAPI();

    GL_CHECK_PRESENT(glBindBuffer);
    GL_CHECK_PRESENT(glEnableVertexAttribArray);
    GL_CHECK_PRESENT(glVertexAttribPointer);
    GL_CHECK_PRESENT(glVertexAttribIPointer);
    GL_CHECK_PRESENT(glUseProgram);
    GL_CHECK_PRESENT(glUniformMatrix4fv);
    GL_CHECK_PRESENT(glUniform4f);
    GL_CHECK_PRESENT(glUniform2i);
    GL_CHECK_PRESENT(glUniform1f);
    GL_CHECK_PRESENT(glUniform2f);
    GL_CHECK_PRESENT(glUniform1i);
    GL_CHECK_PRESENT(glDrawElements);
    GL_CHECK_PRESENT(glEnable);
    GL_CHECK_PRESENT(glDisable);
    GL_CHECK_PRESENT(glBlendFunc);
    GL_CHECK_PRESENT(glActiveTexture);
    GL_CHECK_PRESENT(glBindTexture);

    _vao = gpuAPI->allocateUninitializedVAO();
    
    _colorVao = gpuAPI->allocateUninitializedVAO();

    _depthVao = gpuAPI->allocateUninitializedVAO();

    _init3DObjectsType = Init3DObjectsType::Objects3DDepth;

    return true;
}

void AtlasMapRendererMap3DObjectsStage_OpenGL::occupySpace(TileId tileIdN, int zoomLevel, int minZoomLevel,
    QMap<int, QSet<TileId>>& presentTiles, QMap<int, QSet<TileId>>& occupiedSpace) const
{
    if (zoomLevel < minZoomLevel)
        return;
    presentTiles[zoomLevel].insert(tileIdN);
    int zoomShift = zoomLevel - minZoomLevel;
    for (int zoom = minZoomLevel; zoom <= zoomLevel; zoom++)
    {
        occupiedSpace[zoom].insert(TileId::fromXY(tileIdN.x >> zoomShift, tileIdN.y >> zoomShift));
        zoomShift--;
    }
}

bool AtlasMapRendererMap3DObjectsStage_OpenGL::spaceAlreadyOccupied(TileId tileIdN, int zoomLevel,
    QMap<int, QSet<TileId>>& presentTiles, QMap<int, QSet<TileId>>& occupiedSpace, bool* exact /* = nullptr */) const
{
    if (presentTiles.isEmpty())
        return false;
    const auto startZoom = presentTiles.firstKey();
    int zoomShift = 0;
    for (int zoom = zoomLevel; zoom >= startZoom; zoom--)
    {
        if (presentTiles.contains(zoom)
            && presentTiles[zoom].contains(TileId::fromXY(tileIdN.x >> zoomShift, tileIdN.y >> zoomShift)))
        {
            if (exact && zoom == zoomLevel)
                *exact = true;
            return true;
        }
        zoomShift++;
    }
    if (occupiedSpace.isEmpty())
        return false;
    const auto endZoom = occupiedSpace.lastKey();
    for (int zoom = std::max(zoomLevel, occupiedSpace.firstKey()); zoom <= endZoom; zoom++)
    {
        if (occupiedSpace[zoom].contains(tileIdN))
            return true;
    }

    return false;
}

void AtlasMapRendererMap3DObjectsStage_OpenGL::getResourcesInGPU(
    const std::shared_ptr<const IMapRendererResourcesCollection>& resourcesCollection,
    const int viewableDetalizationLevel,
    const int64_t appearTime)
{
    const auto& internalState = getInternalState();

    auto minZoomLevel = static_cast<int>(currentState.map3DObjectsProvider->getMinZoom());
    auto maxMissingDataZoomShift = currentState.map3DObjectsProvider->getMaxMissingDataZoomShift();
    auto maxMissingDataUnderZoomShift = currentState.map3DObjectsProvider->getMaxMissingDataUnderZoomShift();

    QMap<int, QSet<TileId>> presentTiles, occupiedSpace;

    bool isLessDetailedLevel = false;
    auto tilesBegin = internalState.visibleTiles.cbegin();
    for (auto itTiles = internalState.visibleTiles.cend(); itTiles != tilesBegin; itTiles--)
    {
        if (isLessDetailedLevel && viewableDetalizationLevel < 2)
            break;
        const auto& tilesEntry = itTiles - 1;
        const auto zoomLevel = tilesEntry.key();
        const auto& tiles = tilesEntry.value();
        const auto& citVisibleTilesSet = internalState.visibleTilesSet.constFind(zoomLevel);
        if (citVisibleTilesSet == internalState.visibleTilesSet.cend())
            break;

        // Try to obtain more detailed resource (of higher zoom level) if needed and possible
        int detZoom = internalState.zoomLevelOffset == 0 ? zoomLevel : std::min(static_cast<int>(MaxZoomLevel),
            zoomLevel + std::min(internalState.zoomLevelOffset, maxMissingDataUnderZoomShift));
        int risenZoom = isLessDetailedLevel || internalState.zoomLevelOffset != 0
            || internalState.extraDetailedTiles.empty() ? detZoom
            : std::min(static_cast<int>(MaxZoomLevel), zoomLevel + std::min(1, maxMissingDataUnderZoomShift));
        for (const auto& tileId : constOf(tiles))
        {
            const auto tileIdN = Utilities::normalizeTileId(tileId, zoomLevel);

            // Don't render invisible tiles
            if (!citVisibleTilesSet.value().contains(tileIdN))
                continue;

            int neededZoom = risenZoom;
            if (neededZoom != detZoom && !internalState.extraDetailedTiles.contains(tileIdN))
                neededZoom = detZoom;
            bool haveMatch = false;
            while (neededZoom > zoomLevel && neededZoom >= minZoomLevel)
            {
                const int absZoomShift = neededZoom - zoomLevel;
                const auto underscaledTileIdsN = Utilities::getTileIdsUnderscaledByZoomShift(
                    tileIdN,
                    absZoomShift);
                const auto subtilesCount = underscaledTileIdsN.size();

                int count = 0;
                bool allPresent = true;
                auto pUnderscaledTileIdN = underscaledTileIdsN.constData();
                for (auto tileIdx = 0; tileIdx < subtilesCount; tileIdx++)
                {
                    const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                    if (spaceAlreadyOccupied(underscaledTileId, neededZoom, presentTiles, occupiedSpace))
                    {
                        allPresent = false;
                        break;
                    }
                    auto meshInGPU = captureResourceInGPU(
                        resourcesCollection,
                        underscaledTileId,
                        static_cast<ZoomLevel>(neededZoom));
                    if (meshInGPU)
                    {
                        if (meshInGPU->isDenseObject && meshInGPU->creationTime > appearTime)
                        {
                            bool exact = false;
                            if (spaceAlreadyOccupied(underscaledTileId, neededZoom, *oldTiles, *oldSpace, &exact)
                                && !exact)
                                meshInGPU->creationTime = appearTime;
                        }
                        occupySpace(underscaledTileId, neededZoom, minZoomLevel, *actualTiles, *actualSpace);
                        resourcesInGPU.append(qMove(meshInGPU));
                        count++;
                    }
                    else
                    {
                        allPresent = false;
                        break;
                    }
                }
                if (allPresent)
                {
                    pUnderscaledTileIdN = underscaledTileIdsN.constData();
                    for (auto tileIdx = 0; tileIdx < subtilesCount; tileIdx++)
                    {
                        const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                        occupySpace(underscaledTileId, neededZoom, minZoomLevel, presentTiles, occupiedSpace);
                    }
                    haveMatch = true;
                    break;
                }
                else
                {
                    for (; count > 0; count--)
                    {
                        resourcesInGPU.removeLast();
                    }
                }
                neededZoom--;
            }

            if (!haveMatch && zoomLevel >= minZoomLevel
                && !spaceAlreadyOccupied(tileIdN, zoomLevel, presentTiles, occupiedSpace))
            {
                // Try to obtain exact match resource
                auto meshInGPU = captureResourceInGPU(
                    resourcesCollection,
                    tileIdN,
                    zoomLevel);
                if (meshInGPU)
                {
                    occupySpace(tileIdN, zoomLevel, minZoomLevel, presentTiles, occupiedSpace);
                    if (meshInGPU->isDenseObject && meshInGPU->creationTime > appearTime)
                    {
                        bool exact = false;
                        if (spaceAlreadyOccupied(
                            tileIdN, zoomLevel, *oldTiles, *oldSpace, &exact) && !exact)
                            meshInGPU->creationTime = appearTime;
                    }
                    occupySpace(tileIdN, zoomLevel, minZoomLevel, *actualTiles, *actualSpace);
                    resourcesInGPU.append(qMove(meshInGPU));
                    haveMatch = true;
                }
            }
            if (!haveMatch)
            {
                // Exact match was not found, so now try to look for overscaled/underscaled resources,
                // giving preference to underscaled resources
                for (int absZoomShift = 1; absZoomShift <= maxMissingDataZoomShift; absZoomShift++)
                {
                    // Look for underscaled first. Only full match is accepted
                    const auto underscaledZoom = static_cast<int>(zoomLevel) + absZoomShift;
                    if (underscaledZoom <= static_cast<int>(MaxZoomLevel) && zoomLevel >= minZoomLevel)
                    {
                        const auto underscaledTileIdsN = Utilities::getTileIdsUnderscaledByZoomShift(
                            tileIdN,
                            absZoomShift);
                        const auto subtilesCount = underscaledTileIdsN.size();

                        bool atLeastOnePresent = false;
                        auto pUnderscaledTileIdN = underscaledTileIdsN.constData();
                        for (auto tileIdx = 0; tileIdx < subtilesCount; tileIdx++)
                        {
                            const auto& underscaledTileId = *(pUnderscaledTileIdN++);
                            if (spaceAlreadyOccupied(underscaledTileId, underscaledZoom, presentTiles, occupiedSpace))
                                continue;
                            auto meshInGPU = captureResourceInGPU(
                                resourcesCollection,
                                underscaledTileId,
                                static_cast<ZoomLevel>(underscaledZoom));
                            if (meshInGPU)
                            {
                                occupySpace(
                                    underscaledTileId, underscaledZoom, minZoomLevel, presentTiles, occupiedSpace);
                                if (meshInGPU->isDenseObject && meshInGPU->creationTime > appearTime)
                                {
                                    bool exact = false;
                                    if (spaceAlreadyOccupied(
                                        underscaledTileId, underscaledZoom, *oldTiles, *oldSpace, &exact) && !exact)
                                        meshInGPU->creationTime = appearTime;
                                }
                                occupySpace(
                                    underscaledTileId, underscaledZoom, minZoomLevel, *actualTiles, *actualSpace);
                                resourcesInGPU.append(qMove(meshInGPU));
                                atLeastOnePresent = true;
                            }
                        }

                        if (atLeastOnePresent)
                            break;
                    }

                    // If underscaled was not found, look for overscaled (surely, if such zoom level exists at all)
                    const auto overscaleZoom = static_cast<int>(zoomLevel) - absZoomShift;
                    if (overscaleZoom >= minZoomLevel)
                    {
                        PointF texCoordsOffset;
                        PointF texCoordsScale;
                        const auto overscaledTileIdN = Utilities::getTileIdOverscaledByZoomShift(
                            tileIdN,
                            absZoomShift,
                            &texCoordsOffset,
                            &texCoordsScale);
                        if (spaceAlreadyOccupied(overscaledTileIdN, overscaleZoom, presentTiles, occupiedSpace))
                            continue;
                        auto meshInGPU = captureResourceInGPU(
                            resourcesCollection,
                            overscaledTileIdN,
                            static_cast<ZoomLevel>(overscaleZoom));
                        if (meshInGPU)
                        {
                            occupySpace(overscaledTileIdN, overscaleZoom, minZoomLevel, presentTiles, occupiedSpace);
                            if (meshInGPU->isDenseObject && meshInGPU->creationTime > appearTime)
                            {
                                bool exact = false;
                                if (spaceAlreadyOccupied(
                                    overscaledTileIdN, overscaleZoom, *oldTiles, *oldSpace, &exact) && !exact)
                                    meshInGPU->creationTime = appearTime;
                            }
                            occupySpace(overscaledTileIdN, overscaleZoom, minZoomLevel, *actualTiles, *actualSpace);
                            resourcesInGPU.append(qMove(meshInGPU));
                            break;
                        }
                    }
                }
            }
        }
        isLessDetailedLevel = true;
    }
}

void AtlasMapRendererMap3DObjectsStage_OpenGL::renderDepth(bool primaryOnly, bool forShadowmap)
{
    const auto gpuAPI = getGPUAPI();
    const auto& internalState = getInternalState();

    glUseProgram(_depthProgram.id);
    GL_CHECK_RESULT;
    glUniformMatrix4fv(*_depthProgram.vs.param.mPerspectiveProjectionView, 1, GL_FALSE, glm::value_ptr(
        forShadowmap ? internalState.mDirectSunlightProjection : internalState.mPerspectiveProjectionView));
    GL_CHECK_RESULT;
    glUniform4f(*_depthProgram.vs.param.resultScale, 1.0f, currentState.flip ? -1.0f : 1.0f, 1.0f, 1.0f);
    GL_CHECK_RESULT;
    glUniform2i(*_depthProgram.vs.param.target31, currentState.target31.x, currentState.target31.y);
    GL_CHECK_RESULT;
    glUniform1i(*_depthProgram.vs.param.zoomLevel, (int)currentState.zoomLevel);
    GL_CHECK_RESULT;
    glUniform1f(*_depthProgram.vs.param.metersPerUnit, static_cast<float>(internalState.metersPerUnit));
    GL_CHECK_RESULT;
    glUniform1f(*_depthProgram.vs.param.zScaleFactor, currentState.elevationConfiguration.zScaleFactor);
    GL_CHECK_RESULT;

    gpuAPI->useVAO(_depthVao);

    for (const auto& resource : resourcesInGPU)
    {
        if (resource->indexBuffer && resource->indexBuffer->itemsCount > 0)
        {
            int startIndex = 0;
            int indexCount = resource->indexBuffer->itemsCount;
            if (resource->partSizes->size() > 0)
            {
                if (primaryOnly)
                {
                    startIndex = resource->partSizes->front().second;
                    indexCount -= startIndex;
                }
                else
                    indexCount = resource->partSizes->front().second;
            }
            else if (primaryOnly)
                continue;

            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(reinterpret_cast<uintptr_t>(
                resource->vertexBuffer->refInGPU)));
            GL_CHECK_RESULT;
            auto asd = reinterpret_cast<uintptr_t>(resource->indexBuffer->refInGPU);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(reinterpret_cast<uintptr_t>(
                resource->indexBuffer->refInGPU)));
            GL_CHECK_RESULT;

            glVertexAttribIPointer(*_depthProgram.vs.in.location31, 2, GL_INT,
                sizeof(BuildingVertex), reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, location31)));
            GL_CHECK_RESULT;
            glVertexAttribPointer(*_depthProgram.vs.in.heights, 2, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, heights)));
            GL_CHECK_RESULT;

            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indexCount),
                GL_UNSIGNED_SHORT, (void*) (startIndex * sizeof(uint16_t)));
            GL_CHECK_RESULT;
        }
    }
    gpuAPI->unuseVAO();
}

void AtlasMapRendererMap3DObjectsStage_OpenGL::configureShadowmap(
    const Model3DProgram& program, ShadowMode shadowMode)
{
    const auto gpuAPI = getGPUAPI();
    const auto texture = gpuAPI->getShadowmapDepthTexture();
    const auto resolution = gpuAPI->getShadowmapResolution();
    const bool enabled = shadowMode == ShadowMode::Use
        && currentState.castSunShadows && texture != 0 && resolution > 0;
    const auto projection = enabled ? getInternalState().mDirectSunlightProjection : glm::mat4(1.0f);

    glUniformMatrix4fv(program.vs.param.mDirectSunlightProjection, 1, GL_FALSE, glm::value_ptr(projection));
    GL_CHECK_RESULT;
    glUniform1i(program.fs.param.shadowmap, 0);
    GL_CHECK_RESULT;
    glUniform1f(program.fs.param.shadowmapTexelSize, enabled ? 1.0f / resolution : 1.0f);
    GL_CHECK_RESULT;

    glActiveTexture(GL_TEXTURE0);
    GL_CHECK_RESULT;
    glBindTexture(GL_TEXTURE_2D, enabled ? texture : 0);
    GL_CHECK_RESULT;
    if (enabled)
    {
        gpuAPI->setTextureBlockSampler(GL_TEXTURE0, GPUAPI_OpenGL::SamplerType::DepthBuffer);
        gpuAPI->applyTextureBlockToTexture(GL_TEXTURE_2D, GL_TEXTURE0);
    }
}

void AtlasMapRendererMap3DObjectsStage_OpenGL::renderSimple(bool primaryOnly, ShadowMode shadowMode)
{
    const auto gpuAPI = getGPUAPI();
    const auto& internalState = getInternalState();

    float buildingAlpha = renderer->get3DBuildingsAlpha();

    const auto zenith = glm::radians(currentState.sunAngle);
    const auto azimuth = glm::radians(currentState.sunAzimuth);
    const auto cosZenith = qCos(zenith);

    glUseProgram(_program.id);
    GL_CHECK_RESULT;
    glUniformMatrix4fv(*_program.vs.param.mPerspectiveProjectionView, 1, GL_FALSE,
        glm::value_ptr(internalState.mPerspectiveProjectionView));
    GL_CHECK_RESULT;
    glUniform4f(*_program.vs.param.resultScale, 1.0f, currentState.flip ? -1.0f : 1.0f, 1.0f, 1.0f);
    GL_CHECK_RESULT;
    glUniform2i(*_program.vs.param.target31, currentState.target31.x, currentState.target31.y);
    GL_CHECK_RESULT;
    glUniform1i(*_program.vs.param.zoomLevel, (int)currentState.zoomLevel);
    GL_CHECK_RESULT;
    glUniform1f(*_program.vs.param.metersPerUnit, static_cast<float>(internalState.metersPerUnit));
    GL_CHECK_RESULT;
    glUniform1f(*_program.vs.param.zScaleFactor, currentState.elevationConfiguration.zScaleFactor);
    GL_CHECK_RESULT;
    glUniform1f(*_program.fs.param.alpha, buildingAlpha);
    GL_CHECK_RESULT;
    glUniform3f(*_program.fs.param.lightDirection,
        -qSin(azimuth) * cosZenith,
        -qSin(zenith),
        qCos(azimuth) * cosZenith);
    GL_CHECK_RESULT;

    configureShadowmap(_program, shadowMode);

    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    GL_CHECK_RESULT;

    gpuAPI->useVAO(_vao);

    for (const auto& resource : resourcesInGPU)
    {
        if (resource->indexBuffer && resource->indexBuffer->itemsCount > 0)
        {
            int startIndex = 0;
            int indexCount = resource->indexBuffer->itemsCount;
            if (resource->partSizes->size() > 0)
            {
                if (primaryOnly)
                {
                    startIndex = resource->partSizes->front().second;
                    indexCount -= startIndex;
                }
                else
                    indexCount = resource->partSizes->front().second;
            }
            else if (primaryOnly)
                continue;

            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(reinterpret_cast<uintptr_t>(
                resource->vertexBuffer->refInGPU)));
            GL_CHECK_RESULT;
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(reinterpret_cast<uintptr_t>(
                resource->indexBuffer->refInGPU)));
            GL_CHECK_RESULT;

            glVertexAttribIPointer(*_program.vs.in.location31, 2, GL_INT, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, location31)));
            GL_CHECK_RESULT;
            glVertexAttribPointer(*_program.vs.in.heights, 2, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, heights)));
            GL_CHECK_RESULT;

            glVertexAttribPointer(*_program.vs.in.normal, 3, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, normal)));
            GL_CHECK_RESULT;
            glVertexAttribPointer(*_program.vs.in.color, 4, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, color)));
            GL_CHECK_RESULT;

            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indexCount),
                GL_UNSIGNED_SHORT, (void*) (startIndex * sizeof(uint16_t)));
            GL_CHECK_RESULT;
        }
    }
    gpuAPI->unuseVAO();
}

void AtlasMapRendererMap3DObjectsStage_OpenGL::renderColor(
    bool primaryOnly, int64_t revealTime, ShadowMode shadowMode)
{
    const auto gpuAPI = getGPUAPI();
    const auto& internalState = getInternalState();

    float buildingAlpha = renderer->get3DBuildingsAlpha();

    const auto zenith = glm::radians(currentState.sunAngle);
    const auto azimuth = glm::radians(currentState.sunAzimuth);
    const auto cosZenith = qCos(zenith);

    glUseProgram(_colorProgram.id);
    GL_CHECK_RESULT;
    glUniformMatrix4fv(*_colorProgram.vs.param.mPerspectiveProjectionView, 1, GL_FALSE,
        glm::value_ptr(internalState.mPerspectiveProjectionView));
    GL_CHECK_RESULT;
    glUniform4f(*_colorProgram.vs.param.resultScale, 1.0f, currentState.flip ? -1.0f : 1.0f, 1.0f, 1.0f);
    GL_CHECK_RESULT;
    glUniform2i(*_colorProgram.vs.param.target31, currentState.target31.x, currentState.target31.y);
    GL_CHECK_RESULT;
    glUniform1i(*_colorProgram.vs.param.zoomLevel, (int)currentState.zoomLevel);
    GL_CHECK_RESULT;
    glUniform1f(*_colorProgram.vs.param.metersPerUnit, static_cast<float>(internalState.metersPerUnit));
    GL_CHECK_RESULT;
    glUniform1f(*_colorProgram.vs.param.zScaleFactor, currentState.elevationConfiguration.zScaleFactor);
    GL_CHECK_RESULT;
    glUniform1f(*_colorProgram.fs.param.alpha, buildingAlpha);
    GL_CHECK_RESULT;
    glUniform3f(*_colorProgram.fs.param.cameraPosition,
        internalState.worldCameraPosition.x,
        internalState.worldCameraPosition.y,
        internalState.worldCameraPosition.z);
    GL_CHECK_RESULT;
    glUniform3f(*_colorProgram.fs.param.lightDirection,
        -qSin(azimuth) * cosZenith,
        -qSin(zenith),
        qCos(azimuth) * cosZenith);
    GL_CHECK_RESULT;

    configureShadowmap(_colorProgram, shadowMode);

    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    GL_CHECK_RESULT;

    gpuAPI->useVAO(_colorVao);

    const float opacity = _tiltRevealProgressMs > 0
        ? static_cast<float>(_tiltFadeProgressMs) / _tiltRevealProgressMs : 0.0f;

    for (const auto& resource : resourcesInGPU)
    {
        if (resource->indexBuffer && resource->indexBuffer->itemsCount > 0)
        {
            int startIndex = 0;
            int indexCount = resource->indexBuffer->itemsCount;
            if (resource->partSizes->size() > 0)
            {
                if (primaryOnly)
                {
                    startIndex = resource->partSizes->front().second;
                    indexCount -= startIndex;
                }
                else
                    indexCount = resource->partSizes->front().second;
            }
            else if (primaryOnly)
                continue;

            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(reinterpret_cast<uintptr_t>(
                resource->vertexBuffer->refInGPU)));
            GL_CHECK_RESULT;
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(reinterpret_cast<uintptr_t>(
                resource->indexBuffer->refInGPU)));
            GL_CHECK_RESULT;

            glVertexAttribIPointer(*_colorProgram.vs.in.location31, 2, GL_INT, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, location31)));
            GL_CHECK_RESULT;
            glVertexAttribPointer(*_colorProgram.vs.in.heights, 2, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, heights)));
            GL_CHECK_RESULT;

            glVertexAttribPointer(*_colorProgram.vs.in.normal, 3, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, normal)));
            GL_CHECK_RESULT;
            glVertexAttribPointer(*_colorProgram.vs.in.color, 4, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, color)));
            GL_CHECK_RESULT;
            glVertexAttribPointer(*_colorProgram.vs.in.sizes, 4, GL_FLOAT, GL_FALSE, sizeof(BuildingVertex),
                reinterpret_cast<const GLvoid*>(offsetof(BuildingVertex, sizes)));
            GL_CHECK_RESULT;

            auto fadeHeight = 10000.0;
            const auto progressMs =
                qMax(qMin(_tiltRevealProgressMs, revealTime - resource->creationTime), static_cast<int64_t>(0));
            if (resource->isDenseObject && progressMs < BUILDINGS_FADE_ANIMATION_PERIOD)
                fadeHeight = qMin(fadeHeight, std::expm1(10.0 * progressMs / BUILDINGS_FADE_ANIMATION_PERIOD));
            glUniform2f(*_colorProgram.fs.param.fade,
                static_cast<float>(fadeHeight),
                resource->isDenseObject ? opacity : 1.0f);
            GL_CHECK_RESULT;

            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indexCount),
                GL_UNSIGNED_SHORT, (void*) (startIndex * sizeof(uint16_t)));
            GL_CHECK_RESULT;
        }
    }
    gpuAPI->unuseVAO();
}

MapRendererStage::StageResult AtlasMapRendererMap3DObjectsStage_OpenGL::render(
    IMapRenderer_Metrics::Metric_renderFrame* const metric, ShadowMode shadowMode /* = ShadowMode::None */)
{
    bool ok = true;
    const bool forShadowmap = shadowMode == ShadowMode::Build;

    // The color pass reuses the time sampled for this frame's shadow pass.
    if (shadowMode != ShadowMode::Use)
    {
        const int64_t frameTime = QDateTime::currentMSecsSinceEpoch();
        // Finish the time step in the old direction before reacting to a threshold crossing.
        if (_frameTime != 0)
        {
            const auto elapsed = qBound<int64_t>(0, frameTime - _frameTime, BUILDINGS_FADE_ANIMATION_PERIOD);
            _tiltFadeProgressMs = qBound<int64_t>(0, _tiltFadeProgressMs + (_showBuildings ? elapsed : -elapsed),
                BUILDINGS_FADE_ANIMATION_PERIOD);
        }

        if (currentState.elevationAngle < BUILDINGS_APPEAR_ELEVATION_ANGLE)
            _showBuildings = true;
        else if (currentState.elevationAngle > BUILDINGS_DISAPPEAR_ELEVATION_ANGLE)
            _showBuildings = false;

        if (_frameTime == 0)
            _tiltFadeProgressMs = _showBuildings ? BUILDINGS_FADE_ANIMATION_PERIOD : 0;
        // Keep the reached reveal height through reversals. Start a fresh reveal after the building disappears.
        _tiltRevealProgressMs = _tiltFadeProgressMs == 0 ? 0 : qMax(_tiltRevealProgressMs, _tiltFadeProgressMs);
        _frameTime = frameTime;
    }

    if (_init3DObjectsType != Init3DObjectsType::Complete)
    {
        const auto init3DObjectsType = _init3DObjectsType;
        ok = ok && (init3DObjectsType != Init3DObjectsType::Objects3DDepth || initializeDepthProgram());
        ok = ok && (init3DObjectsType != Init3DObjectsType::Objects3DSimple || initializeSimpleProgram());
        ok = ok && (init3DObjectsType != Init3DObjectsType::Objects3DColor || initializeColorProgram());

        if (!ok || _init3DObjectsType == Init3DObjectsType::Incomplete)
            return StageResult::Fail;

        return StageResult::Wait;
    }

    if (!forShadowmap && !_showBuildings && _tiltFadeProgressMs == 0)
    {
        resourcesInGPU.clear();
        oldTiles->clear();
        oldSpace->clear();
        return StageResult::Success;
    }

    const auto resourcesCollection = getResources().getCollectionSnapshot(MapRendererResourceType::Map3DObjects,
        std::static_pointer_cast<IMapDataProvider>(currentState.map3DObjectsProvider));

    if (!resourcesCollection)
        return StageResult::Success;

    const float buildingsAlpha = renderer->get3DBuildingsAlpha();
    const int viewableDetalizationLevel = renderer->get3DBuildingsDetalization();
    // Freeze tile reveals during fade-out, including when a tile is replaced at a different zoom.
    const auto fadeOutMs = _tiltRevealProgressMs - _tiltFadeProgressMs;
    const auto revealTime = _frameTime - fadeOutMs;
    const auto appearTime = revealTime - BUILDINGS_FADE_ANIMATION_PERIOD;

    resourcesInGPU.clear();

    actualTiles->clear();
    actualSpace->clear();
    getResourcesInGPU(resourcesCollection, viewableDetalizationLevel, appearTime);

    if (actualTiles == &_firstTiles)
    {
        actualTiles = &_secondTiles;
        actualSpace = &_secondSpace;
        oldTiles = &_firstTiles;
        oldSpace = &_firstSpace;
    }
    else
    {
        actualTiles = &_firstTiles;
        actualSpace = &_firstSpace;
        oldTiles = &_secondTiles;
        oldSpace = &_secondSpace;
    }

    bool highDetalizationLevel = false;
    // The shadow map always uses the full geometry, including buildings hidden by tilt.
    if (!forShadowmap)
    {
        const bool tiltFading = _tiltFadeProgressMs != (_showBuildings ? BUILDINGS_FADE_ANIMATION_PERIOD : 0);
        for (const auto& resource : constOf(resourcesInGPU))
        {
            if (!resource->isDenseObject)
                continue;
            highDetalizationLevel = true;
            if ((tiltFading || resource->creationTime > appearTime)
                && resource->indexBuffer && resource->indexBuffer->itemsCount > 0)
            {
                invalidateFrame();
                break;
            }
        }

        // Simple buildings switch at the threshold, even while detailed tiles are still fading.
        if (!_showBuildings || _tiltFadeProgressMs == 0 || fadeOutMs > 0)
        {
            auto visibleEnd = resourcesInGPU.begin();
            for (const auto& mesh : constOf(resourcesInGPU))
            {
                const bool visible = mesh->isDenseObject
                    ? _tiltFadeProgressMs != 0 && mesh->creationTime < revealTime : _showBuildings;
                if (visible)
                    *visibleEnd++ = mesh;
            }
            resourcesInGPU.erase(visibleEnd, resourcesInGPU.end());
        }
    }

    if (resourcesInGPU.isEmpty())
        return StageResult::Success;

    const bool fadingOpacity = highDetalizationLevel && fadeOutMs > 0;
    const bool needsDepthPrepass = forShadowmap || (buildingsAlpha > 0.0f && (buildingsAlpha < 1.0f || fadingOpacity));

    // Only draw where the stencil value is NOT 1 to make certain important symbols could be clearly seen through
    if (!forShadowmap)
        glStencilFunc(GL_NOTEQUAL, 1, 0xFF);

    glDepthFunc(GL_LEQUAL);
    GL_CHECK_RESULT;
    glDepthMask(GL_TRUE);
    GL_CHECK_RESULT;
    glEnable(GL_CULL_FACE);
    GL_CHECK_RESULT;
    glCullFace(currentState.flip ? GL_BACK : GL_FRONT);
    GL_CHECK_RESULT;

    if (needsDepthPrepass)
    {
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        GL_CHECK_RESULT;

        glDisable(GL_BLEND);
        GL_CHECK_RESULT;

        renderDepth(true, forShadowmap);

        glEnable(GL_BLEND);
        GL_CHECK_RESULT;

        glDepthMask(GL_FALSE);
        GL_CHECK_RESULT;
    }

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GL_CHECK_RESULT;

    if (!forShadowmap && highDetalizationLevel)
        renderColor(true, revealTime, shadowMode);
    else if (!forShadowmap)
        renderSimple(true, shadowMode);

    if (needsDepthPrepass)
    {
        glDepthMask(GL_TRUE);
        GL_CHECK_RESULT;
    }

    if (needsDepthPrepass)
    {
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        GL_CHECK_RESULT;

        glDisable(GL_BLEND);
        GL_CHECK_RESULT;

        renderDepth(false, forShadowmap);

        glEnable(GL_BLEND);
        GL_CHECK_RESULT;

        glDepthMask(GL_FALSE);
        GL_CHECK_RESULT;
    }

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GL_CHECK_RESULT;

    if (!forShadowmap && highDetalizationLevel)
        renderColor(false, revealTime, shadowMode);
    else if (!forShadowmap)
        renderSimple(false, shadowMode);

    if (needsDepthPrepass)
    {
        glDepthMask(GL_TRUE);
        GL_CHECK_RESULT;
    }

    glDisable(GL_CULL_FACE);
    GL_CHECK_RESULT;

    if (!forShadowmap)
    {
        glActiveTexture(GL_TEXTURE0);
        GL_CHECK_RESULT;
        glBindTexture(GL_TEXTURE_2D, 0);
        GL_CHECK_RESULT;
    }

    // Disable testing stencil buffer
    if (!forShadowmap)
        glStencilFunc(GL_ALWAYS, 0, 0xFF);

    return StageResult::Success;
}

bool AtlasMapRendererMap3DObjectsStage_OpenGL::release(bool gpuContextLost)
{
    const auto gpuAPI = getGPUAPI();

    if (_vao.isValid())
    {
        gpuAPI->releaseVAO(_vao, gpuContextLost);
        _vao.reset();
    }

    if (_colorVao.isValid())
    {
        gpuAPI->releaseVAO(_colorVao, gpuContextLost);
        _colorVao.reset();
    }

    if (_depthVao.isValid())
    {
        gpuAPI->releaseVAO(_depthVao, gpuContextLost);
        _depthVao.reset();
    }

    if (_program.id)
    {
        if (!gpuContextLost)
        {
            glDeleteProgram(_program.id);
            GL_CHECK_RESULT;
        }
        _program.id = 0;
    }

    if (_colorProgram.id)
    {
        if (!gpuContextLost)
        {
            glDeleteProgram(_colorProgram.id);
            GL_CHECK_RESULT;
        }
        _colorProgram.id = 0;
    }

    if (_depthProgram.id)
    {
        if (!gpuContextLost)
        {
            glDeleteProgram(_depthProgram.id);
            GL_CHECK_RESULT;
        }
        _depthProgram.id = 0;
    }
    
    return true;
}

std::shared_ptr<const GPUAPI::MeshInGPU> AtlasMapRendererMap3DObjectsStage_OpenGL::captureResourceInGPU(
    const std::shared_ptr<const IMapRendererResourcesCollection>& resourcesCollection_,
    TileId normalizedTileId,
    ZoomLevel zoomLevel) const
{
    const auto& resourcesCollection =
        std::static_pointer_cast<const MapRendererTiledResourcesCollection::Snapshot>(resourcesCollection_);

    // Obtain tile entry by normalized tile coordinates, since tile may repeat several times
    std::shared_ptr<MapRendererBaseTiledResource> resource_;
    if (resourcesCollection->obtainResource(normalizedTileId, zoomLevel, resource_))
    {
        const auto resource = std::static_pointer_cast<MapRenderer3DObjectsResource>(resource_);

        // Check state and obtain GPU resource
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
            // Capture GPU resource
            std::shared_ptr<const GPUAPI::MeshInGPU> meshInGPU;
            resource->captureResourceInGPU(meshInGPU);
            return meshInGPU;
        }
    }

    return nullptr;
}
