#include <QTest>

#include "src/analog/analogscaling.h"

using namespace AnalogScaling;

// Pure wire-protocol and scaling checks for the Arduino analog bridge — no Qt
// object or event loop needed (mirrors tst_canscaling).
class TestAnalogScaling : public QObject {
    Q_OBJECT

private slots:
    void lineRoundTrips();
    void parserRejectsBadInput_data();
    void parserRejectsBadInput();
    void parserAcceptsFirmwareCrLfAndLowercaseHex();

    void pullupOhmsRoundTrip_data();
    void pullupOhmsRoundTrip();
    void pullupFullScaleIsOpenCircuit();
    void implausibleVccFallsBackTo5V();

    void tableParsingAndInterpolation();
    void invalidTableIsEmpty();

    void fuelLevelsRoundTrip_data();
    void fuelLevelsRoundTrip();
};

void TestAnalogScaling::lineRoundTrips()
{
    Sample s;
    s.seq = 65535;
    s.vccMv = 4987;
    s.counts = { 0, 936, 7373, 10023, 16368, 42 };
    const auto parsed = parseLine(encodeLine(s) + "\n");
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->seq, s.seq);
    QCOMPARE(parsed->vccMv, s.vccMv);
    QVERIFY(parsed->counts == s.counts);
}

void TestAnalogScaling::parserRejectsBadInput_data()
{
    QTest::addColumn<QByteArray>("line");

    Sample s;
    s.counts = { 1, 2, 3, 4, 5, 6 };
    const QByteArray good = encodeLine(s);

    QByteArray flipped = good;
    flipped[good.indexOf(",1,") + 1] = '7'; // payload changed, checksum not
    QTest::newRow("bad checksum") << flipped;
    QTest::newRow("banner")       << QByteArray("#kab23-analog v1");
    QTest::newRow("empty")        << QByteArray("");
    QTest::newRow("truncated")    << good.left(good.size() - 6);
    QTest::newRow("no checksum")  << good.left(good.indexOf('*'));
    QTest::newRow("garbage")      << QByteArray("\xff\xfe" "A,,,*00");

    // Correct checksum but only five channels.
    const QByteArray body = "A,1,5000,1,2,3,4,5";
    QTest::newRow("too few channels")
        << body + '*' + QByteArray::number(checksum(body), 16).toUpper().rightJustified(2, '0');
    // Correct checksum, count above the 16 × 1023 maximum.
    const QByteArray big = "A,1,5000,1,2,3,4,5,99999";
    QTest::newRow("count out of range")
        << big + '*' + QByteArray::number(checksum(big), 16).toUpper().rightJustified(2, '0');
}

void TestAnalogScaling::parserRejectsBadInput()
{
    QFETCH(QByteArray, line);
    QVERIFY(!parseLine(line).has_value());
}

void TestAnalogScaling::parserAcceptsFirmwareCrLfAndLowercaseHex()
{
    // Serial.println() terminates with "\r\n"; accept either hex case.
    Sample s;
    s.counts = { 100, 200, 300, 400, 500, 600 };
    QByteArray line = encodeLine(s);
    const int star = line.indexOf('*');
    line = line.left(star + 1) + line.mid(star + 1).toLower() + "\r\n";
    QVERIFY(parseLine(line).has_value());
}

void TestAnalogScaling::pullupOhmsRoundTrip_data()
{
    QTest::addColumn<double>("ohms");
    QTest::addColumn<double>("pullup");
    QTest::newRow("E36 empty, 330")  << 20.0  << 330.0;
    QTest::newRow("E36 half, 330")   << 270.0 << 330.0;
    QTest::newRow("E36 full, 330")   << 520.0 << 330.0;
    QTest::newRow("E36 full, 470")   << 500.0 << 470.0;
    QTest::newRow("E36 empty, 200")  << 20.0  << 200.0;
}

void TestAnalogScaling::pullupOhmsRoundTrip()
{
    QFETCH(double, ohms);
    QFETCH(double, pullup);
    const int counts = ohmsToCountsPullup(ohms, pullup);
    // 14-bit effective resolution: well under 1 % across the sender range.
    QVERIFY2(std::abs(countsToOhmsPullup(counts, pullup) - ohms) < ohms * 0.01 + 0.2,
             qPrintable(QString::number(countsToOhmsPullup(counts, pullup))));
}

