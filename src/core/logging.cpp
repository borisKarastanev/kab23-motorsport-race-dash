#include "src/core/logging.h"

Q_LOGGING_CATEGORY(lcApp,     "dash.app")
Q_LOGGING_CATEGORY(lcCan,     "dash.can")
Q_LOGGING_CATEGORY(lcRaceBox, "dash.racebox")
// Info by default: the bridge's per-retry chatter is debug-level, and the
// Device Log records debug messages too. Enable with
// QT_LOGGING_RULES="dash.analog.debug=true".
Q_LOGGING_CATEGORY(lcAnalog,  "dash.analog", QtInfoMsg)
Q_LOGGING_CATEGORY(lcUplink,  "dash.uplink")
Q_LOGGING_CATEGORY(lcSpool,   "dash.uplink.spool")
Q_LOGGING_CATEGORY(lcCloud,   "dash.uplink.mqtt")
