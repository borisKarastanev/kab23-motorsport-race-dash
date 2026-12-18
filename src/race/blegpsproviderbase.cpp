#ifdef HAVE_BLUETOOTH

#include "src/race/blegpsproviderbase.h"
#include "src/core/logging.h"
#include <QBluetoothLocalDevice>
#include <QElapsedTimer>
#include <QStringList>

namespace {
// When any BLE GPS link was last torn down, process-wide: the BlueZ settle
// belongs to the adapter, not to one provider instance, so a provider started
// right after another was stopped (an integration switch, or a quick off/on)
// waits out the remainder before it scans.
QElapsedTimer &lastLinkClosed()
{
    static QElapsedTimer t;
    return t;
}
}

BleGpsProviderBase::BleGpsProviderBase(QObject *parent)
    : IGpsProvider(parent)
{
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &BleGpsProviderBase::startScan);
    m_setupTimer.setSingleShot(true);
    m_setupTimer.setInterval(kSetupTimeoutMs);
    connect(&m_setupTimer, &QTimer::timeout, this,
            [this] { dropLink("setup did not finish in time"); });
}

BleGpsProviderBase::~BleGpsProviderBase()
{
    // No virtual calls here: the subclass part is already gone. The scanner,
    // controller and service are children and are deleted with us; only make
    // sure none of them calls back into a half-destroyed object first.
    m_running = false;
    m_retryTimer.stop();
    m_setupTimer.stop();
    if (m_scanner) { m_scanner->disconnect(this); m_scanner->stop(); }
    if (m_service) m_service->disconnect(this);
    if (m_ctrl)    { m_ctrl->disconnect(this); m_ctrl->disconnectFromDevice(); }
}

void BleGpsProviderBase::start()
{
    if (m_running)
        return;
    m_running = true;

    QBluetoothLocalDevice localDevice;
    if (localDevice.isValid() &&
        localDevice.hostMode() == QBluetoothLocalDevice::HostPoweredOff)
        localDevice.setHostMode(QBluetoothLocalDevice::HostConnectable);

    if (!m_scanner) {
        m_scanner = new QBluetoothDeviceDiscoveryAgent(this);
        m_scanner->setLowEnergyDiscoveryTimeout(10000);
        connect(m_scanner, &QBluetoothDeviceDiscoveryAgent::deviceDiscovered,
                this, &BleGpsProviderBase::onDeviceDiscovered);
        connect(m_scanner, &QBluetoothDeviceDiscoveryAgent::finished,
                this, &BleGpsProviderBase::onScanFinished);
        connect(m_scanner, &QBluetoothDeviceDiscoveryAgent::errorOccurred,
                this, &BleGpsProviderBase::onScanError);
    }
    const qint64 settleLeft = lastLinkClosed().isValid()
        ? kTeardownSettleMs - lastLinkClosed().elapsed() : 0;
    if (settleLeft > 0) {
        qCInfo(lcRaceBox) << "Scanning for" << deviceLabel() << "in" << settleLeft
                          << "ms (previous link still tearing down)";
        scheduleScan(int(settleLeft));
        return;
    }
    qCInfo(lcRaceBox) << "Scanning for" << deviceLabel();
    startScan();
}

void BleGpsProviderBase::stop()
{
    if (!m_running)
        return;
    m_running = false;
    m_retryTimer.stop();
    if (m_scanner)
        m_scanner->stop();
    const bool wasConnected = m_ctrl != nullptr;
    teardownLink();
    if (wasConnected)
        emit connectionStateChanged(false);
    qCInfo(lcRaceBox) << deviceLabel() << "integration stopped";
}

void BleGpsProviderBase::teardownLink()
{
    m_ready = false;
    m_setupTimer.stop();
    onLinkDown();
    if (m_infoService) {
        m_infoService->disconnect(this);
        m_infoService->deleteLater();
        m_infoService = nullptr;
    }
    if (m_service) {
        m_service->disconnect(this);
        m_service->deleteLater();
        m_service = nullptr;
    }
    if (m_ctrl) {
        lastLinkClosed().start();
        // Disconnect our slots first: a teardown must not re-enter
        // onDisconnected() and schedule a rescan.
        m_ctrl->disconnect(this);
        m_ctrl->disconnectFromDevice();
        m_ctrl->deleteLater();
        m_ctrl = nullptr;
    }
}

