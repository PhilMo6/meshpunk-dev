local caps, dev = ...
local p4 = dev.name == "tdisplay_p4"
-- Firmware level 17: several devices at once and hubs on every board, USB
-- cameras on the ESP32-S3 boards, the T-Display P4's driver downloads, the
-- webcam driver as a download (on the T-Display P4 it comes with the
-- device) and this app's driver offer. dev.usb_mic: the firmware takes USB
-- microphones (the USB microphone driver, a download).
local fw17 = (dev.fw_api or 0) >= 17

local body = [[
Runs the device as a USB host so you can plug accessories into it.
]]

if p4 then
    body = body .. [[

POWER
Plug accessories into the USB-A socket. It supplies 5 V to the accessory whenever the device itself is powered through either USB-C port - a charger, a power bank or a PC. On battery alone the socket is unpowered: plug a charger or power bank into either USB-C port and it comes on. Accessories with a USB-A plug go straight in; a USB-C accessory needs a USB-A to USB-C cable or adapter. The USB accessories page in the guide has the details.
]]
elseif dev.usb_power then
    body = body .. [[

POWER
This device powers the accessory from its USB-C port while host mode is on: 5 V turns on when an accessory is plugged in, and off when it is unplugged, when you press Stop, and in standby. A USB-C accessory plugs straight in; one with a USB-A plug needs a plain USB-C OTG adapter.

While host mode is on, a USB-C charger plugged into the port does not charge the device - press Stop to charge. The USB accessories page in the guide has the details.
]]
else
    body = body .. [[

POWER COMES FIRST
The device does not supply power over USB. If nothing happens when you plug something in, that is almost always the reason.

For a keyboard, mouse, gamepad or thumb drive, use a USB-C OTG splitter Y-cable with PD: a USB-C plug into the device, a USB-A socket for the accessory, and a second USB-C socket for a charger or power bank. Plug the charger in as well as the accessory - a plain OTG adapter with no power input does nothing here.

For headphones, use a USB-C to 3.5mm adapter that also has a USB-C charging port. Those bring their own power, so they need no OTG cable.

Any generic adapter of either kind works. The USB accessories page in the guide covers what to look for.
]]
end

if fw17 then
    body = body .. [[

HUBS
Several accessories work at once through a USB hub, and the list shows one line per device with the driver serving it. Use a hub with its own power supply: a hub that loses power drops every device on it.

Each driver serves one device at a time, so a second keyboard or a second gamepad gets no driver until the first one is unplugged. The thumb drive driver passes over a card reader with no card in it, such as one built into a hub. Some accessories carry more than one kind, such as a gamepad dongle with a keyboard part: plug the keyboard in first, or the dongle may take the keyboard driver.
]]
    if p4 then
        body = body .. [[

A full- or low-speed accessory behind a high-speed hub (a keyboard, mouse or gamepad, and most USB microphones and audio adapters) restarts host mode once at full speed (the list empties and fills again): from then on every accessory works, webcams, audio adapters and microphones too, at full speed (a thumb drive reads at about 1 MB/s). Once every accessory is unplugged, the next one plugged straight into the device restarts host mode once more, at high speed. With no such accessory behind the hub, everything runs at high speed.
]]
    else
        body = body .. [[

This chip's USB has 8 channels. A hub takes two, and each device one plus one for each connection its driver uses: a keyboard or a mouse takes two, most gamepads two or three. So a hub with two or three accessories fits. A device whose driver finds no free channel waits, and starts by itself when one is free.

Plugging in a webcam restarts host mode once to make room for its pictures, and the other accessories connect again. A webcam and an audio adapter do not work at the same time.
]]
    end
    body = body .. [[

USB devices lists every attached device, how many USB channels are in use, and which device waits for one. Switch off, on a device behind a hub, frees the channels it takes and keeps the device off: some hubs bring devices of their own, such as a card reader or a network chip, and those take channels too. A device on the Kept off list is switched off again every time it connects. Switch back on takes it off the list and restarts host mode.
]]
elseif p4 then
    body = body .. [[

One accessory at a time; a USB hub between the device and the accessory is accepted.
]]
else
    body = body .. [[

USB hubs are not supported: the firmware recognises a hub and refuses it, so it is one accessory at a time.
]]
end

