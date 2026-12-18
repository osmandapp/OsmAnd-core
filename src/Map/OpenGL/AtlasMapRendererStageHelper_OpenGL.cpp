#include "AtlasMapRendererStageHelper_OpenGL.h"

#include "AtlasMapRenderer_OpenGL.h"
#include "AtlasMapRendererStage.h"
#include "AtlasMapRendererInternalState_OpenGL.h"
#include "OpenGL/GPUAPI_OpenGL.h"

const QString OsmAnd::AtlasMapRendererStageHelper_OpenGL::elevationVertexShader = unindentShader(QStringLiteral(R"GLSL(
    uniform highp sampler2D param_vs_elevation_dataSampler;
    uniform highp vec4 param_vs_elevationLayerDataPlace;

    float interpolatedHeight(in vec2 inTexCoords)
    {
        vec2 heixelSize = param_vs_elevationLayerDataPlace.zw * 2.0;
        vec2 texCoords = (inTexCoords - param_vs_elevationLayerDataPlace.zw) / heixelSize;
        vec2 pixOffset = fract(texCoords);
        texCoords = floor(texCoords) * heixelSize + param_vs_elevationLayerDataPlace.zw;
        vec2 minCoords = param_vs_elevationLayerDataPlace.xy - heixelSize;
        vec2 maxCoords = minCoords + heixelSize * (%HeixelsPerTileSide%.0 + 2.0);
        float blHeixel = SAMPLE_TEXTURE_2D(param_vs_elevation_dataSampler, clamp(texCoords, minCoords, maxCoords)).r;
        texCoords.x += heixelSize.x;
        float brHeixel = SAMPLE_TEXTURE_2D(param_vs_elevation_dataSampler, clamp(texCoords, minCoords, maxCoords)).r;
        texCoords.y += heixelSize.y;
        float trHeixel = SAMPLE_TEXTURE_2D(param_vs_elevation_dataSampler, clamp(texCoords, minCoords, maxCoords)).r;
        texCoords.x -= heixelSize.x;
        float tlHeixel = SAMPLE_TEXTURE_2D(param_vs_elevation_dataSampler, clamp(texCoords, minCoords, maxCoords)).r;
        float avbPixel = mix(blHeixel, brHeixel, pixOffset.x);
        float avtPixel = mix(tlHeixel, trHeixel, pixOffset.x);
        return mix(avbPixel, avtPixel, pixOffset.y);
    }

    float extraUpToSphere(in float tileSize, in vec2 posN, in vec3 nTL, in vec3 nTR, in vec3 nBL, in vec3 nBR)
    {
        vec2 dF = (1.0 - posN) / 2.0;
        vec2 xE = tan(acos(min(vec2(dot(nTL, nTR), dot(nBL, nBR)), 1.0)) * dF.x) * posN.x;
        vec2 yE = tan(acos(min(vec2(dot(nTL, nBL), dot(nTR, nBR)), 1.0)) * dF.y) * posN.y;
        return (mix(xE.x, xE.y, posN.y) + mix(yE.x, yE.y, posN.x)) * tileSize * 0.5;
    }
)GLSL"));

const QString OsmAnd::AtlasMapRendererStageHelper_OpenGL::shadowVertexShader = unindentShader(QStringLiteral(R"GLSL(
    PARAM_OUTPUT highp vec4 v2f_shadowPosition;
    uniform mat4 param_vs_mDirectSunlightProjection;

    void setShadowPosition(vec4 worldPosition)
    {
        v2f_shadowPosition = param_vs_mDirectSunlightProjection * worldPosition;
        v2f_shadowPosition.y *= param_vs_resultScale.y;
    }
)GLSL"));

const QString OsmAnd::AtlasMapRendererStageHelper_OpenGL::shadowFragmentShader = unindentShader(QStringLiteral(R"GLSL(
    PARAM_INPUT highp vec4 v2f_shadowPosition;
    uniform highp sampler2DShadow param_fs_shadowmap;

    float sampleShadowmap(highp vec3 p, float part, highp float texelSize,
                          highp vec2 uv, highp vec2 gradient)
    {
        highp float halfTexel = 0.5 * texelSize;
        uv = clamp(uv, vec2(halfTexel), vec2(1.0 - halfTexel));
        p.z += dot(gradient, uv - p.xy);
        p.xy = uv;
        p.y = (p.y + part) / 2.0;
        p.z = clamp(p.z, 0.0, 1.0 - 1e-5);
        return SAMPLE_TEXTURE_2D_SHADOW(param_fs_shadowmap, p);
    }

    float sampleShadowmapPart(float part, bool isLit, highp float texelSize)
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
            return sampleShadowmap(p, part, texelSize, p.xy, vec2(0.0));
        highp vec2 gradient = -plane.xy / plane.z;
        if (!all(lessThan(abs(gradient), vec2(1e20))))
            return sampleShadowmap(p, part, texelSize, p.xy, vec2(0.0));

        // Compare each texel at its center. A single reference depth for neighboring texels
        // produces bands on receivers close to the shadow caster.
        highp vec2 texelPos = p.xy / texelSize;
        highp vec2 center = floor(texelPos) + 0.5;

        float shadow = 0.0;
        for (int y = -1; y <= 1; y++)
        {
            for (int x = -1; x <= 1; x++)
            {
                highp vec2 tap = center + vec2(float(x), float(y));
                highp vec2 weight = min(vec2(1.0), 1.5 - abs(tap - texelPos));
                shadow += weight.x * weight.y * sampleShadowmap(p, part, texelSize, tap * texelSize, gradient);
            }
        }

        // The two-texel box filter weights sum to two along each axis.
        return shadow * 0.25;
    }

    float getSunShadow(bool isLit, highp float texelSize, float buildingsAlpha)
    {
        float shadow = sampleShadowmapPart(0.0, isLit, texelSize);
        if (buildingsAlpha > 0.0 && buildingsAlpha < 1.0)
            shadow = max(shadow, sampleShadowmapPart(1.0, isLit, texelSize) * buildingsAlpha);
        return shadow;
    }
)GLSL"));

OsmAnd::AtlasMapRendererStageHelper_OpenGL::AtlasMapRendererStageHelper_OpenGL(const AtlasMapRendererStage* const stage_)
    : _stage(stage_)
{
}

OsmAnd::AtlasMapRendererStageHelper_OpenGL::~AtlasMapRendererStageHelper_OpenGL()
{
}

OsmAnd::AtlasMapRenderer_OpenGL* OsmAnd::AtlasMapRendererStageHelper_OpenGL::getRenderer() const
{
    return static_cast<AtlasMapRenderer_OpenGL*>(_stage->renderer);
}

OsmAnd::GPUAPI_OpenGL* OsmAnd::AtlasMapRendererStageHelper_OpenGL::getGPUAPI() const
{
    return static_cast<GPUAPI_OpenGL*>(_stage->gpuAPI.get());
}
