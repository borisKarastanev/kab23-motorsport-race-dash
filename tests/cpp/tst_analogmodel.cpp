#include <QTest>
#include <QSignalSpy>
#include <QCoreApplication>
#include <QFile>
#include <QSettings>
#include <QStandardPaths>

#include "src/analog/analogmodel.h"
#include "src/analog/analogscaling.h"
#include "src/core/apppaths.h"
#include "src/device/dashconfig.h"

using namespace AnalogScaling;

namespace {

QString configPath() { return AppPaths::dataFile("dashboard.conf"); }

// Seeds the [Fuel] group before DashConfig loads it.
void seedFuel(const QVariantMap &kv)
{
    QSettings s(configPath(), QSettings::IniFormat);
    s.beginGroup("Fuel");
    for (auto it = kv.constBegin(); it != kv.constEnd(); ++it)
        s.setValue(it.key(), it.value());
    s.endGroup();
    s.sync();
}

// The frame the bridge would send for `liters` in the current wiring mode.
Sample frameFor(const DashConfig &cfg, double liters)
{
    Sample s;
    const double fraction = liters / cfg.fuelTankCapacityLiters();
    if (cfg.fuelClusterConnected()) {
        const double v = inverseInterpolate(parseTable(cfg.fuelTableCluster()), fraction);
        s.counts[cfg.fuelChannel()] = voltsToCounts(v, s.vccMv);
    } else {
        const double ohms = inverseInterpolate(parseTable(cfg.fuelTablePullup()), fraction);
        s.counts[cfg.fuelChannel()] = ohmsToCountsPullup(ohms, cfg.fuelPullupOhms());
    }
    return s;
}

Sample rawFrame(int counts)
{
    Sample s;
    s.counts[0] = counts;
    return s;
}

// Feeds `liters` at 20 Hz from fromMs (inclusive) to toMs (exclusive).
void feed(AnalogModel &m, const DashConfig &cfg, double liters, qint64 fromMs, qint64 toMs)
{
    for (qint64 t = fromMs; t < toMs; t += 50)
        m.ingest(frameFor(cfg, liters), t);
}

} // namespace

class TestAnalogModel : public QObject {
    Q_OBJECT

private slots:
    void init();

    void firstSampleSeedsWithoutRamp();
    void dampingFollowsTimeConstant();
    void staleSignalInvalidatesAndReseeds();
    void openAndShortAreDebounced();
    void intermittentConnectorKeepsShowingFault();
    void recoveryAfterLinkLossIsImmediate();
    void disconnectInvalidates();
    void lowFuelHasHysteresis();
    void lowFuelLatchSurvivesDropout();
    void staleChannelNotifiesBindings();
    void clusterModeReadsVolts();
    void capacityChangeRescalesLiters();
};

void TestAnalogModel::init()
{
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName("bmw-e46-dash");
    QFile::remove(configPath());
}

void TestAnalogModel::firstSampleSeedsWithoutRamp()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelFault(), QStringLiteral("NO SIGNAL"));

    m.ingest(frameFor(cfg, 31.0), 0);
    QVERIFY(m.fuelValid());
    QCOMPARE(m.fuelFault(), QString());
    QVERIFY(std::abs(m.fuelLiters() - 31.0) < 0.3);
    QVERIFY(std::abs(m.fuelPercent() - 50.0) < 0.5);
    QVERIFY(std::abs(m.fuelOhms() - 270.0) < 2.0);
    QCOMPARE(m.fuelLow(), false); // no boot-time flash of the low warning
}

void TestAnalogModel::dampingFollowsTimeConstant()
{
    DashConfig cfg; // DampingSec defaults to 10 s
    QCOMPARE(cfg.fuelDampingSec(), 10.0);
    AnalogModel m(&cfg);

    m.ingest(frameFor(cfg, 62.0), 0);
    feed(m, cfg, 31.0, 50, 10050); // exactly one τ of samples
    // First-order step response: 1 − e⁻¹ ≈ 63.2 % of the 31 L step after τ.
    const double expected = 62.0 - 31.0 * (1.0 - std::exp(-1.0));
    QVERIFY2(std::abs(m.fuelLiters() - expected) < 0.5,
             qPrintable(QString::number(m.fuelLiters())));

    feed(m, cfg, 31.0, 10050, 60050); // ≥ 5 τ → settled
    QVERIFY(std::abs(m.fuelLiters() - 31.0) < 0.3);
}

