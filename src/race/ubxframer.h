#pragma once

#include <QByteArray>
#include <QList>
#include <QtGlobal>

// Reassembles u-blox UBX frames from a byte stream that arrives in arbitrary
// pieces — BLE notifications split a frame across several notifies, or pack
// several frames (and the odd stray byte) into one. Shared by every UBX-speaking
// GPS integration (RaceBox's proprietary 0xFF/0x01 packet and Dragy's standard
// NAV-PVT stream), and free of any Bluetooth dependency so it is unit-testable.
//
// Frame layout: B5 62 | class | id | len (u16 LE) | payload | CK_A CK_B, the
// 8-bit Fletcher checksum taken over class..payload.
class UbxFramer {
public:
    struct Frame {
        quint8     cls = 0;
        quint8     id  = 0;
        QByteArray payload;
    };

    // Largest payload accepted. The UBX protocol allows more, but neither device
    // sends anything near it (RaceBox caps whole packets at 512 bytes), so a
    // larger length field means a corrupt header, not a real frame.
    static constexpr int kMaxPayload = 504;

    // Appends bytes and returns every complete, checksum-valid frame now
    // available, in order. Partial frames stay buffered for the next call;
    // garbage and corrupt frames are skipped.
    QList<Frame> feed(const QByteArray &bytes);
    void clear() { m_buffer.clear(); }

    // Builds a complete frame (sync, header, payload, checksum). Used to encode
    // commands and by the mocks and tests.
    static QByteArray encode(quint8 cls, quint8 id, const QByteArray &payload);

    // Parses one whole notification as a frame that may be missing its B5 62
    // sync bytes (the Dragy doc prints replies that way). Validates length and
    // checksum. Returns false if the bytes are not exactly one such frame.
    static bool parseUnsynced(const QByteArray &bytes, Frame &out);

    // Searches arbitrary bytes (e.g. several notifications run together, with
    // other traffic in between) for one complete sync-less frame of the given
    // class/id whose length and checksum line up. Returns its start offset, or
    // -1 if none is complete yet. A chance cls/id pair inside unrelated data
    // fails the checksum and is skipped.
    static int findUnsynced(const QByteArray &bytes, quint8 cls, quint8 id, Frame &out);

private:
    static void checksum(const char *data, int len, quint8 &ckA, quint8 &ckB);

    QByteArray m_buffer;
};
