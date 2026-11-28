--[[
  Tools > QR Scanner — reads QR codes with the device's camera or a USB
  camera, shows what a code holds, and copies it to the clipboard (lib/clipboard),
  where any app's paste finds it.

  The decoder is a plugin (qr.plugin.elf in this app's folder; its source and
  the result lines it sends are modules/qr/plugin.c of the firmware tree),
  loaded while the app is open. The camera session (the _cam_* bindings) is
  open while the live view shows. Each new frame goes to the viewfinder;
  whenever the plugin has no picture, the newest frame is handed to it as a
  grey picture (_plugin_picture), it decodes in the background while the
  viewfinder goes on, and the app reads what it found (_plugin_read). The
  last code read stays on screen until another one is read.

  Cameras: the Source button steps through the ones the firmware lists, plus
  the USB camera on a device whose firmware takes one, as in Tools > Camera.
  A USB camera needs the webcam driver (USB driver "uvc", installed with
  this app or from Tools > USB Host).

  Picture sizes: a scan takes three bytes of PSRAM a pixel (the grey picture
  and the decoder's two-byte labels). The T-Display P4 scans 1280x720 (its
  built-in camera's 1280x720 is a narrower view than its full size, so a
  code fills more of the picture); the ESP32-S3 boards scan 640x480.

  Photos: the Photo button stops the camera and opens the file picker in
  the Camera app's folder. The picked picture is opened through the image
  bridge (_img_open), shown in the viewfinder box, and scanned up to four
  times until a code reads (_plugin_picture with opts.image, PHOTO_SCALES).
  While a photo is shown the button reads Camera and goes back to the live
  view.
]]

local app_dir   = assert(..., "QR Scanner: the launcher passed no app folder")
local lvgl      = require("lvgl")
local apps      = require("lib/apps")
local nav       = require("lib/nav")
local theme     = require("lib/theme")
local clipboard = require("lib/clipboard")
local filepick  = require("lib/filepick")

local W, H     = lvgl.HOR_RES(), lvgl.VER_RES()
local OWNER    = "QR Scanner"               -- camera session and screen hold owner
local PLUGIN   = app_dir .. "/qr.plugin.elf"
local LABEL    = { sensor = "Built-in", usb = "USB" }
local TYPE     = { [1] = "numeric", [2] = "alphanumeric", [4] = "byte", [8] = "kanji" }
local SHOW_MAX = 1500                       -- characters of a code shown; Copy takes all of it
local PHOTOS      = "S:/meshpunk/photos"    -- where the picker starts: the Camera app's photos
local PHOTO_EXTS  = { "jpg", "jpeg", "png", "gif", "bin" }   -- what the image bridge opens
local PHOTO_SCALES = { 2, 2, 1, 1 }         -- a photo's scans until one reads: the decoder makes
                                            --   every second one "bright", so each scale gets
                                            --   both; scale 2 first, it reads a large code
                                            --   through a screen's moire where 1 did not
local OPEN_DELAY  = 4                       -- ticks between "Opening" on the status line and the
                                            --   decode, which holds the app's thread (the screen
                                            --   is redrawn every 16 ms)

-- The camera picture to scan, and the bytes a photo may take when it is
-- opened (the image bridge's max_bytes: a larger photo opens reduced by 2,
-- 4 or 8). The T-Display P4 (arch "rv32"): 1280x720, and a 1920x1080 photo
-- at full size. The ESP32-S3 boards: 640x480 for both.
local SCAN_W, SCAN_H = 640, 480
local PHOTO_BYTES    = SCAN_W * SCAN_H * 2
if _device_caps().arch == "rv32" then
    SCAN_W, SCAN_H = 1280, 720
    PHOTO_BYTES    = 1920 * 1080 * 2
