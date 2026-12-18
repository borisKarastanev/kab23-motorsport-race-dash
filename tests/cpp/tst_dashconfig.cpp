#include <QTest>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QCoreApplication>
#include <QFile>
#include <QSettings>

#include "src/device/dashconfig.h"
#include "src/core/apppaths.h"

namespace {

QString configPath()
{
    return AppPaths::dataFile("dashboard.conf");
}

// Writes raw Gauges-group keys directly via QSettings, bypassing DashConfig,
// so a test can seed exactly the pre-load .conf state (legacy tokens,
// deliberately colliding positions, etc.) that DashConfig::load() must then
// reconcile.
void seedGaugesGroup(const QVariantMap &kv)
{
    QSettings s(configPath(), QSettings::IniFormat);
    s.beginGroup("Gauges");
    for (auto it = kv.constBegin(); it != kv.constEnd(); ++it)
        s.setValue(it.key(), it.value());
    s.endGroup();
}

}

class TestDashConfig : public QObject {
    Q_OBJECT

private slots:
    void init();

    void limiterRescaleMatchesWorkedExamples();
    void limiterRescaleIsIdempotentAndMonotonic();
    void limiterClampsToSaneBand();

    void legacyPositionsMigratePerEntityRow();
    void invalidPositionFallsBackToDefault();
    void collidingLoadedPositionsAreResolved();
    void centerPositionSurvivesReloadForTopRowEntity();

    void coolantThresholdOrderingEnforced();
    void invertedThresholdsAreCorrectedOnLoad();

    void setEntityPositionSwapsOccupant();
    void enablingEntityAvoidsCollision();

    void persistenceRoundTrips();
    void debouncedPersistFiresViaTimer();

    void fuelDefaultsHiddenWithE36Calibration();
    void fuelPositionSwapsAndAvoidsCollision();
    void fuelCapacityKeepsWarningBelowIt();
    void fuelSettingsRoundTrip();
    void fuelHandEditedTableIsParsedOrRejected();
    void fuelFileOnlyKeysSurviveRuntimeSaves();
    void fuelFileOnlyKeysAreAddedWhenMissing();

    void gpsIntegrationNewDeviceStartsWithNone();
    void gpsIntegrationExistingConfigKeepsRaceBox();
    void gpsIntegrationChangesPersistAndEmptyIsIgnored();
};

void TestDashConfig::init()
{
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName("bmw-e46-dash");
    QFile::remove(configPath());
}

void TestDashConfig::limiterRescaleMatchesWorkedExamples()
{
    DashConfig cfg;

    cfg.setLimiterRpm(7000);
    QCOMPARE(cfg.pair0Rpm(), 5971);
    QCOMPARE(cfg.pair1Rpm(), 6176);
    QCOMPARE(cfg.pair2Rpm(), 6382);
    QCOMPARE(cfg.pair3Rpm(), 6691);
    QCOMPARE(cfg.pair4Rpm(), 6794);
    QCOMPARE(cfg.allBlueRpm(), 6949);

    cfg.setLimiterRpm(7200); // above 7000
    QCOMPARE(cfg.pair0Rpm(), 6141);
    QCOMPARE(cfg.pair1Rpm(), 6353);
    QCOMPARE(cfg.pair2Rpm(), 6565);
    QCOMPARE(cfg.pair3Rpm(), 6882);
    QCOMPARE(cfg.pair4Rpm(), 6988);
    QCOMPARE(cfg.allBlueRpm(), 7147);

    cfg.setLimiterRpm(6300); // below 6500
    QCOMPARE(cfg.pair0Rpm(), 5374);
    QCOMPARE(cfg.pair1Rpm(), 5559);
    QCOMPARE(cfg.pair2Rpm(), 5744);
    QCOMPARE(cfg.pair3Rpm(), 6022);
    QCOMPARE(cfg.pair4Rpm(), 6115);
    QCOMPARE(cfg.allBlueRpm(), 6254);
}

