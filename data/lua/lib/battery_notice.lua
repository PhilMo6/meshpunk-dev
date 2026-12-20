--[[
  lib/battery_notice.lua — the battery limits' notice (src/power/battery.h):
  one card over whatever is on screen, shown, changed and hidden by the
  firmware's loop (main.cpp dispatch_battery): "Battery low" for a few
  seconds, the power-off countdown for as long as it runs. Taps go through
  it to the screen below.
]]

local lvgl = require("lvgl")

local M = {}

local card, label, timer = nil, nil, nil

local function stop_timer()
    if timer then
        timer:delete()
        timer = nil
    end
end

-- Show `text`; with `ms`, hide it that long after.
function M.show(text, ms)
    stop_timer()
    if not card then
        card = lvgl.Object {
            w = lvgl.HOR_RES() - 40, h = lvgl.SIZE_CONTENT, x = 20, y = 60,
            bg_color = "#5A1E1E", bg_opa = 255,
            border_width = 2, border_color = "#E05050", radius = 6, pad_all = 8,
        }
        card:clear_flag(lvgl.FLAG.SCROLLABLE)
        card:clear_flag(lvgl.FLAG.CLICKABLE)
        label = card:Label { text = "", w = lvgl.PCT(100), text_color = "#FFFFFF" }
    end
    label:set { text = text }
    pcall(_obj_move_foreground, card)
    if ms and ms > 0 then
        timer = lvgl.Timer { period = ms, cb = function(t)
            t:delete()
            timer = nil
            M.hide()
        end }
    end
end

function M.hide()
    stop_timer()
    if card then
        local c = card
        card, label = nil, nil
        pcall(function() c:delete() end)
    end
end

return M
