#include "app/GlobalShortcutBackend.h"

#include <QKeySequence>

GlobalShortcutBackend::GlobalShortcutBackend(QObject *parent)
    : QObject(parent)
{
}

QString GlobalShortcutBackend::problemFor(const QString &) const
{
    return {};
}

bool GlobalShortcutBackend::sameKeys(const QList<Binding> &a,
                                     const QList<Binding> &b)
{
    if (a.size() != b.size())
        return false;
    for (qsizetype i = 0; i < a.size(); ++i) {
        if (a.at(i).actionId != b.at(i).actionId
            || a.at(i).sequence != b.at(i).sequence)
            return false;
    }
    return true;
}

HotkeyBackend::HotkeyBackend(QObject *parent)
    : GlobalShortcutBackend(parent)
{
}

GlobalShortcutBackend::State HotkeyBackend::state() const
{
    return m_bindings.isEmpty() ? Off : Active;
}

std::optional<QKeyCombination> HotkeyBackend::hotkeyFor(const QString &sequence)
{
    const QKeySequence seq =
        QKeySequence::fromString(sequence, QKeySequence::PortableText);
    if (seq.count() != 1)
        return std::nullopt;
    const QKeyCombination combo = seq[0];
    const bool functionKey =
        combo.key() >= Qt::Key_F1 && combo.key() <= Qt::Key_F35;
    const Qt::KeyboardModifiers command =
        Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier;
    if (!functionKey && !(combo.keyboardModifiers() & command))
        return std::nullopt;
    return combo;
}

void HotkeyBackend::setBindings(const QList<Binding> &bindings)
{
    if (sameKeys(m_bindings, bindings)) {
        m_bindings = bindings;
        return;
    }
    ungrabAll();
    m_failed.clear();
    m_bindings = bindings;
    for (const Binding &binding : bindings)
        tryGrab(binding);
    Q_EMIT stateChanged();
}

void HotkeyBackend::refresh()
{
    bool changed = false;
    const QList<Binding> bindings = m_bindings;
    for (const Binding &binding : bindings) {
        if (m_failed.value(binding.actionId, Grab::Ok) != Grab::Taken)
            continue;
        tryGrab(binding);
        changed = changed || !m_failed.contains(binding.actionId);
    }
    if (changed)
        Q_EMIT stateChanged();
}

void HotkeyBackend::tryGrab(const Binding &binding)
{
    m_failed.remove(binding.actionId);
    if (binding.sequence.isEmpty())
        return;
    const auto key = hotkeyFor(binding.sequence);
    if (!key) {
        m_failed.insert(binding.actionId, Grab::Unsupported);
        return;
    }
    // Never reuse the previous id: a press of the old key may still be queued.
    // Windows allows ids up to 0xBFFF.
    m_nextId = m_nextId >= 0xBFFF ? 1 : m_nextId + 1;
    const int id = m_nextId;
    const Grab result = grab(id, *key);
    if (result == Grab::Ok)
        m_grabbed.insert(id, binding);
    else
        m_failed.insert(binding.actionId, result);
}

QString HotkeyBackend::problemFor(const QString &actionId) const
{
    const auto it = m_failed.constFind(actionId);
    if (it == m_failed.constEnd())
        return {};
    if (*it == Grab::Taken) {
        return tr("Another app already uses this key, so it only works while "
                  "Lightning has the focus.");
    }
    return tr("This key only works while Lightning has the focus. Choose one "
              "with Ctrl, Alt or Super, or a function key.");
}

void HotkeyBackend::ungrabAll()
{
    const QList<int> ids = m_grabbed.keys();
    m_grabbed.clear();
    for (const int id : ids)
        ungrab(id);
}

bool HotkeyBackend::isHold(int id) const
{
    return m_grabbed.value(id).hold;
}

void HotkeyBackend::pressed(int id)
{
    const auto it = m_grabbed.constFind(id);
    if (it == m_grabbed.constEnd())
        return;
    const QString actionId = it->actionId;
    Q_EMIT activated(actionId);
}

void HotkeyBackend::released(int id)
{
    const auto it = m_grabbed.constFind(id);
    if (it == m_grabbed.constEnd())
        return;
    const QString actionId = it->actionId;
    Q_EMIT deactivated(actionId);
}
