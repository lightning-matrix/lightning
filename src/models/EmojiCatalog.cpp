#include "models/EmojiCatalog.h"

#include "app/SettingsManager.h"
#include "app/GuiStallTracer.h"

#include <QFile>
#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSet>
#include <QTextBoundaryFinder>

#include <algorithm>
#include <array>

Q_LOGGING_CATEGORY(lcEmoji, "matrix.emoji")

namespace {
constexpr int kMaximumSearchResults = 512;
const QStringList kCategories = {
    QStringLiteral("Recently Used"),
    QStringLiteral("Smileys & Emotion"),
    QStringLiteral("People & Body"),
    QStringLiteral("Animals & Nature"),
    QStringLiteral("Food & Drink"),
    QStringLiteral("Travel & Places"),
    QStringLiteral("Activities"),
    QStringLiteral("Objects"),
    QStringLiteral("Symbols"),
    QStringLiteral("Flags"),
};
}

EmojiCatalog::EmojiCatalog(SettingsManager *settings, QObject *parent)
    : QAbstractListModel(parent), m_settings(settings)
{
    load();
    if (m_category == kCategories.constFirst() && !hasResolvableRecents()
        && kCategories.size() > 1) {
        m_category = kCategories.at(1);
    }
    rebuild();
}

bool EmojiCatalog::hasResolvableRecents() const
{
    if (!m_settings)
        return false;
    const QStringList recents = m_settings->recentEmoji();
    for (const QString &emoji : recents) {
        if (indexOf(emoji) >= 0)
            return true;
    }
    return false;
}

void EmojiCatalog::load()
{
    QFile file(QStringLiteral(":/qt/qml/MatrixClient/data/emoji-catalog.tsv"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qCCritical(lcEmoji) << "local emoji catalogue unavailable" << file.errorString();
        return;
    }
    QSet<QString> duplicates;
    while (!file.atEnd()) {
        QString line = QString::fromUtf8(file.readLine());
        while (line.endsWith(QLatin1Char('\n')) || line.endsWith(QLatin1Char('\r')))
            line.chop(1);
        // Comments are "# " lines. A bare '#' prefix is data: the keycap
        // sequence #️⃣ ('#' U+FE0F U+20E3) starts with it.
        if (line.isEmpty() || line.startsWith(QLatin1String("# ")))
            continue;
        const QStringList fields = line.split(QLatin1Char('\t'), Qt::KeepEmptyParts);
        if (fields.size() != 6 || fields[0].isEmpty() || fields[1].isEmpty()
            || !kCategories.contains(fields[3]) || m_byEmoji.contains(fields[0])) {
            if (!fields.isEmpty() && m_byEmoji.contains(fields[0]))
                duplicates.insert(fields[0]);
            continue;
        }
        Entry entry{fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], {}, false};
        entry.searchKey = (entry.name + QLatin1Char(' ') + entry.keywords
                           + QLatin1Char(' ') + entry.category).toCaseFolded();
        entry.searchKey.replace(QLatin1Char('_'), QLatin1Char(' '));
        entry.searchKey.replace(QLatin1Char(':'), QLatin1Char(' '));
        if (entry.searchKey.contains(QLatin1String("technologist")))
            entry.searchKey += QStringLiteral(" developer coder programmer");
        entry.foldedName = entry.name.toCaseFolded();
        entry.foldedWords =
            entry.foldedName.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        entry.foldedAliases = entry.keywords.isEmpty()
            ? QStringList()
            : entry.keywords.toCaseFolded().split(QLatin1Char(' '),
                                                  Qt::SkipEmptyParts);
        const int index = m_entries.size();
        m_byEmoji.insert(entry.emoji, index);
        m_variants[entry.baseEmoji].append(index);
        m_entries.append(std::move(entry));
    }
    for (auto it = m_variants.cbegin(); it != m_variants.cend(); ++it) {
        if (it.value().size() > 1) {
            for (int index : it.value())
                m_entries[index].hasSkinTones = true;
        }
    }
    for (int i = 0; i < m_entries.size(); ++i) {
        const Entry &entry = m_entries.at(i);
        if (entry.emoji == entry.baseEmoji)
            m_categoryBuckets[entry.category].append(i);
    }
    for (int i = 0; i < m_entries.size(); ++i) {
        QString stripped = m_entries.at(i).emoji;
        stripped.remove(QChar(0xFE0F));
        if (!stripped.isEmpty() && !m_sequencesNoVs16.contains(stripped))
            m_sequencesNoVs16.insert(stripped, i);
    }
    for (int i = 0; i < m_entries.size(); ++i) {
        const Entry &entry = m_entries.at(i);
        if (entry.emoji != entry.baseEmoji || entry.keywords.isEmpty())
            continue;
        const QStringList aliases =
            entry.keywords.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString &alias : aliases) {
            const QString key = alias.toCaseFolded();
            if (!key.isEmpty() && !m_aliasToIndex.contains(key))
                m_aliasToIndex.insert(key, i);
        }
    }
    qCInfo(lcEmoji) << "loaded local" << dataVersion() << "catalogue:"
                    << m_entries.size() << "sequences; duplicates ignored:"
                    << duplicates.size();
}

