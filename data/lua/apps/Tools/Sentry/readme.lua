local caps, dev = ...

local noise = dev.mic
    and "Noise: the microphone listens. Threshold is the peak level (50 to 32767) a sound has to reach; Level test shows the live peak next to it, so you can pick a number above the room's quiet level."
    or  "Noise: this device has no microphone."
if dev.mic_kind == "usb" then
    noise = noise .. " This device has no microphone of its own: noise watching takes a USB microphone (plug one in while USB host mode runs; USB Host offers its driver, USB microphone, the first time)."
elseif dev.mic and dev.usb_mic then
    noise = noise .. " A USB microphone works too: while one is attached, it is the one that listens."
end
if dev.usb_mic then
    noise = noise .. " A USB microphone unplugged while armed stops the listening until the microphone opens again (tried every 5 seconds)."
end

local power
if not dev.outside_power then
    power = "Power: not available; this device or its firmware cannot tell whether it is plugged in."
else
    power = "Power: fires within about 20 seconds after the device is unplugged from its charger or computer. It arms once the device is plugged in; until then the armed screen says to plug it in."
    if dev.outside_power == "learning" then
        power = power .. " This device still has to learn once what plugged in looks like: leave it plugged into a computer for a minute, or into a charger when its battery is below about 70%."
    end
end

return { body = table.concat({
    "Watches the device while you are away and sounds an alarm, messages one contact, or both, when something happens.",
    "Triggers. Each has its own page: whether it is watched, Alarm on or off, Message on or off, and the message text.",
    noise,
    "Movement: after arming, a GPS fix takes the start position; every check after that compares the position with it, and the trigger fires past the distance you set.",
    power,
    "Touch: the first touch on the screen or key or trackball press fires the trigger. With a Grace period set, it starts that many seconds instead: enter the disarm code within them, or the trigger fires.",
    "Messages go as a direct message to the contact chosen under Send to, from the contact list of the radio protocol in use (MeshCore or MT-Lite). Add details puts the noise level, the distance and position, and the time after the text. A trigger fires at most once per Wait between messages. Choosing a contact is optional: without one, nothing is sent and the alarm, the notification and the log work the same.",
    "Log keeps the last 200 events or so, through restarts: when Sentry was armed and disarmed, each trigger with what it did, and whether its message went out. The newest is on top; Clear log deletes them all. The file is L:/sentry_log.txt.",
    "Arm starts the arming delay, then the watch. The app watches only while its screen is open (the screen may go dark); leaving the app disarms it. If the touch trigger is on and the app is closed with the home chord while armed, the touch message is sent as it closes.",
    "Disarm code: set one under Disarm code. Without a code, Disarm is a plain button anyone can press.",
    "The alarm plays a siren at full volume and restores the volume afterwards. While the microphone listens, other sounds are muted.",
}, "\n\n") }
