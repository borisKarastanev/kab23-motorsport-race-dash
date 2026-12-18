#pragma once

#include "src/race/gpsdata.h"
#include <QObject>
#include <QString>

// One GPS device integration (RaceBox, Dragy, or a mock of either). Owned and
// swapped at runtime by GpsIntegrationManager; every implementation must make
// stop() a full teardown (no scan, no connection, no pending retry) so the
// next integration gets a free Bluetooth adapter.
class IGpsProvider : public QObject {
    Q_OBJECT
public:
    explicit IGpsProvider(QObject *parent = nullptr) : QObject(parent) {}
    virtual ~IGpsProvider() = default;

    virtual void start() = 0;
    virtual void stop()  = 0;

    // How long the platform needs after this provider's stop() before another
    // provider may start (GpsIntegrationManager waits this out on a switch).
    // A BLE link is torn down asynchronously by BlueZ; reconnecting straight
    // away hits its stale GATT objects. 0 for providers with nothing to settle.
    virtual int restartCooldownMs() const { return 0; }

signals:
    void dataReady(const GpsData &data);
    void connectionStateChanged(bool connected);
    // Battery reported out of band (not inside a GpsData sample). pct 0-100.
    void batteryChanged(int percent, bool charging);
    // Short, user-facing transient state such as "CONFIGURING"; empty when
    // there is nothing to report. Shown in the status bar.
    void statusTextChanged(const QString &text);
};
