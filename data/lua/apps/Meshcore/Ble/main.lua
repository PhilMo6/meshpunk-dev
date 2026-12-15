-- Meshcore/Ble: MeshCore over Bluetooth.
-- The phone link (the BLE protocol meshcore_companion) carries the MeshCore
-- mesh to the MeshCore phone app. This page shows its state, puts it into
-- the BLE slot, and holds its settings. Which BLE protocol runs, and the
-- paired devices of all of them, are Settings > Ble.
local lvgl  = require("lvgl")
local apps  = require("lib/apps")
local nav   = require("lib/nav")
local theme = require("lib/theme")
local protopick = require("lib/protopick")

-- MeshCore-only app: under another LoRa protocol, show the notice and bail.
if apps.proto_gate("meshcore") then return end

local LINK = "meshcore_companion"

local root = apps.new_root()
root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES(), pad_all = 0, border_width = 0, bg_opa = 0 }
root:clear_flag(lvgl.FLAG.SCROLLABLE)

theme.show_background()

local content = root:Object {
    flex = { flex_direction = "row", flex_wrap = "wrap" },
    w = lvgl.HOR_RES(), h = lvgl.VER_RES(),
    border_width = 0, pad_all = 6, bg_opa = 0,
}
nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

content:Label { text = "MeshCore BLE", w = lvgl.PCT(70), h = 26 }
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }

local status = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

local function show(o, on)
    if on then o:clear_flag(lvgl.FLAG.HIDDEN) else o:add_flag(lvgl.FLAG.HIDDEN) end
end

-- A box of the theme's card colour for text of more than a few words: it
-- reads over any wallpaper. It takes no focus and no taps.
local function text_box()
    local box = content:Object { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT, pad_all = 8 }
    box:clear_flag(lvgl.FLAG.SCROLLABLE)
    box:clear_flag(lvgl.FLAG.CLICKABLE)
    return box
end

-- ── Phone link ──────────────────────────────────────────────────────────────
-- Its state line, and the switch that makes it the BLE slot's protocol
-- (saved, as a pick in Settings > Ble is). The button is made once and shown
-- or hidden: no focused button is deleted under the nav scope.
content:Label { text = "-- Phone link --", w = lvgl.PCT(100), h = 16 }
local lbl_state = text_box():Label { text = "", w = lvgl.PCT(100) }
local switch_btn = content:Button { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT }
switch_btn:Label { text = "Switch Bluetooth to the phone link", w = lvgl.PCT(100) }

-- How the state line names another BLE protocol.
local NAMES = { blehid = "Bluetooth Input" }

local function link_installed()
    for _, p in ipairs(_proto_list("ble") or {}) do
        if p.id == LINK then return true end
    end
    return false
end

local function refresh_state()
    local rec = protopick.slot("ble")
    local offer = false
    if not rec then
        lbl_state.text = "This device has no Bluetooth radio."
    elseif rec.running and rec.active == LINK then
        local connected = type(_ble_is_connected) == "function" and _ble_is_connected()
        lbl_state.text = connected and "On: a phone is connected." or "On: waiting for the phone app..."
    elseif not link_installed() then
        lbl_state.text = "Not installed: get MeshCore from the App Library (Protocols)."
    else
        local now = (rec.running and rec.active ~= "none") and (NAMES[rec.active] or rec.active) or nil
        if now then
            lbl_state.text = "Off: Bluetooth runs " .. now .. " now. Switching stops it."
        else
            lbl_state.text = "Off: Bluetooth is off."
        end
        offer = true
    end
    show(switch_btn, offer)
end

switch_btn:onClicked(function()
    local ok, why = _proto_set("ble", LINK)
    status.text = ok and "Phone link on" or ("Not switched: " .. tostring(why))
    refresh_state()
end)

-- ── Phone link settings ─────────────────────────────────────────────────────
-- Kept by the firmware whichever BLE protocol runs; they apply to the phone
-- link.

-- Bond clear: the pairing is dropped after each session, so the phone has to
-- enter the PIN again on every reconnect.
if type(_ble_get_bond_clear) == "function" then
    local bc_on = _ble_get_bond_clear()
    local function bc_text()
        return (bc_on and "[x]" or "[ ]") .. " Ask for PIN on every reconnect"
    end
    local btn_bc = content:Button { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT }
    local lbl_bc = btn_bc:Label { text = bc_text(), w = lvgl.PCT(100) }

    btn_bc:onClicked(function()
        bc_on = not bc_on
        _ble_set_bond_clear(bc_on)
        lbl_bc:set({ text = bc_text() })
        status.text = bc_on and "PIN asked on every reconnect" or "Phone stays paired"
    end)
end

-- Backlog sync limit: newest messages sent per chat on a fresh connection.
if type(_ble_get_sync_limit) == "function" then
    content:Label { text = "Sync limit per chat (0 = all):", w = lvgl.PCT(100), h = 16 }

    local sync_limit = (function()
        local ok_g, n = pcall(_ble_get_sync_limit)
        return (ok_g and n) or 0
    end)()

    -- One step per setting: LVGL's result depends on their order, and Lua
    -- walks a constructor table's keys in an order that changes with each
    -- Lua start.
    local limit_input = content:Textarea { one_line = true }
    limit_input:set { w = lvgl.PCT(40), h = 30 }
    limit_input:set { accepted_chars = "0123456789" }
    limit_input:set { text = tostring(sync_limit) }
    limit_input:clear_flag(lvgl.FLAG.SCROLLABLE)

    local limit_save_btn = content:Button { w = lvgl.PCT(30), h = 30 }
    limit_save_btn:Label { text = "Save", align = lvgl.ALIGN.CENTER }
    limit_save_btn:onClicked(function()
        local n = tonumber(limit_input.text)
        if not n or n < 0 then
            status.text = "Limit: enter 0 or more"
            return
        end
        n = math.floor(n)
        local ok_s, applied = pcall(_ble_set_sync_limit, n)
        if ok_s then
            applied = applied or n
            limit_input.text = tostring(applied)
            status.text = (applied == 0) and "Sync: all messages"
                                          or ("Sync: newest " .. applied .. " per chat")
        else
            status.text = "Failed to save sync limit"
        end
    end)
end

-- ── About ───────────────────────────────────────────────────────────────────
text_box():Label {
    text = "The phone link carries your MeshCore mesh to the MeshCore phone app over Bluetooth. It needs the MeshCore protocol running (Settings > Lora). BLE and LoRa are separate radios and run at the same time. Only one Bluetooth protocol runs at a time: pick it in Settings > Ble, where the paired phones are listed too.",
    w = lvgl.PCT(100),
}

refresh_state()
apps.add_timer { period = 2000, cb = refresh_state }

back_btn:onClicked(function()
    apps.go_home()
end)

return root
