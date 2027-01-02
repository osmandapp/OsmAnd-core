#include "SymbolRasterizer_P.h"
#include "SymbolRasterizer.h"

#include "QtCommon.h"
#include <QDataStream>
#include <QReadWriteLock>
#include <QTextStream>

#include "ignore_warnings_on_external_includes.h"
#include <SkColorFilter.h>
#include "restore_internal_warnings.h"

#include "Nullable.h"
#include "MapPresentationEnvironment.h"
#include "MapStyleEvaluationResult.h"
#include "MapPrimitiviser.h"
#include "TextRasterizer.h"
#include "MapObject.h"
#include "ObfMapSectionInfo.h"
#include "QKeyValueIterator.h"
#include "QCachingIterator.h"
#include "Stopwatch.h"
#include "SkiaUtilities.h"
#include "Utilities.h"
#include "Logging.h"

// #define OSMAND_DUMP_SYMBOLS 1
#if !defined(OSMAND_DUMP_SYMBOLS)
#   define OSMAND_DUMP_SYMBOLS 0
#endif // !defined(OSMAND_DUMP_SYMBOLS)

OsmAnd::SymbolRasterizer_P::SymbolRasterizer_P(SymbolRasterizer* const owner_)
    : owner(owner_)
{
}

OsmAnd::SymbolRasterizer_P::~SymbolRasterizer_P()
{
}

sk_sp<const SkImage> OsmAnd::SymbolRasterizer_P::composeLayers(
    const QList<SymbolIcon>& layers, QByteArray& key) const
{
    if (layers.isEmpty())
        return nullptr;
    if (layers.size() == 1)
    {
        key = layers.first().key;
        return layers.first().image;
    }

    // The style has already resolved shields, underlays, the main icon and overlays in draw order.
    QDataStream stream(&key, QIODevice::WriteOnly);
    stream << quint8('L');
    for (const auto& layer : layers)
        stream << layer.key;
    if (const auto cached = _composedIcons.find(key))
        return cached;

    QList<sk_sp<const SkImage>> images;
    images.reserve(layers.size());
    for (const auto& layer : layers)
        images.push_back(layer.image);
    return _composedIcons.insert(key, SkiaUtilities::mergeImages(images));
}

static QByteArray captionKey(const QString& text, const OsmAnd::TextRasterizer::Style& style,
    const QByteArray& backgroundKey, const std::shared_ptr<const OsmAnd::TextRasterizer>& rasterizer)
{
    // Custom font finders have no stable ID. Fall back to the resulting SkImage's identity.
    const bool systemFonts = rasterizer == OsmAnd::TextRasterizer::getOnlySystemFonts();
    if (!systemFonts && rasterizer != OsmAnd::TextRasterizer::getDefault())
        return {};

    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream << quint8('T') << text << systemFonts << style.size << style.bold << style.italic
        << style.color.argb << style.haloRadius << (style.haloRadius ? style.haloColor.argb : 0u)
        << style.wrapWidth << style.maxLines << quint32(style.textAlignment) << backgroundKey;
    return bytes;
}

