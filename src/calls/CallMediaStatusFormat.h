#pragma once

#include <QString>

namespace lightning::calls::media_status {

enum class LaneState {
    Available,
    MissingPlugin,
    NotBuilt,
    RuntimeUnavailable,
};

struct LaneStatus {
    LaneState state = LaneState::NotBuilt;
    QString detail;
};

inline QString laneStatusText(const LaneStatus &lane)
{
    switch (lane.state) {
    case LaneState::Available:
        return QStringLiteral("available");
    case LaneState::MissingPlugin:
        return lane.detail.isEmpty()
            ? QStringLiteral("unavailable (a required GStreamer plugin is "
                             "missing)")
            : QStringLiteral("unavailable (missing GStreamer element %1)")
                  .arg(lane.detail);
    case LaneState::NotBuilt:
        return QStringLiteral("not built into this binary");
    case LaneState::RuntimeUnavailable:
        return QStringLiteral("unavailable (the media runtime did not "
                             "initialise)");
    }
    return {};
}

inline QString laneLine(const QString &label, const LaneStatus &lane)
{
    return QStringLiteral("%1: %2\n").arg(label, laneStatusText(lane));
}

inline bool finiteElementName(const QString &name)
{
    if (name.isEmpty() || name.size() > 64)
        return false;
    for (const QChar c : name) {
        const bool ok = (c >= QLatin1Char('a') && c <= QLatin1Char('z'))
            || (c >= QLatin1Char('A') && c <= QLatin1Char('Z'))
            || (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
            || c == QLatin1Char('_') || c == QLatin1Char('-');
        if (!ok)
            return false;
    }
    return true;
}

// Element names come from the engines' fixed probe lists, never from input.
inline LaneStatus laneFromProbe(bool available, const QString &whyNot)
{
    if (available)
        return {LaneState::Available, {}};
    const QString missing = QStringLiteral("missing_element");
    if (whyNot.startsWith(missing)) {
        QString name = whyNot.mid(missing.size());
        if (name.startsWith(QLatin1Char(':'))
            || name.startsWith(QLatin1Char('_')))
            name.remove(0, 1);
        if (finiteElementName(name))
            return {LaneState::MissingPlugin, name};
    }
    return {LaneState::RuntimeUnavailable, {}};
}

inline QString statusProbeNotice()
{
    return QStringLiteral(
        "STATUS PROBE: no call was placed; this only reports whether each "
        "lane can start media. Runtime probes skipped: live capture, playback "
        "and call setup.");
}

// Package scripts consume this SFU-based marker and exit code; migrate together.
inline QString packageResult(const LaneStatus &sfu)
{
    return sfu.state == LaneState::Available
        ? QStringLiteral("calls can be placed and answered.")
        : QStringLiteral("calls will be refused by this build.");
}

inline int exitCode(const LaneStatus &sfu)
{
    return sfu.state == LaneState::Available ? 0 : 1;
}

}
