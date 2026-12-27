#include "media/TextFileController.h"

#include "matrix/MatrixClient.h"

#include <QStringConverter>
#include <QStringList>

#include <algorithm>

namespace textfile {

static bool unsafeDisplayControl(char16_t c)
{
    return c < 0x20 || (c >= 0x7f && c < 0xa0) || (c >= 0x2028 && c <= 0x202e)
        || (c >= 0x2066 && c <= 0x206f) || c == 0xfdd0 || c == 0xfdd1;
}

bool viewable(const QString &fileName, const QString &mimeType, qint64 size)
{
    if (size <= 0 || size > kMaxBytes)
        return false;
    const QString name = fileName.trimmed();
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot > 0 && dot < name.size() - 1) {
        static const QStringList extensions = {
            QStringLiteral("txt"), QStringLiteral("md"), QStringLiteral("json"),
            QStringLiteral("log"), QStringLiteral("csv"), QStringLiteral("vtt"),
            QStringLiteral("srt"),
        };
        return extensions.contains(name.mid(dot + 1).toLower());
    }
    static const QStringList types = {
        QStringLiteral("text/plain"), QStringLiteral("text/markdown"),
        QStringLiteral("application/json"), QStringLiteral("text/csv"),
        QStringLiteral("text/vtt"), QStringLiteral("application/x-subrip"),
    };
    return types.contains(mimeType.section(QLatin1Char(';'), 0, 0).trimmed().toLower());
}

Decoded decode(const QByteArray &bytes)
{
    Decoded out;
    QStringDecoder decoder(QStringConverter::Utf8, QStringConverter::Flag::Stateless);
    QString raw = decoder.decode(bytes);
    out.invalid = decoder.hasError();
    if (raw.startsWith(QChar(QChar::ByteOrderMark)))
        raw.remove(0, 1);
    if (raw.isEmpty())
        return out;

    out.text.reserve(raw.size());
    out.lines = 1;
    int length = 0;
    const qsizetype size = raw.size();
    for (qsizetype i = 0; i < size; ++i) {
        QChar c = raw.at(i);
        if (c == QLatin1Char('\r')) {
            if (i + 1 < size && raw.at(i + 1) == QLatin1Char('\n'))
                ++i;
            c = QLatin1Char('\n');
        } else if (c == QChar(QChar::LineSeparator) || c == QChar(QChar::ParagraphSeparator)) {
            c = QLatin1Char('\n');
        }
        if (c == QLatin1Char('\n')) {
            if (i + 1 == size)
                break;
            if (out.lines == kMaxLines) {
                out.cut = true;
                break;
            }
            out.text.append(c);
            ++out.lines;
            length = 0;
            continue;
        }
        if (c != QLatin1Char('\t') && unsafeDisplayControl(c.unicode())) {
            c = QChar(QChar::ReplacementCharacter);
            out.invalid = true;
        }
        const bool mayBreak = !c.isLowSurrogate()
            && (!c.isMark() || length >= 2 * kMaxLineLength);
        if (length >= kMaxLineLength && mayBreak) {
            if (out.lines == kMaxLines) {
                out.cut = true;
                break;
            }
            out.text.append(QLatin1Char('\n'));
            ++out.lines;
            out.wrapped = true;
            length = 0;
        }
        out.text.append(c);
        ++length;
    }
    return out;
}

} // namespace textfile

TextFileController::TextFileController(QObject *parent)
    : QObject(parent)
{
}

TextFileController::~TextFileController() = default;

void TextFileController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    close();
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    if (!m_client)
        return;
    connect(m_client.data(), &MatrixClient::mediaReady, this,
            [this](quint64 opId, const QString &, int, const QByteArray &bytes,
                   const QString &, const QString &) { onReady(opId, bytes); });
    connect(m_client.data(), &MatrixClient::mediaFailed, this,
            [this](quint64 opId, const QString &, int, const QString &category) {
                onFailed(opId, category);
            });
    connect(m_client.data(), &MatrixClient::loggedOut, this,
            &TextFileController::close);
}

bool TextFileController::canView(const QString &fileName, const QString &mimeType,
                                 qint64 size) const
{
    return textfile::viewable(fileName, mimeType, size);
}

void TextFileController::open(const QString &mediaKey, const QString &fileName)
{
    if (mediaKey.isEmpty())
        return;
    if (mediaKey != m_mediaKey || m_phase == Phase::Closed
        || m_phase == Phase::Failed) {
        drop();
        m_mediaKey = mediaKey;
        m_fileName = fileName;
        for (qsizetype i = 0; i < m_fileName.size(); ++i) {
            if (textfile::unsafeDisplayControl(m_fileName.at(i).unicode()))
                m_fileName[i] = QChar(QChar::ReplacementCharacter);
        }
        load();
    }
    Q_EMIT shown();
}

void TextFileController::retry()
{
    if (m_phase == Phase::Failed && !m_tooLarge)
        load();
}

void TextFileController::load()
{
    m_phase = Phase::Loading;
    m_tooLarge = false;
    m_op = m_client ? m_client->fetchMedia(m_mediaKey, 0, MatrixClient::TextFilePreview) : 0;
    if (m_op == 0)
        m_phase = Phase::Failed;
    Q_EMIT changed();
}

void TextFileController::drop()
{
    const quint64 op = m_op;
    m_op = 0;
    if (op != 0 && m_client)
        m_client->cancelMediaFetch(op);
    m_phase = Phase::Closed;
    m_tooLarge = false;
    m_mediaKey.clear();
    m_fileName.clear();
    m_content = {};
    find({});
}

void TextFileController::close()
{
    if (m_phase == Phase::Closed)
        return;
    drop();
    Q_EMIT changed();
}

void TextFileController::onReady(quint64 opId, const QByteArray &bytes)
{
    if (opId == 0 || opId != m_op)
        return;
    m_op = 0;
    // The size the event declares is the sender's claim.
    m_tooLarge = bytes.size() > textfile::kMaxBytes;
    if (m_tooLarge) {
        m_phase = Phase::Failed;
    } else {
        m_content = textfile::decode(bytes);
        m_phase = Phase::Ready;
    }
    Q_EMIT changed();
}

void TextFileController::onFailed(quint64 opId, const QString &category)
{
    if (opId == 0 || opId != m_op)
        return;
    m_op = 0;
    m_tooLarge = category == QLatin1String("too_large");
    m_phase = Phase::Failed;
    Q_EMIT changed();
}

void TextFileController::find(const QString &query)
{
    if (query == m_query)
        return;
    const int from = qMax(0, matchStart());
    m_query = query;
    m_matches.clear();
    m_matchIndex = -1;
    if (!query.isEmpty()) {
        qsizetype at = 0;
        while (m_matches.size() < kMaxMatches
               && (at = m_content.text.indexOf(query, at, Qt::CaseInsensitive)) >= 0) {
            m_matches.append(int(at));
            at += query.size();
        }
        if (!m_matches.isEmpty()) {
            const auto next = std::lower_bound(m_matches.cbegin(), m_matches.cend(), from);
            m_matchIndex = next == m_matches.cend() ? 0 : int(next - m_matches.cbegin());
        }
    }
    Q_EMIT matchChanged();
}

void TextFileController::findNext(bool forward)
{
    const int count = matchCount();
    if (count == 0)
        return;
    m_matchIndex = (m_matchIndex + (forward ? 1 : count - 1)) % count;
    Q_EMIT matchChanged();
}