void OsmAnd::SymbolRasterizer_P::rasterize(
    const MapPrimitiviser::SymbolsGroupsCollection& symbolsGroups,
    const std::shared_ptr<const MapPresentationEnvironment>& env,
    QList< std::shared_ptr<const RasterizedSymbolsGroup> >& outSymbolsGroups,
    const FilterBySymbolsGroup filter,
    const std::shared_ptr<const IQueryController>& queryController) const
{
    for (const auto& symbolGroupEntry : rangeOf(constOf(symbolsGroups)))
    {
        if (queryController && queryController->isAborted())
            return;

        const auto& mapObject = symbolGroupEntry.key();
        const auto& symbolsGroup = symbolGroupEntry.value();

        //////////////////////////////////////////////////////////////////////////
        //if (mapObject->toString().contains("1333827773"))
        //{
        //    int i = 5;
        //}
        //////////////////////////////////////////////////////////////////////////

        // Apply filter, if it's present
        if (filter && !filter(symbolsGroup))
            continue;

        // Create group
        const std::shared_ptr<RasterizedSymbolsGroup> group(new RasterizedSymbolsGroup(
            mapObject, symbolsGroup->canBeShownWithoutIcon));

        // Minimum and maximum offsets to allow column of symbols grow in both directions without overlapping
        // These offsets are computed only in case symbol is not on-path and not along-path
        int32_t topOffset = 0;
        int32_t bottomOffset = 0;

        bool iconOnBottom = false;
        bool iconOnTop = false;

        bool bottomTextSectionTaken = false;
        bool hasIcon = false;
        for (const auto& symbol : symbolsGroup->symbols)
        {
            if (hasIcon && bottomTextSectionTaken)
                break;

            if (const auto iconSymbol = std::dynamic_pointer_cast<const MapPrimitiviser::IconSymbol>(symbol))
                hasIcon = true;

            if (const auto textSymbol = std::dynamic_pointer_cast<const MapPrimitiviser::TextSymbol>(symbol))
            {
                if (textSymbol->placement != TextSymbolPlacement::Top)
                    bottomTextSectionTaken = true;
            }
        }

        for (const auto& symbol : constOf(symbolsGroup->symbols))
        {
            if (queryController && queryController->isAborted())
                return;

            if (const auto& textSymbol = std::dynamic_pointer_cast<const MapPrimitiviser::TextSymbol>(symbol))
            {
                TextRasterizer::Style style;
                if (!textSymbol->drawOnPath && textSymbol->shieldResourceName.isEmpty())
                    style.wrapWidth = textSymbol->wrapWidth;

                QList<SymbolIcon> backgroundLayers;
                QString captionByBackground;
                if (!textSymbol->shieldResourceName.isEmpty())
                {
                    SymbolIcon shield;
                    if (env->obtainSymbolIcon(textSymbol->shieldResourceName, textSymbol->scaleFactor, shield))
                    {
                        backgroundLayers.push_back(shield);
                        captionByBackground.append(textSymbol->shieldResourceName);
                    }
                }

                for (const auto& underlayIconResourceName : textSymbol->underlayIconResourceNames)
                {
                    SymbolIcon icon;
                    if (env->obtainSymbolIcon(underlayIconResourceName, textSymbol->scaleFactor, icon))
                    {
                        backgroundLayers.push_back(icon);
                        if (!captionByBackground.isEmpty())
                            captionByBackground.append(QStringLiteral("_"));
                        captionByBackground.append(underlayIconResourceName);
                    }
                }

                QByteArray backgroundKey;
                const auto backgroundImage = composeLayers(backgroundLayers, backgroundKey);
                if (!backgroundImage)
                    backgroundKey.clear();
                style
                    .setBackgroundImage(backgroundImage)
                    .setBold(textSymbol->isBold)
                    .setItalic(textSymbol->isItalic)
                    .setColor(textSymbol->color)
                    .setSize(static_cast<int>(textSymbol->size));

                if (textSymbol->shadowRadius > 0)
                {
                    style
                        .setHaloColor(textSymbol->shadowColor)
                        .setHaloRadius(textSymbol->shadowRadius);
                }

                const auto imageKey = captionKey(textSymbol->value, style, backgroundKey, owner->textRasterizer);
                // Path layout needs glyph widths, but placement does not change the texture.
                const auto layoutKey = qMakePair(imageKey, textSymbol->drawOnPath);
                auto caption = imageKey.isEmpty() ? Caption{} : _captions.find(layoutKey);
                if (!caption.image)
                {
                    caption.image = owner->textRasterizer->rasterize(
                        textSymbol->value, style, textSymbol->drawOnPath ? &caption.glyphsWidth : nullptr,
                        &caption.extraTopSpace, &caption.extraBottomSpace, &caption.lineSpacing, &caption.fontAscent);
                    if (!caption.image)
                        continue;
                    if (!imageKey.isEmpty())
                    {
                        const auto bytes = caption.image->imageInfo().computeMinByteSize()
                            + caption.glyphsWidth.size() * sizeof(SkScalar);
                        caption = _captions.insert(layoutKey, caption, bytes);
                    }
                }
                const auto& rasterizedText = caption.image;
                const auto symbolExtraTopSpace = caption.extraTopSpace;
                const auto symbolExtraBottomSpace = caption.extraBottomSpace;
                const auto lineSpacing = caption.lineSpacing;
                const auto fontAscent = caption.fontAscent;

#if OSMAND_DUMP_SYMBOLS
                {
                    QDir::current().mkpath("text_symbols");

                    QFile imageFile(QString::asprintf("text_symbols/%p.png", rasterizedText.get()));
                    if (imageFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    {
                        const auto imageData = rasterizedText->encodeToData(SkEncodedImageFormat::kPNG, 100);
                        imageFile.write(reinterpret_cast<const char*>(imageData->bytes()), imageData->size());
                        imageFile.close();
                    }

                    QFile textFile(QString::asprintf("text_symbols/%p.txt", qPrintable(QDir::currentPath())));
                    if (textFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    {
                        QTextStream(&textFile) << textSymbol->value;
                        textFile.close();
                    }
                }
#endif // OSMAND_DUMP_SYMBOLS

                if (textSymbol->drawOnPath)
                {
                    // Publish new rasterized symbol
                    const std::shared_ptr<RasterizedOnPathSymbol> rasterizedSymbol(new RasterizedOnPathSymbol(
                        group,
                        textSymbol));
                    rasterizedSymbol->image = rasterizedText;
                    rasterizedSymbol->_imageKey = imageKey;
                    rasterizedSymbol->order = textSymbol->order;
                    rasterizedSymbol->contentType = RasterizedSymbol::ContentType::Text;
                    rasterizedSymbol->content = textSymbol->baseValue;
                    rasterizedSymbol->languageId = textSymbol->languageId;
                    rasterizedSymbol->minDistance = textSymbol->minDistance;
                    rasterizedSymbol->ignoreClick = textSymbol->ignoreClick;
                    rasterizedSymbol->glyphsWidth = caption.glyphsWidth;
                    group->symbols.push_back(qMove(rasterizedSymbol));
                }
                else
                {
                    // Calculate offset. Since offset specifies center, it's a sum of
                    //  - top/bottom offset
                    //  - extra top/bottom space (which should be in texture, but not rendered, since transparent)
                    //  - height / 2
                    PointI offset;
                    Nullable<PointI> additionalOffset;

                    // If bottom text section is free, move top section text to bottom and reset vertical offset
                    bool drawInTopSection = textSymbol->placement == TextSymbolPlacement::Top;
                    int verticalOffset = textSymbol->verticalOffset;
                    if (drawInTopSection && !bottomTextSectionTaken)
                    {
                        drawInTopSection = false;
                        verticalOffset = 0;
                    }

                    const bool hasAdditionalTopSection = textSymbol->placement != TextSymbolPlacement::Top
                        && std::any_of(textSymbol->additionalPlacements,
                            []
                            (const TextSymbolPlacement additionalPlacement) -> bool
                            {
                                return additionalPlacement == TextSymbolPlacement::Top;
                            });

                    offset.y += verticalOffset;

                    if (!group->symbols.isEmpty() && !textSymbol->drawAlongPath)
                    {
                        const auto halfHeight = rasterizedText->height() / 2;
                        if (drawInTopSection)
                        {
                            offset.y += topOffset;
                            offset.y -= symbolExtraBottomSpace;
                            offset.y -= halfHeight;

                            iconOnTop = false;
                        }
                        else
                        {
                            offset.y += bottomOffset;
                            offset.y += symbolExtraTopSpace;
                            offset.y += halfHeight;
                            if (iconOnBottom && qFuzzyIsNull(symbolExtraTopSpace))
                                offset.y += qCeil(-fontAscent / 2.0f);
                            iconOnBottom = false;

                            if (hasAdditionalTopSection && hasIcon)
                            {
                                additionalOffset = PointI();
                                additionalOffset->y += topOffset;
                                if (iconOnTop)
                                    additionalOffset->y += qFloor(fontAscent / 2.0f);
                                iconOnTop = false;
                            }
                        }
                    }

                    // Publish new rasterized symbol
                    const std::shared_ptr<RasterizedSpriteSymbol> rasterizedSymbol(new RasterizedSpriteSymbol(group, textSymbol));
                    rasterizedSymbol->image = rasterizedText;
                    rasterizedSymbol->_imageKey = imageKey;
                    rasterizedSymbol->order = textSymbol->order;
                    rasterizedSymbol->contentType = RasterizedSymbol::ContentType::Text;
                    rasterizedSymbol->content = textSymbol->baseValue != QStringViewLiteral(".")
                        || captionByBackground.isEmpty() ? textSymbol->baseValue : captionByBackground;
                    rasterizedSymbol->languageId = textSymbol->languageId;
                    rasterizedSymbol->minDistance = textSymbol->minDistance;
                    rasterizedSymbol->ignoreClick = textSymbol->ignoreClick;
                    rasterizedSymbol->location31 = textSymbol->location31;
                    rasterizedSymbol->offset = textSymbol->drawAlongPath ? PointI() : offset;
                    rasterizedSymbol->additionalOffset = textSymbol->drawAlongPath ? Nullable<PointI>() : additionalOffset;
                    rasterizedSymbol->drawAlongPath = textSymbol->drawAlongPath;
                    if (!qIsNaN(textSymbol->intersectionSizeFactor) && !qFuzzyCompare(textSymbol->size, 0.0f))
                    {
                        const auto margin = static_cast<int>((textSymbol->intersectionSizeFactor - 1.0f) * textSymbol->size);
                        const PointI size(rasterizedText->width() + margin, rasterizedText->height() + margin);
                        rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), size);
                    }
                    else if (!qIsNaN(textSymbol->intersectionSize))
                    {
                        rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                            static_cast<int>(textSymbol->intersectionSize),
                            static_cast<int>(textSymbol->intersectionSize)));
                    }
                    else if (!qIsNaN(textSymbol->intersectionMargin))
                    {
                        rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                            rasterizedText->width() + static_cast<int>(textSymbol->intersectionMargin),
                            rasterizedText->height() + static_cast<int>(textSymbol->intersectionMargin)));
                    }
                    else
                    {
                        rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                            static_cast<int>(rasterizedText->width()),
                            static_cast<int>(rasterizedText->height())));

                        rasterizedSymbol->intersectionBBox.top() -= static_cast<int>(symbolExtraTopSpace);
                        rasterizedSymbol->intersectionBBox.bottom() += static_cast<int>(symbolExtraBottomSpace);
                    }
                    group->symbols.push_back(qMove(std::shared_ptr<const RasterizedSymbol>(rasterizedSymbol)));

                    // Next symbol should also take into account:
                    //  - height / 2
                    //  - extra top/bottom space (which should be in texture, but not rendered, since transparent)
                    //  - spacing between lines
                    if (!textSymbol->drawAlongPath)
                    {
                        const auto halfHeight = rasterizedText->height() / 2;

                        auto currentTopOffset = offset.y;
                        auto currentBottomOffset = offset.y;
                        if (additionalOffset)
                        {
                            currentTopOffset = std::min(currentTopOffset, additionalOffset->y);
                            currentBottomOffset = std::max(currentBottomOffset, additionalOffset->y);
                        }

                        const auto topAdvance = -qCeil(halfHeight + symbolExtraTopSpace + lineSpacing + verticalOffset);
                        topOffset = std::min(topOffset, currentTopOffset + topAdvance);

                        const auto bottomAdvance = qCeil(halfHeight + symbolExtraBottomSpace + lineSpacing - verticalOffset);
                        bottomOffset = std::max(bottomOffset, currentBottomOffset + bottomAdvance);
                    }
                }
            }
            else if (const auto& iconSymbol = std::dynamic_pointer_cast<const MapPrimitiviser::IconSymbol>(symbol))
            {
                SymbolIcon icon;
                if (!env->obtainSymbolIcon(iconSymbol->resourceName, iconSymbol->scaleFactor, icon))
                    continue;

                QList<SymbolIcon> layers;
                const auto addLayer = [&](const QString& name)
                {
                    SymbolIcon layer;
                    if (env->obtainSymbolIcon(name, iconSymbol->scaleFactor, layer))
                        layers.push_back(layer);
                };
                if (!iconSymbol->shieldResourceName.isEmpty())
                    addLayer(iconSymbol->shieldResourceName);
                for (const auto& name : constOf(iconSymbol->underlayResourceNames))
                    addLayer(name);
                layers.push_back(icon);
                for (const auto& name : constOf(iconSymbol->overlayResourceNames))
                    addLayer(name);

                // Compose final image
                QByteArray imageKey;
                const auto rasterizedIcon = composeLayers(layers, imageKey);
                if (!rasterizedIcon)
                    continue;

#if OSMAND_DUMP_SYMBOLS
                {
                    QDir::current().mkpath("icon_symbols");

                    QFile imageFile(QString::asprintf("icon_symbols/%p.png", rasterizedIcon.get()));
                    if (imageFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    {
                        const auto imageData = rasterizedIcon->encodeToData(SkEncodedImageFormat::kPNG, 100);
                        imageFile.write(reinterpret_cast<const char*>(imageData->bytes()), imageData->size());
                        imageFile.close();
                    }
                }
#endif // OSMAND_DUMP_SYMBOLS

                // Icons offset always measured from center, without indents from other symbols
                PointI symbolOffset;
                PointI iconOffset;
                if (!qFuzzyIsNull(iconSymbol->offsetFactor.x))
                {
                    symbolOffset.x = qRound(iconSymbol->offsetFactor.x * icon.image->width());
                    iconOffset.x = qRound(iconSymbol->offsetFactor.x * rasterizedIcon->width());
                }
                if (!qFuzzyIsNull(iconSymbol->offsetFactor.y))
                {
                    symbolOffset.y = qRound(iconSymbol->offsetFactor.y * icon.image->height());
                    iconOffset.y = qRound(iconSymbol->offsetFactor.y * rasterizedIcon->height());
                }

                // Publish new rasterized symbol
                const std::shared_ptr<RasterizedSpriteSymbol> rasterizedSymbol(new RasterizedSpriteSymbol(group, iconSymbol));
                rasterizedSymbol->image = rasterizedIcon;
                rasterizedSymbol->_imageKey = imageKey;
                rasterizedSymbol->order = iconSymbol->order;
                rasterizedSymbol->contentType = RasterizedSymbol::ContentType::Icon;
                rasterizedSymbol->content = iconSymbol->resourceName;
                rasterizedSymbol->languageId = LanguageId::Invariant;
                rasterizedSymbol->minDistance = iconSymbol->minDistance;
                rasterizedSymbol->ignoreClick = iconSymbol->ignoreClick;
                rasterizedSymbol->location31 = iconSymbol->location31;
                rasterizedSymbol->offset = symbolOffset;
                rasterizedSymbol->drawAlongPath = iconSymbol->drawAlongPath;
                if (!qIsNaN(iconSymbol->intersectionSizeFactor))
                {
                    rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                        static_cast<int>(iconSymbol->intersectionSizeFactor * rasterizedIcon->width()),
                        static_cast<int>(iconSymbol->intersectionSizeFactor * rasterizedIcon->height())));
                }
                else if (!qIsNaN(iconSymbol->intersectionSize))
                {
                    rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                        static_cast<int>(iconSymbol->intersectionSize * iconSymbol->scaleFactor),
                        static_cast<int>(iconSymbol->intersectionSize * iconSymbol->scaleFactor)));
                }
                else if (!qIsNaN(iconSymbol->intersectionMargin))
                {
                    rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                        rasterizedIcon->width() + static_cast<int>(iconSymbol->intersectionMargin),
                        rasterizedIcon->height() + static_cast<int>(iconSymbol->intersectionMargin)));
                }
                else
                {
                    rasterizedSymbol->intersectionBBox = AreaI::fromCenterAndSize(PointI(), PointI(
                        static_cast<int>(rasterizedIcon->width()),
                        static_cast<int>(rasterizedIcon->height())));
                }
                group->symbols.push_back(qMove(std::shared_ptr<const RasterizedSymbol>(rasterizedSymbol)));

                // Next symbol should also take into account:
                //  - height / 2
                if (!iconSymbol->drawAlongPath)
                {
                    const auto halfHeight = rasterizedIcon->height() / 2;

                    if (iconOffset.y - halfHeight < topOffset)
                    {
                        topOffset = iconOffset.y - halfHeight;
                        iconOnTop = true;
                    }

                    if (iconOffset.y + halfHeight > bottomOffset)
                    {
                        bottomOffset = iconOffset.y + halfHeight;
                        iconOnBottom = true;
                    }
                }
            }
        }

        // Add group to output
        outSymbolsGroups.push_back(qMove(group));
    }
}