body = body .. [[

USING IT
Press Start to begin, and Stop when you are finished. Host mode runs background tasks the whole time it is on, so leaving it off saves memory and battery.

WHAT WORKS
- Audio adapter: routes all device audio out over USB - music, app sounds and game audio alike.
- Gamepad: map it to controls for any game with the Games > Gamepad app.
- Mouse: moves the highlight, click selects.
- Keyboard: types, and its keys work anywhere a built-in keyboard would.
- Thumb drive: browsable as the U: drive in Tools > Files.
]]

if fw17 and p4 then
    body = body .. [[- Webcam: photos with Tools > Camera, QR codes with Tools > QR Scanner. Both apps and the webcam driver come with this device.
]]
elseif fw17 then
    body = body .. [[- Webcam: photos with the Camera app, QR codes with the QR Scanner app. Both are in the App Library, which installs the webcam driver with them.
]]
elseif p4 then
    body = body .. [[- Webcam: photos with Tools > Camera, from the App Library.
]]
end

if dev.usb_mic then
    body = body .. [[- Microphone (a desk microphone, a headset, a webcam's microphone): while it is attached, recordings in Recorder, Voice to Text and Sentry take it. Its driver, USB microphone, is in the App Library. A headset's earphones are an audio adapter, served at the same time.
]]
end

if fw17 then
    body = body .. [[- Monitor: a USB 2.0 display adapter with a DisplayLink DL-1x0 or DL-1x5 chip shows the device's screen on a monitor, apps and games alike. Its driver, USB display, is in the App Library.
]]
end

if p4 and not fw17 then
    body = body .. [[

The keyboard, audio adapter and thumb drive drivers are built in. The gamepad, mouse and link cable need drivers from the App Library, which has no builds for this board yet.]]
elseif fw17 then
    body = body .. [[

DRIVERS
The keyboard, audio adapter and thumb drive drivers are part of the firmware. The gamepad, mouse, link cable, webcam and display adapter drivers]] ..
        (dev.usb_mic and [[, and the USB microphone driver,]] or "") .. [[ are downloads from the App Library. An app that needs one installs it along with the app. When an accessory is plugged in whose driver is missing, an "Install driver" button appears under the device list (WiFi must be on): press it and pick where the driver goes, the internal drive (recommended: it loads without the SD card) or the SD card, and the accessory works without being plugged in again. Cancel installs nothing. When its driver is installed in an older version that no longer serves it, the button offers the update ("Update driver") instead. USB drivers lists the installed drivers and the ones in the App Library; a driver removed or disabled there stops serving at the next plug. A driver that has settings shows an Options button there: pick a choice and it is saved, and applied at once when the driver is running and can take it; otherwise it takes effect the next time the device is plugged in or host mode starts.]]
else
    body = body .. [[

Drivers for the gamepad, mouse and link cable download automatically from the App Library the first time they are needed.]]
end

if not caps.keyboard then
    local audio = (dev.audio == "i2s") and "an audio adapter adds headphones"
                                       or  "an audio adapter is how you get music and game sound out"
    body = body .. [[

On this device a USB keyboard also unlocks the keyboard shortcuts listed in the Guide tab, a gamepad is the comfortable way to play the emulators, and ]] .. audio .. [[.]]
end

body = body .. [[

Tools > USB Drive is the opposite arrangement - the device plugs into a PC and the PC supplies the power.]]

if p4 then
    body = body .. [[ Use the OTG USB-C port for it, not the serial one. The two modes take turns on the port: stop one before starting the other.]]
else
    body = body .. [[ Only one of the two can own the USB port, so after a USB Drive session the device needs a reboot before host mode will work again.]]
end

return { body = body }