void BleGpsProviderBase::scheduleScan(int delayMs)
{
    // One timer; if a retry is already pending keep the longer delay, so an
    // error's back-off isn't cut short by a concurrent finished(). Whether a
    // scan is still wanted is decided when it fires, in startScan().
    // remainingTime() is -1 when idle.
    if (!m_running)
        return;
    m_retryTimer.start(qMax(delayMs, m_retryTimer.remainingTime()));
}

void BleGpsProviderBase::startScan()
{
    if (!m_running || m_ctrl || !m_scanner || m_scanner->isActive())
        return;
    m_scanner->start(QBluetoothDeviceDiscoveryAgent::LowEnergyMethod);
}

void BleGpsProviderBase::onDeviceDiscovered(const QBluetoothDeviceInfo &info)
{
    if (!m_running || m_ctrl || !matches(info))
        return;
    qCInfo(lcRaceBox) << "Found" << info.name() << "— connecting";
    m_scanner->stop();
    connectToDevice(info);
}

void BleGpsProviderBase::onScanFinished()
{
    scheduleScan(2000);
}

void BleGpsProviderBase::onScanError(QBluetoothDeviceDiscoveryAgent::Error err)
{
    // Adapter may not be ready at boot (race with bluetoothd startup) — retry after delay
    qCWarning(lcRaceBox) << "Scan error" << err << "— retrying in 5 s";
    scheduleScan(5000);
}

void BleGpsProviderBase::connectToDevice(const QBluetoothDeviceInfo &info)
{
    m_ctrl = QLowEnergyController::createCentral(info, this);
    connect(m_ctrl, &QLowEnergyController::connected,
            this, &BleGpsProviderBase::onConnected);
    connect(m_ctrl, &QLowEnergyController::disconnected,
            this, &BleGpsProviderBase::onDisconnected);
    connect(m_ctrl, &QLowEnergyController::discoveryFinished,
            this, &BleGpsProviderBase::onAllServicesDiscovered);
    // A connect attempt that fails outright never emits disconnected(), which
    // would leave m_ctrl set and block every future scan. Treat it as one.
    connect(m_ctrl, &QLowEnergyController::errorOccurred, this,
            [this](QLowEnergyController::Error e) {
                qCWarning(lcRaceBox) << deviceLabel() << "controller error" << e;
                if (m_ctrl && m_ctrl->state() == QLowEnergyController::UnconnectedState)
                    onDisconnected();
            });
    m_ctrl->connectToDevice();
}

void BleGpsProviderBase::onConnected()
{
    qCInfo(lcRaceBox) << "Connected — discovering services";
    emit connectionStateChanged(true);
    m_setupTimer.start();
    m_ctrl->discoverServices();
}

void BleGpsProviderBase::onDisconnected()
{
    const int delay = reconnectDelayMs();
    qCInfo(lcRaceBox) << "Disconnected — reconnecting in" << delay / 1000 << "s";
    teardownLink();
    emit connectionStateChanged(false);
    scheduleScan(delay);
}

void BleGpsProviderBase::dropLink(const char *reason)
{
    if (!m_ctrl)
        return;
    qCWarning(lcRaceBox) << deviceLabel() << "dropping link:" << reason;
    onDisconnected();
}

void BleGpsProviderBase::onAllServicesDiscovered()
{
    if (!m_ctrl->services().contains(serviceUuid())) {
        qCWarning(lcRaceBox) << "Service" << serviceUuid() << "not found on device";
        dropLink("service missing");
        return;
    }

    QStringList services;
    for (const QBluetoothUuid &u : m_ctrl->services())
        services << u.toString(QUuid::WithoutBraces);
    qCInfo(lcRaceBox).noquote() << deviceLabel() << "services:" << services.join(' ');

    m_service = m_ctrl->createServiceObject(serviceUuid(), this);
    connect(m_service, &QLowEnergyService::stateChanged,
            this, &BleGpsProviderBase::onServiceStateChanged);
    connect(m_service, &QLowEnergyService::characteristicChanged,
            this, &BleGpsProviderBase::onCharacteristicChanged);
    connect(m_service, &QLowEnergyService::characteristicRead,
            this, &BleGpsProviderBase::onCharacteristicReadDone);
    connect(m_service, &QLowEnergyService::descriptorWritten,
            this, &BleGpsProviderBase::onDescriptorWritten);
    connect(m_service, &QLowEnergyService::errorOccurred, this,
            [this](QLowEnergyService::ServiceError e) {
                qCWarning(lcRaceBox) << deviceLabel() << "GATT error" << e;
                // During setup (discovery, enabling notifications) an error
                // means the link will never deliver data — typically stale
                // BlueZ objects after a too-quick reconnect. Start over. Once
                // streaming, a failed write/read is the integration's to retry.
                if (!m_ready)
                    dropLink("GATT error during setup");
            });
    // SkipValueDiscovery: finds characteristics and descriptors without reading
    // their values — fewer BLE round-trips, faster than full discovery.
    m_service->discoverDetails(QLowEnergyService::DiscoveryMode::SkipValueDiscovery);
}

