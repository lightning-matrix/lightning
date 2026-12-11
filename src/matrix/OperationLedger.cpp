#include "matrix/OperationLedger.h"

namespace matrix::operations {

namespace {

struct FamilyLabel {
    Family family;
    const char *label;
};

constexpr FamilyLabel kFamilyLabels[] = {
    { Family::Auth, "auth" },
    { Family::Background, "background" },
    { Family::Calls, "calls" },
    { Family::Export, "export" },
    { Family::Gifs, "gifs" },
    { Family::Identity, "identity" },
    { Family::LinkMedia, "link_media" },
    { Family::Media, "media" },
    { Family::Rooms, "rooms" },
    { Family::RoomWidgets, "room_widgets" },
    { Family::Search, "search" },
    { Family::SessionTokens, "session_tokens" },
    { Family::SettingsSync, "settings_sync" },
    { Family::Generic, "generic" },
};

struct OutcomeLabel {
    Outcome outcome;
    const char *label;
};

constexpr OutcomeLabel kOutcomeLabels[] = {
    { Outcome::Succeeded, "succeeded" },
    { Outcome::Failed, "failed" },
    { Outcome::Cancelled, "cancelled" },
    { Outcome::Panicked, "panicked" },
};

struct CategoryLabel {
    Category category;
    const char *label;
};

constexpr CategoryLabel kCategoryLabels[] = {
    { Category::Busy, "busy" },
    { Category::Forbidden, "forbidden" },
    { Category::Internal, "internal" },
    { Category::Invalid, "invalid" },
    { Category::Network, "network" },
    { Category::NotFound, "not_found" },
    { Category::Storage, "storage" },
    { Category::Timeout, "timeout" },
    { Category::Unavailable, "unavailable" },
    { Category::Unknown, "unknown" },
};

} // namespace

bool isFamilyLabel(const QString &label)
{
    for (const FamilyLabel &row : kFamilyLabels) {
        if (label == QLatin1String(row.label))
            return true;
    }
    return false;
}

Family familyForLabel(const QString &label)
{
    for (const FamilyLabel &row : kFamilyLabels) {
        if (label == QLatin1String(row.label))
            return row.family;
    }
    return Family::Generic;
}

QString familyLabel(Family family)
{
    for (const FamilyLabel &row : kFamilyLabels) {
        if (row.family == family)
            return QString::fromLatin1(row.label);
    }
    return QStringLiteral("generic");
}

bool isOutcomeLabel(const QString &label)
{
    for (const OutcomeLabel &row : kOutcomeLabels) {
        if (label == QLatin1String(row.label))
            return true;
    }
    return false;
}

Outcome outcomeForLabel(const QString &label)
{
    for (const OutcomeLabel &row : kOutcomeLabels) {
        if (label == QLatin1String(row.label))
            return row.outcome;
    }
    return Outcome::Panicked;
}

QString outcomeLabel(Outcome outcome)
{
    for (const OutcomeLabel &row : kOutcomeLabels) {
        if (row.outcome == outcome)
            return QString::fromLatin1(row.label);
    }
    return QStringLiteral("failed");
}

bool isCategoryLabel(const QString &label)
{
    for (const CategoryLabel &row : kCategoryLabels) {
        if (label == QLatin1String(row.label))
            return true;
    }
    return false;
}

Category categoryForLabel(const QString &label)
{
    for (const CategoryLabel &row : kCategoryLabels) {
        if (label == QLatin1String(row.label))
            return row.category;
    }
    return Category::Unknown;
}

QString categoryLabel(Category category)
{
    for (const CategoryLabel &row : kCategoryLabels) {
        if (row.category == category)
            return QString::fromLatin1(row.label);
    }
    return QStringLiteral("unknown");
}

OperationLedger::OperationLedger(int capacity)
    : m_capacity(capacity > 0 ? capacity : 1)
{
}

void OperationLedger::setBridge(quint64 bridge)
{
    if (bridge == m_bridge)
        return;
    retireBridge();
    m_bridge = bridge;
}

Admission OperationLedger::begin(quint64 opId, quint64 lifecycle,
                                 Family family, const Context &context)
{
    if (opId == 0) {
        ++m_diagnostics.refusedInvalid;
        return Admission::Invalid;
    }
    if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle) {
        ++m_diagnostics.refusedRetired;
        return Admission::Retired;
    }
    if (m_entries.contains(opId) || m_settled.contains(opId)) {
        ++m_diagnostics.refusedDuplicate;
        return Admission::Duplicate;
    }
    if (m_entries.size() >= m_capacity) {
        ++m_diagnostics.refusedBusy;
        return Admission::Busy;
    }
    m_entries.insert(opId, Entry{ lifecycle, family, State::Tentative, context });
    return Admission::Accepted;
}

bool OperationLedger::accept(quint64 opId)
{
    const auto it = m_entries.find(opId);
    if (it == m_entries.end())
        return false;
    if (it->state == State::Tentative)
        it->state = State::Pending;
    return it->state == State::Pending;
}

bool OperationLedger::refuse(quint64 opId)
{
    const auto it = m_entries.find(opId);
    if (it == m_entries.end() || it->state != State::Tentative)
        return false;
    const quint64 lifecycle = it->lifecycle;
    m_entries.erase(it);
    // A refused start must not leave a pending consumer, and a late terminal
    // for it is a duplicate, never a completion.
    rememberSettled(opId, lifecycle);
    return true;
}

