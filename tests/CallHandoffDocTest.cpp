#include <QtTest>

#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

namespace {

using Row = QHash<QString, QString>;

struct Table {
    QVector<Row> rows;
    QString error;

    bool ok() const { return error.isEmpty(); }
};

QString sectionOf(const QString &document, const QString &title)
{
    const QStringList lines = document.split(QLatin1Char('\n'));
    const QString heading = QStringLiteral("## ") + title;
    int start = -1;
    for (int i = 0; i < lines.size(); ++i) {
        if (lines.at(i).trimmed() == heading) {
            start = i + 1;
            break;
        }
    }
    if (start < 0)
        return {};
    int end = lines.size();
    for (int i = start; i < lines.size(); ++i) {
        if (lines.at(i).startsWith(QLatin1String("## "))) {
            end = i;
            break;
        }
    }
    return lines.mid(start, end - start).join(QLatin1Char('\n'));
}

bool isSeparator(const QStringList &cells)
{
    static const QRegularExpression separator(
        QStringLiteral("^:?-{3,}:?$"));
    if (cells.isEmpty())
        return false;
    for (const QString &cell : cells) {
        if (!separator.match(cell).hasMatch())
            return false;
    }
    return true;
}

Table parseTable(const QString &document, const QString &title)
{
    Table table;
    const QString section = sectionOf(document, title);
    if (section.isEmpty()) {
        table.error = QStringLiteral("missing section: ") + title;
        return table;
    }
    QStringList header;
    const QStringList lines = section.split(QLatin1Char('\n'));
    for (const QString &rawLine : lines) {
        const QString line = rawLine.trimmed();
        if (header.isEmpty()) {
            if (!line.startsWith(QLatin1Char('|')))
                continue;
        } else if (!line.startsWith(QLatin1Char('|'))) {
            break;
        }
        QStringList cells = line.mid(1).split(QLatin1Char('|'));
        if (!cells.isEmpty() && cells.last().trimmed().isEmpty())
            cells.removeLast();
        for (QString &cell : cells)
            cell = cell.trimmed();
        if (header.isEmpty()) {
            header = cells;
            continue;
        }
        if (isSeparator(cells))
            continue;
        if (cells.size() != header.size()) {
            table.error = title + QStringLiteral(": ragged table row");
            table.rows.clear();
            return table;
        }
        Row row;
        for (int i = 0; i < header.size(); ++i)
            row.insert(header.at(i), cells.at(i));
        table.rows.append(row);
    }
    if (header.isEmpty()) {
        table.error = QStringLiteral("missing table: ") + title;
        return table;
    }
    return table;
}

QStringList splitList(const QString &value)
{
    QStringList out;
    for (const QString &item : value.split(QLatin1Char(','))) {
        const QString trimmed = item.trimmed();
        if (!trimmed.isEmpty())
            out.append(trimmed);
    }
    return out;
}

const QStringList kMessages = {QStringLiteral("request"),
                               QStringLiteral("ready"),
                               QStringLiteral("complete"),
                               QStringLiteral("cancel"),
                               QStringLiteral("reject")};
const QStringList kFaultEvents = {QStringLiteral("loss"),
                                  QStringLiteral("timeout"),
                                  QStringLiteral("trust-change"),
                                  QStringLiteral("partition"),
                                  QStringLiteral("restart"),
                                  QStringLiteral("user-leave"),
                                  QStringLiteral("quiescence"),
                                  QStringLiteral("request-sent"),
                                  QStringLiteral("publish-confirmed"),
                                  QStringLiteral("user-move")};
const QStringList kSourceStates = {QStringLiteral("Idle"),
                                   QStringLiteral("Quiescing"),
                                   QStringLiteral("Paused"),
                                   QStringLiteral("Closed")};
const QStringList kTargetStates = {QStringLiteral("Idle"),
                                   QStringLiteral("JoiningMuted"),
                                   QStringLiteral("WaitingForReady"),
                                   QStringLiteral("Activating"),
                                   QStringLiteral("Active"),
                                   QStringLiteral("Failed")};
const QStringList kFaults = {QStringLiteral("loss"),
                             QStringLiteral("duplication"),
                             QStringLiteral("reordering"),
                             QStringLiteral("timeout"),
                             QStringLiteral("trust-change"),
                             QStringLiteral("partition"),
                             QStringLiteral("restart")};
const QStringList kInvariants = {
    QStringLiteral("INV-NO-AUTO-RESUME"),
    QStringLiteral("INV-FENCE-COMMIT-BEFORE-READY"),
    QStringLiteral("INV-NO-TARGET-PUBLISH-BEFORE-READY"),
    QStringLiteral("INV-ONE-TARGET"),
    QStringLiteral("INV-MEMBER-INSTANCE"),
    QStringLiteral("INV-COOPERATIVE-ONLY"),
    QStringLiteral("INV-JOIN-ANYWAY-MUTED"),
    QStringLiteral("INV-NO-MEDIA-TRANSFER"),
    QStringLiteral("INV-BOUNDS")};
const QStringList kProseSections = {
    QStringLiteral("Executor baseline"),
    QStringLiteral("Wire envelope"),
    QStringLiteral("Scope and trust"),
    QStringLiteral("Member instance binding"),
    QStringLiteral("Publishing fence"),
    QStringLiteral("Threat model"),
    QStringLiteral("UI contract"),
    QStringLiteral("Rejected alternatives")};
const QHash<QString, QString> kConstants = {
    {QStringLiteral("wire-type"), QStringLiteral("org.lightning.call.handoff")},
    {QStringLiteral("wire-version"), QStringLiteral("1")},
    {QStringLiteral("envelope-cap"), QStringLiteral("4096")},
    {QStringLiteral("handoff-id"), QStringLiteral("32")},
    {QStringLiteral("source-epoch"), QStringLiteral("32")},
    {QStringLiteral("scalar-id-max"), QStringLiteral("255")},
    {QStringLiteral("target-deadline"), QStringLiteral("10000")},
    {QStringLiteral("tombstones"), QStringLiteral("256")},
    {QStringLiteral("tombstone-ttl"), QStringLiteral("600")},
    {QStringLiteral("max-response-retransmissions"), QStringLiteral("3")},
    {QStringLiteral("max-accepted-targets"), QStringLiteral("1")},
    {QStringLiteral("max-outgoing-operations"), QStringLiteral("1")}};

} // namespace

class CallHandoffDocTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void contractDocumentExists();
    void decisionRecordIsFrozen();
    void documentedSectionsAreNotEmpty();
    void statesAreDeclaredOncePerOwner();
    void protocolConstantsMatchFrozenBounds();
    void sourceEveryMessageHasAFiniteHandler();
    void targetEveryMessageHasAFiniteHandler();
    void everyFaultHasAScheduledBranchAndTest();
    void invariantsAreNamedAndHaveAnOracle();
    void everyReferencedCaseIsPlannedOnce();
    void everyTransitionNeedsItsOwnOracle();

private:
    QString m_document;
};

void CallHandoffDocTest::initTestCase()
{
    QFile file(QStringLiteral(REPO_ROOT "/docs/call-handoff.md"));
    if (file.open(QIODevice::ReadOnly | QIODevice::Text))
        m_document = QString::fromUtf8(file.readAll());
}

void CallHandoffDocTest::contractDocumentExists()
{
    QVERIFY2(!m_document.isEmpty(),
             "docs/call-handoff.md is missing or empty");
}

void CallHandoffDocTest::decisionRecordIsFrozen()
{
    const Table table = parseTable(m_document, QStringLiteral("Decision record"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    QHash<QString, QString> record;
    for (const Row &row : table.rows)
        record.insert(row.value(QStringLiteral("Item")),
                      row.value(QStringLiteral("Value")));
    QVERIFY(record.contains(QStringLiteral("Choice")));
    int rejected = 0;
    for (auto it = record.cbegin(); it != record.cend(); ++it) {
        if (it.key().startsWith(QStringLiteral("Rejected alternative:")))
            ++rejected;
    }
    QVERIFY2(rejected >= 6, "fewer than six rejected alternatives");
    for (const QString &item : {QStringLiteral("Matrix SDK"),
                                QStringLiteral("Matrix SDK UI"),
                                QStringLiteral("Matrix SDK base")}) {
        QVERIFY2(record.value(item).contains(QStringLiteral("0.18.0")),
                 qPrintable(item));
    }
    const QString branches = record.value(QStringLiteral("Dependency branches"));
    QVERIFY(branches.contains(
        QStringLiteral("271da705b2f4b9c3fc2dcf48119301152dcf342a")));
    QVERIFY(branches.contains(
        QStringLiteral("e6772efdf29f22da90377c8a8badfb350f0aa01f")));
    QVERIFY(record.value(QStringLiteral("Public baseline")).contains(
        QStringLiteral("28dcd3ae3854988b5c406529ed2a1ecd156a19f5")));
    QVERIFY(record.value(QStringLiteral("Review gate")).contains(
        QStringLiteral("Opus")));
}

void CallHandoffDocTest::documentedSectionsAreNotEmpty()
{
    for (const QString &title : kProseSections) {
        const QString section = sectionOf(m_document, title);
        QVERIFY2(!section.isEmpty(), qPrintable(title));
        QVERIFY2(section.trimmed().size() > 200, qPrintable(title));
    }
}

void CallHandoffDocTest::statesAreDeclaredOncePerOwner()
{
    const Table table = parseTable(m_document, QStringLiteral("States"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    QStringList source;
    QStringList target;
    for (const Row &row : table.rows) {
        const QString owner = row.value(QStringLiteral("Owner"));
        QVERIFY(owner == QStringLiteral("source")
                || owner == QStringLiteral("target"));
        QVERIFY(!row.value(QStringLiteral("Meaning")).isEmpty());
        (owner == QStringLiteral("source") ? source : target)
            .append(row.value(QStringLiteral("State")));
    }
    QCOMPARE(source, kSourceStates);
    QCOMPARE(target, kTargetStates);
}

void CallHandoffDocTest::protocolConstantsMatchFrozenBounds()
{
    const Table table =
        parseTable(m_document, QStringLiteral("Protocol constants"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    QHash<QString, QString> values;
    for (const Row &row : table.rows)
        values.insert(row.value(QStringLiteral("Constant")),
                      row.value(QStringLiteral("Value")));
    for (auto it = kConstants.cbegin(); it != kConstants.cend(); ++it)
        QCOMPARE(values.value(it.key()), it.value());
}

namespace {

QString transitionError(const Table &table, const QStringList &states,
                        const QString &title)
{
    QSet<QString> events;
    for (const QString &event : kMessages)
        events.insert(event);
    QSet<QString> faultEvents;
    for (const QString &event : kFaultEvents)
        faultEvents.insert(event);
    const QSet<QString> duplicates = {
        QStringLiteral("ignore"), QStringLiteral("respond-same"),
        QStringLiteral("resend-ready"), QStringLiteral("n/a")};
    for (const Row &row : table.rows) {
        const QString state = row.value(QStringLiteral("State"));
        const QString event = row.value(QStringLiteral("Event"));
        if (!states.contains(state))
            return title + QStringLiteral(": unknown state ") + state;
        if (!events.contains(event) && !faultEvents.contains(event))
            return title + QStringLiteral(": unknown event ") + event;
        if (row.value(QStringLiteral("Guard")).isEmpty())
            return title + QStringLiteral(": empty guard");
        if (row.value(QStringLiteral("Action")).isEmpty())
            return title + QStringLiteral(": empty action");
        if (!states.contains(row.value(QStringLiteral("Next state"))))
            return title + QStringLiteral(": unknown next state");
        const QString duplicate = row.value(QStringLiteral("On duplicate"));
        if (!duplicates.contains(duplicate))
            return title + QStringLiteral(": unknown duplicate behaviour");
        if (events.contains(event) && duplicate == QStringLiteral("n/a"))
            return title + QStringLiteral(": message row has no duplicate behaviour");
        if (faultEvents.contains(event) && duplicate != QStringLiteral("n/a"))
            return title + QStringLiteral(": fault row claims duplicate behaviour");
    }
    for (const QString &state : states) {
        for (const QString &event : kMessages) {
            bool found = false;
            for (const Row &row : table.rows) {
                if (row.value(QStringLiteral("State")) == state
                    && row.value(QStringLiteral("Event")) == event) {
                    found = true;
                    break;
                }
            }
            if (!found)
                return title + QStringLiteral(": no ") + event
                    + QStringLiteral(" handler in ") + state;
        }
    }
    QSet<QString> visited;
    QStringList pending = {states.first()};
    while (!pending.isEmpty()) {
        const QString state = pending.takeFirst();
        if (visited.contains(state))
            continue;
        visited.insert(state);
        for (const Row &row : table.rows) {
            const QString next = row.value(QStringLiteral("Next state"));
            if (row.value(QStringLiteral("State")) == state
                && states.contains(next) && !visited.contains(next)) {
                pending.append(next);
            }
        }
    }
    for (const QString &state : states) {
        if (!visited.contains(state))
            return title + QStringLiteral(": unreachable state ") + state;
    }
    return {};
}

QString collectCaseReferences(const Table &table, const QString &column,
                              const QSet<QString> &planned,
                              QSet<QString> &referenced)
{
    if (!table.ok())
        return table.error;
    for (const Row &row : table.rows) {
        const QStringList names = splitList(row.value(column));
        if (names.isEmpty())
            return QStringLiteral("missing test oracle for table row");
        for (const QString &name : names) {
            if (!planned.contains(name))
                return QStringLiteral("unplanned test oracle: ") + name;
            referenced.insert(name);
        }
    }
    return {};
}

} // namespace

void CallHandoffDocTest::sourceEveryMessageHasAFiniteHandler()
{
    const Table table =
        parseTable(m_document, QStringLiteral("Source transitions"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    const QString error = transitionError(
        table, kSourceStates, QStringLiteral("source"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
}

void CallHandoffDocTest::targetEveryMessageHasAFiniteHandler()
{
    const Table table =
        parseTable(m_document, QStringLiteral("Target transitions"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    const QString error = transitionError(
        table, kTargetStates, QStringLiteral("target"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
}

void CallHandoffDocTest::everyFaultHasAScheduledBranchAndTest()
{
    const Table table =
        parseTable(m_document, QStringLiteral("Fault schedules"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    QStringList faults;
    for (const Row &row : table.rows) {
        faults.append(row.value(QStringLiteral("Fault")));
        QVERIFY(!row.value(QStringLiteral("Branch it exercises")).isEmpty());
        QVERIFY(!row.value(QStringLiteral("Expected outcome")).isEmpty());
    }
    QCOMPARE(faults, kFaults);
}

void CallHandoffDocTest::invariantsAreNamedAndHaveAnOracle()
{
    const Table table = parseTable(m_document, QStringLiteral("Invariants"));
    QVERIFY2(table.ok(), qPrintable(table.error));
    QStringList ids;
    for (const Row &row : table.rows) {
        ids.append(row.value(QStringLiteral("ID")));
        QVERIFY2(row.value(QStringLiteral("Statement")).size() > 40,
                 qPrintable(row.value(QStringLiteral("ID"))));
        QVERIFY(!row.value(QStringLiteral("Enforced by")).isEmpty());
    }
    QCOMPARE(ids, kInvariants);
}

void CallHandoffDocTest::everyReferencedCaseIsPlannedOnce()
{
    static const QRegularExpression casePattern(
        QStringLiteral("^[a-z][a-z0-9-]*\\.[a-z][a-z0-9-]*$"));
    const Table plannedTable =
        parseTable(m_document, QStringLiteral("Planned PJ-HO-05 cases"));
    QVERIFY2(plannedTable.ok(), qPrintable(plannedTable.error));
    QSet<QString> planned;
    for (const Row &row : plannedTable.rows) {
        const QString name = row.value(QStringLiteral("Case"));
        QVERIFY2(casePattern.match(name).hasMatch(), qPrintable(name));
        QVERIFY2(!planned.contains(name), qPrintable(name));
        QVERIFY(!row.value(QStringLiteral("Covers")).isEmpty());
        planned.insert(name);
    }

    QSet<QString> referenced;
    for (const QString &title : {QStringLiteral("Source transitions"),
                                 QStringLiteral("Target transitions"),
                                 QStringLiteral("Fault schedules"),
                                 QStringLiteral("Protocol constants"),
                                 QStringLiteral("Invariants")}) {
        const QString column = title == QStringLiteral("Invariants")
            ? QStringLiteral("Enforced by") : QStringLiteral("PJ-HO-05 test");
        const QString error = collectCaseReferences(
            parseTable(m_document, title), column, planned, referenced);
        QVERIFY2(error.isEmpty(), qPrintable(title + QStringLiteral(": ") + error));
    }
    for (const QString &name : planned)
        QVERIFY2(referenced.contains(name), qPrintable(name));
}

void CallHandoffDocTest::everyTransitionNeedsItsOwnOracle()
{
    const Table plannedTable =
        parseTable(m_document, QStringLiteral("Planned PJ-HO-05 cases"));
    QVERIFY2(plannedTable.ok(), qPrintable(plannedTable.error));
    QSet<QString> planned;
    for (const Row &row : plannedTable.rows)
        planned.insert(row.value(QStringLiteral("Case")));

    for (const QString &title : {QStringLiteral("Source transitions"),
                                 QStringLiteral("Target transitions")}) {
        Table table = parseTable(m_document, title);
        QVERIFY2(table.ok(), qPrintable(table.error));
        QVERIFY(!table.rows.isEmpty());
        QSet<QString> referenced;
        QVERIFY(collectCaseReferences(table, QStringLiteral("PJ-HO-05 test"),
                                      planned, referenced).isEmpty());
        for (int i = 0; i < table.rows.size(); ++i) {
            Table missingOracle = table;
            missingOracle.rows[i].remove(QStringLiteral("PJ-HO-05 test"));
            referenced.clear();
            QVERIFY2(!collectCaseReferences(missingOracle,
                         QStringLiteral("PJ-HO-05 test"), planned, referenced)
                          .isEmpty(), qPrintable(title));
        }
    }
}

QTEST_APPLESS_MAIN(CallHandoffDocTest)

#include "CallHandoffDocTest.moc"
