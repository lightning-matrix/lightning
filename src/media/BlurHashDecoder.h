#pragma once

#include <QImage>
#include <QString>

namespace lightning::blurhash {

// Bounded MSC2448 decoder for attacker-controlled hashes: at most 9x9
// components and an exact length match, else a null image. Output is a
// small square the QML Image stretches into the reserved media box.
QImage decode(const QString &hash, int edge = 32);

} // namespace lightning::blurhash
