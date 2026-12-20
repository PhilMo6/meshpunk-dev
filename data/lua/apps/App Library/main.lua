--[[
  App Library — browse, install, update and remove apps from the app catalogs
  (the meshpunk-apps and meshpunk-apps-dev GitHub repos), straight onto the
  device over WiFi.

  How it works:
    * Two catalogs, Stable and Dev (see Catalogs below): the running
      firmware picks the default, the button beside Refresh switches, and
      an install newer than the shown catalog's version is offered that
      version on its page ("Install v<x> from <catalog>"); the Updates list
      only ever offers newer versions. Each install's .version names the
      catalog it came from (catalog=, written by lib/downloader from FW_API
      16 on).
    * lib/downloader is the engine: catalog parse, staging discipline, atomic
      installs, .version bookkeeping. This app is the UI + the apps-specific bits:
      the catalog fetch and its on-card cache (see Startup below), install
      targets under the apps bases (category = subfolder), the
      launcher-registry scan, and apps.refresh() after installs/removes so
      the launcher sees changes immediately — no reboot.
    * A .version file inside the installed app marks it store-managed
      (built-in apps never get one) and is invisible to discovery, which
      only looks for main.lua.
    * Protocol packages (the catalog's protocols list: LoRa protocols, and
      packages of other slots' protocols such as Bluetooth Input) are
      first-class here: a pinned "Protocols" category lists them like apps. NOTHING
      about protocols installs silently — installing a protocol OFFERS its
      apps, and installing an app whose protocol is missing ASKS to download
      the protocol first. Activation stays in Settings > Lora.
    * Themes (the catalog's themes list) have a pinned "Themes" category the
      same way: install/update/remove here, Apply here or in Settings > Theme
      (the picker; it has no downloads of its own). A store theme is a theme
      dir carrying a .version marker; the built-in default and hand-copied
      themes have none and are never touched.
    * Device requirements: an entry's `requires` tokens (build target, chip,
      board, input, audio, battery, mic, ...) must all hold here, else the
      entry is left out of the lists and shown greyed, with its reason,
      behind the category's "N more for other devices" row. Installs download
      `files` + `files_<target>` minus the other architecture's modules
      (lib/downloader device_files) and the .version marker records the
      target; an install that carries another target's build (a card moved
      from an S3 device) shows as Update - "adds this device's build".

  Catalog rows show a [Lua]/[ELF]/[Protocol]/[Theme] type badge; the Info view
  explains the difference (labeling, not gating, per the store's trust model).

  UI structure mirrors Tools/Files: one root, swap_view for pages, modal() over
  nav.push for dialogs, fileman tasks driven from a timer for recursive deletes.

  Startup is a stepper (run_steps): the catalog fetch, its parse, the
  installed scan and the browse page each take their own LVGL timer ticks,
  and the catalog cache is written to the card in 2 KB chunks after the page
  is up. At most one SD call runs per tick (plus a few internal-flash
  reads): Lua cannot yield mid-callback, and a slow card inside one long
  callback holds the UI core past the 5 s task watchdog.
]]

local lvgl    = require("lvgl")
local apps    = require("lib/apps")
local nav     = require("lib/nav")
local theme   = require("lib/theme")
local utils   = require("lib/utils")
local fileman = require("lib/fileman")
local dl      = require("lib/downloader")

local W = lvgl.HOR_RES()
local H = lvgl.VER_RES()

local WIFI_WAIT_MS = 15000    -- auto-connect patience before giving up

-- ── Firmware gating ──────────────────────────────────────────────────────────
-- Catalog entries may carry min_fw (integer): the minimum firmware API level
-- (the _FW_API global, registered at Lua boot; see src/version.h) their files
-- need. Deliberately NOT delegated to lib/downloader's copy of this check:
-- this app updates through the store while that lib only ships with firmware,
-- so the gate must work here even where the on-device downloader predates
-- min_fw. Old firmware never registers _FW_API — it reads as 0 and every
-- gated entry blocks, which is exactly right.
local FW_API = tonumber(_FW_API) or 0

-- nil when installable on this firmware, else the required API level.
local function fw_required(entry)
    local need = tonumber(entry and entry.min_fw)
    if need and need > FW_API then return need end
    return nil
end

-- ── Device requirements ──────────────────────────────────────────────────────
-- Catalog entries may carry `requires`: tokens that must ALL hold on this
-- device (alternatives with "|"), and per-target file lists `files_<target>`
-- ("xtensa" = the ESP32-S3 boards, "rv32" = the T-Display P4). The same
-- rules as lib/downloader's requires_unmet, self-contained here for the same
-- reason as fw_required. Facts: _device_caps() / _input_caps(), and `slots`
-- (the firmware has the _proto_* bindings); firmware without `arch` is an
-- Xtensa build; any other missing fact is false; an unknown token is not met.

local function device_target()
    local ok, caps = pcall(_device_caps)
    local arch = ok and type(caps) == "table" and caps.arch or nil
    return (arch == "rv32") and "rv32" or "xtensa"
end

local BOARD_LABEL = { tdeck = "T-Deck", heltec_v4 = "Heltec V4",
                      wio_l2 = "Wio L2", tdisplay_p4 = "T-Display P4" }

local function device_facts()
    local okc, caps = pcall(_device_caps)
    if not okc or type(caps) ~= "table" then caps = {} end
    local oki, inp = pcall(_input_caps)
    if not oki or type(inp) ~= "table" then inp = {} end
    local target = device_target()
    local f = {
        [target]  = true,
        keyboard  = inp.keyboard == true,
        touch     = inp.touch == true,
        trackball = inp.trackball == true,
        sound     = caps.audio == "i2s" or caps.audio == "buzzer",
        i2s       = caps.audio == "i2s",
        battery   = caps.battery == true,
        mic       = caps.mic ~= nil,
        camera    = caps.camera ~= nil,
        gps       = caps.gps == true,
        usb_host  = caps.usb_host == true,
        slots     = type(_proto_slots) == "function",
    }
    local chip = caps.chip or ((target == "xtensa") and "esp32s3") or nil
    if chip then f[chip] = true end
    if type(caps.name) == "string" then f["board:" .. caps.name] = true end
    return f, caps
end

-- The newest module ABI the named protocol slot loads (_proto_slots()[i].abi,
-- from BLE ABI 3 on); 0 when the slot is missing or not reported. The token
-- "<slot>_abi>=N" (e.g. ble_abi>=3) holds when it is at least N;
-- "plugin_abi>=N" holds when the firmware loads plugins of ABI N
-- (_device_caps().plugin).
local function slot_abi(slot)
    if type(_proto_slots) ~= "function" then return 0 end
    local ok, list = pcall(_proto_slots)
    if not ok or type(list) ~= "table" then return 0 end
    for _, s in ipairs(list) do
        if s.slot == slot then return tonumber(s.abi) or 0 end
    end
    return 0
end

local function token_holds(tok, f, caps)
    local n = tok:match("^psram>=(%d+)$")
    if n then
        return type(caps.psram_mb) == "number" and caps.psram_mb >= tonumber(n)
    end
    local slot, abi = tok:match("^([%a%d]+)_abi>=(%d+)$")
    if slot == "plugin" then return (tonumber(caps.plugin) or 0) >= tonumber(abi) end
    if slot then return slot_abi(slot) >= tonumber(abi) end
    return f[tok] == true
end

local function token_reason(tok)
    local b = tok:match("^board:(.+)$")
    if b then return (BOARD_LABEL[b] or b) .. " only" end
    local n = tok:match("^psram>=(%d+)$")
    if n then return "needs " .. n .. " MB PSRAM" end
    if tok:match("^[%a%d]+_abi>=%d+$") then return "needs newer firmware" end
    local R = {
        xtensa = "ESP32-S3 devices only", rv32 = "T-Display P4 only",
        esp32s3 = "ESP32-S3 devices only", esp32p4 = "T-Display P4 only",
        keyboard = "needs a keyboard", touch = "needs a touch screen",
        trackball = "needs a trackball", sound = "needs audio out",
        i2s = "needs a speaker", battery = "needs a battery",
        mic = "needs a microphone", gps = "needs GPS", usb_host = "needs USB host",
        camera = "needs a camera", slots = "needs newer firmware",
    }
    return R[tok] or "needs a newer App Library"
end

-- nil when every `requires` token holds here, else the reason the first
-- failing token gives (alternatives joined with " or ").
local function requires_unmet(entry)
    local req = entry and entry.requires
    if type(req) ~= "table" or #req == 0 then return nil end
    local f, caps = device_facts()
    for _, tok in ipairs(req) do
        local held, reasons = false, {}
        for alt in tostring(tok):gmatch("[^|]+") do
            if token_holds(alt, f, caps) then held = true break end
            reasons[#reasons + 1] = token_reason(alt)
        end
        if not held then return table.concat(reasons, " or ") end
    end
    return nil
end

-- True when an install lacks this device's build: the entry has files for
-- this target (files_<target>) and the install's marker names another
-- target, or none (written on another device, or by a downloader before
-- target=). The Update that follows downloads them.
local function build_missing(entry, inst)
    local t = device_target()
    local extra = entry and entry["files_" .. t]
    if type(extra) ~= "table" or #extra == 0 then return false end
    return inst ~= nil and inst.target ~= t
end

-- The files this device downloads for an entry: `files` plus
-- `files_<target>`, minus the files its target cannot run. The rules of
-- lib/downloader's runs_on and device_files, self-contained here for the
-- same reason as fw_required: "*.rv32.elf" is RISC-V; "*.app.elf",
-- "*proto.elf" (a protocol of any slot) and "*.drv.elf" are Xtensa.
local XTENSA_SUFFIXES = { ".app.elf", "proto.elf", ".drv.elf" }

local function runs_on(target, fname)
    local n = fname:lower()
    if n:sub(-9) == ".rv32.elf" then return target == "rv32" end
    for _, suf in ipairs(XTENSA_SUFFIXES) do
        if n:sub(-#suf) == suf then return target == "xtensa" end
    end
    return true
end

local function device_files(entry)
    local target = device_target()
    local out, seen = {}, {}
    local function add(list)
        for _, f in ipairs(list or {}) do
            if not seen[f] and runs_on(target, f) then
                seen[f] = true
                out[#out + 1] = f
            end
        end
    end
    add(entry.files)
    add(entry["files_" .. target])
    return out
end

-- ── Protocol packages ────────────────────────────────────────────────────────
-- Protocol packages install to internal flash (recommended: it loads even
-- without the SD card) or to the card — the user's choice, like apps — and
-- every file of a package stays on that drive. Every slot loads from both
-- drives, internal first; a protocol on the card with no card mounted is
-- "not installed" (that radio off, with a notice). Truth for "installed" =
-- the package dir on either drive, rechecked per render so an install in
-- the same session updates every row. The protocols a package carries for
-- other slots (the BLE companion) go to <slot>_protos/<id>/ on the
-- package's drive.
local PROTO_BASES      = { internal = "L:/meshpunk/lora_protos", sd = "S:/meshpunk/lora_protos" }
local SLOT_PROTO_TOPS  = { internal = "L:/meshpunk", sd = "S:/meshpunk" }
local PROTO_CAT      = "Protocols"        -- the pinned browse category

-- ── Themes ───────────────────────────────────────────────────────────────────
-- Folder themes live under these two bases (lib/theme discovers both on every
-- list(); folder name = catalog id). Installs go to the user's pick, the card
-- recommended like apps. Truth for "installed" = a .version marker in the
-- theme dir (store.themes, scanned at startup and after installs/removes).
local THEME_BASES = { internal = "L:/lua/themes", sd = "S:/meshpunk/themes" }
local THEME_CAT   = "Themes"   -- the pinned browse category

-- Where a protocol package lives: its dir and loc ("internal"|"sd"), internal
-- first (the loader's order), or nil when not installed.
local function proto_where(id)
    local d = PROTO_BASES.internal .. "/" .. id
    if fileman.exists(d) then return d, "internal" end
    d = PROTO_BASES.sd .. "/" .. id
    if fileman.exists(d) then return d, "sd" end
    return nil
end

local function proto_installed(id)
    return proto_where(id) ~= nil
end

-- nil when the entry's LoRa-protocol dependency is satisfied (or it has
-- none), else the required protocol id.
local function proto_required(entry)
    local need = entry and entry.requires_protocol
    if not need then return nil end
    if proto_installed(need) then return nil end
    return need
end

-- The record of one slot ({ slot, label, saved, active, running, live,
-- chip }), or nil when the device has no such slot. Firmware with
-- _proto_slots gives the record. Firmware without it has the LoRa slot when
-- it has _lora_proto() (-> active, saved) and the BLE slot when it has
-- _ble_proto_get() (-> saved, active, running).
local function slot_record(name)
    if type(_proto_slots) == "function" then
        for _, r in ipairs(_proto_slots()) do
            if r.slot == name then return r end
        end
        return nil
    end
    if name == "lora" and type(_lora_proto) == "function" then
        local active, saved = _lora_proto()
        return { slot = "lora", label = "LoRa", saved = saved, active = active,
                 running = active ~= "none", live = false, chip = true }
    end
    if name == "ble" and type(_ble_proto_get) == "function" then
        local saved, active, running = _ble_proto_get()
        return { slot = "ble", label = "BLE", saved = saved, active = active,
                 running = running == true, live = true, chip = true }
    end
    return nil
end

-- The name of a slot's radio in user texts: the firmware's label ("BLE"),
-- or the slot name in capitals when the firmware reports no such slot.
local function slot_label(name)
    local r = slot_record(name)
    return (r and r.label) or name:upper()
end

-- The LoRa protocol running now (nil when the firmware reports no LoRa
-- slot).
local function active_proto()
    local r = slot_record("lora")
    return r and r.active or nil
end

-- The LoRa slot switches at a tap in Settings > Lora on firmware with LoRa
-- ABI 5 (it has _proto_switch_take); older firmware switches it at a
-- restart.
local LORA_SWITCHES_NOW = type(_proto_switch_take) == "function"

-- Ordered version compare: true only when the catalog version is strictly
-- newer than the installed one. Plain inequality offered DOWNGRADES whenever
-- the device was ahead of the catalog (freshly flashed firmware, repo not
-- pushed yet). Versions split into numeric segments ("1.0.10" -> 1,0,10;
-- missing segments = 0); if either side has no digits at all, fall back to
-- inequality so exotic version strings keep updating. Rollback convention:
-- republish old content under a HIGHER version — lowering a catalog version
-- no longer reaches devices. (Self-contained here, like fw_required: the
-- store-updated app can't rely on the firmware-shipped downloader.)
local function version_newer(cat_v, inst_v)
    cat_v, inst_v = tostring(cat_v or ""), tostring(inst_v or "")
    local a, b = {}, {}
    for n in cat_v:gmatch("%d+") do a[#a + 1] = tonumber(n) end
    for n in inst_v:gmatch("%d+") do b[#b + 1] = tonumber(n) end
    if #a == 0 or #b == 0 then return cat_v ~= inst_v end
    for i = 1, math.max(#a, #b) do
        local x, y = a[i] or 0, b[i] or 0
        if x ~= y then return x > y end
    end
    return false
end

-- An install gets an Update when the catalog version is newer, or the same
-- version lacks this device's build (a card moved from another target).
-- Never when the catalog's version is older: that is the other catalog's
-- install, offered as "Install v<x> from <catalog>" on its page instead.
local function update_offered(entry, inst)
    if version_newer(entry.version, inst.version) then return true end
    return build_missing(entry, inst) and not version_newer(inst.version, entry.version)
end

-- ── Catalogs ─────────────────────────────────────────────────────────────────
-- Stable (the published apps) and Dev (apps in development, and versions that
-- need a dev firmware's API level). The running firmware picks the default:
-- Dev when the installed release tag (_ota_info().installed) is a dev tag or
-- empty (a build flashed without a release data pack), else Stable, and
-- Stable on firmware without _ota_info. The switch on the browse page stores
-- the other in L:/app_library.cfg while it differs from the default, and
-- S:/meshpunk/appstore.toml [source] url replaces both ("Custom").
-- lib/downloader carries these rules from FW_API 16 on (catalog,
-- catalog_default, set_catalog, cache_path); an older one reads the stable
-- repo only, so this app keeps its own copy of them for it and points the
-- downloader's base_url at the choice (store-updated app, firmware-shipped
-- lib: the reason fw_required has its own copy here).
local CATALOG_LABEL = { stable = "Stable", dev = "Dev", custom = "Custom" }

local function own_catalogs()
    local URLS = {
        stable = "https://raw.githubusercontent.com/PhilMo6/meshpunk-apps/main",
        dev    = "https://raw.githubusercontent.com/PhilMo6/meshpunk-apps-dev/main",
    }
    local CFG, SRC = "L:/app_library.cfg", "S:/meshpunk/appstore.toml"
    local toml = require("lib/toml")
    local src = nil
    local function default()
        if type(_ota_info) ~= "function" then return "stable" end
        local tag = tostring(_ota_info().installed or "")
        if tag == "" or tag:find("-dev", 1, true) then return "dev" end
        return "stable"
    end
    local function resolve()
        if src then return src end
        local data = fileman.read(SRC)
        if data then
            local ok, cfg = pcall(toml.parse, data)
            if ok and type(cfg) == "table" and type(cfg.source) == "table"
                and type(cfg.source.url) == "string" and cfg.source.url ~= "" then
                src = { id = "custom", url = (cfg.source.url:gsub("/+$", "")) }
                return src
            end
        end
        local saved = fileman.read(CFG)
        local id = saved and saved:match("catalog=(%a+)")
        if not (id and URLS[id]) then id = default() end
        src = { id = id, url = URLS[id] }
        return src
    end
    local c = {}
    function c.current() return resolve().id end
    c.default = default
    function c.reload() src = nil end
    function c.set(id)
        src = nil
        if id == default() then
            return (not fileman.exists(CFG)) or fileman.remove(CFG)
        end
        return fileman.write(CFG, "catalog=" .. id .. "\n")
    end
    function c.cache()
        local id = resolve().id
        if id == "stable" then return dl.STAGING.sd .. "/catalog.toml" end
        return dl.STAGING.sd .. "/catalog-" .. id .. ".toml"
    end
    -- The downloads (dl.run_install) take their URLs from dl.base_url().
    dl.base_url = function() return resolve().url end
    return c
end

local CAT
if dl.set_catalog then
    CAT = { current = dl.catalog, default = dl.catalog_default, set = dl.set_catalog,
            cache = dl.cache_path, reload = dl.reload_source }
else
    CAT = own_catalogs()
end

-- " from Dev" for an install whose marker names its catalog, else "".
local function origin_text(inst)
    local label = inst and inst.catalog and CATALOG_LABEL[inst.catalog]
    return label and (" from " .. label) or ""
end

-- ── App state ────────────────────────────────────────────────────────────────
local store = {
    catalog   = nil,     -- parsed catalog.toml ({ meta=, apps={...}, protocols={...} })
    installed = {},      -- clean name -> {version, location, category, dir, display}
    themes    = {},      -- theme id -> {id, version, loc, dir, catalog} for store themes
    offline   = false,   -- true when showing the cached catalog
}

local root = apps.new_root()
root:set { w = W, h = H, pad_all = 0, border_width = 0, bg_opa = 0 }
root:clear_flag(lvgl.FLAG.SCROLLABLE)
theme.show_background()

local vw = nil
local cur_cat = nil        -- category page being viewed (nil = category root)
local cur_updates = false  -- true when the Updates page is showing
local cur_others = false   -- true when cur_cat's "other devices" page is showing
local show_browse, show_category, show_protocols, show_themes, show_updates, show_others, refresh_view, start  -- forward decls

local function toast(msg)
    pcall(utils.createNotification, root, tostring(msg), 2500)
end

local function swap_view(builder)
    local old = vw
    vw = root:Object {
        w = W, h = H, x = 0, y = 0,
        bg_opa = 0, border_width = 0, pad_all = 0, radius = 0,
    }
    vw:clear_flag(lvgl.FLAG.SCROLLABLE)
    builder(vw)
    if old then apps.delete_view(old) end
end

-- Dimmed overlay + centered box as its own nav scope (Files-app pattern).
local function modal(box_opts, build)
    local overlay = root:Object {
        w = W, h = H, x = 0, y = 0,
        bg_color = "#000000", bg_opa = 140, border_width = 0, pad_all = 0,
        radius = 0,
    }
    overlay:clear_flag(lvgl.FLAG.SCROLLABLE)
    overlay:add_flag(lvgl.FLAG.CLICKABLE)

    local box = overlay:Object {
        w = box_opts.w or (W - 70),
        h = box_opts.h or lvgl.SIZE_CONTENT,
        align = lvgl.ALIGN.CENTER,
        radius = 6, border_width = 1, pad_all = 8,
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
    return close
end

local function confirm(title, warn, on_yes, on_no)
    modal({}, function(box, close)
        box:Label { text = title, w = lvgl.PCT(100) }
        if warn then
            box:Label { text = warn, text_color = "#ff5555", w = lvgl.PCT(100) }
        end
        local yes = box:Button { w = lvgl.PCT(100), h = 26 }
        yes:Label { text = "Yes", align = lvgl.ALIGN.CENTER }
        yes:onevent(lvgl.EVENT.RELEASED, function()
            close()
            on_yes()
        end)
        local no = box:Button { w = lvgl.PCT(100), h = 26 }
        no:Label { text = "No", align = lvgl.ALIGN.CENTER }
        no:onevent(lvgl.EVENT.RELEASED, function()
            close()
            if on_no then on_no() end
        end)
    end)
end

-- A plain message with a Close button (for pointers the user must read, as
-- opposed to a toast that vanishes).
local function notice(text)
    modal({}, function(box, close)
        box:Label { text = text, w = lvgl.PCT(100) }
        local ok = box:Button { w = lvgl.PCT(100), h = 26 }
        ok:Label { text = "Close", align = lvgl.ALIGN.CENTER }
        ok:onevent(lvgl.EVENT.RELEASED, close)
    end)
end

-- An install, update or remove that did not complete: the reason stays on
-- screen until Close and goes to the console as an [APPLIB] line. A cancel
-- is only a toast.
local function failed(what, err)
    if err == "cancelled" then
        toast("Cancelled")
        return
    end
    print("[APPLIB] " .. what .. ": " .. tostring(err))
    notice(what .. "\n\n" .. tostring(err))
end

-- ── Installed scan ───────────────────────────────────────────────────────────
-- Tracked apps are those with a .version file. Every firmware app now ships
-- one, and store installs write one, so this maps the catalog to what's on
-- the device — keyed by the marker's catalog id when it has one, else by the
-- folder name (older markers; folder = catalog `name` for those). The id key
-- is what lets two categories each hold e.g. a "Settings" folder.

local function inst_key(entry)
    return entry.id or entry.name
end

-- Installed record for a catalog entry. Id key first; an entry carrying
-- `was` (its pre-id folder name) also joins an old un-id'd install under
-- that key — the category-migration path. NO blanket name fallback: two
-- entries may share a display name across categories.
local function find_inst(entry)
    return store.installed[inst_key(entry)]
        or (entry.was and store.installed[entry.was]) or nil
end

-- Read one registry record's .version marker into `installed` (no-op for
-- untracked apps).
local function note_installed(installed, rec)
    local v = dl.read_version(rec.dir)
    if not v then return end
    local clean = rec.raw_name or rec.name
    installed[v.id or clean] = {
        name     = clean,
        id       = v.id,
        version  = v.version,
        location = v.location,
        category = v.category,
        locked   = v.locked,
        target   = v.target,   -- nil on markers from downloaders before target=
        catalog  = v.catalog,  -- nil on markers from downloaders before catalog=
        dir      = rec.dir,
        display  = rec.name,
    }
end

-- Synchronous scan, used by the install/remove completion paths (the card
-- has just completed a write there).
local function scan_installed()
    local installed = {}
    for _, rec in ipairs(apps.all()) do note_installed(installed, rec) end
    store.installed = installed
end

-- The same scan as a run_steps step: a tick ends after the first card read
-- or after SCAN_BATCH reads, whichever comes first, so no tick holds the UI
-- core for more than one SD operation plus a few internal-flash reads.
-- store.installed is replaced only once the walk completes.
local SCAN_BATCH = 8

local function scan_step()
    local list, i, installed = nil, 0, {}
    return function()
        list = list or apps.all()
        local reads = 0
        while true do
            i = i + 1
            local rec = list[i]
            if not rec then
                store.installed = installed
                return true
            end
            note_installed(installed, rec)
            reads = reads + 1
            if reads >= SCAN_BATCH or fileman.split(rec.dir) == "S" then
                return false
            end
        end
    end
end

-- ── Installed themes ─────────────────────────────────────────────────────────
-- Store themes are the theme dirs carrying a .version marker; the built-in
-- default and hand-copied themes have none and never appear here. One record
-- per id, internal first when both drives hold a marker.

local function note_theme(found, loc, name)
    if found[name] then return end
    local dir = THEME_BASES[loc] .. "/" .. name
    local v = dl.read_version(dir)
    if v then
        found[name] = { id = name, dir = dir, loc = loc, version = v.version, catalog = v.catalog }
    end
end

local function theme_dirs()
    local out = {}
    for _, loc in ipairs({ "internal", "sd" }) do
        for _, en in ipairs(fileman.list(THEME_BASES[loc], { sizes = false }) or {}) do
            if en.type == "dir" then out[#out + 1] = { loc = loc, name = en.name } end
        end
    end
    return out
end

-- Synchronous scan, used by the theme install/remove completion paths.
local function scan_themes()
    local found = {}
    for _, q in ipairs(theme_dirs()) do note_theme(found, q.loc, q.name) end
    store.themes = found
end

-- The same scan as a run_steps step, paced like scan_step: the two directory
-- listings take one tick, then one card read (or SCAN_BATCH internal reads)
-- per tick. store.themes is replaced only once the walk completes.
local function theme_scan_step()
    local queue, i, found = nil, 0, {}
    return function()
        if not queue then
            queue = theme_dirs()
            return false
        end
        local reads = 0
        while true do
            i = i + 1
            local q = queue[i]
            if not q then
                store.themes = found
                return true
            end
            note_theme(found, q.loc, q.name)
            reads = reads + 1
            if reads >= SCAN_BATCH or q.loc == "sd" then
                return false
            end
        end
    end
end

-- Catalog entries whose installed version is behind the catalog's, or whose
-- install lacks this device's build. The Updates list on the root page;
-- empty = nothing to show. Firmware-gated and other-device entries are
-- excluded — nothing actionable to offer; their rows say so instead.
local function pending_updates()
    local out = {}
    for _, e in ipairs(store.catalog.apps) do
        local inst = find_inst(e)
        if inst and not fw_required(e) and not requires_unmet(e)
            and update_offered(e, inst) then
            out[#out + 1] = { entry = e, inst = inst }
        end
    end
    table.sort(out, function(a, b) return a.entry.name < b.entry.name end)
    return out
end

-- ── Catalog lookups ──────────────────────────────────────────────────────────

local function catalog_protocols()
    return (store.catalog and store.catalog.protocols) or {}
end

local function find_proto(id)
    for _, pe in ipairs(catalog_protocols()) do
        if pe.id == id then return pe end
    end
    return nil
end

local function find_app(id)
    for _, ae in ipairs((store.catalog and store.catalog.apps) or {}) do
        if ae.id == id then return ae end
    end
    return nil
end

-- Display name for a protocol id (catalog name, else the id itself).
local function proto_name(id)
    local pe = find_proto(id)
    return (pe and pe.name) or id
end

-- Installed record of a protocol package: its dir, loc and .version marker
-- version ("?" = present but unmarked, a hand-copied elf), or nil.
local function proto_inst(pe)
    local dir, loc = proto_where(pe.id)
    if not dir then return nil end
    local v = dl.read_version(dir)
    return { dir = dir, loc = loc, version = (v and v.version) or "?",
             target = v and v.target or nil, catalog = v and v.catalog or nil }
end

local function catalog_themes()
    return (store.catalog and store.catalog.themes) or {}
end

-- Installed record of a catalog theme (see store.themes), or nil.
local function theme_inst(te)
    return store.themes[te.id]
end

-- ── Install targets ──────────────────────────────────────────────────────────

local function type_badge(entry)
    return (entry.type == "elf") and "[ELF]" or "[Lua]"
end

-- Final install dir for a catalog entry at a location ("sd"|"internal").
local function target_dir(entry, loc)
    local drive = (loc == "sd") and "S" or "L"
    local dir = drive .. ":" .. apps.paths()[loc]
    if type(entry.category) == "string" and entry.category ~= "" then
        dir = dir .. "/" .. entry.category
    end
    return fileman.normalize(dir .. "/" .. entry.name)
end

-- ── Dialogs ──────────────────────────────────────────────────────────────────

-- The catalog button on the browse page: Stable <-> Dev, asked first; the
-- chosen catalog loads at once. While appstore.toml names a source the
-- button only explains it.
local function switch_catalog()
    local cur = CAT.current()
    if cur == "custom" then
        notice("This device reads the catalog that S:/meshpunk/appstore.toml names. "
            .. "Remove that file to choose Stable or Dev here.")
        return
    end
    local to = (cur == "dev") and "stable" or "dev"
    local what = (to == "dev")
        and "It lists apps in development and versions that need a dev firmware."
        or  "It lists the published apps."
    confirm("Switch to the " .. CATALOG_LABEL[to] .. " catalog?\n" .. what
            .. "\nThis firmware uses " .. CATALOG_LABEL[CAT.default()] .. " by default.",
            (to == "dev") and "Dev apps may be unfinished." or nil,
            function()
                if not CAT.set(to) then
                    toast("Could not save the choice")
                    return
                end
                start()
            end)
end

local function show_info()
    -- Fixed-height box + inner scrollable body (Files preview-modal pattern) —
    -- the text is taller than the screen, SIZE_CONTENT would overflow it.
    modal({ w = W - 20, h = H - 20 }, function(box, close)
        box:Label { text = "About the App Library", w = lvgl.PCT(100), h = 18 }
        local body = box:Object {
            w = lvgl.PCT(100), h = H - 90,
            border_width = 1, pad_all = 4, radius = 0,
        }
        body:Label {
            text = "Two catalogs: Stable lists the published\n"
                .. "apps; Dev lists apps in development and\n"
                .. "versions that need a dev firmware. The\n"
                .. "button beside Refresh names the one in use\n"
                .. "and switches; this firmware uses "
                .. CATALOG_LABEL[CAT.default()] .. "\n"
                .. "by default. An app newer than the catalog's\n"
                .. "version offers that version on its page.\n\n"
                .. "[Lua] apps run inside the firmware's Lua\n"
                .. "interpreter. They can use the Meshpunk API\n"
                .. "(files, WiFi, radio) but can't run native\n"
                .. "code on the hardware.\n\n"
                .. "[ELF] apps are native binaries loaded by the\n"
                .. "ELF loader. They have full hardware access\n"
                .. "and take over the whole device while running\n"
                .. "(Lua and other apps are shut down).\n\n"
                .. "[Protocol] packages are radio protocols. LoRa\n"
                .. "ones (MeshCore, MTLite) install to internal\n"
                .. "storage and are chosen in Settings > Lora.\n"
                .. "Bluetooth ones (Bluetooth\n"
                .. "Input) are chosen in Settings > Ble and start\n"
                .. "at once. Installing one offers its apps;\n"
                .. "nothing about them installs silently.\n\n"
                .. "[Theme] packages recolor the whole UI and may\n"
                .. "bring a wallpaper and font. Apply one here or\n"
                .. "switch between installed themes in\n"
                .. "Settings > Theme.\n\n"
                .. "Each category ends with an \"N more for other\n"
                .. "devices\" row: entries built for another chip\n"
                .. "or needing hardware this device lacks, with\n"
                .. "the reason. Emulators ship one build per CPU;\n"
                .. "the device downloads its own.\n\n"
                .. "Everything in the store comes from a curated\n"
                .. "GitHub repo, reviewed before listing.",
            w = lvgl.PCT(100),
        }
        local close_btn = box:Button { w = lvgl.PCT(100), h = 26 }
        close_btn:Label { text = "Close", align = lvgl.ALIGN.CENTER }
        close_btn:onevent(lvgl.EVENT.RELEASED, close)
    end)
end

-- Below this many free bytes a drive cannot hold the two folders every
-- install creates (staging dir, then the final dir): the mkdir fails before
-- any download starts. Same value as lib/downloader's LOW_SPACE gate, kept
-- here too because this app is store-updated onto firmware whose downloader
-- may predate that field.
local LOW_SPACE = 16 * 1024

local function low_space_msg(loc)
    return "Low space on " .. (loc == "sd" and "the SD card" or "internal storage")
        .. ". Free up space and try again."
end

-- Pick SD/Internal, showing free space; cb(loc) on choice. Apps recommend
-- the card; opts.recommend = "internal" flips that (protocols: an internal
-- package loads even when the card is missing at boot) and opts.note adds
-- the reason line under the title. A drive under LOW_SPACE is marked
-- "low space" and refused. Cancel closes the box and runs opts.on_cancel
-- when given (a flow that goes on without this install).
local function pick_location(cb, opts)
    opts = opts or {}
    local drives = {}
    for _, d in ipairs(fileman.drives()) do drives[d.id] = d end
    modal({}, function(box, close)
        box:Label { text = "Install where?", w = lvgl.PCT(100), h = 18 }
        if opts.note then
            box:Label { text = opts.note, w = lvgl.PCT(100) }
        end

        local function option(label, loc, d)
            local sub, low
            if not d.mounted then
                sub = "not mounted"
            elseif d.total then
                local free = (d.total or 0) - (d.used or 0)
                low = free < LOW_SPACE
                sub = fileman.size_str(free) .. " free" .. (low and " - low space" or "")
            else
                sub = "mounted"
            end
            local b = box:Button { w = lvgl.PCT(100), h = 52 }
            b:Label { text = label, align = lvgl.ALIGN.TOP_LEFT }
            b:Label { text = sub, align = lvgl.ALIGN.BOTTOM_LEFT }
            b:onevent(lvgl.EVENT.RELEASED, function()
                if not d.mounted then
                    toast("SD card not mounted")
                    return
                end
                if low then
                    toast(low_space_msg(loc))
                    return
                end
                close()
                cb(loc)
            end)
        end

        local rec = opts.recommend or "sd"
        if rec == "internal" then
            option("Internal (recommended)", "internal", drives.L or { mounted = true })
            option("SD card", "sd", drives.S or { mounted = false })
        else
            option("SD card (recommended)", "sd", drives.S or { mounted = false })
            option("Internal", "internal", drives.L or { mounted = true })
        end

        local cancel_btn = box:Button { w = lvgl.PCT(100), h = 26 }
        cancel_btn:Label { text = "Cancel", align = lvgl.ALIGN.CENTER }
        cancel_btn:onevent(lvgl.EVENT.RELEASED, function()
            close()
            if opts.on_cancel then opts.on_cancel() end
        end)
    end)
end

-- Resolve a registry record for a (possibly SD-suffixed) app name and open it.
local function open_app(name)
    local rec = apps.get(name) or apps.get(name .. " (SD)")
    if rec then
        apps.launch(rec)
    else
        toast("App not found in launcher")
    end
end

-- ── USB driver dependencies ─────────────────────────────────────────────────
-- An app entry may carry drivers = { "<id>", ... } (ids from the catalog's
-- [[drivers]] list). They install AFTER the app, each where the user picks
-- (pick_location, internal recommended: a driver there loads without the
-- card), one run_install modal each; Cancel leaves that driver out and the
-- app's install goes on. Already-installed ids are skipped (updates stay
-- explicit in Tools/USB); a failed dep shows its reason (failed) but never
-- rolls back the app;
-- removal never touches drivers (they're shared between apps).
-- Drivers are the ONE dependency kind that installs on its own: they are
-- invisible plumbing for the app. LoRa protocols are deliberately NOT — see
-- the protocol flows below.
local DRV_BASES = { internal = "L:/usb_drivers", sd = "S:/meshpunk/usb_drivers" }

local function driver_installed(id)
    return fileman.exists("L:/usb_drivers/" .. id)
        or fileman.exists("S:/meshpunk/usb_drivers/" .. id)
end

local function install_driver_deps(entry, done)
    local wants = entry.drivers
    local cat_drivers = store.catalog and store.catalog.drivers
    if type(wants) ~= "table" or #wants == 0 then done() return end
    if type(cat_drivers) ~= "table" then done() return end

    local queue = {}
    for _, id in ipairs(wants) do
        if not driver_installed(id) then
            local found = nil
            for _, de in ipairs(cat_drivers) do
                if de.id == id then found = de break end
            end
            if found then queue[#queue + 1] = found
            else toast("Driver '" .. id .. "' not in catalog") end
        end
    end

    local i = 0
    local function next_dep()
        i = i + 1
        local de = queue[i]
        if not de then done() return end
        pick_location(function(loc)
            dl.run_install(root, {
                entry = de, kind = "drivers", loc = loc,
                final_dir = DRV_BASES[loc] .. "/" .. de.id,
                on_done = function(err)
                    if err then failed("Driver " .. de.id, err) end
                    next_dep()
                end,
            })
        end, {
            recommend = "internal",
            note = entry.name .. " uses the " .. (de.name or de.id)
                .. " driver. On internal storage it loads without the SD card.",
            on_cancel = next_dep,
        })
    end
    next_dep()
end

-- Installed record of a driver (its dir on whichever drive holds it, plus the
-- .version marker run_install wrote there — "?" for a hand-copied driver,
-- which version_newer then treats as updatable, the USB Host manager's rule).
local function driver_inst(de)
    for loc, base in pairs(DRV_BASES) do
        local dir = base .. "/" .. de.id
        if fileman.exists(dir) then
            local v = dl.read_version(dir)
            return { dir = dir, loc = loc, version = (v and v.version) or "?" }
        end
    end
    return nil
end

-- Installed drivers whose catalog version is ahead: they ride the Updates
-- page like apps and protocols (the in-place install the USB Host manager's
-- own "Get drivers" list runs). A driver loads when its device is plugged
-- in, so an update lands at the next plug-in — no reboot.
local function pending_driver_updates()
    local out = {}
    for _, de in ipairs((store.catalog and store.catalog.drivers) or {}) do
        local inst = driver_inst(de)
        if inst and not fw_required(de) and not requires_unmet(de)
            and version_newer(de.version, inst.version) then
            out[#out + 1] = { entry = de, inst = inst }
        end
    end
    table.sort(out, function(a, b) return (a.entry.name or a.entry.id) < (b.entry.name or b.entry.id) end)
    return out
end

-- ── Protocol package install ─────────────────────────────────────────────────

-- A protocol file is "<id>.<slot>proto.elf" (Xtensa build) or
-- "<id>.<slot>proto.rv32.elf" (RISC-V build), the id in the firmware's id
-- characters ([a-z0-9_]). Returns its slot and id, or nil for any other file
-- name.
local function proto_file(fname)
    local id, slot = fname:match("^([a-z0-9_]+)%.([a-z0-9]+)proto%.rv32%.elf$")
    if id then return slot, id end
    id, slot = fname:match("^([a-z0-9_]+)%.([a-z0-9]+)proto%.elf$")
    if id then return slot, id end
    return nil
end

-- A protocol package may carry protocols for other slots alongside its LoRa
-- protocol (the meshcore package carries the BLE companion: both versioned
-- together). Those load from their slot's own folder, so after a package
-- install or update each one moves to <slot>_protos/<id>/ on the package's
-- drive and gets a .version marker there, stamped with the PACKAGE version it came
-- from: that marker is what lets the Updates page notice one that is behind
-- its package (see pending_slot_proto_issues).
--
-- The package's slot protocols for this device's CPU build, as
-- { slot, id, file } (from the device's file list of the catalog entry):
-- every protocol file except the package's own LoRa protocol, which stays in
-- the package folder.
local function package_slot_protos(pe)
    local out = {}
    for _, f in ipairs(device_files(pe)) do
        local slot, id = proto_file(f)
        if slot and not (slot == "lora" and id == pe.id) then
            out[#out + 1] = { slot = slot, id = id, file = f }
        end
    end
    return out
end

-- The package carries a LoRa protocol of its own (its id) for this device's
-- build. A package without one (Bluetooth Input: a BLE protocol only) is
-- picked in its slot's Settings page and starts at once: its activation
-- text names that page, and its update needs no reboot.
local function package_has_lora(pe)
    for _, f in ipairs(device_files(pe)) do
        local slot, id = proto_file(f)
        if slot == "lora" and id == pe.id then return true end
    end
    return false
end

-- The folder of a slot protocol on drive loc ("internal"|"sd"), and the
-- folder that holds it.
local function slot_proto_base(sp, loc)
    return SLOT_PROTO_TOPS[loc] .. "/" .. sp.slot .. "_protos"
end

local function slot_proto_dir(sp, loc)
    return slot_proto_base(sp, loc) .. "/" .. sp.id
end

-- Where a slot protocol is: its dir and loc, internal first (the loader's
-- order), or nil when its file is on neither drive.
local function slot_proto_where(sp)
    for _, loc in ipairs({ "internal", "sd" }) do
        local d = slot_proto_dir(sp, loc)
        if fileman.exists(d .. "/" .. sp.file) then return d, loc end
    end
    return nil
end

-- "BLE meshcore_companion": how texts name one slot protocol.
local function slot_proto_name(sp)
    return slot_label(sp.slot) .. " " .. sp.id
end

-- Remove a slot protocol's folder (its files, then the folder). nil, or
-- the reason it failed.
local function remove_slot_proto_dir(d)
    for _, e in ipairs(fileman.list(d, { sizes = false }) or {}) do
        local ok, err = fileman.remove(d .. "/" .. e.name)
        if not ok then return tostring(err) end
    end
    local ok, err = fileman.remove(d)
    if not ok then return tostring(err) end
    return nil
end

-- Move the package's slot protocols out of its folder (just installed or
-- updated there) into their slot folders on the same drive (a rename, after
-- the slot folder's older copy is removed), each with its marker. A copy of
-- one on the other drive is the same package's
-- older file (the App Library once put them all on the internal drive,
-- which the slots look at first): it is removed, so the new one loads.
-- Returns nil when every step worked, else the steps that failed with
-- their reasons, one string: the install's own failure, which the caller
-- shows (its failure box, or a line of Update all's summary).
local function place_slot_protos(pe)
    local dir, loc = proto_where(pe.id)
    if not dir then return nil end
    local other = (loc == "sd") and "internal" or "sd"
    local fails = {}
    local function fail(sp, why)
        fails[#fails + 1] = slot_proto_name(sp) .. ": " .. why
    end
    for _, sp in ipairs(package_slot_protos(pe)) do
        local pdir = slot_proto_dir(sp, loc)
        fileman.mkdir(slot_proto_base(sp, loc))
        if not fileman.mkdir(pdir) then
            fail(sp, "Cannot create " .. pdir)
        else
            -- A rename onto an existing file fails on the SD card (FAT) and
            -- replaces it on the internal drive (LittleFS): an update's older
            -- copy is removed first, so both drives take the new one.
            local dst = pdir .. "/" .. sp.file
            local ok, err = true, nil
            if fileman.exists(dst) then
                ok, err = fileman.remove(dst)
                if not ok then err = "old copy not removed: " .. tostring(err) end
            end
            if ok then ok, err = fileman.move(dir .. "/" .. sp.file, dst) end
            if not ok then
                fail(sp, "Move failed: " .. tostring(err))
            elseif not fileman.write(pdir .. "/.version",
                    tostring(pe.version or "?") .. "\n" .. loc .. "\n\nid=" .. sp.id) then
                fail(sp, "Marker write failed")
            else
                local odir = slot_proto_dir(sp, other)
                if fileman.exists(odir) then
                    local rerr = remove_slot_proto_dir(odir)
                    if rerr then fail(sp, "Old copy not removed: " .. rerr) end
                end
            end
        end
    end
    if #fails == 0 then return nil end
    return table.concat(fails, "; ")
end

-- State of one slot protocol on the device relative to its package: the
-- installed marker version (nil when the elf is missing, "?" when unmarked).
local function slot_proto_state(sp)
    local pdir = slot_proto_where(sp)
    if not pdir then return nil end
    local v = dl.read_version(pdir)
    return (v and v.version) or "?"
end

-- Install (fresh, at `loc`) or update (in place, wherever it already lives)
-- one protocol package, with its own visible progress modal. done(err): nil
-- on success, "cancelled" on cancel, else the reason: the download's, or
-- the slot protocols that were not placed (place_slot_protos).
local function run_proto_install(pe, loc, done)
    local dir, have_loc = proto_where(pe.id)
    if dir then
        loc = have_loc
    else
        dir = PROTO_BASES[loc] .. "/" .. pe.id
    end
    dl.run_install(root, {
        entry = pe, kind = "protocols", loc = loc,
        final_dir = dir, old_dir = (have_loc and dir) or nil,
        on_done = function(err)
            if not err then err = place_slot_protos(pe) end
            done(err)
        end,
    })
end

-- Slot protocols that are BEHIND the installed package that ships them
-- (present, but marker absent or marker version ~= the package's installed
-- version). An ABSENT one is not an issue — it is a separate install the
-- user may have removed on purpose (the protocol menu offers the package
-- reinstall that restores it). The fix for "behind" is that same reinstall:
-- it places the elf again and rewrites the marker — so these ride the
-- Updates page as rows that run the package install.
local function pending_slot_proto_issues()
    local out = {}
    for _, pe in ipairs(catalog_protocols()) do
        local pinst = (not fw_required(pe) and not requires_unmet(pe)) and proto_inst(pe) or nil
        if pinst then
            local want = pinst.version
            for _, sp in ipairs(package_slot_protos(pe)) do
                local have = slot_proto_state(sp)
                if have and have ~= want then
                    out[#out + 1] = { entry = pe, sp = sp, have = have, want = want }
                end
            end
        end
    end
    return out
end

-- Installed protocol packages whose catalog version is ahead: they ride the
-- same Updates flow as apps (in-place apply into their install dir; the
-- running protocol is the boot-loaded copy, so the update lands at reboot).
local function pending_proto_updates()
    local out = {}
    for _, pe in ipairs(catalog_protocols()) do
        local pinst = (not fw_required(pe) and not requires_unmet(pe)) and proto_inst(pe) or nil
        if pinst and update_offered(pe, pinst) then
            out[#out + 1] = { entry = pe, inst = pinst }
        end
    end
    return out
end

-- Installed store themes whose catalog version is ahead: Updates rows that
-- apply in place where the theme lives.
local function pending_theme_updates()
    local out = {}
    for _, te in ipairs(catalog_themes()) do
        local tinst = (not fw_required(te) and not requires_unmet(te)) and theme_inst(te) or nil
        if tinst and version_newer(te.version, tinst.version) then
            out[#out + 1] = { entry = te, inst = tinst }
        end
    end
    table.sort(out, function(a, b) return a.entry.name < b.entry.name end)
    return out
end

-- After a package update. A LoRa protocol: the running one is the copy
-- loaded when it started, so the reboot prompt; one that is not running
-- loads when it is picked in Settings > Lora (firmware that switches LoRa at
-- a tap), so a note. A package of other slots' protocols (pe given, no LoRa
-- protocol): they load the next time they start (a switch in their Settings
-- page, a standby, a reboot), so a note.
local function proto_updated_prompt(pe)
    if pe and not package_has_lora(pe) then
        toast("Updated " .. pe.name .. ": loads the next time it starts")
        return
    end
    if pe and LORA_SWITCHES_NOW and pe.id ~= active_proto() then
        toast("Updated " .. pe.name .. ": pick it in Settings > Lora to run it")
        return
    end
    local okrp, rp = pcall(require, "lib/reboot_prompt")
    if okrp and rp then
        rp.show("Updated LoRa protocol loads at reboot")
    else
        toast("Reboot to load the updated protocol")
    end
end

-- ── App install ──────────────────────────────────────────────────────────────

local function install_done(entry, verb, after)
    return function(err)
        -- Rebuild FIRST, toast LAST: the registry rescan blocks the UI for
        -- seconds, and a toast created before it would have its self-delete
        -- timer and entry anim both come due during the freeze — the delete
        -- wins and the anim then fires on a dead object. Last also puts the
        -- toast above the fresh view instead of behind it.
        pcall(apps.refresh)   -- launcher registry picks up the change
        scan_installed()
        refresh_view()
        if err then
            failed(entry.name, err)
        else
            toast(verb .. " " .. entry.name)
            if after then after() end
        end
    end
end

-- The install/update itself, location already decided. `inst` = installed
-- record for an update (nil = fresh install at `loc`). finish(err) runs
-- after the app AND its driver deps (a driver failure shows its reason,
-- never fails the app).
local function install_app_at(entry, inst, loc, finish)
    if inst then
        -- Update in the location the app already lives in. The DIRECTORY is
        -- the catalog's current category+name: when an entry moved category,
        -- the update lands at the new home and run_install removes the old
        -- one (final_dir ~= old_dir = the migration case).
        dl.run_install(root, {
            entry = entry, kind = "apps", loc = loc,
            final_dir = target_dir(entry, loc), old_dir = inst.dir,
            on_done = function(err)
                if err then finish(err) return end
                install_driver_deps(entry, function() finish(nil) end)
            end,
        })
        return
    end
    local dir = target_dir(entry, loc)
    if apps.is_app(dir) then
        finish("Already installed there")
        return
    end
    if fileman.exists(dir) then
        finish("A folder with that name is in the way")
        return
    end
    dl.run_install(root, {
        entry = entry, kind = "apps", loc = loc,
        final_dir = dir,
        on_done = function(err)
            if err then finish(err) return end
            install_driver_deps(entry, function() finish(nil) end)
        end,
    })
end

-- Install or update one app from its detail menu. `after` (optional) runs
-- once the app is in place — the app-first protocol flow uses it for the
-- activation pointer.
local function do_install(entry, inst, after)
    -- Firmware and device gates (the menu never offers the action; these
    -- catch the rest).
    local need = fw_required(entry)
    if need then
        toast("Needs firmware update (API " .. need .. ")")
        return
    end
    local why = requires_unmet(entry)
    if why then
        toast("Not for this device: " .. why)
        return
    end
    if inst then
        local loc = (fileman.split(inst.dir) == "S") and "sd" or "internal"
        install_app_at(entry, inst, loc, install_done(entry, "Updated", after))
        return
    end
    pick_location(function(loc)
        install_app_at(entry, nil, loc, install_done(entry, "Installed", after))
    end)
end

-- Sequential batch (the protocol-first apps offer): every app in `list`
-- installs or updates at `loc`, one progress modal after another; a success
-- toasts and a failure stays up (failed), the registry refreshes ONCE at
-- the end (the rescan blocks
-- for seconds — not once per app). done() runs after the last one.
local function install_app_batch(list, loc, done)
    local i = 0
    local function next_app()
        i = i + 1
        local ae = list[i]
        if not ae then
            pcall(apps.refresh)
            scan_installed()
            refresh_view()
            done()
            return
        end
        local inst = find_inst(ae)
        local at = loc
        if inst then at = (fileman.split(inst.dir) == "S") and "sd" or "internal" end
        install_app_at(ae, inst, at, function(err)
            if err then failed(ae.name, err)
            else toast((inst and "Updated " or "Installed ") .. ae.name) end
            next_app()
        end)
    end
    next_app()
end

-- ── Protocol flows ───────────────────────────────────────────────────────────

-- The Settings page of each protocol slot other than LoRa.
local SLOT_SETTINGS = { ble = "Ble", wifi = "Wifi" }

local function activation_hint(pe)
    if package_has_lora(pe) then
        return LORA_SWITCHES_NOW and ("Pick " .. pe.name .. " in Settings > Lora to run it.")
            or ("Pick " .. pe.name .. " in Settings > Lora and reboot to run it.")
    end
    -- A package of other slots' protocols: each is picked in its slot's
    -- Settings page and runs at once. The protocol of the package's own id
    -- is named by the package's name (its row in Settings > Ble shows the
    -- same name).
    local where = {}
    for _, sp in ipairs(package_slot_protos(pe)) do
        local page = SLOT_SETTINGS[sp.slot]
        if page then
            local what = (sp.id == pe.id) and pe.name or sp.id
            where[#where + 1] = what .. " in Settings > " .. page
        end
    end
    if #where == 0 then return pe.name .. " is installed." end
    return "Pick " .. table.concat(where, ", ") .. " to run it; it starts at once."
end

-- Protocol-first: right after a protocol package installs, offer its primary
-- apps (catalog `apps` ids) — the ones not yet installed or behind the
-- catalog. Yes = one location pick, then the batch, each app visible. Either
-- answer ends with the activation pointer.
local function offer_proto_apps(pe)
    local todo, names = {}, {}
    for _, id in ipairs(pe.apps or {}) do
        local ae = find_app(id)
        if ae and not fw_required(ae) and not requires_unmet(ae) then
            local inst = find_inst(ae)
            if not inst or update_offered(ae, inst) then
                todo[#todo + 1] = ae
                names[#names + 1] = ae.name
            end
        end
    end
    if #todo == 0 then
        notice(pe.name .. " installed.\n\n" .. activation_hint(pe))
        return
    end
    confirm("Download the " .. pe.name .. " apps?\n" .. table.concat(names, ", "),
        nil,
        function()
            pick_location(function(loc)
                install_app_batch(todo, loc, function()
                    notice(activation_hint(pe))
                end)
            end)
        end,
        function()
            notice(activation_hint(pe))
        end)
end

-- After drivers update: the apps their catalog entries name (`apps`; the
-- Gamepad app holds the gamepad driver's pad layouts and mapping) that are
-- not installed, and with `updates` also the installed ones the catalog has
-- an update for (update_offered), offered the same way: Yes = a location
-- pick when one of them is new, then the batch (an update stays on the
-- drive it is on); No = nothing. Update all passes no `updates`: its batch
-- has run every app update already. USB Host makes the same offer after
-- its installs.
local function offer_driver_apps(drivers, updates)
    local todo, new, upd, named_all, dnames, seen = {}, {}, {}, {}, {}, {}
    for _, de in ipairs(drivers) do
        local named = false
        for _, id in ipairs(de.apps or {}) do
            local ae = find_app(id)
            if ae and not seen[id] and not fw_required(ae) and not requires_unmet(ae) then
                local inst = find_inst(ae)
                if not inst or (updates and update_offered(ae, inst)) then
                    seen[id] = true
                    named = true
                    todo[#todo + 1] = ae
                    if inst then
                        upd[#upd + 1] = ae.name
                        named_all[#named_all + 1] = ae.name .. " " .. tostring(ae.version)
                    else
                        new[#new + 1] = ae.name
                        named_all[#named_all + 1] = ae.name
                    end
                end
            end
        end
        if named then dnames[#dnames + 1] = de.name or de.id end
    end
    if #todo == 0 then return end
    local ask
    if #upd == 0 then
        ask = "Download " .. ((#todo > 1) and "them?" or "it?")
    elseif #new == 0 then
        ask = "Update " .. ((#todo > 1) and "them?" or "it?")
    else
        ask = "Download " .. table.concat(new, ", ") .. " and update " .. table.concat(upd, ", ") .. "?"
    end
    confirm("The " .. table.concat(dnames, ", ") .. " driver" .. ((#dnames > 1) and "s work" or " works")
            .. " with " .. table.concat(named_all, ", ") .. ". " .. ask,
        nil,
        function()
            if #new == 0 then
                install_app_batch(todo, nil, function() end)
                return
            end
            pick_location(function(loc)
                install_app_batch(todo, loc, function() end)
            end)
        end,
        function() end)
end

-- Remove a protocol PACKAGE (its lora_protos/<id>/ dir only). Its apps and
-- the slot protocols it placed stay installed — they are separate installs,
-- gated on the protocol, and the user removes them on their own. The
-- protocol's data home (settings, peers, messages on the mesh storage) is
-- untouched, so a reinstall picks up where it left off. Removing the
-- running/selected protocol is allowed and warned: the next boot runs the
-- no-radio floor until another protocol is picked — nothing is re-selected
-- silently.
local function do_remove_proto(pe)
    local rec = slot_record("lora")
    local active, saved = rec and rec.active, rec and rec.saved
    local warn = nil
    if pe.id == active or pe.id == saved then
        warn = "This is the " .. ((pe.id == active) and "running" or "selected")
            .. " LoRa protocol: the radio will be OFF after the next reboot "
            .. "until you pick another one in Settings > Lora."
    end
    -- The slot protocols it carries, by radio: "Its apps and its BLE
    -- protocol stay installed".
    local labels, seen = {}, {}
    for _, sp in ipairs(package_slot_protos(pe)) do
        local label = slot_label(sp.slot)
        if not seen[label] then
            seen[label] = true
            labels[#labels + 1] = label
        end
    end
    local stays = (#labels == 0) and "Its apps stay installed"
        or ("Its apps and its " .. table.concat(labels, " and ")
            .. ((#labels == 1) and " protocol" or " protocols") .. " stay installed")
    confirm('Remove the "' .. pe.name .. '" protocol?\n'
            .. stays .. "; its settings and messages stay on storage.",
        warn,
        function()
            local dir, loc = proto_where(pe.id)
            if not dir then toast("Not installed") refresh_view() return end
            dl.run_remove(root, pe.name, dir, {
                parent_base = PROTO_BASES[loc],
                on_done = function(err)
                    refresh_view()
                    if err then failed(pe.name, err) else toast("Removed " .. pe.name .. " protocol") end
                end,
            })
        end)
end

-- Remove one slot protocol (its <slot>_protos/<id>/ dir only) — the same
-- separate-install rule as apps: the package that shipped it stays, and a
-- package reinstall brings it back. Removing the slot's saved protocol is
-- allowed and warned: that radio is off after the next reboot until another
-- protocol is picked for it in Settings (the loaded copy keeps running until
-- then; nothing is re-selected silently).
local function do_remove_slot_proto(sp)
    local label = slot_label(sp.slot)
    local rec = slot_record(sp.slot)
    local warn = nil
    if rec and rec.saved == sp.id then
        warn = "This is the selected " .. label .. " protocol: " .. label
            .. " will be OFF after the next reboot until you pick another "
            .. label .. " protocol in Settings."
    end
    confirm('Remove the "' .. sp.id .. '" ' .. label .. ' protocol?\n'
            .. "Its package stays installed; reinstalling the package brings it back.",
        warn,
        function()
            local pdir, loc = slot_proto_where(sp)
            if not pdir then toast("Not installed") refresh_view() return end
            dl.run_remove(root, sp.id, pdir, {
                parent_base = slot_proto_base(sp, loc),
                on_done = function(err)
                    refresh_view()
                    if err then failed(slot_proto_name(sp), err)
                    else toast("Removed " .. slot_proto_name(sp)) end
                end,
            })
        end)
end

-- Detail menu for a protocol package: description, versions, and the one
-- action its state allows. Install -> the apps offer; Update -> the reboot
-- prompt (the running copy is the boot-loaded one). Installed packages also
-- get Remove (package dir only — see do_remove_proto), and each installed
-- slot protocol its own Remove (see do_remove_slot_proto).
local function proto_menu(pe)
    local inst = proto_inst(pe)
    local active = active_proto()
    modal({}, function(box, close)
        box:Label { text = pe.name, w = lvgl.PCT(100), h = 18 }
        box:Label {
            text = "[Protocol]  v" .. tostring(pe.version)
                .. (pe.author and ("  by " .. pe.author) or ""),
            w = lvgl.PCT(100), h = 16,
        }
        if pe.description then
            box:Label { text = pe.description, w = lvgl.PCT(100) }
        end
        if inst then
            box:Label {
                text = "Installed: v" .. tostring(inst.version) .. origin_text(inst) .. " on "
                    .. ((inst.loc == "sd") and "SD" or "Internal")
                    .. ((active == pe.id) and "  (running now)" or ""),
                w = lvgl.PCT(100),
            }
        end

        local function item(text, fn)
            local b = box:Button { w = lvgl.PCT(100), h = 26 }
            b:Label { text = text, align = lvgl.ALIGN.CENTER }
            b:onevent(lvgl.EVENT.RELEASED, function()
                close()
                fn()
            end)
        end

        if inst then
            -- Its slot protocols: the version each marker carries (a line
            -- that wraps), and under it a Remove for one that is present (a
            -- separate install, like apps).
            for _, sp in ipairs(package_slot_protos(pe)) do
                local have = slot_proto_state(sp)
                box:Label {
                    text = slot_proto_name(sp) .. ": "
                        .. (have and ("v" .. have) or "not installed")
                        .. ((have and have ~= tostring(inst.version)) and "  (behind)" or ""),
                    w = lvgl.PCT(100),
                }
                if have then
                    local s = sp
                    item("Remove " .. slot_label(sp.slot) .. " protocol", function() do_remove_slot_proto(s) end)
                end
            end
        end

        -- Update, slot protocol restore and an older catalog version all
        -- reinstall the package in place, then the reboot prompt.
        local function reinstall()
            run_proto_install(pe, nil, function(err)
                if err then
                    refresh_view()
                    failed(pe.name, err)
                    return
                end
                refresh_view()
                proto_updated_prompt(pe)
            end)
        end

        local need = fw_required(pe)
        local why = requires_unmet(pe)
        if need then
            box:Label {
                text = "Needs a firmware update first\n(needs API " .. need
                    .. ", device has " .. FW_API .. ")",
                text_color = "#ff5555", w = lvgl.PCT(100),
            }
        elseif why then
            box:Label { text = "Not for this device: " .. why,
                        text_color = "#ff5555", w = lvgl.PCT(100) }
        elseif not inst then
            item("Install", function()
                local function install_at(loc)
                    run_proto_install(pe, loc, function(err)
                        if err then
                            refresh_view()
                            failed(pe.name, err)
                            return
                        end
                        refresh_view()
                        offer_proto_apps(pe)
                    end)
                end
                pick_location(install_at, { recommend = "internal",
                       note = "Internal loads even without the SD card; a protocol on the card needs the card (that radio stays off without it)." })
            end)
        elseif update_offered(pe, inst) then
            item(version_newer(pe.version, inst.version)
                    and ("Update to v" .. tostring(pe.version))
                    or "Update - adds this device's build", reinstall)
        elseif version_newer(inst.version, pe.version) then
            -- The install is newer than this catalog's version.
            local from = CATALOG_LABEL[CAT.current()]
            item("Install v" .. tostring(pe.version) .. " from " .. from, function()
                confirm("Install v" .. tostring(pe.version) .. " of " .. pe.name
                        .. " from the " .. from .. " catalog?",
                        "It replaces v" .. tostring(inst.version) .. origin_text(inst) .. ".",
                        reinstall)
            end)
        else
            -- Up to date — unless a slot protocol it ships is absent
            -- (removed) or behind, in which case a package reinstall
            -- restores it (same download). The button names the first one.
            local broken = nil
            for _, sp in ipairs(package_slot_protos(pe)) do
                if not broken and slot_proto_state(sp) ~= tostring(inst.version) then
                    broken = sp
                end
            end
            if broken then
                item("Reinstall package (restores " .. slot_label(broken.slot) .. " protocol)",
                     reinstall)
            else
                box:Label {
                    text = (active == pe.id) and "Up to date." or ("Up to date. " .. activation_hint(pe)),
                    w = lvgl.PCT(100),
                }
            end
        end
        if inst then
            item("Remove", function() do_remove_proto(pe) end)
        end

        local cancel_btn = box:Button { w = lvgl.PCT(100), h = 26 }
        cancel_btn:Label { text = "Close", align = lvgl.ALIGN.CENTER }
        cancel_btn:onevent(lvgl.EVENT.RELEASED, close)
    end)
end

-- One row on the Protocols page (same shape as an app row).
local function proto_row(content, pe)
    local inst = proto_inst(pe)
    local state
    if inst and not update_offered(pe, inst) then
        state = "Installed"
    elseif fw_required(pe) then
        state = "Needs FW"
    elseif requires_unmet(pe) then
        state = "Other device"
    elseif inst then
        state = "Update"
    else
        state = "Install"
    end
    if inst and active_proto() == pe.id then state = state .. " (active)" end

    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = pe.name .. "  v" .. tostring(pe.version) .. "  [Protocol]",
        align = lvgl.ALIGN.TOP_LEFT,
    }
    local desc = pe.description or ""
    if #desc > 30 then desc = desc:sub(1, 29) .. "~" end
    row:Label { text = desc, align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = state, align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function() proto_menu(pe) end)
end

-- One Updates-page row for a protocol package; tapping applies the update
-- directly (its detail menu offers the same thing).
local function proto_update_row(content, su)
    local pe = su.entry
    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = pe.name .. "  v" .. tostring(su.inst.version)
            .. " > v" .. tostring(pe.version) .. "  [Protocol]",
        align = lvgl.ALIGN.TOP_LEFT,
    }
    row:Label { text = package_has_lora(pe) and "LoRa protocol package" or "Protocol package",
                align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = "Update", align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function()
        run_proto_install(pe, nil, function(err)
            if err then
                failed(pe.name, err)
                return
            end
            proto_updated_prompt(pe)
            refresh_view()
        end)
    end)
end

-- One Updates-page row for a USB driver; tapping updates it in place where
-- it lives (drivers have no detail menu — Tools > USB Host manages them).
local function driver_update_row(content, du)
    local de, inst = du.entry, du.inst
    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = (de.name or de.id) .. "  v" .. tostring(inst.version)
            .. " > v" .. tostring(de.version) .. "  [Driver]",
        align = lvgl.ALIGN.TOP_LEFT,
    }
    row:Label { text = "USB driver - loads at next plug-in", align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = "Update", align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function()
        dl.run_install(root, {
            entry = de, kind = "drivers", loc = inst.loc,
            final_dir = inst.dir, old_dir = inst.dir,
            on_done = function(err)
                if err then
                    failed(de.name or de.id, err)
                    return
                end
                toast("Updated driver " .. (de.name or de.id))
                refresh_view()
                offer_driver_apps({ de }, true)
            end,
        })
    end)
end

-- One Updates-page row for a slot protocol that is behind the package
-- shipping it; tapping reinstalls that package (the elf and its marker come
-- back with it).
local function slot_proto_issue_row(content, bi)
    local pe = bi.entry
    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = bi.sp.id .. "  v" .. tostring(bi.have)
            .. " > v" .. tostring(bi.want) .. "  [" .. slot_label(bi.sp.slot) .. " protocol]",
        align = lvgl.ALIGN.TOP_LEFT,
    }
    row:Label { text = "Reinstalls the " .. pe.name .. " package", align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = "Repair", align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function()
        run_proto_install(pe, nil, function(err)
            if err then
                failed(pe.name, err)
                return
            end
            proto_updated_prompt(pe)
            refresh_view()
        end)
    end)
end

-- ── Themes: install, remove, menu, rows ──────────────────────────────────────

-- Install (fresh, at `loc`) or update (in place, wherever it lives) one
-- theme, with its own progress modal. done(err): nil on success, "cancelled"
-- on cancel. A hand-copied theme folder under the catalog id is never
-- overwritten.
local function run_theme_install(te, loc, done)
    local inst = theme_inst(te)
    local dir = inst and inst.dir or (THEME_BASES[loc] .. "/" .. te.id)
    if not inst and fileman.exists(dir) then
        done("A theme folder named " .. te.id .. " already exists there")
        return
    end
    dl.run_install(root, {
        entry = te, kind = "themes", loc = inst and inst.loc or loc,
        final_dir = dir, old_dir = inst and inst.dir or nil,
        on_done = function(err)
            if not err then scan_themes() end
            done(err)
        end,
    })
end

-- Remove one store theme (its dir only; the themes base is its parent, so no
-- parent_base). Removing the active theme would leave lib/theme's cached
-- record pointing at a deleted dir — default is applied first. The default
-- theme itself is the fallback anchor (theme.apply falls back to it on any
-- failure): updatable, never removable — theme_menu never offers this for it.
local function do_remove_theme(name, inst)
    confirm('Remove the "' .. name .. '" theme?', nil, function()
        if theme.current() == inst.id then theme.apply("default") end
        dl.run_remove(root, name, inst.dir, {
            on_done = function(err)
                scan_themes()
                refresh_view()
                if err then failed(name, err) else toast("Removed " .. name) end
            end,
        })
    end)
end

-- Detail menu for a theme: `te` = catalog entry (nil for a store install
-- that fell out of the catalog), `inst` = installed record (nil when not
-- installed). Install asks where (the card recommended, like apps); Apply
-- recolors the chrome live and persists the choice.
local function theme_menu(te, inst)
    local id = te and te.id or inst.id
    local name = te and te.name or inst.id
    modal({}, function(box, close)
        box:Label { text = name, w = lvgl.PCT(100), h = 18 }
        if te then
            box:Label {
                text = "[Theme]  v" .. tostring(te.version)
                    .. (te.author and ("  by " .. te.author) or ""),
                w = lvgl.PCT(100), h = 16,
            }
            if te.description then
                box:Label { text = te.description, w = lvgl.PCT(100) }
            end
        else
            box:Label {
                text = "v" .. tostring(inst.version) .. "  (no longer in catalog)",
                w = lvgl.PCT(100), h = 16,
            }
        end
        if inst then
            box:Label {
                text = "Installed: v" .. tostring(inst.version) .. origin_text(inst) .. " on "
                    .. ((inst.loc == "sd") and "SD" or "Internal")
                    .. ((theme.current() == id) and "  (active)" or ""),
                w = lvgl.PCT(100),
            }
        end

        local function item(text, fn)
            local b = box:Button { w = lvgl.PCT(100), h = 26 }
            b:Label { text = text, align = lvgl.ALIGN.CENTER }
            b:onevent(lvgl.EVENT.RELEASED, function()
                close()
                fn()
            end)
        end

        -- Rebuild first, toast last (see install_done).
        local function finish(verb)
            return function(err)
                refresh_view()
                if err then
                    failed(name, err)
                else
                    toast(verb .. " " .. name)
                end
            end
        end

        local need = te and fw_required(te)
        local why = te and requires_unmet(te)
        -- The install is newer than this catalog's version.
        local older = te and inst and version_newer(inst.version, te.version)
        local actionable = te and (not inst or version_newer(te.version, inst.version) or older)
        if actionable and need then
            box:Label {
                text = "Needs a firmware update first\n(needs API " .. need
                    .. ", device has " .. FW_API .. ")",
                text_color = "#ff5555", w = lvgl.PCT(100),
            }
        elseif actionable and why then
            box:Label { text = "Not for this device: " .. why,
                        text_color = "#ff5555", w = lvgl.PCT(100) }
        elseif te and not inst then
            item("Install", function()
                pick_location(function(loc)
                    run_theme_install(te, loc, finish("Installed"))
                end)
            end)
        elseif te and inst and version_newer(te.version, inst.version) then
            item("Update to v" .. tostring(te.version), function()
                run_theme_install(te, nil, finish("Updated"))
            end)
        elseif older then
            local from = CATALOG_LABEL[CAT.current()]
            item("Install v" .. tostring(te.version) .. " from " .. from, function()
                confirm("Install v" .. tostring(te.version) .. " of " .. name
                        .. " from the " .. from .. " catalog?",
                        "It replaces v" .. tostring(inst.version) .. origin_text(inst) .. ".",
                        function() run_theme_install(te, nil, finish("Installed")) end)
            end)
        end
        if inst then
            item("Apply", function()
                theme.apply(id)
                refresh_view()
                toast("Applied " .. name)
            end)
            if id ~= "default" then
                item("Remove", function() do_remove_theme(name, inst) end)
            end
        end

        local cancel_btn = box:Button { w = lvgl.PCT(100), h = 26 }
        cancel_btn:Label { text = "Close", align = lvgl.ALIGN.CENTER }
        cancel_btn:onevent(lvgl.EVENT.RELEASED, close)
    end)
end

-- One row on the Themes page (same shape as an app row).
local function theme_row(content, te)
    local inst = theme_inst(te)
    local state
    if inst and not version_newer(te.version, inst.version) then
        state = "Installed"
    elseif fw_required(te) then
        state = "Needs FW"
    elseif requires_unmet(te) then
        state = "Other device"
    elseif inst then
        state = "Update"
    else
        state = "Install"
    end
    if inst and theme.current() == te.id then state = state .. " (active)" end

    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = te.name .. "  v" .. tostring(te.version) .. "  [Theme]",
        align = lvgl.ALIGN.TOP_LEFT,
    }
    local desc = te.description or ""
    if #desc > 30 then desc = desc:sub(1, 29) .. "~" end
    row:Label { text = desc, align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = state, align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function() theme_menu(te, inst) end)
end

-- One Updates-page row for a theme; tapping applies the update in place (its
-- detail menu offers the same thing).
local function theme_update_row(content, tu)
    local te = tu.entry
    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = te.name .. "  v" .. tostring(tu.inst.version)
            .. " > v" .. tostring(te.version) .. "  [Theme]",
        align = lvgl.ALIGN.TOP_LEFT,
    }
    row:Label { text = "UI theme", align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = "Update", align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function()
        run_theme_install(te, nil, function(err)
            if err then
                failed(te.name, err)
                return
            end
            refresh_view()
            toast("Updated theme " .. te.name)
        end)
    end)
end

local function do_remove(name, dir)
    -- Emptied category folders are cleaned up, but never the apps base itself.
    local p = apps.paths()
    local base = (fileman.split(dir) == "S") and ("S:" .. p.sd) or ("L:" .. p.internal)
    confirm('Remove "' .. name .. '"?', nil, function()
        dl.run_remove(root, name, dir, {
            parent_base = base,
            on_done = function(err)
                pcall(apps.refresh)
                scan_installed()
                refresh_view()
                if err then failed(name, err) else toast("Removed " .. name) end
            end,
        })
    end)
end

-- Detail modal for a catalog entry. `inst` is its installed record (or nil if
-- not installed). The entry-nil branches are a defensive fallback; every live
-- caller now passes a catalog entry.
local function app_menu(entry, inst)
    local name = entry and entry.name or inst.display
    modal({}, function(box, close)
        box:Label { text = name, w = lvgl.PCT(100), h = 18 }
        if entry then
            box:Label {
                text = type_badge(entry) .. "  v" .. tostring(entry.version)
                    .. (entry.author and ("  by " .. entry.author) or ""),
                w = lvgl.PCT(100), h = 16,
            }
            if entry.description then
                box:Label { text = entry.description, w = lvgl.PCT(100) }
            end
        else
            box:Label {
                text = "v" .. inst.version .. "  (no longer in catalog)",
                w = lvgl.PCT(100), h = 16,
            }
        end
        if inst then
            box:Label {
                text = "Installed: v" .. inst.version .. origin_text(inst) .. " on "
                    .. ((fileman.split(inst.dir) == "S") and "SD" or "Internal"),
                w = lvgl.PCT(100),
            }
        end

        local function item(text, fn)
            local b = box:Button { w = lvgl.PCT(100), h = 26 }
            b:Label { text = text, align = lvgl.ALIGN.CENTER }
            b:onevent(lvgl.EVENT.RELEASED, function()
                close()
                fn()
            end)
        end

        -- Install/Update action — replaced by an explanation when the entry
        -- needs firmware this device doesn't have, or by the protocol ASK
        -- when its LoRa protocol is missing: the message names what is
        -- missing and the one button downloads the protocol FIRST, then the
        -- app — two visible installs, nothing automatic.
        local need = entry and fw_required(entry)
        local why = entry and requires_unmet(entry)
        local need_proto = entry and proto_required(entry)
        local adds_build = entry and inst and update_offered(entry, inst)
            and not version_newer(entry.version, inst.version)
        -- The install is newer than this catalog's version. Not for a locked
        -- app (the App Library itself): an older one may lack the catalog
        -- switch this device would need to come back.
        local older = entry and inst and not inst.locked and not entry.locked
            and version_newer(inst.version, entry.version)
        local actionable = entry
            and (not inst or version_newer(entry.version, inst.version) or adds_build or older)
        if actionable and need then
            box:Label {
                text = "Needs a firmware update first\n(app needs API " .. need
                    .. ", device has " .. FW_API .. ")",
                text_color = "#ff5555", w = lvgl.PCT(100),
            }
        elseif actionable and why then
            box:Label { text = "Not for this device: " .. why,
                        text_color = "#ff5555", w = lvgl.PCT(100) }
        elseif actionable and need_proto then
            local pe = find_proto(need_proto)
            box:Label {
                text = "Needs the " .. proto_name(need_proto)
                    .. " LoRa protocol - not installed.",
                text_color = "#ff5555", w = lvgl.PCT(100),
            }
            if not pe then
                box:Label { text = "(not in this catalog)", w = lvgl.PCT(100) }
            elseif fw_required(pe) then
                box:Label {
                    text = "The protocol needs a firmware update\n(needs API "
                        .. fw_required(pe) .. ", device has " .. FW_API .. ")",
                    text_color = "#ff5555", w = lvgl.PCT(100),
                }
            else
                item("Download protocol, then " .. (inst and "update" or "install"), function()
                    -- The protocol asks for ITS location first (internal
                    -- recommended); the app then asks for its own.
                    pick_location(function(loc)
                        run_proto_install(pe, loc, function(err)
                            if err then
                                refresh_view()
                                failed(pe.name, err)
                                return
                            end
                            toast("Installed " .. pe.name .. " protocol")
                            do_install(entry, inst, function()
                                notice(activation_hint(pe))
                            end)
                        end)
                    end, { recommend = "internal",
                           note = "Where should the " .. pe.name .. " protocol go? Internal loads even without the SD card." })
                end)
            end
        elseif entry and not inst then
            item("Install", function() do_install(entry, nil) end)
        elseif entry and inst and version_newer(entry.version, inst.version) then
            item("Update to v" .. tostring(entry.version),
                 function() do_install(entry, inst) end)
        elseif adds_build then
            item("Update - adds this device's build",
                 function() do_install(entry, inst) end)
        elseif older then
            local from = CATALOG_LABEL[CAT.current()]
            item("Install v" .. tostring(entry.version) .. " from " .. from, function()
                confirm("Install v" .. tostring(entry.version) .. " of " .. name
                        .. " from the " .. from .. " catalog?",
                        "It replaces v" .. tostring(inst.version) .. origin_text(inst) .. ".",
                        function() do_install(entry, inst) end)
            end)
        end
        if inst then
            -- Id-bearing apps key the launcher registry by id; older ones by name.
            item("Open", function()
                open_app((inst and inst.id) or (entry and entry.id) or
                         (entry and entry.name) or inst.name)
            end)
            -- Locked apps (line 4 of .version) hide Remove — e.g. the App
            -- Library itself, so it can't be uninstalled from inside itself.
            if not inst.locked then
                item("Remove", function()
                    do_remove(entry and entry.name or inst.name, inst.dir)
                end)
            end
        end

        local cancel_btn = box:Button { w = lvgl.PCT(100), h = 26 }
        cancel_btn:Label { text = "Close", align = lvgl.ALIGN.CENTER }
        cancel_btn:onevent(lvgl.EVENT.RELEASED, close)
    end)
end

-- ── Views ────────────────────────────────────────────────────────────────────

local function show_loading(msg)
    swap_view(function(v)
        local col = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 8,
            flex = { flex_direction = "column", flex_wrap = "nowrap" },
        }
        nav.replace(col, { flags = nav.ROLLOVER })
        col:Label { text = "App Library", w = lvgl.PCT(100), h = 22 }
        col:Label { text = msg, w = lvgl.PCT(100), h = 40 }
        local quit_btn = col:Button { w = lvgl.PCT(100), h = 30 }
        quit_btn:Label { text = "Quit", align = lvgl.ALIGN.CENTER }
        quit_btn:onClicked(function() apps.go_home() end)
    end)
end

local function show_error(msg)
    swap_view(function(v)
        local col = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 8,
            flex = { flex_direction = "column", flex_wrap = "nowrap" },
        }
        nav.replace(col, { flags = nav.ROLLOVER })
        col:Label { text = "App Library", w = lvgl.PCT(100), h = 22 }
        col:Label { text = msg, w = lvgl.PCT(100) }
        local retry_btn = col:Button { w = lvgl.PCT(100), h = 30 }
        retry_btn:Label { text = "Retry", align = lvgl.ALIGN.CENTER }
        retry_btn:onClicked(function() start() end)
        local quit_btn = col:Button { w = lvgl.PCT(100), h = 30 }
        quit_btn:Label { text = "Quit", align = lvgl.ALIGN.CENTER }
        quit_btn:onClicked(function() apps.go_home() end)
    end)
end

-- Catalog grouped by category (uncategorized apps land under "Other").
-- Returns groups (name -> sorted entries this device can run), the sorted
-- category order, and others (name -> sorted {entry, why, kind} for the
-- entries whose requirements this device does not meet).
local function group_catalog()
    local groups, others, order = {}, {}, {}
    for _, e in ipairs(store.catalog.apps) do
        local cat = (type(e.category) == "string" and e.category ~= "")
            and e.category or "Other"
        if not groups[cat] then
            groups[cat] = {}
            others[cat] = {}
            order[#order + 1] = cat
        end
        local why = requires_unmet(e)
        if why then
            table.insert(others[cat], { entry = e, why = why, kind = "app" })
        else
            table.insert(groups[cat], e)
        end
    end
    table.sort(order)
    for _, cat in ipairs(order) do
        table.sort(groups[cat], function(a, b) return a.name < b.name end)
        table.sort(others[cat], function(a, b) return a.entry.name < b.entry.name end)
    end
    return groups, order, others
end

-- The row that ends a list when the category holds entries for other
-- devices; it opens the greyed list.
local function others_row(content, cat, n)
    if n == 0 then return end
    local b = content:Button { w = lvgl.PCT(100), h = 28 }
    b:Label { text = n .. " more for other devices", align = lvgl.ALIGN.LEFT_MID,
              text_color = "#808080" }
    nav.tap(b, function() show_others(cat) end)
end

-- One catalog row (name/version/badge + description + state), tapping opens
-- the detail menu. Shared by the category and updates pages.
local function catalog_row(content, e)
    local entry = e
    local inst = find_inst(e)
    local state
    if inst and not update_offered(e, inst) then
        state = "Installed"  -- up to date, or ahead of the catalog
    elseif fw_required(e) then
        state = "Needs FW"   -- installable/updatable, but firmware is too old
    elseif requires_unmet(e) then
        state = "Other device"
    elseif proto_required(e) then
        -- Its LoRa protocol is missing; the detail menu offers the download.
        state = "Needs " .. proto_name(proto_required(e))
    elseif inst then
        state = "Update"
    else
        state = "Install"
    end

    -- h=52 fits two label lines above/below the button's own padding
    -- (h=40 squeezed name and description into each other on hw).
    local row = content:Button { w = lvgl.PCT(100), h = 52 }
    row:Label {
        text = e.name .. "  v" .. tostring(e.version) .. "  " .. type_badge(e),
        align = lvgl.ALIGN.TOP_LEFT,
    }
    local desc = e.description or ""
    if #desc > 30 then desc = desc:sub(1, 29) .. "~" end
    row:Label { text = desc, align = lvgl.ALIGN.BOTTOM_LEFT }
    row:Label { text = state, align = lvgl.ALIGN.RIGHT_MID }
    nav.tap(row, function() app_menu(entry, inst) end)
end

-- The pinned Protocols page: every protocol package, rendered like an
-- app row (name, version, [Protocol] badge, description, state).
show_protocols = function()
    cur_cat, cur_updates, cur_others = PROTO_CAT, false, false
    swap_view(function(v)
        local content = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 4,
            flex = { flex_direction = "row", flex_wrap = "wrap" },
        }
        nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

        content:Label { text = PROTO_CAT, w = lvgl.PCT(100), h = 18 }

        local back_btn = content:Button { w = lvgl.PCT(100), h = 24 }
        back_btn:Label { text = "Back", align = lvgl.ALIGN.CENTER }
        back_btn:onClicked(function() show_browse() end)

        local list, n_other = {}, 0
        for _, pe in ipairs(catalog_protocols()) do
            if requires_unmet(pe) then n_other = n_other + 1 else list[#list + 1] = pe end
        end
        table.sort(list, function(a, b) return a.name < b.name end)
        for _, pe in ipairs(list) do
            proto_row(content, pe)
        end
        if #list == 0 and n_other == 0 then
            content:Label { text = "No protocols in this catalog", w = lvgl.PCT(100), h = 24 }
        end
        others_row(content, PROTO_CAT, n_other)
    end)
end

-- The pinned Themes page: every catalog theme rendered like an app row, then
-- store-installed themes that fell out of the catalog (still removable).
show_themes = function()
    cur_cat, cur_updates, cur_others = THEME_CAT, false, false
    swap_view(function(v)
        local content = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 4,
            flex = { flex_direction = "row", flex_wrap = "wrap" },
        }
        nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

        content:Label { text = THEME_CAT, w = lvgl.PCT(100), h = 18 }

        local back_btn = content:Button { w = lvgl.PCT(100), h = 24 }
        back_btn:Label { text = "Back", align = lvgl.ALIGN.CENTER }
        back_btn:onClicked(function() show_browse() end)

        local list, in_catalog, n_other = {}, {}, 0
        for _, te in ipairs(catalog_themes()) do
            if requires_unmet(te) then n_other = n_other + 1 else list[#list + 1] = te end
            in_catalog[te.id] = true
        end
        table.sort(list, function(a, b) return a.name < b.name end)
        for _, te in ipairs(list) do
            theme_row(content, te)
        end
        if #list == 0 and n_other == 0 then
            content:Label { text = "No themes in this catalog", w = lvgl.PCT(100), h = 24 }
        end
        others_row(content, THEME_CAT, n_other)

        local orphans = {}
        for id, inst in pairs(store.themes) do
            if not in_catalog[id] then orphans[#orphans + 1] = inst end
        end
        table.sort(orphans, function(a, b) return a.id < b.id end)
        if #orphans > 0 then
            content:Label { text = "Installed (not in catalog):", w = lvgl.PCT(100), h = 16 }
            for _, inst in ipairs(orphans) do
                local o = inst
                local row = content:Button { w = lvgl.PCT(100), h = 28 }
                row:Label { text = o.id .. "  v" .. tostring(o.version), align = lvgl.ALIGN.LEFT_MID }
                nav.tap(row, function() theme_menu(nil, o) end)
            end
        end
    end)
end

-- One category's app list (launcher-style sub-page with a Back button).
show_category = function(cat)
    if cat == PROTO_CAT then
        show_protocols()
        return
    end
    if cat == THEME_CAT then
        show_themes()
        return
    end
    cur_cat, cur_updates, cur_others = cat, false, false
    local groups, _, others = group_catalog()
    local entries = groups[cat]
    if not entries then   -- category vanished (e.g. after a Refresh)
        show_browse()
        return
    end
    local n_other = #(others[cat] or {})

    swap_view(function(v)
        local content = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 4,
            flex = { flex_direction = "row", flex_wrap = "wrap" },
        }
        nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

        content:Label { text = cat, w = lvgl.PCT(100), h = 18 }

        local back_btn = content:Button { w = lvgl.PCT(100), h = 24 }
        back_btn:Label { text = "Back", align = lvgl.ALIGN.CENTER }
        back_btn:onClicked(function() show_browse() end)

        for _, e in ipairs(entries) do
            catalog_row(content, e)
        end
        others_row(content, cat, n_other)
    end)
end

-- A category's entries for OTHER devices (requires not met here), greyed,
-- each with its reason. Tapping opens the detail menu, which shows the
-- reason instead of Install; Open and Remove still work for one that is
-- installed (moved in on a card).
show_others = function(cat)
    cur_cat, cur_updates, cur_others = cat, false, true
    local list = {}
    if cat == PROTO_CAT then
        for _, pe in ipairs(catalog_protocols()) do
            local why = requires_unmet(pe)
            if why then list[#list + 1] = { entry = pe, why = why, kind = "proto" } end
        end
    elseif cat == THEME_CAT then
        for _, te in ipairs(catalog_themes()) do
            local why = requires_unmet(te)
            if why then list[#list + 1] = { entry = te, why = why, kind = "theme" } end
        end
    else
        local _, _, others = group_catalog()
        for _, o in ipairs(others[cat] or {}) do list[#list + 1] = o end
    end
    table.sort(list, function(a, b) return a.entry.name < b.entry.name end)

    swap_view(function(v)
        local content = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 4,
            flex = { flex_direction = "row", flex_wrap = "wrap" },
        }
        nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

        content:Label { text = cat .. " - other devices", w = lvgl.PCT(100), h = 18 }

        local back_btn = content:Button { w = lvgl.PCT(100), h = 24 }
        back_btn:Label { text = "Back", align = lvgl.ALIGN.CENTER }
        back_btn:onClicked(function() show_category(cat) end)

        for _, o in ipairs(list) do
            local e, why, kind = o.entry, o.why, o.kind
            local badge = (kind == "proto") and "[Protocol]"
                       or (kind == "theme") and "[Theme]"
                       or type_badge(e)
            local row = content:Button { w = lvgl.PCT(100), h = 52 }
            row:Label {
                text = e.name .. "  v" .. tostring(e.version) .. "  " .. badge,
                align = lvgl.ALIGN.TOP_LEFT, text_color = "#808080",
            }
            row:Label { text = why, align = lvgl.ALIGN.BOTTOM_LEFT, text_color = "#808080" }
            nav.tap(row, function()
                if kind == "proto" then proto_menu(e)
                elseif kind == "theme" then theme_menu(e, theme_inst(e))
                else app_menu(e, find_inst(e)) end
            end)
        end
        if #list == 0 then
            content:Label { text = "Nothing here", w = lvgl.PCT(100), h = 24 }
        end
    end)
end

-- Update all, the Updates page's button under Back: every update the page
-- lists, run the way its own row runs it, one after another, each with its
-- own progress modal. Apps go first (the App Library itself last), then LoRa
-- protocol packages (a package that is both an update and a slot protocol repair runs
-- once), USB drivers and themes. An app whose LoRa protocol is not installed
-- is left out: its menu asks where the protocol goes first. A failure does
-- not stop the run; a cancel ends it. The launcher registry refreshes once
-- at the end (the rescan blocks the UI for seconds), then one notice gives
-- the count updated and names what failed and what was left out, and the
-- reboot prompt follows when a protocol package was updated.
local function update_all()
    local jobs, left_out, self_job = {}, {}, nil
    for _, u in ipairs(pending_updates()) do
        local e, inst = u.entry, u.inst
        if proto_required(e) then
            left_out[#left_out + 1] = e.name
        else
            local job = { name = e.name, run = function(done)
                local loc = (fileman.split(inst.dir) == "S") and "sd" or "internal"
                install_app_at(e, inst, loc, done)
            end }
            if e.id == "App_Library" then self_job = job else jobs[#jobs + 1] = job end
        end
    end
    if self_job then jobs[#jobs + 1] = self_job end
    local packages = {}
    local function add_package(pe)
        if packages[pe.id] then return end
        packages[pe.id] = true
        jobs[#jobs + 1] = { name = pe.name, proto = package_has_lora(pe), run = function(done)
            run_proto_install(pe, nil, done)
        end }
    end
    for _, su in ipairs(pending_proto_updates()) do add_package(su.entry) end
    for _, bi in ipairs(pending_slot_proto_issues()) do add_package(bi.entry) end
    local drivers_done = {}   -- the drivers updated: offer_driver_apps after the batch
    for _, du in ipairs(pending_driver_updates()) do
        local de, inst = du.entry, du.inst
        jobs[#jobs + 1] = { name = de.name or de.id, run = function(done)
            dl.run_install(root, {
                entry = de, kind = "drivers", loc = inst.loc,
                final_dir = inst.dir, old_dir = inst.dir,
                on_done = function(err)
                    if not err then drivers_done[#drivers_done + 1] = de end
                    done(err)
                end,
            })
        end }
    end
    for _, tu in ipairs(pending_theme_updates()) do
        local te = tu.entry
        jobs[#jobs + 1] = { name = te.name, run = function(done)
            run_theme_install(te, nil, done)
        end }
    end
    if #jobs == 0 then
        notice("Each update here needs its LoRa protocol first: open the app to download it.")
        return
    end

    local ask = (#jobs == 1) and "Install the update?"
        or ("Install all " .. #jobs .. " updates?")
    confirm(ask, nil, function()
        local i, n_ok, errs, proto_done = 0, 0, {}, false
        local function finish(n_cancelled)
            pcall(apps.refresh)   -- launcher registry picks up the changes
            scan_installed()
            refresh_view()
            local lines = {}
            for _, f in ipairs(errs) do lines[#lines + 1] = f end
            if n_cancelled > 0 then
                lines[#lines + 1] = "Cancelled: " .. n_cancelled .. " not updated"
            end
            if #left_out > 0 then
                lines[#lines + 1] = "Left out, protocol not installed: "
                    .. table.concat(left_out, ", ")
            end
            local head = (n_ok == #jobs) and ("Updates complete: " .. n_ok .. " updated")
                or ("Updated " .. n_ok .. " of " .. #jobs)
            notice((#lines == 0) and head or (head .. "\n\n" .. table.concat(lines, "\n")))
            if proto_done then proto_updated_prompt() end
            offer_driver_apps(drivers_done)
        end
        local function next_job()
            i = i + 1
            local job = jobs[i]
            if not job then
                finish(0)
                return
            end
            job.run(function(err)
                if err == "cancelled" then
                    finish(#jobs - i + 1)
                    return
                end
                if err then
                    print("[APPLIB] " .. job.name .. ": " .. tostring(err))
                    errs[#errs + 1] = job.name .. ": " .. tostring(err)
                else
                    n_ok = n_ok + 1
                    if job.proto then proto_done = true end
                end
                next_job()
            end)
        end
        next_job()
    end)
end

-- Updates page: every catalog app whose installed version is behind. Reached
-- from the root's "Updates (N)" button; that button only exists when N > 0.
show_updates = function()
    cur_cat, cur_updates, cur_others = nil, true, false
    local ups = pending_updates()
    local sups = pending_proto_updates()
    local bups = pending_slot_proto_issues()
    local dups = pending_driver_updates()
    local tups = pending_theme_updates()
    if #ups == 0 and #sups == 0 and #bups == 0 and #dups == 0 and #tups == 0 then
        show_browse()   -- last update just applied
        return
    end

    swap_view(function(v)
        local content = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 4,
            flex = { flex_direction = "row", flex_wrap = "wrap" },
        }
        nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

        content:Label { text = "Updates", w = lvgl.PCT(100), h = 18 }

        local back_btn = content:Button { w = lvgl.PCT(100), h = 24 }
        back_btn:Label { text = "Back", align = lvgl.ALIGN.CENTER }
        back_btn:onClicked(function() show_browse() end)

        local all_btn = content:Button { w = lvgl.PCT(100), h = 24 }
        all_btn:Label { text = "Update all", align = lvgl.ALIGN.CENTER }
        all_btn:onClicked(function() update_all() end)

        for _, u in ipairs(ups) do
            catalog_row(content, u.entry)
        end
        for _, su in ipairs(sups) do
            proto_update_row(content, su)
        end
        for _, bi in ipairs(bups) do
            slot_proto_issue_row(content, bi)
        end
        for _, du in ipairs(dups) do
            driver_update_row(content, du)
        end
        for _, tu in ipairs(tups) do
            theme_update_row(content, tu)
        end
    end)
end

-- Category root: an "Updates (N)" button when updates are pending, the pinned
-- Protocols and Themes buttons (whenever the catalog carries those),
-- then one button per app category.
show_browse = function()
    cur_cat, cur_updates, cur_others = nil, false, false
    local _, order = group_catalog()
    local ups = pending_updates()
    local n_ups = #ups + #pending_proto_updates() + #pending_slot_proto_issues()
                  + #pending_driver_updates() + #pending_theme_updates()

    swap_view(function(v)
        local content = v:Object {
            w = W, h = H, x = 0, y = 0,
            bg_opa = 0, border_width = 0, pad_all = 4,
            flex = { flex_direction = "row", flex_wrap = "wrap" },
        }
        nav.replace(content, { flags = nav.ROLLOVER + nav.SCROLL_FIRST })

        local cat = CAT.current()
        content:Label {
            text = "App Library" .. ((cat ~= "stable") and (" - " .. CATALOG_LABEL[cat]) or "")
                .. (store.offline and "  (offline)" or ""),
            w = lvgl.PCT(100), h = 18,
        }

        local function tool(text, width, fn)
            local b = content:Button { w = width, h = 24 }
            b:Label { text = text, align = lvgl.ALIGN.CENTER }
            b:onClicked(fn)
        end
        tool("Refresh", 70, function() start() end)
        tool(CATALOG_LABEL[cat], 64, switch_catalog)
        tool("Info", 50, show_info)
        tool("Quit", 50, function() apps.go_home() end)

        if n_ups > 0 then
            local b = content:Button { w = lvgl.PCT(100), h = 32 }
            b:Label { text = "Updates  (" .. n_ups .. ")", align = lvgl.ALIGN.LEFT_MID }
            nav.tap(b, function() show_updates() end)
        end

        if #catalog_protocols() > 0 then
            local b = content:Button { w = lvgl.PCT(100), h = 32 }
            b:Label { text = PROTO_CAT, align = lvgl.ALIGN.LEFT_MID }
            nav.tap(b, function() show_protocols() end)
        end

        if #catalog_themes() > 0 then
            local b = content:Button { w = lvgl.PCT(100), h = 32 }
            b:Label { text = THEME_CAT, align = lvgl.ALIGN.LEFT_MID }
            nav.tap(b, function() show_themes() end)
        end

        for _, cat in ipairs(order) do
            local c = cat
            local b = content:Button { w = lvgl.PCT(100), h = 32 }
            b:Label { text = cat, align = lvgl.ALIGN.LEFT_MID }
            nav.tap(b, function() show_category(c) end)
        end

        if #store.catalog.apps == 0 then
            content:Label { text = "Catalog is empty", w = lvgl.PCT(100), h = 24 }
        end
    end)
end

-- Rebuild whatever page the user is on (after install/update/remove).
refresh_view = function()
    if cur_updates then
        show_updates()
    elseif cur_cat and cur_others then
        show_others(cur_cat)
    elseif cur_cat then
        show_category(cur_cat)
    else
        show_browse()
    end
end

-- ── Startup flow ─────────────────────────────────────────────────────────────
-- run_steps: one unit of work per LVGL tick. `steps` is an array of
-- functions; a step returns true when finished (advance), false to run again
-- next tick, or STEP_STOP to end the run. Returning to loop() between steps
-- is the only yield Lua has here: the keyboard indev read blocks in the I2C
-- driver every refresh period, which is when the idle task runs and feeds
-- the task watchdog. start() bumps start_gen, so a run left over from before
-- a Refresh or Retry deletes itself on its next tick. A step that raises
-- ends the run (the error still surfaces through luavgl's handler).
local STEP_STOP = {}
local start_gen = 0

local function run_steps(steps)
    local gen, i = start_gen, 1
    apps.add_timer { period = 5, cb = function(t)
        if gen ~= start_gen then t:delete() return end
        local step = steps[i]
        if not step then t:delete() return end
        local ok, r = pcall(step)
        if not ok then
            t:delete()
            error(r, 0)
        end
        if r == STEP_STOP then t:delete() return end
        if r then i = i + 1 end
    end }
end

-- The cached copy of the catalog in use (offline browsing), parsed; nil
-- when there is none.
local function load_cached()
    local data = fileman.read(CAT.cache())
    if not data then return nil end
    return dl.parse_catalog(data)
end

-- Cache the raw catalog text on the card for offline browsing (the catalog's
-- own file, CAT.cache(), which load_cached reads), as one run_steps step:
-- mkdir, then per 2 KB chunk one open/append/close, then the old file is
-- removed and the .part renamed into place. get_body() is read on the first
-- tick (nil or empty = nothing to cache). Skipped without a card; silent on
-- failure (a stale .part is removed by the next run's clear phase).
local CACHE_CHUNK = 2048

local function cache_write_step(get_body)
    local cache = CAT.cache()
    local part  = cache .. ".part"
    local body, phase, pos = nil, "mkdir", 1
    return function()
        if phase == "mkdir" then
            body = get_body()
            if not body or body == "" then return true end
            if not fileman.mkdir(dl.STAGING.sd) then return true end
            phase = "clear"
        elseif phase == "clear" then
            fileman.remove(part)
            phase = "chunk"
        elseif phase == "chunk" then
            if pos > #body then
                phase = "replace"
                return false
            end
            local f = io.open(part, "a")
            if not f then return true end
            local chunk = body:sub(pos, pos + CACHE_CHUNK - 1)
            local n = f:write(chunk)
            f:close()
            if n ~= #chunk then
                fileman.remove(part)
                return true
            end
            pos = pos + #chunk
        elseif phase == "replace" then
            fileman.remove(cache)
            phase = "rename"
        else
            fileman.rename(part, cache)
            return true
        end
        return false
    end
end

-- Bring the catalog up and show it. Online: fetch + parse, falling back to
-- the card's cached copy; offline: the cached copy only. Then the spread
-- installed scan, the browse page and, when a fresh catalog came in, the
-- cache write.
local function load_and_show(online)
    local body, err = nil, nil
    local steps = {}

    if online then
        show_loading("Fetching catalog...")
        steps[#steps + 1] = function()
            local res = _wifi_fetch(dl.base_url() .. "/catalog.toml")
            if not (res and res.success) then
                err = (res and res.error) or "Fetch failed"
            elseif res.status ~= 200 then
                err = "HTTP " .. tostring(res.status)
            else
                body = res.body or ""
            end
            return true
        end
    end

    steps[#steps + 1] = function()
        if body then
            local cat, perr = dl.parse_catalog(body)
            if cat then
                store.catalog, store.offline = cat, false
                return true
            end
            body, err = nil, perr
        end
        local cached = load_cached()
        if cached then
            store.catalog, store.offline = cached, true
            return true
        end
        if online then
            show_error("Cannot fetch catalog:\n" .. tostring(err)
                .. "\n\nCheck WiFi in Settings > Wifi.")
        else
            show_error("WiFi not connected.\n\n"
                .. "Connect in Settings > Wifi, then Retry.")
        end
        return STEP_STOP
    end

    steps[#steps + 1] = scan_step()
    steps[#steps + 1] = theme_scan_step()

    steps[#steps + 1] = function()
        show_browse()
        if store.offline then
            toast(online and "Offline — showing cached catalog"
                          or "No WiFi — showing cached catalog")
        end
        return true
    end

    steps[#steps + 1] = cache_write_step(function() return body end)

    -- One tick so the loading label renders before the synchronous fetch.
    local gen = start_gen
    apps.add_timer { period = 50, cb = function(t)
        t:delete()
        if gen == start_gen then run_steps(steps) end
    end }
end

start = function()
    start_gen = start_gen + 1
    local gen = start_gen
    show_loading("Connecting to WiFi...")
    dl.wifi_wait(WIFI_WAIT_MS, function(connected)
        if gen ~= start_gen then return end
        load_and_show(connected)
    end)
end

-- ── Start ────────────────────────────────────────────────────────────────────

dl.cleanup_staging()
-- The catalog source (the choice, S:/meshpunk/appstore.toml) is re-read at
-- every launch.
CAT.reload()
start()

return root
