#include <QFile>
#include <QHash>
#include <QList>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtTest>

namespace {

QString sourceRoot()
{
#ifdef LIGHTNING_SOURCE_DIR
    return QStringLiteral(LIGHTNING_SOURCE_DIR);
#else
    return {};
#endif
}

QString readSource(const QString &relative)
{
    QFile file(sourceRoot() + QLatin1Char('/') + relative);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QString::fromUtf8(file.readAll());
}

void blankRange(QString &out, qsizetype from, qsizetype to)
{
    for (qsizetype k = from; k < to; ++k) {
        if (out.at(k) != QLatin1Char('\n'))
            out[k] = QLatin1Char(' ');
    }
}

// Blanks comments and literals so that a detector scans code only.
QString codeOnly(const QString &src)
{
    QString out = src;
    const qsizetype n = src.size();
    qsizetype i = 0;
    while (i < n) {
        const QChar c = src.at(i);
        const QChar next = i + 1 < n ? src.at(i + 1) : QChar();
        if (c == QLatin1Char('/') && next == QLatin1Char('/')) {
            const qsizetype end = src.indexOf(QLatin1Char('\n'), i);
            const qsizetype stop = end < 0 ? n : end;
            blankRange(out, i, stop);
            i = stop;
            continue;
        }
        if (c == QLatin1Char('/') && next == QLatin1Char('*')) {
            const qsizetype end = src.indexOf(QLatin1String("*/"), i + 2);
            const qsizetype stop = end < 0 ? n : end + 2;
            blankRange(out, i, stop);
            i = stop;
            continue;
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            qsizetype j = i + 1;
            while (j < n && src.at(j) != c) {
                if (src.at(j) == QLatin1Char('\\'))
                    ++j;
                ++j;
            }
            const qsizetype stop = j < n ? j + 1 : n;
            blankRange(out, i, stop);
            i = stop;
            continue;
        }
        ++i;
    }
    return out;
}

QSet<QString> declaredFunctions(const QString &header)
{
    QSet<QString> names;
    static const QRegularExpression re(
        QStringLiteral("^\\s*((?:unsigned\\s+long\\s+long|unsigned\\s+char|char|void|int|long|"
                       "unsigned|uint[0-9]+_t|size_t|double|bool))\\s*(\\*?)\\s*"
                       "(mx_rust_[a-z0-9_]+)\\s*\\([^;]*?\\);"),
        QRegularExpression::MultilineOption | QRegularExpression::DotMatchesEverythingOption);
    auto it = re.globalMatch(codeOnly(header));
    while (it.hasNext())
        names.insert(it.next().captured(3));
    return names;
}

QSet<QString> stringReturningFunctions(const QString &header)
{
    QSet<QString> names;
    static const QRegularExpression re(
        QStringLiteral("^\\s*char\\s*\\*\\s*(mx_rust_[a-z0-9_]+)\\s*\\([^;]*?\\);"),
        QRegularExpression::MultilineOption | QRegularExpression::DotMatchesEverythingOption);
    auto it = re.globalMatch(codeOnly(header));
    while (it.hasNext())
        names.insert(it.next().captured(1));
    return names;
}

QString blockBetween(const QString &text, const QString &begin, const QString &end)
{
    const qsizetype start = text.indexOf(begin);
    if (start < 0)
        return {};
    const qsizetype after = start + begin.size();
    const qsizetype stop = text.indexOf(end, after);
    if (stop < 0)
        return {};
    const QString block = text.mid(after, stop - after);
    const qsizetype fence = block.indexOf(QLatin1String("```tsv"));
    if (fence < 0)
        return {};
    const qsizetype body = fence + qsizetype(6);
    const qsizetype close = block.indexOf(QLatin1String("```"), body);
    return close < 0 ? QString() : block.mid(body, close - body);
}

QStringList tsvRows(const QString &block)
{
    QStringList rows;
    const QStringList lines = block.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty())
            rows.append(trimmed);
    }
    return rows;
}

struct InventoryRow
{
    QStringList cells;
    QString name() const { return cells.value(0); }
    QString kind() const { return cells.value(1); }
    QString correlation() const { return cells.value(3); }
    QString refusal() const { return cells.value(4); }
    QString terminal() const { return cells.value(5); }
    QString generation() const { return cells.value(6); }
    QString consumer() const { return cells.value(7); }
    QString test() const { return cells.value(8); }
    QString note() const { return cells.value(9); }
};

QStringList coverageIssues(const QSet<QString> &declared,
                           const QList<InventoryRow> &rows)
{
    QStringList issues;
    QSet<QString> seen;
    for (const InventoryRow &row : rows) {
        if (seen.contains(row.name()))
            issues.append(QStringLiteral("duplicate inventory row: %1").arg(row.name()));
        seen.insert(row.name());
    }
    for (const QString &name : declared) {
        if (!seen.contains(name))
            issues.append(QStringLiteral("declaration missing from inventory: %1").arg(name));
    }
    for (const QString &name : seen) {
        if (!declared.contains(name))
            issues.append(QStringLiteral("inventory row names no declaration: %1").arg(name));
    }
    return issues;
}

struct MethodRange
{
    QString name;
    qsizetype start = 0;
    qsizetype end = 0;
};

QList<MethodRange> wrapperRanges(const QString &code)
{
    QList<MethodRange> ranges;
    static const QRegularExpression def(
        QStringLiteral("\\bRustSdkMatrixClient::([A-Za-z_][A-Za-z0-9_]*)\\s*\\("));
    auto it = def.globalMatch(code);
    while (it.hasNext()) {
        const auto match = it.next();
        qsizetype i = match.capturedEnd() - 1;
        int depth = 0;
        for (; i < code.size(); ++i) {
            if (code.at(i) == QLatin1Char('('))
                ++depth;
            else if (code.at(i) == QLatin1Char(')') && --depth == 0)
                break;
        }
        const qsizetype body = code.indexOf(QLatin1Char('{'), i);
        if (body < 0 || body - i > 400 || code.mid(i + 1, body - i - 1).contains(QLatin1Char(';')))
            continue;
        depth = 0;
        qsizetype end = body;
        for (; end < code.size(); ++end) {
            if (code.at(end) == QLatin1Char('{'))
                ++depth;
            else if (code.at(end) == QLatin1Char('}') && --depth == 0)
                break;
        }
        ranges.append(MethodRange{match.captured(1), body, end});
    }
    return ranges;
}

