#include "src/analog/analogmodel.h"
#include "src/device/dashconfig.h"
#include "src/core/logging.h"

#include <cmath>

AnalogModel::AnalogModel(const DashConfig *config, QObject *parent)
    : QObject(parent)
    , m_config(config)
{
    reloadTables();
    m_clock.start();

    m_notifyTimer.setInterval(100); // 10 Hz — same UI budget as CanDataModel
    connect(&m_notifyTimer, &QTimer::timeout, this, [this] {
        tick(m_clock.elapsed());
        emitNotifications();
    });
    m_notifyTimer.start();

    connect(config, &DashConfig::fuelTankCapacityLitersChanged, this, [this] {
        m_dirty |= kDirtyFuel;
        updateLow();
    });
    connect(config, &DashConfig::fuelLowWarningLitersChanged, this, [this] { updateLow(); });
    // Switching between pull-up and cluster wiring changes what the raw
    // reading means — restart the filter instead of blending old and new.
    connect(config, &DashConfig::fuelClusterConnectedChanged, this, [this] {
        resetFuelFilter();
        m_pendingFault.clear();
        m_dirty |= kDirtyFuel;
    });
}

double AnalogModel::capacity() const { return m_config->fuelTankCapacityLiters(); }

void AnalogModel::reloadTables()
{
    m_pullupTable  = AnalogScaling::parseTable(m_config->fuelTablePullup());
    m_clusterTable = AnalogScaling::parseTable(m_config->fuelTableCluster());
    if (m_pullupTable.isEmpty())
        m_pullupTable = AnalogScaling::parseTable(QString::fromLatin1(AnalogScaling::kDefaultE36PullupTable));
    if (m_clusterTable.isEmpty())
        m_clusterTable = AnalogScaling::parseTable(QString::fromLatin1(AnalogScaling::kDefaultE36ClusterTable));
}

void AnalogModel::resetFuelFilter()
{
    m_filterSeeded = false;
    m_lastFilterMs = -1;
}

double AnalogModel::fuelVolts() const
{
    return channelVolts(m_config->fuelChannel());
}

double AnalogModel::fuelOhms() const
{
    if (m_config->fuelClusterConnected())
        return -1.0;
    const int ch = m_config->fuelChannel();
    if (ch < 0 || ch >= AnalogScaling::kChannels || m_ch[ch].lastMs < 0)
        return -1.0;
    const double ohms = AnalogScaling::countsToOhmsPullup(m_ch[ch].counts, m_config->fuelPullupOhms());
    return std::isfinite(ohms) ? ohms : -1.0;
}

double AnalogModel::channelVolts(int ch) const
{
    if (ch < 0 || ch >= AnalogScaling::kChannels)
        return 0.0;
    return m_ch[ch].volts;
}

quint8 AnalogModel::validMask() const
{
    quint8 mask = 0;
    for (int i = 0; i < AnalogScaling::kChannels; ++i)
        if (channelValid(i))
            mask |= quint8(1u << i);
    return mask;
}

bool AnalogModel::channelValid(int ch) const
{
    if (ch < 0 || ch >= AnalogScaling::kChannels || m_ch[ch].lastMs < 0)
        return false;
    return m_connected && (m_nowMs - m_ch[ch].lastMs) <= kStaleMs;
}

QString AnalogModel::classifyFault(double raw) const
{
    if (m_config->fuelClusterConnected()) {
        if (raw > m_clusterTable.last().x() + kClusterOpenMarginV)
            return QStringLiteral("OPEN");
        if (raw < kClusterDeadV)
            return QStringLiteral("NO SIGNAL"); // cluster unpowered, or wire shorted
        return QString();
    }
    if (!std::isfinite(raw) || raw > kOpenFactor * m_pullupTable.last().x())
        return QStringLiteral("OPEN");
    if (raw < kShortOhms)
        return QStringLiteral("SHORT");
    return QString();
}

