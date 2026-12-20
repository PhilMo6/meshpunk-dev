local lvgl   = require("lvgl")
local apps   = require("lib/apps")
local nav    = require("lib/nav")
local theme  = require("lib/theme")

local root = apps.new_root()
root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES(), pad_all = 0, border_width = 0, bg_opa = 0 }
root:clear_flag(lvgl.FLAG.SCROLLABLE)

-- Themed wallpaper behind this (lightweight) screen; containers below are transparent.
theme.show_background()

local content = root:Object {
    flex = { flex_direction = "row", flex_wrap = "wrap" },
    w = lvgl.HOR_RES(), h = lvgl.VER_RES(),
    border_width = 0, pad_all = 6, bg_opa = 0,
}
nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

-- Title
content:Label { text = "Power", w = lvgl.PCT(70), h = 26 }
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }

local status = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

-- ── Actions ─────────────────────────────────────────────────────────────────
-- Same semantics as the topbar battery drop-down: Standby is immediate,
-- Power off / Restart are two-tap arm/confirm. The C bindings defer the real
-- action to the top of loop(), so the farewell below stays painted.
-- Standby/Power off rows are guarded so the page still loads on firmware
-- without the bindings.
content:Label { text = "-- Actions --", w = lvgl.PCT(100), h = 16 }

local function farewell(text, fn)
    local f = lvgl.Object {
        w = lvgl.HOR_RES(), h = lvgl.VER_RES(), x = 0, y = 0,
        bg_color = "#000000", bg_opa = 255, border_width = 0, pad_all = 0,
    }
    f:clear_flag(lvgl.FLAG.SCROLLABLE)
    f:add_flag(lvgl.FLAG.CLICKABLE)   -- swallow taps on the way down
    f:Label { text = text, align = lvgl.ALIGN.CENTER }
    pcall(_obj_move_foreground, f)
    lvgl.Timer { period = 500, cb = function(t)
        t:delete()
        local ok, accepted = pcall(fn)
        if not ok or accepted == false then
            f:delete()
            status.text = "Unavailable: USB or link session active"
        end
    end }
end

local function wake_hint()
    local ok, caps = pcall(_input_caps)
    if ok and type(caps) == "table" and caps.trackball then
        return "Click trackball to wake"
    end
    return "Press USER to wake"
end

local off_lbl, restart_lbl
local armed = nil   -- "off" | "restart": tapped once, awaiting the confirm tap
local ARM_TIMEOUT_MS = 8000
local arm_timer = nil

-- The confirm tap must land within ARM_TIMEOUT_MS of the arming tap; after
-- that the labels revert and the next tap arms again instead of acting.
local function disarm()
    armed = nil
    if arm_timer then arm_timer:delete(); arm_timer = nil end
    if off_lbl then off_lbl:set({ text = "Power off" }) end
    if restart_lbl then restart_lbl:set({ text = "Restart" }) end
end

local function arm(which)
    disarm()
    armed = which
    arm_timer = apps.add_timer { period = ARM_TIMEOUT_MS, cb = function(t)
        t:delete()
        arm_timer = nil
        disarm()
        status.text = ""
    end }
end

if _system_standby then
    local standby_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    standby_btn:Label { text = "Standby - wake on alerts", align = lvgl.ALIGN.CENTER }
    standby_btn:onClicked(function()
        local ok, accepted = pcall(_system_standby)
        if not ok or accepted == false then
            status.text = "Unavailable: USB or link session active"
        end
    end)
end

if _system_poweroff then
    local off_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    off_lbl = off_btn:Label { text = "Power off", align = lvgl.ALIGN.CENTER }
    off_btn:onClicked(function()
        if armed ~= "off" then
            arm("off")
            off_lbl:set({ text = "Tap again to power off" })
            status.text = "Tap Power off again to confirm"
            return
        end
        disarm()
        farewell("Powering off...\n" .. wake_hint(), _system_poweroff)
    end)
end

