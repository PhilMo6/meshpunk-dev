return { body = [[
MeshCore over Bluetooth.

The phone link carries your MeshCore mesh to the MeshCore phone app. It is one of the Bluetooth protocols: only one runs at a time, and Settings > Ble shows which. It needs the MeshCore LoRa protocol running.

- The state line says whether the phone link is on and a phone is connected, on and waiting for the app, or off, and what Bluetooth runs when it is off.
- Switch Bluetooth to the phone link shows while it is off. It stops whatever Bluetooth protocol runs (Bluetooth Input and its keyboards, mice and gamepads, for example) and starts the phone link. The choice is saved, the same as picking it in Settings > Ble.
- Ask for PIN on every reconnect makes the phone enter the pairing PIN again each time it connects. Leave it off unless you want that.
- Sync limit is how many of the newest messages per chat are sent to the app on a fresh connection; 0 sends everything. Lower it if the first sync after a busy stretch takes too long.

Paired phones are listed in Settings > Ble, with the other paired Bluetooth devices; remove one there.]] }
