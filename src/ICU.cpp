#include "ICU.h"
#include "ICU_private.h"
#include "CollatorStringMatcher.h"
#include "SearchAlgorithms.h"

#include <cassert>
#include <cstring>

#include "QtExtensions.h"
#include "ignore_warnings_on_external_includes.h"
#include <QByteArray>
#include <QStringList>
#include <QVector>
#include <QThread>
#include <QHash>
#include <QReadWriteLock>
#include <QLocale>
#include "restore_internal_warnings.h"

#include "ignore_warnings_on_external_includes.h"
#include <unicode/uclean.h>
#include <unicode/udata.h>
#include <unicode/ubidi.h>
#include <unicode/ushape.h>
#include <unicode/translit.h>
#include <unicode/brkiter.h>
#include <unicode/coll.h>
#include <unicode/normalizer2.h>
#include <bitset>
#include "restore_internal_warnings.h"

#include "CoreResourcesEmbeddedBundle.h"
#include "Logging.h"

std::unique_ptr<QByteArray> g_IcuData;
const Transliterator* g_pIcuAnyToLatinTransliterator = nullptr;
const Transliterator* g_pIcuAccentsAndDiacriticsConverter = nullptr;
const BreakIterator* g_pIcuLineBreakIterator = nullptr;
const Normalizer2* g_pIcuNFDNormalizer = nullptr;
const Normalizer2* g_pIcuNFCNormalizer = nullptr;
const Collator* g_pIcuCollator = nullptr;
QReadWriteLock icuResourcesLock;
bool g_icuInitialized = false;

QReadWriteLock collatorsLock;
struct ThreadCollators
{
    QMetaObject::Connection finished;
    ~ThreadCollators() { QObject::disconnect(finished); }
    std::unique_ptr<Collator> defaultCollator;
    QString locale;
    std::unique_ptr<Collator> searchCollator;
};

QHash<Qt::HANDLE, ThreadCollators*> collatorsMap;
static std::bitset<65536> s_isUnsafeChar;

// RAII wrapper for ICU Transliterator
using TransliteratorPtr = std::unique_ptr<icu::Transliterator, void(*)(icu::Transliterator*)>;

// Helper to create RAII transliterator clones
inline TransliteratorPtr makeTransliteratorClone(const icu::Transliterator* src) {
    return TransliteratorPtr(src ? src->clone() : nullptr, [](icu::Transliterator* p) { delete p; });
}

// Thread-local caches
thread_local TransliteratorPtr tl_anyToLatin(nullptr, [](icu::Transliterator* p) { delete p; });
thread_local TransliteratorPtr tl_accentsConverter(nullptr, [](icu::Transliterator* p) { delete p; });
thread_local UnicodeString tl_stripDiacriticsDecomposed;
thread_local UnicodeString tl_stripDiacriticsFiltered;
thread_local UnicodeString tl_stripDiacriticsComposed;

inline bool ensureIcuInitializedLocked()
{
    if (g_icuInitialized)
        return true;

    OsmAnd::LogPrintf(OsmAnd::LogSeverityLevel::Error, "ICU resources are not initialized.");
    return false;
}

// Thread-safe and fast wrapper over Collator->clone() @alex-osm version
const Collator* getThreadSafeCollator(const QString& locale = QString())
{
    const auto threadId = QThread::currentThreadId();
    {
        QReadLocker locker(&collatorsLock);
        const auto entry = collatorsMap.value(threadId);
        if (entry)
        {
            if (locale.isEmpty() && entry->defaultCollator)
                return entry->defaultCollator.get();
            if (!locale.isEmpty() && entry->locale == locale)
                return entry->searchCollator.get();
        }
    }

    QWriteLocker locker(&collatorsLock);
    auto entry = collatorsMap.value(threadId);
    if (!entry)
    {
        entry = new ThreadCollators();
        collatorsMap.insert(threadId, entry);
        entry->finished = QObject::connect(QThread::currentThread(), &QThread::finished, [threadId]() {
            QWriteLocker locker(&collatorsLock);
            delete collatorsMap.take(threadId);
        });
    }
    if (locale.isEmpty())
    {
        entry->defaultCollator.reset(g_pIcuCollator->clone());
        return entry->defaultCollator.get();
    }
    UErrorCode status = U_ZERO_ERROR;
    auto canonical = Locale::createCanonical(locale.toUtf8().constData());
    std::unique_ptr<Collator> collator(Collator::createInstance(canonical, status));
    if (U_FAILURE(status) || !collator)
        return nullptr;
    collator->setStrength(Collator::PRIMARY);
    entry->locale = locale;
    entry->searchCollator = std::move(collator);
    return entry->searchCollator.get();
}