local restart_btn = content:Button { w = lvgl.PCT(100), h = 30 }
restart_lbl = restart_btn:Label { text = "Restart", align = lvgl.ALIGN.CENTER }
restart_btn:onClicked(function()
    if armed ~= "restart" then
        arm("restart")
        restart_lbl:set({ text = "Tap again to restart" })
        status.text = "Tap Restart again to confirm"
        return
    end
    disarm()
    farewell("Restarting...", _system_reboot)
end)

-- ── Auto standby ────────────────────────────────────────────────────────────
-- Enter standby automatically after the configured idle time (same activity
-- clock as the screen timeout). Guarded for firmware without the bindings.
content:Label { text = "-- Auto standby --", w = lvgl.PCT(100), h = 16 }

if _auto_standby_get then
    local as_on = _auto_standby_get()
    local function as_text()
        return (as_on and "[x]" or "[ ]") .. " Auto standby when idle"
    end
    local as_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local as_lbl = as_btn:Label { text = as_text(), align = lvgl.ALIGN.LEFT_MID }

    as_btn:onClicked(function()
        as_on = not as_on
        _auto_standby_set(as_on)
        as_lbl:set({ text = as_text() })
        status.text = as_on and "Auto standby on" or "Auto standby off"
    end)
end

-- Idle minutes before auto standby: a typed whole number in the range
-- _auto_standby_mins_set keeps (1-600). Set or Enter saves it.
if _auto_standby_mins_get then
    content:Label { text = "Auto standby after (minutes, 1-600):", w = lvgl.PCT(100) }
    local asm_input = content:Textarea {
        one_line = true, text = tostring(_auto_standby_mins_get()),
        accepted_chars = "0123456789", max_length = 3,
        w = lvgl.PCT(40), h = 30,
    }
    asm_input:clear_flag(lvgl.FLAG.SCROLLABLE)
    local asm_btn = content:Button { w = lvgl.PCT(30), h = 30 }
    asm_btn:Label { text = "Set", align = lvgl.ALIGN.CENTER }

    local function asm_apply()
        local n = math.tointeger(tonumber(asm_input.text))
        if not n or n < 1 or n > 600 then
            status.text = "Auto standby: 1 to 600 minutes"
            return
        end
        n = _auto_standby_mins_set(n)
        asm_input.text = tostring(n)
        status.text = "Auto standby after " .. n .. " min"
    end
    asm_btn:onClicked(asm_apply)
    asm_input:onevent(lvgl.EVENT.KEY, function()
        if lvgl.indev.get_act():get_key() == lvgl.KEY.ENTER then asm_apply() end
    end)
end

-- ── Battery limits ──────────────────────────────────────────────────────────
-- Warn at, and power off safely at, a battery percent (src/power/battery.h:
-- warn 5-50, power off 0-30 with 0 = never, warn at least 5 above). Set or
-- Enter saves both fields; a refusal puts the saved values back and the
-- status line says why.
if _battery_limits_get then
    content:Label { text = "-- Battery limits --", w = lvgl.PCT(100), h = 16 }
    local mv, pct, ext = _get_battery_mv()
    if pct then
        content:Label {
            text = string.format("Battery now: %d%%, %.2f V%s", pct, mv / 1000,
                                 ext and ", on outside power" or ""),
            w = lvgl.PCT(100),
        }
    else
        content:Label { text = "Not available: this device has no battery reading", w = lvgl.PCT(100) }
    end

    local function limit_field(title, value)
        content:Label { text = title, w = lvgl.PCT(100) }
        local input = content:Textarea {
            one_line = true, text = tostring(value),
            accepted_chars = "0123456789", max_length = 2,
            w = lvgl.PCT(40), h = 30,
        }
        input:clear_flag(lvgl.FLAG.SCROLLABLE)
        local btn = content:Button { w = lvgl.PCT(30), h = 30 }
        btn:Label { text = "Set", align = lvgl.ALIGN.CENTER }
        return input, btn
    end
    local warn0, off0 = _battery_limits_get()
    local warn_input, warn_btn = limit_field("Warn at (%, 5-50):", warn0)
    local off_input, off_btn = limit_field("Power off at (%, 0-30, 0 = never):", off0)

    local function limits_apply()
        local warn = math.tointeger(tonumber(warn_input.text))
        local off = math.tointeger(tonumber(off_input.text))
        local ok, why = false, "a whole number in each field"
        if warn and off then ok, why = _battery_limits_set(warn, off) end
        local w, o = _battery_limits_get()
        warn_input.text = tostring(w)
        off_input.text = tostring(o)
        if not ok then
            status.text = "Battery limits: " .. tostring(why)
        elseif o > 0 then
            status.text = "Warn at " .. w .. "%, power off at " .. o .. "%"
        else
            status.text = "Warn at " .. w .. "%, never power off"
        end
    end
    for _, f in ipairs({ { warn_input, warn_btn }, { off_input, off_btn } }) do
        f[2]:onClicked(limits_apply)
        f[1]:onevent(lvgl.EVENT.KEY, function()
            if lvgl.indev.get_act():get_key() == lvgl.KEY.ENTER then limits_apply() end
        end)
    end