QString enclosingWrapper(const QList<MethodRange> &ranges, qsizetype pos)
{
    const MethodRange *best = nullptr;
    for (const MethodRange &range : ranges) {
        if (pos >= range.start && pos <= range.end
            && (!best || range.end - range.start < best->end - best->start))
            best = &range;
    }
    return best ? best->name : QStringLiteral("<free>");
}

bool isControlHeader(const QString &code, qsizetype closeParen)
{
    qsizetype depth = 0;
    qsizetype open = closeParen;
    for (; open >= 0; --open) {
        if (code.at(open) == QLatin1Char(')'))
            ++depth;
        else if (code.at(open) == QLatin1Char('(') && --depth == 0)
            break;
    }
    qsizetype k = open - 1;
    while (k >= 0 && code.at(k).isSpace())
        --k;
    QString word;
    while (k >= 0 && (code.at(k).isLetterOrNumber() || code.at(k) == QLatin1Char('_'))) {
        word.prepend(code.at(k));
        --k;
    }
    return word == QLatin1String("if") || word == QLatin1String("while")
        || word == QLatin1String("for") || word == QLatin1String("switch")
        || word == QLatin1String("else");
}

// A statement may follow a braced block, a semicolon, or an unbraced control
// header such as `if (ready)` or `else`.
bool isStatementStart(const QString &code, qsizetype i)
{
    qsizetype k = i - 1;
    while (k >= 0 && code.at(k).isSpace())
        --k;
    if (k < 0)
        return true;
    const QChar prev = code.at(k);
    if (prev == QLatin1Char(';') || prev == QLatin1Char('{') || prev == QLatin1Char('}'))
        return true;
    if (prev == QLatin1Char(')'))
        return isControlHeader(code, k);
    if (prev.isLetter() || prev == QLatin1Char('_')) {
        qsizetype t = k;
        QString word;
        while (t >= 0 && (code.at(t).isLetterOrNumber() || code.at(t) == QLatin1Char('_'))) {
            word.prepend(code.at(t));
            --t;
        }
        return word == QLatin1String("else");
    }
    return false;
}

struct DiscardSite
{
    QString wrapper;
    QString ffi;
};

QList<DiscardSite> discardedStringCalls(const QString &source,
                                        const QSet<QString> &stringReturning)
{
    const QString code = codeOnly(source);
    const QList<MethodRange> ranges = wrapperRanges(code);
    QList<DiscardSite> found;
    const QRegularExpression ffi(QStringLiteral("\\b(mx_rust_[a-z0-9_]+)\\s*\\("));
    const auto add = [&](qsizetype pos, const QString &name) {
        found.append(DiscardSite{enclosingWrapper(ranges, pos), name});
    };
    for (qsizetype i = code.indexOf(QLatin1String("takeRustString")); i >= 0;
         i = code.indexOf(QLatin1String("takeRustString"), i + 1)) {
        if (!isStatementStart(code, i))
            continue;
        const auto match = ffi.match(code, i);
        if (match.hasMatch())
            add(i, match.captured(1));
    }
    // An explicit (void) cast discards the value just as a bare statement does.
    static const QRegularExpression explicitCast(
        QStringLiteral("\\(\\s*void\\s*\\)\\s*(takeRustString|mx_rust_[a-z0-9_]+)\\s*\\("));
    auto castIt = explicitCast.globalMatch(code);
    while (castIt.hasNext()) {
        const auto match = castIt.next();
        if (match.captured(1) == QLatin1String("takeRustString")) {
            const auto inner = ffi.match(code, match.capturedStart(1));
            if (inner.hasMatch())
                add(match.capturedStart(), inner.captured(1));
        } else {
            add(match.capturedStart(), match.captured(1));
        }
    }
    // A bare call after a braced or unbraced control header is the same defect.
    auto it = ffi.globalMatch(code);
    while (it.hasNext()) {
        const auto match = it.next();
        if (!stringReturning.contains(match.captured(1)))
            continue;
        if (!isStatementStart(code, match.capturedStart()))
            continue;
        const qsizetype stmtStart = match.capturedStart() - 1;
        const QString before = code.mid(qMax<qsizetype>(0, stmtStart - 20),
                                        match.capturedStart() - stmtStart + 20);
        if (before.contains(QLatin1String("(void)")))
            continue;
        add(match.capturedStart(), match.captured(1));
    }
    return found;
}

struct IgnoredRow
{
    QString ffi;
    QString wrapper;
    QString category;
    QString contract;
};

QList<IgnoredRow> ignoredRows(const QStringList &lines)
{
    QList<IgnoredRow> rows;
    for (const QString &line : lines) {
        const QStringList cells = line.split(QLatin1Char('\t'));
        if (cells.size() >= 5)
            rows.append(IgnoredRow{cells.at(1), cells.at(2), cells.at(3), cells.at(4)});
    }
    return rows;
}