int EmojiCatalog::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_visible.size();
}

QVariant EmojiCatalog::data(const QModelIndex &modelIndex, int role) const
{
    if (!modelIndex.isValid() || modelIndex.row() < 0 || modelIndex.row() >= m_visible.size())
        return {};
    const Entry &entry = m_entries[m_visible[modelIndex.row()]];
    switch (role) {
    case EmojiRole: return entry.emoji;
    case NameRole: return entry.name;
    case KeywordsRole: return entry.keywords;
    case CategoryRole: return entry.category;
    case BaseEmojiRole: return entry.baseEmoji;
    case HasSkinTonesRole: return entry.hasSkinTones;
    case ToneVariantRole: return entry.tone;
    case AccessibleLabelRole: return entry.name;
    default: return {};
    }
}

QHash<int, QByteArray> EmojiCatalog::roleNames() const
{
    return {{EmojiRole, "emoji"}, {NameRole, "name"}, {KeywordsRole, "keywords"},
            {CategoryRole, "category"}, {BaseEmojiRole, "baseEmoji"},
            {HasSkinTonesRole, "hasSkinTones"}, {ToneVariantRole, "toneVariant"},
            {AccessibleLabelRole, "accessibleLabel"}};
}

QStringList EmojiCatalog::categories() const { return kCategories; }

void EmojiCatalog::setSearchText(const QString &text)
{
    if (m_searchText == text)
        return;
    m_searchText = text;
    Q_EMIT searchTextChanged();
    rebuild();
}

void EmojiCatalog::prepareForPickerOpen(const QString &category)
{
    const bool clearSearch = !m_searchText.isEmpty();
    const bool switchCategory = !category.isEmpty()
        && kCategories.contains(category) && m_category != category;
    if (!clearSearch && !switchCategory)
        return;
    m_searchText.clear();
    if (switchCategory)
        m_category = category;
    if (clearSearch)
        Q_EMIT searchTextChanged();
    if (switchCategory)
        Q_EMIT categoryChanged();
    rebuild();
}

void EmojiCatalog::setCategory(const QString &category)
{
    if (!kCategories.contains(category) || m_category == category)
        return;
    m_category = category;
    Q_EMIT categoryChanged();
    rebuild();
}

