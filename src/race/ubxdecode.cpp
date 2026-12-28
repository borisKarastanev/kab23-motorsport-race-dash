#include "src/race/ubxdecode.h"
#include <QtEndian>

namespace {

// Time, fix and position share their offsets between the RaceBox packet and
// NAV-PVT (the RaceBox message is derived from it), so both decoders start here.
void decodePvtCommon(const uchar *p, GpsData &d)
{
    d.gnssYear       = qFromLittleEndian<quint16>(p + 4);
    d.gnssMonth      = p[6];
    d.gnssDay        = p[7];
    d.gnssHour       = p[8];
    d.gnssMinute     = p[9];
    d.gnssSecond     = p[10];
    d.gnssValidFlags = p[11];
    d.fixStatus      = p[20];
    d.fixFlags       = p[21];
    d.numSvs         = p[23];
    d.longitude      = qFromLittleEndian<qint32>(p + 24) * 1e-7;
    d.latitude       = qFromLittleEndian<qint32>(p + 28) * 1e-7;
}

} // namespace

bool Ubx::decodeRaceBoxData(const QByteArray &payload, GpsData &d)
{
    if (payload.size() != kRaceBoxDataLen)
        return false;
    const auto *p = reinterpret_cast<const uchar *>(payload.constData());
    d = GpsData{};
    decodePvtCommon(p, d);
    d.speedMmS  = qFromLittleEndian<qint32>(p + 48);
    // Mini / Mini S: lower 7 bits = %, MSB = charging. (A RaceBox Micro reports
    // input voltage × 10 here instead; the dash targets the Mini.)
    d.batteryPercent  = p[67] & 0x7F;
    d.batteryCharging = (p[67] & 0x80) != 0;
    d.hasImu    = true;
    d.gForceXMg = qFromLittleEndian<qint16>(p + 68);
    d.gForceYMg = qFromLittleEndian<qint16>(p + 70);
    d.gForceZMg = qFromLittleEndian<qint16>(p + 72);
    return true;
}

bool Ubx::decodeNavPvt(const QByteArray &payload, GpsData &d)
{
    if (payload.size() < kNavPvtLen)
        return false;
    const auto *p = reinterpret_cast<const uchar *>(payload.constData());
    d = GpsData{};
    decodePvtCommon(p, d);
    d.speedMmS = qFromLittleEndian<qint32>(p + 60); // gSpeed, mm/s
    // flags3 bit 0 = invalidLlh: position is not to be trusted even with a fix.
    if (qFromLittleEndian<quint16>(p + 78) & 0x0001)
        d.fixFlags &= ~0x01;
    d.hasImu    = false;
    d.gForceXMg = d.gForceYMg = d.gForceZMg = 0;
    d.batteryPercent = -1;
    return true;
}

QHash<quint32, quint64> Ubx::parseValGet(const QByteArray &payload)
{
    QHash<quint32, quint64> out;
    const auto *p = reinterpret_cast<const uchar *>(payload.constData());
    int i = 4; // version, layer, position(2)
    while (i + 4 <= payload.size()) {
        const quint32 key = qFromLittleEndian<quint32>(p + i);
        i += 4;
        int width = 0;
        switch ((key >> 28) & 0x7) {
        case 1: case 2: width = 1; break; // L (1 bit, stored as a byte), U1/X1
        case 3:         width = 2; break;
        case 4:         width = 4; break;
        case 5:         width = 8; break;
        default:        return out;        // unknown size: can't continue safely
        }
        if (i + width > payload.size())
            return out;
        quint64 v = 0;
        for (int b = 0; b < width; ++b)
            v |= quint64(p[i + b]) << (8 * b);
        out.insert(key, v);
        i += width;
    }
    return out;
}
