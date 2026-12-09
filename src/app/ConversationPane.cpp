#include "app/ConversationPane.h"

#include <atomic>

namespace {
quint64 nextComposerGeneration()
{
    static std::atomic<quint64> serial{0};
    return ++serial;
}
}

ConversationPane::ConversationPane(QObject *parent)
    : QObject(parent)
    , m_timeline(std::make_unique<TimelineModel>(this))
    , m_timelineView(std::make_unique<ReverseListProxyModel>(this))
    , m_composer(std::make_unique<MessageComposer>(this))
    , m_richComposer(std::make_unique<RichComposerBridge>(this))
    , m_mentionSuggestions(std::make_unique<MentionSuggestionModel>(this))
    , m_pinned(std::make_unique<PinnedMessagesController>(this))
    , m_openRoomPermissions(std::make_unique<OpenRoomPermissions>(this))
    , m_thread(std::make_unique<ThreadController>(this))
    , m_pagination(std::make_unique<PaginationController>(this))
    , m_readReceipts(std::make_unique<ReadReceiptCoordinator>(this))
    , m_timelineScroll(std::make_unique<TimelineScrollController>(this))
    , m_threadScroll(std::make_unique<TimelineScrollController>(this))
{
    m_composerGeneration = nextComposerGeneration();
    m_threadComposerGeneration = nextComposerGeneration();
    m_timelineView->setSourceModel(m_timeline.get());
    m_richComposer->setComposer(m_composer.get());
    const auto syncRoomMentionAllowed = [this] {
        const bool allowed = m_mentionSuggestions->roomMentionAllowed();
        m_composer->setRoomMentionAllowed(allowed);
        m_thread->setRoomMentionAllowed(allowed);
    };
    connect(m_mentionSuggestions.get(),
            &MentionSuggestionModel::roomMentionAllowedChanged, this,
            syncRoomMentionAllowed);
    syncRoomMentionAllowed();
}

void ConversationPane::advanceComposerGeneration()
{
    m_composerGeneration = nextComposerGeneration();
}

void ConversationPane::advanceThreadComposerGeneration()
{
    m_threadComposerGeneration = nextComposerGeneration();
}

void ConversationPane::setVisible(bool visible)
{
    if (m_visible == visible)
        return;
    m_visible = visible;
    Q_EMIT visibleChanged();
}

void ConversationPane::setTarget(const QString &roomId,
                                 const QString &threadRootId,
                                 bool applyLocalEffects)
{
    const bool changed = roomId != m_roomId || threadRootId != m_threadRootId;
    m_roomId = roomId;
    m_threadRootId = threadRootId;
    if (changed) {
        advanceComposerGeneration();
        advanceThreadComposerGeneration();
        Q_EMIT targetChanged();
    }
    if (!applyLocalEffects)
        return;
    m_thread->handleCurrentRoomChanged(roomId);
    m_timeline->setRoomId(roomId);
    m_composer->setRoomId(roomId);
    m_pagination->setRoomId(roomId);
    m_pinned->setRoomId(roomId);
    m_openRoomPermissions->setRoomId(roomId);
    m_mentionSuggestions->setRoomId(QString());
}
