local lvgl   = require("lvgl")
local utils  = require("lib/utils")
local apps   = require("lib/apps")
local nav    = require("lib/nav")
local theme  = require("lib/theme")
local topbar = require("lib/topbar")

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
content:Label { text = "Device Settings", w = lvgl.PCT(70), h = 26 }
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }

local status = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

-- Steppers (a bar of segments over two buttons). A tap on a button moves the
-- value one step (SHORT_CLICKED: LVGL sends CLICKED after a hold as well);
-- holding the button moves it 1 at a time on LVGL's long-press repeat. A tap
-- on a bar's segment sets the value that fills the bar up to that segment.
-- The bars take taps but leave the focus to the buttons (no CLICK_FOCUSABLE),
-- so gridnav skips them.
--
-- Where a tap on a bar landed: 0 to 1 along its segments, which can end short
-- of the bar's own width. Called from the bar's CLICKED handler, where the
-- active input device is the pointer that tapped it.
local function tap_fraction(segs)
    local px = lvgl.indev.get_act():get_point()
    local first = segs[1]:get_coords()
    local last = segs[#segs]:get_coords()
    return math.max(0, math.min(1, (px - first.x1) / (last.x2 - first.x1 + 1)))
end

-- ── Display Brightness ───────────────────────────────────────────────────────
content:Label { text = "-- Screen --", w = lvgl.PCT(100), h = 16 }

local disp_val = _disp_get_brightness()
local disp_label = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

local DISP_SEGS = 16
local disp_bar = content:Object {
    flex = { flex_direction = "row", flex_wrap = "nowrap" },
    w = lvgl.PCT(100), h = 18, border_width = 0, pad_hor = 0, pad_ver = 2,
    pad_column = 1,
}
disp_bar:clear_flag(lvgl.FLAG.SCROLLABLE)
disp_bar:clear_flag(lvgl.FLAG.CLICK_FOCUSABLE)
local dsegs = {}
for i = 1, DISP_SEGS do
    dsegs[i] = disp_bar:Object { w = math.min(16, math.floor((lvgl.HOR_RES() - 12) / DISP_SEGS) - 1), h = 14, border_width = 1, pad_all = 0, bg_color = "#24ba24"}
    dsegs[i]:clear_flag(lvgl.FLAG.SCROLLABLE)
    dsegs[i]:clear_flag(lvgl.FLAG.CLICKABLE)
end

local function refresh_disp()
    disp_val = _disp_get_brightness()
    disp_label.text = "Screen: " .. disp_val .. "/16"
    for i = 1, DISP_SEGS do
        dsegs[i]:set { bg_opa = (i <= disp_val) and 255 or 40 }
    end
end
refresh_disp()

local disp_dn = content:Button { w = lvgl.PCT(45), h = 30 }
disp_dn:Label { text = "Screen -", align = lvgl.ALIGN.CENTER }
local disp_up = content:Button { w = lvgl.PCT(45), h = 30 }
disp_up:Label { text = "Screen +", align = lvgl.ALIGN.CENTER }

local function set_disp(v)
    v = math.max(1, math.min(16, v))
    if v == disp_val then return end
    _disp_set_brightness(v)
    refresh_disp()
    status.text = "Screen: " .. disp_val .. "/16"
end
disp_dn:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_disp(disp_val - 1) end)
disp_dn:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_disp(disp_val - 1) end)
disp_up:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_disp(disp_val + 1) end)
disp_up:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_disp(disp_val + 1) end)
disp_bar:onevent(lvgl.EVENT.CLICKED, function()
    set_disp(math.floor(tap_fraction(dsegs) * DISP_SEGS) + 1)
end)

-- ── Screen Timeout ──────────────────────────────────────────────────────────
content:Label { text = "Timeout (sec, 0=never):", w = lvgl.PCT(100), h = 16 }

local scr_to_input = content:Textarea {
    password_mode = false, one_line = true,
    text = tostring(_screen_timeout_get()),
    w = lvgl.PCT(50), h = 30,
}
scr_to_input:clear_flag(lvgl.FLAG.SCROLLABLE)

