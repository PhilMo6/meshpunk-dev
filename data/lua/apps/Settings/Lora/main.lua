-- Settings/Lora — choose which LoRa protocol runs the radio.
-- Protocols are installable packages (MeshCore ships preinstalled; others
-- come from the App Library's Protocols category) living in
-- <drive>:/meshpunk/lora_protos/<id>/; "none" runs with the LoRa chip parked
-- (no protocol at all). The choice is the firmware lora_protocol pref. A tap
-- switches at once, with the Lua session down: open apps close and music
-- stops (as for a game), a card shows while it runs, and this page opens
-- again with the result (lib/protopick last_switch). A choice that cannot
-- run leaves the radio off with a bell notice and is not saved; at a start
-- the saved choice runs, or the radio stays off with a bell notice.
-- Needs firmware whose LoRa slot switches without a restart (LoRa ABI 5:
-- the catalog entry's requires).
local lvgl  = require("lvgl")
local apps  = require("lib/apps")
local nav   = require("lib/nav")
local theme = require("lib/theme")
local protopick = require("lib/protopick")

local root = apps.new_root()
root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES(), pad_all = 0, border_width = 0, bg_opa = 0 }
root:clear_flag(lvgl.FLAG.SCROLLABLE)

theme.show_background()

local content = root:Object {
    flex = { flex_direction = "row", flex_wrap = "wrap" },
    w = lvgl.HOR_RES(), h = lvgl.VER_RES(),
    border_width = 0, pad_all = 6, bg_opa = 0,
}
nav.replace(content)

content:Label { text = "LoRa Protocol", w = lvgl.PCT(70), h = 26 }
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }

local lora_rec = protopick.slot("lora")

-- The switch that ended the last session, when this page asked for it.
local result = ""
local sw = protopick.last_switch()
if sw and sw.slot == "lora" then
    result = sw.ok and ("Switched to " .. sw.id)
        or (sw.id .. " not running: " .. sw.reason .. " - radio off")
end
local status = content:Label { text = result, w = lvgl.PCT(100) }

content:Label { text = "Running now: " .. lora_rec.active, w = lvgl.PCT(100), h = 16 }

-- One row per installed protocol package, then the off row: the LoRa chip
-- parked (everything except radio traffic works; protocol apps show their
-- protocol notice). A tap saves the choice and switches.
protopick.section(content, "lora", {
    title = "-- Protocol --",
    off_label = "none (no radio)",
    status = status,
})

-- What a switch takes down with it: the session, and a protocol of another
-- slot that needs the running one (the phone link needs MeshCore).
local notes = "A switch closes open apps and stops music, as a game does, and takes a few seconds: packets that arrive meanwhile are lost, and a message still waiting for its delivery report gets none."
for _, s in ipairs(_proto_slots()) do
    local dep = s.needs and s.needs:match("^lora:([%w_]+)")
    if dep and s.running then
        notes = notes .. " " .. s.label .. " runs " .. s.active .. ", which needs " .. dep
            .. ": it stops when LoRa leaves " .. dep .. " and starts again when " .. dep .. " runs."
    end
end
content:Label { text = notes, w = lvgl.PCT(100) }

-- ── Antenna (boards with a switch: _device_caps().antenna_switch) ───────────
-- T-Display P4: the internal antenna or the MMCX connector. Switching to the
-- connector is two-tap arm/confirm (Settings/Power's pattern): a transmit
-- into an empty connector loads the PA with nothing, so an antenna goes on
-- first. Back to internal is one tap. The choice applies at once and
-- persists; _radio_antenna refuses, with a reason, while a send is on the
-- air.
local caps = _device_caps and _device_caps() or {}
if caps.antenna_switch and _radio_antenna then
    content:Label { text = "-- Antenna --", w = lvgl.PCT(100), h = 16 }
    local external = _radio_antenna()
    local ant_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local ant_lbl = ant_btn:Label { align = lvgl.ALIGN.LEFT_MID }
    local ARM_MS = 8000
    local armed = false
    local arm_timer = nil

    local function ant_text()
        if armed then return "Tap again to switch to the MMCX antenna" end
        if external then return "Antenna: External (MMCX)" end
        return "Antenna: Internal"
    end

    local function disarm()
        armed = false
        if arm_timer then arm_timer:delete(); arm_timer = nil end
        ant_lbl.text = ant_text()
    end

    local function apply(want)
        local ok, now, why = _radio_antenna(want)
        external = now
        if ok then
            status.text = want and "External antenna (MMCX) selected" or "Internal antenna selected"
        else
            status.text = "Not switched: " .. (why or "")
        end
        disarm()
    end

    ant_btn:onClicked(function()
        if external then
            apply(false)
            return
        end
        if not armed then
            armed = true
            ant_lbl.text = ant_text()
            status.text = "Fit an antenna on the MMCX first, then tap again"
            arm_timer = apps.add_timer { period = ARM_MS, cb = function(t)
                t:delete()
                arm_timer = nil
                disarm()
                status.text = ""
            end }
            return
        end
        apply(true)
    end)
    ant_lbl.text = ant_text()
end

content:Label {
    text = "Protocols install from the App Library (Protocols). Your selection runs at every start; a selected protocol that cannot run leaves the radio off and says so in the notifications. Bluetooth is a separate slot - see Settings > Ble.",
    w = lvgl.PCT(100),
}

back_btn:onClicked(function()
    apps.go_home()
end)

return root
