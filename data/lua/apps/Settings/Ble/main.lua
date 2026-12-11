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

-- ── Paired devices ──────────────────────────────────────────────────────────
-- Every bond of the Bluetooth stack, whoever made it (the phone link,
-- Bluetooth Input): _ble_bonds() / _ble_bond_forget(). The store holds a
-- fixed number of bonds; here they are seen and removed. A fixed pool of
-- blocks (one per bond the store can hold) is made once and shown or hidden,
-- so no focused button is ever deleted under the nav scope. The list is
-- only readable while a protocol has Bluetooth up.
local OWNER_NAMES = {
    meshcore_companion = "Phone link",
    blehid = "Bluetooth Input",
}
local bonds_avail = type(_ble_bonds) == "function"
local refresh_bonds = function() end

if bonds_avail then
    local head = content:Label { text = "-- Paired devices --", w = lvgl.PCT(100), h = 16 }
    local off_lbl = content:Label { text = "", w = lvgl.PCT(100) }
    local blocks = {}
    local POOL = 8
    for i = 1, POOL do
        local b = {}
        b.lbl = content:Label { text = "", w = lvgl.PCT(100) }
        b.btn = content:Button { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT }
        b.btn_lbl = b.btn:Label { text = "Remove", w = lvgl.PCT(100) }
        b.lbl:add_flag(lvgl.FLAG.HIDDEN)
        b.btn:add_flag(lvgl.FLAG.HIDDEN)
        -- Refresh ticks (2 s each) the "Tap again to remove" stays armed.
        b.armed = 0
        b.btn:onClicked(function()
            if not b.bond then return end
            if b.armed > 0 then
                local ok, why = _ble_bond_forget(b.bond.addr, b.bond.type)
                status.text = ok and ("Removed " .. b.name) or ("Not removed: " .. tostring(why))
                b.armed = 0
                b.btn_lbl.text = "Remove"
                refresh_bonds()
            else
                b.armed = 3
                b.btn_lbl.text = "Tap again to remove"
            end
        end)
        blocks[i] = b
    end

    refresh_bonds = function()
        local r, why = _ble_bonds()
        if not r then
            head.text = "-- Paired devices --"
            off_lbl.text = "Bluetooth is off: select a protocol to see and remove paired devices"
            off_lbl:clear_flag(lvgl.FLAG.HIDDEN)
            for _, b in ipairs(blocks) do
                b.bond = nil
                b.lbl:add_flag(lvgl.FLAG.HIDDEN)
                b.btn:add_flag(lvgl.FLAG.HIDDEN)
            end
            return
        end
        head.text = string.format("-- Paired devices (%d of %d) --", #r.list, r.capacity)
        if #r.list == 0 then
            off_lbl.text = "No paired devices"
            off_lbl:clear_flag(lvgl.FLAG.HIDDEN)
        else
            off_lbl:add_flag(lvgl.FLAG.HIDDEN)
        end
        for i, b in ipairs(blocks) do
            local d = r.list[i]
            if d then
                local name = (d.label ~= "" and d.label) or ("Paired device " .. d.addr)
                local who = OWNER_NAMES[d.owner] or d.owner
                local line2 = (who ~= "" and (who .. ", ") or "")
                              .. (d.connected and "connected" or "not connected")
                -- A different bond in this block: the pending confirm is dropped.
                if not b.bond or b.bond.addr ~= d.addr then
                    b.armed = 0
                    b.btn_lbl.text = "Remove"
                elseif b.armed > 0 then
                    b.armed = b.armed - 1
                    if b.armed == 0 then b.btn_lbl.text = "Remove" end
                end
                b.bond, b.name = d, name
                b.lbl.text = name .. "\n" .. line2
                b.lbl:clear_flag(lvgl.FLAG.HIDDEN)
                b.btn:clear_flag(lvgl.FLAG.HIDDEN)
            else
                b.bond = nil
                b.armed = 0
                b.lbl:add_flag(lvgl.FLAG.HIDDEN)
                b.btn:add_flag(lvgl.FLAG.HIDDEN)
            end
        end
    end
    refresh_bonds()
end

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
    refresh_bonds()
end }

else
    apps.add_timer { period = 2000, cb = function()
        refresh_rows()
        refresh_bonds()
    end }
end -- companion_avail

content:Label {
    text = "BLE and LoRa are separate radios and run at the same time. The MeshCore app link carries the MeshCore mesh to the phone app, so it needs the MeshCore protocol running (Settings > Lora). Bluetooth Input connects Bluetooth keyboards, mice and gamepads; pair them in the Bluetooth Devices app. Paired devices share one store: remove one here when it is full.",
    w = lvgl.PCT(100),
}

back_btn:onClicked(function()
    apps.go_home()
end)

return root