local scr_to_btn = content:Button { w = lvgl.PCT(40), h = 30 }
scr_to_btn:Label { text = "Set", align = lvgl.ALIGN.CENTER }
scr_to_btn:onClicked(function()
    local v = tonumber(scr_to_input.text)
    if not v or v < 0 then
        status.text = "Enter a number >= 0"
        return
    end
    _screen_timeout_set(math.floor(v))
    status.text = "Screen timeout: " .. math.floor(v) .. "s"
end)

-- Orientation: quarter turns from the board's native landscape. Takes
-- effect on restart (the UI is built once at boot with the chosen
-- geometry). Guarded so the page still loads on firmware without the
-- binding.
if _disp_orientation then
    -- Names use a physical landmark where one is hw-verified: the T-Deck's
    -- two portraits put the USB port on the screen's right (option 1) and
    -- left (option 3). Boards without a verified landmark keep neutral
    -- names until their own pass names an edge.
    local ORIENT_NAMES = { [0] = "Landscape", [1] = "Portrait A",
                           [2] = "Landscape flipped", [3] = "Portrait B" }
    local caps_ok, caps = pcall(_device_caps)
    if caps_ok and type(caps) == "table" and caps.name == "tdeck" then
        ORIENT_NAMES = { [0] = "Default", [1] = "USB right",
                         [2] = "Flipped", [3] = "USB left" }
    end
    local orient_val = _disp_orientation()
    local function orient_text()
        return "Orientation: < " .. (ORIENT_NAMES[orient_val] or "?") .. " >"
    end
    local orient_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local orient_lbl = orient_btn:Label { text = orient_text(), align = lvgl.ALIGN.LEFT_MID }
    orient_btn:onClicked(function()
        orient_val = _disp_orientation((orient_val + 1) % 4)
        orient_lbl:set({ text = orient_text() })
        status.text = (ORIENT_NAMES[orient_val] or "?") .. " - restart to apply"
    end)
end

-- Top bar: transparent (themed wallpaper shows behind the status bar) vs opaque
-- (solid themed panel). Applies live; visible on the home screen.
local topbar_transp_on = _topbar_transparant_get()
local function topbar_transp_text()
    return (topbar_transp_on and "[x]" or "[ ]") .. " Transparent top bar"
end
local topbar_btn = content:Button { w = lvgl.PCT(100), h = 30 }
local topbar_lbl = topbar_btn:Label { text = topbar_transp_text(), align = lvgl.ALIGN.LEFT_MID }
topbar_btn:onClicked(function()
    topbar_transp_on = not topbar_transp_on
    _topbar_transparant_set(topbar_transp_on)
    topbar.apply_transparency()
    topbar_lbl:set({ text = topbar_transp_text() })
    status.text = topbar_transp_on and "Top bar: transparent" or "Top bar: opaque"
end)

-- Selection highlight: a translucent "highlighted fill" wash (off) vs an opaque
-- solid block (on). Global — applies to every theme. Applies live.
local sel_solid_on = _theme_focus_solid_get()
local function sel_solid_text()
    return (sel_solid_on and "[x]" or "[ ]") .. " Solid selection highlight"
end
local sel_btn = content:Button { w = lvgl.PCT(100), h = 30 }
local sel_lbl = sel_btn:Label { text = sel_solid_text(), align = lvgl.ALIGN.LEFT_MID }
sel_btn:onClicked(function()
    sel_solid_on = not sel_solid_on
    _theme_focus_solid_set(sel_solid_on)
    sel_lbl:set({ text = sel_solid_text() })
    status.text = sel_solid_on and "Selection: solid" or "Selection: highlighted fill"
end)

-- Selection tint direction: brighten the selected item vs darken it. Global —
-- applies to every theme. Brighten can wash out light accents; darken is the fix.
local sel_darken_on = _theme_focus_darken_get()
local function sel_dir_text()
    return "Selection tint: " .. (sel_darken_on and "Darken" or "Brighten")
end
local seldir_btn = content:Button { w = lvgl.PCT(100), h = 30 }
local seldir_lbl = seldir_btn:Label { text = sel_dir_text(), align = lvgl.ALIGN.LEFT_MID }
seldir_btn:onClicked(function()
    sel_darken_on = not sel_darken_on
    _theme_focus_darken_set(sel_darken_on)
    seldir_lbl:set({ text = sel_dir_text() })
    status.text = sel_darken_on and "Selection: darken" or "Selection: brighten"
end)

