-- Settings/Keyboard Radios — the protocol slots of the radio chips in the
-- T-Display P4's keyboard dock: cc1101 (the CC1101), nrf24 (the nRF24L01)
-- and nfc (the ST25R3916 NFC reader). One lib/protopick section per slot the
-- device has, in that order: a heading, then "<label> chip not found" when
-- the slot's chip did not answer at boot, else a status line, one row per
-- installed protocol ("Get protocols in the App Library" when there is none)
-- and the off row.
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

content:Label { text = "Keyboard radios", w = lvgl.PCT(70), h = 26 }
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }

local any = false
for _, name in ipairs({ "cc1101", "nrf24", "nfc" }) do
    if protopick.slot(name) then
        protopick.section(content, name)
        any = true
    end
end
if not any then
    content:Label { text = "No keyboard radios on this device", w = lvgl.PCT(100) }
end

back_btn:onClicked(function()
    apps.go_home()
end)

return root