end

-- ── Standby heartbeat ───────────────────────────────────────────────────────
-- Periodic keyboard-backlight glow while in standby, showing the dark device
-- is alive. Rides standby's own wake windows — it never wakes the chip.
-- Gated on the keyboard backlight capability: boards without one (Heltec)
-- have no heartbeat channel, so show that instead of dead toggles.
content:Label { text = "-- Standby heartbeat --", w = lvgl.PCT(100), h = 16 }

local hb_caps_ok, hb_caps = pcall(_input_caps)
local has_heartbeat = hb_caps_ok and type(hb_caps) == "table" and hb_caps.kbd_backlight

if not has_heartbeat then
    content:Label {
        text = "Not available: this device has no keyboard backlight",
        w = lvgl.PCT(100), h = 16,
    }
end

if has_heartbeat and _standby_heartbeat_get then
    local hb_on = _standby_heartbeat_get()
    local function hb_text()
        return (hb_on and "[x]" or "[ ]") .. " Standby heartbeat (kbd glow)"
    end
    local hb_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local hb_lbl = hb_btn:Label { text = hb_text(), align = lvgl.ALIGN.LEFT_MID }

    hb_btn:onClicked(function()
        hb_on = not hb_on
        _standby_heartbeat_set(hb_on)
        hb_lbl:set({ text = hb_text() })
        status.text = hb_on and "Standby: periodic keyboard glow on"
                            or "Standby: keyboard stays dark"
    end)
end

-- Heartbeat pacing: minimum seconds between standby glows, a typed whole
-- number in the range _standby_heartbeat_secs_set keeps (5-600). Set or Enter
-- saves it.
if has_heartbeat and _standby_heartbeat_secs_get then
    content:Label { text = "Heartbeat interval (seconds, 5-600):", w = lvgl.PCT(100) }
    local hbs_input = content:Textarea {
        one_line = true, text = tostring(_standby_heartbeat_secs_get()),
        accepted_chars = "0123456789", max_length = 3,
        w = lvgl.PCT(40), h = 30,
    }
    hbs_input:clear_flag(lvgl.FLAG.SCROLLABLE)
    local hbs_btn = content:Button { w = lvgl.PCT(30), h = 30 }
    hbs_btn:Label { text = "Set", align = lvgl.ALIGN.CENTER }

    local function hbs_apply()
        local n = math.tointeger(tonumber(hbs_input.text))
        if not n or n < 5 or n > 600 then
            status.text = "Heartbeat: 5 to 600 seconds"
            return
        end
        n = _standby_heartbeat_secs_set(n)
        hbs_input.text = tostring(n)
        status.text = "Standby heartbeat every " .. n .. "s"
    end
    hbs_btn:onClicked(hbs_apply)
    hbs_input:onevent(lvgl.EVENT.KEY, function()
        if lvgl.indev.get_act():get_key() == lvgl.KEY.ENTER then hbs_apply() end
    end)
end

-- ── Back ────────────────────────────────────────────────────────────────────
back_btn:onClicked(function()
    apps.go_home()
end)

return root