-- ── Keyboard Backlight ───────────────────────────────────────────────────────
content:Label { text = "-- Keyboard --", w = lvgl.PCT(100), h = 16 }

local kbd_val = _kbd_get_brightness()
local kbd_label = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

local KBD_STEP = 32
local KBD_SEGS = 8
local kbd_bar = content:Object {
    flex = { flex_direction = "row", flex_wrap = "nowrap" },
    w = lvgl.PCT(100), h = 18, border_width = 0, pad_hor = 0, pad_ver = 2,
}
kbd_bar:clear_flag(lvgl.FLAG.SCROLLABLE)
kbd_bar:clear_flag(lvgl.FLAG.CLICK_FOCUSABLE)
local ksegs = {}
for i = 1, KBD_SEGS do
    ksegs[i] = kbd_bar:Object { w = math.min(30, math.floor((lvgl.HOR_RES() - 12) / KBD_SEGS) - 1), h = 14, border_width = 1, pad_all = 0 , bg_color = "#24ba24" }
    ksegs[i]:clear_flag(lvgl.FLAG.SCROLLABLE)
    ksegs[i]:clear_flag(lvgl.FLAG.CLICKABLE)
end

local function refresh_kbd()
    kbd_val = _kbd_get_brightness()
    kbd_label.text = "Keyboard: " .. kbd_val .. "/255"
    local filled = math.floor(kbd_val / (255 / KBD_SEGS) + 0.5)
    for i = 1, KBD_SEGS do
        ksegs[i]:set { bg_opa = (i <= filled) and 255 or 40 }
    end
end
refresh_kbd()

local kbd_dn = content:Button { w = lvgl.PCT(45), h = 30 }
kbd_dn:Label { text = "Light -", align = lvgl.ALIGN.CENTER }
local kbd_up = content:Button { w = lvgl.PCT(45), h = 30 }
kbd_up:Label { text = "Light +", align = lvgl.ALIGN.CENTER }

local function set_kbd(v)
    v = math.max(0, math.min(255, v))
    if v == kbd_val then return end
    _kbd_set_brightness(v)
    refresh_kbd()
    status.text = "Keyboard: " .. kbd_val .. "/255"
end
kbd_dn:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_kbd(kbd_val - KBD_STEP) end)
kbd_dn:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_kbd(kbd_val - 1) end)
kbd_up:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_kbd(kbd_val + KBD_STEP) end)
kbd_up:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_kbd(kbd_val + 1) end)
kbd_bar:onevent(lvgl.EVENT.CLICKED, function()
    local seg = math.min(KBD_SEGS, math.floor(tap_fraction(ksegs) * KBD_SEGS) + 1)
    set_kbd(math.floor(seg * 255 / KBD_SEGS + 0.5))
end)

-- ── Keyboard Timeout ────────────────────────────────────────────────────────
content:Label { text = "Timeout (sec, 0=never):", w = lvgl.PCT(100), h = 16 }

local kbd_to_input = content:Textarea {
    password_mode = false, one_line = true,
    text = tostring(_kbd_timeout_get()),
    w = lvgl.PCT(50), h = 30,
}
kbd_to_input:clear_flag(lvgl.FLAG.SCROLLABLE)

local kbd_to_btn = content:Button { w = lvgl.PCT(40), h = 30 }
kbd_to_btn:Label { text = "Set", align = lvgl.ALIGN.CENTER }
kbd_to_btn:onClicked(function()
    local v = tonumber(kbd_to_input.text)
    if not v or v < 0 then
        status.text = "Enter a number >= 0"
        return
    end
    _kbd_timeout_set(math.floor(v))
    status.text = "Kbd timeout: " .. math.floor(v) .. "s"
end)

-- Sym key: hold modifier (default) vs tap-to-toggle the symbol layer.
-- Holding sym still works as a momentary modifier in toggle mode.
local sym_toggle_on = _kb_sym_toggle_get()
local function sym_toggle_text()
    return (sym_toggle_on and "[x]" or "[ ]") .. " Sym key tap toggles"
end
local sym_btn = content:Button { w = lvgl.PCT(100), h = 30 }
local sym_lbl = sym_btn:Label { text = sym_toggle_text(), align = lvgl.ALIGN.LEFT_MID }

