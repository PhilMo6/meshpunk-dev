-- LoRa protocols: installable protocol packages, the picker, per-protocol apps.

local body = [[
The LoRa radio protocol is not part of the firmware - it is an installable package. MeshCore ships preinstalled as the default; other protocols (like MTLite, the Meshtastic-compatible protocol) install from the App Library.

GETTING A PROTOCOL
The App Library's Protocols category lists every protocol like an app, with its version and description. Installing one asks where it goes - internal flash is recommended because it loads even without the SD card; a protocol on the card needs the card in place, or the radio stays off (with a notification). It then offers to download its apps (Messenger, Radio, Notifications, Identity) - say yes and they arrive one after another, each with its own progress. Nothing about protocols ever installs in the background: picking a protocol app whose protocol is missing asks first whether to download the protocol, then installs it before the app.

CHOOSING THE PROTOCOL
Settings > Lora lists every installed protocol plus "none". A tap saves your choice and switches to it at once - no restart. Open apps close and music stops, as when a game starts; a card shows for a few seconds, then Settings > Lora opens again and says how the switch went. Packets that arrive during those seconds are lost, and a message still waiting for its delivery report gets none. Your choice runs at every start.

If a protocol cannot run (not installed, built for another firmware, failed to start), the radio stays off and a notification says why. Nothing is substituted silently - install or update the protocol, or pick another one; a choice that could not run is not saved.

"None" is a real choice: the LoRa chip is parked. Everything except radio traffic works.

PER-PROTOCOL APPS
Each protocol keeps its apps in its own launcher category: its Messenger plus its Radio, Notifications and Identity settings. An app that needs a protocol you have not installed shows that in the App Library and offers the protocol download when you pick it.

The master alert switches (sound and keyboard blink) cover every protocol and stay in Settings > Alerts. The Map, Packets and the topbar unread counter work under every protocol.

BLUETOOTH IS ITS OWN SLOT
BLE protocols are chosen separately in Settings > Ble. The MeshCore phone-app link is a BLE protocol that needs the MeshCore LoRa protocol running; picking it under another protocol is refused with the reason named. A switch of LoRa away from MeshCore stops it (a notification says so), and it starts again when MeshCore runs. Its state and settings are in Meshcore > Ble.

UPDATES
Protocol packages update through the App Library like apps do. The running protocol is the copy loaded when it started, so an update of it takes effect at the next restart - the update prompt offers it. An updated protocol that is not running loads when you pick it.
]]

return {
    title   = "LoRa protocols",
    section = "Guide",
    order   = 78,
    body    = body,
}
