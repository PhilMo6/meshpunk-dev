local caps, dev = ...
local p4 = dev.name == "tdisplay_p4"
-- Firmware level 17: several devices at once and hubs on every board, USB
-- cameras on the ESP32-S3 boards, the T-Display P4's driver downloads, the
-- webcam driver as a download (on the T-Display P4 it comes with the
-- device) and the driver offer in Tools > USB Host.
local fw17 = (dev.fw_api or 0) >= 17

local body = (p4 or fw17) and [[
The device can act as a USB host, so you can plug accessories into it: an audio adapter, a keyboard, a mouse, a gamepad, a thumb drive or a webcam.
]] or [[
The device can act as a USB host, so you can plug accessories into it: an audio adapter, a keyboard, a mouse, a gamepad, or a thumb drive.
]]

if p4 then
    body = body .. [[

POWER
Plug accessories into the USB-A socket. It supplies 5 V to the accessory whenever the device itself is powered through either USB-C port - a charger, a power bank or a PC. On battery alone the socket is unpowered: plug a charger or power bank into either USB-C port and it comes on.

WHAT YOU NEED
Keyboards, mice, gamepads and thumb drives with a USB-A plug go straight into the socket. A USB-C accessory needs a USB-A to USB-C cable or adapter.
]]
elseif dev.usb_power then
    body = body .. [[

POWER
This device powers the accessory itself. While host mode is on, the USB-C port supplies 5 V as soon as an accessory is plugged in, and turns it off again when the accessory is unplugged, when host mode stops, and while the device is in standby. The accessory runs from the device's battery.

While host mode is on the port only gives power, so a USB-C charger plugged into it does not charge the device. Stop host mode to charge.

WHAT YOU NEED
A USB-C accessory plugs straight in. For one with a USB-A plug - most keyboards, mice, gamepads and thumb drives - use a plain USB-C OTG adapter: a USB-C plug on one end, a USB-A socket on the other. Any generic one works.

For headphones or speakers, a USB-C to 3.5mm adapter with a DAC chip inside plugs straight in and appears to the device as a USB audio device.
]]
else
    body = body .. [[

POWER COMES FIRST
The device does not supply power over USB, so the accessory has to get power from somewhere else. If nothing happens when you plug something in, this is almost always the reason.

WHAT TO BUY
Two kinds of adapter cover everything. Any generic one of either kind works - there is nothing special about a particular brand.

For a keyboard, mouse, gamepad or thumb drive:
A USB-C OTG splitter Y-cable with PD. It has three ends - a USB-C plug into the device, a USB-A socket for your accessory, and a second USB-C socket for a charger or power bank. Search terms are "USB-C OTG splitter" and "PD"; the common ones handle 100W charging and USB 2.0 accessories at up to 480Mbps, and need no drivers.

Plug the charger in as well as the accessory. That is the part people miss - a plain OTG adapter with no power input does nothing here.

For headphones or speakers:
A USB-C to 3.5mm adapter that also has a USB-C charging port - sold as a 2-in-1 audio and charge adapter, usually with PD up to 60W. These have a DAC chip inside and appear to the device as a USB audio device. They do not carry data, which is fine: audio and power are all they need to do. This kind does not need the OTG Y-cable, because it brings its own charging port.

An accessory with its own power supply or battery works without any adapter.
]]
end

if fw17 then
    body = body .. [[

HUBS
Several accessories work at once through a USB hub; Tools > USB Host lists each device with the driver serving it. Use a hub with its own power supply: a hub that loses power drops every device on it.

Each driver serves one device at a time, so a second keyboard or a second gamepad gets no driver until the first one is unplugged. Some accessories carry more than one kind, such as a gamepad dongle with a keyboard part: plug the keyboard in first, or the dongle may take the keyboard driver.
]]
    if p4 then
        body = body .. [[

A full- or low-speed accessory behind a high-speed hub (a keyboard, mouse or gamepad, and most microphones and audio adapters) restarts host mode once at full speed: from then on every accessory works, at full speed, as on the boards with a full-speed port (a thumb drive reads at about 1 MB/s). Once every accessory is unplugged, the next one plugged straight into the device restarts host mode once more, at high speed. With no such accessory behind the hub, everything runs at high speed.
]]
    else
        body = body .. [[

This chip's USB has 8 channels. A hub takes two, a keyboard, a mouse or a display adapter two, most gamepads two or three, so a hub with two or three accessories fits. A device whose driver finds no free channel waits, and starts by itself when one is free. Some hubs bring devices of their own, such as a card reader or a network chip, and those take channels too: USB devices in Tools > USB Host switches them off and keeps them off.
]]
    end
