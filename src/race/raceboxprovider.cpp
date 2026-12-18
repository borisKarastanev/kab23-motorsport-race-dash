#ifdef HAVE_BLUETOOTH

#include "src/race/raceboxprovider.h"
#include "src/race/ubxdecode.h"

// Nordic UART service
static const QBluetoothUuid kUartServiceUuid{
    QStringLiteral("6E400001-B5A3-F393-E0A9-E50E24DCCA9E")};
// TX characteristic — device sends data here; client subscribes for notifications
static const QBluetoothUuid kTxCharUuid{
    QStringLiteral("6E400003-B5A3-F393-E0A9-E50E24DCCA9E")};

RaceBoxProvider::RaceBoxProvider(const QString &deviceNamePrefix, QObject *parent)
    : BleGpsProviderBase(parent)
    , m_deviceNamePrefix(deviceNamePrefix)
{
}

bool RaceBoxProvider::matches(const QBluetoothDeviceInfo &info) const
{
    return info.name().startsWith(m_deviceNamePrefix);
}

QBluetoothUuid RaceBoxProvider::serviceUuid() const    { return kUartServiceUuid; }
QBluetoothUuid RaceBoxProvider::notifyCharUuid() const { return kTxCharUuid; }

void RaceBoxProvider::onNotify(const QByteArray &value)
{
    for (const UbxFramer::Frame &f : m_framer.feed(value)) {
        if (f.cls != Ubx::kClsRaceBox || f.id != Ubx::kIdRaceBoxData)
            continue;
        GpsData d;
        if (Ubx::decodeRaceBoxData(f.payload, d))
            emit dataReady(d);
    }
}

#endif // HAVE_BLUETOOTH