void TestAnalogModel::staleSignalInvalidatesAndReseeds()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    m.ingest(frameFor(cfg, 40.0), 0);
    m.tick(AnalogModel::kStaleMs);      // exactly at the limit: still fresh
    QVERIFY(m.fuelValid());
    m.tick(AnalogModel::kStaleMs + 1);
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelFault(), QStringLiteral("NO SIGNAL"));
    QCOMPARE(m.fuelLiters(), 0.0);

    // Signal returns at a different level: shown at once, not damped from 40.
    m.ingest(frameFor(cfg, 10.0), 5000);
    QVERIFY(m.fuelValid());
    QVERIFY(std::abs(m.fuelLiters() - 10.0) < 0.3);
}

void TestAnalogModel::openAndShortAreDebounced()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    m.ingest(frameFor(cfg, 31.0), 0);

    // Open circuit: a full-scale reading. One bounce must not blank the gauge.
    for (qint64 t = 50; t < 50 + AnalogModel::kFaultDebounceMs; t += 50)
        m.ingest(rawFrame(kMaxCount), t);
    QVERIFY(m.fuelValid());
    QVERIFY(std::abs(m.fuelLiters() - 31.0) < 0.3); // the bad frames were not averaged in
    m.ingest(rawFrame(kMaxCount), 50 + AnalogModel::kFaultDebounceMs);
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelFault(), QStringLiteral("OPEN"));

    // Shorted to ground.
    for (qint64 t = 1000; t <= 1000 + AnalogModel::kFaultDebounceMs; t += 50)
        m.ingest(rawFrame(0), t);
    QCOMPARE(m.fuelFault(), QStringLiteral("SHORT"));

    // Healthy again: the fault holds until good readings have lasted the
    // debounce time too, then the gauge is reseeded from them.
    for (qint64 t = 2000; t < 2000 + AnalogModel::kFaultDebounceMs; t += 50)
        m.ingest(frameFor(cfg, 20.0), t);
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelFault(), QStringLiteral("SHORT"));
    m.ingest(frameFor(cfg, 20.0), 2000 + AnalogModel::kFaultDebounceMs);
    QVERIFY(m.fuelValid());
    QCOMPARE(m.fuelFault(), QString());
    QVERIFY(std::abs(m.fuelLiters() - 20.0) < 0.3);
}

void TestAnalogModel::intermittentConnectorKeepsShowingFault()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    m.ingest(frameFor(cfg, 31.0), 0);
    for (qint64 t = 50; t <= 50 + AnalogModel::kFaultDebounceMs; t += 50)
        m.ingest(rawFrame(kMaxCount), t);
    QCOMPARE(m.fuelFault(), QStringLiteral("OPEN"));

    // A loose connector: a good frame now and then between open ones. Each
    // bad frame restarts the recovery window, so OPEN stays on screen.
    qint64 t = 1000;
    for (int i = 0; i < 20; ++i, t += 200) {
        m.ingest(frameFor(cfg, 50.0), t);
        QCOMPARE(m.fuelValid(), false);
        m.ingest(rawFrame(kMaxCount), t + 100);
        QCOMPARE(m.fuelFault(), QStringLiteral("OPEN"));
    }

    // Seeded from the mean of the recovery window, not its first frame.
    m.ingest(frameFor(cfg, 10.0), t);
    for (qint64 u = t + 50; u <= t + AnalogModel::kFaultDebounceMs; u += 50)
        m.ingest(frameFor(cfg, 20.0), u);
    QVERIFY(m.fuelValid());
    QVERIFY2(m.fuelLiters() > 18.0 && m.fuelLiters() < 20.0,
             qPrintable(QString::number(m.fuelLiters())));
}

void TestAnalogModel::recoveryAfterLinkLossIsImmediate()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    m.ingest(frameFor(cfg, 31.0), 0);
    for (qint64 t = 50; t <= 50 + AnalogModel::kFaultDebounceMs; t += 50)
        m.ingest(rawFrame(kMaxCount), t);
    QCOMPARE(m.fuelFault(), QStringLiteral("OPEN"));

    m.tick(5000); // link lost while open → NO SIGNAL
    QCOMPARE(m.fuelFault(), QStringLiteral("NO SIGNAL"));
    m.ingest(frameFor(cfg, 25.0), 6000); // first frame of the returning link
    QVERIFY(m.fuelValid());
    QVERIFY(std::abs(m.fuelLiters() - 25.0) < 0.3);
}

void TestAnalogModel::disconnectInvalidates()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    m.onConnectedChanged(true);
    m.ingest(frameFor(cfg, 31.0), 0);
    QVERIFY(m.connected());
    QVERIFY(m.channelValid(0));
    m.onConnectedChanged(false);
    QCOMPARE(m.connected(), false);
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelFault(), QStringLiteral("NO SIGNAL"));
    QCOMPARE(m.channelValid(0), false);
}

