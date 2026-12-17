#pragma once

#include "src/analog/analogscaling.h"
#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <array>

class DashConfig;

// Decodes Arduino analog bridge samples into engineering values.
//
// Two layers:
//   * Generic: six channels, each with its latest volts and a freshness flag,
//     exposed through invokables so future user-defined analog cards
//     (oil/water pressure, …) can bind to any channel without new C++
//     properties. Nothing in QML uses it yet — it is the seam for the second
//     sensor, deliberately kept per the "generic core" design.
//   * Fuel: the first sensor profile — the channel named by
//     dashConfig.fuelChannel, scaled through the E36 calibration table to a
//     fraction, damped against slosh, and reported in liters. When a second
//     sensor arrives, this block (table, mode, fault rules, damping, low
//     latch) is what becomes a per-channel profile struct.
//
// Lives on the main thread; providers connect with Qt::QueuedConnection. Like
// CanDataModel, notify signals are coalesced onto a 10 Hz timer.
//
// Time is injected (ingest()/tick() take a monotonic ms timestamp) so the
// damping and staleness logic is deterministic under test; the slots used in
// production feed them from an internal QElapsedTimer.
class AnalogModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool connected READ connected NOTIFY connectedChanged)

    Q_PROPERTY(double  fuelLiters  READ fuelLiters  NOTIFY fuelChanged)
    Q_PROPERTY(double  fuelPercent READ fuelPercent NOTIFY fuelChanged)
    Q_PROPERTY(bool    fuelValid   READ fuelValid   NOTIFY fuelChanged)
    // "" while valid, otherwise "NO SIGNAL" | "OPEN" | "SHORT".
    Q_PROPERTY(QString fuelFault   READ fuelFault   NOTIFY fuelChanged)
    Q_PROPERTY(bool    fuelLow     READ fuelLow     NOTIFY fuelChanged)
    // Undamped live readings of the fuel channel for the Settings readout
    // (on-car calibration). fuelOhms is -1 in factory-cluster mode. Separate
    // signal: they move every frame, the gauge's values don't need to.
    Q_PROPERTY(double  fuelVolts   READ fuelVolts   NOTIFY fuelRawChanged)
    Q_PROPERTY(double  fuelOhms    READ fuelOhms    NOTIFY fuelRawChanged)

public:
    explicit AnalogModel(const DashConfig *config, QObject *parent = nullptr);

    bool    connected()   const { return m_connected; }
    double  fuelLiters()  const { return m_fuelValid ? m_fuelFraction * capacity() : 0.0; }
    double  fuelPercent() const { return m_fuelValid ? m_fuelFraction * 100.0 : 0.0; }
    bool    fuelValid()   const { return m_fuelValid; }
    QString fuelFault()   const { return m_fuelFault; }
    // Never low while invalid, but the latch survives the invalid spell.
    bool    fuelLow()     const { return m_fuelValid && m_lowLatched; }
    double  fuelVolts()   const { return m_ch[m_fuelCh].volts; }
    double  fuelOhms()    const;

    // Generic channel access (index 0..5 = A0..A5).
    Q_INVOKABLE double channelVolts(int ch) const;
    Q_INVOKABLE bool   channelValid(int ch) const;

    // Test seams — production code reaches these via the slots below.
    void ingest(const AnalogScaling::Sample &s, qint64 nowMs);
    void tick(qint64 nowMs);
    void flushNotifications() { emitNotifications(); }

    static constexpr qint64 kStaleMs          = 1000; // no frame for this long → NO SIGNAL
    static constexpr qint64 kFaultDebounceMs  = 500;  // a fault must persist this long to latch, and good readings this long to clear it
    static constexpr double kLowHysteresisL   = 1.0;
    static constexpr double kShortOhms        = 5.0;
    static constexpr double kOpenFactor       = 1.5;  // > 1.5 × table max ohms → OPEN
    static constexpr double kClusterOpenMarginV = 0.8; // > table max + this → OPEN
    static constexpr double kClusterDeadV     = 0.05; // ~0 V → cluster unpowered / short

public slots:
    void onSample(const AnalogScaling::Sample &s);
    void onConnectedChanged(bool c);

signals:
    void connectedChanged();
    void fuelChanged();
    void fuelRawChanged();
    void channelsChanged();

private:
    struct Channel {
        int    counts = 0;
        double volts  = 0.0;
        qint64 lastMs = -1;
    };

    double capacity() const;
    void   resetFuelFilter() { m_lastFilterMs = -1; }
    QString classifyFault(double raw) const; // "" | "OPEN" | "SHORT" | "NO SIGNAL"
    void   setFuelValid(bool v, const QString &fault);
    void   updateLow();
    quint8 validMask() const; // bit i = channelValid(i)
    void   emitNotifications();

    const DashConfig *m_config;
    const int     m_fuelCh;   // DashConfig clamps it to 0..5 and it's CONSTANT
    QElapsedTimer m_clock;
    QTimer        m_notifyTimer;

    std::array<Channel, AnalogScaling::kChannels> m_ch{};
    bool   m_connected = false;
    qint64 m_nowMs = 0;

    // DashConfig guarantees both are valid (it falls back to the defaults).
    const AnalogScaling::Table m_pullupTable;
    const AnalogScaling::Table m_clusterTable;

    // Fuel state
    double  m_fuelFraction = 0.0;
    qint64  m_lastFilterMs = -1;   // -1 = filter unseeded
    bool    m_fuelValid = false;
    QString m_fuelFault;
    QString m_pendingFault;
    qint64  m_pendingFaultSinceMs = -1;
    // Recovery from a fault latched by the readings themselves (OPEN/SHORT,
    // cluster 0 V): good readings must last kFaultDebounceMs too, and the
    // filter is seeded from their mean, not from one possibly-bouncing frame.
    // Not used after NO SIGNAL from staleness/disconnect — the first frame of
    // a link that comes back is as trustworthy as any other.
    bool    m_readingFault = false;
    qint64  m_goodSinceMs  = -1;
    double  m_goodSum      = 0.0;
    int     m_goodCount    = 0;
    // Hysteresis state, kept across invalid periods so a brief dropout while
    // low doesn't reset it (8.5 L with an 8 L threshold must stay low after a
    // 1 s NO SIGNAL blip, not need to fall below 8 L again).
    bool    m_lowLatched = false;
    quint8  m_lastValidMask = 0;

    enum Dirty : quint8 { kDirtyConn = 1, kDirtyFuel = 2, kDirtyRaw = 4, kDirtyChannels = 8 };
    quint8 m_dirty = 0;
};
