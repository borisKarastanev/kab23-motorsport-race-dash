import QtQuick 2.15
import QtQuick.Layouts 1.15

// Settings → Integrations: one row per GPS integration, its name on the left
// and its own on/off toggle on the right. The rows come from
// gpsIntegrations.integrations, so a new integration gets a row here with no
// QML change.
//
// The toggles are exclusive but may all be off: switching one on switches the
// other off (GpsIntegrationManager runs one GPS at a time), and switching the
// running one off leaves none. Each row's state is bound to the manager, never
// flipped locally, so it always shows what is actually running.
Item {
    id: root

    ColumnLayout {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: 20
        spacing: 0

        Repeater {
            model: gpsIntegrations.integrations

            ToggleRow {
                required property var modelData

                label: modelData.name
                checked: gpsIntegrations.active === modelData.id
                onToggled: gpsIntegrations.setEnabled(modelData.id, !checked)
            }
        }
    }
}
