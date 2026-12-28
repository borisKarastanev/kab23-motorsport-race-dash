#include <QTest>
#include <QtEndian>

#include "src/race/dragycommands.h"
#include "src/race/ubxdecode.h"
#include "src/race/ubxframer.h"

namespace {

// The worked example from the RaceBox BLE Protocol rev 9, page 7: a full
// 0xFF/0x01 frame with header and checksum.
QByteArray raceBoxDocPacket()
{
    // One row per line of the doc's hex dump (16 bytes each), so it can be
    // checked against the doc by eye.
    return QByteArray::fromHex(
        "B562FF015000A0E70C07E607010A0833"
        "0837190000002AAD4D0E0301EA0BC693"
        "E10D3B376F19618C09000F0109009C03"
        "00002C0700002300000000000000D000"
        "000088A9DD002C010059FDFF7100CE03"
        "2FFF5600FCFF06DB");
}

template <typename T>
void putLE(QByteArray &b, int offset, T v)
{
    qToLittleEndian<T>(v, reinterpret_cast<uchar *>(b.data() + offset));
}

// A hand-built 92-byte UBX-NAV-PVT payload: 3D fix, 14 SVs, fixed position,
// and distinct values at offsets 48 (velN) and 60 (gSpeed), so a decoder
// reading speed from the RaceBox offset would be caught.
QByteArray navPvtPayload(bool invalidLlh = false)
{
    QByteArray p(Ubx::kNavPvtLen, '\0');
    putLE<quint16>(p, 4, 2026);
    p[6] = 12; p[7] = 18; p[8] = 9; p[9] = 30; p[10] = 15;
    p[11] = 0x07;                        // validDate | validTime | fullyResolved
    p[20] = 3;                           // 3D fix
    p[21] = 0x01;                        // gnssFixOK
    p[23] = 14;                          // numSV
    putLE<qint32>(p, 24, 232887238);     // lon 23.2887238
    putLE<qint32>(p, 28, 426719035);     // lat 42.6719035
    putLE<qint32>(p, 48, 99999);         // velN — must NOT be read as speed
    putLE<qint32>(p, 60, 27778);         // gSpeed ≈ 100 km/h
    putLE<quint16>(p, 78, invalidLlh ? 0x0001 : 0x0000);
    return p;
}

} // namespace

class TestUbx : public QObject {
    Q_OBJECT

private slots:
    void framerDecodesRaceBoxDocExample();
    void framerReassemblesFragmentedNotifies();
    void framerSplitsConcatenatedFramesAndSkipsGarbage();
    void framerRejectsBadChecksumAndResyncs();
    void framerKeepsSyncByteSplitAcrossNotifies();
    void encodeRoundTripsAndFindUnsynced();
    void findUnsyncedReassemblesSplitInterleavedReply();

    void navPvtReadsGroundSpeedAtOffset60();
    void navPvtInvalidLlhClearsFix();
    void decodersRejectWrongPayloadSize();

    void parseValGetReadsDocReplies();
    void dragyDocCommandsAreValidFrames();
};

void TestUbx::framerDecodesRaceBoxDocExample()
{
    UbxFramer framer;
    const auto frames = framer.feed(raceBoxDocPacket());
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames[0].cls, Ubx::kClsRaceBox);
    QCOMPARE(frames[0].id, Ubx::kIdRaceBoxData);

    GpsData d;
    QVERIFY(Ubx::decodeRaceBoxData(frames[0].payload, d));
    QCOMPARE(d.gnssYear, quint16(2022));
    QCOMPARE(d.gnssMonth, quint8(1));
    QCOMPARE(d.gnssDay, quint8(10));
    QCOMPARE(d.gnssValidFlags, quint8(0x37));
    QCOMPARE(d.fixStatus, quint8(3));
    QCOMPARE(d.fixFlags, quint8(0x01));
    QCOMPARE(d.numSvs, quint8(11));
    QVERIFY(qAbs(d.longitude - 23.2887238) < 1e-9);
    QVERIFY(qAbs(d.latitude  - 42.6719035) < 1e-9);
    QCOMPARE(d.speedMmS, 35);
    QCOMPARE(d.batteryPercent, 89);
    QCOMPARE(d.batteryCharging, false);
    QVERIFY(d.hasImu);
    QCOMPARE(d.gForceXMg, qint16(-3));
    QCOMPARE(d.gForceYMg, qint16(113));
    QCOMPARE(d.gForceZMg, qint16(974));
}

