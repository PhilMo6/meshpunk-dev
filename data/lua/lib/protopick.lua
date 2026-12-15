--[[
  lib/protopick.lua: the state of a radio's protocol slot and its picker.

      local protopick = require("lib/protopick")
      protopick.slot("ble")      -- the slot's record of _proto_slots(), or nil
      protopick.active("lora")   -- the id the slot holds; "none" without the slot
      local sec = protopick.section(content, "lora", opts)
      sec.refresh()              -- re-reads the slot and re-tags the rows
      protopick.last_switch()    -- the result of the LoRa switch that ended
                                 -- the last session, once; nil when none

  section() draws into `parent` (a flex-wrap container whose nav scope is
  already set): a heading, a status line, one button row per installed
  protocol and an off row. A row's text wraps and the row is as high as its
  text. A row is tagged "[running]" when the slot runs its protocol (never
  the off row), else "[selected]" when it is the saved choice. A tap calls
  _proto_set(name, id, true, <the running app's registry key>), which saves
  the choice; the status line then shows the refusal reason (with "<label>
  off" when the refusal left the slot without a protocol), or
  opts.on_changed(id)'s text when given, or "Switching to <the row's text>"
  for the LoRa slot (its switch runs with the Lua session down, at the next
  pass of the firmware's loop: this session ends there, and the next one
  opens the app again, see take_switch), or what the slot holds now
  ("<label>: <the row's text>" / "<label> off").

  take_switch() is main.lua's: it takes the firmware's result of that switch
  (_proto_switch_take) and returns it, keeping it for last_switch(). The
  result: { slot, id, ok, reason, app } (proto_slot.h ProtoSwitchResult).

  opts (all optional):
    title       heading text; "-- <label> protocol --"
    off_label   text of the off row; "none (<label> off)"
    names       table id -> text of that protocol's row and of the status
                line that names it; a protocol without an entry shows its id
    status      a Label of the caller to write results to; without it the
                section draws its own status line under the heading
    on_changed  function(id) -> text, called after an accepted tap
]]

local lvgl = require("lvgl")

local M = {}

function M.slot(name)
    for _, rec in ipairs(_proto_slots()) do
        if rec.slot == name then return rec end
    end
    return nil
end

function M.active(name)
    local rec = M.slot(name)
    if rec then return rec.active end
    return "none"
end

local last = nil   -- what take_switch took, until last_switch() hands it out

function M.take_switch()
    last = _proto_switch_take()
    return last
end

function M.last_switch()
    local r = last
    last = nil
    return r
end

function M.section(parent, name, opts)
    opts = opts or {}
    local sec = {}
    local rec = M.slot(name)

    if not rec then
        parent:Label { text = opts.title or ("-- " .. name .. " protocol --"),
                       w = lvgl.PCT(100), h = 16 }
        parent:Label { text = "No " .. name .. " radio on this device",
                       w = lvgl.PCT(100), h = 16 }
        function sec.refresh() end
        return sec
    end

    local label = rec.label
    parent:Label { text = opts.title or ("-- " .. label .. " protocol --"),
                   w = lvgl.PCT(100), h = 16 }

    if not rec.chip then
        parent:Label { text = label .. " chip not found", w = lvgl.PCT(100), h = 16 }
        function sec.refresh() end
        return sec
    end

    local status = opts.status
    if not status then
        status = parent:Label { text = "", w = lvgl.PCT(100), h = 16 }
    end

    local rows = {}   -- { id = <id>, lbl = <label>, disp = <display text> }

    local function refresh()
        local r = M.slot(name)
        for _, row in ipairs(rows) do
            local tag = ""
            if row.id ~= "none" and row.id == r.active and r.running then
                tag = "  [running]"
            elseif row.id == r.saved then
                tag = "  [selected]"
            end
            row.lbl.text = row.disp .. tag
        end
    end

    local function add_row(id, disp)
        local btn = parent:Button { w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT }
        local lbl = btn:Label { w = lvgl.PCT(100) }
        rows[#rows + 1] = { id = id, lbl = lbl, disp = disp }
        btn:onClicked(function()
            local ok, reason = _proto_set(name, id, true, require("lib/apps").current_key())
            if not ok then
                -- A switch stops the protocol it replaces first: a refusal
                -- found after that leaves the radio off.
                local now = M.slot(name)
                local off = now and now.active == "none"
                status.text = ((id == "none") and id or disp) .. " refused: " .. (reason or "?")
                    .. (off and (" - " .. label .. " off") or "")
            elseif opts.on_changed then
                status.text = opts.on_changed(id) or ""
            elseif reason == "switching" then
                status.text = "Switching to " .. disp
            else
                local now = M.slot(name).active
                status.text = (now == "none") and (label .. " off")
                    or (label .. ": " .. ((opts.names and opts.names[now]) or now))
            end
            refresh()
        end)
    end

    local list = _proto_list(name)
    for _, p in ipairs(list) do
        add_row(p.id, (opts.names and opts.names[p.id]) or p.id)
    end
    if #list == 0 then
        parent:Label { text = "Get protocols in the App Library", w = lvgl.PCT(100), h = 16 }
    end
    add_row("none", opts.off_label or ("none (" .. label .. " off)"))
    refresh()

    sec.refresh = refresh
    return sec
end

return M
