-- Tools > USB Host — USB-OTG host manager.
-- Puts the device's USB port in host mode to drive USB devices: an audio
-- adapter (all device audio can be routed to it), a keyboard, a thumb drive,
-- and what the downloaded drivers serve. Power for the accessory: the
-- T-Display P4's USB-A socket is powered while the board is on USB power; a
-- board with _device_caps().usb_power (the Wio Tracker L2) powers its USB-C
-- port in host mode; on the others the accessory needs its own power (a
-- powered adapter between).
-- On the S3 boards host mode takes the USB pins from Serial-JTAG, so USB
-- serial (logs + PC file transfer) is DEAD while it runs; Stop restores it
-- (a boot-time self-heal covers resets mid-session). The P4's console is a
-- separate UART bridge and stays up.
-- USB devices (firmware with _usb_port_off) lists the attached devices and
-- switches off the hub port of one behind a hub, which frees its USB
-- channels. Firmware whose _usb_device() has `channels` also keeps such a
-- device off (the Kept off list), shows how many channels are in use, and
-- marks a device whose driver waits for one.
local lvgl  = require("lvgl")
local apps  = require("lib/apps")
local nav   = require("lib/nav")
local theme = require("lib/theme")
local fileman = require("lib/fileman")
local dl_ok, dl = pcall(require, "lib/downloader")

-- The T-Display P4: accessories go into its USB-A socket, and its USB
-- console is a separate UART bridge that stays up in host mode.
local p4 = _device_caps().name == "tdisplay_p4"
-- The board powers its USB-C port in host mode (the Wio Tracker L2).
local port_power = _device_caps().usb_power

-- ── Installed drivers ────────────────────────────────────────────────────────
-- Drivers live one-dir-each under L:/usb_drivers/ or S:/meshpunk/usb_drivers/
-- (the module, its `match` manifest, the store's .version, the other files of
-- its package [+ .disabled]). The firmware loads one when a device that
-- matches its manifest is plugged in, or at once for a device that is
-- already attached when this app installs it (_usb_rescan).
local DRV_BASES = {
    { drive = "L", dir = "L:/usb_drivers" },
    { drive = "S", dir = "S:/meshpunk/usb_drivers" },
}

local function drivers_scan()
    local out = {}
    for _, b in ipairs(DRV_BASES) do
        local ents = fileman.list(b.dir, { sizes = false })
        if ents then
            for _, e in ipairs(ents) do
                if e.type == "dir" then
                    local dir = b.dir .. "/" .. e.name
                    local ver = (dl_ok and dl.read_version) and dl.read_version(dir) or nil
                    out[#out + 1] = {
                        id = e.name, dir = dir, drive = b.drive,
                        version  = (ver and ver.version) or "?",
                        disabled = fileman.exists(dir .. "/.disabled"),
                    }
                end
            end
        end
    end
    return out
end

-- What the installed drivers' `options` files hold (Driver options, below):
-- opts.known = the parsed files by driver name. nil = to be read again, which
-- is set wherever the installed drivers may have changed.
local opts = {}

-- ── Driver offers ────────────────────────────────────────────────────────────
-- An attached device the catalog has a driver for, while that driver is not
-- installed: the page offers the install. A device no driver serves, while
-- an older version of its catalog driver is installed and not disabled (a
-- driver installed under an earlier firmware does not load): the page offers
-- the update. A catalog driver entry carries its
-- match lines (`match`: the lines of its match file, class/subclass/protocol
-- in hex with `*` for any) and, where the driver itself looks closer at its
-- probe, what it looks at: `usages` ("page:usage" in hex) for a driver of one
-- kind of HID device (a HID interface, class 03, then counts only when its
-- report descriptor starts with one of them) and `vids` (vendor IDs in hex)
-- for a driver of some makers' devices. The device's interfaces come from
-- _usb_device().devices[i].ifaces (FW_API 17).

local function field_fits(tok, v)
    if tok == "*" then return true end
    return tonumber(tok, 16) == v
end

local function line_fits(line, f)
    local c, s, p = tostring(line):match("^%s*([%x%*]+)%s*/%s*([%x%*]+)%s*/%s*([%x%*]+)")
    if not c then return false end
    return field_fits(c, f.cls) and field_fits(s, f.sub) and field_fits(p, f.proto)
end

local function usage_fits(drv, f)
    if f.cls ~= 3 or type(drv.usages) ~= "table" or #drv.usages == 0 then return true end
    local key = string.format("%x:%x", f.usage_page or 0, f.usage or 0)
    for _, u in ipairs(drv.usages) do
        if tostring(u):lower() == key then return true end
    end
    return false
end

local function vid_fits(drv, e)
    if type(drv.vids) ~= "table" or #drv.vids == 0 then return true end
    for _, v in ipairs(drv.vids) do
        if tonumber(tostring(v), 16) == e.vid then return true end
    end
    return false
end

-- The catalog driver to offer for device e, and its installed copy
-- (drivers_scan's entry) when the offer is an update; nil when there is
-- none this device can install. `installed`: id -> drivers_scan's entry.
local function driver_for(e, cat_drivers, installed)
    if type(e.ifaces) ~= "table" then return nil end
    local unserved = (e.drivers or "") == ""
    for _, drv in ipairs(cat_drivers) do
        local it = installed[drv.id]
        local wanted = not it
                    or (unserved and not it.disabled and dl.version_newer
                        and dl.version_newer(drv.version, it.version))
        if type(drv.match) == "table" and wanted and vid_fits(drv, e)
           and not dl.fw_required(drv) and not dl.requires_unmet(drv) and #dl.device_files(drv) > 0 then
            for _, f in ipairs(e.ifaces) do
                for _, line in ipairs(drv.match) do
                    if line_fits(line, f) and usage_fits(drv, f) then return drv, it end
                end
            end
        end
    end
    return nil
end

local offers = {
    cat       = nil,      -- the catalog's drivers: a list, false = no catalog to be had, nil = not looked yet
    fetched   = false,    -- the live catalog was asked for once this session
    installed = nil,      -- id -> drivers_scan's entry of the installed driver folders, nil = scan again
    sig       = nil,      -- the device list the offer below was worked out for
    now       = nil,      -- { drv = catalog entry, dev = device entry, it = the installed copy an update replaces }, nil = nothing to offer
}

-- The first device with a driver to offer. The cached catalog is read first;
-- when a device no driver serves finds nothing in it, the live catalog is
-- asked once a session (it answers only with WiFi up).
local function find_offer(devices)
    if not (dl_ok and dl.device_files and dl.requires_unmet) then return nil end
    local any = false
    for _, e in ipairs(devices) do
        if type(e.ifaces) == "table" and #e.ifaces > 0 then any = true end
    end
    if not any then return nil end
    if offers.cat == nil then
        local cat = dl.load_cached_catalog()
        offers.cat = cat and (cat.drivers or {}) or false
    end
    if not offers.installed then
        offers.installed = {}
        for _, it in ipairs(drivers_scan()) do offers.installed[it.id] = it end
    end
    local function search()
        if not offers.cat then return nil end
        for _, e in ipairs(devices) do
            local drv, it = driver_for(e, offers.cat, offers.installed)
            if drv then return { drv = drv, dev = e, it = it } end
        end
        return nil
    end
    local o = search()
    if not o and not offers.fetched then
        local unserved = false
        for _, e in ipairs(devices) do
            if (e.drivers or "") == "" then unserved = true end
        end
        if unserved then
            offers.fetched = true
            local cat = dl.fetch_catalog()
            if cat then
                offers.cat = cat.drivers or {}
                o = search()
            end
        end
    end
    return o
end

local root = apps.new_root()
root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES(), pad_all = 0, border_width = 0, bg_opa = 0 }
root:clear_flag(lvgl.FLAG.SCROLLABLE)

