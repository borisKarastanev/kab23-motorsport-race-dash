#pragma once

#include "src/race/igpsprovider.h"
#include <QObject>
#include <QString>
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
// Switching stops the old provider (a full teardown that also tells the model
// the device is gone), then builds and starts the new one. Waiting for BlueZ
// to settle between two links is the BLE provider's own business
// (BleGpsProviderBase::start()). Lap state and finish lines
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
    void setStatusText(const QString &text);
    static bool isKnown(const QString &id);

    DashConfig   *m_config;
    RaceBoxModel *m_model;
    Factory       m_factory;
    QString       m_active;
    QString       m_statusText;
    std::unique_ptr<IGpsProvider> m_provider;
};
