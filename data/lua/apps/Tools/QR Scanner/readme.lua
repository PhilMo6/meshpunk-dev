local caps, dev = ...
-- dev.camera (lib/helpdocs, from _device_caps().camera): a sensor's name
-- ("ov2710") for a built-in camera, "usb" for USB cameras only.
local sensor = dev.camera ~= nil and dev.camera ~= "usb"

local paras = {}
local function add(text) paras[#paras + 1] = text end

add("Reads QR codes with the device's camera, or with a USB camera, and copies what they hold to the clipboard.")

add("Point the camera at a code. The app reads it as soon as the whole code is in the picture, sharp and lit: the text it holds appears on the right, with its length. The last code read stays there until another one is read, also when the camera moves away.")

add("Copy puts the text on the clipboard. Any app that pastes (the Messenger's input row, the Identity key field and others) then gets it, until something else is copied, a game module starts or the device restarts.")

if sensor then
    add("Source switches between the built-in camera and a USB camera (a webcam), as in Tools > Camera, whose guide page also covers what a USB camera needs.")
else
    add("This device has no camera of its own, so the app uses a USB camera (a webcam), as the Camera app from the App Library does. A webcam needs the MJPEG format, which nearly every webcam has; the USB accessories page of this guide covers cables and power. The App Library installs the webcam driver with this app. If the driver has been removed, the app says so: Tools > USB Host, under USB drivers, installs it again.")
end

add("Photo reads a code from a picture file instead: pick one (the picker starts in the Camera app's photo folder; JPEG, PNG, GIF and LVGL .bin pictures), and the app shows it and reads it. Opening a large photo takes a second or two. Camera goes back to the live view.")

add("Tips: hold the code so it fills a good part of the viewfinder; codes on a screen read best with the screen bright and the device not too close to it.")

if dev.mic then
    add("The app does not start while Voice to Text is loaded in the background (its row on the home screen): the X of that row unloads it.")
end

add("The camera is on only while this app is open, and the screen stays on while it is open.")

return { body = table.concat(paras, "\n\n") .. "\n" }
