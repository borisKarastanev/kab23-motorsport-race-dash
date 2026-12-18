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

    m_measureTimer.setSingleShot(true);
    connect(&m_measureTimer, &QTimer::timeout, this, &DragyProvider::onMeasureTimer);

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
    m_otherFramer.clear();
    endReply();
    m_measureTimer.stop();
    m_measureCounting = false;
    m_rawLogClock.invalidate();
    m_batteryTimer.stop();
    m_histogramTimer.stop();
    m_frameCounts.clear();
    m_step = Step::Idle;
}

void DragyProvider::onReady()
{
    readCharacteristic(kBatteryCharUuid);
    m_batteryTimer.start();
    m_histogramReportsLeft = kHistogramReports;
    m_histogramTimer.start();
    m_otherLogLinesLeft = kOtherLogLines;

    m_awaitingActivationReboot = false;
    m_step = Step::Detecting;
    awaitReply();
    sendCommand(DragyCmd::detectPerformanceMode(), "Performance Mode detect");
}

void DragyProvider::sendCommand(const QByteArray &frame, const char *what)
{
    qCInfo(lcRaceBox).noquote() << "Dragy →" << what << frame.toHex(' ');
    if (!writeCharacteristic(kCommandCharUuid, frame))
        qCWarning(lcRaceBox) << "Dragy: could not write" << what;
    m_rawLogClock.start();
    m_rawLogLinesLeft = kRawLogLines;
}

bool DragyProvider::takeLogLine(int &budget)
{
    if (budget <= 0)
        return false;
    if (--budget == 0)
        qCInfo(lcRaceBox) << "Dragy: (diagnostic log limit reached)";
    return true;
}

void DragyProvider::awaitReply()
{
    m_replyBytes.clear();
    m_replyTimer.start();
}

void DragyProvider::endReply()
{
    m_replyTimer.stop();
    m_replyBytes.clear();
}

void DragyProvider::onNotify(const QByteArray &value)
{
    if (m_rawLogClock.isValid() && m_rawLogClock.elapsed() < kRawLogWindowMs
        && takeLogLine(m_rawLogLinesLeft))
        qCInfo(lcRaceBox).noquote() << "Dragy fd02 raw:" << value.toHex(' ');

    collectReplyBytes(value);
    // Normal path: properly synced UBX frames. A matched reply stops the timer
    // (and clears m_replyBytes) inside handleFrame().
    for (const UbxFramer::Frame &f : m_framer.feed(value))
        handleFrame(f);
    if (m_replyTimer.isActive())
        tryUnsyncedReply();
}

void DragyProvider::onOtherNotify(const QBluetoothUuid &uuid, const QByteArray &value)
{
    // Not in the doc's data path: always worth seeing on the bench.
    if (takeLogLine(m_otherLogLinesLeft))
        qCInfo(lcRaceBox).noquote() << "Dragy notify on" << uuid.toString(QUuid::WithoutBraces)
                                    << ":" << value.toHex(' ');
    // A reply might come out here instead of on fd02: handle it the same way.
    collectReplyBytes(value);
    for (const UbxFramer::Frame &f : m_otherFramer.feed(value))
        handleFrame(f);
    if (m_replyTimer.isActive())
        tryUnsyncedReply();
}

void DragyProvider::collectReplyBytes(const QByteArray &value)
{
    if (!m_replyTimer.isActive())
        return;
    m_replyBytes.append(value);
    if (m_replyBytes.size() > kMaxReplyBytes)
        m_replyBytes.remove(0, m_replyBytes.size() - kMaxReplyBytes);
}

bool DragyProvider::tryUnsyncedReply()
{
    // A CFG-VALGET reply (06 8B …) anywhere in what has arrived, complete and
    // checksum-valid.
    UbxFramer::Frame f;
    const int at = UbxFramer::findUnsynced(m_replyBytes, Ubx::kClsCfg, Ubx::kIdValGet, f);
    if (at < 0)
        return false;
    qCInfo(lcRaceBox) << "Dragy: reply without UBX sync bytes"
                      << m_replyBytes.mid(at, 6 + f.payload.size()).toHex(' ');
    handleFrame(f);
    return true;
}

