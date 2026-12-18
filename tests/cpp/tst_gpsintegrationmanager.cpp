#include <QTest>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QCoreApplication>
#include <QFile>
#include <QPointer>
#include <QElapsedTimer>

#include "src/core/apppaths.h"
#include "src/device/dashconfig.h"
#include "src/race/gpsintegrationmanager.h"
#include "src/race/raceboxmodel.h"

namespace {

// Records its lifecycle; emits nothing on its own.
class FakeProvider : public IGpsProvider {
    Q_OBJECT
public:
    explicit FakeProvider(QString id) : id(std::move(id)) {}
    void start() override { ++starts; }
    void stop()  override { ++stops; }
    int  restartCooldownMs() const override { return cooldownMs; }

    QString id;
    int cooldownMs = 0;
    int starts = 0;
    int stops  = 0;
};

// Most tests start from a device that already runs the RaceBox; pass "" to
// keep a brand-new device's default (none).
struct Rig {
    explicit Rig(const QString &stored = QStringLiteral("racebox"))
    {
        if (!stored.isEmpty())
            config.setGpsIntegration(stored);
    }

    DashConfig   config;
    RaceBoxModel model;
    QStringList  created;              // ids, in creation order
    int          cooldownMs = 0;       // given to every provider created
    QPointer<FakeProvider> last;
    GpsIntegrationManager manager{&config, &model, [this](const QString &id) {
        created << id;
        auto p = std::make_unique<FakeProvider>(id);
        p->cooldownMs = cooldownMs;
        last = p.get();
        return std::unique_ptr<IGpsProvider>(std::move(p));
    }};
};

} // namespace

class TestGpsIntegrationManager : public QObject {
    Q_OBJECT

private slots:
    void init();

    void listsOneRowPerIntegration();
    void startRunsTheStoredIntegration();
    void enablingOneSwitchesTheOtherOff();
    void disablingTheActiveOneLeavesNone();
    void disablingAnInactiveOneIsANoOp();
    void switchingResetsTheModelLink();
    void providerSamplesReachTheModel();
    void statusTextFollowsTheActiveProviderOnly();
    void nextProviderWaitsOutTheCooldown();
    void switchingDuringCooldownKeepsTheOriginalClock();
};

void TestGpsIntegrationManager::init()
{
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName("bmw-e46-dash");
    QFile::remove(AppPaths::dataFile("dashboard.conf"));
}

void TestGpsIntegrationManager::listsOneRowPerIntegration()
{
    Rig rig;
    const QVariantList list = rig.manager.integrations();
    QCOMPARE(list.size(), 2);
    QCOMPARE(list[0].toMap().value("id").toString(),   QStringLiteral("racebox"));
    QCOMPARE(list[0].toMap().value("name").toString(), QStringLiteral("RACEBOX"));
    QCOMPARE(list[1].toMap().value("id").toString(),   QStringLiteral("dragy"));
    QCOMPARE(list[1].toMap().value("name").toString(), QStringLiteral("DRAGY"));
}

void TestGpsIntegrationManager::startRunsTheStoredIntegration()
{
    {
        Rig rig;                            // stored racebox
        rig.manager.start();
        QCOMPARE(rig.created, QStringList{"racebox"});
        QCOMPARE(rig.last->starts, 1);
        QCOMPARE(rig.manager.active(), QStringLiteral("racebox"));
        QCOMPARE(rig.manager.activeName(), QStringLiteral("RACEBOX"));
    }
    QFile::remove(AppPaths::dataFile("dashboard.conf"));
    {
        Rig rig{QString()};                 // brand-new device → both off
        rig.manager.start();
        QVERIFY(rig.created.isEmpty());
        QCOMPARE(rig.manager.active(), QString());
        QCOMPARE(rig.manager.activeName(), QString());
        QVERIFY(!rig.manager.provider());

        // The first toggle is what makes a choice persistent.
        rig.manager.setEnabled("dragy", true);
        QCOMPARE(rig.config.gpsIntegration(), QStringLiteral("dragy"));
    }
}

void TestGpsIntegrationManager::enablingOneSwitchesTheOtherOff()
{
    Rig rig;
    rig.manager.start();
    QPointer<FakeProvider> raceBox = rig.last;
    QSignalSpy activeSpy(&rig.manager, &GpsIntegrationManager::activeChanged);

    rig.manager.setEnabled("dragy", true);
    QVERIFY(raceBox.isNull());              // stopped and destroyed
    QCOMPARE(rig.created, (QStringList{"racebox", "dragy"}));
    QCOMPARE(rig.last->id, QStringLiteral("dragy"));
    QCOMPARE(rig.last->starts, 1);
    QCOMPARE(rig.manager.active(), QStringLiteral("dragy"));
    QCOMPARE(rig.config.gpsIntegration(), QStringLiteral("dragy"));
    QCOMPARE(activeSpy.count(), 1);

    // Re-enabling the running one does nothing.
    rig.manager.setEnabled("dragy", true);
    QCOMPARE(rig.created.size(), 2);
    QCOMPARE(activeSpy.count(), 1);
}