sym_btn:onClicked(function()
    sym_toggle_on = not sym_toggle_on
    _kb_sym_toggle_set(sym_toggle_on)
    sym_lbl:set({ text = sym_toggle_text() })
    status.text = sym_toggle_on and "Sym: tap toggles symbol layer"
                                or "Sym: hold to use symbols"
end)

-- Alt key: hold modifier (default) vs tap-to-toggle the emoji layer (mirrors
-- the sym toggle above; per-key emoji live in Settings > Emoji). Guarded so
-- the page still loads on firmware without the emoji-layer bindings.
if _kb_alt_toggle_get then
    local alt_toggle_on = _kb_alt_toggle_get()
    local function alt_toggle_text()
        return (alt_toggle_on and "[x]" or "[ ]") .. " Alt key tap toggles emoji"
    end
    local alt_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local alt_lbl = alt_btn:Label { text = alt_toggle_text(), align = lvgl.ALIGN.LEFT_MID }

    alt_btn:onClicked(function()
        alt_toggle_on = not alt_toggle_on
        _kb_alt_toggle_set(alt_toggle_on)
        alt_lbl:set({ text = alt_toggle_text() })
        status.text = alt_toggle_on and "Alt: tap toggles emoji layer"
                                    or "Alt: hold to type emoji"
    end)
end

-- Legacy keyboard: old keyboard-MCU firmware (pre-250620) has no raw matrix
-- mode and sends one character per press. Auto-enabled when the firmware
-- detects it; this is the manual override. In legacy mode key holds, the
-- sym/alt toggles above and keyboard chords do not work. Guarded so the page
-- still loads on firmware without the bindings.
if _kb_legacy_get then
    local legacy_on = _kb_legacy_get()
    local function legacy_text()
        return (legacy_on and "[x]" or "[ ]") .. " Legacy keyboard (old kb firmware)"
    end
    local legacy_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local legacy_lbl = legacy_btn:Label { text = legacy_text(), align = lvgl.ALIGN.LEFT_MID }

    legacy_btn:onClicked(function()
        legacy_on = not legacy_on
        _kb_legacy_set(legacy_on)
        legacy_lbl:set({ text = legacy_text() })
        status.text = legacy_on and "Keyboard: legacy single-key mode"
                                or "Keyboard: raw matrix mode"
    end)
end