elseif p4 then
    body = body .. [[

One accessory at a time; a USB hub between the device and the accessory is accepted.
]]
else
    body = body .. [[

USB hubs are not supported. The firmware recognises a hub and refuses it, so it is one accessory at a time.
]]
end

body = body .. [[

TURNING IT ON
Tools > USB Host, then Start. Press Stop when you are finished: host mode runs background tasks the whole time it is on, so leaving it off saves memory and battery.

WHAT WORKS
- Audio adapter: routes all device audio out over USB - music, app sounds and game audio alike.
- Gamepad: map it to controls for any game with the Games > Gamepad app.
- Mouse: moves an arrow on the screen, and the left button clicks what it points at. Push the arrow past the edge of the screen to scroll.
- Keyboard: types, and its keys work anywhere a built-in keyboard would. In a text field the arrow keys move the text cursor; Tab and Shift+Tab move to the next and previous item.
- Thumb drive: browsable as the U: drive in Tools > Files.
]]

if fw17 and p4 then
    body = body .. [[- Webcam: photos with Tools > Camera, QR codes with Tools > QR Scanner. Both apps and the webcam driver come with this device. A webcam needs the MJPEG format, which nearly every webcam has.
]]
elseif fw17 then
    body = body .. [[- Webcam: photos with the Camera app, QR codes with the QR Scanner app. Both are in the App Library, which installs the webcam driver with them. A webcam needs the MJPEG format, which nearly every webcam has.
]]
elseif p4 then
    body = body .. [[- Webcam: photos with Tools > Camera, from the App Library. It needs the MJPEG format, which nearly every webcam has.
]]
end
if fw17 then
    body = body .. [[- Monitor: the device's screen, apps and games alike, on a monitor behind a USB 2.0 display adapter with a DisplayLink DL-1x0 or DL-1x5 chip (older USB to DVI and USB to VGA adapters; newer DisplayLink chips do not work). Its driver, USB display, is in the App Library. The monitor's own mode is used; Options in the USB drivers list of Tools > USB Host picks another.
]]
end
if fw17 and not p4 then
    body = body .. [[

This chip's USB runs at full speed, so a webcam offers only its smaller picture sizes, and some webcams send only uncompressed pictures at that speed, which the Camera app cannot use. Plugging a webcam in restarts host mode once, and the other accessories connect again; a webcam and an audio adapter do not work at the same time.
]]
end

if p4 and not fw17 then
    body = body .. [[

The keyboard, audio adapter and thumb drive drivers are built in. The gamepad, mouse and link cable need drivers from the App Library, which has no builds for this board yet.
]]
elseif fw17 then
    body = body .. [[

DRIVERS
The keyboard, audio adapter and thumb drive drivers are part of the firmware. The gamepad, mouse, link cable, webcam and display adapter drivers are downloads from the App Library: an app that needs one installs it along with the app, and when an accessory is plugged in whose driver is missing, Tools > USB Host offers to install it (WiFi must be on), on the internal drive or the SD card as you pick; the accessory then works without being plugged in again. It offers the update the same way when the installed driver is an older version that no longer serves the accessory. USB drivers in that app lists the installed drivers and the ones in the App Library.
]]
else
    body = body .. [[

Drivers for the gamepad, mouse and link cable download automatically from the App Library the first time they are needed.
]]
end

if not caps.keyboard then
    local audio = (dev.audio == "i2s") and "an audio adapter adds headphones"
                                       or  "an audio adapter is how you get music and game sound out"
    body = body .. [[

ON THIS DEVICE
A USB keyboard unlocks the keyboard shortcuts listed in the Guide tab and types anywhere the on-screen keyboard would. A gamepad is the comfortable way to play the emulators, and ]] .. audio .. [[.
]]
end

body = body .. [[

BLUETOOTH KEYBOARDS, MICE AND GAMEPADS
Bluetooth LE ones work without a cable: get Bluetooth Input from the App Library (Protocols), switch Bluetooth to it in Settings > Ble, and pair the device in Tools > Bluetooth Devices. While it runs the MeshCore phone link is off - only one Bluetooth protocol runs at a time. Map a Bluetooth gamepad in the Gamepad app; remove a paired device in Bluetooth Devices or in Settings > Ble.]] .. (p4 and " This device holds 3 at once." or " This device holds 4 at once.") .. [[


NOT THE SAME AS USB DRIVE
Tools > USB Drive is the opposite arrangement: the device plugs into a PC and appears as a removable drive, and the PC supplies the power.]]

if p4 then
    body = body .. [[ Use the OTG USB-C port for it, not the serial one. The two modes take turns on the port: stop one before starting the other.]]
else
    body = body .. [[ Only one of the two can own the USB port, so after a USB Drive session the device needs a reboot before host mode will work again.]]
end

return {
    title   = "USB accessories",
    section = "Guide",
    order   = 75,
    body    = body,
}