void AnalogModel::ingest(const AnalogScaling::Sample &s, qint64 nowMs)
{
    m_nowMs = nowMs;
    m_lastVccMv = s.vccMv;
    for (int i = 0; i < AnalogScaling::kChannels; ++i) {
        m_ch[i].counts = s.counts[i];
        m_ch[i].volts  = AnalogScaling::countsToVolts(s.counts[i], s.vccMv);
        m_ch[i].lastMs = nowMs;
    }
    m_dirty |= kDirtyChannels;
    m_lastValidMask = validMask();

    const int ch = m_config->fuelChannel();
    if (ch < 0 || ch >= AnalogScaling::kChannels)
        return;

    const bool cluster = m_config->fuelClusterConnected();
    const double raw = cluster
        ? m_ch[ch].volts
        : AnalogScaling::countsToOhmsPullup(m_ch[ch].counts, m_config->fuelPullupOhms());
    m_dirty |= kDirtyFuel; // live volts/ohms readout moves every frame

    const QString fault = classifyFault(raw);
    if (!fault.isEmpty()) {
        // A single bad frame (connector bounce, ignition noise) must not blank
        // the gauge — the fault has to persist before it latches.
        if (m_pendingFault != fault) {
            m_pendingFault = fault;
            m_pendingFaultSinceMs = nowMs;
        }
        if (nowMs - m_pendingFaultSinceMs >= kFaultDebounceMs && m_fuelFault != fault) {
            qCWarning(lcAnalog) << "Fuel sender fault:" << fault << "raw" << raw;
            setFuelValid(false, fault);
        }
        return;
    }
    m_pendingFault.clear();

    const double target = AnalogScaling::interpolate(cluster ? m_clusterTable : m_pullupTable, raw);
    if (!m_fuelValid || !m_filterSeeded) {
        // Seed straight from the first good reading: ramping up from 0 L at
        // every boot would flash the low-fuel warning for ~τ seconds.
        m_fuelFraction = target;
        m_filterSeeded = true;
    } else {
        const double dt  = static_cast<double>(nowMs - m_lastFilterMs);
        const double tau = m_config->fuelDampingSec() * 1000.0;
        double alpha = 1.0;                     // no damping configured
        if (tau > 0.0)
            alpha = dt > 0.0 ? 1.0 - std::exp(-dt / tau) : 0.0;
        m_fuelFraction += alpha * (target - m_fuelFraction);
    }
    m_lastFilterMs = nowMs;
    if (!m_fuelValid)
        setFuelValid(true, QString());
    updateLow();
}

void AnalogModel::tick(qint64 nowMs)
{
    m_nowMs = nowMs;
    // channelValid() depends on the clock, so a channel going stale changes it
    // with no new frame arriving — tell QML bindings that read it.
    const quint8 mask = validMask();
    if (mask != m_lastValidMask) {
        m_lastValidMask = mask;
        m_dirty |= kDirtyChannels;
    }

    const int ch = m_config->fuelChannel();
    const bool stale = ch < 0 || ch >= AnalogScaling::kChannels || m_ch[ch].lastMs < 0
                       || (nowMs - m_ch[ch].lastMs) > kStaleMs;
    if (stale && (m_fuelValid || m_fuelFault != QLatin1String("NO SIGNAL")))
        setFuelValid(false, QStringLiteral("NO SIGNAL"));
}

void AnalogModel::onSample(const AnalogScaling::Sample &s)
{
    ingest(s, m_clock.elapsed());
}

void AnalogModel::onConnectedChanged(bool c)
{
    if (c == m_connected)
        return;
    m_connected = c;
    m_dirty |= kDirtyConn | kDirtyChannels;
    m_lastValidMask = validMask();
    if (!c)
        setFuelValid(false, QStringLiteral("NO SIGNAL"));
}

void AnalogModel::setFuelValid(bool v, const QString &fault)
{
    if (v == m_fuelValid && fault == m_fuelFault)
        return;
    m_fuelValid = v;
    m_fuelFault = fault;
    if (!v)
        resetFuelFilter();
    m_dirty |= kDirtyFuel;
    updateLow();
}

void AnalogModel::updateLow()
{
    if (m_fuelValid) {
        const double liters = m_fuelFraction * capacity();
        const double thr = m_config->fuelLowWarningLiters();
        // Hysteresis: once low, the level must climb kLowHysteresisL above the
        // threshold to clear, so slosh around the line can't flicker the alarm.
        // Evaluated from the latched state, which an invalid spell leaves alone.
        m_lowLatched = m_lowLatched ? liters < thr + kLowHysteresisL : liters < thr;
    }
    // An invalid reading is never shown as low, but keeps the latch.
    const bool low = m_fuelValid && m_lowLatched;
    if (low != m_fuelLow) {
        m_fuelLow = low;
        m_dirty |= kDirtyLow;
    }
}

void AnalogModel::emitNotifications()
{
    const quint8 d = m_dirty;
    m_dirty = 0;
    if (d & kDirtyConn)     emit connectedChanged();
    if (d & kDirtyFuel)     emit fuelChanged();
    if (d & kDirtyLow)      emit fuelLowChanged();
    if (d & kDirtyChannels) emit channelsChanged();
}