void EmojiCatalog::rebuild()
{
    stalltrace::Scope stallScope("unicode-search");
    const bool trace = qEnvironmentVariableIntValue("LIGHTNING_PACKS_TRACE") == 1;
    QElapsedTimer timer;
    if (trace) timer.start();
    beginResetModel();
    m_visible.clear();
    const QString query = m_searchText.trimmed().toCaseFolded();
    const QStringList words = query.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (query.isEmpty() && m_category == QLatin1String("Recently Used")) {
        if (m_settings) {
            for (const QString &emoji : m_settings->recentEmoji()) {
                const int index = indexOf(emoji);
                if (index >= 0)
                    m_visible.append(index);
            }
        }
    } else if (query.isEmpty()) {
        m_visible = m_categoryBuckets.value(m_category);
    } else {
        const QString needle = words.join(QLatin1Char(' '));
        std::array<QList<int>, kUnranked + 1> ranked;
        for (int i = 0; i < m_entries.size(); ++i) {
            const Entry &entry = m_entries[i];
            if (entry.emoji != entry.baseEmoji)
                continue;
            bool matches = true;
            for (const QString &word : words) {
                if (!entry.searchKey.contains(word)) { matches = false; break; }
            }
            if (!matches) continue;
            ranked[matchRank(entry, needle)].append(i);
        }
        for (const QList<int> &tier : ranked)
            m_visible += tier;
        if (m_visible.size() > kMaximumSearchResults)
            m_visible.resize(kMaximumSearchResults);
    }
    endResetModel();
    Q_EMIT countChanged();
    if (trace)
        qCInfo(lcEmoji).nospace() << "packs_trace phase=unicode_search entries="
            << m_entries.size() << " results=" << m_visible.size()
            << " query_chars=" << query.size() << " ms=" << timer.elapsed();
}

int EmojiCatalog::indexOf(const QString &emoji) const
{
    const auto it = m_byEmoji.constFind(emoji);
    return it == m_byEmoji.cend() ? -1 : it.value();
}

bool EmojiCatalog::isKnownEmojiCluster(const QString &cluster) const
{
    if (m_byEmoji.contains(cluster))
        return true;
    QString stripped = cluster;
    stripped.remove(QChar(0xFE0F));
    return !stripped.isEmpty() && m_sequencesNoVs16.contains(stripped);
}

int EmojiCatalog::emojiOnlySequenceCount(const QString &text) const
{
    if (text.isEmpty() || m_entries.isEmpty())
        return 0;
    if (text.size() > 256)
        return 0;
    int count = 0;
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, text);
    const int size = text.size();
    int start = 0;
    while (start < size) {
        finder.setPosition(start);
        int end = int(finder.toNextBoundary());
        if (end <= start)
            end = size;
        const QString cluster = text.mid(start, end - start);
        start = end;
        bool whitespace = true;
        for (const QChar &c : cluster) {
            if (!c.isSpace()) {
                whitespace = false;
                break;
            }
        }
        if (whitespace)
            continue;
        if (!isKnownEmojiCluster(cluster))
            return 0;
        if (count < 4)
            ++count;
    }
    return count;
}

QString EmojiCatalog::sanitizeTextReaction(const QString &raw)
{
    qsizetype begin = 0;
    qsizetype end = raw.size();
    while (begin < end && raw.at(begin).category() == QChar::Separator_Space)
        ++begin;
    while (end > begin && raw.at(end - 1).category() == QChar::Separator_Space)
        --end;
    if (begin >= end)
        return {};
    const QString trimmed = raw.mid(begin, end - begin);
    if (trimmed.startsWith(QLatin1String("mxc://")))
        return {};
    for (qsizetype i = 0; i < trimmed.size(); ) {
        const QChar c = trimmed.at(i);
        if (c.isHighSurrogate()) {
            if (i + 1 >= trimmed.size() || !trimmed.at(i + 1).isLowSurrogate())
                return {};
            i += 2;
            continue;
        }
        if (c.isLowSurrogate())
            return {};
        const auto cat = c.category();
        const char16_t u = c.unicode();
        if (cat == QChar::Other_Control || cat == QChar::Separator_Line
            || cat == QChar::Separator_Paragraph
            || u == 0x061C || u == 0x200E || u == 0x200F
            || (u >= 0x202A && u <= 0x202E)
            || (u >= 0x2066 && u <= 0x2069)) {
            return {};
        }
        ++i;
    }
    int codePoints = 0;
    qsizetype cut = trimmed.size();
    for (qsizetype i = 0; i < trimmed.size(); ) {
        const qsizetype step = trimmed.at(i).isHighSurrogate() ? 2 : 1;
        if (codePoints == kMaxTextReactionChars) {
            cut = i;
            break;
        }
        ++codePoints;
        i += step;
    }
    if (cut < trimmed.size()) {
        // Only inspect a small window around the cut so huge pastes stay bounded.
        const QString head =
            trimmed.left(qMin<qsizetype>(trimmed.size(), cut + 32));
        QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, head);
        finder.setPosition(int(cut));
        if (!finder.isAtBoundary()) {
            const qsizetype prev = finder.toPreviousBoundary();
            if (prev >= 0)
                cut = prev;
        }
    }
    QString out = trimmed.left(cut);
    while (!out.isEmpty() && out.back().category() == QChar::Separator_Space)
        out.chop(1);
    return out;
}

