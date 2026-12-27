#include "app/FocusTrace.h"

#include <QEvent>
#include <QGuiApplication>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QStringList>
#include <QTime>
#include <QTimer>
#include <QVariant>

#include <algorithm>

Q_LOGGING_CATEGORY(lcFocusTrace, "lightning.focustrace")

namespace lightning::focustrace {
namespace {

constexpr int kKeySummaryMs = 2000;
constexpr int kNamedAncestors = 3;

bool isAsciiAlnum(QChar c)
{
    return c.unicode() < 0x80 && c.isLetterOrNumber();
}

// Some object names end in an account or room id: only a row number is kept.
QString safeName(const QString &name)
{
    qsizetype end = 0;
    while (end < name.size() && isAsciiAlnum(name.at(end)))
        ++end;
    if (end == name.size())
        return name;
    const QString rest = name.mid(end + 1);
    const bool number = name.at(end) == QLatin1Char('_') && !rest.isEmpty()
        && rest.size() <= 4
        && std::all_of(rest.cbegin(), rest.cend(), [](QChar c) {
               return c >= QLatin1Char('0') && c <= QLatin1Char('9');
           });
    return number ? name : name.left(end) + QStringLiteral("_*");
}

QString typeName(const QQuickItem *item)
{
    QString type = QString::fromLatin1(item->metaObject()->className());
    const qsizetype generated = type.indexOf(QLatin1String("_QML"));
    return generated > 0 ? type.left(generated) : type;
}

void line(const QString &text)
{
    qCInfo(lcFocusTrace).noquote()
        << QStringLiteral("focus-trace")
        << QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")) << text;
}

class Tracer : public QObject
{
public:
    explicit Tracer(QQuickWindow *window)
        : QObject(window)
        , m_window(window)
    {
        m_summary.setSingleShot(true);
        m_summary.setInterval(kKeySummaryMs);
        connect(&m_summary, &QTimer::timeout, this, [this] { summarizeKeys(); });
        connect(window, &QQuickWindow::activeFocusItemChanged, this,
                [this] { focusMoved(); });
        connect(window, &QWindow::activeChanged, this, [this] {
            line(QStringLiteral("window active=%1").arg(m_window->isActive() ? 1 : 0));
        });
        window->installEventFilter(this);
        line(QStringLiteral("start platform=%1 QT_IM_MODULE=%2 QT_IM_MODULES=%3 qt=%4")
                 .arg(QGuiApplication::platformName(),
                      qEnvironmentVariable("QT_IM_MODULE", QStringLiteral("-")),
                      qEnvironmentVariable("QT_IM_MODULES", QStringLiteral("-")),
                      QString::fromLatin1(qVersion())));
        follow(window->activeFocusItem());
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == m_window && event->type() == QEvent::KeyPress) {
            ++m_presses;
            startSummary();
        } else if (watched == m_item.data() && event->type() == QEvent::InputMethod) {
            ++m_inputMethodEvents;
            startSummary();
        }
        return false;
    }

private:
    void startSummary()
    {
        if (!m_summary.isActive())
            m_summary.start();
    }

    void summarizeKeys()
    {
        line(QStringLiteral("keys presses=%1 input-method=%2 at %3")
                 .arg(m_presses)
                 .arg(m_inputMethodEvents)
                 .arg(describe(m_window->activeFocusItem())));
        m_presses = 0;
        m_inputMethodEvents = 0;
    }

    void follow(QQuickItem *item)
    {
        if (m_item) {
            m_item->removeEventFilter(this);
            disconnect(m_item.data(), nullptr, this, nullptr);
        }
        m_item = item;
        m_description = describe(item);
        if (!item)
            return;
        item->installEventFilter(this);
        const auto changed = [this] {
            line(QStringLiteral("state %1").arg(describe(m_item.data())));
        };
        connect(item, &QQuickItem::enabledChanged, this, changed);
        connect(item, &QQuickItem::visibleChanged, this, changed);
    }

    void focusMoved()
    {
        QQuickItem *next = m_window->activeFocusItem();
        // The item may be in its destructor: no metaobject or property reads.
        const QString previous = m_item
            ? m_description + QStringLiteral(" now enabled=%1 visible=%2")
                                  .arg(m_item->isEnabled() ? 1 : 0)
                                  .arg(m_item->isVisible() ? 1 : 0)
            : m_description + QStringLiteral(" (gone)");
        line(QStringLiteral("focus %1 -> %2 window-active=%3")
                 .arg(previous, describe(next))
                 .arg(m_window->isActive() ? 1 : 0));
        follow(next);
    }

    QQuickWindow *m_window;
    QPointer<QQuickItem> m_item;
    QString m_description;
    QTimer m_summary;
    int m_presses = 0;
    int m_inputMethodEvents = 0;
};

}

bool enabled()
{
    static const bool on = qEnvironmentVariableIntValue("LIGHTNING_FOCUS_TRACE") > 0;
    return on;
}

void attach(QQuickWindow *window)
{
    if (window)
        new Tracer(window);
}

QString describe(const QQuickItem *item)
{
    if (!item)
        return QStringLiteral("none");
    QString out = typeName(item);
    if (!item->objectName().isEmpty())
        out += QLatin1Char('#') + safeName(item->objectName());
    QStringList inside;
    for (const QQuickItem *up = item->parentItem();
         up && inside.size() < kNamedAncestors; up = up->parentItem()) {
        if (!up->objectName().isEmpty())
            inside.append(safeName(up->objectName()));
    }
    if (!inside.isEmpty())
        out += QStringLiteral(" in ") + inside.join(QStringLiteral(" < "));
    out += QStringLiteral(" [enabled=%1 visible=%2 ime=%3")
               .arg(item->isEnabled() ? 1 : 0)
               .arg(item->isVisible() ? 1 : 0)
               .arg(item->flags().testFlag(QQuickItem::ItemAcceptsInputMethod) ? 1 : 0);
    const QVariant readOnly = item->property("readOnly");
    if (readOnly.isValid())
        out += QStringLiteral(" readOnly=%1").arg(readOnly.toBool() ? 1 : 0);
    return out + QLatin1Char(']');
}

}
