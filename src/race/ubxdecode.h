#pragma once

#include "src/race/gpsdata.h"
#include <QByteArray>
#include <QHash>

// Payload decoders for the UBX messages the GPS integrations consume. Pure
// functions: payload bytes in (header and checksum already stripped by
// UbxFramer), GpsData out. Each returns false when the payload is the wrong size.
namespace Ubx {

// RaceBox Data Message, class 0xFF id 0x01, 80-byte payload (RaceBox BLE
// Protocol rev 9). NAV-PVT-derived, plus IMU and a battery byte.
constexpr quint8 kClsRaceBox    = 0xFF;
constexpr quint8 kIdRaceBoxData = 0x01;
constexpr int    kRaceBoxDataLen = 80;
bool decodeRaceBoxData(const QByteArray &payload, GpsData &out);

// Standard u-blox UBX-NAV-PVT, class 0x01 id 0x07, 92-byte payload, as streamed
// by the Dragy. Same time/fix/position offsets as the RaceBox packet, but
// ground speed sits at offset 60 (gSpeed), not 48, and there is no IMU or
// battery (hasImu = false, batteryPercent = -1).
constexpr quint8 kClsNav    = 0x01;
constexpr quint8 kIdNavPvt  = 0x07;
constexpr int    kNavPvtLen = 92;
bool decodeNavPvt(const QByteArray &payload, GpsData &out);

// UBX-CFG-VALGET response (class 0x06 id 0x8B): version, layer, position, then
// key/value pairs whose value width comes from bits 28-30 of each key. Returns
// key → value (zero-extended). Stops at the first truncated pair.
constexpr quint8 kClsCfg    = 0x06;
constexpr quint8 kIdValGet  = 0x8B;
QHash<quint32, quint64> parseValGet(const QByteArray &payload);

// UBX-ACK-ACK / ACK-NAK (class 0x05, id 0x01 / 0x00): a configuration command
// was accepted / rejected. Payload = class and id of the command.
constexpr quint8 kClsAck = 0x05;
constexpr quint8 kIdAck  = 0x01;
constexpr quint8 kIdNak  = 0x00;

} // namespace Ubx
