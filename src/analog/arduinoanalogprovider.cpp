#include "src/analog/arduinoanalogprovider.h"
#include "src/core/logging.h"

#include <QFileInfo>
#include <QSerialPortInfo>

namespace {
// USB vendor IDs of Uno-class boards: genuine Arduino (two vendor IDs over the
// years) and the WCH CH340 used by most clones.
constexpr quint16 kKnownVids[] = { 0x2341, 0x2A03, 0x1A86 };
} // namespace

ArduinoAnalogProvider::ArduinoAnalogProvider(const QString &portOverride, QObject *parent)
    : IAnalogProvider(parent)
    , m_portOverride(portOverride)
{
    m_reopenTimer.setInterval(kReopenMs);
    m_reopenTimer.setSingleShot(true);
    connect(&m_reopenTimer, &QTimer::timeout, this, &ArduinoAnalogProvider::tryOpen);

    m_watchdog.setInterval(250);
    connect(&m_watchdog, &QTimer::timeout, this, &ArduinoAnalogProvider::onWatchdog);

    connect(&m_port, &QSerialPort::readyRead, this, &ArduinoAnalogProvider::onReadyRead);
    connect(&m_port, &QSerialPort::errorOccurred, this, &ArduinoAnalogProvider::onError);
}

ArduinoAnalogProvider::~ArduinoAnalogProvider()
{
    if (m_port.isOpen())
        m_port.close();
}

void ArduinoAnalogProvider::start()
{
    m_running = true;
    tryOpen();
    m_watchdog.start();
}

void ArduinoAnalogProvider::stop()
{
    m_running = false;
    m_reopenTimer.stop();
    m_watchdog.stop();
    closePort("stopped");
}

QString ArduinoAnalogProvider::resolvePortName() const
{
    if (!m_portOverride.isEmpty())
        return m_portOverride;
    if (QFileInfo::exists(QString::fromLatin1(kDefaultPort)))
        return QString::fromLatin1(kDefaultPort);
    const auto ports = QSerialPortInfo::availablePorts();
    for (const QSerialPortInfo &info : ports) {
        if (!info.hasVendorIdentifier()) continue;
        for (quint16 vid : kKnownVids)
            if (info.vendorIdentifier() == vid)
                return info.systemLocation();
    }
    return QString();
}

void ArduinoAnalogProvider::tryOpen()
{
    if (!m_running || m_port.isOpen())
        return;

    const QString name = resolvePortName();
    if (name.isEmpty()) {
        if (!m_loggedMissing) {
            qCInfo(lcAnalog) << "No analog bridge found — retrying every" << kReopenMs << "ms";
            m_loggedMissing = true;
        }
        m_reopenTimer.start();
        return;
    }

    m_port.setPortName(name);
    m_port.setBaudRate(QSerialPort::Baud115200);
    m_port.setDataBits(QSerialPort::Data8);
    m_port.setParity(QSerialPort::NoParity);
    m_port.setStopBits(QSerialPort::OneStop);
    m_port.setFlowControl(QSerialPort::NoFlowControl);
    if (!m_port.open(QIODevice::ReadOnly)) {
        if (!m_loggedMissing) {
            qCWarning(lcAnalog) << "Cannot open" << name << "—" << m_port.errorString();
            m_loggedMissing = true;
        }
        m_reopenTimer.start();
        return;
    }
    m_loggedMissing = false;
    m_buffer.clear();
    m_badLines = 0;
    m_bytesSinceOpen = 0;
    m_warnedNoData = false;
    m_lastGood.invalidate();
    m_openedAt.start();
    qCInfo(lcAnalog) << "Opened analog bridge on" << name;
}

void ArduinoAnalogProvider::closePort(const char *reason)
{
    if (m_port.isOpen()) {
        qCInfo(lcAnalog) << "Closing analog bridge:" << reason;
        m_port.close();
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
    if (error == QSerialPort::NoError)
        return;
    // ResourceError = the device went away (USB unplugged / re-enumerated).
    qCWarning(lcAnalog) << "Serial error" << error << m_port.errorString();
    if (error == QSerialPort::ResourceError || error == QSerialPort::PermissionError
        || error == QSerialPort::DeviceNotFoundError) {
        closePort("serial error");
        if (m_running)
            m_reopenTimer.start();
    }
}

void ArduinoAnalogProvider::onWatchdog()
{
    if (m_connected && m_lastGood.isValid() && m_lastGood.elapsed() > kSilenceMs) {
        qCWarning(lcAnalog) << "Analog bridge silent for" << m_lastGood.elapsed() << "ms";
        setConnected(false);
    }
    // Port open but never connected: say which of the two failure modes it is,
    // once per open. "No bytes" points at the device (wrong port, firmware not
    // running); "bytes but no valid frame" points at the protocol (baud,
    // firmware version).
    if (!m_connected && !m_warnedNoData && m_port.isOpen() && m_openedAt.isValid()
        && m_openedAt.elapsed() > kNoDataWarnMs) {
        m_warnedNoData = true;
        if (m_bytesSinceOpen == 0)
            qCWarning(lcAnalog) << "No data from" << m_port.portName() << "after"
                                << kNoDataWarnMs << "ms — is the analog bridge firmware running on this port?";
        else
            qCWarning(lcAnalog) << "Received" << m_bytesSinceOpen << "bytes from" << m_port.portName()
                                << "but no valid frame — wrong baud rate or firmware version?";
    }

    // A port that vanished without an error (some USB stacks) — retry.
    if (m_running && !m_port.isOpen() && !m_reopenTimer.isActive())
        m_reopenTimer.start();
}

void ArduinoAnalogProvider::setConnected(bool c)
{
    if (c == m_connected)
        return;
    m_connected = c;
    qCInfo(lcAnalog) << (c ? "Analog bridge connected" : "Analog bridge disconnected");
    emit connectedChanged(c);
}
