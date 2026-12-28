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
    // Delay before rescanning after a disconnect. kTeardownSettleMs by default.
    virtual int  reconnectDelayMs() const { return kTeardownSettleMs; }
    // Diagnostics: when true, once the link is ready every other characteristic
    // of serviceUuid() that can notify or indicate is subscribed too, and its
    // bytes arrive in onOtherNotify(). For devices whose doc may not say where
    // every reply comes out.
    virtual bool subscribeAllNotifiable() const { return false; }
    virtual void onOtherNotify(const QBluetoothUuid &uuid, const QByteArray &value)
    { Q_UNUSED(uuid) Q_UNUSED(value) }

    // Writes to a characteristic of serviceUuid() as a single write (see the
    // .cpp for why commands are never split). Uses write-with-response when the characteristic
    // supports it. Returns false when the link or characteristic is missing.
    bool writeCharacteristic(const QBluetoothUuid &charUuid, const QByteArray &data);
    // Reads a characteristic of serviceUuid(); the value arrives in
    // onCharacteristicRead().
    bool readCharacteristic(const QBluetoothUuid &charUuid);
    // Drops the current link now (no waiting for BlueZ to report it); the usual
    // reconnect path follows after reconnectDelayMs().
    void disconnectDevice() { dropLink("requested by integration"); }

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
    void logServiceLayout() const;
    // Reads the standard Device Information service (0x180A: model, serial,
    // firmware, …) once per link and logs it — what device support asks for.
    void logDeviceInfo();
    void subscribeOtherNotifiable();

    // BlueZ needs this long to tear a connection down before a device can be
    // reconnected cleanly: an immediate reconnect reuses stale D-Bus GATT
    // objects and fails with InvalidService. Applies across instances too —
    // see start() — since switching integrations replaces the provider.
    static constexpr int kTeardownSettleMs = 5000;
    // Connected → notifications enabled must finish within this, or the link
    // is dropped and retried.
    static constexpr int kSetupTimeoutMs   = 15000;

    bool                            m_running = false;
    bool                            m_ready   = false;
    QBluetoothDeviceDiscoveryAgent *m_scanner = nullptr;
    QLowEnergyController           *m_ctrl    = nullptr;
    QLowEnergyService              *m_service = nullptr;
    QLowEnergyService              *m_infoService = nullptr; // 0x180A, logging only
    // The single pending scan restart. Every retry path (scan finished, scan
    // error, disconnect) goes through scheduleScan(), so retries can never
    // stack into parallel chains however many of those signals fire.
    QTimer                          m_retryTimer;
    QTimer                          m_setupTimer;
};

#endif // HAVE_BLUETOOTH
