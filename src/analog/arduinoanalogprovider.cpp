#include "src/analog/arduinoanalogprovider.h"
#include "src/core/logging.h"

#include <QFileInfo>
#include <QSerialPortInfo>
#include <QSignalBlocker>

namespace {
// Genuine Arduino boards (two vendor IDs over the years) — unambiguous.
constexpr quint16 kArduinoVids[] = { 0x2341, 0x2A03 };
// WCH. Its CH340 (Uno clones) enumerates as ttyUSB; newer WCH chips such as
// the CH343/CH9102 enumerate as ttyACM and may be something else entirely
// (e.g. a CAN adapter), so this vendor only counts on a ttyUSB port.
constexpr quint16 kWchVid = 0x1A86;

bool looksLikeBridge(const QSerialPortInfo &info)
{
    if (!info.hasVendorIdentifier())
        return false;
    for (quint16 vid : kArduinoVids)
        if (info.vendorIdentifier() == vid)
            return true;
    return info.vendorIdentifier() == kWchVid && info.portName().startsWith(QLatin1String("ttyUSB"));
}
} // namespace

ArduinoAnalogProvider::ArduinoAnalogProvider(const QString &portOverride, QObject *parent)
    : IAnalogProvider(parent)
    , m_portOverride(portOverride)
{
    m_reopenTimer.setSingleShot(true);
    connect(&m_reopenTimer, &QTimer::timeout, this, &ArduinoAnalogProvider::tryOpen);

    m_watchdog.setInterval(250);
    connect(&m_watchdog, &QTimer::timeout, this, &ArduinoAnalogProvider::onWatchdog);

    m_requestTimer.setInterval(kRequestMs);
    connect(&m_requestTimer, &QTimer::timeout, this, &ArduinoAnalogProvider::sendRequest);

    connect(&m_port, &QSerialPort::readyRead, this, &ArduinoAnalogProvider::onReadyRead);
    connect(&m_port, &QSerialPort::errorOccurred, this, &ArduinoAnalogProvider::onError);
}

ArduinoAnalogProvider::~ArduinoAnalogProvider()
{
    releasePort();
}

void ArduinoAnalogProvider::start()
{
    m_running = true;
    if (m_enabled) {
        m_watchdog.start();
        tryOpen();
    }
}

void ArduinoAnalogProvider::stop()
{
    m_running = false;
    m_reopenTimer.stop();
    m_watchdog.stop();
    closePort("stopped");
}

void ArduinoAnalogProvider::setEnabled(bool enabled)
{
    if (enabled == m_enabled)
        return;
    m_enabled = enabled;
    if (!enabled) {
        m_reopenTimer.stop();
        m_watchdog.stop();
        closePort("analog inputs disabled");
        return;
    }
    resetEpisode();
    if (m_running) {
        m_watchdog.start();
        tryOpen();
    }
}

QString ArduinoAnalogProvider::resolvePortName() const
{
    if (!m_portOverride.isEmpty())
        return m_portOverride;
    if (QFileInfo::exists(QString::fromLatin1(kDefaultPort)))
        return QString::fromLatin1(kDefaultPort);
    const auto ports = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &info : ports)
        if (looksLikeBridge(info))
            return info.systemLocation();
    return QString();
}

void ArduinoAnalogProvider::scheduleRetry()
{
    if (!active())
        return;
    ++m_misses;
    m_reopenTimer.start(m_misses <= kFastRetries ? kReopenMs : kSlowReopenMs);
}

void ArduinoAnalogProvider::tryOpen()
{
    if (!active() || m_port.isOpen())
        return;

    const QString name = resolvePortName();
    if (name.isEmpty()) {
        if (!m_loggedMissing) {
            qCInfo(lcAnalog) << "No analog bridge found — retrying";
            m_loggedMissing = true;
        }
        scheduleRetry();
        return;
    }

    m_port.setPortName(name);
    m_port.setBaudRate(QSerialPort::Baud115200);
    m_port.setDataBits(QSerialPort::Data8);
    m_port.setParity(QSerialPort::NoParity);
    m_port.setStopBits(QSerialPort::OneStop);
    m_port.setFlowControl(QSerialPort::NoFlowControl);
    if (!m_port.open(QIODevice::ReadWrite)) {
        // onError() stays quiet for failed opens; this is the one place that
        // reports them, once per episode.
        if (!m_loggedOpenFailure) {
            qCWarning(lcAnalog) << "Cannot open" << name << "—" << m_port.errorString();
            m_loggedOpenFailure = true;
        }
        scheduleRetry();
        return;
    }
    m_buffer.clear();
    m_badLines = 0;
    m_bytesSinceOpen = 0;
    m_lastGood.invalidate();
    m_openedAt.start();
    // Only now, with the port in raw mode: until the first request the bridge
    // sends nothing that a half-configured tty could echo or mangle.
    sendRequest();
    m_requestTimer.start();
    logLifecycle(QStringLiteral("Opened analog bridge on ") + name);
}

void ArduinoAnalogProvider::sendRequest()
{
    if (m_port.isOpen())
        m_port.write(kRequest);
}