void TestDashConfig::limiterRescaleIsIdempotentAndMonotonic()
{
    DashConfig cfg;
    cfg.setLimiterRpm(7000);
    const int p0 = cfg.pair0Rpm(), p4 = cfg.pair4Rpm(), blue = cfg.allBlueRpm();

    cfg.setLimiterRpm(7000); // same value again — must not drift
    QCOMPARE(cfg.pair0Rpm(), p0);
    QCOMPARE(cfg.pair4Rpm(), p4);
    QCOMPARE(cfg.allBlueRpm(), blue);

    // Ordering must stay monotonic across the whole clamped range.
    QVERIFY(cfg.pair0Rpm() < cfg.pair1Rpm());
    QVERIFY(cfg.pair1Rpm() < cfg.pair2Rpm());
    QVERIFY(cfg.pair2Rpm() < cfg.pair3Rpm());
    QVERIFY(cfg.pair3Rpm() < cfg.pair4Rpm());
    QVERIFY(cfg.pair4Rpm() < cfg.allBlueRpm());
    QVERIFY(cfg.allBlueRpm() < cfg.limiterRpm());
}

void TestDashConfig::limiterClampsToSaneBand()
{
    DashConfig cfg;
    cfg.setLimiterRpm(100);
    QCOMPARE(cfg.limiterRpm(), 5000);

    cfg.setLimiterRpm(50000);
    QCOMPARE(cfg.limiterRpm(), 12000);
}

void TestDashConfig::legacyPositionsMigratePerEntityRow()
{
    // Old 3-column scheme (left|center|right) with no row concept. Values
    // chosen so none collide, isolating the migration mapping itself from
    // the separate collision-resolution pass.
    seedGaugesGroup({
        { "RPM.Position",     "left" },
        { "Speed.Position",   "right" },
        { "Coolant.Position", "center" },
        { "OilTemp.Position", "center" },
    });

    DashConfig cfg;
    QCOMPARE(cfg.rpmPosition(),      QStringLiteral("top-left"));
    QCOMPARE(cfg.speedPosition(),    QStringLiteral("top-right"));
    QCOMPARE(cfg.coolantPosition(),  QStringLiteral("center"));    // center row + center column is the lone exception token
    QCOMPARE(cfg.oilTempPosition(),  QStringLiteral("top-center"));
    QCOMPARE(cfg.lapTimerPosition(), QStringLiteral("bottom-left")); // no legacy key existed — new default
}

void TestDashConfig::invalidPositionFallsBackToDefault()
{
    seedGaugesGroup({ { "RPM.Position", "nonsense-token" } });

    DashConfig cfg;
    QCOMPARE(cfg.rpmPosition(), QStringLiteral("top-left")); // compiled-in default
}

void TestDashConfig::collidingLoadedPositionsAreResolved()
{
    // RPM, Speed and OilTemp all deliberately claim top-left, and Gear
    // separately claims OilTemp's eventual cell. Priority order (rpm, speed,
    // coolant, oiltemp, gear, laptimer) means each entity either keeps its
    // cell or gets bumped to the next free one, purely based on what
    // earlier-priority entities have already claimed by the time its turn
    // comes — never on what a later entity's raw (still unresolved) config
    // wanted.
    seedGaugesGroup({
        { "RPM.Position",     "top-left" },
        { "Speed.Position",   "top-left" },
        { "Gear.Visible",     true },
        { "Gear.Position",    "top-right" },
        { "OilTemp.Position", "top-left" },
    });

    DashConfig cfg;
    QCOMPARE(cfg.rpmPosition(),     QStringLiteral("top-left"));   // 1st — keeps it
    QCOMPARE(cfg.speedPosition(),   QStringLiteral("top-center")); // 2nd — top-left taken, next free
    QCOMPARE(cfg.coolantPosition(), QStringLiteral("center-left")); // never collided — untouched default
    // 4th: top-left/top-center already claimed by rpm/speed, top-right is
    // still free at this point in the walk (gear hasn't been processed yet —
    // resolution never looks ahead at later entities' not-yet-resolved raw
    // state, only at cells already claimed by earlier-priority entities).
    QCOMPARE(cfg.oilTempPosition(), QStringLiteral("top-right"));
    // 5th: gear's own raw "top-right" is now taken (by oiltemp), so it moves
    // to the next free cell.
    QCOMPARE(cfg.gearPosition(),    QStringLiteral("center"));
    QCOMPARE(cfg.lapTimerPosition(), QStringLiteral("bottom-left"));
}