QStringList ignoredIdentityIssues(const QList<DiscardSite> &sourceSites,
                                  const QList<IgnoredRow> &documented,
                                  const QHash<QString, InventoryRow> &inventory)
{
    QHash<QString, int> sourceCounts;
    for (const DiscardSite &site : sourceSites)
        ++sourceCounts[site.wrapper + QLatin1Char('|') + site.ffi];
    QHash<QString, int> documentedCounts;
    for (const IgnoredRow &row : documented)
        ++documentedCounts[row.wrapper + QLatin1Char('|') + row.ffi];
    QStringList issues;
    for (auto it = sourceCounts.cbegin(); it != sourceCounts.cend(); ++it) {
        if (documentedCounts.value(it.key()) == 0)
            issues.append(QStringLiteral("undocumented discarded result at wrapper: %1")
                              .arg(QString(it.key()).replace(QLatin1Char('|'), QLatin1String(" -> "))));
        else if (documentedCounts.value(it.key()) != it.value())
            issues.append(QStringLiteral("discarded-result count differs for %1: source %2, inventory %3")
                              .arg(QString(it.key()).replace(QLatin1Char('|'), QLatin1String(" -> ")),
                                   QString::number(it.value()),
                                   QString::number(documentedCounts.value(it.key()))));
    }
    for (auto it = documentedCounts.cbegin(); it != documentedCounts.cend(); ++it) {
        if (!sourceCounts.contains(it.key()))
            issues.append(QStringLiteral("inventory names an absent discarded result at wrapper: %1")
                              .arg(QString(it.key()).replace(QLatin1Char('|'), QLatin1String(" -> "))));
    }
    static const QSet<QString> categories = {QStringLiteral("legacy-contract"),
                                             QStringLiteral("fire-and-forget")};
    for (const IgnoredRow &row : documented) {
        if (!categories.contains(row.category)) {
            issues.append(QStringLiteral("ignored return has unknown category: %1").arg(row.ffi));
            continue;
        }
        if (!inventory.contains(row.ffi)) {
            issues.append(QStringLiteral("ignored return names no inventory row: %1").arg(row.ffi));
            continue;
        }
        const InventoryRow &inv = inventory.value(row.ffi);
        if (row.category == QLatin1String("legacy-contract")) {
            if (row.contract.isEmpty() || !inv.terminal().contains(row.contract)) {
                issues.append(QStringLiteral("%1 names outcome %2 but its terminal is %3")
                                  .arg(row.ffi, row.contract, inv.terminal()));
            }
        } else if (!inv.terminal().startsWith(QLatin1String("n/a"))
                   || !row.contract.startsWith(QLatin1String("none"))) {
            issues.append(QStringLiteral("%1 is fire-and-forget but names a terminal outcome: %2 / %3")
                              .arg(row.ffi, row.contract, inv.terminal()));
        }
    }
    return issues;
}

InventoryRow rowFromCells(const QStringList &cells)
{
    InventoryRow row;
    row.cells = cells;
    return row;
}

struct ResidualRow
{
    QString name;
    QString kind;
    QString identity;
    QString disposition;
};

QList<ResidualRow> residualRows(const QStringList &lines)
{
    QList<ResidualRow> rows;
    for (const QString &line : lines) {
        const QStringList cells = line.split(QLatin1Char('\t'));
        if (cells.size() >= 4)
            rows.append(ResidualRow{cells.at(0), cells.at(1), cells.at(2), cells.at(3)});
    }
    return rows;
}

bool hasBridgeOperationId(const QString &correlation)
{
    static const QRegularExpression usable(
        QStringLiteral("\\b(op_id|request_id|flow_id|transaction_id|generation|uia_id|homeserver)\\b"));
    return usable.match(correlation).hasMatch();
}

bool hasBlockingCompletionGap(const InventoryRow &row)
{
    return row.note().startsWith(QLatin1String("BLOCKING completion gap:"));
}

QStringList residualIssues(const QList<InventoryRow> &inventory,
                           const QList<ResidualRow> &residuals)
{
    static const QSet<QString> asyncKinds = {
        QStringLiteral("accepted"), QStringLiteral("job"), QStringLiteral("send"),
        QStringLiteral("sub"), QStringLiteral("auth"), QStringLiteral("control")};
    static const QSet<QString> dispositions = {
        QStringLiteral("lifecycle"), QStringLiteral("subscription"),
        QStringLiteral("sdk-send"), QStringLiteral("control"),
        QStringLiteral("blocking-follow-up")};
    QHash<QString, InventoryRow> byName;
    QStringList expected;
    for (const InventoryRow &row : inventory) {
        byName.insert(row.name(), row);
        if (asyncKinds.contains(row.kind())
            && (!hasBridgeOperationId(row.correlation()) || hasBlockingCompletionGap(row)))
            expected.append(row.name());
    }
    QSet<QString> declared;
    QStringList issues;
    for (const ResidualRow &row : residuals) {
        if (declared.contains(row.name))
            issues.append(QStringLiteral("duplicate residual row: %1").arg(row.name));
        declared.insert(row.name);
        if (!byName.contains(row.name)) {
            issues.append(QStringLiteral("residual names no inventory row: %1").arg(row.name));
            continue;
        }
        const InventoryRow inv = byName.value(row.name);
        if (!asyncKinds.contains(inv.kind()))
            issues.append(QStringLiteral("%1 is not an asynchronous row").arg(row.name));
        if (inv.kind() != row.kind)
            issues.append(QStringLiteral("%1 residual kind %2 does not match inventory %3")
                              .arg(row.name, row.kind, inv.kind()));
        if (inv.correlation() != row.identity)
            issues.append(QStringLiteral("%1 residual identity is stale").arg(row.name));
        if (!dispositions.contains(row.disposition)) {
            issues.append(QStringLiteral("%1 has unknown disposition %2")
                              .arg(row.name, row.disposition));
            continue;
        }
        if (row.disposition == QLatin1String("lifecycle")
            && inv.kind() != QLatin1String("auth"))
            issues.append(QStringLiteral("%1 uses lifecycle outside auth").arg(row.name));
        if (row.disposition == QLatin1String("subscription")
            && inv.kind() != QLatin1String("sub"))
            issues.append(QStringLiteral("%1 uses subscription outside sub").arg(row.name));
        if (row.disposition == QLatin1String("control")
            && inv.kind() != QLatin1String("control"))
            issues.append(QStringLiteral("%1 uses control outside control").arg(row.name));
        if (row.disposition == QLatin1String("blocking-follow-up")
            && (inv.kind() == QLatin1String("auth") || inv.kind() == QLatin1String("sub")
                || inv.kind() == QLatin1String("control")))
            issues.append(QStringLiteral("%1 blocks a lifecycle/subscription/control row")
                              .arg(row.name));
        if (row.disposition == QLatin1String("blocking-follow-up")
            && !inv.correlation().contains(QLatin1String("additive entry point required"))
            && !hasBlockingCompletionGap(inv))
            issues.append(QStringLiteral("%1 is blocking without a declared completion gap")
                              .arg(row.name));
        if (hasBlockingCompletionGap(inv)
            && row.disposition != QLatin1String("blocking-follow-up"))
            issues.append(QStringLiteral("%1 has an unresolved completion path").arg(row.name));
        if (row.disposition == QLatin1String("sdk-send")
            && !(inv.kind() == QLatin1String("send")
                 && (inv.terminal().contains(QLatin1String("timeline"))
                     || inv.terminal().contains(QLatin1String("thread")))))
            issues.append(QStringLiteral("%1 is not an SDK timeline/thread send").arg(row.name));
        if (hasBridgeOperationId(inv.correlation()) && !hasBlockingCompletionGap(inv))
            issues.append(QStringLiteral("residual row already has an operation id: %1")
                              .arg(row.name));
    }
    for (const QString &name : expected) {
        if (!declared.contains(name))
            issues.append(QStringLiteral("asynchronous residual is not declared: %1").arg(name));
    }
    return issues;
}

} // namespace

class FfiWrapperContractTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void inventoryCoversEveryDeclaration();
    void everyAsyncRowDeclaresOutcomeContract();
    void everySyncOrControlRowHasAnExclusionReason();
    void ignoredReturnSitesMatchTheDocumentedList();
    void namedRefusalWrappersNoLongerDiscardStartErrors();
    void theIgnoredReturnDetectorRejectsNewDiscards();
    void movingAnIgnoredReturnExceptionIsRejected();
    void theCoverageCheckerRejectsMissingAndOrphanRows();
    void theInventoryTotalsMatchTheInspection();
    void accountAndExportWrappersInvokeTheBackendOncePerStart();
    void residualAsyncIdentitiesAreDeclared();
    void theResidualGateRejectsAnUnexplainedAsyncRow();
    void sdkSendsKeepOneSdkQueueOwner();
    void mediaSendsNeedNoOpenView();
    void backgroundConfigurationDoesNotInventResultEvents();
};

void FfiWrapperContractTest::inventoryCoversEveryDeclaration()
{
    if (sourceRoot().isEmpty())
        QFAIL("LIGHTNING_SOURCE_DIR not defined for this target: the scan cannot run");
    const QString header = readSource(QStringLiteral("rust/include/matrix_rust.h"));
    QVERIFY2(!header.isEmpty(), "rust/include/matrix_rust.h is unreadable");
    const QSet<QString> declared = declaredFunctions(header);
    QVERIFY2(declared.size() > 300,
             qPrintable(QStringLiteral("parsed only %1 declarations").arg(declared.size())));

    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    if (doc.isEmpty()) {
        const QString source = readSource(QStringLiteral("src/matrix/RustSdkMatrixClient.cpp"));
        const QList<DiscardSite> sites =
            discardedStringCalls(source, stringReturningFunctions(header));
        QVERIFY2(sites.isEmpty(),
                 qPrintable(QStringLiteral("inventory missing; source already discards %1 string "
                                           "results, first %2 in %3")
                                .arg(sites.size())
                                .arg(sites.first().ffi, sites.first().wrapper)));
        QFAIL("docs/ffi-operation-inventory.md is unreadable");
    }
    const QString block = blockBetween(doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
                                       QStringLiteral("<!-- ffi-inventory:end -->"));
    QVERIFY2(!block.isEmpty(), "inventory block is missing or malformed");
    QList<InventoryRow> rows;
    for (const QString &line : tsvRows(block)) {
        const QStringList cells = line.split(QLatin1Char('\t'));
        QVERIFY2(cells.size() == 10,
                 qPrintable(QStringLiteral("inventory row has %1 columns, expected 10: %2")
                                .arg(cells.size())
                                .arg(line.left(80))));
        rows.append(rowFromCells(cells));
    }
    const QStringList issues = coverageIssues(declared, rows);
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::everyAsyncRowDeclaresOutcomeContract()
{
    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!doc.isEmpty(), "inventory is unreadable");
    const QStringList lines = tsvRows(blockBetween(
        doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
        QStringLiteral("<!-- ffi-inventory:end -->")));
    QVERIFY2(!lines.isEmpty(), "inventory block is empty");
    static const QSet<QString> kinds = {
        QStringLiteral("sync"), QStringLiteral("accepted"), QStringLiteral("job"),
        QStringLiteral("sub"), QStringLiteral("auth"), QStringLiteral("send"),
        QStringLiteral("control")};
    QStringList issues;
    for (const QString &line : lines) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        if (!kinds.contains(row.kind())) {
            issues.append(QStringLiteral("%1 has unknown kind %2").arg(row.name(), row.kind()));
            continue;
        }
        for (const QString &field : {row.correlation(), row.refusal(), row.terminal(),
                                     row.generation(), row.consumer(), row.test(), row.note()}) {
            if (field.trimmed().isEmpty()) {
                issues.append(QStringLiteral("%1 has an empty contract field").arg(row.name()));
                break;
            }
        }
        if ((row.kind() == QLatin1String("accepted") || row.kind() == QLatin1String("job")
             || row.kind() == QLatin1String("send"))
            && (row.terminal().startsWith(QLatin1String("n/a")) || row.correlation().trimmed().isEmpty())) {
            issues.append(QStringLiteral("%1 is asynchronous but declares no terminal route")
                              .arg(row.name()));
        }
    }
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::everySyncOrControlRowHasAnExclusionReason()
{
    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!doc.isEmpty(), "inventory is unreadable");
    const QStringList lines = tsvRows(blockBetween(
        doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
        QStringLiteral("<!-- ffi-inventory:end -->")));
    QStringList issues;
    for (const QString &line : lines) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        if ((row.kind() == QLatin1String("sync") || row.kind() == QLatin1String("control"))
            && row.note().trimmed().isEmpty()) {
            issues.append(QStringLiteral("%1 has no exclusion reason").arg(row.name()));
        }
    }
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::ignoredReturnSitesMatchTheDocumentedList()
{
    if (sourceRoot().isEmpty())
        QFAIL("LIGHTNING_SOURCE_DIR not defined for this target: the scan cannot run");
    const QString header = readSource(QStringLiteral("rust/include/matrix_rust.h"));
    const QString source = readSource(QStringLiteral("src/matrix/RustSdkMatrixClient.cpp"));
    QVERIFY2(!header.isEmpty() && !source.isEmpty(), "header or wrapper source is unreadable");
    const QList<DiscardSite> sites =
        discardedStringCalls(source, stringReturningFunctions(header));

    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    const QList<IgnoredRow> rows = ignoredRows(tsvRows(blockBetween(
        doc, QStringLiteral("<!-- ffi-ignored-returns:begin -->"),
        QStringLiteral("<!-- ffi-ignored-returns:end -->"))));
    QHash<QString, InventoryRow> inventory;
    for (const QString &line : tsvRows(blockBetween(
             doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
             QStringLiteral("<!-- ffi-inventory:end -->")))) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        inventory.insert(row.name(), row);
    }
    const QStringList issues = ignoredIdentityIssues(sites, rows, inventory);
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
    QVERIFY2(!sites.isEmpty(),
             "the detector found no discarded results: it would guard nothing");
}

