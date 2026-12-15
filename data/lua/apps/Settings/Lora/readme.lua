return { body = [[
Chooses which LoRa protocol runs the radio. Exactly one protocol runs at a time.

- MeshCore comes preinstalled and is the default.
- Other protocols are downloads from the App Library's Protocols category. They install to internal flash (recommended) or the SD card - a card-hosted protocol needs the card in place, otherwise the radio stays off; installing one offers its apps too.
- No radio runs the device with the LoRa chip switched off. Everything except mesh traffic works - useful for testing, and it is how the device runs if no protocol is installed.
- Selecting a protocol here saves the choice and switches to it at once, no restart. Open apps close and music stops, as when a game starts; a card shows for a few seconds, then this page opens again and says how the switch went. Packets that arrive during the switch are lost, and a message still waiting for its delivery report when you switch gets none.
- A protocol that cannot run (not installed, built for another firmware, failed to start) leaves the radio off and says why in the notifications; your saved choice stays what it was.
- The phone link (Bluetooth: MeshCore app link) needs MeshCore: switching LoRa away from MeshCore stops it, and it starts again when MeshCore runs.

Each protocol's apps live in its own launcher category (Meshcore, MTLite): its Messenger plus its Radio, Notifications and Identity settings. A protocol's Messenger runs only under its own protocol - opening it under another shows a notice, and MeshCore's Radio and Identity settings do the same. MTLite's settings work under any protocol - saved values apply when MTLite next runs. The Map and the Packets monitor work under every protocol.

Your selection runs at every start. If the selected protocol's installed files are missing or unreadable, the device starts with the radio off and posts a notification saying so - nothing is substituted.

Bluetooth is a second, independent protocol slot - BLE and LoRa are different radios, so they run side by side. It has its own app: Settings > Ble.

Antenna (boards with a switch, today the T-Display P4): the radio uses the internal antenna or the MMCX connector. Switching to the connector takes two taps - fit an antenna first, since transmitting into an empty connector loads the amplifier with nothing. Back to internal is one tap. The choice applies at once and persists.]] }