void initializeCharFilter()
{
    if (g_pIcuNFDNormalizer == nullptr)
        return;

    s_isUnsafeChar.reset();
    for (int32_t i = 0; i < 65536; ++i)
    {
        if (QChar::category(i) == QChar::Mark_NonSpacing)
        {
            s_isUnsafeChar.set(i);
            continue;
        }

        UErrorCode status = U_ZERO_ERROR;
        UnicodeString decomposed;
        g_pIcuNFDNormalizer->normalize(UnicodeString(static_cast<UChar32>(i)), decomposed, status);
        if (U_FAILURE(status))
            continue;

        for (int32_t offset = 0; offset < decomposed.length();)
        {
            const auto codePoint = decomposed.char32At(offset);
            offset += U16_LENGTH(codePoint);
            if (QChar::category(static_cast<uint>(codePoint)) == QChar::Mark_NonSpacing)
            {
                s_isUnsafeChar.set(i);
                break;
            }
        }
    }
}

bool OsmAnd::ICU::initialize()
{
    QWriteLocker icuWriteLocker(&icuResourcesLock);

    // Initialize ICU
    UErrorCode icuError = U_ZERO_ERROR;
    g_IcuData = std::unique_ptr<QByteArray>(new QByteArray(
        getCoreResourcesProvider()->getResource(QLatin1String("misc/icu4c/icu-data-l.dat"))));
    udata_setCommonData(g_IcuData->constData(), &icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to initialize ICU data: %d", icuError);
        return false;
    }
    u_init(&icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to initialize ICU: %d", icuError);
        return false;
    }

    // Allocate resources:
    g_pIcuAnyToLatinTransliterator = Transliterator::createInstance(UnicodeString("Any-Latin/BGN"), UTRANS_FORWARD, icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to create global ICU Any-to-Latin transliterator: %d", icuError);
        return false;
    }

    icuError = U_ZERO_ERROR;
    g_pIcuAccentsAndDiacriticsConverter = Transliterator::createInstance(UnicodeString("NFD; [:Mn:] Remove; NFC"), UTRANS_FORWARD, icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to create global ICU accents&diacritics converter: %d", icuError);
        return false;
    }

    // "Line-break Boundary" is best for breaking text into lines when wrapping text
    icuError = U_ZERO_ERROR;
    g_pIcuLineBreakIterator = BreakIterator::createLineInstance(Locale::getRoot(), icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to create global ICU line break iterator: %d", icuError);
        return false;
    }

    icuError = U_ZERO_ERROR;
    g_pIcuNFDNormalizer = Normalizer2::getNFDInstance(icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to get NFD Normalizer: %d", icuError);
        return false;
    }

    icuError = U_ZERO_ERROR;
    g_pIcuNFCNormalizer = Normalizer2::getNFCInstance(icuError);
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to get NFC Normalizer: %d", icuError);
        return false;
    }

    initializeCharFilter();

    Collator *collator = nullptr;
    icuError = U_ZERO_ERROR;

    // romanian locale encounters diacritics as different symbols
    QLocale qtLocale;
    const QByteArray localeName = qtLocale.name().toLatin1();
    Locale locale = Locale::createCanonical(localeName.constData());

    if (std::strcmp(locale.getLanguage(), "ro") == 0 ||
        std::strcmp(locale.getLanguage(), "cs") == 0 ||
        std::strcmp(locale.getLanguage(), "sk") == 0)
    {
        collator = Collator::createInstance(Locale("en", "US"), icuError);
    }
    else
    {
        collator = Collator::createInstance(locale, icuError);
    }
    
    if (U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "Failed to create global ICU collator: %d", icuError);
        return false;
    }
    else
    {
        collator->setStrength(Collator::PRIMARY);
        g_pIcuCollator = collator;
    }

    g_icuInitialized = true;
    
    return true;
}

void OsmAnd::ICU::release()
{
    QWriteLocker icuWriteLocker(&icuResourcesLock);

    g_icuInitialized = false;
    tl_anyToLatin.reset();
    tl_accentsConverter.reset();

    // Release resources:
    {
        QWriteLocker collatorsWriteLocker(&collatorsLock);
        qDeleteAll(collatorsMap);
        collatorsMap.clear();
    }

    delete g_pIcuCollator;
    g_pIcuCollator = nullptr;

    delete g_pIcuAccentsAndDiacriticsConverter;
    g_pIcuAccentsAndDiacriticsConverter = nullptr;

    g_pIcuNFDNormalizer = nullptr;
    g_pIcuNFCNormalizer = nullptr;

    delete g_pIcuAnyToLatinTransliterator;
    g_pIcuAnyToLatinTransliterator = nullptr;

    delete g_pIcuLineBreakIterator;
    g_pIcuLineBreakIterator = nullptr;

    g_IcuData.reset();

    // Keep ICU runtime loaded during shutdown: worker threads may still destroy
    // thread-local ICU objects after ReleaseCore() starts.
}

