#include "src/analog/mockanalogprovider.h"
#include "src/device/dashconfig.h"

#include <QRandomGenerator>
#include <cmath>

namespace {
constexpr int    kTickMs        = 50;    // 20 Hz, same as the firmware
constexpr double kDrainSeconds  = 300.0; // full → empty
constexpr double kSloshFraction = 0.03;  // ±3 % of a full tank
constexpr double kSloshPeriodS  = 2.5;
constexpr int    kMockVccMv     = 4920;  // a typical slightly-low USB rail
} // namespace

MockAnalogProvider::MockAnalogProvider(const DashConfig *config, QObject *parent)
    : IAnalogProvider(parent)
    , m_config(config)
    , m_fault(qEnvironmentVariable("MOCK_FUEL_FAULT").trimmed().toLower())
{
    bool ok = false;
    const double fixed = qEnvironmentVariable("MOCK_FUEL_LITERS").toDouble(&ok);
    if (ok && fixed >= 0.0)
        m_fixedLiters = fixed;

    m_timer.setInterval(kTickMs);
    connect(&m_timer, &QTimer::timeout, this, &MockAnalogProvider::onTick);
}

void MockAnalogProvider::start()
{
    m_tick = 0;
    m_timer.start();
    emit connectedChanged(true);
}

void MockAnalogProvider::stop()
{
    m_timer.stop();
    emit connectedChanged(false);
}

void MockAnalogProvider::onTick()
{
    ++m_tick;
    const double t = m_tick * kTickMs / 1000.0;
    const double capacity = m_config->fuelTankCapacityLiters();

    double liters;
    if (m_fixedLiters >= 0.0) {
        liters = m_fixedLiters;
    } else {
        const double cycle = std::fmod(t, kDrainSeconds) / kDrainSeconds;
        liters = capacity * (1.0 - cycle);
    }
    double fraction = qBound(0.0, liters / capacity, 1.0);
    fraction += kSloshFraction * std::sin(2.0 * M_PI * t / kSloshPeriodS)
              + (QRandomGenerator::global()->generateDouble() - 0.5) * 0.01;
    fraction = qBound(0.0, fraction, 1.0);

    AnalogScaling::Sample s;
    s.seq   = m_seq++;
    s.vccMv = kMockVccMv;

    int counts;
    if (m_config->fuelClusterConnected()) {
        const double volts = AnalogScaling::inverseInterpolate(
            AnalogScaling::parseTable(m_config->fuelTableCluster()), fraction);
        counts = AnalogScaling::voltsToCounts(volts, s.vccMv);
        if (m_fault == "open")  counts = AnalogScaling::kMaxCount;  // cluster supply through a clamp
        if (m_fault == "short") counts = 0;
    } else {
        const double ohms = AnalogScaling::inverseInterpolate(
            AnalogScaling::parseTable(m_config->fuelTablePullup()), fraction);
        counts = AnalogScaling::ohmsToCountsPullup(ohms, m_config->fuelPullupOhms());
        if (m_fault == "open")  counts = AnalogScaling::kMaxCount;
        if (m_fault == "short") counts = AnalogScaling::ohmsToCountsPullup(0.5, m_config->fuelPullupOhms());
    }

    const int ch = qBound(0, m_config->fuelChannel(), AnalogScaling::kChannels - 1);
    s.counts[ch] = counts;
    emit sampleReady(s);
}
