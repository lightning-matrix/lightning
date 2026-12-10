#include "media/BlurHashDecoder.h"

#include <QtMath>

#include <array>
#include <cmath>

namespace lightning::blurhash {
namespace {

constexpr QLatin1StringView kAlphabet(
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    "#$%*+,-.:;=?@[]^_{|}~");
constexpr int kMaxComponents = 9;
// 2 header chars + 4 DC chars + 2 per remaining component, at the 9x9 cap.
constexpr int kMaxHashLength = 4 + 2 * kMaxComponents * kMaxComponents;

int decode83Symbol(QChar c)
{
    for (int i = 0; i < kAlphabet.size(); ++i) {
        if (kAlphabet.at(i) == c)
            return i;
    }
    return -1;
}

bool decode83(QStringView text, int *value)
{
    int v = 0;
    for (const QChar c : text) {
        const int digit = decode83Symbol(c);
        if (digit < 0)
            return false;
        v = v * 83 + digit;
    }
    *value = v;
    return true;
}

float srgbToLinear(int channel)
{
    const float x = channel / 255.0f;
    return x <= 0.04045f ? x / 12.92f
                         : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

int linearToSrgb(float value)
{
    const float x = qBound(0.0f, value, 1.0f);
    const float s = x <= 0.0031308f ? 12.92f * x
                                    : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
    return qBound(0, qRound(s * 255.0f), 255);
}

float decodeAcChannel(int quantised, float maximumValue)
{
    const float scaled = (quantised - 9) / 9.0f;
    const float magnitude = std::pow(std::fabs(scaled), 2.0f) * maximumValue;
    return scaled < 0.0f ? -magnitude : magnitude;
}

} // namespace

QImage decode(const QString &hash, int edge)
{
    if (edge <= 0 || edge > 256 || hash.size() < 6
        || hash.size() > kMaxHashLength)
        return {};

    int sizeFlag = 0;
    if (!decode83(QStringView{hash}.first(1), &sizeFlag) || sizeFlag > 80)
        return {};
    const int numX = sizeFlag % 9 + 1;
    const int numY = sizeFlag / 9 + 1;
    const int components = numX * numY;
    if (hash.size() != 4 + 2 * components)
        return {};

    int quantisedMaximum = 0;
    if (!decode83(QStringView{hash}.mid(1, 1), &quantisedMaximum))
        return {};
    const float maximumValue = (quantisedMaximum + 1) / 166.0f;

    int dcValue = 0;
    if (!decode83(QStringView{hash}.mid(2, 4), &dcValue))
        return {};
    std::array<float, 3> dc = {
        srgbToLinear((dcValue >> 16) & 255),
        srgbToLinear((dcValue >> 8) & 255),
        srgbToLinear(dcValue & 255),
    };

    struct AcComponent {
        std::array<float, 3> linear;
    };
    AcComponent ac[81];
    for (int i = 1; i < components; ++i) {
        int value = 0;
        if (!decode83(QStringView{hash}.mid(4 + i * 2, 2), &value))
            return {};
        ac[i].linear = {
            decodeAcChannel(value / 361, maximumValue),
            decodeAcChannel((value / 19) % 19, maximumValue),
            decodeAcChannel(value % 19, maximumValue),
        };
    }

    // Cosine basis per component index, shared by every pixel row/column.
    float basisX[9][256];
    float basisY[9][256];
    for (int component = 0; component < 9; ++component) {
        for (int pixel = 0; pixel < edge; ++pixel) {
            constexpr float kPi = 3.141592653589793f;
            basisX[component][pixel] =
                std::cos(kPi * pixel * component / edge);
            basisY[component][pixel] =
                std::cos(kPi * pixel * component / edge);
        }
    }

    QImage image(edge, edge, QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < edge; ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < edge; ++x) {
            std::array<float, 3> linear = dc;
            int index = 0;
            for (int compY = 0; compY < numY; ++compY) {
                for (int compX = 0; compX < numX; ++compX, ++index) {
                    if (index == 0)
                        continue;
                    const float basis = basisX[compX][x] * basisY[compY][y];
                    for (int c = 0; c < 3; ++c)
                        linear[c] += ac[index].linear[c] * basis;
                }
            }
            line[x] = qRgba(linearToSrgb(linear[0]), linearToSrgb(linear[1]),
                            linearToSrgb(linear[2]), 255);
        }
    }
    return image;
}

} // namespace lightning::blurhash
