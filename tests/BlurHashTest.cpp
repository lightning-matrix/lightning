#include <QtTest/QtTest>

#include "media/BlurHashDecoder.h"

class BlurHashTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aSingleComponentHashIsOneSolidColour()
    {
        // 1x1 component hashes: no AC terms, every pixel is the DC colour.
        const QImage red = lightning::blurhash::decode(QStringLiteral("00TI:j"));
        QVERIFY(!red.isNull());
        QCOMPARE(red.size(), QSize(32, 32));
        QCOMPARE(red.pixelColor(0, 0), QColor(255, 0, 0));
        QCOMPARE(red.pixelColor(31, 31), QColor(255, 0, 0));

        const QImage steel =
            lightning::blurhash::decode(QStringLiteral("005?}k"));
        QVERIFY(!steel.isNull());
        QCOMPARE(steel.pixelColor(7, 9), QColor(51, 102, 153));
    }

    void theReferenceHashAveragesToItsDcColour()
    {
        // The blurhash.com example: 4x3 components, DC (151, 150, 149).
        const QImage image = lightning::blurhash::decode(
            QStringLiteral("LEHV6nWB2yk8pyo0adR*.7kCMdnj"));
        QVERIFY(!image.isNull());
        QCOMPARE(image.size(), QSize(32, 32));

        qint64 totalR = 0, totalG = 0, totalB = 0;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 0; x < image.width(); ++x) {
                const QColor c = image.pixelColor(x, y);
                totalR += c.red();
                totalG += c.green();
                totalB += c.blue();
            }
        }
        const qint64 pixels = image.width() * image.height();
        QVERIFY(qAbs(totalR / pixels - 151) <= 8);
        QVERIFY(qAbs(totalG / pixels - 150) <= 8);
        QVERIFY(qAbs(totalB / pixels - 149) <= 8);
        // Not a flat fill: the AC terms must be reconstructing structure.
        QVERIFY(image.pixelColor(16, 16) != image.pixelColor(0, 0));
    }

    void malformedHashesAreRejected()
    {
        QVERIFY(lightning::blurhash::decode(QString{}).isNull());
        QVERIFY(lightning::blurhash::decode(QStringLiteral("LEHV")).isNull());
        // Truncated AC tail: length no longer matches the component count.
        QVERIFY(lightning::blurhash::decode(
                    QStringLiteral("LEHV6nWB2yk8pyo0adR*.7kCMdn"))
                    .isNull());
        // '!' and ' ' are outside the base83 alphabet.
        QVERIFY(lightning::blurhash::decode(QStringLiteral("00TI:!")).isNull());
        QVERIFY(lightning::blurhash::decode(QStringLiteral("00TI: ")).isNull());
        // A component count above 9x9 (size flag 81) is out of bounds.
        QVERIFY(lightning::blurhash::decode(QStringLiteral("}0" + QString(4, QLatin1Char('0')))).isNull());
        // A length past the 9x9 maximum is refused before any allocation.
        QVERIFY(lightning::blurhash::decode(QStringLiteral("00") + QString(500, QLatin1Char('0'))).isNull());
    }

    void theLargestComponentsHashDecodes()
    {
        // 9x9 components: size flag 80 ('|'), 166 chars in all, DC black.
        const QString hash = QStringLiteral("|00000") + QString(160, QLatin1Char('0'));
        QCOMPARE(hash.size(), 166);
        const QImage image = lightning::blurhash::decode(hash);
        QVERIFY(!image.isNull());
        QCOMPARE(image.pixelColor(3, 3), QColor(0, 0, 0));
    }
};

QTEST_MAIN(BlurHashTest)
#include "BlurHashTest.moc"