void BleGpsProviderBase::onServiceStateChanged(QLowEnergyService::ServiceState state)
{
    if (state != QLowEnergyService::RemoteServiceDiscovered)
        return;
    logServiceLayout();

    const QLowEnergyCharacteristic notifyChar = m_service->characteristic(notifyCharUuid());
    if (!notifyChar.isValid()) {
        qCWarning(lcRaceBox) << "Notify characteristic" << notifyCharUuid() << "not found";
        dropLink("notify characteristic missing");
        return;
    }

    const QLowEnergyDescriptor cccd = notifyChar.descriptor(
        QBluetoothUuid::DescriptorType::ClientCharacteristicConfiguration);
    if (!cccd.isValid()) {
        qCWarning(lcRaceBox) << "CCCD not found — notifications unavailable";
        dropLink("notifications unavailable");
        return;
    }

    m_service->writeDescriptor(cccd, QByteArray::fromHex("0100"));
}

void BleGpsProviderBase::onDescriptorWritten(const QLowEnergyDescriptor &d, const QByteArray &value)
{
    if (m_ready
        || d.type() != QBluetoothUuid::DescriptorType::ClientCharacteristicConfiguration
        || value != QByteArray::fromHex("0100"))
        return;
    qCInfo(lcRaceBox) << "Notifications enabled — MTU" << (m_ctrl ? m_ctrl->mtu() : 0);
    m_setupTimer.stop();
    m_ready = true;
    if (subscribeAllNotifiable())
        subscribeOtherNotifiable();
    onReady();
    logDeviceInfo();
}

void BleGpsProviderBase::logDeviceInfo()
{
    const QBluetoothUuid infoUuid(QBluetoothUuid::ServiceClassUuid::DeviceInformation);
    if (!m_ctrl || m_infoService || !m_ctrl->services().contains(infoUuid))
        return;
    m_infoService = m_ctrl->createServiceObject(infoUuid, this);
    if (!m_infoService)
        return;
    connect(m_infoService, &QLowEnergyService::stateChanged, this,
            [this](QLowEnergyService::ServiceState state) {
                if (state != QLowEnergyService::RemoteServiceDiscovered || !m_infoService)
                    return;
                QStringList parts;
                for (const QLowEnergyCharacteristic &c : m_infoService->characteristics()) {
                    const QString name = QBluetoothUuid::characteristicToString(
                        static_cast<QBluetoothUuid::CharacteristicType>(
                            c.uuid().toUInt16()));
                    const QString value = QString::fromUtf8(c.value()).trimmed();
                    parts << QStringLiteral("%1=%2")
                                 .arg(name.isEmpty() ? c.uuid().toString(QUuid::WithoutBraces) : name,
                                      value.isEmpty() ? QString::fromLatin1(c.value().toHex(' ')) : value);
                }
                qCInfo(lcRaceBox).noquote() << deviceLabel() << "device info:" << parts.join(", ");
            });
    // Errors here only cost the log line; never touch the GPS link over them.
    connect(m_infoService, &QLowEnergyService::errorOccurred, this,
            [this](QLowEnergyService::ServiceError e) {
                qCInfo(lcRaceBox) << deviceLabel() << "device info unavailable:" << e;
            });
    // Full discovery reads every characteristic's value (all are short strings).
    m_infoService->discoverDetails(QLowEnergyService::DiscoveryMode::FullDiscovery);
}

