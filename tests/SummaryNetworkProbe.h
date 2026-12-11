#pragma once

#include <QNetworkProxy>

class SummaryNetworkProbe final
{
public:
    SummaryNetworkProbe();
    ~SummaryNetworkProbe();

    SummaryNetworkProbe(const SummaryNetworkProbe &) = delete;
    SummaryNetworkProbe &operator=(const SummaryNetworkProbe &) = delete;

    int count() const;

private:
    bool m_systemProxy;
    QNetworkProxy m_previousProxy;
};
