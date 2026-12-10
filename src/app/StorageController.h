#pragma once

#include <QVariantList>

#include <QObject>
#include <functional>

// Account-scoped disk accounting for the storage dashboard. Byte totals and
// cleanup live here; QML owns the wording. Deletion never touches the account
// root or the download folder: that content is locally unique.
class StorageController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    Q_PROPERTY(QVariantList categories READ categories NOTIFY categoriesChanged)

public:
    explicit StorageController(QObject *parent = nullptr);

    void setAccountProvider(std::function<QString()> provider);
    void setDownloadsProvider(std::function<QString()> provider);

    bool scanning() const { return m_scanning; }
    QVariantList categories() const { return m_categories; }

    Q_INVOKABLE void scan();
    Q_INVOKABLE void cleanup(const QString &key);

signals:
    void scanningChanged();
    void categoriesChanged();
    void cleaned(const QString &key, qint64 freedBytes, const QString &error);

private:
    std::function<QString()> m_accountProvider;
    std::function<QString()> m_downloadsProvider;
    QVariantList m_categories;
    bool m_scanning = false;
};
