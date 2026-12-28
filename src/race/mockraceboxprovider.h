#pragma once

#include "src/race/igpsprovider.h"
#include <QTimer>

// Simulated GPS for --mock runs. One circular track, driven as either device so
// the dash can be previewed against each integration's capabilities:
//   RaceBox — 50 Hz samples carrying IMU G-force and battery.
//   Dragy   — 25 Hz (the rate DragyProvider configures), no IMU, battery only
//             via batteryChanged(), and a brief "CONFIGURING" phase before the
//             link comes up, like the real one's handshake.
class MockRaceBoxProvider : public IGpsProvider {
    Q_OBJECT
public:
    enum class Device { RaceBox, Dragy };

    explicit MockRaceBoxProvider(Device device = Device::RaceBox, QObject *parent = nullptr);

    void start() override;
    void stop()  override;

    // Returns the finish-line gate (two endpoints A→B) for this mock track,
    // perpendicular to the circular path at the phase=0 crossing point.
    static void defaultFinishLine(double &latA, double &lonA, double &latB, double &lonB);

private slots:
    void onTick();

private:
    static constexpr double kTrackLat    = 51.5074;
    static constexpr double kTrackLon    = -0.1278;
    static constexpr double kTrackRadius = 0.00135; // ~150 m in degrees

    void beginStreaming();

    // Everything that differs between the simulated devices, in one place.
    struct Profile {
        int  tickHz;
        bool hasImu;
        int  batteryPct;        // in every sample when inPacket, else once via batteryChanged()
        bool batteryInPacket;
        int  configureMs;       // "CONFIGURING" phase before the link comes up; 0 = none
    };
    static Profile profileFor(Device device);

    const Profile m_profile;
    QTimer  m_timer;
    QTimer  m_configureTimer;
    quint64 m_tick          = 0;
    int     m_currentLap    = 0; // 0-based; stops after kLapCount
    quint64 m_lapStartTick  = 0;
    bool    m_stopped       = false; // true after laps complete — emits speed=0
};