void DragyProvider::handleFrame(const UbxFramer::Frame &f)
{
    if (m_histogramTimer.isActive()) // only counted while it is still being reported
        ++m_frameCounts[quint16(f.cls << 8 | f.id)];

    if (f.cls == Ubx::kClsNav && f.id == Ubx::kIdNavPvt) {
        if (m_step == Step::Measuring && m_measureCounting)
            ++m_navCount;
        GpsData d;
        if (Ubx::decodeNavPvt(f.payload, d))
            emit dataReady(d);
        return;
    }
    if (f.cls == Ubx::kClsNav)
        return; // other NAV messages (DOP, SAT) are expected and unused

    if (f.cls == Ubx::kClsAck) {
        // Payload = class/id of the command being answered, e.g. 06/8a for
        // CFG-VALSET — tells the bench log exactly which commands landed.
        const QString what = f.payload.size() >= 2
            ? QStringLiteral("%1/%2").arg(quint8(f.payload[0]), 2, 16, QLatin1Char('0'))
                                     .arg(quint8(f.payload[1]), 2, 16, QLatin1Char('0'))
            : QString::fromLatin1(f.payload.toHex(' '));
        if (f.id == Ubx::kIdNak)
            qCWarning(lcRaceBox).noquote() << "Dragy: command rejected (ACK-NAK) for" << what;
        else if (f.id == Ubx::kIdAck)
            qCInfo(lcRaceBox).noquote() << "Dragy: command accepted (ACK-ACK) for" << what;
        return;
    }

    if (f.cls == Ubx::kClsCfg && f.id == Ubx::kIdValGet && m_step == Step::Detecting) {
        endReply();
        const QHash<quint32, quint64> values = Ubx::parseValGet(f.payload);
        const auto expected = DragyCmd::performanceModeValues();
        bool inMode = true;
        for (auto it = expected.cbegin(); it != expected.cend(); ++it)
            inMode = inMode && values.value(it.key(), ~quint64(0)) == it.value();
        qCInfo(lcRaceBox) << "Dragy: Performance Mode reply" << f.payload.toHex(' ')
                          << "— in Performance Mode:" << inMode;
        configureAndMeasure();
        return;
    }

    // Anything else is unexpected: log it whole.
    if (takeLogLine(m_otherLogLinesLeft))
        qCInfo(lcRaceBox).noquote()
            << QStringLiteral("Dragy: unhandled UBX %1/%2:")
                   .arg(f.cls, 2, 16, QLatin1Char('0')).arg(f.id, 2, 16, QLatin1Char('0'))
            << f.payload.toHex(' ');
}

void DragyProvider::onReplyTimeout()
{
    if (m_step != Step::Detecting)
        return;
    qCInfo(lcRaceBox) << "Dragy: no Performance Mode reply within 2 s — measuring the rate instead";
    configureAndMeasure();
}

void DragyProvider::configureAndMeasure()
{
    sendCommand(DragyCmd::fourGnss(), "Four-GNSS");
    sendCommand(DragyCmd::setRate(m_targetRateHz),
                QStringLiteral("rate set %1 Hz").arg(m_targetRateHz).toLatin1().constData());
    m_step = Step::Measuring;
    m_measureCounting = false;
    m_measureTimer.start(kMeasureSettleMs);
}

void DragyProvider::onMeasureTimer()
{
    if (m_step != Step::Measuring)
        return;
    if (!m_measureCounting) {
        m_measureCounting = true;
        m_navCount = 0;
        m_measureClock.start();
        m_measureTimer.start(kMeasureWindowMs);
        return;
    }

    m_measureCounting = false;
    const double hz = m_navCount * 1000.0 / qMax<qint64>(1, m_measureClock.elapsed());
    const QString rate = QString::number(hz, 'f', 1);
    if (hz >= m_targetRateHz * kRateReachedRatio) {
        qCInfo(lcRaceBox).noquote() << "Dragy: NAV-PVT at" << rate << "Hz — target"
                                    << m_targetRateHz << "Hz reached";
        m_activationAttempts = 0;
        finishHandshake();
    } else if (m_activationAttempts < kMaxActivations) {
        qCInfo(lcRaceBox).noquote() << "Dragy: NAV-PVT at" << rate << "Hz, target"
                                    << m_targetRateHz << "Hz — activating Performance Mode";
        activatePerformanceMode();
    } else {
        qCWarning(lcRaceBox).noquote() << "Dragy: NAV-PVT still at" << rate << "Hz after"
                                       << m_activationAttempts << "activations — carrying on at that rate";
        finishHandshake();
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