theme.show_background()

local W = lvgl.HOR_RES()
local H = lvgl.VER_RES()

local content = root:Object {
    flex = { flex_direction = "row", flex_wrap = "wrap" },
    w = W, h = H,
    border_width = 0, pad_all = 6, pad_row = 4, bg_opa = 0,
}
nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

-- A block of text on the theme's card, so it reads over any wallpaper: a
-- plain Object gets the theme's card style (its background and its text
-- colour), as on the Read Me app's pages. The box is not scrollable and not
-- clickable, so the page's navigation passes over it, and it is as tall as
-- its text. w = its width (default: the page's). Returns the label.
local function text_box(parent, text, w)
    local box = parent:Object { w = w or lvgl.PCT(100), h = lvgl.SIZE_CONTENT, pad_all = 4 }
    box:clear_flag(lvgl.FLAG.SCROLLABLE)
    box:clear_flag(lvgl.FLAG.CLICKABLE)
    return box:Label { text = text, w = lvgl.PCT(100) }
end

text_box(content, "USB Host", lvgl.PCT(70))
local back_btn = content:Button { w = 50, h = 22 }
back_btn:Label { text = "Home", align = lvgl.ALIGN.CENTER }
back_btn:onClicked(function() apps.go_home() end)

-- Firmware without the USB manager bridge: hint instead of erroring.
if not (_usb_start and _usb_poll) then
    text_box(content, "This firmware build has no USB\nmanager support - rebuild needed.")
    return root
end

-- As tall as its text: on a 320x240 screen a message of two sentences takes
-- three lines of the theme's font.
local status  = text_box(content,
    p4 and "Idle. Start switches the USB port to host mode.\nAccessories go in the USB-A socket."
        or "Idle. Start switches USB to host mode\n(USB serial off until Stop).")
-- One line per attached device (several behind a hub).
local dev_lbl  = text_box(content, "No device.")

-- The driver offer (find_offer): on the page only while there is one.
local offer_btn = content:Button { w = lvgl.PCT(100), h = 28 }
local offer_lbl = offer_btn:Label { text = "", align = lvgl.ALIGN.CENTER }
offer_btn:add_flag(lvgl.FLAG.HIDDEN)

local start_btn = content:Button { w = lvgl.PCT(48), h = 28 }
start_btn:Label { text = "Start", align = lvgl.ALIGN.CENTER }
local stop_btn = content:Button { w = lvgl.PCT(48), h = 28 }
stop_btn:Label { text = "Stop", align = lvgl.ALIGN.CENTER }

-- Persisted toggles. Label reflects the pref; tap flips it.
local route_btn = content:Button { w = lvgl.PCT(100), h = 28 }
local route_lbl = route_btn:Label { text = "", align = lvgl.ALIGN.CENTER }
local spk_btn = content:Button { w = lvgl.PCT(100), h = 28 }
local spk_lbl = spk_btn:Label { text = "", align = lvgl.ALIGN.CENTER }

local function refresh_toggles()
    route_lbl:set { text = "Route audio to USB: " .. (_usb_audio_get() and "ON" or "off") }
    spk_lbl:set   { text = "Speaker stays on: " .. (_usb_speaker_get() and "ON" or "off") }
end
refresh_toggles()

route_btn:onClicked(function()
    _usb_audio_set(not _usb_audio_get())
    refresh_toggles()
end)
spk_btn:onClicked(function()
    _usb_speaker_set(not _usb_speaker_get())
    refresh_toggles()
end)

-- Dynamic driver manager (own view; defined near the bottom).
local show_drivers
local drv_view                  -- its view while it is open
local drv_btn = content:Button { w = lvgl.PCT(100), h = 26 }
drv_btn:Label { text = "USB drivers...", align = lvgl.ALIGN.CENTER }
drv_btn:onClicked(function() if show_drivers then show_drivers() end end)

-- The devices page (own view; defined near the bottom): firmware with
-- _usb_port_off only. dev_msg = its note, dev_sig = what it shows (the
-- device timer builds it again when that changes).
local show_devices
local dev_view
local dev_msg, dev_sig
if _usb_port_off then
    local devs_btn = content:Button { w = lvgl.PCT(100), h = 26 }
    devs_btn:Label { text = "USB devices...", align = lvgl.ALIGN.CENTER }
    devs_btn:onClicked(function() if show_devices then show_devices() end end)
end

-- Log panel: newest lines PREPENDED so results are visible without scrolling.
-- A plain Object, so it has the theme's card colours as the text boxes have;
-- it stays scrollable and focusable, which is how the log is scrolled.
local log_panel = content:Object { w = lvgl.PCT(100), h = 74, pad_all = 4 }
local log_lbl = log_panel:Label { text = "(no output yet)", w = lvgl.PCT(100), h = lvgl.SIZE_CONTENT }

local MAX_LINES = 40
local lines = {}
local function push_line(s)
    table.insert(lines, 1, s)
    if #lines > MAX_LINES then table.remove(lines) end
    log_lbl:set { text = table.concat(lines, "\n") }
end

start_btn:onClicked(function()
    if _usb_running() then status.text = "Already running."; return end
    local ok = _usb_start()
    if not ok then
        status.text = "Start FAILED - see log."
    elseif p4 then
        status.text = "Host starting (watch the log)...\nPlug the accessory into the USB-A socket."
    elseif port_power then
        status.text = "Host starting (watch the log)...\nPlug the accessory in: this port powers it."
    else
        status.text = "Host starting (watch the log)...\nThis port gives no power: plug the accessory in through a powered adapter."
    end
end)

stop_btn:onClicked(function()
    if not _usb_running() then status.text = "Not running."; return end
    _usb_stop()
    status.text = p4 and "Stopping." or "Stopping... USB serial should return\n(replug PC cable if needed)."
end)

-- Dimmed overlay + centered box as its own nav scope (the App Library's
-- modal); the box scrolls when its content is taller than the screen.
local function modal(build)
    local overlay = root:Object {
        w = W, h = H, x = 0, y = 0,
        bg_color = "#000000", bg_opa = 140, border_width = 0, pad_all = 0,
        radius = 0,
    }
    overlay:clear_flag(lvgl.FLAG.SCROLLABLE)
    overlay:add_flag(lvgl.FLAG.CLICKABLE)
    local box = overlay:Object {
        w = W - 40, h = lvgl.SIZE_CONTENT, max_height = H - 16,
        align = lvgl.ALIGN.CENTER,
        radius = 6, border_width = 1, pad_all = 8, pad_row = 4,
        flex = { flex_direction = "column", flex_wrap = "nowrap" },
    }
    nav.push(box)
    local closed = false
    local function close()
        if closed then return end
        closed = true
        nav.pop()
        overlay:delete()
    end
    build(box, close)
end

-- Where a new driver goes, the user's choice: the internal drive (a driver
-- there loads without the SD card) or the SD card, each with its free space.
-- `apps_named` (the names of apps the user chose to install) asks the same
-- for those apps instead. A drive that is not mounted or has less than
-- dl.LOW_SPACE free gets no button. cb(loc, base) on a choice; Cancel closes
-- the box and nothing is installed.
local function pick_location(cb, apps_named)
    local drives = {}
    for _, d in ipairs(fileman.drives()) do drives[d.id] = d end
    modal(function(box, close)
        box:Label { text = apps_named and ("Install " .. apps_named .. " where?") or "Install the driver where?",
                    w = lvgl.PCT(100) }
        local function option(d, name, button, note, loc, base)
            local free = d.mounted and d.total and (d.total - (d.used or 0)) or nil
            local usable = d.mounted and not (free and free < dl.LOW_SPACE)
            local text
            if not d.mounted then
                text = name .. ": not mounted."
            elseif free and free < dl.LOW_SPACE then
                text = name .. ": " .. fileman.size_str(free) .. " free, too little for "
                    .. (apps_named and "it." or "a driver.")
            elseif free then
                text = name .. ": " .. fileman.size_str(free) .. " free."
            else
                text = name .. ": mounted."
            end
            if usable and note then text = text .. " " .. note end
            box:Label { text = text, w = lvgl.PCT(100) }
            if usable then
                local b = box:Button { w = lvgl.PCT(100), h = 28 }
                b:Label { text = button, align = lvgl.ALIGN.CENTER }
                b:onClicked(function()
                    close()
                    cb(loc, base)
                end)
            end
        end
        option(drives.L or { mounted = true }, "Internal", "Internal",
               (not apps_named) and "Recommended: a driver here loads without the SD card." or nil,
               "internal", "L:/usb_drivers")
        option(drives.S or { mounted = false }, "SD card", "SD card",
               nil, "sd", "S:/meshpunk/usb_drivers")
        local c = box:Button { w = lvgl.PCT(100), h = 28 }
        c:Label { text = "Cancel", align = lvgl.ALIGN.CENTER }
        c:onClicked(close)
    end)
