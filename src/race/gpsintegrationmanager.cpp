#include "src/race/gpsintegrationmanager.h"
#include "src/core/logging.h"
#include "src/device/dashconfig.h"
#include "src/race/raceboxmodel.h"
#include <QVariantMap>

namespace {
struct Integration { const char *id; const char *name; };
// The one list of GPS integrations, in Settings row order. DashConfig stores
// whatever id it is given; this table decides what is valid.
constexpr Integration kIntegrations[] = {
    {"racebox", "RACEBOX"},
    {"dragy",   "DRAGY"},
};
// How "no integration" is persisted. (In QML, active is "" instead.)
constexpr char kStoredNone[] = "none";
}

GpsIntegrationManager::GpsIntegrationManager(DashConfig *config, RaceBoxModel *model,
                                             Factory factory, QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_model(model)
    , m_factory(std::move(factory))
{
}

GpsIntegrationManager::~GpsIntegrationManager()
{
    if (m_provider) {
        m_provider->disconnect(this);
        m_provider->stop();
    }
}

bool GpsIntegrationManager::isKnown(const QString &id)
{
    for (const auto &i : kIntegrations)
        if (id == QLatin1String(i.id))
            return true;
    return false;
}

QVariantList GpsIntegrationManager::integrations() const
{
    QVariantList out;
    for (const auto &i : kIntegrations)
        out.append(QVariantMap{{"id", QString::fromLatin1(i.id)},
                               {"name", QString::fromLatin1(i.name)}});
    return out;
}

QString GpsIntegrationManager::activeName() const
{
    for (const auto &i : kIntegrations)
        if (m_active == QLatin1String(i.id))
            return QString::fromLatin1(i.name);
    return {};
}

void GpsIntegrationManager::start()
{
    const QString stored = m_config->gpsIntegration();
    if (isKnown(stored)) {
        switchTo(stored);
        return;
    }
    // "none", or an id that is unknown here (hand-edited, retired): start no
    // GPS and store that explicitly. switchTo("") can't do it — nothing is
    // active yet, so it is already a no-op.
    if (stored != QLatin1String(kStoredNone))
        qCWarning(lcRaceBox) << "Unknown GPS integration" << stored << "in config — none started";
    m_config->setGpsIntegration(QString::fromLatin1(kStoredNone));
}

void GpsIntegrationManager::setEnabled(const QString &id, bool on)
{
    if (!isKnown(id)) {
        qCWarning(lcRaceBox) << "Unknown GPS integration" << id;
        return;
    }
    if (on)
        switchTo(id);
    else if (m_active == id)
        switchTo(QString());
}

void GpsIntegrationManager::switchTo(const QString &id)
{
    // start() always runs this, even for the integration already stored.
    if (id == m_active && (m_provider || id.isEmpty()))
        return;

    if (m_provider) {
        qCInfo(lcRaceBox) << "Stopping GPS integration" << m_active;
        // Stop while still connected: the provider's own
        // connectionStateChanged(false) reaches the model queued behind any
        // sample it already sent, so the old device's state can't outlive it.
        m_provider->stop();
        m_provider->disconnect();
        m_provider.reset();
    }
    setStatusText(QString());

    const bool changed = m_active != id;
    m_active = id;
    m_config->setGpsIntegration(id.isEmpty() ? QString::fromLatin1(kStoredNone) : id);
    if (changed)
        emit activeChanged();

    if (id.isEmpty()) {
        qCInfo(lcRaceBox) << "No GPS integration active";
        return;
    }

    m_provider = m_factory ? m_factory(id) : nullptr;
    if (!m_provider) {
        qCWarning(lcRaceBox) << "GPS integration" << id << "is not available in this build";
        return;
    }

    // Queued: a provider may one day run on a worker thread, and RaceBoxModel
    // lives on the main thread (same rule as the CAN providers).
    connect(m_provider.get(), &IGpsProvider::dataReady,
            m_model, &RaceBoxModel::onData, Qt::QueuedConnection);
    connect(m_provider.get(), &IGpsProvider::connectionStateChanged,
            m_model, &RaceBoxModel::onConnectionStateChanged, Qt::QueuedConnection);
    connect(m_provider.get(), &IGpsProvider::batteryChanged,
            m_model, &RaceBoxModel::onBatteryChanged, Qt::QueuedConnection);
    // Direct (both on the main thread): a queued status could still be in
    // flight from a provider that has since been switched away, and would
    // then paint its stale "CONFIGURING" over the new integration.
    connect(m_provider.get(), &IGpsProvider::statusTextChanged,
            this, &GpsIntegrationManager::setStatusText);

    qCInfo(lcRaceBox) << "Starting GPS integration" << id;
    m_provider->start();
}

void GpsIntegrationManager::setStatusText(const QString &text)
{
    if (m_statusText == text)
        return;
    m_statusText = text;
    emit statusTextChanged();
}
