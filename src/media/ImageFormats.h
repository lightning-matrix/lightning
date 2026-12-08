#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>

class ImageFormats : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit ImageFormats(QObject *parent = nullptr) : QObject(parent) {}

    Q_INVOKABLE QString nameFilter(const QString &filter) const;
};