-- On-screen input mode: the same global state the Shift+Alt chord (or a
-- board's aux button) advances — here as a row, because a legacy keyboard
-- reports no modifiers so its users cannot chord at all, in apps or in
-- games. Cycled with has_pad=true: unlike the in-app trigger this row's
-- job is arming Pad BEFORE a game is launched, so the Pad states must be
-- reachable even though this settings page has no layout of its own.
-- Not persisted (matches the chord): the mode re-derives every boot.
if _touch_mode and _touch_mode_cycle then
    local MODE_NAMES = { [0] = "Off", [1] = "Pad", [2] = "Pad hidden",
                         [3] = "Keyboard" }
    local function mode_text()
        return "Touch input: < " .. (MODE_NAMES[_touch_mode()] or "?") .. " >"
    end
    local mode_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local mode_lbl = mode_btn:Label { text = mode_text(), align = lvgl.ALIGN.LEFT_MID }

    mode_btn:onClicked(function()
        local m = _touch_mode_cycle(true)
        mode_lbl:set({ text = mode_text() })
        status.text = "On-screen input: " .. (MODE_NAMES[m] or "?")
    end)
end

-- ── Trackball Sensitivity ────────────────────────────────────────────────────
content:Label { text = "-- Trackball --", w = lvgl.PCT(100), h = 16 }

-- Trackball mode: Focus = rolling moves the highlight and a click selects
-- it; Cursor = rolling moves an on-screen cursor and a click presses what is
-- under it. Shown on boards with a trackball. Cursor speed: how far the
-- cursor moves, for the trackball and for a mouse. Guarded so the page still
-- loads on firmware without the bindings.
local in_caps_ok, in_caps = pcall(_input_caps)
if _trackball_mode_get and in_caps_ok and type(in_caps) == "table" and in_caps.trackball then
    local TRK_MODE_NAMES = { [0] = "Focus", [1] = "Cursor" }
    local function trk_mode_text()
        return "Trackball: < " .. (TRK_MODE_NAMES[_trackball_mode_get()] or "?") .. " >"
    end
    local trk_mode_btn = content:Button { w = lvgl.PCT(100), h = 30 }
    local trk_mode_lbl = trk_mode_btn:Label { text = trk_mode_text(), align = lvgl.ALIGN.LEFT_MID }

    trk_mode_btn:onClicked(function()
        local m = _trackball_mode_set(1 - _trackball_mode_get())
        trk_mode_lbl:set({ text = trk_mode_text() })
        status.text = (m == 1) and "Trackball: moves the cursor"
                               or "Trackball: moves the highlight"
    end)
end
if _cursor_speed_get then
    local CUR_SEGS = 10
    local cur_label = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

    local cur_bar = content:Object {
        flex = { flex_direction = "row", flex_wrap = "nowrap" },
        w = lvgl.PCT(100), h = 18, border_width = 0, pad_hor = 0, pad_ver = 2,
        pad_column = 1,
    }
    cur_bar:clear_flag(lvgl.FLAG.SCROLLABLE)
    cur_bar:clear_flag(lvgl.FLAG.CLICK_FOCUSABLE)
    local csegs = {}
    for i = 1, CUR_SEGS do
        csegs[i] = cur_bar:Object { w = math.min(24, math.floor((lvgl.HOR_RES() - 12) / CUR_SEGS) - 1), h = 14, border_width = 1, pad_all = 0, bg_color = "#24ba24" }
        csegs[i]:clear_flag(lvgl.FLAG.SCROLLABLE)
        csegs[i]:clear_flag(lvgl.FLAG.CLICKABLE)
    end

    local function refresh_cur()
        local v = _cursor_speed_get()
        cur_label.text = "Cursor speed: " .. v
        for i = 1, CUR_SEGS do
            csegs[i]:set { bg_opa = (i <= v) and 255 or 40 }
        end
    end
    refresh_cur()

    local cur_dn = content:Button { w = lvgl.PCT(45), h = 30 }
    cur_dn:Label { text = "Slower", align = lvgl.ALIGN.CENTER }
    local cur_up = content:Button { w = lvgl.PCT(45), h = 30 }
    cur_up:Label { text = "Faster", align = lvgl.ALIGN.CENTER }

    -- The firmware's range is CURSOR_SPEED_MIN..CURSOR_SPEED_MAX = 1..10.
    local function set_cur(v)
        v = math.max(1, math.min(10, v))
        if v == _cursor_speed_get() then return end
        _cursor_speed_set(v)
        refresh_cur()
        status.text = "Cursor speed: " .. _cursor_speed_get()
    end
    cur_dn:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_cur(_cursor_speed_get() - 1) end)
    cur_dn:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_cur(_cursor_speed_get() - 1) end)
    cur_up:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_cur(_cursor_speed_get() + 1) end)
    cur_up:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_cur(_cursor_speed_get() + 1) end)
    cur_bar:onevent(lvgl.EVENT.CLICKED, function()
        set_cur(math.floor(tap_fraction(csegs) * CUR_SEGS) + 1)
    end)
end

local TRK_STEP = 25
local TRK_MAX  = 500
local TRK_SEGS = 20
local trk_val = _trackball_sensitivity_get()
local trk_label = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

local trk_bar = content:Object {
    flex = { flex_direction = "row", flex_wrap = "nowrap" },
    w = lvgl.PCT(100), h = 18, border_width = 0, pad_hor = 0, pad_ver = 2,
    pad_column = 1,
}
trk_bar:clear_flag(lvgl.FLAG.SCROLLABLE)
trk_bar:clear_flag(lvgl.FLAG.CLICK_FOCUSABLE)
local tsegs = {}
for i = 1, TRK_SEGS do
    tsegs[i] = trk_bar:Object { w = math.min(12, math.floor((lvgl.HOR_RES() - 12) / TRK_SEGS) - 1), h = 14, border_width = 1, pad_all = 0, bg_color = "#24ba24" }
    tsegs[i]:clear_flag(lvgl.FLAG.SCROLLABLE)
    tsegs[i]:clear_flag(lvgl.FLAG.CLICKABLE)
end