// Ensure thread-local transliterators are initialized
inline bool initThreadLocalTransliteratorsLocked() {
    if (!ensureIcuInitializedLocked())
        return false;

    if (!tl_anyToLatin) {
        if (!g_pIcuAnyToLatinTransliterator) {
            OsmAnd::LogPrintf(OsmAnd::LogSeverityLevel::Error, "Global Any-to-Latin transliterator not initialized.");
            return false;
        }
        tl_anyToLatin = makeTransliteratorClone(g_pIcuAnyToLatinTransliterator);
        if (!tl_anyToLatin) {
            OsmAnd::LogPrintf(OsmAnd::LogSeverityLevel::Error, "Failed to clone Any-to-Latin transliterator.");
            return false;
        }
    }

    if (!tl_accentsConverter && g_pIcuAccentsAndDiacriticsConverter) {
        tl_accentsConverter = makeTransliteratorClone(g_pIcuAccentsAndDiacriticsConverter);
        if (!tl_accentsConverter) {
            OsmAnd::LogPrintf(OsmAnd::LogSeverityLevel::Error, "Failed to clone accents/diacritics transliterator.");
            return false;
        }
    }

    return true;
}

OSMAND_CORE_API QString OSMAND_CORE_CALL OsmAnd::ICU::convertToVisualOrder(const QString& input)
{
    QString output;
    const auto len = input.length();
    UErrorCode icuError = U_ZERO_ERROR;
    bool ok = true;

    // Allocate ICU BiDi context
    const auto pContext = ubidi_openSized(len, 0, &icuError);
    if (pContext == nullptr || U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return input;
    }

    // Configure context to reorder from logical to visual
    ubidi_setReorderingMode(pContext, UBIDI_REORDER_DEFAULT);

    ubidi_setPara(pContext, reinterpret_cast<const UChar*>(input.unicode()), len, UBIDI_DEFAULT_LTR, nullptr, &icuError);
    ok = U_SUCCESS(icuError);
    if (ok)
    {
        auto const direction = ubidi_getDirection(pContext);
        if (direction == UBIDI_LTR)
        {
            ubidi_close(pContext);
            return input;
        }
        QVector<UChar> reordered(len);
        ubidi_writeReordered(
            pContext,
            reordered.data(),
            len,
            UBIDI_DO_MIRRORING | UBIDI_REMOVE_BIDI_CONTROLS,
            &icuError);
        ok = U_SUCCESS(icuError);

        if (ok)
        {
            QVector<UChar> reshaped(len);
            const auto newLen = u_shapeArabic(reordered.constData(), len, reshaped.data(), len, U_SHAPE_TEXT_DIRECTION_VISUAL_LTR | U_SHAPE_LETTERS_SHAPE | U_SHAPE_LENGTH_FIXED_SPACES_AT_END, &icuError);
            ok = U_SUCCESS(icuError);

            if (ok)
            {
                output = qMove(QString(reinterpret_cast<const QChar*>(reshaped.constData()), newLen));
            }
        }
    }

    // Release context
    ubidi_close(pContext);

    if (!ok)
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return input;
    }
    return output;
}

OSMAND_CORE_API OsmAnd::ICU::TextDirection OSMAND_CORE_CALL OsmAnd::ICU::getTextDirection(const QString& input)
{
    auto result = MIXED;
    const auto len = input.length();
    UErrorCode icuError = U_ZERO_ERROR;
    bool ok = true;

    // Allocate ICU BiDi context
    const auto pContext = ubidi_openSized(len, 0, &icuError);
    if (pContext == nullptr || U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return result;
    }

    // Configure context to reorder from logical to visual
    ubidi_setReorderingMode(pContext, UBIDI_REORDER_DEFAULT);

    ubidi_setPara(pContext, reinterpret_cast<const UChar*>(input.unicode()), len, UBIDI_DEFAULT_LTR, nullptr, &icuError);
    ok = U_SUCCESS(icuError);
    if (ok)
    {
        auto const dir = ubidi_getDirection(pContext);
        result = dir == UBIDI_LTR ? LTR : (dir == UBIDI_RTL ? RTL : (dir == UBIDI_MIXED ? MIXED : NEUTRAL));
    }
    else
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);

    // Release context
    ubidi_close(pContext);

    return result;
}

OSMAND_CORE_API QString OSMAND_CORE_CALL OsmAnd::ICU::transliterateToLatin(
    const QString& input,
    const bool keepAccentsAndDiacriticsInInput /*= true*/,
    const bool keepAccentsAndDiacriticsInOutput /*= true*/)
{
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!initThreadLocalTransliteratorsLocked()) {
        return input;
    }

    icu::UnicodeString icuString(reinterpret_cast<const UChar*>(input.constData()), input.length());

    // Step 1: Any → Latin
    tl_anyToLatin->transliterate(icuString);

    QString output(reinterpret_cast<const QChar*>(icuString.getBuffer()), icuString.length());

    // Step 2: Optionally strip accents/diacritics
    if ((input.compare(output, Qt::CaseInsensitive) != 0 || !keepAccentsAndDiacriticsInInput) &&
        !keepAccentsAndDiacriticsInOutput)
    {
        if (tl_accentsConverter) {
            tl_accentsConverter->transliterate(icuString);
            output = QString(reinterpret_cast<const QChar*>(icuString.getBuffer()), icuString.length());
        }
    }

    return output;
}


// Official romanisation of the countries whose Cyrillic does not read the Russian way: Bulgarian
// "Поща" is "Poshta", not "Poshcha". Same rules as OsmAnd-shared KRegionalTransliteration.
namespace
{
    typedef bool (*ContextRule)(const QString& text, int i, QChar lower, QString& latin);

