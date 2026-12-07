-- Settings/Ble — the BLE protocol slot and every BLE setting.
-- BLE is its own protocol slot, independent of the LoRa protocol (different
-- radios, so they run side by side): the picker below selects which BLE
-- protocol runs, switching LIVE with no reboot. A BLE protocol that proxies
-- a LoRa protocol (the MeshCore app link) is refused while that LoRa
-- protocol is not running, with the reason shown — never silently degraded.
-- The companion section below only applies while the MeshCore app link is
-- the selected protocol.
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
nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

content:Label { text = "BLE", w = lvgl.PCT(70), h = 26 }
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }

local status = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

-- ── Protocol slot ───────────────────────────────────────────────────────────
-- Heading "-- BLE protocol --", one row per installed protocol and the
-- "none (BLE off)" row; a tap reports "BLE: <id>", "BLE off" or the refusal.
local picker = protopick.section(content, "ble", { status = status })
local refresh_rows = picker.refresh

-- ── MeshCore app link (companion) ───────────────────────────────────────────
-- The companion bindings are compiled out on builds without it; the protocol
-- slot above always exists.
local companion_avail = type(_ble_is_connected) == "function"

if companion_avail then

content:Label { text = "-- MeshCore app link --", w = lvgl.PCT(100), h = 16 }

local lbl_conn = content:Label { text = "", w = lvgl.PCT(100), h = 16 }

local function refresh_conn()
    local rec = protopick.slot("ble")
    if rec.running and rec.active == "meshcore_companion" then
        lbl_conn.text = _ble_is_connected() and "Connected" or "Waiting for app..."
    elseif rec.saved == "none" then
        lbl_conn.text = "BLE off"
    elseif rec.saved ~= "meshcore_companion" then
        lbl_conn.text = "Another BLE protocol is selected"
    elseif protopick.active("lora") ~= "meshcore" then
        lbl_conn.text = "Not running (needs the MeshCore protocol)"
    else
        -- The app link is the saved choice and the MeshCore LoRa protocol
        -- runs: the slot was switched to "none" without saving
        -- (lib/dictation, the Snes launcher), or the firmware refused the app
        -- link at boot and a notice names the reason.
        lbl_conn.text = "BLE off"
    end
end
refresh_conn()

-- Bond clear: the pairing is dropped after each session, so the phone has to
-- enter the PIN again on every reconnect.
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

-- Backlog sync limit: newest messages sent per chat on a fresh connection
if type(_ble_get_sync_limit) == "function" then
    content:Label { text = "Sync limit per chat (0 = all):", w = lvgl.PCT(100), h = 16 }

    local sync_limit = (function()
        local ok_g, n = pcall(_ble_get_sync_limit)
        return (ok_g and n) or 0
    end)()

    local limit_input = content:Textarea {
        one_line = true, text = tostring(sync_limit),
        accepted_chars = "0123456789", w = lvgl.PCT(40), h = 30,
    }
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

apps.add_timer { period = 2000, cb = function()
    refresh_conn()
    refresh_rows()
end }

else
    apps.add_timer { period = 2000, cb = refresh_rows }
end -- companion_avail

content:Label {
    text = "BLE and LoRa are separate radios and run at the same time. The MeshCore app link carries the MeshCore mesh to the phone app, so it needs the MeshCore protocol running (Settings > Lora).",
    w = lvgl.PCT(100),
}

back_btn:onClicked(function()
    apps.go_home()
end)

return root
