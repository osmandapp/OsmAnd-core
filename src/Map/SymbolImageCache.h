#ifndef _OSMAND_CORE_SYMBOL_IMAGE_CACHE_H_
#define _OSMAND_CORE_SYMBOL_IMAGE_CACHE_H_

#include "QtExtensions.h"
#include "ignore_warnings_on_external_includes.h"
#include <QByteArray>
#include <QCache>
#include <QMutex>
#include <SkImage.h>
#include "restore_internal_warnings.h"

namespace OsmAnd
{
    inline quint32 symbolImageFormat(const SkImage& image)
    {
        return quint32(image.colorType()) | (quint32(image.alphaType()) << 16);
    }

    template<typename Key, typename Value = sk_sp<const SkImage>>
    class SymbolImageCache
    {
        mutable QMutex _mutex;
        mutable QCache<Key, Value> _images{1024 * 1024};

    public:
        Value find(const Key& key) const
        {
            QMutexLocker locker(&_mutex);
            if (const auto cached = _images.object(key))
                return *cached;
            return {};
        }

        Value insert(const Key& key, const Value& image, size_t bytes) const
        {
            QMutexLocker locker(&_mutex);
            // Another tile may have finished preparing the same image in the meantime.
            if (const auto cached = _images.object(key))
                return *cached;
            if (bytes <= static_cast<size_t>(_images.maxCost()))
                _images.insert(key, new Value(image), static_cast<int>(bytes));
            return image;
        }

        sk_sp<const SkImage> insert(const Key& key, const sk_sp<const SkImage>& image) const
        {
            return image ? insert(key, image, image->imageInfo().computeMinByteSize()) : nullptr;
        }
    };
}

#endif // !defined(_OSMAND_CORE_SYMBOL_IMAGE_CACHE_H_)