    struct RegionalRules
    {
        QHash<QChar, QString> letters;
        ContextRule context;
    };

    // Pairs "letter latin ...", where "-" means the letter is dropped
    QHash<QChar, QString> parseLetters(const QString& pairs)
    {
        const auto items = pairs.split(QLatin1Char(' '), QString::SkipEmptyParts);
        QHash<QChar, QString> letters;
        for (int k = 0; k + 1 < items.size(); k += 2)
            letters.insert(items[k][0], items[k + 1] == QLatin1String("-") ? QString() : items[k + 1]);
        return letters;
    }

    inline bool isApostrophe(const QChar c)
    {
        return c == QLatin1Char('\'') || c == QChar(0x2019) || c == QChar(0x02BC);
    }

    inline bool isWordPart(const QChar c)
    {
        return c.isLetter() || isApostrophe(c);
    }

    inline bool isWordStart(const QString& text, const int i)
    {
        return i == 0 || !isWordPart(text[i - 1]);
    }

    inline bool isWordEnd(const QString& text, const int i)
    {
        return i + 1 == text.length() || !isWordPart(text[i + 1]);
    }

    inline bool isBetweenLetters(const QString& text, const int i)
    {
        return i > 0 && i + 1 < text.length() && text[i - 1].isLetter() && text[i + 1].isLetter();
    }

    bool noContext(const QString&, int, QChar, QString&)
    {
        return false;
    }

    bool bulgarianContext(const QString& text, const int i, const QChar lower, QString& latin)
    {
        // -ия at the end of a word is -ia: София is Sofia
        if (lower == QChar(0x044F) && i > 0 && text[i - 1].toLower() == QChar(0x0438) && isWordEnd(text, i))
        {
            latin = QStringLiteral("a");
            return true;
        }
        return false;
    }

    bool ukrainianContext(const QString& text, const int i, const QChar lower, QString& latin)
    {
        if (isApostrophe(lower))
        {
            if (!isBetweenLetters(text, i))
                return false;
            latin = QString();
            return true;
        }
        // зг is zgh
        if (lower == QChar(0x0433) && i > 0 && text[i - 1].toLower() == QChar(0x0437))
        {
            latin = QStringLiteral("gh");
            return true;
        }
        if (!isWordStart(text, i))
            return false;
        switch (lower.unicode())
        {
            case 0x0454: latin = QStringLiteral("ye"); return true; // є
            case 0x0457: latin = QStringLiteral("yi"); return true; // ї
            case 0x0439: latin = QStringLiteral("y"); return true;  // й
            case 0x044E: latin = QStringLiteral("yu"); return true; // ю
            case 0x044F: latin = QStringLiteral("ya"); return true; // я
            default: return false;
        }
    }

    bool belarusianContext(const QString& text, const int i, const QChar lower, QString& latin)
    {
        if (isApostrophe(lower))
        {
            if (!isBetweenLetters(text, i))
                return false;
            latin = QString();
            return true;
        }
        static const QString iotated = QStringLiteral("еёюя");
        static const QString iotatedLatin = QStringLiteral("eoua");
        static const QString beforeIotated = QStringLiteral("аеёіоуыэюяўь'’ʼ");
        const int iotatedIndex = iotated.indexOf(lower);
        if (iotatedIndex >= 0 && (isWordStart(text, i) || beforeIotated.contains(text[i - 1].toLower())))
        {
            latin = QLatin1Char('j') + iotatedLatin[iotatedIndex];
            return true;
        }
        static const QString soft = QStringLiteral("злнсц");
        static const QString softLatin = QStringLiteral("źĺńść");
        const int softIndex = soft.indexOf(lower);
        if (softIndex >= 0 && i + 1 < text.length() && text[i + 1].toLower() == QChar(0x044C))
        {
            latin = softLatin[softIndex];
            return true;
        }
        return false;
    }

    // "Щ" is "Sht" in "Щастливо" and "SHT" in "ЩАСТЛИВО"
    QString upperCase(const QString& latin, const QString& text, const int i)
    {
        if (latin.length() <= 1)
            return latin.toUpper();
        bool allCaps;
        if (i + 1 < text.length() && text[i + 1].isLetter())
            allCaps = text[i + 1].isUpper();
        else
            allCaps = i > 0 && text[i - 1].isUpper();
        return allCaps ? latin.toUpper() : latin.left(1).toUpper() + latin.mid(1);
    }

