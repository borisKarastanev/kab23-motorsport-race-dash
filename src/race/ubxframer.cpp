#include "src/race/ubxframer.h"
#include <QtEndian>

static constexpr quint8 kSync1    = 0xB5;
static constexpr quint8 kSync2    = 0x62;
static constexpr int    kHeader   = 6; // sync(2) + class/id(2) + len(2)
static constexpr int    kOverhead = 8; // header + checksum(2)

void UbxFramer::checksum(const char *data, int len, quint8 &ckA, quint8 &ckB)
{
    ckA = 0; ckB = 0;
    for (int i = 0; i < len; ++i) {
        ckA += static_cast<quint8>(data[i]);
        ckB += ckA;
    }
}

QList<UbxFramer::Frame> UbxFramer::feed(const QByteArray &bytes)
{
    m_buffer.append(bytes);
    QList<Frame> frames;

    while (m_buffer.size() >= 2) {
        // Find the next sync pair; keep a trailing lone B5 in case its 62
        // arrives in the next notification.
        int syncPos = -1;
        for (int i = 0; i + 1 < m_buffer.size(); ++i) {
            if (static_cast<quint8>(m_buffer[i]) == kSync1 &&
                static_cast<quint8>(m_buffer[i + 1]) == kSync2) {
                syncPos = i;
                break;
            }
        }
        if (syncPos < 0) {
            const bool keepLast = static_cast<quint8>(m_buffer.back()) == kSync1;
            m_buffer = keepLast ? m_buffer.right(1) : QByteArray();
            break;
        }
        if (syncPos > 0)
            m_buffer.remove(0, syncPos);

        if (m_buffer.size() < kHeader)
            break;
        const int payLen = qFromLittleEndian<quint16>(
            reinterpret_cast<const uchar *>(m_buffer.constData() + 4));
        if (payLen > kMaxPayload) { m_buffer.remove(0, 2); continue; }
        if (m_buffer.size() < kOverhead + payLen)
            break;

        quint8 ckA, ckB;
        checksum(m_buffer.constData() + 2, 4 + payLen, ckA, ckB);
        if (ckA != static_cast<quint8>(m_buffer[kHeader + payLen]) ||
            ckB != static_cast<quint8>(m_buffer[kHeader + payLen + 1])) {
            // Not a real frame start (or a damaged one): resync past this sync
            // pair rather than trusting a length read from bad data.
            m_buffer.remove(0, 2);
            continue;
        }

        Frame f;
        f.cls     = static_cast<quint8>(m_buffer[2]);
        f.id      = static_cast<quint8>(m_buffer[3]);
        f.payload = m_buffer.mid(kHeader, payLen);
        frames.append(f);
        m_buffer.remove(0, kOverhead + payLen);
    }
    return frames;
}

QByteArray UbxFramer::encode(quint8 cls, quint8 id, const QByteArray &payload)
{
    QByteArray out;
    out.reserve(kOverhead + payload.size());
    out.append(char(kSync1)).append(char(kSync2));
    out.append(char(cls)).append(char(id));
    out.append(char(payload.size() & 0xFF)).append(char((payload.size() >> 8) & 0xFF));
    out.append(payload);
    quint8 ckA, ckB;
    checksum(out.constData() + 2, 4 + payload.size(), ckA, ckB);
    out.append(char(ckA)).append(char(ckB));
    return out;
}

int UbxFramer::findUnsynced(const QByteArray &b, quint8 cls, quint8 id, Frame &out)
{
    for (int i = 0; i + 6 <= b.size(); ++i) {
        if (static_cast<quint8>(b[i]) != cls || static_cast<quint8>(b[i + 1]) != id)
            continue;
        const int len = static_cast<quint8>(b[i + 2]) | (static_cast<quint8>(b[i + 3]) << 8);
        if (len > kMaxPayload || i + 6 + len > b.size())
            continue; // not a frame, or not all of it here yet
        if (parseUnsynced(b.mid(i, 6 + len), out))
            return i;
    }
    return -1;
}

bool UbxFramer::parseUnsynced(const QByteArray &bytes, Frame &out)
{
    // class(1) id(1) len(2) payload ck(2)
    if (bytes.size() < 6)
        return false;
    const int payLen = qFromLittleEndian<quint16>(
        reinterpret_cast<const uchar *>(bytes.constData() + 2));
    if (bytes.size() != 6 + payLen)
        return false;
    quint8 ckA, ckB;
    checksum(bytes.constData(), 4 + payLen, ckA, ckB);
    if (ckA != static_cast<quint8>(bytes[4 + payLen]) ||
        ckB != static_cast<quint8>(bytes[5 + payLen]))
        return false;
    out.cls     = static_cast<quint8>(bytes[0]);
    out.id      = static_cast<quint8>(bytes[1]);
    out.payload = bytes.mid(4, payLen);
    return true;
}
