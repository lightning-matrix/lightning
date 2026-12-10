#include "WindowMouseMoveObserver.h"

#include <QMouseEvent>
#include <QPointingDevice>
#include <QQuickWindow>

WindowMouseMoveObserver::WindowMouseMoveObserver(QQuickItem *parent)
    : QQuickItem(parent)
{
    connect(this, &QQuickItem::windowChanged, this, &WindowMouseMoveObserver::refreshWindow);
    connect(this, &QQuickItem::enabledChanged, this, &WindowMouseMoveObserver::refreshWindow);
    refreshWindow();
}

void WindowMouseMoveObserver::refreshWindow()
{
    auto *next = isEnabled() ? window() : nullptr;
    if (m_window == next)
        return;
    if (m_window)
        m_window->removeEventFilter(this);
    m_window = next;
    if (next)
        next->installEventFilter(this);
}

bool WindowMouseMoveObserver::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != m_window)
        return false;
    // Observe window motion, not hover events synthesized as items move underneath.
    if (event->type() == QEvent::MouseMove) {
        const auto *mouse = static_cast<QMouseEvent *>(event);
        const auto device = mouse->pointingDevice()->type();
        if (mouse->buttons() == Qt::NoButton && mouse->source() == Qt::MouseEventNotSynthesized
            && (device == QInputDevice::DeviceType::Mouse || device == QInputDevice::DeviceType::TouchPad))
            Q_EMIT moved(mouse->scenePosition());
    } else if (event->type() == QEvent::Leave) {
        Q_EMIT exited();
    }
    return false;
}
