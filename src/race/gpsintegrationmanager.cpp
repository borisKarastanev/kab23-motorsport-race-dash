#include "src/race/gpsintegrationmanager.h"
#include "src/core/logging.h"
#include "src/device/dashconfig.h"
#include "src/race/raceboxmodel.h"
#include <QVariantMap>

namespace {
struct Integration { const char *id; const char *name; };
// Display order of the Settings rows.
constexpr Integration kIntegrations[] = {
    {"racebox", "RACEBOX"},
    {"dragy",   "DRAGY"},
};
}

GpsIntegrationManager::GpsIntegrationManager(DashConfig *config, RaceBoxModel *model,
                                             Factory factory, QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_model(model)
    , m_factory(std::move(factory))
{
    m_startTimer.setSingleShot(true);
    connect(&m_startTimer, &QTimer::timeout, this, &GpsIntegrationManager::startProvider);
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
    switchTo(isKnown(stored) ? stored : QString());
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

    m_startTimer.stop(); // a deferred start for the outgoing choice is void now
    if (m_provider) {
        qCInfo(lcRaceBox) << "Stopping GPS integration" << m_active;
        // Detach first so the provider's own teardown signals can't reach the
        // model, then stop and destroy it.
        m_provider->disconnect();
        m_provider->stop();
        // Only a provider that actually ran has a link to settle. One switched
        // away while still waiting out its cooldown leaves the clock running
        // from the provider before it.
        if (m_providerStarted) {
            m_cooldownMs = m_provider->restartCooldownMs();
            m_sinceStop.start();
        }
        m_providerStarted = false;
        m_provider.reset();

        // Reset the model as if the old device had dropped. Queued, like every
        // provider → model signal, so it lands after any sample the old
        // provider had already posted rather than ahead of it.
        QMetaObject::invokeMethod(m_model, [m = m_model] { m->onConnectionStateChanged(false); },
                                  Qt::QueuedConnection);
    }
    setStatusText(QString());

    const bool changed = m_active != id;
    m_active = id;
    m_config->setGpsIntegration(id.isEmpty() ? QStringLiteral("none") : id);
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

    const qint64 left = m_sinceStop.isValid() ? m_cooldownMs - m_sinceStop.elapsed() : 0;
    if (left > 0) {
        qCInfo(lcRaceBox) << "Starting GPS integration" << id << "in" << left << "ms (link teardown)";
        m_startTimer.start(int(left));
        return;
    }
    startProvider();
}

void GpsIntegrationManager::startProvider()
{
    if (!m_provider)
        return;
    qCInfo(lcRaceBox) << "Starting GPS integration" << m_active;
    m_providerStarted = true;
    m_provider->start();
}

void GpsIntegrationManager::setStatusText(const QString &text)
{
    if (m_statusText == text)
        return;
    m_statusText = text;
    emit statusTextChanged();
}
