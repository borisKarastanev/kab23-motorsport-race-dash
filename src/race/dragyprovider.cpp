#ifdef HAVE_BLUETOOTH

#include "src/race/dragyprovider.h"
#include "src/race/dragycommands.h"
#include "src/race/ubxdecode.h"
#include "src/core/logging.h"

static const QBluetoothUuid kPrimaryServiceUuid{quint16(0xFD00)};
static const QBluetoothUuid kCommandCharUuid{quint16(0xFD01)};   // write
static const QBluetoothUuid kStreamCharUuid{quint16(0xFD02)};    // notify, UBX
static const QBluetoothUuid kBatteryCharUuid{quint16(0xFD04)};   // read, 2 bytes

DragyProvider::DragyProvider(const QString &deviceNamePrefix, int targetRateHz, QObject *parent)
    : BleGpsProviderBase(parent)
    , m_deviceNamePrefix(deviceNamePrefix)
    , m_targetRateHz(DragyCmd::setRate(targetRateHz).isEmpty() ? 25 : targetRateHz)
{
    if (m_targetRateHz != targetRateHz)
        qCWarning(lcRaceBox) << "Dragy RateHz" << targetRateHz
                             << "unsupported (10/20/25) — using 25";

    m_replyTimer.setSingleShot(true);
    m_replyTimer.setInterval(kReplyTimeoutMs);
    connect(&m_replyTimer, &QTimer::timeout, this, &DragyProvider::onReplyTimeout);

    m_batteryTimer.setInterval(kBatteryPollMs);
    connect(&m_batteryTimer, &QTimer::timeout, this,
            [this] { readCharacteristic(kBatteryCharUuid); });

    m_histogramTimer.setInterval(kHistogramIntervalMs);
    connect(&m_histogramTimer, &QTimer::timeout, this, &DragyProvider::logHistogram);
}

void DragyProvider::stop()
{
    // A user switching integrations mid-configuration abandons the cycle; the
    // next start() begins from a clean detect.
    m_awaitingActivationReboot = false;
    m_activationAttempts = 0;
    BleGpsProviderBase::stop();
    emit statusTextChanged(QString());
}

bool DragyProvider::matches(const QBluetoothDeviceInfo &info) const
{
    return info.name().startsWith(m_deviceNamePrefix)
        || info.serviceUuids().contains(kPrimaryServiceUuid);
}

QBluetoothUuid DragyProvider::serviceUuid() const    { return kPrimaryServiceUuid; }
QBluetoothUuid DragyProvider::notifyCharUuid() const { return kStreamCharUuid; }

int DragyProvider::reconnectDelayMs() const
{
    return m_awaitingActivationReboot ? kActivateReconnectMs
                                      : BleGpsProviderBase::reconnectDelayMs();
}

void DragyProvider::onLinkDown()
{
    m_framer.clear();
    m_replyTimer.stop();
    m_batteryTimer.stop();
    m_histogramTimer.stop();
    m_frameCounts.clear();
    m_step = Step::Idle;
    m_performanceMode = false;
}

void DragyProvider::onReady()
{
    readCharacteristic(kBatteryCharUuid);
    m_batteryTimer.start();
    m_histogramReportsLeft = kHistogramReports;
    m_histogramTimer.start();

    m_awaitingActivationReboot = false;
    m_step = Step::Detecting;
    sendCommand(DragyCmd::detectPerformanceMode(), "Performance Mode detect");
    m_replyTimer.start();
}

void DragyProvider::sendCommand(const QByteArray &frame, const char *what)
{
    qCInfo(lcRaceBox) << "Dragy →" << what;
    if (!writeCharacteristic(kCommandCharUuid, frame))
        qCWarning(lcRaceBox) << "Dragy: could not write" << what;
}

void DragyProvider::onNotify(const QByteArray &value)
{
    // The doc prints the device's replies without the B5 62 sync. Real frames
    // almost certainly carry it, but a reply that arrives without it must not
    // stall the handshake: accept a lone unsynced frame while one is awaited.
    if (m_replyTimer.isActive() && !value.startsWith("\xB5\x62")) {
        UbxFramer::Frame f;
        if (UbxFramer::parseUnsynced(value, f)) {
            qCInfo(lcRaceBox) << "Dragy: reply without UBX sync bytes" << value.toHex(' ');
            handleFrame(f);
            return;
        }
    }
    for (const UbxFramer::Frame &f : m_framer.feed(value))
        handleFrame(f);
}

