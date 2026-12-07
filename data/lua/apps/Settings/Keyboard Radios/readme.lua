return { body = [[
Chooses the protocol each radio in the keyboard dock runs. The keyboard carries three radios of its own, separate from the device's LoRa, Bluetooth and WiFi radios:
- CC1101 - a sub-GHz radio.
- nRF24 - a 2.4 GHz radio.
- NFC - an NFC reader (13.56 MHz).

Each one is its own protocol slot, like LoRa (Settings > Lora), Bluetooth (Settings > Ble) and WiFi (Settings > Wifi).

- Protocols for these radios are downloads from the App Library. A radio with none installed shows "Get protocols in the App Library" above its off row.
- Picking a row applies at once, no restart, and the choice is kept across restarts. The none row switches that radio off; a radio stays off until a protocol is picked for it.
- If a protocol you pick is refused or does not start, the line under that radio's heading says why. When a saved protocol does not start as the device starts, a notification says why.
- "chip not found" means that radio did not answer when the device started, for example because the keyboard was not docked. The saved choice is kept for a start where the chip answers.
- The device looks for the keyboard's radios once, when it starts: a keyboard docked after that is seen at the next restart.]] }
