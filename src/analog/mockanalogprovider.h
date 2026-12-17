#pragma once

#include "src/analog/ianalogprovider.h"
#include <QTimer>

class DashConfig;

// Simulated Arduino bridge, 20 Hz. Encodes a fuel level into the fuel channel
// exactly as the real wiring would present it (ohms through the pull-up, or
// volts in factory-cluster mode) using the same AnalogScaling functions the
// model decodes with, so the full decode path is exercised.
//
//   MOCK_FUEL_LITERS=<n>     hold a fixed level (otherwise: drain full → empty
//                            over ~5 min, then refill)
//   MOCK_FUEL_FAULT=open     sender open circuit
//   MOCK_FUEL_FAULT=short    sender shorted to ground → SHORT. In factory-
//                            cluster mode a short reads 0 V, which can't be
//                            told from an unpowered cluster, so it shows
//                            NO SIGNAL there (see AnalogModel::classifyFault)
//
// Slosh is simulated as a ±3 % oscillation plus jitter, which the model's
// damping should flatten.
class MockAnalogProvider : public IAnalogProvider {
    Q_OBJECT
public:
    explicit MockAnalogProvider(const DashConfig *config, QObject *parent = nullptr);

    void start() override;
    void stop() override;

private slots:
    void onTick();

private:
    const DashConfig *m_config;
    // Both CONSTANT in DashConfig — parsed once, not on every 20 Hz tick.
    const AnalogScaling::Table m_pullupTable;
    const AnalogScaling::Table m_clusterTable;
    QTimer   m_timer;
    quint16  m_seq = 0;
    quint64  m_tick = 0;
    double   m_fixedLiters = -1.0;
    QString  m_fault;
};
