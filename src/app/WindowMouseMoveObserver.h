#pragma once

#include <QPointer>
#include <QQuickItem>
#include <QtQml/qqmlregistration.h>

class QQuickWindow;

class WindowMouseMoveObserver : public QQuickItem
{
    Q_OBJECT
    QML_ELEMENT

public:
    explicit WindowMouseMoveObserver(QQuickItem *parent = nullptr);

Q_SIGNALS:
    void moved(const QPointF &scenePosition);
    void exited();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void refreshWindow();

    QPointer<QQuickWindow> m_window;
};