end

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
-- App Library's drivers list, installed with this app or from Tools > USB Host
-- into one of the two driver folders. The driver's match file is what the
-- firmware loads it by; a folder with a .disabled file (USB Host's Disable)
-- is not loaded.
local function webcam_driver()
    for _, dir in ipairs { "L:/usb_drivers/uvc", "S:/meshpunk/usb_drivers/uvc" } do
        if _fs_exists(dir .. "/match") and not _fs_exists(dir .. "/.disabled") then return true end
    end
    return false
end

-- A screen that only says why the app cannot run, with the way out.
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

-- ── The decoder ───────────────────────────────────────────────────────────────
-- One plugin is loaded at a time on a device: while another app's plugin is
-- loaded (Voice to Text keeps its engine, "stt", loaded in the background
-- until the X of its home screen row unloads it), this one cannot load.

local plug, plug_err = _plugin_load(PLUGIN)
if not plug then
    local other = _plugin_loaded()
    if other == "stt" then
        return notice("The QR decoder cannot load while Voice to Text is loaded. "
                      .. "Unload it with the X of its row on the home screen, then open QR Scanner again.", false)
    elseif other then
        return notice("The QR decoder cannot load while another plugin (" .. other .. ") is loaded. "
                      .. "Close the app that uses it, then open QR Scanner again.", false)
    end
    return notice("The QR decoder did not load: " .. tostring(plug_err) .. ".", false)
end

-- One picture at a time is with the plugin. `drop` marks a scan whose view
-- was left (the camera stopped, the photo closed): its results are read and
-- thrown away, and the next scan starts after its last line.
local scan = {
    running = false,        -- the plugin has a picture of this app
    drop    = false,        -- what it finds in it is no longer wanted
    parts   = {},           -- the pieces of the decoded data read so far
    err     = nil,          -- why the first code found did not decode
}

-- Hands the plugin a picture: the camera session's latched frame, or with
-- opts.image a photo. nil and the reason when it did not take it.
local function scan_start(opts)
    local ok, err = _plugin_picture(plug, opts)
    if not ok then return nil, err end
    scan.running, scan.drop, scan.parts, scan.err = true, false, {}, nil
    return true
end

-- Reads the plugin's results. nil while the scan runs (and for a dropped
-- one); once it is over: { failed = text } when it could not run, else
-- { codes = QR codes seen, error = why the first did not decode }, with
-- text, version and type when one decoded.
local function scan_poll()
    while true do
        local line = _plugin_read(plug)
        if not line then return nil end
        local kind = line:sub(1, 1)
        if kind == "D" then
            scan.parts[#scan.parts + 1] = line:sub(2)
        elseif kind == "X" then
            scan.err = line:sub(2)
        elseif kind == "R" or kind == "F" then
            local dropped, parts, err = scan.drop, scan.parts, scan.err
            scan.running, scan.drop, scan.parts, scan.err = false, false, {}, nil
            if not dropped then
                if kind == "F" then return { failed = line:sub(2) } end
                local f = {}
                for v in line:sub(2):gmatch("[^,]+") do f[#f + 1] = v end
                local r = { codes = tonumber(f[1]) or 0, error = err }
                if f[11] then                       -- a code decoded: version, ecc, type, eci, bytes
                    local text = table.concat(parts)
                    if #text == tonumber(f[11]) then
                        r.text    = text
                        r.version = tonumber(f[7]) or 0
                        r.type    = TYPE[tonumber(f[9])] or "unknown"
                    else
                        r.error = "its data did not arrive whole"
                    end
                end
                return r
            end
        end
    end
end

-- ── Showing a code ────────────────────────────────────────────────────────────

-- The text as a label can show it: control characters other than line
-- breaks and tabs become "?", and a long text is cut at SHOW_MAX characters.
local function shown_text(s)
    local t = s:gsub("\r\n", "\n"):gsub("[%z\1-\8\11-\31\127]", "?")
    if #t > SHOW_MAX then
        t = t:sub(1, SHOW_MAX) .. "\n(" .. (#t - SHOW_MAX) .. " more characters; Copy takes all of them)"
    end
    return t
end

local function size_text(n)
    if n == 1 then return "1 character" end
    return n .. " characters"
end

-- ── Layout ────────────────────────────────────────────────────────────────────
-- The viewfinder on the left; on the right Home, Source and Photo, the
-- status line, the code's text and Copy. Every button is a direct child of
-- the one navigation scope; the text box is focusable so it scrolls by keys.
-- A wide right column (the T-Display P4) has the title beside Home and
-- Source beside Photo; a narrow one (320x240 screens) has Home and Photo
-- side by side, Source under them, and no title.

local BOX_W  = math.min(280, W * 45 // 100) -- the viewfinder picture fits in this box,
local BOX_H  = H - 14                       --   inside its 1-pixel frame
local RX     = BOX_W + 12                   -- x of the right column
local RW     = W - RX - 6                   -- its width
local WIDE   = RW >= 300
local HALF   = (RW - 4) // 2                -- a narrow column's two buttons
local NO_FRAME_TICKS = 200                  -- viewfinder ticks without a frame (about 3 s)
                                            --   before the status line says so
local WAIT_CHECK     = 20                   -- a USB camera that is waited for is looked for
                                            --   every so many ticks (about 0.3 s)
local IDLE = "Point the camera at a QR code."

local ui  = {}
local cam = {
    id       = CHOICES[1],  -- the camera chosen
    open     = false,       -- a camera session of this app is open
    rotate   = 0,           -- the turn that shows the open camera's frames upright
    dsc      = nil,         -- the viewfinder picture
    img      = nil,         -- the widget that draws it
    misses   = 0,           -- viewfinder ticks since the last frame
    wait     = nil,         -- ticks spent waiting for a USB camera, nil when not waiting
    scan_err = nil,         -- the decoder's last complaint in the live view, shown once
    started_host = false,   -- this app started USB host mode
    ok_status = IDLE,       -- the status line to go back to after a camera message
}
local code = nil            -- the last code read: { text =, version =, type = }
local photo = {
    path     = nil,         -- the photo picked; nil in the live view
    dsc      = nil,         -- the photo as opened (an image of the image bridge)
    fit      = nil,         -- the copy of it that fits the viewfinder box (dsc when it fits as is)
    img      = nil,         -- the widget that draws the copy
    open_in  = nil,         -- ticks until the picked photo is opened
    scans    = 0,           -- scans of this photo started
    pending  = false,       -- its next scan starts when the plugin is free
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

-- In a narrow column the status line takes the lines its text needs (five
-- of a 320x240 screen's large font for the longest messages), and the box
-- of the code's text starts under it.
local function set_status(text)
    ui.status.text = text
    if not WIDE then
        ui.status:update_layout()
        local y = ui.status:get_coords().y2 + 6
        ui.box:set { y = y, h = math.max(24, H - y - 44) }
    end
end

local function refresh_source()
    if ui.src_lbl then ui.src_lbl.text = "Camera: " .. (LABEL[cam.id] or cam.id) end
end

-- ── Cameras ───────────────────────────────────────────────────────────────────

-- The entry of camera `id` in the firmware's list as it is now, nil when
-- that camera is not there.
local function camera_now(id)
    local now = _cam_info()
    for _, cc in ipairs(now and now.cameras or {}) do
        if cc.id == id then return cc end
    end
    return nil
end

-- The mode to scan with: SCAN_W x SCAN_H where the camera has it, else its
-- largest mode with no more pixels than that, else its smallest mode.
local function scan_mode(cc)
    local best, best_px = nil, nil
    for i, m in ipairs(cc.modes) do
        if m.w == SCAN_W and m.h == SCAN_H then return i end
        local px = m.w * m.h
        if px <= SCAN_W * SCAN_H and (not best_px or px > best_px) then best, best_px = i, px end
    end
    if best then return best end
    for i, m in ipairs(cc.modes) do
        local px = m.w * m.h
        if not best_px or px < best_px then best, best_px = i, px end
    end
    return best or 1
end

-- The widget goes before the session: closing the session frees the
-- viewfinder picture the widget draws. A scan that runs is dropped (the
-- plugin has its own copy of the picture).
local function camera_stop()
    cam.wait = nil
    if scan.running then scan.drop = true end
    if cam.img then cam.img:delete(); cam.img = nil end
    cam.dsc = nil
    ui.frame:add_flag(lvgl.FLAG.HIDDEN)
    if cam.open then _cam_close(); cam.open = false end
end

local function camera_start()
    local cnow = camera_now(cam.id)
    if not cnow then return nil, "it is not there" end
    if #cnow.modes == 0 then return nil, "it has no picture size this device can use" end
    cam.rotate = cnow.rotate or 0
    local ok, err = _cam_open(OWNER, { camera = cam.id, mode = scan_mode(cnow) })
    if not ok then return nil, err end
    cam.open = true
    local dsc, vw, vh = _cam_view(BOX_W, BOX_H, { rotate = cam.rotate })
    if not dsc then
        camera_stop()
        return nil, vw                      -- the error text
    end
    cam.dsc, cam.misses, cam.scan_err = dsc, 0, nil
    ui.frame:set { w = vw + 2, h = vh + 2, x = 4 + (BOX_W - vw) // 2, y = (H - vh - 2) // 2 }
    ui.frame:clear_flag(lvgl.FLAG.HIDDEN)
    cam.img = ui.frame:Image { w = vw, h = vh, x = 0, y = 0 }
    cam.img:set_src(dsc)
    return true
end

local function start_and_report()
    local ok, err = camera_start()
    if ok then
        set_status(cam.ok_status)
    else
        set_status("The camera did not start: " .. tostring(err) .. ".")
    end
    refresh_source()
end

-- Starts the chosen camera. A USB camera that is not attached is waited for
-- (the viewfinder timer looks for it), with USB host mode started if it is
-- not running.
local function use_camera()
    if cam.id == "usb" and not camera_now("usb") then
        if not webcam_driver() then
            set_status("No webcam driver. Get it in Tools > USB Host, under USB drivers.")
            refresh_source()
            return
        end
        if not _usb_running() then
            if not _usb_start() then
                set_status("USB host mode could not start. Tools > USB Host shows why.")
                refresh_source()
                return
            end
            cam.started_host = true
        end
        cam.wait = 0
        set_status("Waiting for a USB camera. Plug one in.")
        refresh_source()
        return
    end
    start_and_report()
end

local function next_camera()
    camera_stop()
    local i = 1
    for k, id in ipairs(CHOICES) do
        if id == cam.id then i = k end
    end
    cam.id = CHOICES[i % #CHOICES + 1]
    use_camera()
end

-- ── Codes ─────────────────────────────────────────────────────────────────────

local function show_code(r)
    code = { text = r.text, version = r.version, type = r.type }
    ui.text.text = shown_text(r.text)
    ui.box:scroll_to({ x = 0, y = 0, anim = false })
    ui.copy_btn:clear_flag(lvgl.FLAG.HIDDEN)
    cam.ok_status = string.format("Read a QR code: %s (version %d, %s).", size_text(#r.text), r.version, r.type)
    set_status(cam.ok_status)
end

local function copy_code()
    if not code then return end
    clipboard.copy(code.text)
    cam.ok_status = "Copied to the clipboard: " .. size_text(#code.text) .. "."
    set_status(cam.ok_status)
end

-- ── Photos ────────────────────────────────────────────────────────────────────

local function photo_buttons(on)
    ui.photo_lbl.text = on and "Camera" or "Photo"
    if ui.src_btn then
        if on then ui.src_btn:add_flag(lvgl.FLAG.HIDDEN) else ui.src_btn:clear_flag(lvgl.FLAG.HIDDEN) end
    end
end

-- The widget goes before the pictures it draws (the image bridge's rule).
-- A scan of the photo that runs is dropped (the plugin has its own copy).
local function photo_close()
    if photo.img then photo.img:delete(); photo.img = nil end
    if photo.fit and photo.fit ~= photo.dsc then _img_close(photo.fit) end
    if photo.dsc then _img_close(photo.dsc) end
    photo.path, photo.dsc, photo.fit, photo.open_in = nil, nil, nil, nil
    photo.scans, photo.pending = 0, false
    if scan.running then scan.drop = true end
    ui.frame:add_flag(lvgl.FLAG.HIDDEN)
end

-- Back to the live view; `why`, when given, stays on the status line.
local function back_to_camera(why)
    photo_close()
    photo_buttons(false)
    if why then cam.ok_status = why end
    use_camera()
end

-- The photo's next scan; the timer calls it once the plugin is free.
local function photo_scan()
    photo.pending = false
    local ok, err = scan_start({ image = photo.dsc, scale = PHOTO_SCALES[photo.scans + 1] })
    if not ok then
        set_status("The QR decoder did not take the photo: " .. tostring(err) .. ".")
        return
    end
    photo.scans = photo.scans + 1
    set_status("Reading the photo.")
end

local function photo_open()
    local dsc, w, h = _img_open(photo.path, { max_bytes = PHOTO_BYTES })
    if not dsc then
        back_to_camera("The photo did not open: " .. tostring(w) .. ".")   -- w: the error text
        return
    end
    photo.dsc = dsc
    local s  = math.min(BOX_W / w, BOX_H / h, 1)
    local fw = math.max(1, math.floor(w * s))
    local fh = math.max(1, math.floor(h * s))
    if fw == w and fh == h then
        photo.fit = dsc
    else
        local fit, ferr = _img_scale(dsc, fw, fh)
        if not fit then
            back_to_camera("The photo did not fit on the screen: " .. tostring(ferr) .. ".")
            return
        end
        photo.fit = fit
    end
    ui.frame:set { w = fw + 2, h = fh + 2, x = 4 + (BOX_W - fw) // 2, y = (H - fh - 2) // 2 }
    ui.frame:clear_flag(lvgl.FLAG.HIDDEN)
    photo.img = ui.frame:Image { w = fw, h = fh, x = 0, y = 0 }
    photo.img:set_src(photo.fit)
    photo.pending = true
end

local function photo_picked(path)
    photo_buttons(true)
    photo.path, photo.open_in = path, OPEN_DELAY
    set_status("Opening " .. (path:match("([^/]+)$") or path) .. ".")
end

local function photo_result(r)
    if r.failed then
        set_status("The QR decoder could not read the photo: " .. r.failed .. ".")
    elseif r.text then
        show_code(r)
    elseif photo.scans < #PHOTO_SCALES then
        photo.pending = true
    elseif r.codes > 0 then
        set_status("This photo has a QR code that did not read: " .. tostring(r.error) .. ".")
    else
        set_status("No QR code found in this photo.")
    end
end

-- Photo: the camera stops while the picker is open and starts again when
-- it is cancelled. Camera (a photo is shown): back to the live view.
local function photo_button()
    if photo.path then
        back_to_camera()
        return
    end
    camera_stop()
    filepick.open(root, {
        title     = "Choose a photo",
        start     = PHOTOS,
        exts      = PHOTO_EXTS,
        on_pick   = photo_picked,
        on_cancel = use_camera,
    })
end

-- ── Exits ─────────────────────────────────────────────────────────────────────

-- The screen stays on while the app is open: the viewfinder is not input,
-- and the screen timeout would darken it.
if type(_screen_hold) == "function" then _screen_hold(OWNER, true) end

-- Every way out of the app (its Home button, the home chord) ends the
-- session and a photo, unloads the decoder, and ends the screen hold and
-- USB host mode if this app started it.
apps.set_on_close(function()
    camera_stop()
    photo_close()
    _plugin_unload(plug)
    if type(_screen_hold) == "function" then _screen_hold(OWNER, false) end
    if cam.started_host then
        _usb_stop()
        cam.started_host = false
    end
end)

-- ── Widgets ───────────────────────────────────────────────────────────────────

ui.frame = c:Object {
    x = 0, y = 0, w = 10, h = 10,
    bg_color = "#000000", bg_opa = 255, border_width = 1, border_color = "#888888",
    pad_all = 0, radius = 0,
}
ui.frame:clear_flag(lvgl.FLAG.SCROLLABLE)
ui.frame:clear_flag(lvgl.FLAG.CLICKABLE)
ui.frame:add_flag(lvgl.FLAG.HIDDEN)

local home_btn, photo_btn, status_y
if WIDE then
    c:Label { text = "QR Scanner", x = RX, y = 10, w = RW - 96 }
    home_btn = button("Home", W - 94, 4, 88, 28, function() apps.go_home() end)
    if #CHOICES > 1 then
        ui.src_btn, ui.src_lbl = button("", RX, 38, RW - 96, 28, next_camera)
    end
    photo_btn, ui.photo_lbl = button("Photo", W - 94, 38, 88, 28, photo_button)
    status_y = 72
else
    home_btn = button("Home", RX, 4, HALF, 28, function() apps.go_home() end)
    photo_btn, ui.photo_lbl = button("Photo", RX + HALF + 4, 4, HALF, 28, photo_button)
    status_y = 38
    if #CHOICES > 1 then
        ui.src_btn, ui.src_lbl = button("", RX, 36, RW, 28, next_camera)
        status_y = 70
    end
end
-- A wide column's status line has room for two text lines; a narrow one's
-- box moves with its status line (set_status).
local box_y = status_y + (WIDE and 40 or 72)
ui.status = c:Label { text = "", x = RX, y = status_y, w = RW }
ui.box = c:Object {
    x = RX, y = box_y, w = RW, h = H - box_y - 44,
    bg_opa = 0, border_width = 1, border_color = "#888888", pad_all = 4, radius = 0,
}
ui.text = ui.box:Label { text = "", w = lvgl.PCT(100) }
ui.copy_btn = button("Copy", RX, H - 38, RW, 34, copy_code)
ui.copy_btn:add_flag(lvgl.FLAG.HIDDEN)

use_camera()
nav.set_focused(home_btn)

-- ── Viewfinder and scanning ───────────────────────────────────────────────────
-- _cam_grab(0) never waits: a tick without a new frame returns at once. A
-- scan starts right after a frame is taken, from that frame, whenever the
-- plugin has no picture; its result arrives some ticks later.

apps.add_timer { period = 15, cb = function()
    local r = nil
    if scan.running then r = scan_poll() end
    if photo.path then
        if photo.open_in then
            photo.open_in = photo.open_in - 1
            if photo.open_in == 0 then
                photo.open_in = nil
                photo_open()
            end
            return
        end
        if r then photo_result(r) end
        if photo.pending and not scan.running then photo_scan() end
        return
    end
    if cam.wait then
        cam.wait = cam.wait + 1
        if cam.wait % WAIT_CHECK == 0 and camera_now("usb") then
            cam.wait = nil
            start_and_report()
        end
        return
    end
    if not cam.open then return end
    if r then
        if r.failed then
            if r.failed ~= cam.scan_err then
                cam.scan_err = r.failed             -- shown once, tried again each frame
                set_status("The QR decoder could not scan: " .. r.failed .. ".")
            end
        elseif r.text and (not code or r.text ~= code.text) then
            show_code(r)
        end
    end
    local seq, err = _cam_grab(0)
    if seq then
        if cam.misses >= NO_FRAME_TICKS then set_status(cam.ok_status) end
        cam.misses = 0
        if _cam_view_update(cam.dsc) then cam.img:invalidate() end
        if not scan.running then
            local ok, perr = scan_start()
            if not ok and perr ~= cam.scan_err then
                cam.scan_err = perr                 -- shown once, tried again each frame
                set_status("The QR decoder did not take the picture: " .. tostring(perr) .. ".")
            end
        end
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
