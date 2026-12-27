#pragma once

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

class MatrixClient;

namespace textfile {

constexpr qint64 kMaxBytes = 1024 * 1024;
constexpr int kMaxLines = 10000;
constexpr int kMaxLineLength = 1000;

struct Decoded {
    QString text;
    int lines = 0;
    // Lines past kMaxLines are left out.
    bool cut = false;
    // A line longer than kMaxLineLength goes on in the next one.
    bool wrapped = false;
    // Some bytes or display controls were replaced.
    bool invalid = false;
};

// By the extension; the declared type only counts for a name without one.
bool viewable(const QString &fileName, const QString &mimeType, qint64 size);
Decoded decode(const QByteArray &bytes);

} // namespace textfile

// One attached text file shown in the read-only viewer. The text lives in
// memory only and is dropped on close, sign-out, account switch and app lock.
class TextFileController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active NOTIFY changed)
    Q_PROPERTY(bool loading READ loading NOTIFY changed)
    Q_PROPERTY(bool failed READ failed NOTIFY changed)
    Q_PROPERTY(bool tooLarge READ tooLarge NOTIFY changed)
    Q_PROPERTY(QString mediaKey READ mediaKey NOTIFY changed)
    Q_PROPERTY(QString fileName READ fileName NOTIFY changed)
    Q_PROPERTY(QString text READ text NOTIFY changed)
    Q_PROPERTY(int lineCount READ lineCount NOTIFY changed)
    Q_PROPERTY(bool cut READ cut NOTIFY changed)
    Q_PROPERTY(bool wrapped READ wrapped NOTIFY changed)
    Q_PROPERTY(bool invalid READ invalid NOTIFY changed)
    Q_PROPERTY(int matchCount READ matchCount NOTIFY matchChanged)
    Q_PROPERTY(int matchIndex READ matchIndex NOTIFY matchChanged)
    Q_PROPERTY(int matchStart READ matchStart NOTIFY matchChanged)
    Q_PROPERTY(int matchLength READ matchLength NOTIFY matchChanged)

public:
    static constexpr int kMaxMatches = 10000;

    explicit TextFileController(QObject *parent = nullptr);
    ~TextFileController() override;

    void setClient(MatrixClient *client);

    bool active() const { return m_phase != Phase::Closed; }
    bool loading() const { return m_phase == Phase::Loading; }
    bool failed() const { return m_phase == Phase::Failed; }
    bool tooLarge() const { return m_tooLarge; }
    QString mediaKey() const { return m_mediaKey; }
    QString fileName() const { return m_fileName; }
    QString text() const { return m_content.text; }
    int lineCount() const { return m_content.lines; }
    bool cut() const { return m_content.cut; }
    bool wrapped() const { return m_content.wrapped; }
    bool invalid() const { return m_content.invalid; }
    int matchCount() const { return int(m_matches.size()); }
    int matchIndex() const { return m_matchIndex; }
    int matchStart() const { return m_matches.value(m_matchIndex, -1); }
    int matchLength() const { return m_matchIndex < 0 ? 0 : int(m_query.size()); }

    Q_INVOKABLE bool canView(const QString &fileName, const QString &mimeType,
                             qint64 size) const;
    Q_INVOKABLE void open(const QString &mediaKey, const QString &fileName);
    Q_INVOKABLE void retry();
    Q_INVOKABLE void close();
    Q_INVOKABLE void find(const QString &query);
    Q_INVOKABLE void findNext(bool forward);

Q_SIGNALS:
    void changed();
    void matchChanged();
    // The viewer should be on screen, also when it already shows this file.
    void shown();

private:
    enum class Phase { Closed, Loading, Ready, Failed };

    void load();
    void drop();
    void onReady(quint64 opId, const QByteArray &bytes);
    void onFailed(quint64 opId, const QString &category);

    QPointer<MatrixClient> m_client;
    Phase m_phase = Phase::Closed;
    quint64 m_op = 0;
    bool m_tooLarge = false;
    QString m_mediaKey;
    QString m_fileName;
    textfile::Decoded m_content;
    QString m_query;
    QList<int> m_matches;
    int m_matchIndex = -1;
};
