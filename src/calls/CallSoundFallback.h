#pragma once

#include <QString>
#include <QtGlobal>

namespace callsound {

// What a cue asked to play, kept so a failed custom source can be replaced by
// the bundled one and still start with the original device and gain.
struct PlaybackRequest
{
    bool valid = false;
    bool loop = false;
    float gain = 1.0f;
    QString device;
    quint64 serial = 0;
};

class SourceFallback
{
public:
    void oneShot(float gain, const QString &device)
    {
        set(false, gain, device);
    }

    void loop(float gain, const QString &device)
    {
        set(true, gain, device);
    }

    void setLoopGain(float gain)
    {
        if (m_request.valid && m_request.loop)
            m_request.gain = gain;
    }

    void stop()
    {
        m_request = {};
        m_replaySerial = 0;
    }

    void sourceFailed()
    {
        if (m_request.valid)
            m_replaySerial = m_request.serial;
    }

    PlaybackRequest takeReplay()
    {
        if (!m_request.valid || m_replaySerial != m_request.serial)
            return {};
        m_replaySerial = 0;
        return m_request;
    }

private:
    void set(bool loop, float gain, const QString &device)
    {
        m_request = PlaybackRequest{ true, loop, gain, device, ++m_serial };
        m_replaySerial = 0;
    }

    PlaybackRequest m_request;
    quint64 m_serial = 0;
    quint64 m_replaySerial = 0;
};

}
