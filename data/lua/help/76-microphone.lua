local caps, dev = ...

-- Only devices with a microphone, or whose firmware takes a USB one on a
-- board without one (mic_kind "usb"), get this page.
if not dev.mic then return nil end

local own = dev.mic_kind ~= "usb"

local body = (own and [[
The device has a microphone.]] or [[
The device has no microphone of its own, but it takes a USB microphone (a desk microphone, a headset, a webcam's microphone): plug one in while USB host mode runs, and install its driver, USB microphone, when Tools > USB Host offers it.]]) .. [[ Tools > Recorder records it into WAV files (16 kHz, mono) in meshpunk/recordings on the SD card, or another folder you pick, and plays them back; the files also open on a PC.

While a recording runs, sound is muted: notification melodies and music wait until it stops. A recording keeps going when you leave the app; the home screen shows it with an X that stops and saves it.
]]

if own and dev.usb_mic then
    body = body .. [[

A USB microphone works too (a desk microphone, a headset, a webcam's microphone): plug it in while USB host mode runs, and install its driver, USB microphone, when Tools > USB Host offers it. While it is attached, every recording takes it, in every app; unplugged, the microphone chosen before is taken again, and a recording running on it ends, saved (as it does when the microphone's stream fails; the Recorder says why). While it records, a USB audio adapter is silent, as every other sound is. While it is attached, the Mic button in Recorder and Voice to Text picks between it (USB) and the device's own microphone.
]]
end

if dev.plugin then
    body = body .. [[

Voice to Text, from the App Library (Tools), turns speech into text: hold ]] ..
        (caps.mic_key and "the mic key" or "its Talk button") ..
        [[, speak, let go, and the text appears in its box a few seconds later. While it runs in the background,]] ..
        (caps.mic_key and [[ the mic key types speech into the text box selected in any app (or onto the clipboard when none is), and]] or "") ..
        [[ Messenger's message box has Insert voice text in its hold menu. The App Library installs it with its 13.8 MB speech model, on the SD card; the app's help page has the details.
]]
end

return {
    title   = "Microphone",
    section = "Guide",
    order   = 76,
    body    = body,
}