void TestDashConfig::centerPositionSurvivesReloadForTopRowEntity()
{
    // Regression: a top-row entity (RPM) deliberately placed on the exact
    // middle cell must persist as "center" across a restart. The bare token
    // "center" collides with the legacy column name, so an earlier version
    // re-migrated it to "top-center" on every reload. Schema-versioning the
    // config (persist() writes SchemaVersion=2) is what disambiguates it.
    {
        DashConfig cfg;                          // writes a v2 default config
        cfg.setEntityPosition("rpm", "center");
        QCOMPARE(cfg.rpmPosition(), QStringLiteral("center"));
    } // dtor flushes persist() with SchemaVersion=2

    DashConfig reloaded;
    QCOMPARE(reloaded.rpmPosition(), QStringLiteral("center")); // NOT "top-center"
}

void TestDashConfig::coolantThresholdOrderingEnforced()
{
    DashConfig cfg; // defaults: warning 95, danger 105

    cfg.setCoolantWarningTemp(200); // above danger — clamp to danger - 1
    QCOMPARE(cfg.coolantWarningTemp(), 104.0);

    cfg.setCoolantDangerTemp(50); // below warning — clamp to warning + 1
    QCOMPARE(cfg.coolantDangerTemp(), 105.0);

    QVERIFY(cfg.coolantWarningTemp() < cfg.coolantDangerTemp());
}

void TestDashConfig::invertedThresholdsAreCorrectedOnLoad()
{
    // A hand-edited (or partially upgraded) config can store warning >= danger.
    // The runtime setters keep warning < danger; load() must restore the same
    // invariant instead of trusting the file, clamping warning just below danger.
    {
        QSettings s(configPath(), QSettings::IniFormat);
        s.setValue("SchemaVersion", 2);
        s.beginGroup("Gauges");
        s.setValue("Coolant.WarningTemp", 110); // inverted: warning above danger
        s.setValue("Coolant.DangerTemp",  105);
        s.setValue("OilTemp.WarningTemp",  140);
        s.setValue("OilTemp.DangerTemp",   130);
        s.endGroup();
        s.sync();
    }

    DashConfig cfg;
    QVERIFY(cfg.coolantWarningTemp() < cfg.coolantDangerTemp());
    QCOMPARE(cfg.coolantWarningTemp(), 104.0); // clamped to danger - 1
    QVERIFY(cfg.oilWarningTemp() < cfg.oilDangerTemp());
    QCOMPARE(cfg.oilWarningTemp(), 129.0);
}

void TestDashConfig::setEntityPositionSwapsOccupant()
{
    DashConfig cfg; // defaults: rpm=top-left, coolant=center-left

    cfg.setEntityPosition("rpm", "center-left"); // coolant's cell
    QCOMPARE(cfg.rpmPosition(), QStringLiteral("center-left"));
    QCOMPARE(cfg.coolantPosition(), QStringLiteral("top-left")); // swapped into rpm's old cell
}