void TestUbx::framerReassemblesFragmentedNotifies()
{
    // 20-byte notifies: the default-MTU worst case.
    const QByteArray pkt = raceBoxDocPacket();
    UbxFramer framer;
    int total = 0;
    for (int i = 0; i < pkt.size(); i += 20) {
        const auto frames = framer.feed(pkt.mid(i, 20));
        if (i + 20 < pkt.size())
            QCOMPARE(frames.size(), 0);
        total += frames.size();
    }
    QCOMPARE(total, 1);
}

void TestUbx::framerSplitsConcatenatedFramesAndSkipsGarbage()
{
    const QByteArray nav = UbxFramer::encode(Ubx::kClsNav, Ubx::kIdNavPvt, navPvtPayload());
    QByteArray stream = QByteArray::fromHex("0011B5");   // junk, incl. a lone sync byte
    stream += raceBoxDocPacket();
    stream += QByteArray::fromHex("FFFF");
    stream += nav;
    stream += raceBoxDocPacket();

    UbxFramer framer;
    const auto frames = framer.feed(stream);
    QCOMPARE(frames.size(), 3);
    QCOMPARE(frames[0].cls, Ubx::kClsRaceBox);
    QCOMPARE(frames[1].cls, Ubx::kClsNav);
    QCOMPARE(frames[1].id, Ubx::kIdNavPvt);
    QCOMPARE(frames[2].cls, Ubx::kClsRaceBox);
}

void TestUbx::framerRejectsBadChecksumAndResyncs()
{
    QByteArray bad = raceBoxDocPacket();
    bad[40] = char(bad[40] ^ 0x01);       // corrupt one payload byte

    UbxFramer framer;
    auto frames = framer.feed(bad + raceBoxDocPacket());
    QCOMPARE(frames.size(), 1);           // only the good one
    GpsData d;
    QVERIFY(Ubx::decodeRaceBoxData(frames[0].payload, d));
    QCOMPARE(d.numSvs, quint8(11));

    // An impossible length field is a corrupt header, not a 60 KB frame to wait for.
    frames = framer.feed(QByteArray::fromHex("B562FF01FFFF") + raceBoxDocPacket());
    QCOMPARE(frames.size(), 1);
}

void TestUbx::framerKeepsSyncByteSplitAcrossNotifies()
{
    const QByteArray pkt = raceBoxDocPacket();
    UbxFramer framer;
    QCOMPARE(framer.feed(QByteArray::fromHex("AA") + pkt.left(1)).size(), 0); // "... B5"
    QCOMPARE(framer.feed(pkt.mid(1)).size(), 1);                              // "62 ..."
}

void TestUbx::encodeRoundTripsAndFindUnsynced()
{
    const QByteArray payload = QByteArray::fromHex("0102030405");
    const QByteArray frame = UbxFramer::encode(0x06, 0x8B, payload);
    QCOMPARE(frame.size(), 8 + payload.size());

    UbxFramer framer;
    const auto frames = framer.feed(frame);
    QCOMPARE(frames.size(), 1);
    QCOMPARE(frames[0].payload, payload);

    // The same frame without its B5 62, as the Dragy doc prints replies.
    UbxFramer::Frame f;
    QCOMPARE(UbxFramer::findUnsynced(frame.mid(2), 0x06, 0x8B, f), 0);
    QCOMPARE(f.cls, quint8(0x06));
    QCOMPARE(f.id, quint8(0x8B));
    QCOMPARE(f.payload, payload);

    QByteArray corrupt = frame.mid(2);
    corrupt[5] = char(corrupt[5] ^ 0x10);
    QCOMPARE(UbxFramer::findUnsynced(corrupt, 0x06, 0x8B, f), -1);              // bad checksum
    QCOMPARE(UbxFramer::findUnsynced(frame.mid(2, 8), 0x06, 0x8B, f), -1);      // incomplete
    QCOMPARE(UbxFramer::findUnsynced(frame.mid(2), 0x06, 0x8A, f), -1);         // other id
}