void ArduinoAnalogProvider::releasePort()
{
    if (!m_port.isOpen())
        return;
    // On an unplugged device clear() fails and emits errorOccurred() while the
    // port is still open, which would re-enter onError() → closePort() forever.
    const QSignalBlocker blocker(m_port);
    // Don't let close() wait on requests a stuck device never took.
    m_port.clear(QSerialPort::Output);
    m_port.close();
}

void ArduinoAnalogProvider::closePort(const char *reason)
{
    m_requestTimer.stop();
    if (m_port.isOpen()) {
        logLifecycle(QStringLiteral("Closing analog bridge: ") + QLatin1String(reason));
        releasePort();
    }
    m_buffer.clear();
    setConnected(false);
}

void ArduinoAnalogProvider::onReadyRead()
{
    const QByteArray chunk = m_port.readAll();
    m_bytesSinceOpen += chunk.size();
    m_buffer += chunk;
    int nl;
    while ((nl = m_buffer.indexOf('\n')) >= 0) {
        const QByteArray line = m_buffer.left(nl);
        m_buffer.remove(0, nl + 1);

        if (line.startsWith('#')) {
            qCInfo(lcAnalog) << "Bridge:" << line.trimmed();
            continue;
        }
        const auto sample = AnalogScaling::parseLine(line);
        if (!sample) {
            // A line or two right after open is normal (the Uno resets and the
            // bootloader may emit noise). Warn about the first few — at warning
            // level, so a protocol mismatch shows up in the normal device log —
            // then go quiet so a wrong device can't flood it.
            if (!line.trimmed().isEmpty() && ++m_badLines <= kMaxLoggedBadLines)
                qCWarning(lcAnalog) << "Dropped malformed line" << line.left(64).toHex(' ')
                                    << line.left(64);
            continue;
        }
        m_lastGood.start();
        setConnected(true);
        emit sampleReady(*sample);
    }
    // No newline in a long stretch of bytes → not our protocol (wrong baud,
    // wrong device). Drop it rather than grow without bound.
    if (m_buffer.size() > kMaxBufferSize)
        m_buffer.clear();
}

void ArduinoAnalogProvider::onError(QSerialPort::SerialPortError error)
{
    // A failed open() also lands here (Permission/DeviceNotFound/OpenError);
    // tryOpen() reports and retries those itself. Logging them here too would
    // bypass its once-per-episode guard and repeat a warning every retry.
    if (error == QSerialPort::NoError || !m_port.isOpen())
        return;
    // ResourceError on an open port = the device went away (USB unplugged).
    qCWarning(lcAnalog) << "Serial error" << error << m_port.errorString();
    if (error == QSerialPort::ResourceError || error == QSerialPort::PermissionError
        || error == QSerialPort::DeviceNotFoundError) {
        closePort("serial error");
        m_misses = 0; // it was there a moment ago — look again quickly
        scheduleRetry();
    }
}

void ArduinoAnalogProvider::onWatchdog()
{
    if (!active())
        return;

    if (m_connected && m_lastGood.isValid() && m_lastGood.elapsed() > kSilenceMs) {
        qCWarning(lcAnalog) << "Analog bridge silent for" << m_lastGood.elapsed() << "ms";
        setConnected(false);
    }

    // Open but no valid frame for kStuckMs (since opening, or since the last
    // frame): say which failure it is, then close and retry. Closing releases
    // a port that isn't the bridge at all, and re-opening resets an Uno.
    if (m_port.isOpen() && !m_connected) {
        const qint64 quietMs = m_lastGood.isValid() ? m_lastGood.elapsed() : m_openedAt.elapsed();
        if (quietMs > kStuckMs) {
            if (!m_loggedStuck) {
                m_loggedStuck = true;
                if (m_lastGood.isValid())
                    qCWarning(lcAnalog) << "Analog bridge on" << m_port.portName()
                                        << "stopped sending — reopening";
                else if (m_bytesSinceOpen == 0)
                    qCWarning(lcAnalog) << "No data from" << m_port.portName() << "after" << kStuckMs
                                        << "ms — is the analog bridge firmware running on this port?";
                else
                    qCWarning(lcAnalog) << "Received" << m_bytesSinceOpen << "bytes from"
                                        << m_port.portName()
                                        << "but no valid frame — wrong baud rate or firmware version?";
            }
            closePort("no valid data");
            scheduleRetry();
            return;
        }
    }

    // A port that vanished without an error (some USB stacks) — retry.
    if (!m_port.isOpen() && !m_reopenTimer.isActive())
        scheduleRetry();
}

void ArduinoAnalogProvider::setConnected(bool c)
{
    if (c == m_connected)
        return;
    m_connected = c;
    if (c)
        resetEpisode(); // a healthy bridge ends the failure episode
    qCInfo(lcAnalog) << (c ? "Analog bridge connected" : "Analog bridge disconnected");
    emit connectedChanged(c);
}

void ArduinoAnalogProvider::resetEpisode()
{
    m_misses = 0;
    m_loggedMissing = m_loggedOpenFailure = m_loggedStuck = false;
}

void ArduinoAnalogProvider::logLifecycle(const QString &msg) const
{
    // After a "stuck" warning the close/reopen cycle repeats quietly, so a
    // dead bridge costs one line in the device log, not two per retry.
    if (m_loggedStuck)
        qCDebug(lcAnalog).noquote() << msg;
    else
        qCInfo(lcAnalog).noquote() << msg;
}