    const RegionalRules* rulesForRegion(const QString& region)
    {
        static const QList<QPair<QString, RegionalRules>> countries = {
            { QStringLiteral("bulgaria"), { parseLetters(QStringLiteral(
                "а a б b в v г g д d е e ж zh з z и i й y к k л l м m н n о o п p р r с s т t "
                "у u ф f х h ц ts ч ch ш sh щ sht ъ a ь y ю yu я ya")), bulgarianContext } },
            { QStringLiteral("ukraine"), { parseLetters(QStringLiteral(
                "а a б b в v г h ґ g д d е e є ie ж zh з z и y і i ї i й i к k л l м m н n о o "
                "п p р r с s т t у u ф f х kh ц ts ч ch ш sh щ shch ь - ю iu я ia")), ukrainianContext } },
            { QStringLiteral("belarus"), { parseLetters(QStringLiteral(
                "а a б b в v г h ґ g д d е ie ё io ж ž з z і i й j к k л l м m н n о o п p р r "
                "с s т t у u ў ŭ ф f х ch ц c ч č ш š ы y ь - э e ю iu я ia")), belarusianContext } },
            { QStringLiteral("serbia"), { parseLetters(QStringLiteral(
                "а a б b в v г g д d ђ đ е e ж ž з z и i ј j к k л l љ lj м m н n њ nj о o п p "
                "р r с s т t ћ ć у u ф f х h ц c ч č џ dž ш š")), noContext } },
            { QStringLiteral("macedonia"), { parseLetters(QStringLiteral(
                "а a б b в v г g д d ѓ gj е e ж zh з z ѕ dz и i ј j к k л l љ lj м m н n њ nj "
                "о o п p р r с s т t ќ kj у u ф f х h ц c ч ch џ dzh ш sh")), noContext } },
        };
        if (region.isEmpty())
            return nullptr;
        const int start = region.lastIndexOf(QLatin1Char('/')) + 1;
        for (const auto& country : countries)
        {
            const int end = start + country.first.length();
            if (region.midRef(start, country.first.length()).compare(country.first, Qt::CaseInsensitive) == 0 &&
                (end == region.length() || region[end] == QLatin1Char('_') || region[end] == QLatin1Char('.')))
            {
                return &country.second;
            }
        }
        return nullptr;
    }
}

OSMAND_CORE_API QString OSMAND_CORE_CALL OsmAnd::ICU::transliterateToLatinForRegion(
    const QString& input,
    const QString& region)
{
    const auto rules = rulesForRegion(region);
    if (!rules)
        return transliterateToLatin(input);

    QString output;
    output.reserve(input.length() + 8);
    QString latin;
    for (int i = 0; i < input.length(); i++)
    {
        const auto c = input[i];
        const auto lower = c.toLower();
        if (!rules->context(input, i, lower, latin))
        {
            const auto citLetter = rules->letters.constFind(lower);
            if (citLetter == rules->letters.cend())
            {
                output.append(c);
                continue;
            }
            latin = *citLetter;
        }
        output.append(c == lower ? latin : upperCase(latin, input, i));
    }
    // letters the country rules do not have, and other scripts, as before
    return transliterateToLatin(output);
}

namespace
{
    const QStringList noFallbackLanguages;
    const QStringList chineseFallbackLanguages = { QStringLiteral("zh-hans"), QStringLiteral("zh-hant") };
    const QStringList chineseVariantFallbackLanguages = { QStringLiteral("zh") };
}

OSMAND_CORE_API const QStringList& OSMAND_CORE_CALL OsmAnd::ICU::getFallbackLanguages(const QString& lang)
{
    if (!lang.startsWith(QLatin1String("zh")))
        return noFallbackLanguages;
    if (lang.length() == 2)
        return chineseFallbackLanguages;
    if (lang == QLatin1String("zh-hans") || lang == QLatin1String("zh-hant"))
        return chineseVariantFallbackLanguages;
    return noFallbackLanguages;
}

OSMAND_CORE_API QVector<int> OSMAND_CORE_CALL OsmAnd::ICU::getTextWrapping(
    const QString& input,
    const int maxCharsPerLine,
    const int maxLines /*= 0*/)
{
    assert(maxCharsPerLine > 0);
    QVector<int> result;
    UErrorCode icuError = U_ZERO_ERROR;
    bool ok = true;
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!ensureIcuInitializedLocked() || g_pIcuLineBreakIterator == nullptr)
        return (result << 0);

    // Create break iterator
    const auto pBreakIterator = g_pIcuLineBreakIterator->clone();
    if (pBreakIterator == nullptr || U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        if (pBreakIterator != nullptr)
            delete pBreakIterator;
        return (result << 0);
    }

    // Set text for breaking
    pBreakIterator->setText(UnicodeString(reinterpret_cast<const UChar*>(input.unicode()), input.length()));

    auto cursor = 0;
    while(ok && cursor < input.length())
    {
        if (maxLines > 0 && result.size() > maxLines)
            break;
        // Get next desired breaking position
        auto lookAheadCursor = cursor + maxCharsPerLine;
        if (lookAheadCursor >= input.length())
            break;

        // If look-ahead cursor is still in bounds of input, and is pointing to:
        //  - control character
        //  - space character
        //  - non-spacing mark
        // then move forward until a valuable character is found
        while(lookAheadCursor < input.length())
        {
            const auto c = static_cast<UChar>(input[lookAheadCursor].unicode());
            if (!u_isspace(c) && u_charType(c) != U_CONTROL_CHAR && u_charType(c) != U_NON_SPACING_MARK)
                break;
            lookAheadCursor++;
        }

        // Now locate last legal line-break at or before the look-ahead cursor
        const auto lastBreak = pBreakIterator->preceding(lookAheadCursor + 1);

        // If last legal line-break wasn't found since current cursor, perform a hard-break
        if (lastBreak <= cursor)
        {
            result.push_back(lookAheadCursor);
            cursor = lookAheadCursor;
            continue;
        }

        // Otherwise a legal line-break was found, so move there and find next valuable character
        // and place line start there
        cursor = lastBreak;
        while(cursor < input.length())
        {
            const auto c = static_cast<UChar>(input[cursor].unicode());
            if (!u_isspace(c) && u_charType(c) != U_CONTROL_CHAR && u_charType(c) != U_NON_SPACING_MARK)
                break;
            cursor++;
        }
        result.push_back(cursor);
    }
    if (result.isEmpty() || result.first() != 0)
        result.prepend(0);

    if (pBreakIterator != nullptr)
        delete pBreakIterator;

    if (!ok)
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return (result << 0);
    }
    return result;
}

