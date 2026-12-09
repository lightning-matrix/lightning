#pragma once

#include <QHash>
#include <QList>
#include <QString>

namespace matrix::operations {

// Mirrors rust/src/opoutcome.rs. Documents the families a terminal can name;
// an unknown label is never stored.
enum class Family {
    Auth,
    Background,
    Calls,
    Export,
    Gifs,
    Identity,
    LinkMedia,
    Media,
    Rooms,
    RoomWidgets,
    Search,
    SessionTokens,
    SettingsSync,
    Generic,
};

enum class Outcome {
    Succeeded,
    Failed,
    Cancelled,
    Panicked,
};

enum class Category {
    Busy,
    Forbidden,
    Internal,
    Invalid,
    Network,
    NotFound,
    Storage,
    Timeout,
    Unavailable,
    Unknown,
};

enum class Admission {
    Accepted,
    Invalid,
    Busy,
    Duplicate,
    Retired,
};

enum class Settlement {
    Won,
    Duplicate,
    Stale,
    ForeignFamily,
    ForeignContext,
    Tentative,
    Unknown,
};

// Opaque per-operation facts captured when the caller admits it; a generic
// exception envelope has no room id, media key or operation kind of its own.
struct Context {
    QString kind;
    QString roomId;
    // Payload a generic terminal cannot carry, such as a media source or a
    // space child and its suggested flag.
    QString detail;
    int value = 0;
    quint64 callerOpId = 0;
    QString terminalType;
};

struct Diagnostics {
    quint64 duplicate = 0;
    quint64 stale = 0;
    quint64 foreignFamily = 0;
    quint64 foreignContext = 0;
    quint64 refusedBusy = 0;
    quint64 refusedDuplicate = 0;
    quint64 refusedRetired = 0;
    quint64 refusedInvalid = 0;
    quint64 tentativeTerminal = 0;
    quint64 unknown = 0;
    quint64 detached = 0;
};

struct Settled {
    Settlement verdict = Settlement::Unknown;
    Family family = Family::Generic;
    Context context;
};

enum class Progress {
    Accepted,
    NotPending,
    Stale,
    ForeignFamily,
    ForeignContext,
    Unknown,
};

bool isFamilyLabel(const QString &label);
Family familyForLabel(const QString &label);
QString familyLabel(Family family);
bool isOutcomeLabel(const QString &label);
Outcome outcomeForLabel(const QString &label);
QString outcomeLabel(Outcome outcome);
bool isCategoryLabel(const QString &label);
Category categoryForLabel(const QString &label);
QString categoryLabel(Category category);

// One bridge's normalization ledger. The bridge identity never changes while
// the instance lives, so an operation id settled here cannot suppress a reused
// id after retireBridge(). Lifecycle is the session/handle generation stamped
// when the operation was admitted.
class OperationLedger
{
public:
    explicit OperationLedger(int capacity = 512);

    void setBridge(quint64 bridge);
    quint64 bridge() const { return m_bridge; }

    Admission begin(quint64 opId, quint64 lifecycle, Family family,
                    const Context &context = {});
    bool accept(quint64 opId);
    bool refuse(quint64 opId);
    bool markIndeterminate(quint64 opId);

    Settled settle(quint64 opId, quint64 lifecycle, Family family,
                   Outcome outcome, const Context &expected = {});
    // For typed results that do not name their family; the family admitted
    // for the operation is authoritative. Unknown means the event belongs to
    // an untracked legacy path.
    Settled settleTyped(quint64 opId, quint64 lifecycle, Outcome outcome);

    // Read-only: whether progress events still belong to the same admitted,
    // unsettled operation; progress never settles or retires it.
    Progress progress(quint64 opId, quint64 lifecycle, Family family,
                      const Context &context) const;

    // Drops every record for one ended generation and refuses it for the rest
    // of the bridge.
    int retireLifecycle(quint64 lifecycle);
    // Releases all records and tombstones so reused ids belong to the new
    // bridge.
    void retireBridge();

    bool isTracked(quint64 opId) const;
    int pending() const;
    int tombstones() const { return m_settled.size(); }
    int capacity() const { return m_capacity; }
    quint64 retiredLifecycle() const { return m_retiredLifecycle; }
    Diagnostics diagnostics() const { return m_diagnostics; }

private:
    enum class State { Tentative, Pending, Indeterminate, CancelRequested };

    struct Entry {
        quint64 lifecycle = 0;
        Family family = Family::Generic;
        State state = State::Tentative;
        Context context;
    };

    void rememberSettled(quint64 opId, quint64 lifecycle);

    int m_capacity;
    quint64 m_bridge = 1;
    quint64 m_retiredLifecycle = 0;
    QHash<quint64, Entry> m_entries;
    // Bounded per lifecycle; only duplicate suppression for consumed ids.
    QHash<quint64, quint64> m_settled;
    QList<quint64> m_settledOrder;
    Diagnostics m_diagnostics;
};

} // namespace matrix::operations
