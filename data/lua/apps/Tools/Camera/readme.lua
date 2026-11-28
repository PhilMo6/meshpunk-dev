local caps, dev = ...
local p4 = dev.name == "tdisplay_p4"
-- dev.camera (lib/helpdocs, from _device_caps().camera): a sensor's name
-- ("ov2710") for a built-in camera, "usb" for USB cameras only.
local sensor = dev.camera ~= nil and dev.camera ~= "usb"

local paras = {}
local function add(text) paras[#paras + 1] = text end

add("Takes photos with the device's camera, or with a USB camera, and saves them as JPEG files that open on a PC.")

add("The picture in the middle is the viewfinder: what the camera sees, upright when the device is held with its screen upright. Photo saves what the camera sees at that moment. The line under the button then shows the file's name and size.")

add("Photos go to meshpunk/photos on the SD card. They are named by date and time, like 2026-11-23_142530.jpg, once the device clock has been set (GPS, the mesh or WiFi); before that they are photo_001.jpg and up. Tools > Images shows them on the device.")

local usb = "A USB camera needs the MJPEG format, which nearly every webcam has. The USB accessories page of this guide covers cables and power."
if sensor then
    add("Source switches between the built-in camera and a USB camera (a webcam). Choosing USB turns USB host mode on if it is off and waits until a camera is plugged in; a USB camera that is unplugged while in use is waited for the same way. When the app closes it turns host mode off again, if it was the one that turned it on. " .. usb)
    add("A USB camera works through the webcam driver, which this device comes with. Tools > USB Host lists it under USB drivers.")
else
    add("This device has no camera of its own, so the app uses a USB camera (a webcam). It turns USB host mode on if it is off and waits until a camera is plugged in; a camera that is unplugged while in use is waited for the same way. When the app closes it turns host mode off again, if it was the one that turned it on. " .. usb)
    add("A USB camera works through the webcam driver, which the App Library installs with this app. If the driver has been removed, the app says so: Tools > USB Host, under USB drivers, installs it again.")
end

if p4 then
    add("While a keyboard, mouse or gamepad is connected through a USB hub, a USB camera does not work. With every accessory unplugged, a camera that is plugged in works: host mode restarts once for it.")
else
    add("This chip's USB runs at full speed, so a webcam offers only its smaller picture sizes here (for example up to 800x600), and some webcams send only uncompressed pictures at that speed, which the app cannot use: it then says the camera has no picture size this device can use. Plugging in the camera restarts USB host mode once, and other USB accessories connect again; a webcam and a USB audio adapter do not work at the same time.")
end

if sensor then
    add("Picture size steps through the camera's sizes, and the choice is remembered for each camera. For the built-in camera the largest size is everything it sees, and a smaller size is a part of that view. A USB camera shows the same view at every size.")
    add("In a dark room the built-in camera's pictures come out dark and grainy: it has no light of its own.")
else
    add("Picture size steps through the camera's sizes, and the choice is remembered for each camera. A USB camera shows the same view at every size.")
end

add("The camera is on only while this app is open. The screen stays on while the app is open, whatever the screen timeout is set to.")

return { body = table.concat(paras, "\n\n") .. "\n" }