void TestAnalogModel::lowFuelHasHysteresis()
{
    seedFuel({ { "DampingSec", 0 }, { "LowWarningLiters", 8 } }); // undamped: readings apply at once
    DashConfig cfg;
    AnalogModel m(&cfg);

    m.ingest(frameFor(cfg, 7.5), 0);
    QVERIFY(m.fuelLow());
    m.ingest(frameFor(cfg, 8.5), 50);   // above 8 but inside the 1 L band
    QVERIFY(m.fuelLow());
    m.ingest(frameFor(cfg, 9.2), 100);  // ≥ threshold + 1 L → clears
    QCOMPARE(m.fuelLow(), false);
    m.ingest(frameFor(cfg, 8.5), 150);  // re-entering the band from above doesn't re-arm
    QCOMPARE(m.fuelLow(), false);
    m.ingest(frameFor(cfg, 7.9), 200);
    QVERIFY(m.fuelLow());

    // Raising the threshold re-evaluates immediately.
    m.ingest(frameFor(cfg, 12.0), 250);
    QCOMPARE(m.fuelLow(), false);
    cfg.setFuelLowWarningLiters(15);
    QVERIFY(m.fuelLow());

    // An invalid reading is never "low".
    m.tick(10000);
    QCOMPARE(m.fuelLow(), false);
}

void TestAnalogModel::lowFuelLatchSurvivesDropout()
{
    seedFuel({ { "DampingSec", 0 }, { "LowWarningLiters", 8 } });
    DashConfig cfg;
    AnalogModel m(&cfg);

    m.ingest(frameFor(cfg, 7.5), 0);
    m.ingest(frameFor(cfg, 8.5), 50);   // inside the band — still low
    QVERIFY(m.fuelLow());

    m.tick(5000);                        // 1 s+ without frames → NO SIGNAL
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelLow(), false);        // never shown low while invalid…

    m.ingest(frameFor(cfg, 8.5), 6000);  // …but the latch survived: back to low
    QVERIFY(m.fuelValid());
    QVERIFY(m.fuelLow());

    m.ingest(frameFor(cfg, 9.2), 6050);  // still clears at threshold + 1 L
    QCOMPARE(m.fuelLow(), false);
}

void TestAnalogModel::staleChannelNotifiesBindings()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    QSignalSpy spy(&m, &AnalogModel::channelsChanged);

    m.onConnectedChanged(true);
    m.ingest(frameFor(cfg, 31.0), 0);
    m.flushNotifications();
    QVERIFY(m.channelValid(0));
    spy.clear();

    m.tick(500);                         // still fresh — nothing to report
    m.flushNotifications();
    QCOMPARE(spy.count(), 0);

    m.tick(AnalogModel::kStaleMs + 1);   // stale with no new frame
    m.flushNotifications();
    QCOMPARE(m.channelValid(0), false);
    QCOMPARE(spy.count(), 1);
}

void TestAnalogModel::clusterModeReadsVolts()
{
    DashConfig cfg;
    cfg.setFuelClusterConnected(true);
    AnalogModel m(&cfg);

    Sample s;
    s.counts[0] = voltsToCounts(2.20, s.vccMv); // published "1/2 tank" reading
    m.ingest(s, 0);
    QVERIFY(m.fuelValid());
    QVERIFY(std::abs(m.fuelLiters() - 31.0) < 0.3);
    QCOMPARE(m.fuelOhms(), -1.0);
    QVERIFY(std::abs(m.fuelVolts() - 2.20) < 0.01);

    // Cluster unpowered (ignition off) reads ~0 V → NO SIGNAL, not "empty".
    for (qint64 t = 50; t <= 50 + AnalogModel::kFaultDebounceMs; t += 50)
        m.ingest(rawFrame(0), t);
    QCOMPARE(m.fuelValid(), false);
    QCOMPARE(m.fuelFault(), QStringLiteral("NO SIGNAL"));
}

void TestAnalogModel::capacityChangeRescalesLiters()
{
    DashConfig cfg;
    AnalogModel m(&cfg);
    m.ingest(frameFor(cfg, 31.0), 0); // half of 62 L
    cfg.setFuelTankCapacityLiters(70);
    QVERIFY(std::abs(m.fuelLiters() - 35.0) < 0.3);
}

QTEST_GUILESS_MAIN(TestAnalogModel)
#include "tst_analogmodel.moc"