void TestDashConfig::enablingEntityAvoidsCollision()
{
    DashConfig cfg;
    QCOMPARE(cfg.gearVisible(), false); // starts disabled, stored at "center"

    cfg.setEntityPosition("rpm", "center"); // gear invisible, so this is a plain move, not a swap
    QCOMPARE(cfg.rpmPosition(), QStringLiteral("center"));

    cfg.setGearVisible(true); // now collides with rpm at "center" — must relocate, not block
    QCOMPARE(cfg.gearVisible(), true);
    QCOMPARE(cfg.gearPosition(), QStringLiteral("top-left")); // first free cell in scan order
    QCOMPARE(cfg.rpmPosition(), QStringLiteral("center"));    // rpm itself untouched
}

void TestDashConfig::persistenceRoundTrips()
{
    {
        DashConfig cfg;
        cfg.setLimiterRpm(7100);
        cfg.setCoolantWarningTemp(90);
        cfg.setRpmVisible(false);
        cfg.setEntityPosition("oiltemp", "bottom-right");
    } // destructor flushes the debounced write (no event loop running here)

    DashConfig reloaded;
    QCOMPARE(reloaded.limiterRpm(), 7100);
    QCOMPARE(reloaded.coolantWarningTemp(), 90.0);
    QCOMPARE(reloaded.rpmVisible(), false);
    QCOMPARE(reloaded.oilTempPosition(), QStringLiteral("bottom-right"));
    QCOMPARE(reloaded.pair0Rpm(), qRound(7100 * (5800.0 / 6800.0))); // pairs are always re-derived, never read back
}

void TestDashConfig::debouncedPersistFiresViaTimer()
{
    DashConfig cfg;
    cfg.setLimiterRpm(6900);

    // With an event loop running, the debounce timer (500 ms) fires and
    // writes dashboard.conf on its own — no destructor flush involved. The
    // model is deliberately still alive here so a pass proves the TIMER path.
    QTest::qWait(700);

    QSettings s(configPath(), QSettings::IniFormat);
    s.beginGroup("LedStrip");
    QCOMPARE(s.value("LimiterRpm").toInt(), 6900);
}

void TestDashConfig::fuelDefaultsHiddenWithE36Calibration()
{
    DashConfig cfg;
    // Existing installs have no analog bridge: the gauge must stay off.
    QCOMPARE(cfg.fuelVisible(), false);
    QCOMPARE(cfg.fuelPosition(), QStringLiteral("bottom-right"));
    QCOMPARE(cfg.fuelTankCapacityLiters(), 62.0);
    QCOMPARE(cfg.fuelLowWarningLiters(), 8.0);
    QCOMPARE(cfg.fuelClusterConnected(), false);
    QCOMPARE(cfg.fuelChannel(), 0);
    QCOMPARE(cfg.fuelPullupOhms(), 330.0);
    QCOMPARE(cfg.fuelTablePullup(), QStringLiteral("20:0, 520:1"));
    QCOMPARE(cfg.fuelTableCluster(), QStringLiteral("0.2:0, 1.33:0.25, 2.2:0.5, 2.95:0.75, 3.53:1"));
    QCOMPARE(cfg.entityAtPosition("bottom-right"), QString()); // hidden ⇒ not occupying
}

void TestDashConfig::fuelPositionSwapsAndAvoidsCollision()
{
    DashConfig cfg;
    cfg.setEntityPosition("oiltemp", "bottom-right");
    cfg.setFuelVisible(true);   // its default cell is now taken → moved to a free one
    QVERIFY(cfg.fuelPosition() != QStringLiteral("bottom-right"));
    QCOMPARE(cfg.entityAtPosition(cfg.fuelPosition()), QStringLiteral("fuel"));

    cfg.setEntityPosition("fuel", "top-left"); // RPM's cell → swap
    QCOMPARE(cfg.fuelPosition(), QStringLiteral("top-left"));
    QVERIFY(cfg.rpmPosition() != QStringLiteral("top-left"));
    QCOMPARE(cfg.entityAtPosition("top-left"), QStringLiteral("fuel"));
}