void DragyProvider::handleFrame(const UbxFramer::Frame &f)
{
    ++m_frameCounts[quint16(f.cls << 8 | f.id)];

    if (f.cls == Ubx::kClsNav && f.id == Ubx::kIdNavPvt) {
        GpsData d;
        if (Ubx::decodeNavPvt(f.payload, d))
            emit dataReady(d);
        return;
    }

    if (f.cls == Ubx::kClsAck) {
        if (f.id == Ubx::kIdNak)
            qCWarning(lcRaceBox) << "Dragy: command rejected (ACK-NAK)" << f.payload.toHex(' ');
        return;
    }

    if (f.cls != Ubx::kClsCfg || f.id != Ubx::kIdValGet)
        return;

    const QHash<quint32, quint64> values = Ubx::parseValGet(f.payload);
    if (m_step == Step::Detecting) {
        m_replyTimer.stop();
        qCInfo(lcRaceBox) << "Dragy: Performance Mode reply" << f.payload.toHex(' ');
        const auto expected = DragyCmd::performanceModeValues();
        bool inMode = true;
        for (auto it = expected.cbegin(); it != expected.cend(); ++it)
            inMode = inMode && values.value(it.key(), ~quint64(0)) == it.value();
        onPerformanceModeKnown(inMode);
    } else if (m_step == Step::ReadingRate && values.contains(DragyCmd::kKeyRateMeas)) {
        m_replyTimer.stop();
        const quint64 ms = values.value(DragyCmd::kKeyRateMeas);
        applyRate(ms > 0 ? int(1000 / ms) : 0);
    }
}

void DragyProvider::onReplyTimeout()
{
    switch (m_step) {
    case Step::Detecting:
        // Per the doc: no matching reply within 2 s means not in Performance Mode.
        qCInfo(lcRaceBox) << "Dragy: no Performance Mode reply within 2 s";
        onPerformanceModeKnown(false);
        break;
    case Step::ReadingRate:
        qCWarning(lcRaceBox) << "Dragy: no rate reply within 2 s — setting it anyway";
        applyRate(0);
        break;
    default:
        break;
    }
}

void DragyProvider::onPerformanceModeKnown(bool inPerformanceMode)
{
    m_performanceMode = inPerformanceMode;
    if (inPerformanceMode) {
        qCInfo(lcRaceBox) << "Dragy: in Performance Mode";
        m_activationAttempts = 0;
        configureStream();
    } else if (m_activationAttempts < kMaxActivations) {
        activatePerformanceMode();
    } else {
        qCWarning(lcRaceBox) << "Dragy: still not in Performance Mode after"
                             << m_activationAttempts << "activations — staying at the default 10 Hz";
        configureStream();
    }
}

void DragyProvider::activatePerformanceMode()
{
    ++m_activationAttempts;
    m_step = Step::Activating;
    emit statusTextChanged(QStringLiteral("CONFIGURING"));
    sendCommand(DragyCmd::activatePerformanceMode(), "Performance Mode activate");
    qCInfo(lcRaceBox) << "Dragy: disconnecting; reconnect in" << kActivateReconnectMs / 1000 << "s";
    m_awaitingActivationReboot = true;
    QTimer::singleShot(kActivateSettleMs, this, [this] {
        if (m_step == Step::Activating)
            disconnectDevice();
    });
}

void DragyProvider::configureStream()
{
    // Four-GNSS and the rate switch both need Performance Mode.
    if (!m_performanceMode) {
        finishHandshake();
        return;
    }
    sendCommand(DragyCmd::fourGnss(), "Four-GNSS");
    m_step = Step::ReadingRate;
    sendCommand(DragyCmd::readRate(), "rate read");
    m_replyTimer.start();
}

void DragyProvider::applyRate(int currentHz)
{
    if (currentHz == m_targetRateHz) {
        qCInfo(lcRaceBox) << "Dragy: rate already" << currentHz << "Hz";
    } else {
        qCInfo(lcRaceBox) << "Dragy: rate" << currentHz << "Hz → setting" << m_targetRateHz << "Hz";
        sendCommand(DragyCmd::setRate(m_targetRateHz), "rate set");
    }
    finishHandshake();
}

void DragyProvider::finishHandshake()
{
    m_step = Step::Streaming;
    emit statusTextChanged(QString());
    qCInfo(lcRaceBox) << "Dragy: streaming";
}

void DragyProvider::onCharacteristicRead(const QBluetoothUuid &uuid, const QByteArray &value)
{
    if (uuid != kBatteryCharUuid || value.size() < 2)
        return;
    emit batteryChanged(quint8(value[1]), false); // second byte = %, max 100
}

void DragyProvider::logHistogram()
{
    QStringList parts;
    for (auto it = m_frameCounts.cbegin(); it != m_frameCounts.cend(); ++it)
        parts << QStringLiteral("%1/%2:%3")
                     .arg(it.key() >> 8, 2, 16, QLatin1Char('0'))
                     .arg(it.key() & 0xFF, 2, 16, QLatin1Char('0'))
                     .arg(it.value());
    qCInfo(lcRaceBox).noquote() << "Dragy UBX frames last" << kHistogramIntervalMs / 1000
                                << "s:" << (parts.isEmpty() ? QStringLiteral("none") : parts.join(' '));
    m_frameCounts.clear();
    if (--m_histogramReportsLeft <= 0)
        m_histogramTimer.stop();
}

#endif // HAVE_BLUETOOTH
