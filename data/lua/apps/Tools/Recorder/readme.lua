local caps, dev = ...

if not dev.mic then
    return { body = [[
Records from the microphone. This device has none, so the app only says so.]] }
end

local own = dev.mic_kind ~= "usb"      -- the board has a microphone of its own

local body = [[
Records from the microphone into WAV files (16 kHz, mono) that play back on the device and open on a PC.
]]

if not own then
    body = body .. [[

This device has no microphone of its own: it records from a USB microphone. Plug one in while USB host mode runs, and install its driver (USB microphone) when USB Host offers it.
]]
end

body = body .. [[

Record starts and Stop ends a recording. The time, a live level bar (red when the sound is too loud) and the gain sit above it; the gain is remembered. Sound is muted only while recording: notification melodies and music wait until the recording stops.

Recordings go to meshpunk/recordings on the SD card. Change picks another folder, on the SD card, a USB drive or the internal storage; the line under it shows how much recording time is left there. A recording stops on its own, saved, when the storage is nearly full.

Files are named by date and time, like 2026-11-12_104105.wav, once the device clock has been set (GPS, the mesh or WiFi); before that they are rec_001.wav and up.

Recordings lists the files in the folder, newest first. Selecting one opens the player: play and pause, 10 s back and forward, Rename and Delete.

Leaving the app keeps a recording going: the home screen shows a row with its time, and that row's X stops and saves it. Opening the Recorder again shows it running. Starting a game module ends a recording; the file keeps everything up to the last 5 seconds before that.
]]

if own and dev.usb_mic then
    body = body .. [[

A USB microphone works too: plug it in while USB host mode runs (USB Host offers its driver, USB microphone, the first time). While it is attached, recordings take it; unplugged, the microphone chosen before is taken again. Unplugging it during a recording, or a fault in its stream, ends the recording, saved with everything recorded until then, and the Recorder says why.
]]
end

body = body .. [[

With more than one microphone to choose from (the T-Deck has two, and a USB microphone adds one), the Mic button picks the one recordings take, in every app until the device restarts. The gain steps 6 dB at a time on the device's own microphone; on a USB microphone the 8 steps spread over the microphone's own volume range, shown as 0 of 7 to 7 of 7.
]]

return { body = body }
