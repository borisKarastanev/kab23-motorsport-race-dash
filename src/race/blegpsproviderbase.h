#pragma once

#ifdef HAVE_BLUETOOTH

#include "src/race/igpsprovider.h"
#include <QBluetoothDeviceDiscoveryAgent>
#include <QBluetoothDeviceInfo>
#include <QBluetoothUuid>
#include <QLowEnergyController>
#include <QLowEnergyService>
#include <QTimer>

// The scan → connect → discover → subscribe → reconnect lifecycle shared by
// every BLE GPS integration. A subclass names its device, service and notify
// characteristic and handles the bytes; everything about keeping a link alive
// on BlueZ lives here, once.
//
// Lifecycle: start() scans until matches() accepts a device, connects,
// discovers serviceUuid(), enables notifications on notifyCharUuid(), then calls
// onReady(). Any disconnect tears the link down and rescans after
// reconnectDelayMs(). stop() is a full teardown: nothing scans, connects or
// retries afterwards, so another integration can take the adapter.
class BleGpsProviderBase : public IGpsProvider {
    Q_OBJECT
public:
    explicit BleGpsProviderBase(QObject *parent = nullptr);
    ~BleGpsProviderBase() override;

    void start() override;
    void stop()  override;
    int  restartCooldownMs() const override { return kTeardownSettleMs; }

protected:
    virtual QString        deviceLabel() const = 0;   // for logs, e.g. "RaceBox Mini"
    virtual bool           matches(const QBluetoothDeviceInfo &info) const = 0;
    virtual QBluetoothUuid serviceUuid() const = 0;
    virtual QBluetoothUuid notifyCharUuid() const = 0;

    // Notifications are enabled: the link is usable.
    virtual void onReady() {}
    // Raw bytes from the notify characteristic.
    virtual void onNotify(const QByteArray &value) = 0;
    // Result of a readCharacteristic() call.
    virtual void onCharacteristicRead(const QBluetoothUuid &uuid, const QByteArray &value)
    { Q_UNUSED(uuid) Q_UNUSED(value) }
    // The link went down (or stop() was called): reset per-connection state.
    virtual void onLinkDown() {}
    // Delay before rescanning after a disconnect. 5 s by default: an immediate
    // reconnect reuses stale BlueZ D-Bus GATT objects and fails with
    // InvalidService, so BlueZ needs time to fully tear the connection down.
    virtual int  reconnectDelayMs() const { return 5000; }

    // Writes to a characteristic of serviceUuid(), split into chunks that fit
    // the negotiated ATT MTU. Uses write-with-response when the characteristic
    // supports it. Returns false when the link or characteristic is missing.
    bool writeCharacteristic(const QBluetoothUuid &charUuid, const QByteArray &data);
    // Reads a characteristic of serviceUuid(); the value arrives in
    // onCharacteristicRead().
    bool readCharacteristic(const QBluetoothUuid &charUuid);
    // Drops the current link now (no waiting for BlueZ to report it); the usual
    // reconnect path follows after reconnectDelayMs().
    void disconnectDevice() { dropLink("requested by integration"); }
    bool isLinkReady() const { return m_ready; }

private slots:
    void onDeviceDiscovered(const QBluetoothDeviceInfo &info);
    void onScanFinished();
    void onScanError(QBluetoothDeviceDiscoveryAgent::Error error);
    void onConnected();
    void onDisconnected();
    void onAllServicesDiscovered();
    void onServiceStateChanged(QLowEnergyService::ServiceState state);
    void onCharacteristicChanged(const QLowEnergyCharacteristic &c, const QByteArray &value);
    void onCharacteristicReadDone(const QLowEnergyCharacteristic &c, const QByteArray &value);
    void onDescriptorWritten(const QLowEnergyDescriptor &d, const QByteArray &value);

private:
    void connectToDevice(const QBluetoothDeviceInfo &info);
    void scheduleScan(int delayMs);
    void startScan();
    void teardownLink();
    // Abandons a link that can't be used (setup failed or stalled) through the
    // normal disconnect → rescan path, so it can never sit "connected" with
    // no data.
    void dropLink(const char *reason);

    // BlueZ needs this long to tear a connection down before the same device
    // can be reconnected cleanly.
    static constexpr int kTeardownSettleMs = 5000;
    // Connected → notifications enabled must finish within this, or the link
    // is dropped and retried.
    static constexpr int kSetupTimeoutMs   = 15000;

    bool                            m_running = false;
    bool                            m_ready   = false;
    QBluetoothDeviceDiscoveryAgent *m_scanner = nullptr;
    QLowEnergyController           *m_ctrl    = nullptr;
    QLowEnergyService              *m_service = nullptr;
    // The single pending scan restart. Every retry path (scan finished, scan
    // error, disconnect) goes through scheduleScan(), so retries can never
    // stack into parallel chains however many of those signals fire.
    QTimer                          m_retryTimer;
    QTimer                          m_setupTimer;
};

#endif // HAVE_BLUETOOTH
