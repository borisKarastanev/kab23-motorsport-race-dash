#pragma once

#include "src/analog/ianalogprovider.h"
#include <QByteArray>
#include <QElapsedTimer>
#include <QSerialPort>
#include <QTimer>

// Reads the Arduino Uno analog bridge over USB serial (115200 8N1).
//
// Port selection, first match wins:
//   1. $DASH_ANALOG_PORT (bench simulation via a pty, or a non-standard port)
//   2. /dev/race-dash-analog — the stable udev symlink install.sh creates
//   3. the first serial port whose USB VID is a known Uno (Arduino 2341/2A03,
//      CH340 clone 1A86). Never a ttyACM picked by name alone: the USB2CANFD
//      CAN adapter is also a ttyACM device and slcand owns it.
//
// The port is opened on the main thread with QSerialPort's async I/O; at
// 20 lines/s there is nothing worth a worker thread. A missing or unplugged
// bridge is retried every kReopenMs. `connected` means "well-formed frames
// are arriving", not "the port is open" — an Uno stuck in its bootloader, or
// the wrong device, holds the port open without ever being connected.
class ArduinoAnalogProvider : public IAnalogProvider {
    Q_OBJECT
public:
    explicit ArduinoAnalogProvider(const QString &portOverride = QString(), QObject *parent = nullptr);
    ~ArduinoAnalogProvider() override;

    void start() override;
    void stop() override;

    static constexpr const char *kDefaultPort = "/dev/race-dash-analog";

private slots:
    void tryOpen();
    void onReadyRead();
    void onError(QSerialPort::SerialPortError error);
    void onWatchdog();

private:
    QString resolvePortName() const;
    void    closePort(const char *reason);
    void    setConnected(bool c);

    static constexpr int kReopenMs      = 2000;
    static constexpr int kSilenceMs     = 1500; // no good frame for this long → disconnected
    static constexpr int kMaxBufferSize = 4096;
    static constexpr int kNoDataWarnMs  = 4000; // open but no good frame this long → say why
    static constexpr int kMaxLoggedBadLines = 5; // per open, so a wrong device can't flood the log

    QString       m_portOverride;
    QSerialPort   m_port;
    QTimer        m_reopenTimer;
    QTimer        m_watchdog;
    QElapsedTimer m_lastGood;
    QElapsedTimer m_openedAt;
    qint64        m_bytesSinceOpen = 0;
    bool          m_warnedNoData = false;
    QByteArray    m_buffer;
    bool          m_connected = false;
    bool          m_running   = false;
    bool          m_loggedMissing = false;
    int           m_badLines  = 0;
};