void TestDashConfig::fuelCapacityKeepsWarningBelowIt()
{
    DashConfig cfg;
    cfg.setFuelLowWarningLiters(100);
    QCOMPARE(cfg.fuelLowWarningLiters(), 61.0);   // capacity − 1
    cfg.setFuelLowWarningLiters(-5);
    QCOMPARE(cfg.fuelLowWarningLiters(), 0.0);

    cfg.setFuelLowWarningLiters(30);
    cfg.setFuelTankCapacityLiters(25);            // shrinking drags the warning down
    QCOMPARE(cfg.fuelTankCapacityLiters(), 25.0);
    QCOMPARE(cfg.fuelLowWarningLiters(), 24.0);

    cfg.setFuelTankCapacityLiters(5);
    QCOMPARE(cfg.fuelTankCapacityLiters(), 20.0); // clamped to the sane band
    cfg.setFuelTankCapacityLiters(500);
    QCOMPARE(cfg.fuelTankCapacityLiters(), 120.0);
}

void TestDashConfig::fuelSettingsRoundTrip()
{
    {
        DashConfig cfg;
        cfg.setFuelVisible(true);
        cfg.setEntityPosition("fuel", "center");
        cfg.setFuelTankCapacityLiters(65);
        cfg.setFuelLowWarningLiters(10);
        cfg.setFuelClusterConnected(true);
    }
    DashConfig reloaded;
    QCOMPARE(reloaded.fuelVisible(), true);
    QCOMPARE(reloaded.fuelPosition(), QStringLiteral("center"));
    QCOMPARE(reloaded.fuelTankCapacityLiters(), 65.0);
    QCOMPARE(reloaded.fuelLowWarningLiters(), 10.0);
    QCOMPARE(reloaded.fuelClusterConnected(), true);
    QCOMPARE(reloaded.fuelTablePullup(), QStringLiteral("20:0, 520:1"));
}

void TestDashConfig::fuelHandEditedTableIsParsedOrRejected()
{
    // Written unquoted, the way someone editing the file by hand would — an
    // INI value with commas reads back as a string list.
    QFile f(configPath());
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
    f.write("[Fuel]\nTablePullup = 22:0, 140:0.25, 260:0.5, 380:0.75, 505:1\nTableCluster = nonsense\n");
    f.close();

    DashConfig cfg;
    QCOMPARE(cfg.fuelTablePullup(), QStringLiteral("22:0, 140:0.25, 260:0.5, 380:0.75, 505:1"));
    QCOMPARE(cfg.fuelTableCluster(), QStringLiteral("0.2:0, 1.33:0.25, 2.2:0.5, 2.95:0.75, 3.53:1")); // invalid → default
}

void TestDashConfig::fuelFileOnlyKeysSurviveRuntimeSaves()
{
    // Calibration workflow: the dash is running (it loaded the default table)
    // while the table is edited in the file. A later settings change, and the
    // shutdown flush, must not write the stale startup value back over it.
    const QString edited = QStringLiteral("22:0, 140:0.25, 260:0.5, 380:0.75, 505:1");
    {
        DashConfig cfg;
        QCOMPARE(cfg.fuelTablePullup(), QStringLiteral("20:0, 520:1"));
        {
            QSettings s(configPath(), QSettings::IniFormat);
            s.setValue("Fuel/TablePullup", edited);
            s.setValue("Fuel/DampingSec", 4);
            s.setValue("LedStrip/LedCount", 12);       // other file-only keys
            s.setValue("RaceBox/DeviceName", "RaceBox Mini S");
            s.sync();
        }
        cfg.setFuelTankCapacityLiters(65); // runtime change → persist()
    } // dtor flushes the pending persist too

    DashConfig reloaded;
    QCOMPARE(reloaded.fuelTablePullup(), edited);
    QCOMPARE(reloaded.fuelDampingSec(), 4.0);
    QCOMPARE(reloaded.fuelTankCapacityLiters(), 65.0);
    QCOMPARE(reloaded.ledCount(), 12);
    QCOMPARE(reloaded.raceBoxDeviceName(), QStringLiteral("RaceBox Mini S"));
}

