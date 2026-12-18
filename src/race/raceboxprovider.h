#pragma once

#ifdef HAVE_BLUETOOTH

#include "src/race/blegpsproviderbase.h"
#include "src/race/ubxframer.h"

// RaceBox Mini / Mini S / Micro (RaceBox BLE Protocol rev 9): Nordic UART
// service, UBX 0xFF/0x01 data packets pushed at up to 25 Hz as soon as TX
// notifications are on. Read-only — nothing is ever written to the device.
class RaceBoxProvider : public BleGpsProviderBase {
    Q_OBJECT
public:
    explicit RaceBoxProvider(const QString &deviceNamePrefix = "RaceBox Mini",
                             QObject *parent = nullptr);

protected:
    QString        deviceLabel() const override { return m_deviceNamePrefix; }
    bool           matches(const QBluetoothDeviceInfo &info) const override;
    QBluetoothUuid serviceUuid() const override;
    QBluetoothUuid notifyCharUuid() const override;
    void           onNotify(const QByteArray &value) override;
    void           onLinkDown() override { m_framer.clear(); }

private:
    QString   m_deviceNamePrefix;
    UbxFramer m_framer;
};

#endif // HAVE_BLUETOOTH