bool OperationLedger::markIndeterminate(quint64 opId)
{
    const auto it = m_entries.find(opId);
    if (it == m_entries.end() || it->state != State::Pending)
        return false;
    it->state = State::Indeterminate;
    return true;
}

Settled OperationLedger::settle(quint64 opId, quint64 lifecycle, Family family,
                                Outcome outcome, const Context &expected)
{
    Q_UNUSED(outcome);
    Settled result;
    if (opId == 0) {
        ++m_diagnostics.unknown;
        result.verdict = Settlement::Unknown;
        return result;
    }
    if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle) {
        ++m_diagnostics.stale;
        result.verdict = Settlement::Stale;
        return result;
    }
    const auto it = m_entries.find(opId);
    if (it == m_entries.end()) {
        if (m_settled.contains(opId)) {
            ++m_diagnostics.duplicate;
            result.verdict = Settlement::Duplicate;
            return result;
        }
        ++m_diagnostics.unknown;
        result.verdict = Settlement::Unknown;
        return result;
    }
    if (it->lifecycle != lifecycle) {
        ++m_diagnostics.stale;
        result.verdict = Settlement::Stale;
        return result;
    }
    if (it->family != family
        || (!expected.kind.isEmpty() && it->context.kind != expected.kind)
        || (!expected.roomId.isEmpty() && it->context.roomId != expected.roomId)) {
        ++m_diagnostics.foreignFamily;
        result.verdict = Settlement::ForeignFamily;
        return result;
    }
    if (!expected.terminalType.isEmpty() && !it->context.terminalType.isEmpty()
        && it->context.terminalType != expected.terminalType) {
        ++m_diagnostics.foreignContext;
        result.verdict = Settlement::ForeignContext;
        return result;
    }
    if (it->state == State::Tentative) {
        // The synchronous call has not returned yet, so the caller has not
        // taken ownership of this operation.
        ++m_diagnostics.tentativeTerminal;
        result.verdict = Settlement::Tentative;
        return result;
    }
    result.verdict = Settlement::Won;
    result.family = it->family;
    result.context = it->context;
    m_entries.erase(it);
    rememberSettled(opId, lifecycle);
    return result;
}

Settled OperationLedger::settleTyped(quint64 opId, quint64 lifecycle,
                                     Outcome outcome)
{
    if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle) {
        ++m_diagnostics.stale;
        Settled result;
        result.verdict = Settlement::Stale;
        return result;
    }
    const auto it = m_entries.find(opId);
    if (it == m_entries.end()) {
        Settled result;
        if (m_settled.contains(opId)) {
            ++m_diagnostics.duplicate;
            result.verdict = Settlement::Duplicate;
        } else {
            ++m_diagnostics.unknown;
            result.verdict = Settlement::Unknown;
        }
        return result;
    }
    return settle(opId, lifecycle, it->family, outcome);
}

Progress OperationLedger::progress(quint64 opId, quint64 lifecycle,
                                   Family family,
                                   const Context &context) const
{
    if (opId == 0)
        return Progress::Unknown;
    if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle)
        return Progress::Stale;
    const auto it = m_entries.constFind(opId);
    if (it == m_entries.cend())
        return Progress::Unknown;
    if (it->lifecycle != lifecycle)
        return Progress::Stale;
    if (it->family != family)
        return Progress::ForeignFamily;
    if (it->context.kind != context.kind
        || it->context.roomId != context.roomId)
        return Progress::ForeignContext;
    if (it->state != State::Pending)
        return Progress::NotPending;
    return Progress::Accepted;
}

int OperationLedger::retireLifecycle(quint64 lifecycle)
{
    if (lifecycle == 0)
        return 0;
    QList<quint64> doomed;
    doomed.reserve(m_entries.size());
    for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
        if (it->lifecycle <= lifecycle)
            doomed.append(it.key());
    }
    for (quint64 opId : doomed) {
        m_entries.remove(opId);
        ++m_diagnostics.detached;
    }
    if (lifecycle > m_retiredLifecycle)
        m_retiredLifecycle = lifecycle;
    // Tombstones belong to the ended generation; the same id is fresh in the
    // next one.
    m_settled.clear();
    m_settledOrder.clear();
    return int(doomed.size());
}

void OperationLedger::retireBridge()
{
    m_entries.clear();
    m_settled.clear();
    m_settledOrder.clear();
    m_retiredLifecycle = 0;
    m_diagnostics = Diagnostics{};
    ++m_bridge;
}

bool OperationLedger::isTracked(quint64 opId) const
{
    return m_entries.contains(opId);
}

int OperationLedger::pending() const
{
    return int(m_entries.size());
}

void OperationLedger::rememberSettled(quint64 opId, quint64 lifecycle)
{
    if (m_retiredLifecycle > 0 && lifecycle <= m_retiredLifecycle)
        return;
    if (m_settled.contains(opId))
        return;
    while (m_settled.size() >= m_capacity && !m_settledOrder.isEmpty()) {
        const quint64 oldest = m_settledOrder.takeFirst();
        m_settled.remove(oldest);
    }
    m_settled.insert(opId, lifecycle);
    m_settledOrder.append(opId);
}

} // namespace matrix::operations