bool EmojiCatalog::contains(const QString &emoji) const { return indexOf(emoji) >= 0; }

QString EmojiCatalog::nameFor(const QString &emoji) const
{
    // The longest catalogued sequence is well under this.
    if (emoji.isEmpty() || emoji.size() > 32)
        return {};
    int index = indexOf(emoji);
    QString key = emoji;
    key.remove(QChar(0xFE0F));
    if (index < 0)
        index = m_sequencesNoVs16.value(key, -1);
    if (index < 0) {
        // A skin-tone mix the catalogue does not list: name its base.
        for (char32_t tone = 0x1F3FB; tone <= 0x1F3FF; ++tone)
            key.remove(QString::fromUcs4(&tone, 1));
        index = m_sequencesNoVs16.value(key, -1);
    }
    return index < 0 ? QString() : m_entries.at(index).name;
}

QVariantList EmojiCatalog::variantsFor(const QString &baseEmoji) const
{
    QVariantList result;
    const auto indexes = m_variants.value(baseEmoji);
    for (int index : indexes) {
        const Entry &entry = m_entries[index];
        result.append(QVariantMap{{QStringLiteral("emoji"), entry.emoji},
                                  {QStringLiteral("name"), entry.name},
                                  {QStringLiteral("tone"), entry.tone}});
    }
    return result;
}

void EmojiCatalog::recordUse(const QString &emoji)
{
    if (!m_settings || !contains(emoji))
        return;
    m_settings->recordRecentEmoji(emoji);
    if (m_category == QLatin1String("Recently Used") && m_searchText.trimmed().isEmpty())
        rebuild();
    Q_EMIT recentEmojiChanged();
    Q_EMIT recentEmojiUsed(emoji);
}

void EmojiCatalog::adoptRecents(const QStringList &mru)
{
    if (!m_settings)
        return;
    QStringList valid;
    for (const QString &emoji : mru)
        if (contains(emoji))
            valid.append(emoji);
    if (valid == m_settings->recentEmoji())
        return;
    m_settings->setRecentEmoji(valid);
    if (m_category == QLatin1String("Recently Used") && m_searchText.trimmed().isEmpty())
        rebuild();
    Q_EMIT recentEmojiChanged();
}

void EmojiCatalog::clearRecent()
{
    if (!m_settings)
        return;
    m_settings->clearRecentEmoji();
    if (m_category == QLatin1String("Recently Used"))
        rebuild();
    Q_EMIT recentEmojiChanged();
}

QStringList EmojiCatalog::recentEmoji() const
{
    QStringList out;
    if (!m_settings)
        return out;
    for (const QString &emoji : m_settings->recentEmoji()) {
        if (contains(emoji))
            out.append(emoji);
    }
    return out;
}

QString EmojiCatalog::preferredTone() const
{
    return m_settings ? m_settings->preferredEmojiTone() : QString();
}

void EmojiCatalog::setPreferredTone(const QString &tone)
{
    if (!m_settings || preferredTone() == tone)
        return;
    m_settings->setPreferredEmojiTone(tone);
    Q_EMIT preferredToneChanged();
}

QString EmojiCatalog::toneAdjustedEmoji(const Entry &entry) const
{
    if (!entry.hasSkinTones)
        return entry.emoji;
    const QString tone = preferredTone();
    if (tone.isEmpty() || tone == QLatin1String("default"))
        return entry.emoji;
    for (int index : m_variants.value(entry.baseEmoji)) {
        if (m_entries.at(index).tone == tone)
            return m_entries.at(index).emoji;
    }
    return entry.emoji;
}