end

-- ── The apps a driver works with ─────────────────────────────────────────────
-- A driver's catalog entry can name apps (`apps`, as a protocol's does): the
-- Gamepad app holds the gamepad driver's pad layouts and mapping. After a
-- driver installs or updates, the ones on neither drive and the installed
-- ones the catalog has a newer version of are offered, the user's choice:
-- Install / Update = the drive pick when one of them is new, then each
-- installs or updates as the App Library does (lib/downloader; a new app
-- goes into <drive>:<apps base>/<category>/<name>, an update stays in its
-- folder) and the launcher registry is refreshed; Not now = nothing.

-- An app's folder on drive loc (the App Library's target_dir).
local function app_dir_for(ae, loc)
    local dir = ((loc == "sd") and "S" or "L") .. ":" .. apps.paths()[loc]
    if type(ae.category) == "string" and ae.category ~= "" then dir = dir .. "/" .. ae.category end
    return fileman.normalize(dir .. "/" .. ae.name)
end

local function notice(text)
    modal(function(box, close)
        box:Label { text = text, w = lvgl.PCT(100) }
        local ok = box:Button { w = lvgl.PCT(100), h = 28 }
        ok:Label { text = "OK", align = lvgl.ALIGN.CENTER }
        ok:onClicked(close)
    end)
end