void FfiWrapperContractTest::namedRefusalWrappersNoLongerDiscardStartErrors()
{
    if (sourceRoot().isEmpty())
        QFAIL("LIGHTNING_SOURCE_DIR not defined for this target: the scan cannot run");
    const QString header = readSource(QStringLiteral("rust/include/matrix_rust.h"));
    const QString source = readSource(QStringLiteral("src/matrix/RustSdkMatrixClient.cpp"));
    QVERIFY2(!header.isEmpty() && !source.isEmpty(), "header or wrapper source is unreadable");
    static const QSet<QString> named = {
        QStringLiteral("mx_rust_request_event_source"),
        QStringLiteral("mx_rust_event_at_timestamp"),
        QStringLiteral("mx_rust_local_search"),
        QStringLiteral("mx_rust_set_room_member_display_name"),
        QStringLiteral("mx_rust_set_room_member_avatar"),
        QStringLiteral("mx_rust_media_history_page"),
        QStringLiteral("mx_rust_room_widgets"),
        QStringLiteral("mx_rust_room_bridges"),
        QStringLiteral("mx_rust_search_index_stats"),
        QStringLiteral("mx_rust_search_index_all_pause"),
        QStringLiteral("mx_rust_search_index_all_cancel"),
        QStringLiteral("mx_rust_search_index_all_status"),
        QStringLiteral("mx_rust_request_backup_progress"),
    };
    QCOMPARE(named.size(), 13);

    QStringList issues;
    for (const DiscardSite &site : discardedStringCalls(
             source, stringReturningFunctions(header))) {
        if (named.contains(site.ffi)) {
            issues.append(QStringLiteral("%1 still discards %2")
                              .arg(site.wrapper, site.ffi));
        }
    }

    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!doc.isEmpty(), "inventory is unreadable");
    QSet<QString> documented;
    for (const QString &line : tsvRows(blockBetween(
             doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
             QStringLiteral("<!-- ffi-inventory:end -->")))) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        if (!named.contains(row.name()))
            continue;
        documented.insert(row.name());
        if (!row.refusal().startsWith(QLatin1String("checked"))) {
            issues.append(QStringLiteral("%1 does not document a checked refusal: %2")
                              .arg(row.name(), row.refusal()));
        }
    }
    for (const QString &name : named) {
        if (!documented.contains(name))
            issues.append(QStringLiteral("%1 has no inventory row").arg(name));
    }
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::theIgnoredReturnDetectorRejectsNewDiscards()
{
    const QSet<QString> strings = {QStringLiteral("mx_rust_alpha")};
    const auto names = [](const QList<DiscardSite> &sites) {
        QStringList out;
        for (const DiscardSite &site : sites)
            out.append(site.ffi);
        return out.join(QLatin1Char(','));
    };
    const QString discarded = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n    takeRustString(mx_rust_alpha(h, a));\n}\n");
    QCOMPARE(names(discardedStringCalls(discarded, strings)), QStringLiteral("mx_rust_alpha"));

    const QString bare = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n    mx_rust_alpha(h, a);\n}\n");
    QCOMPARE(names(discardedStringCalls(bare, strings)), QStringLiteral("mx_rust_alpha"));

    const QString unbraced = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n    if (ready)\n"
        "        takeRustString(mx_rust_alpha(h, a));\n}\n");
    QCOMPARE(names(discardedStringCalls(unbraced, strings)), QStringLiteral("mx_rust_alpha"));

    const QString unbracedBare = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n    if (ready)\n        mx_rust_alpha(h, a);\n}\n");
    QCOMPARE(names(discardedStringCalls(unbracedBare, strings)), QStringLiteral("mx_rust_alpha"));

    const QString explicitCast = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n    (void)takeRustString(mx_rust_alpha(h, a));\n}\n");
    QCOMPARE(names(discardedStringCalls(explicitCast, strings)), QStringLiteral("mx_rust_alpha"));

    const QString consumed = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n"
        "    const QString r = takeRustString(mx_rust_alpha(h, a));\n"
        "    if (!r.isEmpty()) qCWarning(lc) << r;\n}\n");
    QVERIFY(discardedStringCalls(consumed, strings).isEmpty());

    const QString inCondition = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n"
        "    if (!takeRustString(mx_rust_alpha(h, a)).isEmpty()) return;\n}\n");
    QVERIFY(discardedStringCalls(inCondition, strings).isEmpty());

    const QString inReturn = QStringLiteral(
        "QString RustSdkMatrixClient::f()\n{\n"
        "    return takeRustString(mx_rust_alpha(h, a));\n}\n");
    QVERIFY(discardedStringCalls(inReturn, strings).isEmpty());

    const QString inArgument = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n"
        "    const QString r = g(takeRustString(mx_rust_alpha(h, a)));\n}\n");
    QVERIFY(discardedStringCalls(inArgument, strings).isEmpty());
}

