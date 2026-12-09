#include "media/ImageFormatSupport.h"

#include <QtTest>

using namespace lightning::imagefmt;

class ImageDecodersTest : public QObject
{
    Q_OBJECT

private slots:
    void everyRequiredAcceptedFormatDecodes()
    {
        QCOMPARE(undecodable(true), QStringList());
    }

    void webpAndJxlDecode()
    {
        QVERIFY2(canDecode(QStringLiteral("webp")), "webp decoder missing from this build");
        QVERIFY2(canDecode(QStringLiteral("jxl")), "jxl decoder missing from this build");
    }
};

QTEST_MAIN(ImageDecodersTest)
#include "ImageDecodersTest.moc"