void TestUbx::findUnsyncedReassemblesSplitInterleavedReply()
{
    // The Dragy doc's Performance Mode reply exactly as printed (no B5 62),
    // sitting in the stream between NAV-PVT frames, and delivered in 20-byte
    // notifications at the default MTU. (The device's UART output keeps each
    // message contiguous; other traffic only lands between messages.) Nothing
    // is found until the reply's last byte is in; then it parses to the doc's
    // values.
    const QByteArray reply = QByteArray::fromHex(
        "068B2400010400000100A44000B0710B0300A44000B0710B"
        "0500A44000B0710B0A00A44000D8B8057681");
    const QByteArray nav = UbxFramer::encode(Ubx::kClsNav, Ubx::kIdNavPvt, navPvtPayload());
    const QByteArray stream = nav + reply + nav;
    const int replyEnd = nav.size() + reply.size();

    QByteArray seen;
    UbxFramer::Frame f;
    for (int i = 0; i < stream.size(); i += 20) {
        seen += stream.mid(i, 20);
        const bool complete = seen.size() >= replyEnd;
        QCOMPARE(UbxFramer::findUnsynced(seen, Ubx::kClsCfg, Ubx::kIdValGet, f), complete ? nav.size() : -1);
    }
    QCOMPARE(f.cls, Ubx::kClsCfg);
    QCOMPARE(f.id, Ubx::kIdValGet);
    QCOMPARE(Ubx::parseValGet(f.payload), DragyCmd::performanceModeValues());
}

void TestUbx::navPvtReadsGroundSpeedAtOffset60()
{
    GpsData d;
    QVERIFY(Ubx::decodeNavPvt(navPvtPayload(), d));
    QCOMPARE(d.speedMmS, 27778);
    QCOMPARE(d.fixStatus, quint8(3));
    QCOMPARE(d.fixFlags, quint8(0x01));
    QCOMPARE(d.numSvs, quint8(14));
    QCOMPARE(d.gnssYear, quint16(2026));
    QCOMPARE(d.gnssSecond, quint8(15));
    QCOMPARE(d.gnssValidFlags, quint8(0x07));
    QVERIFY(qAbs(d.longitude - 23.2887238) < 1e-9);
    QVERIFY(qAbs(d.latitude  - 42.6719035) < 1e-9);
    // Dragy: no IMU, no in-band battery.
    QVERIFY(!d.hasImu);
    QCOMPARE(d.batteryPercent, -1);
}

void TestUbx::navPvtInvalidLlhClearsFix()
{
    GpsData d;
    QVERIFY(Ubx::decodeNavPvt(navPvtPayload(/*invalidLlh=*/true), d));
    QCOMPARE(d.fixFlags & 0x01, 0);
}

void TestUbx::decodersRejectWrongPayloadSize()
{
    GpsData d;
    QVERIFY(!Ubx::decodeRaceBoxData(QByteArray(79, '\0'), d));
    QVERIFY(!Ubx::decodeNavPvt(QByteArray(91, '\0'), d));
}

void TestUbx::parseValGetReadsDocReplies()
{
    // §3.1.1: "already in Performance Mode" reply (sync bytes restored).
    UbxFramer framer;
    auto frames = framer.feed(QByteArray::fromHex(
        "B562068B2400010400000100A44000B0710B0300A44000B0710B"
        "0500A44000B0710B0A00A44000D8B8057681"));
    QCOMPARE(frames.size(), 1);
    const auto perf = Ubx::parseValGet(frames[0].payload);
    QCOMPARE(perf, DragyCmd::performanceModeValues());

    // §3.3.1: rate replies — 100 / 50 / 40 ms = 10 / 20 / 25 Hz.
    const struct { const char *hex; quint64 ms; } rates[] = {
        {"B562068B0A000100000001002130640052C7", 100},
        {"B562068B0A00010000000100213032002063", 50},
        {"B562068B0A0001000000010021302800164F", 40},
    };
    for (const auto &r : rates) {
        frames = framer.feed(QByteArray::fromHex(r.hex));
        QCOMPARE(frames.size(), 1);
        QCOMPARE(Ubx::parseValGet(frames[0].payload).value(DragyCmd::kKeyRateMeas), r.ms);
    }
}

void TestUbx::dragyDocCommandsAreValidFrames()
{
    // Every command is transcribed verbatim from the Dragy doc; a typo would
    // be silently ignored by the device, so check each one frames cleanly.
    const QList<QByteArray> cmds = {
        DragyCmd::detectPerformanceMode(), DragyCmd::activatePerformanceMode(),
        DragyCmd::fourGnss(), DragyCmd::readRate(),
        DragyCmd::setRate(10), DragyCmd::setRate(20), DragyCmd::setRate(25),
    };
    for (const QByteArray &cmd : cmds) {
        UbxFramer framer;
        const auto frames = framer.feed(cmd);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(UbxFramer::encode(frames[0].cls, frames[0].id, frames[0].payload), cmd);
    }
    QVERIFY(DragyCmd::setRate(15).isEmpty());
}

QTEST_GUILESS_MAIN(TestUbx)
#include "tst_ubx.moc"