void FfiWrapperContractTest::movingAnIgnoredReturnExceptionIsRejected()
{
    const QString source = QStringLiteral(
        "void RustSdkMatrixClient::f()\n{\n    takeRustString(mx_rust_alpha(h, a));\n}\n");
    const QList<DiscardSite> sites =
        discardedStringCalls(source, {QStringLiteral("mx_rust_alpha")});
    QCOMPARE(sites.size(), qsizetype(1));
    QCOMPARE(sites.first().wrapper, QStringLiteral("f"));

    QHash<QString, InventoryRow> inventory;
    inventory.insert(QStringLiteral("mx_rust_alpha"),
                     rowFromCells({QStringLiteral("mx_rust_alpha"), QStringLiteral("sync"),
                                   QStringLiteral("f"), QStringLiteral("none"),
                                   QStringLiteral("n/a"), QStringLiteral("n/a"),
                                   QStringLiteral("none"), QStringLiteral("none"),
                                   QStringLiteral("t"), QStringLiteral("synchronous")}));
    const IgnoredRow correct{QStringLiteral("mx_rust_alpha"), QStringLiteral("f"),
                             QStringLiteral("fire-and-forget"),
                             QStringLiteral("none (no poll event; synchronous path)")};
    QVERIFY(ignoredIdentityIssues(sites, {correct}, inventory).isEmpty());

    IgnoredRow moved = correct;
    moved.wrapper = QStringLiteral("g");
    QVERIFY(!ignoredIdentityIssues(sites, {moved}, inventory).isEmpty());

    IgnoredRow wrongOutcome = correct;
    wrongOutcome.category = QStringLiteral("legacy-contract");
    wrongOutcome.contract = QStringLiteral("missing_event");
    QVERIFY(!ignoredIdentityIssues(sites, {wrongOutcome}, inventory).isEmpty());
}

void FfiWrapperContractTest::theCoverageCheckerRejectsMissingAndOrphanRows()
{
    const QSet<QString> declared = {QStringLiteral("mx_rust_a"), QStringLiteral("mx_rust_b")};
    const InventoryRow a = rowFromCells({QStringLiteral("mx_rust_a"), QStringLiteral("sync"),
                                         QStringLiteral("w"), QStringLiteral("none"),
                                         QStringLiteral("n/a"), QStringLiteral("n/a"),
                                         QStringLiteral("none"), QStringLiteral("w"),
                                         QStringLiteral("t"), QStringLiteral("why")});
    QVERIFY(coverageIssues(declared, {a}).size() == 1);
    const InventoryRow b = rowFromCells({QStringLiteral("mx_rust_b"), QStringLiteral("sync"),
                                         QStringLiteral("w"), QStringLiteral("none"),
                                         QStringLiteral("n/a"), QStringLiteral("n/a"),
                                         QStringLiteral("none"), QStringLiteral("w"),
                                         QStringLiteral("t"), QStringLiteral("why")});
    QVERIFY(coverageIssues(declared, {a, b}).isEmpty());
    const InventoryRow orphan = rowFromCells({QStringLiteral("mx_rust_c"), QStringLiteral("sync"),
                                              QStringLiteral("w"), QStringLiteral("none"),
                                              QStringLiteral("n/a"), QStringLiteral("n/a"),
                                              QStringLiteral("none"), QStringLiteral("w"),
                                              QStringLiteral("t"), QStringLiteral("why")});
    QVERIFY(coverageIssues(declared, {a, b, orphan}).size() == 1);
}

void FfiWrapperContractTest::theInventoryTotalsMatchTheInspection()
{
    const QString header = readSource(QStringLiteral("rust/include/matrix_rust.h"));
    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!header.isEmpty() && !doc.isEmpty(), "header or inventory is unreadable");
    const int declared = declaredFunctions(header).size();
    static const QRegularExpression total(
        QStringLiteral("Exported declarations: \\*\\*([0-9]+)\\*\\*"));
    const auto totalMatch = total.match(doc);
    QVERIFY(totalMatch.hasMatch());
    QCOMPARE(totalMatch.captured(1).toInt(), declared);

    QHash<QString, int> counted;
    for (const QString &line : tsvRows(blockBetween(
             doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
             QStringLiteral("<!-- ffi-inventory:end -->")))) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        ++counted[row.kind()];
    }
    const qsizetype kindsAt = doc.indexOf(QStringLiteral("Kinds: accepted "));
    QVERIFY(kindsAt >= 0);
    const QString kindsLine = doc.mid(kindsAt, doc.indexOf(QLatin1Char('\n'), kindsAt) - kindsAt);
    for (auto it = counted.cbegin(); it != counted.cend(); ++it) {
        const QRegularExpression kindRe(QStringLiteral("\\b%1 ([0-9]+)\\b").arg(it.key()));
        const auto kindMatch = kindRe.match(kindsLine);
        QVERIFY2(kindMatch.hasMatch(), qPrintable(QStringLiteral("no total for kind %1").arg(it.key())));
        QCOMPARE(kindMatch.captured(1).toInt(), it.value());
    }
}

