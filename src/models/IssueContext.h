#pragma once

#include <QString>
#include <QUrl>

// Recognises issue and pull-request links on the public forge hosts Lightning
// can name without asking anyone. Nothing here fetches: a card is built from
// the URL the message already shows, and a host outside this list stays an
// ordinary link.
namespace matrix::issue_context {

struct Card {
    QString url;
    QString host;
    QString provider;
    QString kind;
    QString owner;
    QString repo;
    int number = 0;

    bool valid() const { return !url.isEmpty(); }
};

Card classify(const QUrl &url);
Card firstInBody(const QString &body);

}
