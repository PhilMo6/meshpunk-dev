return {
    title   = "SD card wear protection",
    section = "Guide",
    order   = 72,
    body    = [[
SD wear protection (Settings > Meshpunk) lowers how often the SD card is written. Cheap cards without their own wear leveling wear out where the same spots are rewritten again and again; a high-endurance card does not need this.

When it is on:

- Received messages and their routing records wait in memory and are saved together, when 16 messages are waiting or when the oldest has waited the save time.
- Contact updates from adverts are saved once per save time.
- The save time is 10 minutes unless you change it (1 to 60 minutes, same screen).

It holds about 14 KB of memory while it runs; the setting shows the exact number of bytes on your device. Switching it off saves everything waiting and gives the memory back at once. Switching it on takes effect after a restart, and only while mesh storage is on the SD card.

Power off, restart, firmware updates, standby, game launches and USB drive mode save the waiting messages first. If the device crashes, loses power or is reflashed, the messages still waiting are missing from the history afterwards. They were still shown and alerted when they arrived.]],
}
