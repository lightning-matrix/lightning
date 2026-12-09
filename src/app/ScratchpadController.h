#pragma once

#include <QObject>
#include <QString>

class DraftStore;
class MatrixClient;
class MessageComposer;
class SettingsManager;

// The account's private note area: plain text typed by the user, never sent,
// persisted per account like an unencrypted-room draft and never logged or
// exported. It is NOT an encrypted note store.
//
// Moving a note makes it the chosen room's draft (DraftStore, which keeps
// encrypted-room drafts memory-only); for the room whose composer is open the
// note is staged straight into that composer for review. The move is refused —
// keeping the note — when the target already holds a draft, or the open
// composer's next draft save would clobber it: this never replaces someone
// else's draft. Nothing here has a send path.
class ScratchpadController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QString scratchpadText READ scratchpadText
               WRITE setScratchpadText NOTIFY scratchpadTextChanged)
    Q_PROPERTY(bool scratchpadEmpty READ scratchpadEmpty
               NOTIFY scratchpadTextChanged)
    // Why the last moveToRoomDraft() was refused: empty when it succeeded or
    // no move has run yet; otherwise one of "empty-note", "signed-out",
    // "unknown-room", "composer-busy", "target-has-draft".
    Q_PROPERTY(QString moveRefusal READ moveRefusal NOTIFY moveStateChanged)
    // Whether the draft written by the last move survives a restart. Only an
    // affirmatively unencrypted room persists under the draft contract, which
    // owns the rule; shown so the move notice can say a draft is temporary.
    Q_PROPERTY(bool lastMoveDraftPersisted READ lastMoveDraftPersisted
               NOTIFY moveStateChanged)

public:
    explicit ScratchpadController(QObject *parent = nullptr);

    void setSettings(SettingsManager *settings);
    void setClient(MatrixClient *client);
    void setDrafts(DraftStore *drafts) { m_drafts = drafts; }
    void setComposer(MessageComposer *composer) { m_composer = composer; }

    QString scratchpadText() const { return m_text; }
    bool scratchpadEmpty() const { return m_text.isEmpty(); }
    void setScratchpadText(const QString &text);

    QString moveRefusal() const { return m_moveRefusal; }
    bool lastMoveDraftPersisted() const { return m_lastMovePersisted; }

    Q_INVOKABLE bool moveToRoomDraft(const QString &roomId);

Q_SIGNALS:
    void scratchpadTextChanged();
    void moveStateChanged();

private:
    void reloadScratchpad();

    SettingsManager *m_settings = nullptr;
    MatrixClient *m_client = nullptr;
    DraftStore *m_drafts = nullptr;
    MessageComposer *m_composer = nullptr;
    QString m_text;
    QString m_moveRefusal;
    bool m_lastMovePersisted = false;
};