OSMAND_CORE_API QVector<QStringRef> OSMAND_CORE_CALL OsmAnd::ICU::getTextWrappingRefs(
    const QString& input,
    const int maxCharsPerLine,
    const int maxLines /*= 0*/)
{
    QVector<QStringRef> result;
    const auto lineStartIndices = getTextWrapping(input, maxCharsPerLine, maxLines);
    result.reserve(lineStartIndices.size());
    auto lastStartIndex = lineStartIndices[0];
    int linesCount = 0;
    for(auto idx = 1, count = lineStartIndices.size(); idx < count; idx++)
    {
        auto startIndex = lineStartIndices[idx];
        result.push_back(input.midRef(lastStartIndex, startIndex - lastStartIndex));
        lastStartIndex = startIndex;
        linesCount++;
        if (maxLines > 0 && linesCount == maxLines)
            break;
    }
    if (maxLines <= 0 || linesCount < maxLines)
        result.push_back(input.midRef(lastStartIndex));
    
    return result;
}

OSMAND_CORE_API QStringList OSMAND_CORE_CALL OsmAnd::ICU::wrapText(
    const QString& input,
    const int maxCharsPerLine,
    const int maxLines /*= 0*/)
{
    QStringList result;
    const auto lineStartIndices = getTextWrapping(input, maxCharsPerLine, maxLines);
    auto lastStartIndex = lineStartIndices[0];
    int linesCount = 0;
    for(auto idx = 1, count = lineStartIndices.size(); idx < count; idx++)
    {
        auto startIndex = lineStartIndices[idx];
        result.push_back(input.mid(lastStartIndex, startIndex - lastStartIndex));
        lastStartIndex = startIndex;
        linesCount++;
        if (maxLines > 0 && linesCount == maxLines)
            break;
    }
    if (maxLines <= 0 || linesCount < maxLines)
        result.push_back(input.mid(lastStartIndex));

    return result;
}

OSMAND_CORE_API QString OSMAND_CORE_CALL OsmAnd::ICU::stripAccentsAndDiacritics(const QString& input)
{
    // WARNING ! Very slow. Use only for single call
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!initThreadLocalTransliteratorsLocked() || !tl_accentsConverter)
        return input;

    // Remove accents and diacritics
    UnicodeString icuString(reinterpret_cast<const UChar*>(input.unicode()), input.length());
    tl_accentsConverter->transliterate(icuString);
    return QString(reinterpret_cast<const QChar*>(icuString.getBuffer()), icuString.length());
}

OSMAND_CORE_API QString OSMAND_CORE_CALL OsmAnd::ICU::stripDiacritics(const QString& input)
{
    if (input.isEmpty())
        return input;

    const int len = input.length();
    bool needsProcessing = false;
    for (int i = 0; i < len; )
    {
        const auto currentChar = input.at(i);
        uint codePoint = currentChar.unicode();
        int step = 1;
        if (currentChar.isHighSurrogate() && i + 1 < len && input.at(i + 1).isLowSurrogate())
        {
            codePoint = QChar::surrogateToUcs4(currentChar, input.at(i + 1));
            step = 2;
        }

        if ((codePoint <= 0xFFFF && s_isUnsafeChar.test(codePoint)) ||
            (codePoint > 0xFFFF && QChar::category(codePoint) == QChar::Mark_NonSpacing))
        {
            needsProcessing = true;
            break;
        }

        i += step;
    }

    if (!needsProcessing)
    {
        return input;
    }

    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!g_icuInitialized || !g_pIcuNFDNormalizer || !g_pIcuNFCNormalizer)
        return input;

    UErrorCode status = U_ZERO_ERROR;
    UnicodeString source(reinterpret_cast<const UChar*>(input.unicode()), input.length());
    tl_stripDiacriticsDecomposed.remove();
    g_pIcuNFDNormalizer->normalize(source, tl_stripDiacriticsDecomposed, status);
    if (U_FAILURE(status))
        return input;

    tl_stripDiacriticsFiltered.remove();
    for (int32_t i = 0; i < tl_stripDiacriticsDecomposed.length(); )
    {
        const auto codePoint = tl_stripDiacriticsDecomposed.char32At(i);
        i += U16_LENGTH(codePoint);
        if (QChar::category(static_cast<uint>(codePoint)) != QChar::Mark_NonSpacing)
            tl_stripDiacriticsFiltered.append(codePoint);
    }

    status = U_ZERO_ERROR;
    tl_stripDiacriticsComposed.remove();
    g_pIcuNFCNormalizer->normalize(tl_stripDiacriticsFiltered, tl_stripDiacriticsComposed, status);
    if (U_FAILURE(status))
        return input;

    return QString(reinterpret_cast<const QChar*>(tl_stripDiacriticsComposed.getBuffer()), tl_stripDiacriticsComposed.length());
}

