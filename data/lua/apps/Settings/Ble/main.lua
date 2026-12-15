-- Settings/Ble — the BLE protocol slot and the paired devices.
-- BLE is its own protocol slot, independent of the LoRa protocol (different
-- radios, so they run side by side): the picker below selects which BLE
-- protocol runs, switching LIVE with no reboot. A BLE protocol that proxies
-- a LoRa protocol (the MeshCore app link) is refused while that LoRa
-- protocol is not running, with the reason shown — never silently degraded.
-- A protocol's own settings are in its app (the MeshCore phone link:
-- Meshcore > Ble; Bluetooth Input: Tools > Bluetooth Devices).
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

-- How a BLE protocol is named, in the protocol list and in the paired-device
-- list; one this table does not know shows its id.
local PROTO_NAMES = {
    meshcore_companion = "MeshCore phone link",
    blehid = "Bluetooth Input",
}

-- A box of the theme's card colour for text of more than a few words: it
-- reads over any wallpaper. It takes no focus and no taps.
local function text_box()
    local box = content:Object { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT, pad_all = 8 }
    box:clear_flag(lvgl.FLAG.SCROLLABLE)
    box:clear_flag(lvgl.FLAG.CLICKABLE)
    return box
end

local function show(o, on)
    if on then o:clear_flag(lvgl.FLAG.HIDDEN) else o:add_flag(lvgl.FLAG.HIDDEN) end
end

-- ── Protocol slot ───────────────────────────────────────────────────────────
-- Heading "-- BLE protocol --", one row per installed protocol and the
-- "none (BLE off)" row; a tap reports "BLE: <name>", "BLE off" or the
-- refusal.
local picker = protopick.section(content, "ble", { status = status, names = PROTO_NAMES })
local refresh_rows = picker.refresh

-- ── Paired devices ──────────────────────────────────────────────────────────
-- Every bond of the Bluetooth stack, whoever made it (the phone link,
-- Bluetooth Input): _ble_bonds() / _ble_bond_forget(). The store holds a
-- fixed number of bonds; here they are seen and removed. A fixed pool of
-- blocks (one per bond the store can hold) is made once and shown or hidden,
-- so no focused button is ever deleted under the nav scope. A block is the
-- device's two lines in a text box and its Remove button below the box (a
-- child of the page, where the nav scope reaches it). The list is only
-- readable while a protocol has Bluetooth up.
local bonds_avail = type(_ble_bonds) == "function"
local refresh_bonds = function() end

if bonds_avail then
    local head = content:Label { text = "-- Paired devices --", w = lvgl.PCT(100), h = 16 }
    local off_box = text_box()
    local off_lbl = off_box:Label { text = "", w = lvgl.PCT(100) }
    local blocks = {}
    local POOL = 8
    for i = 1, POOL do
        local b = {}
        b.box = text_box()
        b.lbl = b.box:Label { text = "", w = lvgl.PCT(100) }
        b.btn = content:Button { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT }
        b.btn_lbl = b.btn:Label { text = "Remove", w = lvgl.PCT(100) }
        show(b.box, false)
        show(b.btn, false)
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
            show(off_box, true)
            for _, b in ipairs(blocks) do
                b.bond = nil
                show(b.box, false)
                show(b.btn, false)
            end
            return
        end
        head.text = string.format("-- Paired devices (%d of %d) --", #r.list, r.capacity)
        if #r.list == 0 then
            off_lbl.text = "No paired devices"
        end
        show(off_box, #r.list == 0)
        for i, b in ipairs(blocks) do
            local d = r.list[i]
            if d then
                local name = (d.label ~= "" and d.label) or ("Paired device " .. d.addr)
                local who = PROTO_NAMES[d.owner] or d.owner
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
                show(b.box, true)
                show(b.btn, true)
            else
                b.bond = nil
                b.armed = 0
                show(b.box, false)
                show(b.btn, false)
            end
        end
    end
    refresh_bonds()
end

apps.add_timer { period = 2000, cb = function()
    refresh_rows()
    refresh_bonds()
end }

back_btn:onClicked(function()
    apps.go_home()
end)

return root