void TestAnalogScaling::pullupFullScaleIsOpenCircuit()
{
    // Sanity-check the guide's published divider voltages (5 V rail).
    QVERIFY(std::abs(countsToVolts(ohmsToCountsPullup(20, 470), 5000) - 0.20) < 0.01);
    QVERIFY(std::abs(countsToVolts(ohmsToCountsPullup(500, 470), 5000) - 2.58) < 0.01);
    QVERIFY(std::abs(countsToVolts(ohmsToCountsPullup(20, 200), 5000) - 0.45) < 0.01);
    QVERIFY(std::abs(countsToVolts(ohmsToCountsPullup(500, 200), 5000) - 3.57) < 0.01);

    QVERIFY(countsToOhmsPullup(kMaxCount, 330) > 100000.0);
    QVERIFY(!std::isfinite(countsToOhmsPullup(kFullScale, 330)));
}

void TestAnalogScaling::implausibleVccFallsBackTo5V()
{
    QCOMPARE(effectiveVccMv(4900), 4900);
    QCOMPARE(effectiveVccMv(0), kDefaultVccMv);
    QCOMPARE(effectiveVccMv(9000), kDefaultVccMv);
    QVERIFY(std::abs(countsToVolts(kFullScale / 2, 0) - 2.5) < 1e-9);
}

void TestAnalogScaling::tableParsingAndInterpolation()
{
    const Table t = parseTable("520:1, 20:0, 270:0.5"); // unsorted on purpose
    QCOMPARE(t.size(), 3);
    QCOMPARE(t.first().x(), 20.0);
    QCOMPARE(interpolate(t, 20), 0.0);
    QCOMPARE(interpolate(t, 145), 0.25);
    QCOMPARE(interpolate(t, 395), 0.75);
    QCOMPARE(interpolate(t, 5), 0.0);     // clamped, never negative
    QCOMPARE(interpolate(t, 9000), 1.0);  // clamped, never > 100 %
    QCOMPARE(inverseInterpolate(t, 0.25), 145.0);
    QCOMPARE(parseTable(formatTable(t)), t);
}

void TestAnalogScaling::invalidTableIsEmpty()
{
    QVERIFY(parseTable("").isEmpty());
    QVERIFY(parseTable("20:0").isEmpty());          // one point is not a curve
    QVERIFY(parseTable("abc, 1:x, :").isEmpty());
}

// The core simulation requirement: given fuel levels in a 62 L E36 tank,
// the voltage the Uno would see, once decoded back, gives the same liters.
void TestAnalogScaling::fuelLevelsRoundTrip_data()
{
    QTest::addColumn<bool>("cluster");
    QTest::addColumn<double>("liters");
    QTest::addColumn<double>("expectVolts"); // at a 5.000 V rail, -1 = don't care

    for (double l : { 0.0, 5.0, 15.5, 31.0, 46.5, 62.0 })
        QTest::addRow("pull-up %.1f L", l) << false << l << -1.0;

    // Factory cluster connected: the published reference voltages.
    QTest::addRow("cluster empty") << true << 0.0  << 0.20;
    QTest::addRow("cluster 1/4")   << true << 15.5 << 1.33;
    QTest::addRow("cluster 1/2")   << true << 31.0 << 2.20;
    QTest::addRow("cluster 3/4")   << true << 46.5 << 2.95;
    QTest::addRow("cluster full")  << true << 62.0 << 3.53;
}

void TestAnalogScaling::fuelLevelsRoundTrip()
{
    QFETCH(bool, cluster);
    QFETCH(double, liters);
    QFETCH(double, expectVolts);

    constexpr double capacity = 62.0;
    constexpr double pullup = kDefaultPullupOhms;
    constexpr int vcc = 4920; // a slightly low USB rail

    const Table table = parseTable(QString::fromLatin1(cluster ? kDefaultE36ClusterTable
                                                               : kDefaultE36PullupTable));
    const double x = inverseInterpolate(table, liters / capacity);
    const int counts = cluster ? voltsToCounts(x, vcc) : ohmsToCountsPullup(x, pullup);

    if (expectVolts >= 0)
        QVERIFY(std::abs(countsToVolts(counts, vcc) - expectVolts) < 0.005);

    const double raw = cluster ? countsToVolts(counts, vcc) : countsToOhmsPullup(counts, pullup);
    const double decoded = interpolate(table, raw) * capacity;
    QVERIFY2(std::abs(decoded - liters) < 0.3,
             qPrintable(QStringLiteral("%1 L decoded as %2 L").arg(liters).arg(decoded)));
}

QTEST_APPLESS_MAIN(TestAnalogScaling)
#include "tst_analogscaling.moc"