UnicodeString qStrToUniStr(QString input)
{
    UnicodeString icuString(reinterpret_cast<const UChar*>(input.unicode()), input.length());
    return icuString;
}

bool isSpace(UChar c)
{
    return !u_isalnum(c);
}

bool isWordStart(const UnicodeString& searchIn, int index, const UnicodeString& part)
{
    if (!isSpace(searchIn.charAt(index - 1)))
    {
        return false;
    }

    UChar current = searchIn.charAt(index);
    if (!isSpace(current))
    {
        return true;
    }
    // 0x002D '-'
    return (current == 0x002D && part.length() > 1 && part.charAt(0) == 0x002D && u_isdigit(part.charAt(1)));
}

OSMAND_CORE_API bool OSMAND_CORE_CALL OsmAnd::ICU::cmatches(const QString& _base, const QString& _part, StringMatcherMode _mode)
{
    switch (_mode)
    {
        case StringMatcherMode::CHECK_CONTAINS:
            return ccontains(_base, _part);
        case StringMatcherMode::CHECK_EQUALS_FROM_SPACE:
            return cstartsWith(_base, _part, true, true, true);
        case StringMatcherMode::CHECK_STARTS_FROM_SPACE:
            return cstartsWith(_base, _part, true, true, false);
        case StringMatcherMode::CHECK_STARTS_FROM_SPACE_NOT_BEGINNING:
            return cstartsWith(_base, _part, false, true, false);
        case StringMatcherMode::CHECK_ONLY_STARTS_WITH:
            return cstartsWith(_base, _part, true, false, false);
        case StringMatcherMode::CHECK_EQUALS:
            return cstartsWith(_base, _part, false, false, true);
        case StringMatcherMode::MULTISEARCH:
            return cstartsWith(_part, _base, true, true, true);
        default:
            return false;
    }
}
OSMAND_CORE_API bool OSMAND_CORE_CALL OsmAnd::ICU::ccontains(const QString& _base, const QString& _part)
{
    UErrorCode icuError = U_ZERO_ERROR;
    bool result = false;
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!ensureIcuInitializedLocked())
        return false;
    const auto collator = getThreadSafeCollator();
    if (collator == nullptr || U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return false;
    }
    else
    {
        UnicodeString baseString = qStrToUniStr(_base);
        UnicodeString partString = qStrToUniStr(_part);
        
        if (baseString.length() <= partString.length())
            return collator->equals(baseString, partString);
        
        for (int pos = 0; pos <= baseString.length() - partString.length() + 1; pos++)
        {
            UnicodeString temp = baseString.tempSubString(pos, baseString.length());
            
            for (int length = temp.length(); length >= 0; length--)
            {
                UnicodeString temp2 = temp.tempSubString(0, length);
                if (collator->equals(temp2, partString))
                {
                    result = true;
                    break;
                }
            }
            if (result)
                break;
        }
    }
    return result;
}
OSMAND_CORE_API bool OSMAND_CORE_CALL OsmAnd::ICU::cstartsWith(const QString& _searchInParam, const QString& _theStart,
                                                  bool checkBeginning, bool checkSpaces, bool equals)
{
    // Normalize before acquiring icuResourcesLock: alignChars() calls stripDiacritics(),
    // which acquires the same non-recursive lock.
    QString searchInParam = OsmAnd::CollatorStringMatcher::lowercaseAndAlignChars(_searchInParam);
    QString theStartParam = OsmAnd::SearchAlgorithms::alignChars(_theStart);

    UErrorCode icuError = U_ZERO_ERROR;
    bool result = false;
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!ensureIcuInitializedLocked())
        return false;
    const auto collator = getThreadSafeCollator();
    if (collator == nullptr || U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return false;
    }
    else
    {
        // FUTURE: This is not effective code, it runs on each comparision
        // It would be more efficient to normalize all strings in file and normalize search string before collator
        UnicodeString searchIn = qStrToUniStr(searchInParam.replace("-", " "));
        UnicodeString theStart = qStrToUniStr(theStartParam.replace("-", " "));

        int startLength = theStart.length();
        int serchInLength = searchIn.length();
        
        if (startLength == 0)
        {
            result = true;
        }
        // this is not correct without (lowercaseAndAlignChars) because of Auhofstrasse != Auhofstraße
        if (startLength > serchInLength)
        {
            result = false;
        }
        
        if (checkBeginning)
        {
            bool starts = collator->equals(searchIn.tempSubString(0, startLength), theStart);
            if (starts)
            {
                if (equals)
                {
                    if (startLength == serchInLength || isSpace(searchIn.charAt(startLength)))
                    {
                        result = true;
                    }
                }
                else
                {
                    result = true;
                }
            }
        }
        
        if (!result && checkSpaces)
        {
            for (int i = 1; i <= serchInLength - startLength; i++)
            {
                if (isWordStart(searchIn, i, theStart))
                {
                    if (collator->equals(searchIn.tempSubString(i, startLength), theStart))
                    {
                        if (equals)
                        {
                            if (i + startLength == serchInLength || isSpace(searchIn.charAt(i + startLength)))
                            {
                                result = true;
                                break;
                            }
                        }
                        else
                        {
                            result = true;
                            break;
                        }
                    }
                }
            }
        }
        if (!checkBeginning && !checkSpaces && equals)
            result = collator->equals(searchIn, theStart);
    }
    
    return result;
}

