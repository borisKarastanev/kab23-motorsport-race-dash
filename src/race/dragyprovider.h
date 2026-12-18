#pragma once

#ifdef HAVE_BLUETOOTH

#include "src/race/blegpsproviderbase.h"
#include "src/race/ubxframer.h"
#include <QHash>
#include <QTimer>

// Dragy DRGLT (Dragy BLE Open Protocol v0.1). Primary service 0xFD00: fd01 =
// command write, fd02 = UBX stream notify, fd04 = battery read.
//
// Unlike the RaceBox, the Dragy has to be configured on every connection:
//   1. Detect Performance Mode (CFG-VALGET, reply within 2 s).
//   2. If not in it: activate, wait 0.5 s, disconnect, wait 45 s, reconnect,
//      and detect again. At most kMaxActivations per run, then carry on at the
//      default rate rather than loop forever.
//   3. Four-GNSS (CFG-VALSET), every connection.
//   4. Read the measurement rate; set the target (10/20/25 Hz) if it differs.
// NAV-PVT is decoded and forwarded throughout: the device streams at its
// default 10 Hz while being configured, so GPS works from the first second.
// The stream carries no IMU and no battery; battery comes from polling fd04.
class DragyProvider : public BleGpsProviderBase {
    Q_OBJECT
public:
    explicit DragyProvider(const QString &deviceNamePrefix = "DRGLT",
                           int targetRateHz = 25,
                           QObject *parent = nullptr);

    void stop() override;

protected:
    QString        deviceLabel() const override { return m_deviceNamePrefix; }
    bool           matches(const QBluetoothDeviceInfo &info) const override;
    QBluetoothUuid serviceUuid() const override;
    QBluetoothUuid notifyCharUuid() const override;
    void           onReady() override;
    void           onNotify(const QByteArray &value) override;
    void           onCharacteristicRead(const QBluetoothUuid &uuid, const QByteArray &value) override;
    void           onLinkDown() override;
    int            reconnectDelayMs() const override;

private:
    enum class Step { Idle, Detecting, Activating, ReadingRate, Streaming };

    void handleFrame(const UbxFramer::Frame &f);
    void awaitReply();
    void endReply();
    bool tryUnsyncedReply();
    void onReplyTimeout();
    void onPerformanceModeKnown(bool inPerformanceMode);
    void activatePerformanceMode();
    void configureStream(bool inPerformanceMode);
    void applyRate(int currentHz);
    void finishHandshake();
    void sendCommand(const QByteArray &frame, const char *what);
    void logHistogram();

    static constexpr int kMaxActivations       = 2;
    static constexpr int kReplyTimeoutMs       = 2000;
    static constexpr int kActivateSettleMs     = 500;
    static constexpr int kActivateReconnectMs  = 45000;
    static constexpr int kBatteryPollMs        = 60000;
    static constexpr int kHistogramIntervalMs  = 30000;
    static constexpr int kHistogramReports     = 4;   // first 2 minutes of a link

    QString   m_deviceNamePrefix;
    int       m_targetRateHz;
    UbxFramer m_framer;

    Step      m_step = Step::Idle;
    // Survive a reconnect: they span the activate → 45 s → reconnect cycle.
    bool      m_awaitingActivationReboot = false;
    int       m_activationAttempts = 0;

    QTimer    m_replyTimer;
    // Raw notify bytes received while a CFG-VALGET reply is awaited. The doc
    // prints replies without the B5 62 sync, which UbxFramer can't see; if the
    // device really sends them that way they are found here instead — even
    // split across several notifications at a small MTU.
    QByteArray m_replyBytes;
    static constexpr int kMaxReplyBytes = 2048;
    QTimer    m_batteryTimer;
    QTimer    m_histogramTimer;
    int       m_histogramReportsLeft = 0;
    QHash<quint16, int> m_frameCounts; // (class << 8 | id) → count since last report
};

#endif // HAVE_BLUETOOTH
