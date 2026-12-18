#pragma once

#include "src/race/igpsprovider.h"
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <functional>
#include <memory>

class DashConfig;
class RaceBoxModel;

// Owns the one running GPS integration and swaps it at runtime from Settings →
// Integrations. At most one runs at a time: every integration feeds the same
// RaceBoxModel (lap timer, speed fallback, session G, GPS time), and two BLE
// GPS units racing to drive it would make no sense. None at all is allowed.
//
// Switching tears the old provider down completely (stop() releases the
// Bluetooth adapter), resets the model's link state as if the old device had
// disconnected, then builds and starts the new one. Lap state and finish lines
// are kept: they belong to the track, not to the device.
//
// Which provider class an id maps to (real BLE or mock) is the factory's call,
// supplied by main.cpp, so the manager itself is hardware-free and testable.
class GpsIntegrationManager : public QObject {
    Q_OBJECT
    // One entry per integration, in display order: { id, name }. Settings →
    // Integrations renders one label + toggle row per entry.
    Q_PROPERTY(QVariantList integrations READ integrations CONSTANT)
    // Id of the running integration, "" when none.
    Q_PROPERTY(QString active     READ active     NOTIFY activeChanged)
    // Display name of the running integration ("RACEBOX"), "" when none.
    Q_PROPERTY(QString activeName READ activeName NOTIFY activeChanged)
    // Transient provider state for the status bar ("CONFIGURING"), "" otherwise.
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)

public:
    using Factory = std::function<std::unique_ptr<IGpsProvider>(const QString &id)>;

    GpsIntegrationManager(DashConfig *config, RaceBoxModel *model, Factory factory,
                          QObject *parent = nullptr);
    ~GpsIntegrationManager() override;

    QVariantList integrations() const;
    QString      active()     const { return m_active; }
    QString      activeName() const;
    QString      statusText() const { return m_statusText; }

    // Starts the integration stored in DashConfig. Call once, at startup.
    void start();

    // Turns one integration on or off. On: the other is switched off first.
    // Off: only acts when it is the running one, which leaves none running.
    Q_INVOKABLE void setEnabled(const QString &id, bool on);

    // The running provider, or nullptr. For tests.
    IGpsProvider *provider() const { return m_provider.get(); }

signals:
    void activeChanged();
    void statusTextChanged();

private:
    void switchTo(const QString &id);
    void startProvider();
    void setStatusText(const QString &text);
    static bool isKnown(const QString &id);

    DashConfig   *m_config;
    RaceBoxModel *m_model;
    Factory       m_factory;
    QString       m_active;
    QString       m_statusText;
    std::unique_ptr<IGpsProvider> m_provider;

    // Cooldown left by the last provider stopped (IGpsProvider::
    // restartCooldownMs): the next one starts only after it has passed, so a
    // quick off/on or back-and-forth switch can't reconnect into BlueZ's
    // half-torn-down link. m_startTimer holds the pending deferred start.
    QElapsedTimer m_sinceStop;
    int           m_cooldownMs = 0;
    QTimer        m_startTimer;
    bool          m_providerStarted = false; // m_provider->start() has run
};