local function offer_driver_apps(e)
    if not (dl_ok and dl.fw_required and dl.requires_unmet and dl.version_newer and dl.read_version
            and apps.is_app and apps.paths) then return end
    if not (type(e.apps) == "table" and #e.apps > 0) then return end
    local cat = dl.load_cached_catalog() or dl.fetch_catalog()
    -- todo: { ae = catalog entry } for a new app, plus loc and dir (its
    -- installed folder) for an update.
    local todo, new, upd, named = {}, {}, {}, {}
    for _, id in ipairs(e.apps) do
        for _, ae in ipairs((cat and cat.apps) or {}) do
            if ae.id == id and not dl.fw_required(ae) and not dl.requires_unmet(ae) then
                local at = (apps.is_app(app_dir_for(ae, "internal")) and "internal")
                        or (apps.is_app(app_dir_for(ae, "sd")) and "sd") or nil
                if not at then
                    todo[#todo + 1] = { ae = ae }
                    new[#new + 1] = ae.name
                    named[#named + 1] = ae.name
                else
                    local dir = app_dir_for(ae, at)
                    local v = dl.read_version(dir)
                    if v and dl.version_newer(ae.version, v.version) then
                        todo[#todo + 1] = { ae = ae, loc = at, dir = dir }
                        upd[#upd + 1] = ae.name
                        named[#named + 1] = ae.name .. " " .. tostring(ae.version)
                    end
                end
            end
        end
    end
    if #todo == 0 then return end
    local new_list = table.concat(new, ", ")
    local function install(loc)
        local i, lines = 0, {}
        local function next_app()
            i = i + 1
            local t = todo[i]
            if not t then
                pcall(apps.refresh)
                notice(table.concat(lines, "\n"))
                return
            end
            local ae = t.ae
            if t.dir then
                dl.run_install(root, {
                    entry = ae, kind = "apps", loc = t.loc, final_dir = t.dir, old_dir = t.dir,
                    on_done = function(err)
                        lines[#lines + 1] = err and (ae.name .. ": " .. tostring(err))
                                            or (ae.name .. " is updated.")
                        next_app()
                    end,
                })
                return
            end
            local dir = app_dir_for(ae, loc)
            if fileman.exists(dir) then
                lines[#lines + 1] = ae.name .. ": a folder with that name is in the way (" .. dir .. ")."
                next_app()
                return
            end
            dl.run_install(root, {
                entry = ae, kind = "apps", loc = loc, final_dir = dir,
                on_done = function(err)
                    lines[#lines + 1] = err and (ae.name .. ": " .. tostring(err))
                                        or (ae.name .. " is installed.")
                    next_app()
                end,
            })
        end
        next_app()
    end
    local ask, button
    if #upd == 0 then
        ask = (#todo > 1) and "Install them too?" or "Install it too?"
        button = "Install " .. new_list
    elseif #new == 0 then
        ask = (#todo > 1) and "Update them too?" or "Update it too?"
        button = "Update " .. table.concat(upd, ", ")
    else
        ask = "Install " .. new_list .. " and update " .. table.concat(upd, ", ") .. " too?"
        button = "Install and update"
    end
    modal(function(box, close)
        box:Label { text = "The " .. (e.name or e.id) .. " driver works with " .. table.concat(named, ", ")
                        .. ". " .. ask,
                    w = lvgl.PCT(100) }
        local yes = box:Button { w = lvgl.PCT(100), h = 28 }
        yes:Label { text = button, align = lvgl.ALIGN.CENTER }
        yes:onClicked(function()
            close()
            if #new == 0 then
                install(nil)
                return
            end
            pick_location(function(loc) install(loc) end, new_list)
        end)
        local no = box:Button { w = lvgl.PCT(100), h = 28 }
        no:Label { text = "Not now", align = lvgl.ALIGN.CENTER }
        no:onClicked(close)
    end)
end

-- Installs catalog driver e. An update stays where the installed copy `it`
-- (drivers_scan's entry) is; a new driver goes where the user picks
-- (pick_location), and on Cancel there nothing is installed and on_done is
-- not called. After it installs, the apps it works with are offered
-- (offer_driver_apps).
local function driver_install(e, it, on_done)
    local function run(loc, final)
        dl.run_install(root, {
            entry = e, kind = "drivers", loc = loc,
            final_dir = final,
            old_dir = it and it.dir or nil,
            on_done = function(err)
                on_done(err)
                if not err then offer_driver_apps(e) end
            end,
        })
    end
    if it then
        run((it.drive == "L") and "internal" or "sd", it.dir)
    else
        pick_location(function(loc, base) run(loc, base .. "/" .. e.id) end)
    end
end

-- Shows offer `o` (find_offer's result) or takes the button off the page. A
-- new offer says so in the status line and takes the focus.
local function set_offer(o)
    local was = offers.now
    offers.now = o
    if not o then
        offer_btn:add_flag(lvgl.FLAG.HIDDEN)
        return
    end
    local name = o.drv.name or o.drv.id
    local what = (o.dev.product ~= "" and o.dev.product) or "this device"
    offer_lbl.text = o.it and ("Update driver: " .. name .. " to " .. o.drv.version)
                           or ("Install driver: " .. name)
    offer_btn:clear_flag(lvgl.FLAG.HIDDEN)
    if not was or was.drv.id ~= o.drv.id then
        if o.it then
            status.text = "The installed " .. name .. " driver (" .. o.it.version .. ") does not serve " .. what
                .. ".\nThe App Library has " .. o.drv.version .. ". Update it below."
        else
            status.text = "The App Library has a driver for " .. what .. ":\n" .. name .. ". Install it below."
        end
        if not drv_view and not dev_view then nav.set_focused(offer_btn) end
    end
end

-- Installs or updates the offered driver, then has the firmware start it for
-- the device that is attached.
offer_btn:onClicked(function()
    local o = offers.now
    if not o then return end
    local e = o.drv
    driver_install(e, o.it, function(err)
        if err then status.text = tostring(err) return end
        offers.installed, offers.sig = nil, nil     -- worked out again at the next status tick
        opts.known = nil
        set_offer(nil)
        local started = _usb_rescan and _usb_rescan()
        status.text = "Driver " .. (e.name or e.id) .. " " .. e.version .. " installed."
            .. (started and "" or "\nIt starts when the device is plugged in again.")
    end)
end)

-- Drain the C-side log ring; cheap when idle (one nil poll).
apps.add_timer { period = 200, cb = function()
    local n = 0
    while n < 20 do
        local line = _usb_poll()
        if not line then break end
        push_line(line)
        n = n + 1
    end
end }

-- The thumb drive's size, or that it is not mounted, for its device's line.
local function drive_note(d)
    if d.msc then
        if d.msc_mb >= 1024 then
            return string.format("  [U: %.1fGB]", d.msc_mb / 1024)
        end
        return string.format("  [U: %dMB]", math.floor(d.msc_mb))
    elseif d.msc_mb and d.msc_mb > 0 then
        return "  [storage: not mounted]"
    end
    return ""
end

-- The parsed `options` file of the installed driver `name`, false without one.
-- Read once a driver: the status timer asks every second.
function opts.about(name)
    opts.known = opts.known or {}
    if opts.known[name] == nil then
        opts.known[name] = false
        for _, b in ipairs(DRV_BASES) do
            local text = fileman.read(b.dir .. "/" .. name .. "/options")
            if text then
                opts.known[name] = opts.parse(text)
                break
            end
        end
    end
    return opts.known[name]
end

-- What the drivers serving device `e` say about it: the kind of device (nil =
-- they name none) and their status lines ("" = none).
local function driver_says(e)
    local kind, status = nil, ""
    for name in (e.drivers or ""):gmatch("[^,]+") do
        local o = opts.about(name)
        if o then
            kind = kind or o.kind
            local now = o.status and _usb_drv_read and _usb_drv_read(name)
            if type(now) == "string" and now ~= "" then status = status .. "  " .. now end
        end
    end
    return kind, status
end

-- One entry of _usb_device().devices: product [kind] (its drivers), with the
-- audio adapter's stream format and the thumb drive's size on their lines.
-- The kind is what the device's driver calls it, else what the firmware makes
-- of its USB class ("other" for a class of the maker's own); a driver's status
-- line follows (a display adapter's: the monitor and its mode).
-- e.waiting: a driver of the device waits for a free USB channel.
local function device_line(e, d)
    local kind, says = driver_says(e)
    local s = string.format("%s [%s]", (e.product ~= "" and e.product) or "device", kind or e.kind)
    local drv = e.drivers or ""
    if drv == "" then return s .. "  (no driver)" end
    s = s .. "  (" .. drv .. (e.waiting and ": waits for a USB channel" or "") .. ")" .. says
    local list = "," .. drv .. ","
    if list:find(",audio,", 1, true) and (e.rate or 0) > 0 then
        s = s .. string.format("  %dHz/%dbit%s", e.rate, e.bits, d.streaming and "  >>USB" or "")
    end
    if list:find(",msc,", 1, true) then s = s .. drive_note(d) end
    return s
end

-- What the devices page shows, as one string: the attached devices, their
-- drivers, whether one waits for a channel and what they say, how many are
-- switched off, and how many channels are in use (d = _usb_device()).
local function devices_sig(d)
    if not (d and d.devices) then return _usb_running() and "empty" or "off" end
    local s = {}
    for _, e in ipairs(d.devices) do
        local _, says = driver_says(e)
        s[#s + 1] = string.format("%d:%s%s", e.addr or 0, e.drivers or "", e.waiting and "?" or "") .. says
    end
    return table.concat(s, " ") .. "|off " .. #(d.off or {}) .. "|ch " .. tostring(d.channels and d.channels.in_use)
end

-- Device status. d.devices: firmware that serves several devices at once
-- (FW_API 17); one line per device, then one per device switched off
-- (d.off). Without it, the one device's line. The devices page, while it is
-- open, is built again when what it shows changes.
apps.add_timer { period = 1000, cb = function()
    local d = _usb_device()
    if dev_view and devices_sig(d) ~= dev_sig then show_devices() end
    if d and d.devices then
        local out, sig = {}, {}
        for _, e in ipairs(d.devices) do
            out[#out + 1] = device_line(e, d)
            sig[#sig + 1] = string.format("%d:%04x:%04x:%s", e.addr or 0, e.vid or 0, e.pid or 0, e.drivers or "")
        end
        for _, o in ipairs(d.off or {}) do
            out[#out + 1] = string.format("%s: switched off (hub port %d)",
                                          (o.product ~= "" and o.product) or "device", o.port)
        end
        dev_lbl.text = #out > 0 and table.concat(out, "\n") or "Host on. Waiting for device..."
        -- The offer is worked out when the attached devices or their drivers
        -- change, not every second.
        sig = table.concat(sig, " ")
        if sig ~= offers.sig then
            offers.sig = sig
            set_offer(find_offer(d.devices))
        end
    elseif d then
        local s = string.format("%s [%s]", (d.product ~= "" and d.product) or "device", d.kind)
        if d.kind == "audio" and d.rate > 0 then
            s = s .. string.format("  %dHz/%dbit%s", d.rate, d.bits,
                                   d.streaming and "  >>USB" or "")
        end
        if d.kbd then s = s .. "  [kbd]" end
        dev_lbl.text = s .. drive_note(d)
    elseif _usb_running() then
        dev_lbl.text = "Host on. Waiting for device..."
    else
        dev_lbl.text = "No device."
    end
    if not (d and d.devices) and offers.sig then
        offers.sig = nil
        set_offer(nil)
    end
end }

-- ── Dynamic driver manager ───────────────────────────────────────────────────
-- The installed drivers (drivers_scan, at the top) and the catalog's. A
-- driver installed here starts at once for a device that is attached
-- (_usb_rescan, FW_API 17; on older firmware at the next plug); Disable and
-- Remove apply at the next plug, never a restart. All store calls are guarded
-- so a store-updated copy of this app degrades gracefully on older firmware
-- (no _usb_drivers).

local function drivers_close()
    -- Pop-before-delete: re-point nav at the main page, THEN drop the view.
    content:clear_flag(lvgl.FLAG.HIDDEN)
    nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })
    if drv_view then drv_view:delete(); drv_view = nil end
    -- The installed drivers may have changed: the offer is worked out again,
    -- and their options files are read again.
    offers.installed, offers.sig = nil, nil
    opts.known = nil
end

local function drivers_live()
    local map, pool = {}, nil
    if _usb_drivers then
        local ok, list, p = pcall(_usb_drivers)
        if ok and type(list) == "table" then
            for _, d in ipairs(list) do map[d.name] = d end
            pool = p
        end
    end
    return map, pool
end

-- Flat driver dirs only (.drv.elf/match/.version/.disabled) — a tiny loop
-- beats dragging in the task_remove progress machinery.
local function drivers_remove(dir)
    local ents = fileman.list(dir, { sizes = false }) or {}
    for _, e in ipairs(ents) do fileman.remove(dir .. "/" .. e.name) end
    fileman.remove(dir)
end

-- The App Library's drivers as the page lists them: the cached catalog when
-- the page first opens (no network), the live one after Refresh. nil = not
-- looked yet, false = no catalog to be had.
local drv_cat = nil

-- ── Driver options ───────────────────────────────────────────────────────────
-- A driver's package may hold an `options` file: the settings this app shows
-- for it and saves to the `conf` file in its folder, and what the driver says
-- about its devices. The file is data:
--   kind <text>                 what its devices are, in the device list
--   <conf key> = <label>        an option
--     <value> = <label>         a choice of it (indented); the first one is
--                               the default and writes no conf line
--   live                        the running driver takes "reload": it reads
--                               its conf again and applies it at once
--   status                      the line the driver publishes is a status text
--   # ...                       a comment
-- Other lines are passed over. A save replaces the option's conf line and
-- keeps every other line of the file.

-- The file's text as { kind, live, status, list = { { key, label, choices = {
-- { value, label }, ... } }, ... } }; an option without a choice is left out.
function opts.parse(text)
    local o = { live = false, status = false, list = {} }
    local all, cur = {}, nil
    for line in text:gmatch("[^\r\n]+") do
        if not line:match("^%s*#") then
            local indent, k, v = line:match("^(%s*)([^=%s][^=]-)%s*=%s*(.-)%s*$")
            if k and indent ~= "" then
                if cur then cur.choices[#cur.choices + 1] = { value = k, label = v } end
            elseif k then
                cur = { key = k, label = v, choices = {} }
                all[#all + 1] = cur
            else
                local word = line:match("^(%a+)%s*$")
                if word == "live" then o.live = true end
                if word == "status" then o.status = true end
                o.kind = line:match("^kind%s+(.-)%s*$") or o.kind
            end
        end
    end
    for _, op in ipairs(all) do
        if #op.choices > 0 then o.list[#o.list + 1] = op end
    end
    return o
end

-- The lines of the conf file in driver folder `dir` (none without the file).
function opts.conf_lines(dir)
    local out = {}
    local data = fileman.read(dir .. "/conf")
    if data then
        for line in data:gmatch("[^\r\n]+") do out[#out + 1] = line end
    end
    return out
end

-- The choice of option `op` the conf lines hold: its default without a line,
-- and a value the options file does not list as it stands.
function opts.current(lines, op)
    for _, line in ipairs(lines) do
        local k, v = line:match("^([^=]+)=(.-)%s*$")
        if k == op.key then
            for _, c in ipairs(op.choices) do
                if c.value == v then return c end
            end
            return { value = v, label = v }
        end
    end
    return op.choices[1]
end

-- Saves `choice` of option `op` in dir's conf: the option's line replaced
-- (none for the default), the other lines kept; a conf left empty is
-- removed. True, or false and why not.
function opts.save(dir, op, choice)
    local out = {}
    for _, line in ipairs(opts.conf_lines(dir)) do
        if line:match("^([^=]+)=") ~= op.key then out[#out + 1] = line end
    end
    if choice.value ~= op.choices[1].value then out[#out + 1] = op.key .. "=" .. choice.value end
    if #out == 0 then
        if fileman.exists(dir .. "/conf") then return fileman.remove(dir .. "/conf") end
        return true
    end
    return fileman.write(dir .. "/conf", table.concat(out, "\n") .. "\n")
end

-- The options page of installed driver `it` (drivers_scan's entry), in the
-- drivers page's place; Back builds the drivers page again. One block an
-- option: its label, then a button with the choice in force, which opens the
-- list of choices. A pick is saved at once. With `live` and the driver
-- running it is also applied ("reload"); else it takes effect when the device
-- is plugged in again or host mode starts. With `status` and the driver
-- running the note ends with the driver's published line. `msg` replaces the
-- note's first part (the result of the last pick).
function opts.show(it, name, msg)
    local o = opts.parse(fileman.read(it.dir .. "/options") or "")
    content:add_flag(lvgl.FLAG.HIDDEN)
    local old_view = drv_view
    drv_view = root:Object {
        flex = { flex_direction = "row", flex_wrap = "wrap" },
        w = W, h = H,
        border_width = 0, pad_all = 6, pad_row = 6, bg_opa = 0,
    }
    -- Re-point nav BEFORE deleting the old view (pop-before-delete rule).
    nav.replace(drv_view, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })
    if old_view then old_view:delete() end
    local view = drv_view

    text_box(drv_view, name .. " options", lvgl.PCT(70))
    local back = drv_view:Button { w = 60, h = 28 }
    back:Label { text = "Back", align = lvgl.ALIGN.CENTER }
    back:onClicked(function() show_drivers() end)

    local st = drivers_live()[it.id]
    local running = _usb_running() and st ~= nil and st.running == true
    local applies = o.live and running and _usb_drv_write ~= nil
    local later = "It takes effect the next time the device is plugged in or host mode starts."
    local note = msg or (applies and "A choice is saved and applied at once."
                                  or ("A choice is saved. " .. later))
    if o.status and running and _usb_drv_read then
        local now = _usb_drv_read(it.id)
        if type(now) == "string" and now ~= "" then note = note .. "\nNow: " .. now end
    end
    text_box(drv_view, note)

    local function pick(op, choice)
        local ok, err = opts.save(it.dir, op, choice)
        if not ok then
            opts.show(it, name, "Not saved: " .. tostring(err or "the file was not written") .. ".")
            return
        end
        if applies and _usb_drv_write(it.id, "reload") == true then
            opts.show(it, name, "Saved and applied.")
            -- The driver's line follows its mode change: the page is built
            -- once more for it, when it is still this page.
            if o.status then
                local shown = drv_view
                local t
                t = apps.add_timer { period = 1500, cb = function()
                    t:delete()
                    if drv_view == shown then opts.show(it, name, "Saved and applied.") end
                end }
            end
        else
            opts.show(it, name, "Saved. " .. later)
        end
    end

    local lines = opts.conf_lines(it.dir)
    for _, op in ipairs(o.list) do
        local cur = opts.current(lines, op)
        text_box(view, op.label)
        local ob = view:Button { w = lvgl.PCT(100), h = 28 }
        ob:Label { text = cur.label, align = lvgl.ALIGN.CENTER }
        ob:onClicked(function()
            modal(function(box, close)
                box:Label { text = op.label, w = lvgl.PCT(100) }
                for _, c in ipairs(op.choices) do
                    local cb = box:Button { w = lvgl.PCT(100), h = 28 }
                    cb:Label { text = (c.value == cur.value and "* " or "") .. c.label, align = lvgl.ALIGN.CENTER }
                    cb:onClicked(function()
                        close()
                        pick(op, c)
                    end)
                end
                local x = box:Button { w = lvgl.PCT(100), h = 28 }
                x:Label { text = "Cancel", align = lvgl.ALIGN.CENTER }
                x:onClicked(close)
            end)
        end)
    end
end

-- The page: one block a driver, its line of text (the name, the version,
-- where it is installed and whether it is in use, then the catalog's
-- description) and its buttons under it, each as wide as the page or half of
-- it; a driver with options has an Options button. `msg` replaces the note
-- under the title (the result of the last action).
show_drivers = function(msg)
    content:add_flag(lvgl.FLAG.HIDDEN)
    local old_view = drv_view
    drv_view = root:Object {
        flex = { flex_direction = "row", flex_wrap = "wrap" },
        w = W, h = H,
        border_width = 0, pad_all = 6, pad_row = 6, bg_opa = 0,
    }
    -- Re-point nav BEFORE deleting the old view (pop-before-delete rule).
    nav.replace(drv_view, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })
    if old_view then old_view:delete() end

    text_box(drv_view, "USB drivers", lvgl.PCT(70))
    local back = drv_view:Button { w = 60, h = 28 }
    back:Label { text = "Back", align = lvgl.ALIGN.CENTER }
    back:onClicked(drivers_close)

    if not _usb_drivers then
        text_box(drv_view, "This firmware is too old for downloaded drivers.")
        return
    end
    text_box(drv_view, msg or "Disable and Remove take effect the next time the device is plugged in.")

    local live, pool = drivers_live()
    local inst = {}
    for _, it in ipairs(drivers_scan()) do inst[it.id] = it end
    if drv_cat == nil and dl_ok then
        local cat = dl.load_cached_catalog()
        drv_cat = cat and (cat.drivers or {}) or false
    end

    -- e = the catalog's entry (nil for a driver the catalog does not have),
    -- it = the installed driver (nil when it is not installed).
    local function block(e, it)
        local name = (e and (e.name or e.id)) or it.id
        local text
        if it then
            local st = live[it.id]
            local state = it.disabled and "disabled"
                       or (st and st.running and "running")
                       or (st and st.active and "loaded")
                       or "not in use"
            text = string.format("%s %s: installed on %s, %s", name, it.version,
                                 it.drive == "L" and "the internal drive" or "the SD card", state)
        else
            text = string.format("%s %s: not installed", name, e.version)
        end
        if e and type(e.description) == "string" and e.description ~= "" then
            text = text .. "\n" .. e.description
        end
        text_box(drv_view, text)

        local gated = e and dl.fw_required and dl.fw_required(e)
        local newer = e and it and dl.version_newer and dl.version_newer(e.version, it.version)
        if e and not gated and (not it or newer) then
            local b = drv_view:Button { w = lvgl.PCT(100), h = 28 }
            b:Label { text = it and ("Update to " .. e.version) or "Install", align = lvgl.ALIGN.CENTER }
            b:onClicked(function()
                driver_install(e, it, function(ierr)
                    if ierr then show_drivers(tostring(ierr)) return end
                    if _usb_rescan then _usb_rescan() end
                    show_drivers(name .. " " .. e.version .. " is installed.")
                end)
            end)
        elseif gated and (not it or newer) then
            text_box(drv_view, "This version needs a firmware update.")
        end
        if it then
            local en = drv_view:Button { w = lvgl.PCT(48), h = 28 }
            en:Label { text = it.disabled and "Enable" or "Disable", align = lvgl.ALIGN.CENTER }
            en:onClicked(function()
                if it.disabled then fileman.remove(it.dir .. "/.disabled")
                else fileman.write(it.dir .. "/.disabled", "1") end
                show_drivers()   -- rebuild with fresh state
            end)
            local rm = drv_view:Button { w = lvgl.PCT(48), h = 28 }
            rm:Label { text = "Remove", align = lvgl.ALIGN.CENTER }
            rm:onClicked(function()
                drivers_remove(it.dir)
                show_drivers(name .. " is removed.")
            end)
            -- Its options, when its package describes any.
            local otext = fileman.read(it.dir .. "/options")
            if otext and #opts.parse(otext).list > 0 then
                local ob = drv_view:Button { w = lvgl.PCT(100), h = 28 }
                ob:Label { text = "Options", align = lvgl.ALIGN.CENTER }
                ob:onClicked(function() opts.show(it, name) end)
            end
        end
    end

    -- The catalog's drivers in its order, then the installed ones it does
    -- not have. A catalog driver this device cannot run is listed only when
    -- it is installed.
    local shown, count = {}, 0
    for _, e in ipairs(drv_cat or {}) do
        local it = inst[e.id]
        local fits = not (dl.requires_unmet and dl.requires_unmet(e))
                     and (not dl.device_files or #dl.device_files(e) > 0)
        if it or fits then
            block(e, it)
            shown[e.id] = true
            count = count + 1
        end
    end
    local rest = {}
    for id in pairs(inst) do
        if not shown[id] then rest[#rest + 1] = id end
    end
    table.sort(rest)
    for _, id in ipairs(rest) do
        block(nil, inst[id])
        count = count + 1
    end
    if count == 0 then
        text_box(drv_view, "No drivers installed.")
    end

    -- The live catalog (WiFi); the page is built again with it.
    if dl_ok then
        if not drv_cat then
            text_box(drv_view, "The App Library's drivers are not listed yet.")
        end
        local fetch = drv_view:Button { w = lvgl.PCT(100), h = 28 }
        fetch:Label { text = "Refresh from App Library", align = lvgl.ALIGN.CENTER }
        fetch:onClicked(function()
            local cat, err = dl.fetch_catalog()
            if not cat then
                show_drivers("The App Library did not answer: " .. tostring(err or "no connection") .. ".")
                return
            end
            drv_cat = cat.drivers or {}
            show_drivers(#drv_cat .. " drivers in the App Library.")
        end)
    end
    if pool then
        text_box(drv_view, string.format("Driver memory free: %d KB", math.floor(pool / 1024)))
    end
end

-- ── Devices kept switched off ───────────────────────────────────────────────
-- OFF_FILE lists them, one a line: "VVVV:PPPP name" (VID and PID in hex).
-- Firmware whose _usb_device() has `channels` reads the file when host mode
-- starts and at each _usb_port_off, OFF_MAX lines of it, and refuses a
-- listed device behind a hub whenever it enumerates (usb_core.cpp,
-- kept_filter): its hub port is disabled and it takes no USB channel.
local OFF_FILE = "L:/meshpunk/usb_off"
local OFF_MAX  = 16

local function kept_read()
    local out = {}
    local data = fileman.read(OFF_FILE)
    if not data then return out end
    for line in data:gmatch("[^\r\n]+") do
        local v, p, name = line:match("^(%x+):(%x+)%s*(.-)%s*$")
        if v then out[#out + 1] = { vid = tonumber(v, 16), pid = tonumber(p, 16), name = name } end
    end
    return out
end

-- The list written as the file; an empty list removes the file.
local function kept_write(list)
    if #list == 0 then
        if fileman.exists(OFF_FILE) then return fileman.remove(OFF_FILE) end
        return true
    end
    local t = {}
    for _, k in ipairs(list) do
        t[#t + 1] = string.format("%04X:%04X %s", k.vid, k.pid, k.name or "")
    end
    fileman.mkdir("L:/meshpunk")
    return fileman.write(OFF_FILE, table.concat(t, "\n") .. "\n")
end

local function kept_has(vid, pid)
    for _, k in ipairs(kept_read()) do
        if k.vid == vid and k.pid == pid then return true end
    end
    return false
end

-- The device joins the list: true, or false and why not.
local function kept_add(vid, pid, name)
    local list = kept_read()
    for _, k in ipairs(list) do
        if k.vid == vid and k.pid == pid then return true end
    end
    if #list >= OFF_MAX then return false, OFF_MAX .. " devices are kept off already" end
    -- One line of text, 40 characters at most.
    local clean = tostring(name or ""):gsub("%c", " "):gsub("%s+$", ""):sub(1, 40)
    list[#list + 1] = { vid = vid, pid = pid, name = clean }
    return kept_write(list)
end

local function kept_remove(vid, pid)
    local out = {}
    for _, k in ipairs(kept_read()) do
        if not (k.vid == vid and k.pid == pid) then out[#out + 1] = k end
    end
    return kept_write(out)
end

-- ── Devices page ─────────────────────────────────────────────────────────────
-- The attached devices, one block each, with Switch off for a device behind
-- a hub (_usb_port_off, FW_API 17): the firmware switches off that hub port,
-- the device goes as on an unplug and the USB channels it took are free
-- again. `msg` replaces the note under the title until what the page shows
-- changes.
--
-- Firmware that keeps devices off (its _usb_device() has `channels`): Switch
-- off also puts the device on the Kept off list (OFF_FILE), so it is
-- switched off again whenever it attaches, and each device on the list has
-- Switch back on, which takes it off the list and restarts host mode. The
-- page also gives the channel count there, and says which device waits for
-- a channel.
--
-- Older firmware: a switched-off device comes back when it is plugged in
-- again, or when host mode starts again (Switch them back on).

local function devices_close()
    -- Pop-before-delete: re-point nav at the main page, THEN drop the view.
    content:clear_flag(lvgl.FLAG.HIDDEN)
    nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })
    if dev_view then dev_view:delete(); dev_view = nil end
    dev_msg, dev_sig = nil, nil
end

-- Host mode stops, and starts again once it has stopped: the hub's ports
-- start over, so every device that was switched off comes back, but for the
-- ones kept off. done_msg: the devices page's note once it has started.
local restarting = false
local function host_restart(done_msg)
    if restarting then return end
    restarting = true
    _usb_stop()
    status.text = "Host restarting..."
    local t
    t = apps.add_timer { period = 250, cb = function()
        if _usb_running() then return end
        t:delete()
        restarting = false
        local ok = _usb_start()
        status.text = ok and "Host started again." or "Start FAILED - see log."
        if dev_view then
            show_devices(ok and (done_msg or "Host mode started again: the devices that were switched off come back.")
                            or "Host mode did not start again: see the log on the main page.")
        end
    end }
end

show_devices = function(msg)
    dev_msg = msg
    content:add_flag(lvgl.FLAG.HIDDEN)
    local old_view = dev_view
    dev_view = root:Object {
        flex = { flex_direction = "row", flex_wrap = "wrap" },
        w = W, h = H,
        border_width = 0, pad_all = 6, pad_row = 6, bg_opa = 0,
    }
    -- Re-point nav BEFORE deleting the old view (pop-before-delete rule).
    nav.replace(dev_view, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })
    if old_view then old_view:delete() end

    text_box(dev_view, "USB devices", lvgl.PCT(70))
    local back = dev_view:Button { w = 60, h = 28 }
    back:Label { text = "Back", align = lvgl.ALIGN.CENTER }
    back:onClicked(devices_close)

    local d = _usb_device()
    dev_sig = devices_sig(d)
    local kept = kept_read()
    -- The firmware keeps devices off: known from an attached device's table,
    -- or from a list this app could only have written on such firmware.
    local keeps = (d ~= nil and d.channels ~= nil) or #kept > 0
    -- One box: the page's note and, on firmware that counts them, how many
    -- USB channels are in use.
    local note = msg or (keeps and "Switch off frees the USB channels of a device behind a hub and keeps it off, until Switch back on."
                               or "Switch off frees the USB slots of a device behind a hub. It comes back when it is plugged in again, or with Switch them back on.")
    if d and d.channels and (d.channels.total or 0) > 0 then
        note = note .. string.format("\nUSB channels: %d of %d in use", d.channels.in_use or 0, d.channels.total)
    end
    text_box(dev_view, note)

    if not _usb_running() then
        text_box(dev_view, "Host mode is off: Start it on the main page.")
    else
        local devs = (d and d.devices) or {}
        for _, e in ipairs(devs) do
            local port = e.port or 0
            local text = device_line(e, d) .. "\n" .. (port > 0 and ("Hub port " .. port) or "On the board's own port")
            if e.waiting then
                text = text .. "\nWaits for a free USB channel: unplug or switch off another device."
            end
            text_box(dev_view, text)
            if port > 0 then
                local name = (e.product ~= "" and e.product) or "The device"
                local b = dev_view:Button { w = lvgl.PCT(100), h = 28 }
                b:Label { text = "Switch off", align = lvgl.ALIGN.CENTER }
                b:onClicked(function()
                    local vid, pid = e.vid or 0, e.pid or 0
                    local fw_keeps = d.channels ~= nil
                    -- On the list first: the firmware's log line then says
                    -- the device is kept off.
                    local had = fw_keeps and kept_has(vid, pid)
                    if fw_keeps and not had then
                        local kok, kerr = kept_add(vid, pid, e.product)
                        if not kok then
                            show_devices("Not switched off: " .. tostring(kerr or "the list was not saved") .. ".")
                            return
                        end
                    end
                    local ok, err = _usb_port_off(e.addr)
                    if not ok and fw_keeps and not had then kept_remove(vid, pid) end
                    show_devices(ok and (name .. (fw_keeps and " is switched off and stays off."
                                                            or " is being switched off."))
                                    or ("Not switched off: " .. tostring(err) .. "."))
                end)
            end
        end
        if #devs == 0 then
            text_box(dev_view, "No device is attached.")
        end
    end

    -- The devices kept off, attached or not, each with its Switch back on.
    for i, k in ipairs(kept) do
        local name = (k.name ~= "" and k.name) or string.format("%04X:%04X", k.vid, k.pid)
        text_box(dev_view, (i == 1 and "Kept off:\n" or "") .. name)
        local on = dev_view:Button { w = lvgl.PCT(100), h = 28 }
        on:Label { text = "Switch back on", align = lvgl.ALIGN.CENTER }
        on:onClicked(function()
            local ok, err = kept_remove(k.vid, k.pid)
            if not ok then
                show_devices("Not switched back on: " .. tostring(err or "the list was not saved") .. ".")
            elseif _usb_running() then
                host_restart(name .. " is switched back on: host mode started again.")
            else
                show_devices(name .. " is switched back on.")
            end
        end)
    end

    -- Devices switched off in this host session that are not kept off (older
    -- firmware keeps none): they come back with a host restart.
    local names = {}
    for _, o in ipairs((d and d.off) or {}) do
        local is_kept = false
        for _, k in ipairs(kept) do
            if k.vid == o.vid and k.pid == o.pid then is_kept = true end
        end
        if not is_kept then
            names[#names + 1] = string.format("%s (hub port %d)", (o.product ~= "" and o.product) or "device", o.port)
        end
    end
    if #names > 0 then
        text_box(dev_view, "Switched off:\n" .. table.concat(names, "\n"))
        local on = dev_view:Button { w = lvgl.PCT(100), h = 28 }
        on:Label { text = "Switch them back on", align = lvgl.ALIGN.CENTER }
        on:onClicked(function() host_restart() end)
    end
end

return root