void FfiWrapperContractTest::accountAndExportWrappersInvokeTheBackendOncePerStart()
{
    const QString source = readSource(QStringLiteral("src/matrix/RustSdkMatrixClient.cpp"));
    QVERIFY2(!source.isEmpty(), "the Rust wrapper source is unreadable");
    const QString code = codeOnly(source);
    const QList<MethodRange> ranges = wrapperRanges(code);
    const QHash<QString, QString> wrappers{
        { QStringLiteral("requestOAuthManagementUrl"),
          QStringLiteral("mx_rust_oauth_management_url") },
        { QStringLiteral("changePassword"),
          QStringLiteral("mx_rust_change_password") },
        { QStringLiteral("probePasswordChange"),
          QStringLiteral("mx_rust_password_change_probe") },
        { QStringLiteral("startRoomKeyExport"),
          QStringLiteral("mx_rust_export_room_keys") },
    };
    for (auto it = wrappers.cbegin(); it != wrappers.cend(); ++it) {
        const MethodRange *found = nullptr;
        for (const MethodRange &range : ranges) {
            if (range.name == it.key()) {
                found = &range;
                break;
            }
        }
        QVERIFY2(found, qPrintable(QStringLiteral("wrapper not found: %1").arg(it.key())));
        const QString body = code.mid(found->start, found->end - found->start);
        const QRegularExpression call(
            QStringLiteral("\\b%1(_scoped_strict|_scoped|_strict)?\\s*\\(")
                .arg(it.value()));
        int calls = 0;
        auto callIt = call.globalMatch(body);
        while (callIt.hasNext()) {
            callIt.next();
            ++calls;
        }
        QCOMPARE(calls,
                 it.key() == QStringLiteral("startRoomKeyExport") ? 4 : 1);
    }
}


void FfiWrapperContractTest::residualAsyncIdentitiesAreDeclared()
{
    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!doc.isEmpty(), "inventory is unreadable");
    QList<InventoryRow> inventory;
    for (const QString &line : tsvRows(blockBetween(
             doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
             QStringLiteral("<!-- ffi-inventory:end -->")))) {
        inventory.append(rowFromCells(line.split(QLatin1Char('\t'))));
    }
    const QList<ResidualRow> residuals = residualRows(tsvRows(blockBetween(
        doc, QStringLiteral("<!-- ffi-residuals:begin -->"),
        QStringLiteral("<!-- ffi-residuals:end -->"))));
    QVERIFY2(!inventory.isEmpty(), "inventory block is empty");
    QVERIFY2(!residuals.isEmpty(), "residual block is empty: nothing is declared");

    int expected = 0;
    for (const InventoryRow &row : inventory) {
        static const QSet<QString> asyncKinds = {
            QStringLiteral("accepted"), QStringLiteral("job"), QStringLiteral("send"),
            QStringLiteral("sub"), QStringLiteral("auth"), QStringLiteral("control")};
        if (asyncKinds.contains(row.kind())
            && (!hasBridgeOperationId(row.correlation()) || hasBlockingCompletionGap(row)))
            ++expected;
    }
    QVERIFY2(expected > 0, "the residual detector found no residual row: it guards nothing");
    QCOMPARE(residuals.size(), expected);
    const QStringList issues = residualIssues(inventory, residuals);
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::theResidualGateRejectsAnUnexplainedAsyncRow()
{
    const auto row = [](const QString &name, const QString &kind,
                        const QString &correlation, const QString &terminal) {
        return rowFromCells({name, kind, QStringLiteral("w"), correlation,
                             QStringLiteral("checked (error string)"), terminal,
                             QStringLiteral("lifecycle"), QStringLiteral("consumer"),
                             QStringLiteral("ffi-wrapper-contract"), QStringLiteral("note")});
    };
    const QString missing = QStringLiteral("room_id only (no op id; additive entry point required)");

    const QList<InventoryRow> unexplained{row(QStringLiteral("mx_rust_alpha"),
                                             QStringLiteral("accepted"), missing,
                                             QStringLiteral("room_tag_confirmed"))};
    QVERIFY(!residualIssues(unexplained, {}).isEmpty());

    const QList<ResidualRow> tracked{{QStringLiteral("mx_rust_alpha"),
                                      QStringLiteral("accepted"), missing,
                                      QStringLiteral("blocking-follow-up")}};
    QVERIFY(residualIssues(unexplained, tracked).isEmpty());

    const QList<ResidualRow> orphan{{QStringLiteral("mx_rust_beta"),
                                     QStringLiteral("accepted"), missing,
                                     QStringLiteral("blocking-follow-up")}};
    QVERIFY(!residualIssues(unexplained, orphan).isEmpty());

    const QList<InventoryRow> correlated{row(QStringLiteral("mx_rust_gamma"),
                                             QStringLiteral("accepted"),
                                             QStringLiteral("op_id"),
                                             QStringLiteral("room_tag_confirmed"))};
    QVERIFY(residualIssues(correlated, {}).isEmpty());
    const QList<ResidualRow> stale{{QStringLiteral("mx_rust_gamma"),
                                    QStringLiteral("accepted"), QStringLiteral("op_id"),
                                    QStringLiteral("blocking-follow-up")}};
    QVERIFY(!residualIssues(correlated, stale).isEmpty());

    InventoryRow completionGap = correlated.first();
    completionGap.cells[9] = QStringLiteral("BLOCKING completion gap: no correlated exception");
    QVERIFY(!residualIssues({completionGap}, {}).isEmpty());
    QVERIFY(residualIssues({completionGap}, stale).isEmpty());
    const QList<ResidualRow> falselyClosed{{QStringLiteral("mx_rust_gamma"),
                                            QStringLiteral("accepted"), QStringLiteral("op_id"),
                                            QStringLiteral("lifecycle")}};
    QVERIFY(residualIssues({completionGap}, falselyClosed).contains(
        QStringLiteral("mx_rust_gamma has an unresolved completion path")));

    const QList<InventoryRow> auth{row(QStringLiteral("mx_rust_delta"),
                                       QStringLiteral("auth"), QStringLiteral("none"),
                                       QStringLiteral("login_ok"))};
    const QList<ResidualRow> wrong{{QStringLiteral("mx_rust_delta"),
                                    QStringLiteral("auth"), QStringLiteral("none"),
                                    QStringLiteral("blocking-follow-up")}};
    QVERIFY(!residualIssues(auth, wrong).isEmpty());
    const QList<ResidualRow> lifecycleRow{{QStringLiteral("mx_rust_delta"),
                                           QStringLiteral("auth"), QStringLiteral("none"),
                                           QStringLiteral("lifecycle")}};
    QVERIFY(residualIssues(auth, lifecycleRow).isEmpty());
}

