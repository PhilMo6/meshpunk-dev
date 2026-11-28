--[[
  Tools > Camera — photos from the device's camera or a USB camera: a live
  viewfinder and a Photo button that saves a JPEG file.

  The camera session (the _cam_* bindings) is open while the app is open and
  closed on every way out of it. The viewfinder is one picture of the
  firmware's (_cam_view), turned upright with the camera's own figure
  (rotate in _cam_info().cameras) and filled from each new frame; a photo is
  a whole frame, turned the same way (_cam_save).

  Cameras: the Source button steps through the ones the firmware lists, plus
  the USB camera on a device whose firmware takes one. Choosing the USB
  camera while none is attached starts USB host mode and waits for one, and
  a USB camera that goes away while in use is waited for the same way; host
  mode that this app started is stopped when the app closes. A USB camera
  needs the webcam driver, a download (the App Library's driver "uvc"):
  without it the app says where to get it, as a whole screen on a device
  with no camera of its own.

  Files: S:/meshpunk/photos/YYYY-MM-DD_HHMMSS.jpg from the device clock once
  a time source has set it, photo_001.jpg and up before that (the file
  system keeps no dates). The picture size chosen for each camera is
  remembered in L:/camera.cfg.
]]

local lvgl  = require("lvgl")
local apps  = require("lib/apps")
local nav   = require("lib/nav")
local theme = require("lib/theme")
local utils = require("lib/utils")

local W, H      = lvgl.HOR_RES(), lvgl.VER_RES()
local OWNER     = "Camera"                  -- camera session owner
local CFG       = "L:/camera.cfg"
local DRIVE     = "S"
local DIR       = "S:/meshpunk/photos"
local QUALITY   = 90                        -- JPEG quality, 1..100 (the device's own camera)
local CLOCK_SET = 1600000000                -- _rtc_time() above this: a time source set it
local LABEL     = { sensor = "Built-in", usb = "USB" }

local root = apps.new_root()
root:set { w = W, h = H, pad_all = 0, border_width = 0, bg_opa = 0 }
root:clear_flag(lvgl.FLAG.SCROLLABLE)
theme.show_background()

-- The cameras the Source button steps through: the ones that are there now,
-- and the USB camera wherever the firmware takes one.
local info = (type(_cam_info) == "function") and _cam_info() or nil
local CHOICES = {}
if info then
    local usb_listed = false
    for _, c in ipairs(info.cameras) do
        CHOICES[#CHOICES + 1] = c.id
        if c.id == "usb" then usb_listed = true end
    end
    if info.usb and not usb_listed then CHOICES[#CHOICES + 1] = "usb" end
end

-- A USB webcam needs its driver, which is a download: the driver "uvc" of the
-- App Library's drivers list, installed from Tools > USB Host into one of the
-- two driver folders. The driver's match file is what the firmware loads it
-- by; a folder with a .disabled file (USB Host's Disable) is not loaded.
local function webcam_driver()
    for _, dir in ipairs { "L:/usb_drivers/uvc", "S:/meshpunk/usb_drivers/uvc" } do
        if _fs_exists(dir .. "/match") and not _fs_exists(dir .. "/.disabled") then return true end
    end
    return false
end

-- A screen that only says why there is no camera, with the way out.
local function notice(text, usb_host)
    local box = root:Object {
        w = W, h = H, bg_opa = 0, border_width = 0, pad_all = 8,
        flex = { flex_direction = "row", flex_wrap = "wrap" },
    }
    nav.replace(box, { flags = nav.ROLLOVER })
    box:Label { text = text, w = lvgl.PCT(100) }
    if usb_host then
        local u = box:Button { w = lvgl.PCT(48), h = 28 }
        u:Label { text = "USB Host", align = lvgl.ALIGN.CENTER }
        u:onClicked(function() apps.launch(apps.get("USB_Host") and "USB_Host" or "USB Host") end)
    end
    local b = box:Button { w = lvgl.PCT(48), h = 28 }
    b:Label { text = "Home", align = lvgl.ALIGN.CENTER }
    b:onClicked(function() apps.go_home() end)
    return root
end

if #CHOICES == 0 then
    return notice("This device has no camera.", false)
end
if #CHOICES == 1 and CHOICES[1] == "usb" and not webcam_driver() then
    return notice("This device has no built-in camera. A USB webcam works once its driver is installed: "
                  .. "get the webcam driver in Tools > USB Host, under USB drivers.", true)
end

-- ── Settings ──────────────────────────────────────────────────────────────────

local cfg = { sizes = {} }                  -- sizes[camera id] = { w =, h = }, the size last chosen for it

local function load_cfg()
    local f = io.open(CFG, "r")
    if not f then return end
    local txt = f:read("*a") or ""
    f:close()
    for id, w, h in txt:gmatch("size%.(%a+)=(%d+)x(%d+)") do
        cfg.sizes[id] = { w = tonumber(w), h = tonumber(h) }
    end
end

local function save_cfg()
    local f = io.open(CFG, "w")
    if not f then return end
    for id, s in pairs(cfg.sizes) do
        f:write(string.format("size.%s=%dx%d\n", id, s.w, s.h))
    end
    f:close()
end

load_cfg()

-- ── Formatting and file names ─────────────────────────────────────────────────

local function size_text(bytes)
    bytes = tonumber(bytes) or 0
    if bytes >= 1048576 then return string.format("%.1f MB", bytes / 1048576) end
    return string.format("%d KB", math.floor(bytes / 1024 + 0.5))
end

local function base_name(path)
    return (path:match("([^/]+)$") or path)
end

-- A free file name in DIR: the date and time when the clock is set,
-- photo_NNN before that.
local function next_path()
    local ok, ts = pcall(_rtc_time)
    if ok and type(ts) == "number" and ts > CLOCK_SET then
        local y, mo, d, hh, mi, ss = utils.localTime(ts)
        local base = string.format("%s/%04d-%02d-%02d_%02d%02d%02d", DIR, y, mo, d, hh, mi, ss)
        if not _fs_exists(base .. ".jpg") then return base .. ".jpg" end
        for n = 2, 99 do
            local p = string.format("%s_%d.jpg", base, n)
            if not _fs_exists(p) then return p end
        end
        return nil
    end
    for n = 1, 999 do
        local p = string.format("%s/photo_%03d.jpg", DIR, n)
        if not _fs_exists(p) then return p end
    end
    return nil
end

-- ── Cameras and their picture sizes ───────────────────────────────────────────

-- The entry of camera `id` in the firmware's list as it is now, nil when
-- that camera is not there.
local function camera_now(id)
    local now = _cam_info()
    for _, c in ipairs(now and now.cameras or {}) do
        if c.id == id then return c end
    end
    return nil
end

-- The sizes the size button steps through, largest first, each with the
-- index of its mode: every mode of the device's own camera; of a USB camera
-- its largest mode and, where it has them, 1280x720 and 640x480.
local function offered_sizes(c)
    local out, seen = {}, {}
    if #c.modes == 0 then return out end
    local function add(i)
        local m = c.modes[i]
        local key = m.w .. "x" .. m.h
        if not seen[key] then
            seen[key] = true
            out[#out + 1] = { w = m.w, h = m.h, mode = i }
        end
    end
    if c.id == "usb" then
        local big = 1
        for i, m in ipairs(c.modes) do
            if m.w * m.h > c.modes[big].w * c.modes[big].h then big = i end
        end
        add(big)
        for i, m in ipairs(c.modes) do
            if (m.w == 1280 and m.h == 720) or (m.w == 640 and m.h == 480) then add(i) end
        end
    else
        for i in ipairs(c.modes) do add(i) end
    end
    table.sort(out, function(a, b) return a.w * a.h > b.w * b.h end)
    return out
end

-- The entry of `sizes` to start camera `id` with: the size remembered for
-- it; without one the largest, and for a USB camera 1280x720 where it has it.
local function pick_size(id, sizes)
    local want = cfg.sizes[id]
    if not want and id == "usb" then want = { w = 1280, h = 720 } end
    if want then
        for i, s in ipairs(sizes) do
            if s.w == want.w and s.h == want.h then return i end
        end
    end
    return 1
end

-- ── Layout ────────────────────────────────────────────────────────────────────
-- Three columns: Home, the camera and its picture size on the left, the
-- viewfinder in the middle, Photo and the status line on the right. Every
-- button is a direct child of the one navigation scope.

local SIDE  = W * 24 // 100                 -- width of each side column
local COL_W = SIDE - 12
local RIGHT = W - SIDE + 6                  -- x of the right column
local BOX_W = W - 2 * SIDE - 2              -- the viewfinder picture fits in this box,
local BOX_H = H - 14                        --   inside its 1-pixel frame

local IDLE           = "Photos go to meshpunk/photos on the SD card."
local NO_FRAME_TICKS = 200                  -- viewfinder ticks without a frame (about 3 s)
                                            --   before the status line says so
local WAIT_CHECK     = 20                   -- a USB camera that is waited for is looked for
                                            --   every so many ticks (about 0.3 s)

local ui  = {}
local cam = {
    id     = CHOICES[1],    -- the camera chosen
    open   = false,         -- a camera session of this app is open
    sizes  = {},            -- the open camera's offered sizes
    size   = 1,             -- index into them
    rotate = 0,             -- the turn that shows the open camera's frames upright
    dsc    = nil,           -- the viewfinder picture
    img    = nil,           -- the widget that draws it
    busy   = false,         -- a photo is being saved
    misses = 0,             -- viewfinder ticks since the last frame
    wait   = nil,           -- ticks spent waiting for a USB camera, nil when not waiting
    started_host = false,   -- this app started USB host mode
}

local c = root:Object {
    w = W, h = H, x = 0, y = 0, bg_opa = 0, border_width = 0, pad_all = 0, radius = 0,
}
c:clear_flag(lvgl.FLAG.SCROLLABLE)
nav.replace(c, { flags = nav.ROLLOVER })

local function button(text, x, y, w, h, fn)
    local b = c:Button { x = x, y = y, w = w, h = h }
    local l = b:Label { text = text, align = lvgl.ALIGN.CENTER }
    b:onClicked(fn)
    return b, l
end

local function set_status(text)
    ui.status.text = text
end

-- The Source button's text, and the size button with its heading: there
-- while a session is open on a camera that offers more than one size.
local function refresh()
    if ui.src_lbl then ui.src_lbl.text = LABEL[cam.id] or cam.id end
    local s = cam.open and cam.sizes[cam.size] or nil
    if s and #cam.sizes > 1 then
        ui.size_lbl.text = string.format("%dx%d", s.w, s.h)
        ui.size_btn:clear_flag(lvgl.FLAG.HIDDEN)
        ui.size_head:clear_flag(lvgl.FLAG.HIDDEN)
    else
        ui.size_btn:add_flag(lvgl.FLAG.HIDDEN)
        ui.size_head:add_flag(lvgl.FLAG.HIDDEN)
    end
end

-- ── The camera session ────────────────────────────────────────────────────────

-- The widget goes before the session: closing the session frees the
-- viewfinder picture the widget draws.
local function camera_stop()
    cam.wait = nil
    if cam.img then cam.img:delete(); cam.img = nil end
    cam.dsc = nil
    ui.frame:add_flag(lvgl.FLAG.HIDDEN)
    if cam.open then _cam_close(); cam.open = false end
end

local function camera_start()
    local cnow = camera_now(cam.id)
    if not cnow then return nil, "it is not there" end
    cam.sizes = offered_sizes(cnow)
    if #cam.sizes == 0 then return nil, "it has no picture size this device can use" end
    cam.size   = pick_size(cam.id, cam.sizes)
    cam.rotate = cnow.rotate or 0
    local ok, err = _cam_open(OWNER, { camera = cam.id, mode = cam.sizes[cam.size].mode })
    if not ok then return nil, err end
    cam.open = true
    local dsc, vw, vh = _cam_view(BOX_W, BOX_H, { rotate = cam.rotate })
    if not dsc then
        camera_stop()
        return nil, vw                      -- the error text
    end
    cam.dsc, cam.misses = dsc, 0
    ui.frame:set { w = vw + 2, h = vh + 2, x = (W - vw - 2) // 2, y = (H - vh - 2) // 2 }
    ui.frame:clear_flag(lvgl.FLAG.HIDDEN)
    cam.img = ui.frame:Image { w = vw, h = vh, x = 0, y = 0 }
    cam.img:set_src(dsc)
    return true
end

local function start_and_report()
    local ok, err = camera_start()
    if ok then
        set_status(IDLE)
    else
        set_status("The camera did not start: " .. tostring(err) .. ".")
    end
    refresh()
end

-- Starts the chosen camera. A USB camera that is not attached is waited for
-- (the viewfinder timer looks for it), with USB host mode started if it is
-- not running.
local function use_camera()
    if cam.id == "usb" and not camera_now("usb") then
        if not webcam_driver() then
            set_status("No webcam driver. Get it in Tools > USB Host, under USB drivers.")
            refresh()
            return
        end
        if not _usb_running() then
            if not _usb_start() then
                set_status("USB host mode could not start. Tools > USB Host shows why.")
                refresh()
                return
            end
            cam.started_host = true
        end
        cam.wait = 0
        set_status("Waiting for a USB camera. Plug one in.")
        refresh()
        return
    end
    start_and_report()
end

-- ── Actions ───────────────────────────────────────────────────────────────────

local function take_photo()
    if cam.busy or not cam.open then return end
    cam.busy = true
    set_status("Saving...")
    -- The save holds the screen for up to a second or two; it starts once
    -- the line above has been drawn.
    apps.add_timer { period = 60, cb = function(t)
        t:delete()
        cam.busy = false
        if not cam.open then return end
        if not _fs_df(DRIVE) then set_status("No SD card in the device.") return end
        local seq, gerr = _cam_grab(1000)
        if not seq then set_status("No photo: " .. tostring(gerr) .. ".") return end
        local path = next_path()
        if not path then set_status("No free file name in meshpunk/photos.") return end
        local bytes, serr = _cam_save(path, { rotate = cam.rotate, quality = QUALITY })
        if not bytes then set_status("No photo: " .. tostring(serr) .. ".") return end
        if _cam_view_update(cam.dsc) then cam.img:invalidate() end     -- the frame that was saved
        set_status("Saved " .. base_name(path) .. ", " .. size_text(bytes) .. ".")
    end }
end

local function next_size()
    if cam.busy or not cam.open then return end
    local s = cam.sizes[cam.size % #cam.sizes + 1]
    cfg.sizes[cam.id] = { w = s.w, h = s.h }
    save_cfg()
    camera_stop()
    start_and_report()
end

local function next_camera()
    if cam.busy then return end
    camera_stop()
    local i = 1
    for k, id in ipairs(CHOICES) do
        if id == cam.id then i = k end
    end
    cam.id = CHOICES[i % #CHOICES + 1]
    use_camera()
end

-- The screen stays on while the app is open: the viewfinder is not input,
-- and the screen timeout would darken it.
if type(_screen_hold) == "function" then _screen_hold(OWNER, true) end

-- Every way out of the app (its Home button, the home chord) ends the
-- session, the screen hold, and USB host mode if this app started it.
apps.set_on_close(function()
    camera_stop()
    if type(_screen_hold) == "function" then _screen_hold(OWNER, false) end
    if cam.started_host then
        _usb_stop()
        cam.started_host = false
    end
end)

-- ── Widgets ───────────────────────────────────────────────────────────────────

c:Label { text = "Camera", x = 6, y = 6, w = COL_W }
button("Home", 6, 28, COL_W, 28, function() apps.go_home() end)
if #CHOICES > 1 then
    c:Label { text = "Source", x = 6, y = 64, w = COL_W }
    local _, l = button("", 6, 84, COL_W, 28, next_camera)
    ui.src_lbl = l
end
ui.size_head = c:Label { text = "Picture size", x = 6, y = 120, w = COL_W }
ui.size_btn, ui.size_lbl = button("", 6, 140, COL_W, 28, next_size)

ui.frame = c:Object {
    x = 0, y = 0, w = 10, h = 10,
    bg_color = "#000000", bg_opa = 255, border_width = 1, border_color = "#888888",
    pad_all = 0, radius = 0,
}
ui.frame:clear_flag(lvgl.FLAG.SCROLLABLE)
ui.frame:clear_flag(lvgl.FLAG.CLICKABLE)
ui.frame:add_flag(lvgl.FLAG.HIDDEN)

local photo_btn = button("Photo", RIGHT, 8, COL_W, H * 40 // 100, take_photo)
ui.status = c:Label { text = "", x = RIGHT, y = 8 + H * 40 // 100 + 10, w = COL_W }

use_camera()
nav.set_focused(photo_btn)

-- ── Viewfinder ────────────────────────────────────────────────────────────────
-- _cam_grab(0) never waits: a tick without a new frame returns at once, so
-- the screen and its buttons are held only while a frame is being prepared.

apps.add_timer { period = 15, cb = function()
    if cam.wait then
        cam.wait = cam.wait + 1
        if cam.wait % WAIT_CHECK == 0 and camera_now("usb") then
            cam.wait = nil
            start_and_report()
        end
        return
    end
    if not cam.open or cam.busy then return end
    local seq, err = _cam_grab(0)
    if seq then
        if cam.misses >= NO_FRAME_TICKS then set_status(IDLE) end
        cam.misses = 0
        if _cam_view_update(cam.dsc) then cam.img:invalidate() end
        return
    end
    cam.misses = cam.misses + 1
    -- A USB camera that went away (unplugged): its session ends and the app
    -- waits for a USB camera again.
    if cam.id == "usb" and cam.misses % WAIT_CHECK == 0 and not camera_now("usb") then
        camera_stop()
        use_camera()
        return
    end
    if cam.misses == NO_FRAME_TICKS then
        set_status("No picture from the camera: " .. tostring(err) .. ".")
    end
end }

return root
