--[[
  lib/elflaunch.lua — start an ELF game after a memory check. FW_API 16.

      local elflaunch = require("lib/elflaunch")
      elflaunch.launch("Doom", args, { xtensa = 24, rv32 = 24 }, on_cancel)

  args are _launch_elf's arguments. stack_kb holds the module task's stack in
  KB for each CPU (_device_caps().arch): it becomes the launch's -stackkb,
  which this firmware takes as the exact stack. On a CPU without an entry the
  launch keeps the -stackkb args has (without one, the firmware's 64/48/32 KB
  ladder). The pair is appended when args has none; the firmware keeps the
  first 16 arguments.

  _elf_launch_fits(...) tries the internal RAM the launch takes and returns
  fits, need_kb, largest_kb, ble_running. When it fits, the game launches at
  once. When it does not and Bluetooth is running, a prompt offers to turn
  Bluetooth off until the game exits (_proto_launch_pause("ble", true): the
  saved setting does not change, and the firmware turns Bluetooth back on
  when the game is over), checks again and launches. Otherwise the prompt
  gives the numbers. When no launch happens, a touch layout the launcher staged
  (_elf_touch_layout) is cleared and on_cancel (optional) runs, so the
  launcher can restore its status text.

  Modal conventions follow lib/reboot_prompt: parentless overlay moved to
  the foreground, nav.push(box) for the buttons, nav.pop() before
  overlay:delete().
]]

local lvgl = require("lvgl")
local nav  = require("lib/nav")

local M = {}

-- A modal with a title, a text and one or two buttons. yes_text nil = one
-- OK button.
local function prompt(title, text, yes_text, on_yes, on_no)
    local overlay = lvgl.Object {
        w = lvgl.HOR_RES(), h = lvgl.VER_RES(),
        x = 0, y = 0, bg_opa = 200, border_width = 0, pad_all = 0,
    }
    overlay:clear_flag(lvgl.FLAG.SCROLLABLE)
    overlay:add_flag(lvgl.FLAG.CLICKABLE)   -- modal: swallow taps behind it
    pcall(_obj_move_foreground, overlay)

    local box = overlay:Object {
        w = 290, h = lvgl.SIZE_CONTENT, align = lvgl.ALIGN.CENTER,
        border_width = 1, pad_all = 10,
        flex = { flex_direction = "row", flex_wrap = "wrap" },
    }
    box:clear_flag(lvgl.FLAG.SCROLLABLE)
    nav.push(box)

    box:Label { text = title, w = lvgl.PCT(100) }
    box:Label { text = text, w = lvgl.PCT(100) }

    local function close()
        nav.pop()
        overlay:delete()
    end
    if yes_text then
        local yes = box:Button { w = lvgl.PCT(48), h = 32 }
        yes:Label { text = yes_text, align = lvgl.ALIGN.CENTER }
        yes:onClicked(function()
            close()
            on_yes()
        end)
    end
    local no = box:Button { w = yes_text and lvgl.PCT(48) or lvgl.PCT(100), h = 32 }
    no:Label { text = yes_text and "Cancel" or "OK", align = lvgl.ALIGN.CENTER }
    no:onClicked(function()
        close()
        if on_no then on_no() end
    end)
    nav.back_button(no)   -- the popup's dismiss, "OK" included
end

-- args' -stackkb set to stack_kb's entry for this CPU, when it has one.
local function set_stack(args, stack_kb)
    local ok, caps = pcall(_device_caps)
    local arch = ok and type(caps) == "table" and caps.arch or nil
    local kb = stack_kb and arch and stack_kb[arch]
    if not kb then return end
    for i = 1, #args - 1 do
        if args[i] == "-stackkb" then
            args[i + 1] = tostring(kb)
            return
        end
    end
    args[#args + 1] = "-stackkb"
    args[#args + 1] = tostring(kb)
end

function M.launch(name, args, stack_kb, on_cancel)
    set_stack(args, stack_kb)
    local paused = false
    local function cancel()
        if paused then _proto_launch_pause("ble", false) end
        if _elf_touch_layout then _elf_touch_layout({}) end
        if on_cancel then on_cancel() end
    end
    local function go()
        local ok, err = _launch_elf(table.unpack(args))
        if ok then return end
        prompt(name .. " did not start", tostring(err), nil, nil, cancel)
    end

    local fits, need, largest, ble = _elf_launch_fits(table.unpack(args))
    if fits then return go() end
    local title = name .. ": not enough memory"
    if ble then
        -- Bluetooth Input running: its keyboards, mice and pads stop too.
        local input_note = ""
        if type(_proto_slots) == "function" then
            for _, s in ipairs(_proto_slots()) do
                if s.slot == "ble" and s.active == "blehid" then
                    input_note = " Bluetooth keyboards, mice and gamepads stop until then."
                end
            end
        end
        prompt(title,
            string.format("%s needs %d KB of internal memory and the largest free block "
                .. "is %d KB. Turn Bluetooth off until the game exits?%s",
                name, need, largest, input_note),
            "Turn off, play",
            function()
                paused = _proto_launch_pause("ble", true)
                local fits2, need2, largest2 = _elf_launch_fits(table.unpack(args))
                if fits2 then return go() end
                prompt(title,
                    string.format("With Bluetooth off, %s still needs %d KB and the largest "
                        .. "free block is %d KB. Restart the device and try again.",
                        name, need2, largest2),
                    nil, nil, cancel)
            end,
            cancel)
    else
        prompt(title,
            string.format("%s needs %d KB of internal memory and the largest free block "
                .. "is %d KB. Restart the device and try again.", name, need, largest),
            nil, nil, cancel)
    end
end

return M
