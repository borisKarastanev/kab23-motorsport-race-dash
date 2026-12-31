#pragma once

#include "src/analog/ianalogprovider.h"
#include <QByteArray>
#include <QElapsedTimer>
#include <QSerialPort>
#include <QTimer>

// Reads the Arduino Uno analog bridge over USB serial (115200 8N1).
//
// Only touches serial ports while enabled (main.cpp: while an analog gauge is
// shown on the dashboard). A dash without a bridge never scans for or opens a
// port, so another USB serial device can't be opened and reset by mistake.
//
// Port selection, first match wins:
//   1. $DASH_ANALOG_PORT (bench simulation via a pty, or a non-standard port)
//   2. /dev/race-dash-analog — the stable udev symlink install.sh creates
//   3. a genuine Arduino (USB VID 2341/2A03), or a CH340 clone (VID 1A86) that
//      enumerated as ttyUSB. Never a ttyACM picked by name or by the WCH vendor
//      ID alone: the USB2CANFD CAN adapter is a ttyACM device, and newer WCH
//      chips (CH343/CH9102) enumerate as ttyACM too.
//
// The bridge firmware stays silent until asked: while the port is open we send
// kRequest every kRequestMs, and it stops streaming when the requests stop.
// Without that, a Uno transmitting during boot froze the whole Pi 3 B.
// (Older firmware ignores the request and streams regardless.)
//
// The port is opened on the main thread with QSerialPort's async I/O; at
// 20 lines/s there is nothing worth a worker thread. `connected` means
// "well-formed frames are arriving", not "the port is open". A port that
// yields no valid frame for kStuckMs is closed again (that releases a wrong
// device, and re-opening resets a stuck Uno). Retries run every kReopenMs for
// the first kFastRetries attempts, then every kSlowReopenMs.
class ArduinoAnalogProvider : public IAnalogProvider {
    Q_OBJECT
public:
    explicit ArduinoAnalogProvider(const QString &portOverride = QString(), QObject *parent = nullptr);
    ~ArduinoAnalogProvider() override;

    void start() override;
    void stop() override;
    void setEnabled(bool enabled) override;

    static constexpr const char *kDefaultPort = "/dev/race-dash-analog";

private slots:
    void tryOpen();
    void onReadyRead();
    void onError(QSerialPort::SerialPortError error);
    void onWatchdog();
    void sendRequest();

private:
    bool    active() const { return m_running && m_enabled; }
    QString resolvePortName() const;
    void    closePort(const char *reason);
    void    releasePort();                  // flush + close, no signals, no logging
    void    scheduleRetry();
    void    setConnected(bool c);
    void    resetEpisode();                 // fast retries + fresh warnings again
    void    logLifecycle(const QString &msg) const; // info, debug once m_loggedStuck

    static constexpr int kReopenMs      = 2000;
    static constexpr int kSlowReopenMs  = 10000;
    static constexpr int kFastRetries   = 5;
    static constexpr int kSilenceMs     = 1500; // no good frame for this long → disconnected
    static constexpr int kStuckMs       = 4000; // open, no good frame this long → say why, close, retry
    static constexpr int kMaxBufferSize = 4096;
    static constexpr int kMaxLoggedBadLines = 5; // per open, so a wrong device can't flood the log
    static constexpr int kRequestMs     = 500;  // firmware gives up after 2000 without one
    static constexpr const char *kRequest = "?\n";

    QString       m_portOverride;
    QSerialPort   m_port;
    QTimer        m_reopenTimer;
    QTimer        m_watchdog;
    QTimer        m_requestTimer; // runs while the port is open
    QElapsedTimer m_lastGood;   // last valid frame on the current open
    QElapsedTimer m_openedAt;
    QByteArray    m_buffer;
    qint64        m_bytesSinceOpen = 0;
    int           m_badLines  = 0;
    int           m_misses    = 0;     // consecutive failed attempts, drives the backoff
    bool          m_connected = false;
    bool          m_running   = false;
    bool          m_enabled   = false;
    // One warning per failure episode (cleared on the next good frame), so a
    // bridge that stays missing or broken logs once, not on every retry.
    bool          m_loggedMissing = false;
    bool          m_loggedOpenFailure = false;
    bool          m_loggedStuck = false;
};