static constexpr uint16_t emptySearchText = 0;

OSMAND_CORE_API OsmAnd::ICU::MatchResult OSMAND_CORE_CALL OsmAnd::ICU::equalsAtAny(
    const QString& locale, const uint16_t* base, int baseLength, const uint16_t* part, int partLength, int length, const int32_t* offsets, int count)
{
    if (baseLength < 0 || partLength < 0 || (!base && baseLength) || (!part && partLength) ||
        length < 0 || length > baseLength || count < 0 || (!offsets && count))
        return MatchResult::Unavailable;
    for (int i = 0; i < count; ++i)
    {
        if (offsets[i] < 0 || offsets[i] > baseLength - length)
            return MatchResult::Unavailable;
    }
    if (!base) base = &emptySearchText;
    if (!part) part = &emptySearchText;
    QReadLocker locker(&icuResourcesLock);
    const auto collator = g_icuInitialized ? getThreadSafeCollator(locale) : nullptr;
    if (!collator)
        return MatchResult::Unavailable;
    UErrorCode status = U_ZERO_ERROR;
    for (int i = 0; i < count; ++i)
    {
        const int start = offsets[i];
        const auto result = collator->compare(base + start, length, part, partLength, status);
        if (U_FAILURE(status))
            return MatchResult::Unavailable;
        if (result == UCOL_EQUAL)
            return MatchResult::Match;
    }
    return MatchResult::NoMatch;
}

OSMAND_CORE_API OsmAnd::ICU::MatchResult OSMAND_CORE_CALL OsmAnd::ICU::containsAligned(
    const QString& locale, const uint16_t* base, int baseLength, const uint16_t* part, int partLength)
{
    if (baseLength < 0 || partLength < 0 || (!base && baseLength) || (!part && partLength))
        return MatchResult::Unavailable;
    if (!base) base = &emptySearchText;
    QReadLocker locker(&icuResourcesLock);
    const auto collator = g_icuInitialized ? getThreadSafeCollator(locale) : nullptr;
    if (!collator)
        return MatchResult::Unavailable;
    if (partLength == 0)
        return MatchResult::Match;
    UErrorCode status = U_ZERO_ERROR;
    const int last = baseLength <= partLength ? 0 : baseLength - partLength + 1;
    for (int64_t start = 0; start <= last; ++start)
    {
        const int remaining = static_cast<int>(baseLength - start);
        const auto longest = remaining / 2 < partLength ? remaining : 2 * partLength;
        const auto shortest = baseLength <= partLength ? remaining : 0;
        for (int len = longest; len >= shortest; --len)
        {
            const auto result = collator->compare(base + start, len, part, partLength, status);
            if (U_FAILURE(status))
                return MatchResult::Unavailable;
            if (result == UCOL_EQUAL)
                return MatchResult::Match;
        }
    }
    return MatchResult::NoMatch;
}

OSMAND_CORE_API int OSMAND_CORE_CALL OsmAnd::ICU::ccompare(const QString& _s1, const QString& _s2)
{
    UErrorCode icuError = U_ZERO_ERROR;
    int result = 0;
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!ensureIcuInitializedLocked())
        return result;
    const auto collator = getThreadSafeCollator();
    if (collator == nullptr || U_FAILURE(icuError))
    {
        LogPrintf(LogSeverityLevel::Error, "ICU error: %d", icuError);
        return result;
    }
    else
    {
        UnicodeString s1 = qStrToUniStr(_s1);
        UnicodeString s2 = qStrToUniStr(_s2);
        result = collator->compare(s1, s2);
    }
    return result;
}

OSMAND_CORE_API QString OSMAND_CORE_CALL OsmAnd::ICU::toNFC(const QString& s)
{
    QReadLocker icuReadLocker(&icuResourcesLock);
    if (!g_icuInitialized || !g_pIcuNFCNormalizer)
        return s;
    UErrorCode status = U_ZERO_ERROR;
    UnicodeString input = qStrToUniStr(s);
    UnicodeString output = g_pIcuNFCNormalizer->normalize(input, status);
    return QString(reinterpret_cast<const QChar*>(output.getBuffer()), output.length());
}