local function refresh_trk()
    trk_val = _trackball_sensitivity_get()
    trk_label.text = "Sensitivity: " .. trk_val .. "ms"
    local filled = math.min(TRK_SEGS, math.floor(trk_val / TRK_STEP + 0.5))
    for i = 1, TRK_SEGS do
        tsegs[i]:set { bg_opa = (i <= filled) and 255 or 40 }
    end
end
refresh_trk()

local trk_dn = content:Button { w = lvgl.PCT(45), h = 30 }
trk_dn:Label { text = "Faster", align = lvgl.ALIGN.CENTER }
local trk_up = content:Button { w = lvgl.PCT(45), h = 30 }
trk_up:Label { text = "Slower", align = lvgl.ALIGN.CENTER }

local function set_trk(v)
    v = math.max(0, math.min(TRK_MAX, v))
    if v == trk_val then return end
    _trackball_sensitivity_set(v)
    refresh_trk()
    status.text = "Trackball: " .. trk_val .. "ms"
end
trk_dn:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_trk(trk_val - TRK_STEP) end)
trk_dn:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_trk(trk_val - 1) end)
trk_up:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_trk(trk_val + TRK_STEP) end)
trk_up:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_trk(trk_val + 1) end)
trk_bar:onevent(lvgl.EVENT.CLICKED, function()
    local seg = math.min(TRK_SEGS, math.floor(tap_fraction(tsegs) * TRK_SEGS) + 1)
    set_trk(seg * TRK_STEP)
end)

-- ── Trackball Roll ───────────────────────────────────────────────────────────
local ROLL_STEP = 1
local ROLL_MAX  = 25
local ROLL_SEGS = 25
local roll_val = _trackball_roll_get()
local roll_label = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

local roll_bar = content:Object {
    flex = { flex_direction = "row", flex_wrap = "nowrap" },
    w = lvgl.PCT(100), h = 18, border_width = 0, pad_hor = 0, pad_ver = 2,
    pad_column = 1,
}
roll_bar:clear_flag(lvgl.FLAG.SCROLLABLE)
roll_bar:clear_flag(lvgl.FLAG.CLICK_FOCUSABLE)
local rsegs = {}
for i = 1, ROLL_SEGS do
    rsegs[i] = roll_bar:Object { w = 8, h = 14, border_width = 1, pad_all = 0, bg_color = "#24ba24" }
    rsegs[i]:clear_flag(lvgl.FLAG.SCROLLABLE)
    rsegs[i]:clear_flag(lvgl.FLAG.CLICKABLE)
end

local function refresh_roll()
    roll_val = _trackball_roll_get()
    if roll_val == 0 then
        roll_label.text = "Roll: off"
    else
        roll_label.text = "Roll: " .. roll_val .. "ms"
    end
    local filled = math.min(roll_val, ROLL_MAX)
    for i = 1, ROLL_SEGS do
        rsegs[i]:set { bg_opa = (i <= filled) and 255 or 40 }
    end
end
refresh_roll()

local roll_dn = content:Button { w = lvgl.PCT(45), h = 30 }
roll_dn:Label { text = "Less", align = lvgl.ALIGN.CENTER }
local roll_up = content:Button { w = lvgl.PCT(45), h = 30 }
roll_up:Label { text = "More", align = lvgl.ALIGN.CENTER }

local function set_roll(v)
    v = math.max(0, math.min(ROLL_MAX, v))
    if v == roll_val then return end
    _trackball_roll_set(v)
    refresh_roll()
    status.text = "Roll: " .. (roll_val == 0 and "off" or (roll_val .. "ms"))
end
roll_dn:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_roll(roll_val - ROLL_STEP) end)
roll_dn:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_roll(roll_val - 1) end)
roll_up:onevent(lvgl.EVENT.SHORT_CLICKED, function() set_roll(roll_val + ROLL_STEP) end)
roll_up:onevent(lvgl.EVENT.LONG_PRESSED_REPEAT, function() set_roll(roll_val + 1) end)
roll_bar:onevent(lvgl.EVENT.CLICKED, function()
    set_roll(math.floor(tap_fraction(rsegs) * ROLL_SEGS) + 1)
end)

-- ── Back ─────────────────────────────────────────────────────────────────────
back_btn:onClicked(function()
    apps.go_home()
end)

return root
