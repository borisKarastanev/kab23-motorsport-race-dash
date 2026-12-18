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

signals:
    void dataReady(const GpsData &data);
    void connectionStateChanged(bool connected);
    // Battery reported out of band (not inside a GpsData sample). pct 0-100.
    void batteryChanged(int percent, bool charging);
    // Short, user-facing transient state such as "CONFIGURING"; empty when
    // there is nothing to report. Shown in the status bar.
    void statusTextChanged(const QString &text);
};