void TestDashConfig::fuelFileOnlyKeysAreAddedWhenMissing()
{
    // A config from before the fuel feature has no [Fuel] keys; the first
    // save fills them in so they're there to hand-edit.
    QFile f(configPath());
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
    f.write("SchemaVersion=2\n[Gauges]\nRPM.Visible=true\n");
    f.close();
    {
        DashConfig cfg;
        cfg.setFuelVisible(true);
    }
    QSettings s(configPath(), QSettings::IniFormat);
    QVERIFY(s.contains("Fuel/TablePullup"));
    QVERIFY(s.contains("Fuel/PullupOhms"));
    QVERIFY(s.contains("Fuel/DampingSec"));
}

void TestDashConfig::gpsIntegrationNewDeviceStartsWithNone()
{
    // Brand-new device: no dashboard.conf at all → both toggles off.
    {
        DashConfig cfg;
        QCOMPARE(cfg.gpsIntegration(), QStringLiteral("none"));
        QCOMPARE(cfg.dragyDeviceName(), QStringLiteral("DRGLT"));
        QCOMPARE(cfg.dragyRateHz(), 25);
    }
    // ...and it stays none across restarts until something is switched on.
    {
        DashConfig again;
        QCOMPARE(again.gpsIntegration(), QStringLiteral("none"));
    }
}

void TestDashConfig::gpsIntegrationExistingConfigKeepsRaceBox()
{
    // A car upgraded from before GPS integrations were switchable has a config
    // with no [Gps] key: it must keep running the RaceBox it always ran.
    QFile f(configPath());
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
    f.write("SchemaVersion=2\n[RaceBox]\nDeviceName=RaceBox Mini\n");
    f.close();
    {
        DashConfig legacy;
        QCOMPARE(legacy.gpsIntegration(), QStringLiteral("racebox"));
        legacy.setLimiterRpm(7000); // any save writes the fallback out explicitly
    }
    QSettings s(configPath(), QSettings::IniFormat);
    QCOMPARE(s.value("Gps/Integration").toString(), QStringLiteral("racebox"));
}

void TestDashConfig::gpsIntegrationChangesPersistAndEmptyIsIgnored()
{
    {
        DashConfig cfg;                           // new device → none
        QSignalSpy spy(&cfg, &DashConfig::gpsIntegrationChanged);
        cfg.setGpsIntegration(QString());         // empty: ignored (validity of
        QCOMPARE(cfg.gpsIntegration(),            // ids is the manager's call)
                 QStringLiteral("none"));
        QCOMPARE(spy.count(), 0);
        cfg.setGpsIntegration("dragy");
        QCOMPARE(spy.count(), 1);
    } // dtor flushes the pending persist
    {
        DashConfig reloaded;
        QCOMPARE(reloaded.gpsIntegration(), QStringLiteral("dragy"));
        reloaded.setGpsIntegration("none");       // both off again, by choice
    }
    {
        // "none" is written literally, so it reads back as none — not as a
        // missing key that would fall back to the RaceBox default.
        QSettings s(configPath(), QSettings::IniFormat);
        QCOMPARE(s.value("Gps/Integration").toString(), QStringLiteral("none"));
        QVERIFY(s.contains("Dragy/DeviceName"));
        QVERIFY(s.contains("Dragy/RateHz"));
    }
    DashConfig off;
    QCOMPARE(off.gpsIntegration(), QStringLiteral("none"));

    {
        QSettings s(configPath(), QSettings::IniFormat);
        s.setValue("Gps/Integration", "Dragy ");  // hand-edited: trimmed, case-folded
        s.sync();
    }
    DashConfig edited;
    QCOMPARE(edited.gpsIntegration(), QStringLiteral("dragy"));
}

QTEST_GUILESS_MAIN(TestDashConfig)
#include "tst_dashconfig.moc"
