#include "media/ImageFormatSupport.h"

#include <QDir>
#include <QFile>
#include <QString>
#include <QtTest/QtTest>

using lightning::imagefmt::canDecode;
using lightning::imagefmt::extendImageNameFilter;
using lightning::imagefmt::extendImageNameFilterWith;

class ImageFilterTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void existingExtensionsAreKeptWhenNothingCanBeAdded()
    {
        const QString base = QStringLiteral(
            "Images (*.png *.jpg *.jpeg *.gif *.webp *.bmp *.svg)");
        QCOMPARE(extendImageNameFilterWith(base, {}), base);
    }

    void avifAndJxlAreAddedOnlyWhenTheirDecoderExists()
    {
        const QString base = QStringLiteral("Images (*.png *.jpg)");
        QCOMPARE(extendImageNameFilterWith(base, {QStringLiteral("avif")}),
                 QStringLiteral("Images (*.png *.jpg *.avif)"));
        QCOMPARE(extendImageNameFilterWith(base, {QStringLiteral("jxl")}),
                 QStringLiteral("Images (*.png *.jpg *.jxl)"));
        QCOMPARE(extendImageNameFilterWith(
                     base, {QStringLiteral("avif"), QStringLiteral("jxl")}),
                 QStringLiteral("Images (*.png *.jpg *.avif *.jxl)"));
    }

    void aFormatAlreadyInTheFilterIsNotRepeated()
    {
        const QString out = extendImageNameFilterWith(
            QStringLiteral("Images (*.png *.avif)"),
            {QStringLiteral("avif"), QStringLiteral("jxl")});
        QCOMPARE(out, QStringLiteral("Images (*.png *.avif *.jxl)"));
        QCOMPARE(out.count(QStringLiteral("*.avif")), 1);
    }

    void theRuntimeFilterFollowsThisProcessImageReaders()
    {
        const QString out =
            extendImageNameFilter(QStringLiteral("Images (*.png)"));
        QCOMPARE(out.contains(QStringLiteral("*.avif")),
                 canDecode(QStringLiteral("avif")));
        QCOMPARE(out.contains(QStringLiteral("*.jxl")),
                 canDecode(QStringLiteral("jxl")));
        QVERIFY(out.startsWith(QStringLiteral("Images (*.png")));
        QVERIFY(out.endsWith(QLatin1Char(')')));
    }

    void everyImagePickerPassesItsFilterThroughTheHelper()
    {
        QDir qml(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml"));
        QVERIFY2(qml.exists(), qPrintable(qml.path()));
        const QStringList files =
            qml.entryList({QStringLiteral("*.qml")}, QDir::Files);
        QVERIFY(!files.isEmpty());

        int checked = 0;
        int offendingLines = 0;
        for (const QString &name : files) {
            QFile file(qml.filePath(name));
            QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text),
                     qPrintable(file.fileName()));
            const QStringList lines =
                QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'));
            for (const QString &line : lines) {
                if (!line.contains(QStringLiteral("Images (*.")))
                    continue;
                ++checked;
                if (!line.contains(
                        QStringLiteral("ImageFormats.nameFilter(qsTr("))) {
                    ++offendingLines;
                    qWarning("qml/%s still carries a literal image filter: %s",
                             qPrintable(name), qPrintable(line.trimmed()));
                }
            }
        }
        QVERIFY2(checked >= 9, "the image filter scan found too few pickers");
        QCOMPARE(offendingLines, 0);
    }
};

QTEST_MAIN(ImageFilterTest)
#include "ImageFilterTest.moc"
