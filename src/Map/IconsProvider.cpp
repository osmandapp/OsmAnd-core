#include "IconsProvider.h"

#include <atomic>
#include <QDataStream>
#include <OsmAndCore/ICoreResourcesProvider.h>
#include "SkiaUtilities.h"
#include "Logging.h"

// Bundled resources are fixed for the Core session. External overrides have no revision API.
static std::atomic<quint64> nextExternalGeneration{1};

OsmAnd::IconsProvider::IconsProvider(
    const QString& pathFormat_,
    const std::shared_ptr<const ICoreResourcesProvider>& externalResourcesProvider_,
    const float displayDensityFactor_)
    : _externalGeneration(externalResourcesProvider_ ? nextExternalGeneration.fetch_add(1) : 0)
    , pathFormat(pathFormat_)
    , externalResourcesProvider(externalResourcesProvider_)
    , displayDensityFactor(displayDensityFactor_)
{
}

OsmAnd::IconsProvider::~IconsProvider()
{
}

bool OsmAnd::IconsProvider::obtainIcon(
    const QString& name, const float scale, const bool colorable, SymbolIcon& outIcon) const
{
    QMutexLocker scopedLocker(&_mutex);

    const auto path = makeIconPath(name, colorable);
    const auto rasterScale = scale * displayDensityFactor;
    const auto key = qMakePair(path, rasterScale);
    auto citIcon = _cache.constFind(key);
    if (citIcon == _cache.cend())
    {
        QByteArray data;
        quint64 generation;
        bool useDensity;
        if (!obtainResourceByPath(path, data, generation, useDensity))
            return false;

        SymbolIcon icon;
        QDataStream stream(&icon.key, QIODevice::WriteOnly);
        stream << quint8('R') << generation << path << useDensity;
        if (useDensity)
            stream << displayDensityFactor;
        stream << rasterScale;

        icon.image = SkiaUtilities::createImageFromVectorData(data, rasterScale);
        if (!icon.image)
            return false;

        citIcon = _cache.insert(key, icon);
    }

    outIcon = *citIcon;
    return true;
}

bool OsmAnd::IconsProvider::obtainResourceByPath(
    const QString& path, QByteArray& outResource, quint64& generation, bool& useDensity) const
{
    if (path.isEmpty())
        return false;

    const auto obtain = [&](const std::shared_ptr<const ICoreResourcesProvider>& provider, quint64 sourceGeneration)
    {
        bool ok = false;
        generation = sourceGeneration;
        useDensity = provider->containsResource(path, displayDensityFactor);
        outResource = useDensity ? provider->getResource(path, displayDensityFactor, &ok)
                                 : provider->getResource(path, &ok);
        return ok;
    };
    if (externalResourcesProvider && obtain(externalResourcesProvider, _externalGeneration))
        return true;
    const bool ok = obtain(getCoreResourcesProvider(), 0);
    if (!ok)
        LogPrintf(LogSeverityLevel::Warning,
            "Resource '%s' (requested by MapPresentationEnvironment) was not found", qPrintable(path));

    return ok;
}

bool OsmAnd::IconsProvider::containsResource(const QString& name, bool colorable) const
{
    QMutexLocker scopedLocker(&_mutex);

    const auto resourcePath = makeIconPath(name, colorable);
    auto citName = _namesCache.constFind(resourcePath);
    if (citName == _namesCache.cend())
    {
        bool ok = false;
        ok = ok || externalResourcesProvider && externalResourcesProvider->containsResource(resourcePath, displayDensityFactor);
        ok = ok || externalResourcesProvider && externalResourcesProvider->containsResource(resourcePath);
        ok = ok || getCoreResourcesProvider()->containsResource(resourcePath, displayDensityFactor);
        ok = ok || getCoreResourcesProvider()->containsResource(resourcePath);

        citName = _namesCache.insert(resourcePath, ok ? resourcePath : QString());
    }
    return !((*citName).isNull());
}

QString OsmAnd::IconsProvider::makeIconPath(const QString& name, const bool colorable) const
{
    return colorable
        ? pathFormat.arg(name)
        : pathFormat.arg(QLatin1String("c_%1").arg(name));
}

bool OsmAnd::IconsProvider::obtainIcon(
    const QString& name,
    const float scale,
    sk_sp<const SkImage>& outIcon,
    bool* const outColorable /*= nullptr*/) const
{
    SymbolIcon icon;
    if (!obtainIcon(name, scale, icon, outColorable))
        return false;
    outIcon = icon.image;
    return true;
}

bool OsmAnd::IconsProvider::obtainIcon(
    const QString& name, const float scale, SymbolIcon& outIcon, bool* outColorable) const
{
    if (containsResource(name, false) && obtainIcon(name, scale, false, outIcon))
    {
        if (outColorable)
            *outColorable = false;
        return true;
    }

    if (obtainIcon(name, scale, true, outIcon))
    {
        if (outColorable)
            *outColorable = true;
        return true;
    }

    return false;
}

bool OsmAnd::IconsProvider::containsResource(const QString& name) const
{
    return containsResource(name, false) || containsResource(name, true);
}
