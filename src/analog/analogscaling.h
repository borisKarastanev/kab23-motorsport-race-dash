#pragma once

#include <QByteArray>
#include <QList>
#include <QMetaType>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>

// Wire protocol + pure scaling for the Arduino analog bridge
// (firmware/analog-bridge/analog-bridge.ino). Header-only and Qt-object-free so
// the decoder (AnalogModel), the mock provider and the tests all share one
// definition — the same role src/core/canscaling.h plays for PT-CAN.
//
// The bridge sends nothing until the host asks with '?', and stops 2 s after the
// last request (the provider repeats it). Line format (ASCII, 115200 8N1, 20 Hz,
// '\n' terminated):
//
//     A,<seq>,<vcc_mV>,<c0>,<c1>,<c2>,<c3>,<c4>,<c5>*<XX>
//
//   seq     u16 rolling frame counter (wraps), lets the model spot drops
//   vcc_mV  the Uno's own 5 V rail measured against its 1.1 V bandgap — only
//           needed for absolute-volt channels; pull-up channels are ratiometric
//   cN      channel AN as the SUM of kOversample 10-bit conversions (0..16368)
//   XX      two hex digits: XOR of every byte between 'A' and '*' inclusive of
//           'A', exclusive of '*' (NMEA style)
//
// Lines starting with '#' are informational (the boot banner is
// "#kab23-analog v1") and are ignored by the parser.
namespace AnalogScaling {

constexpr int kChannels   = 6;
constexpr int kOversample = 16;
// Full-scale divisor for the summed counts. The AVR ADC maps Vin = Vref to
// 1024 (it reports at most 1023), so the ratio Vin/Vref = count / 1024.
constexpr int kFullScale  = 1024 * kOversample;   // 16384
constexpr int kMaxCount   = 1023 * kOversample;   // 16368

constexpr int kDefaultVccMv = 5000;
// A reported Vcc outside this band is a broken bandgap read, not a real rail.
constexpr int kMinPlausibleVccMv = 4000;
constexpr int kMaxPlausibleVccMv = 5600;

struct Sample {
    quint16 seq   = 0;
    int     vccMv = kDefaultVccMv;
    std::array<int, kChannels> counts{};
};

inline quint8 checksum(const QByteArray &body)
{
    quint8 x = 0;
    for (char c : body)
        x ^= static_cast<quint8>(c);
    return x;
}

// Builds one wire line (without the trailing '\n'). Used by the mock provider
// and the tests; the firmware implements the same thing in C.
inline QByteArray encodeLine(const Sample &s)
{
    QByteArray body = "A," + QByteArray::number(s.seq) + ',' + QByteArray::number(s.vccMv);
    for (int c : s.counts)
        body += ',' + QByteArray::number(qBound(0, c, kMaxCount));
    const QByteArray cs = QByteArray::number(checksum(body), 16).toUpper().rightJustified(2, '0');
    return body + '*' + cs;
}

// Parses one line (trailing "\r\n" tolerated). Returns nullopt for banners,
// blank lines, truncated frames and checksum mismatches — the serial link is
// noisy at connect time (the Uno resets when the port opens and the bootloader
// may emit garbage), so anything not provably good is simply dropped.
inline std::optional<Sample> parseLine(QByteArray line)
{
    line = line.trimmed();
    if (line.isEmpty() || line.startsWith('#'))
        return std::nullopt;
    const int star = line.lastIndexOf('*');
    if (!line.startsWith("A,") || star < 0 || star + 3 != line.size())
        return std::nullopt;

    const QByteArray body = line.left(star);
    bool ok = false;
    const uint wantCs = line.mid(star + 1, 2).toUInt(&ok, 16);
    if (!ok || wantCs != checksum(body))
        return std::nullopt;

    const QList<QByteArray> parts = body.split(',');
    if (parts.size() != 3 + kChannels)
        return std::nullopt;

    Sample s;
    const uint seq = parts[1].toUInt(&ok);
    if (!ok || seq > 0xFFFF) return std::nullopt;
    s.seq = static_cast<quint16>(seq);
    s.vccMv = parts[2].toInt(&ok);
    if (!ok) return std::nullopt;
    for (int i = 0; i < kChannels; ++i) {
        const int c = parts[3 + i].toInt(&ok);
        if (!ok || c < 0 || c > kMaxCount) return std::nullopt;
        s.counts[i] = c;
    }
    return s;
}

// ── electrical conversions ─────────────────────────────────────────────────

inline double countsToRatio(int counts) { return static_cast<double>(counts) / kFullScale; }

inline int effectiveVccMv(int reportedMv)
{
    return (reportedMv >= kMinPlausibleVccMv && reportedMv <= kMaxPlausibleVccMv)
               ? reportedMv : kDefaultVccMv;
}

inline double countsToVolts(int counts, int vccMv)
{
    return countsToRatio(counts) * effectiveVccMv(vccMv) / 1000.0;
}

inline int voltsToCounts(double volts, int vccMv)
{
    return qBound(0, static_cast<int>(std::lround(volts * 1000.0 / effectiveVccMv(vccMv) * kFullScale)), kMaxCount);
}

// Sender to ground, pull-up resistor Rp to the Uno's 5 V, ADC at the junction.
// Both the divider and the ADC reference are the same rail, so this is
// ratiometric: Vcc cancels and only Rp's tolerance matters.
//   ratio = R / (R + Rp)   →   R = Rp · ratio / (1 − ratio)
// Returns +inf at (or past) full scale — an open circuit.
inline double countsToOhmsPullup(int counts, double pullupOhms)
{
    const double r = countsToRatio(counts);
    if (r >= 1.0 - 1e-9)
        return std::numeric_limits<double>::infinity();
    return pullupOhms * r / (1.0 - r);
}

inline int ohmsToCountsPullup(double ohms, double pullupOhms)
{
    if (!std::isfinite(ohms))
        return kMaxCount;
    const double r = ohms / (ohms + pullupOhms);
    return qBound(0, static_cast<int>(std::lround(r * kFullScale)), kMaxCount);
}

// ── calibration tables ─────────────────────────────────────────────────────
// A table is a list of (x → fraction 0..1) points, x ascending: x is sender
// ohms (pull-up mode) or volts (factory-cluster mode). Lookups are piecewise
// linear and clamped to the end points, so a reading slightly outside the
// calibrated range shows 0 % / 100 % rather than extrapolating.
using Table = QList<QPointF>;

// "20:0, 520:1" → {(20,0), (520,1)}. Points are sorted by x; malformed entries
// are skipped. Returns an empty table if fewer than two valid points remain.
inline Table parseTable(const QString &text)
{
    Table t;
    const QStringList entries = text.split(',', Qt::SkipEmptyParts);
    for (const QString &e : entries) {
        const QStringList xy = e.split(':');
        if (xy.size() != 2) continue;
        bool okX = false, okY = false;
        const double x = xy[0].trimmed().toDouble(&okX);
        const double y = xy[1].trimmed().toDouble(&okY);
        if (okX && okY && std::isfinite(x) && std::isfinite(y))
            t.append(QPointF(x, qBound(0.0, y, 1.0)));
    }
    std::sort(t.begin(), t.end(), [](const QPointF &a, const QPointF &b) { return a.x() < b.x(); });
    if (t.size() < 2) t.clear();
    return t;
}

inline QString formatTable(const Table &t)
{
    QStringList parts;
    for (const QPointF &p : t)
        parts << QString::number(p.x(), 'g', 6) + ':' + QString::number(p.y(), 'g', 6);
    return parts.join(", ");
}

inline double interpolate(const Table &t, double x)
{
    if (t.isEmpty()) return 0.0;
    if (x <= t.first().x()) return t.first().y();
    if (x >= t.last().x())  return t.last().y();
    for (int i = 1; i < t.size(); ++i) {
        if (x <= t[i].x()) {
            const QPointF a = t[i - 1], b = t[i];
            const double span = b.x() - a.x();
            if (span <= 0) return b.y();
            return a.y() + (b.y() - a.y()) * (x - a.x()) / span;
        }
    }
    return t.last().y();
}

// Inverse lookup (fraction → x) for the mock and the tests. Requires y to be
// monotonic along the table, which every sane fuel table is.
inline double inverseInterpolate(const Table &t, double y)
{
    if (t.isEmpty()) return 0.0;
    for (int i = 1; i < t.size(); ++i) {
        const QPointF a = t[i - 1], b = t[i];
        const double lo = qMin(a.y(), b.y()), hi = qMax(a.y(), b.y());
        if (y >= lo && y <= hi) {
            const double span = b.y() - a.y();
            if (qFuzzyIsNull(span)) return a.x();
            return a.x() + (b.x() - a.x()) * (y - a.y()) / span;
        }
    }
    // Out of range: return the end point closest in y.
    return std::abs(y - t.first().y()) < std::abs(y - t.last().y()) ? t.first().x() : t.last().x();
}

// ── E36 fuel level defaults ────────────────────────────────────────────────
// Two lever senders in series (left + right saddle halves). BMW TIS: each
// ~10 Ω ±2 empty and ~231–269 Ω full depending on build date, so the series
// pair runs ~20 Ω empty to ~460–540 Ω full. The default assumes linear
// resistance vs level; real cars are calibrated on-vehicle (see
// docs/analog-inputs.md) and the measured table replaces this in
// dashboard.conf.
inline const char *kDefaultE36PullupTable  = "20:0, 520:1";
// Factory cluster left connected: the cluster supplies the pull-up. These are
// the community-published readings (0.20 / 1.33 / 2.20 / 2.95 / 3.53 V). They
// are self-consistent with a ~1.13 kΩ pull-up from ~11.5 V over the same
// 20–500 Ω sender — note that means an open sender pulls the wire well above
// 5 V, which is why every input has a clamp. UNVERIFIED on a real car.
inline const char *kDefaultE36ClusterTable = "0.20:0, 1.33:0.25, 2.20:0.5, 2.95:0.75, 3.53:1";

constexpr double kDefaultPullupOhms = 330.0;

} // namespace AnalogScaling

// Queued signal/slot argument (provider → AnalogModel).
Q_DECLARE_METATYPE(AnalogScaling::Sample)