QVariantMap EmojiCatalog::completionRow(int index) const
{
    const Entry &entry = m_entries.at(index);
    QString shortcode;
    if (!entry.keywords.isEmpty()) {
        const QStringList aliases =
            entry.keywords.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (!aliases.isEmpty())
            shortcode = aliases.first();
    }
    if (shortcode.isEmpty()) {
        shortcode = entry.name.toCaseFolded();
        shortcode.replace(QRegularExpression(QStringLiteral("[^a-z0-9]+")),
                          QStringLiteral("_"));
        while (shortcode.startsWith(QLatin1Char('_')))
            shortcode.remove(0, 1);
        while (shortcode.endsWith(QLatin1Char('_')))
            shortcode.chop(1);
    }
    return QVariantMap{
        { QStringLiteral("kind"), QStringLiteral("unicode") },
        { QStringLiteral("emoji"), toneAdjustedEmoji(entry) },
        { QStringLiteral("name"), entry.name },
        { QStringLiteral("shortcode"), shortcode },
    };
}

int EmojiCatalog::matchRank(const Entry &entry, const QString &needle)
{
    const auto starts = [&needle](const QString &text) {
        return text.startsWith(needle);
    };
    const QStringList &aliases = entry.foldedAliases;
    if (entry.foldedName == needle || aliases.contains(needle))
        return 0;
    int rank = kUnranked;
    if (starts(entry.foldedName)
        || std::any_of(aliases.cbegin(), aliases.cend(), starts))
        rank = 1;
    else if (std::any_of(entry.foldedWords.cbegin(), entry.foldedWords.cend(), starts))
        rank = 2;
    else if (std::any_of(aliases.cbegin(), aliases.cend(), [&needle](const QString &alias) {
                 return alias.contains(needle);
             }))
        rank = 3;
    else
        return rank;
    QString slug = entry.foldedName;
    slug.replace(QLatin1Char(' '), QLatin1Char('_'));
    return slug == needle ? 0 : rank;
}

QVariantList EmojiCatalog::completionsForPrefix(const QString &prefix,
                                                int limit) const
{
    QVariantList out;
    const QString needle = prefix.trimmed().toCaseFolded();
    if (needle.isEmpty() || m_entries.isEmpty())
        return out;
    const int bound = limit > 0 ? limit : 12;
    const QStringList recents = m_settings ? m_settings->recentEmoji() : QStringList();

    struct Candidate { int index; int rank; int recentRank; };
    QList<Candidate> candidates;
    for (int i = 0; i < m_entries.size(); ++i) {
        const Entry &entry = m_entries.at(i);
        if (entry.emoji != entry.baseEmoji)
            continue;
        const int rank = matchRank(entry, needle);
        if (rank == kUnranked)
            continue;
        candidates.append({ i, rank, static_cast<int>(recents.indexOf(entry.emoji)) });
    }
    std::stable_sort(candidates.begin(), candidates.end(),
        [](const Candidate &a, const Candidate &b) {
            if (a.rank != b.rank)
                return a.rank < b.rank;
            const bool aRecent = a.recentRank >= 0;
            const bool bRecent = b.recentRank >= 0;
            if (aRecent != bRecent)
                return aRecent;
            if (aRecent && a.recentRank != b.recentRank)
                return a.recentRank < b.recentRank;
            return a.index < b.index;
        });
    for (const Candidate &c : candidates) {
        if (out.size() >= bound)
            break;
        out.append(completionRow(c.index));
    }
    return out;
}

QString EmojiCatalog::emojiForShortcode(const QString &code) const
{
    const QString needle = code.trimmed().toCaseFolded();
    if (needle.isEmpty())
        return {};
    const auto it = m_aliasToIndex.constFind(needle);
    if (it == m_aliasToIndex.cend())
        return {};
    return toneAdjustedEmoji(m_entries.at(it.value()));
}
