#pragma once

#ifdef HAVE_BLUETOOTH

#include "src/race/blegpsproviderbase.h"
#include "src/race/ubxframer.h"
#include <QElapsedTimer>
#include <QHash>
#include <QTimer>

// Dragy DRGLT (Dragy BLE Open Protocol v0.1). Primary service 0xFD00: fd01 =
// command write, fd02 = UBX stream notify, fd04 = battery read.
//
// Unlike the RaceBox, the Dragy has to be configured on every connection:
//   1. Performance Mode detect (CFG-VALGET, reply within 2 s). Logged only:
//      on the bench the device never answered it, so it can't decide anything.
//   2. Four-GNSS and the target rate (CFG-VALSET), every connection.
//   3. Measure the NAV-PVT rate actually arriving. That is the outcome that
//      matters, and the one thing the dash can observe for sure.
//   4. Below target: activate Performance Mode (wait 0.5 s, disconnect, wait
//      45 s, reconnect) and go round again — at most kMaxActivations per run,
//      then carry on at whatever rate the device gives.
// NAV-PVT is decoded and forwarded throughout: the device streams at its
// default 10 Hz while being configured, so GPS works from the first second.
// The stream carries no IMU and no battery; battery comes from polling fd04.
//
// Bench diagnostics (the doc lists 4 of the service's 5 characteristics and
// replies never arrived on fd02): every other notifiable characteristic is
// subscribed and logged, raw fd02 bytes are logged for 3 s after each command,
// and unexpected UBX frames are logged in full.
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
    bool           subscribeAllNotifiable() const override { return true; }
    void           onOtherNotify(const QBluetoothUuid &uuid, const QByteArray &value) override;

private:
    enum class Step { Idle, Detecting, Activating, Measuring, Streaming };

    void handleFrame(const UbxFramer::Frame &f);
    void collectReplyBytes(const QByteArray &value);
    void awaitReply();
    void endReply();
    bool tryUnsyncedReply();
    void onReplyTimeout();
    void configureAndMeasure();
    void onMeasureTimer();
    void activatePerformanceMode();
    void finishHandshake();
    void sendCommand(const QByteArray &frame, const char *what);
    static bool takeLogLine(int &budget);
    void logHistogram();

    static constexpr int kMaxActivations       = 2;
    static constexpr int kReplyTimeoutMs       = 2000;
    static constexpr int kActivateSettleMs     = 500;
    static constexpr int kActivateReconnectMs  = 45000;
    static constexpr int kMeasureSettleMs      = 1500;  // let the rate switch take effect
    static constexpr int kMeasureWindowMs      = 5000;
    static constexpr double kRateReachedRatio  = 0.8;   // 25 Hz target → ≥ 20 Hz counts
    static constexpr int kRawLogWindowMs       = 3000;  // raw fd02 log after each command
    static constexpr int kRawLogLines          = 60;    // per command
    static constexpr int kOtherLogLines        = 100;   // other chars + odd frames, per link
    static constexpr int kBatteryPollMs        = 60000;
    static constexpr int kHistogramIntervalMs  = 30000;
    static constexpr int kHistogramReports     = 4;   // first 2 minutes of a link

    QString   m_deviceNamePrefix;
    int       m_targetRateHz;
    UbxFramer m_framer;
    UbxFramer m_otherFramer;   // bytes from characteristics other than fd02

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
    // Measuring: first a settle, then a counting window (m_measureCounting).
    QTimer        m_measureTimer;
    bool          m_measureCounting = false;
    int           m_navCount = 0;
    QElapsedTimer m_measureClock;

    QElapsedTimer m_rawLogClock;          // since the last command was sent
    int           m_rawLogLinesLeft = 0;
    int           m_otherLogLinesLeft = 0;

    QTimer    m_batteryTimer;
    QTimer    m_histogramTimer;
    int       m_histogramReportsLeft = 0;
    QHash<quint16, int> m_frameCounts; // (class << 8 | id) → count since last report
};

#endif // HAVE_BLUETOOTH