// A message is prepared after Send is pressed, and its room may be closed by
// then. Only the backend knows whether the room can still take it.
void FfiWrapperContractTest::mediaSendsNeedNoOpenView()
{
    const QString source = readSource(QStringLiteral("src/matrix/RustSdkMatrixClient.cpp"));
    QVERIFY2(!source.isEmpty(), "the Rust wrapper source is unreadable");
    const QString code = codeOnly(source);
    QSet<QString> wanted{
        QStringLiteral("sendAttachment"),         QStringLiteral("sendImageWithThumbnail"),
        QStringLiteral("sendVideo"),              QStringLiteral("sendVoiceMessage"),
        QStringLiteral("sendAttachmentBytes"),    QStringLiteral("sendCaptionedAttachmentBytes"),
        QStringLiteral("sendAttachmentBytesToRoom"), QStringLiteral("mediaUpload"),
        QStringLiteral("sendThreadAttachment"),   QStringLiteral("sendThreadAttachmentBytes"),
        QStringLiteral("sendThreadVideo"),        QStringLiteral("sendThreadVoiceMessage"),
        QStringLiteral("sendThreadImageWithThumbnail")};
    QStringList issues;
    for (const MethodRange &range : wrapperRanges(code)) {
        if (range.name == QLatin1String("sendTextMessage")
            || range.name == QLatin1String("sendReply")) {
            const QString text = code.mid(range.start, range.end - range.start);
            if (text.contains(QLatin1String("imelineActiveFor(")))
                issues.append(QStringLiteral("%1 ignores a closed room").arg(range.name));
            if (!text.contains(QLatin1String("textSendFailed(")))
                issues.append(QStringLiteral("%1 loses a refused text").arg(range.name));
            // The roomless send has no refusal that names a draft.
            const qsizetype roomless = text.indexOf(QLatin1String("mx_rust_send_text("));
            if (roomless >= 0
                && !text.left(roomless).contains(QLatin1String("textSendId() != 0")))
                issues.append(QStringLiteral("%1 sends a composer's text without its room")
                                  .arg(range.name));
        }
        if (!wanted.remove(range.name))
            continue;
        const QString body = code.mid(range.start, range.end - range.start);
        if (body.contains(QLatin1String("imelineActiveFor(")))
            issues.append(QStringLiteral("%1 refuses a closed view").arg(range.name));
        if (!body.contains(QLatin1String("m_loggedIn")))
            issues.append(QStringLiteral("%1 does not require a session").arg(range.name));
    }
    QVERIFY2(wanted.isEmpty(), "a media send wrapper is gone");
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::sdkSendsKeepOneSdkQueueOwner()
{
    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!doc.isEmpty(), "inventory is unreadable");
    QHash<QString, InventoryRow> rows;
    for (const QString &line : tsvRows(blockBetween(
             doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
             QStringLiteral("<!-- ffi-inventory:end -->")))) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        rows.insert(row.name(), row);
    }
    QStringList issues;
    for (const InventoryRow &row : rows) {
        if (row.kind() != QLatin1String("send"))
            continue;
        if (!hasBridgeOperationId(row.correlation())
            && !row.correlation().contains(
                QLatin1String("SDK transaction/timeline identity")))
            issues.append(QStringLiteral("%1 has no SDK send identity").arg(row.name()));
    }
    for (const QString &name : {QStringLiteral("mx_rust_outbox_snapshot"),
                                QStringLiteral("mx_rust_outbox_retry"),
                                QStringLiteral("mx_rust_outbox_cancel")}) {
        if (!rows.contains(name)) {
            issues.append(QStringLiteral("outbox command missing from inventory: %1").arg(name));
            continue;
        }
        const InventoryRow row = rows.value(name);
        if (!row.correlation().contains(QLatin1String("op_id"))
            || !row.terminal().contains(QLatin1String("outbox_update")))
            issues.append(QStringLiteral("outbox command is not correlated: %1").arg(name));
    }
    if (rows.contains(QStringLiteral("mx_rust_outbox_retry"))
        && !rows.value(QStringLiteral("mx_rust_outbox_retry"))
                .note()
                .contains(QLatin1String("never creates a new send")))
        issues.append(QStringLiteral("outbox retry does not state its single owner"));
    QVERIFY2(issues.isEmpty(), qPrintable(issues.join(QLatin1Char('\n'))));
}

void FfiWrapperContractTest::backgroundConfigurationDoesNotInventResultEvents()
{
    const QString doc = readSource(QStringLiteral("docs/ffi-operation-inventory.md"));
    QVERIFY2(!doc.isEmpty(), "inventory is unreadable");
    QHash<QString, InventoryRow> rows;
    for (const QString &line : tsvRows(blockBetween(
             doc, QStringLiteral("<!-- ffi-inventory:begin -->"),
             QStringLiteral("<!-- ffi-inventory:end -->")))) {
        const InventoryRow row = rowFromCells(line.split(QLatin1Char('\t')));
        rows.insert(row.name(), row);
    }
    const QHash<QString, QString> expected{
        { QStringLiteral("mx_rust_create_background"), QStringLiteral("n/a (returns handle)") },
        { QStringLiteral("mx_rust_bg_set_local_rules"), QStringLiteral("n/a (synchronous config)") },
        { QStringLiteral("mx_rust_bg_set_send_queue_enabled"),
          QStringLiteral("n/a (asynchronous SDK queue configuration)") },
    };
    for (auto it = expected.cbegin(); it != expected.cend(); ++it) {
        QVERIFY2(rows.contains(it.key()), qPrintable(it.key()));
        QCOMPARE(rows.value(it.key()).terminal(), it.value());
        QCOMPARE(rows.value(it.key()).consumer(), QStringLiteral("none (no poll event)"));
    }
    QCOMPARE(rows.value(QStringLiteral("mx_rust_create_background")).refusal(),
             QStringLiteral("null handle on refusal"));
}

QTEST_GUILESS_MAIN(FfiWrapperContractTest)
#include "FfiWrapperContractTest.moc"