void BleGpsProviderBase::logServiceLayout() const
{
    for (const QLowEnergyCharacteristic &c : m_service->characteristics()) {
        const auto p = c.properties();
        QStringList props;
        if (p & QLowEnergyCharacteristic::Read)            props << "read";
        if (p & QLowEnergyCharacteristic::Write)           props << "write";
        if (p & QLowEnergyCharacteristic::WriteNoResponse) props << "write-no-rsp";
        if (p & QLowEnergyCharacteristic::Notify)          props << "notify";
        if (p & QLowEnergyCharacteristic::Indicate)        props << "indicate";
        qCInfo(lcRaceBox).noquote() << "  characteristic" << c.uuid().toString(QUuid::WithoutBraces)
                                    << props.join(',') << "descriptors:" << c.descriptors().size();
    }
}

void BleGpsProviderBase::subscribeOtherNotifiable()
{
    for (const QLowEnergyCharacteristic &c : m_service->characteristics()) {
        if (c.uuid() == notifyCharUuid())
            continue;
        const bool notify   = c.properties() & QLowEnergyCharacteristic::Notify;
        const bool indicate = c.properties() & QLowEnergyCharacteristic::Indicate;
        if (!notify && !indicate)
            continue;
        const QLowEnergyDescriptor cccd = c.descriptor(
            QBluetoothUuid::DescriptorType::ClientCharacteristicConfiguration);
        if (!cccd.isValid()) {
            qCInfo(lcRaceBox) << "  no CCCD on" << c.uuid() << "— cannot subscribe";
            continue;
        }
        qCInfo(lcRaceBox).noquote() << "  also subscribing to"
                                    << c.uuid().toString(QUuid::WithoutBraces)
                                    << (notify ? "(notify)" : "(indicate)");
        // Failures after m_ready are only logged (see the GATT error handler).
        m_service->writeDescriptor(cccd, QByteArray::fromHex(notify ? "0100" : "0200"));
    }
}

void BleGpsProviderBase::onCharacteristicChanged(const QLowEnergyCharacteristic &c,
                                                  const QByteArray &value)
{
    if (c.uuid() == notifyCharUuid())
        onNotify(value);
    else
        onOtherNotify(c.uuid(), value);
}

void BleGpsProviderBase::onCharacteristicReadDone(const QLowEnergyCharacteristic &c,
                                                   const QByteArray &value)
{
    onCharacteristicRead(c.uuid(), value);
}

bool BleGpsProviderBase::writeCharacteristic(const QBluetoothUuid &charUuid, const QByteArray &data)
{
    if (!m_ready || !m_service || !m_ctrl)
        return false;
    const QLowEnergyCharacteristic ch = m_service->characteristic(charUuid);
    if (!ch.isValid()) {
        qCWarning(lcRaceBox) << "Write characteristic" << charUuid << "not found";
        return false;
    }
    const auto mode = (ch.properties() & QLowEnergyCharacteristic::Write)
        ? QLowEnergyService::WriteWithResponse
        : QLowEnergyService::WriteWithoutResponse;
    // One command = one write. Devices like the Dragy parse each write as a
    // whole command, so splitting one across writes makes it unreadable (seen
    // on the bench: every command ignored). A write-with-response longer than
    // one ATT packet is sent by BlueZ as a long (prepared) write, up to 512
    // bytes, so it never needs splitting here.
    //
    // Only a write-without-response must fit one packet. Split that only when
    // the MTU is actually known: the BlueZ D-Bus backend reports -1, and
    // guessing the 23-byte minimum would split needlessly.
    const int mtu = m_ctrl->mtu();
    if (mode == QLowEnergyService::WriteWithoutResponse && mtu > 3 && data.size() > mtu - 3) {
        for (int i = 0; i < data.size(); i += mtu - 3)
            m_service->writeCharacteristic(ch, data.mid(i, mtu - 3), mode);
        return true;
    }
    m_service->writeCharacteristic(ch, data, mode);
    return true;
}

bool BleGpsProviderBase::readCharacteristic(const QBluetoothUuid &charUuid)
{
    if (!m_ready || !m_service)
        return false;
    const QLowEnergyCharacteristic ch = m_service->characteristic(charUuid);
    if (!ch.isValid())
        return false;
    m_service->readCharacteristic(ch);
    return true;
}


#endif // HAVE_BLUETOOTH