void TestGpsIntegrationManager::disablingTheActiveOneLeavesNone()
{
    Rig rig;
    rig.manager.start();
    rig.manager.setEnabled("racebox", false);
    QVERIFY(rig.last.isNull());
    QVERIFY(!rig.manager.provider());
    QCOMPARE(rig.manager.active(), QString());
    QCOMPARE(rig.config.gpsIntegration(), QStringLiteral("none"));
}

void TestGpsIntegrationManager::disablingAnInactiveOneIsANoOp()
{
    Rig rig;
    rig.manager.start();
    rig.manager.setEnabled("dragy", false);
    rig.manager.setEnabled("bogus", true);
    QCOMPARE(rig.created, QStringList{"racebox"});
    QVERIFY(!rig.last.isNull());
    QCOMPARE(rig.manager.active(), QStringLiteral("racebox"));
}

void TestGpsIntegrationManager::switchingResetsTheModelLink()
{
    Rig rig;
    rig.manager.start();
    emit rig.last->connectionStateChanged(true);
    QTRY_VERIFY(rig.model.connected());     // provider → model is queued

    rig.manager.setEnabled("dragy", true);
    // The old device's link state must not survive into the new integration.
    QTRY_VERIFY(!rig.model.connected());
}

void TestGpsIntegrationManager::providerSamplesReachTheModel()
{
    Rig rig;
    rig.manager.start();
    rig.manager.setEnabled("dragy", true);
    emit rig.last->connectionStateChanged(true);
    emit rig.last->batteryChanged(57, false);
    GpsData d{};
    d.fixStatus = 3;
    d.fixFlags  = 0x01;
    d.numSvs    = 9;
    d.hasImu    = false;
    emit rig.last->dataReady(d);

    QTRY_COMPARE(rig.model.satellites(), 9);
    QCOMPARE(rig.model.batteryKnown(), true);
    QCOMPARE(rig.model.batteryPercent(), 57);
    QCOMPARE(rig.model.hasImu(), false);
}

void TestGpsIntegrationManager::statusTextFollowsTheActiveProviderOnly()
{
    Rig rig;
    rig.manager.start();
    rig.manager.setEnabled("dragy", true);
    emit rig.last->statusTextChanged(QStringLiteral("CONFIGURING"));
    QCOMPARE(rig.manager.statusText(), QStringLiteral("CONFIGURING"));

    // Switching away clears it; the old provider can no longer set it.
    rig.manager.setEnabled("racebox", true);
    QCOMPARE(rig.manager.statusText(), QString());
}

void TestGpsIntegrationManager::nextProviderWaitsOutTheCooldown()
{
    Rig rig;
    rig.cooldownMs = 300;
    rig.manager.start();
    QCOMPARE(rig.last->starts, 1);          // nothing stopped before: no wait

    // Quick off/on of the same integration: the new link must not start
    // while the old one is still being torn down.
    rig.manager.setEnabled("racebox", false);
    rig.manager.setEnabled("racebox", true);
    QCOMPARE(rig.manager.active(), QStringLiteral("racebox"));
    QCOMPARE(rig.last->starts, 0);
    QTest::qWait(100);
    QCOMPARE(rig.last->starts, 0);
    QTRY_COMPARE_WITH_TIMEOUT(rig.last->starts, 1, 1000);
}

void TestGpsIntegrationManager::switchingDuringCooldownKeepsTheOriginalClock()
{
    // Correct: RaceBox starts ~1000 ms after the first stop. Wrong (clock
    // restarted by the never-started Dragy): ~1600 ms. Checked at ~1300 ms,
    // leaving 300 ms of slack either side for a loaded CI box.
    Rig rig;
    rig.cooldownMs = 1000;
    rig.manager.start();

    QElapsedTimer sinceFirstStop;
    rig.manager.setEnabled("dragy", true);  // racebox stopped → clock starts
    sinceFirstStop.start();
    QTest::qWait(600);
    rig.manager.setEnabled("racebox", true);
    QCOMPARE(rig.created, (QStringList{"racebox", "dragy", "racebox"}));
    QCOMPARE(rig.last->starts, 0);

    QTest::qWait(int(qMax<qint64>(0, 1300 - sinceFirstStop.elapsed())));
    QCOMPARE(rig.last->starts, 1);
}

QTEST_GUILESS_MAIN(TestGpsIntegrationManager)
#include "tst_gpsintegrationmanager.moc"
