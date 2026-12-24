# MeshPunk - LVGL with Lua for LoRa handhelds

> [!WARNING]
> **This is the MeshPunk development repository.** The code and the releases here are work in progress: dev builds may be broken, unfinished, or refuse to boot. The stable firmware lives at [github.com/PhilMo6/meshpunk](https://github.com/PhilMo6/meshpunk) — install from there unless you deliberately want development builds.

## Development repo notes

- Development releases are tagged `vX.Y.Z-devN` and published here as normal releases, never as GitHub "pre-releases" — devices find the newest build through `/releases/latest`, which skips pre-releases.
- On the device, Settings > Firmware > **Channel: dev** points the updater at this repo; the Channel setting ships in releases after v0.4.3. Checking the stable channel afterwards offers the newest stable release as "Switch to", which is the way back even though it is a downgrade.
- This repo's git history and the stable repo's history are independent: finished work moves to stable as a file sync, not a merge. Report issues against stable releases on the stable repo.
- This README.md is specific to the dev repo and must be excluded from any dev-to-stable sync so it never overwrites the stable README.

Join the MeshPunk Discord: https://discord.gg/cmJKV5gEdP

MeshPunk website and web flasher: https://philmo6.github.io/meshpunk/

## Supported devices

| Device | PlatformIO env | Inputs |
| --- | --- | --- |
| LilyGo T-Deck | `meshpunk_tdeck` | Keyboard, trackball, touchscreen |
| Heltec V4 + Expansion Kit V2 | `meshpunk_heltec` | Touchscreen only |
| Seeed Wio Tracker L2 | `meshpunk_wio_l2` | Touchscreen, WAKE button |
| LilyGo T-Display P4 | `meshpunk_p4` | Touchscreen, BOOT button, optional keyboard |

Device-specific code lives behind a per-subsystem backend (`src/input`,
`src/display`, `src/audio`, `src/power`, `src/gps`), so the rest of the
firmware is board-neutral and gates on **capabilities** rather than on which
board it is. Releases are built per device — flash the build that matches
your hardware.

## Features

- Combines the power of LVGL with the simplicity of Lua scripting
- Uses PlatformIO for easy building
- Sound support (speaker, or buzzer melodies on boards without an audio amp)
- Touch, trackball and keyboard nav controls — whichever the board has
- On-screen keyboard and on-screen game pads for keyboardless boards, with a
  per-game layout editor
- SD card support
- BLE support for phone apps
- WiFi support
- GPS automatically gets time
- Loads Lua scripts from the filesystem automatically as apps
- Full MeshCore support
- Room server and repeater support: log in, sync messages, and run admin commands right from the Messenger app
- Swappable radio protocols — the LoRa protocol is an installable package. MeshCore comes preinstalled; MTLite, a Meshtastic-compatible protocol (channels with PSKs, direct messages, channel URL/QR sharing), installs from the App Library. See [Radio protocols](#radio-protocols).
- Full emoji support! Type emoji with the alt key layer (customize per-key in Settings > Emoji), plus a downloadable extended emoji set that lives on SD
- Map app with offline tile caching, message path animations, message path replay, and meshprint sender triangulation!
- Web browser! Installs from the App Library's Network category. Real pages over HTTP and verified HTTPS, rendered as clean readable text while they download — forms, section links, images, bookmarks, history and find-in-page, with small-web search engines built in. No JavaScript.
- Web Remote (Tools, from the App Library): the device's screen in any web browser on the same network, games included, with the browser's keyboard, mouse, touch and wheel as the device's own input. A PIN guards it; it is plain HTTP, so use it on a network you trust.
- Lua games! Comes with Flappy Bird, Snake, and Scorched Earth (all games are in progress of development)
- LoRaGotchi DX (Games, from the App Library): a virtual pet fed by the messages, delivery receipts and adverts that reach your device. Pets can visit each other's tanks over the mesh. It needs MeshCore. Ported with permission from LoRaGotchi DX by Robert Rayner (M0YNW) and others, see [Credits](#credits).
- Chess (Games, from the App Library): play a contact over the mesh, the computer at six levels, or a second player on the same device. TinyPawn, a small neural network, is one more opponent, see [Credits](#credits). Games over the mesh need MeshCore; each move is one short message, so a game can go on for days.
- Elf file loader
- Doom! Now with music and sound effects! you must provide your own .wad files. PWADs require a valid IWAD. Place doom wads onto SD card.
- Pico8 emulator, same as doom you must provide your own .p8 or .png pico8 carts. (thanks to https://github.com/mintylinux)
- GameBoy emulator! you must provide your own .gb/.gbc roms. Link two T-Decks with a USB cable to play 2-player games — one deck runs USB host mode, the other plugs in as the device.
- NES emulator! you must provide your own .nes roms.
- SNES emulator! you must provide your own .smc/.sfc/.fig roms. Special-chip carts work too — SuperFX (Yoshi's Island) and Cx4 (Mega Man X2) — though the heaviest SuperFX games are slow.
- Neo Geo Pocket / Color emulator! you must provide your own .ngp/.ngc roms.
- Sega 8-bit emulator! Game Gear, Master System and SG-1000 in one app — you must provide your own .gg/.sms/.sg roms. The file extension picks the system, and the launcher tells you which one a rom will run as before you start it.
- DOS emulator! A full 386 PC with VGA, Adlib, Sound Blaster and a PS/2 mouse, running real DOS from .img disk images — or point it at a folder of games on your SD card and it becomes a writable C: drive. No disks yet? The app's **Download DOS** button fetches ready-made FreeDOS boot disks straight to the device over WiFi. The trackball works as a mouse (with a DOS mouse driver loaded) or as arrow keys.
- MP3 music player with a tag-based library, playlists, and auto-organizing by artist/album
- Background apps — music keeps playing while you use the rest of the device
- USB host support (Tools > USB Host): plug devices in — a USB-C audio adapter (routes all device audio), a gamepad (map it to controls for any game via the Games > Gamepad app), a mouse (moves an on-screen arrow, clicks and scrolls), a keyboard, a thumb drive (browsable as the `U:` drive), a webcam (photos with the Camera app, QR codes with the QR Scanner app) or a microphone (for Recorder, Voice to Text and Sentry) — several at once through a USB hub. Gamepad, mouse, link-cable, webcam and microphone drivers are downloads from the App Library: an app that needs one brings it, and Tools > USB Host offers the driver of an accessory that has none. **Whether the device powers the accessory depends on the board — see [USB accessories](#usb-accessories).**
- Themes! make Meshpunk look the way you want. 15 themes are included!
- File manager (Tools > Files) for both internal flash and SD
- App Library — browse and install apps and themes straight from GitHub over WiFi, and update the ones you already have, no reflash needed
- On-device firmware updates (Settings > Firmware) — install new releases over WiFi or from the SD card, no computer needed; see [Updating on the device](#updating-on-the-device)
- Flasher app (Tools > Flasher) — flash ESP32 firmware onto another device over a USB cable, from the device itself: MeshPunk, MeshCore, Meshtastic or any image, with partition backup and restore
- Display orientation (Settings > Device) — landscape or portrait, a quarter turn at a time; the apps follow
- Battery limits (Settings > Power) — a warning at 15% and a safe power off at 5%, both adjustable. A 60 second countdown comes first, a running game is closed so it saves, and plugging in cancels it


## Installation 

1. Open the MeshPunk web flasher in Chrome or another compatible Chromium browser on a computer: https://philmo6.github.io/meshpunk/flash/
2. Connect the device with a USB cable and pick your device, the build (Dev for this repo's builds, or Stable) and the install type. **Releases are built per device** — a build for the wrong board will not run correctly. Fresh install is for a first-time install: it erases the device and replaces its filesystem with the MeshPunk one! Update replaces the firmware and keeps your settings and messages.
- For updates you no longer need a computer: Settings > Firmware on the device checks GitHub over WiFi and installs the new release, or installs a -firmware.bin copied to the SD card (see "Updating on the device" below).
- The meshcore.io flasher works too on the T-Deck, Heltec V4 and Wio Tracker L2: download the release file for your device from the release page (the filenames carry the board name, `meshpunk-tdeck-<version>-…` / `meshpunk-heltec_v4-<version>-…` / `meshpunk-wio_l2-<version>-…`), go to https://meshcore.io/flasher, scroll to the bottom and click on Custom Firmware. The -merged.bin is for a first-time install and erases your filesystem to replace it with the MeshPunk one; the -firmware.bin updates the firmware AND refreshes MeshPunk's bundled files automatically on the next boot (your settings and messages are kept).
3. Click the flash button, choose the device's port and wait for the flasher to finish.
4. The MeshPunk logo shows while the device starts up; the first start after an install also unpacks the bundled files, which takes about a minute, then restarts once before the home screen appears.
5. It is highly suggested to use a SD card to persist your mesh and firmware settings.
6. Go to the radio settings and set them to your local default.
7. Set your extra settings, RX boost, Contact Overwrite, and Message Repeat
8. Get meshing!
9. Install apps!

Optional if installed. Download and place doom wad files onto the sd card in either /doom or /lua/apps/Games/Doom. You can get doom wads from https://freedoom.github.io/download.html. You can also use the original wad files. PWADS require a valid IWAD to run. remember that loading large wads can take a while.
Pico8 carts go onto the sd card in either /p8carts or /lua/apps/Games/PICO-8 folder.
Gameboy roms go onto the sd card in either /gb or /lua/apps/Games/GameBoy folder.
NES roms (.nes) go onto the sd card in either /nes or /lua/apps/Games/Nes folder.
SNES roms (.smc, .sfc, .fig) go onto the sd card in either /snes or /lua/apps/Games/Snes folder.
Neo Geo Pocket roms (.ngp, .ngc) go onto the sd card in either /ngpc or /lua/apps/Games/NeoGeoPocket folder.
Sega 8-bit roms (.gg, .sms, .sg) go onto the sd card in either /sega8 or /lua/apps/Games/Sega8 folder.
DOS disk images and game folders go onto the sd card in /dos.

If you have no disks the **Dos** app shows a **Download DOS** button — pick a disk, pick internal or SD storage, and it downloads over WiFi. The same list lives in Settings once you have one. Four disks are offered, all FreeDOS 1.4 with an XMS driver, CTMOUSE and EDIT already set up:

| Disk | Use |
| --- | --- |
| `freedos-a.img` | Boot floppy for the A: drive — start here |
| `freedos-c.img` | Bootable hard disk for C:, leaving A: free for game disks |
| `freedos-a-nb.img` / `freedos-c-nb.img` | Same two without `SET BLASTER`, for games that misbehave when they find a sound card |

Put a boot disk in A: (or C:), then either add game .img disks in A: or point C: at a folder of games — a folder becomes a real writable C: drive, so DOS installers work and save games persist. The **Boot** button shows every setting the emulator will start with, including whether the trackball is a mouse or arrow keys.

If a game misbehaves: **Audio rate** (the `?` next to it explains) trades pitch for emulation speed and cures crackle — 0.5 is the usual answer; **SB digital** can fake a card fault so a game turns its own digitised audio off; **Timer cap** keeps games alive that pace sound with the system timer. Keyboard: SYM+key for numbers/symbols, ALT+number for F1-F10, ALT+Backspace held to quit, Shift+Backspace for Esc, and ALT+Enter toggles your key bindings (WASD are arrows by default) so you can still type at the DOS prompt.

MP3s go onto the sd card in /Music. The Music app can auto-sort tagged files into /Music/Artist/Album for you, and playlists live in /Music/Playlists.

## Updating on the device

Settings > Firmware updates MeshPunk without a computer:

- **Check for update** looks up the latest release on GitHub over WiFi and downloads this device's `-firmware.bin` to the SD card (to internal flash when no card is present).
- **Scan SD card for a release file** finds a `meshpunk-<board>-<version>-firmware.bin` you copied to the card (root, `/meshpunk` or `/meshpunk/ota`), for example through USB drive mode.
- Every file is verified (image header and built-in SHA-256) before **Restart to install** hands it to the updater partition, which writes it and restarts; the first boot unpacks the new bundled files and restarts once more. Settings, messages and contacts are kept.
- A device flashed before the updater existed shows "layout predates on-device updates": flash the `-merged.bin` once by USB, then updates work from the page.
- Recovery: if the main firmware ever fails to start, copy a release `-firmware.bin` for the device into `/meshpunk/ota/` on the SD card and restart; the updater installs it.
- The updater has its own screen: it shows the job, verifies the file again, draws a progress bar while writing, and restarts when done. Do not power off while it writes; if that happens anyway, it simply runs the same job again on the next start.
- Only releases from the one that introduced the updater onward can be installed this way. Each image carries a board tag, and the page refuses files built for the other board or from before the tag existed. Older releases still flash by USB.
- Devices installed through the Launcher update through the Launcher instead; the page says so and offers nothing there.
- Channel: the Firmware page checks the stable releases by default. Switching its Channel to dev checks the development repo's `-devN` builds instead, which are unreleased and expected to be rough. Switching back to stable offers the newest stable release as "Switch to" — the way back from a dev build.

## Using with the Launcher (optional, T-Deck and Wio Tracker L2)

MeshPunk can also be installed through [bmorcelli's Launcher](https://github.com/bmorcelli/Launcher) — a multi-firmware boot menu that lets you keep several firmwares on one device and choose which to boot. If you run the Launcher, install the **`-launcher.bin`** release, not the other files.

1. Download your device's Launcher image from the releases page: `meshpunk-tdeck-<version>-launcher.bin` (T-Deck) or `meshpunk-wio_l2-<version>-launcher.bin` (Wio Tracker L2).
2. Install it through the Launcher: from a FAT32 SD card, through the WebUI, or as a direct download URL / OTA.
3. On the first boot MeshPunk sets up its filesystem, unpacks its bundled files (about a minute) and restarts once. After that it boots normally.

Notes:

- The MeshPunk app carries its own files and populates its filesystem by itself, so no extra steps are needed in the Launcher. Launcher 2.7.x may ask whether to copy SPIFFS during the install — either answer works.
- Use `-launcher.bin` only. `-firmware.bin` (the bare app) installs but does not boot: it declares no partition layout, so the Launcher creates no data partition and MeshPunk has nowhere to unpack its files. `-merged.bin` is a full-flash image for the web flasher, not for the Launcher.
- T-Deck: works with Launcher 2.7.2 and newer. Wio Tracker L2: needs a Launcher release that includes L2 support.
- Updates come through the Launcher too (on the T-Deck, its LauncherHub entry tracks MeshPunk releases). The on-device Firmware page detects a Launcher install and offers nothing there.
- This path is only for devices running the Launcher. For a normal install, use the flasher steps above.

## Radio protocols

The LoRa protocol is not baked into the firmware — it runs as an installable protocol package:

- **MeshCore** comes preinstalled and is the default; everything works out of the box.
- **MTLite**, a Meshtastic-compatible protocol, installs from the App Library's Protocols category over WiFi — installing it offers its Messenger, Radio, Notifications and Identity apps, which land in an MTLite launcher category. It speaks to standard Meshtastic networks: channels with PSKs, encrypted direct messages, node discovery, positions on the Map. Share or join a whole network the official way with a channel URL — the device generates the QR code for a phone to scan, or imports a pasted link.
- Pick the protocol in **Settings > Lora**. It switches at once, without a restart: open apps close and music stops, as when a game starts, and the page then says how the switch went. Your choice also runs at every start. Each protocol keeps its own messages and settings — nothing mixes.
- "None" is a real choice: the device boots with the LoRa radio parked and everything else works.
- If the selected protocol is not installed, the device boots with the radio off and says so with a notification — nothing is substituted silently.

Bluetooth is its own slot (**Settings > Ble**), one protocol at a time: the MeshCore phone-app link is a BLE protocol that requires the MeshCore LoRa protocol running (there is no Meshtastic BLE protocol yet, so phone apps only pair while MeshCore is active), and **Bluetooth Input** (a download, in the App Library's Protocols) connects Bluetooth LE keyboards, mice and gamepads: pair them in Tools > Bluetooth Devices, map a gamepad in the Gamepad app. Settings > Ble lists every paired device, phones included, and removes one when the store is full.

Protocols update through the App Library like apps do; a protocol update takes effect at the next reboot. Nothing about protocols installs in the background: picking a protocol app whose protocol is missing asks first, and installing a protocol asks before downloading its apps.

## Map App

The Map app displays OpenStreetMap tiles with mesh contact positions overlaid. Tiles are downloaded over WiFi, converted to RGB565 `.bin` format, and cached on SD card for offline use. Alternatively, the map can use a folder of 256x256 `z/x/y` PNG tiles already on the SD card (map settings > Pick tile source).

- Map app touch controls

Drag to pan; the on-screen buttons cover zoom and the map menu. Long-press a contact marker for its details.

- Map app Keyboard Shortcuts (boards with a keyboard, or a USB one)

| Key | Action |
|-----|--------|
| `h` | Center on home (own GPS position) |
| `q` | Quit (close popup first if open) |
| `o` / `+` | Zoom in |
| `i` / `-` | Zoom out |
| `Space` | Stop scrolling |
| `Enter` | Select contact at center / stop scrolling |
| `c` | Cycle archived-contact page (when archived contacts are shown) |
| Trackball | Pan the map |

- Pre-cache Downloads

Under map settings > Pick tile source you can bulk-download tiles for offline use. Choose an area size and zoom range, then download. Tiles are written atomically to SD so interrupted downloads won't leave corrupt files.

- Your Own Tiles

If you already have a folder of OpenStreetMap-style `z/x/y` PNG tiles (256x256) on the SD card, pick it under map settings > Pick tile source and the map uses those instead of downloading. "Use downloaded tiles" there switches back.

- Contact Selection

Long-press on a contact marker (touchscreen) or center the trackball on one and press Enter to view contact details including name, type, distance, hop count, and last seen time.

- Meshprint

With enough mesh data you can run a meshprint on the sender of a message to try to capture the first and second hop repeaters which will then be used to triangulate the senders general location.
The more data you have the better your results will be!

## Web Browser

The Web app installs from the App Library's Network category over WiFi; it needs firmware API level 14 or newer. It fetches real pages over HTTP and HTTPS and renders them as text you can read on a 320x240 screen — headings, paragraphs, lists, quotes, code blocks, links and form fields. Pages appear while they are still downloading rather than after, and HTTPS is verified against the firmware's certificate bundle (the status line shows `tls` on a secure page). There is no JavaScript and no CSS layout, so sites that need either will not work here; articles, wikis, docs and the small web do.

- The address bar

The bar lives on its own layer to keep the screen for the page: press `m`, or tap the thin status strip at the top, and the same tap (or its `v` button) puts it away. It also closes itself whenever a page loads. The field spans the full width, with buttons under it — `<` `>` back/forward, `Go`, `H` home, `v` hide on the first row, `Book`, `Menu` and `x` (close the app) on the second. Everything works without a keyboard.

Type a URL, or type anything else to search. The home view shows which search engine is in use and lets you change it: DuckDuckGo (its no-JavaScript HTML endpoint), Marginalia, Wiby or FrogFind.

- The Menu button

| Item | What it does |
|------|--------------|
| Find in page | Searches the loaded page; the matching block scrolls into view and flashes |
| History | The pages you have visited, newest first — tap one to reopen it |
| Bookmarks | Everything you kept with `Book` |
| Reader mode | Re-fetches the page through FrogFind's reader, which strips it to the article text |
| Clear cookies | Empties the session cookie jar without closing the app |
| Clear history | Empties the visited list |

Reader mode is the one action that leaves the device's own network path: FrogFind's server fetches the page for you over plain HTTP, so it is neither private nor able to handle every site (Wikipedia refuses it).

- Reading a page

Links are underlined, and the focused one is brighter. Tap a link to open it; if a block holds several links, a chooser lists them. Links to a section of the same page jump straight there. Tap an `[image]` placeholder to fetch that image and view it full screen — PNG, JPEG and GIF (first frame) — then tap to close, or drag to pan when zoomed. Form fields are real inputs: tap one to type, then press the form's own button to submit.

Bookmarks, history and your engine choice live in `L:/browser/` and survive restarts. Pages over 512 KB are truncated with a note at the end.

- Web app Keyboard Shortcuts (boards with a keyboard, or a USB one)

| Key | Action |
|-----|--------|
| `m` | Show the address bar |
| Arrows | Scroll the page |
| `n` / `Space` | Focus the next link |
| `p` | Focus the previous link |
| `Enter` | Open the focused link |
| `q` / `Backspace` | Back |
| `b` | Bookmark this page (again to remove) |
| `h` | Home view |
| `f` / `/` | Find in page |
| `r` | Reader mode |
| `Home` / `End` | Jump to the top or bottom of the page |

## App Library

The App Library (top-level app) installs apps and themes onto your device over WiFi, and updates ones already installed — no firmware reflash required. It reads one of two catalogs:

- **Stable** — the published apps: **[github.com/PhilMo6/meshpunk-apps](https://github.com/PhilMo6/meshpunk-apps)**
- **Dev** — apps in development, and versions that need a dev firmware: **[github.com/PhilMo6/meshpunk-apps-dev](https://github.com/PhilMo6/meshpunk-apps-dev)**

A dev firmware (this repo's builds) reads Dev by default, a release reads Stable; the button beside Refresh switches, and the title reads "App Library - Dev" while Dev is in use. An app installed from the other catalog in a newer version shows as installed, and its page offers this catalog's version ("Install v1.2.0 from Stable").

Apps are grouped by category; when an installed app or theme is behind the catalog an **Updates** list appears at the top. Themes have their own pinned category next to Protocols, with Apply right in the detail menu (Settings > Theme stays the quick picker for switching). Every app and theme that ships with the firmware is tracked here too, so even preinstalled ones can be updated OTA. Contributions (your own apps and themes) are welcome via pull request — see that repo's README.

System apps (App Library, Files, Map, Messenger, and the Settings pages) are non-removable, but can still be updated.

Entries built for other hardware — another chip, or a feature this device lacks (a microphone, say) — are kept out of the lists; each category ends with an **N more for other devices** row that shows them greyed, with the reason. Emulators ship one build per CPU (ESP32-S3 and the T-Display P4's RISC-V) and the device downloads only its own; a game folder moved in on a card from another device shows an Update that adds this device's build.

## Project Structure

- `/src` - Main C++ code, shared by both firmware projects
  - `main.cpp` - Main application code
- `/s3`, `/p4` - The ESP-IDF 5 firmware projects (ESP32-S3 boards, T-Display P4)
- `/data` - Data files that get uploaded to the device filesystem
  - `/lua` - Lua scripts
    - `/apps` - Lua apps
    
## Requirements for Development

- PlatformIO
- A supported device (T-Deck, Heltec V4 + Expansion Kit, Wio Tracker L2, or T-Display P4)
- Git (for submodules)

## Building and Development

0. `softwareupdate --install-rosetta` (macOS on Apple Silicon only — the xtensa toolchain needs Rosetta)
1. Clone this repository
2. Initialize the submodules:
   ```
   git submodule update --init --recursive
   ```
3. The firmware is two ESP-IDF 5 projects: `s3/` (T-Deck, Heltec V4, Wio
   Tracker L2) and `p4/` (T-Display P4), each with its updater project
   (`s3/updater/`, `p4/updater/`). Open the one for your board in
   PlatformIO. Run the builds from PowerShell or cmd, not Git Bash (the
   platform's ESP-IDF tools refuse MSYSTEM shells).
4. Edit Lua scripts in the `/data/lua` directory
5. Build and upload to your device:
   ```
   pio run -d s3 -e meshpunk_tdeck --target upload   # T-Deck
   pio run -d s3 -e meshpunk_heltec --target upload  # Heltec V4
   pio run -d s3 -e meshpunk_wio_l2 --target upload  # Wio Tracker L2
   pio run -d p4 -e meshpunk_p4 --target upload      # T-Display P4
   ```
   This will upload only the firmware, not the filesystem data.
   Once per device, also upload the updater firmware that lives in its own
   partition and performs on-device updates (the Firmware settings page
   refuses to run until it is there):
   ```
   pio run -d s3/updater -e meshpunk_updater --target upload         # T-Deck
   pio run -d s3/updater -e meshpunk_heltec_updater --target upload  # Heltec V4
   pio run -d s3/updater -e meshpunk_wio_l2_updater --target upload  # Wio Tracker L2
   pio run -d p4/updater -e meshpunk_p4_updater --target upload      # T-Display P4
   ```
6. To upload the filesystem data (when changing lua scripts), the board's
   env with `--target uploadfs`, e.g. `pio run -d s3 -e meshpunk_tdeck --target uploadfs`.
7. To build release artifacts (written to `releases/`): the release envs embed
   the `data/` tree into the app so the published binaries are self-contained
   ```
   pio run -d s3 -e meshpunk_tdeck_release   # T-Deck  -> meshpunk-tdeck-<ver>-*.bin + launcher
   pio run -d s3 -e meshpunk_heltec_release  # Heltec  -> meshpunk-heltec_v4-<ver>-*.bin
   pio run -d s3 -e meshpunk_wio_l2_release  # Wio L2  -> meshpunk-wio_l2-<ver>-*.bin + launcher
   pio run -d p4 -e meshpunk_p4_release      # P4      -> meshpunk-tdisplay_p4-<ver>-*.bin
   ```
   Build the board's updater env first (step 5's updater commands without
   `--target upload`): the merged image includes it, and the artifact step
   refuses to run without it.
   Each produces the board's `-merged`, `-firmware`, `-littlefs` and
   `-updater` binaries; the T-Deck and Wio L2 builds also produce the Launcher
   image, `meshpunk-<board>-<ver>-launcher.bin`. The `-firmware.bin` is also what the
   on-device updater downloads, by that exact name, so release builds must
   come from the clean tagged commit. If a build reports missing littlefs, run
   `pio run -d <project> -e <env> -t buildfs` first; if the firmware was already up to
   date, force the artifact step with `pio run -d <project> -e <release env> -t mergebin`.

## VSCode hints

You must close the serial monitor before uploadfs or it wont work.

## Navigation

Which of these you have depends on the board:

- **Touchscreen** — tap to interact with elements directly. Present on every supported board, and the primary input on a board without a keyboard or trackball
- **Trackball** (T-Deck) — roll to move focus between elements, click to select
- **WASD keys** (boards with a keyboard) — `W`/`A`/`S`/`D` mirror trackball directions (up/left/down/right). When a text input is focused, WASD type normally instead
- **USB or Bluetooth keyboard, mouse or gamepad** — a keyboard's arrow keys and a gamepad move focus as the trackball does, which is how a touch-only board gets key-driven navigation; a mouse moves an on-screen arrow and clicks what it points at. USB ones attach through Tools → USB Host, Bluetooth ones through **Bluetooth Input** (see [Radio protocols](#radio-protocols))

Trackball and WASD share a configurable sensitivity setting (Device Settings → Trackball) that controls the minimum time between accepted direction inputs (0–500ms). That setting only applies to boards that have them.

A touch-only board has no directional input, so there is no focus to move — everything is reached by tapping it directly.

### On-screen keyboard and game pads

Boards without a keyboard get both, built into the firmware:

- **On-screen keyboard** — opens when a text field is focused; it is the text entry path in apps and in native games alike
- **On-screen game pad** — native games (Doom, GameBoy, DOS, the emulators) draw a button layout over the game, rendered outline-and-label only so the game stays visible behind it

One control cycles the on-screen input through pad → pad hidden → keyboard → off: the **IO button** on the Heltec, the **WAKE button** on the Wio Tracker L2, or **Shift+Alt** on a board with a keyboard. The **Touch input** row in Settings → Device does the same cycle — the way in for legacy T-Deck keyboards, which report no modifiers and so cannot chord. A board with a keyboard boots with all of it off; a keyboardless board boots with the pad on.

**Quitting a native game** — any of: hold `Alt`+`Backspace` ~1.5s (needs a keyboard), hold the on-screen **QUIT** button ~1s, or a key bound to quit in the launcher's Controls screen.

Each ELF game launcher has a **Touch** button opening a layout editor: drag to move a button, size steppers to resize, nudge arrows for fine positioning. Layouts are saved per game (`L:/touch_layouts/<app>.cfg`) and Reset restores the preset.

### Keyboard shortcuts

These require a built-in keyboard (a USB keyboard covers most of them too); on a touch-only board see the on-screen keyboard above.

- **Mic key** — global notifications shortcut: over a running app it peeks the top bar; on the launcher (or while peeked) it toggles the notification drop-down. `Sym`+`Mic` still types `0`.
- **Alt + letter (while typing)** — emoji layer: each letter key types its assigned emoji into the focused text field. Assign emojis per key in Settings → Emoji; an optional tap-to-latch mode for `Alt` (Settings → Device → Keyboard) keeps the layer on between taps.
- **Alt + Mic (while typing)** — emoji search: opens a popup over the whole emoji set (page through it, or jump by hex codepoint — e.g. `1F600` for smileys). Tapping an emoji inserts it into the text field you were typing in; the popup stays open for multiple inserts until Close (or `Alt`+`Mic` again). Use it for emojis you haven't assigned to a key.
- **Sym (tap-to-latch)** — with the optional latch mode (Settings → Device → Keyboard), a clean tap of `Sym` latches the symbol layer until the next tap; holding `Sym` while typing stays momentary. WASD navigation pauses while latched (the keys resolve to symbols) — tap `Sym` again to resume.
- **Alt + Backspace (hold ~1.5s)** — quit to home: closes the current app and returns to the launcher home page. The same chord quits a running native game (Doom, GameBoy, PICO-8, DOS) back to the launcher — each game launcher's `?` button shows it alongside the game's controls.
- **Esc, or Shift + Backspace on the built-in keyboard** — Back: closes the on-screen keyboard, the popup or panel that is open, or the screen you are on, as its own Back, Close or Cancel button would. On an app's main screen it presses the app's own Home or Quit.
- **`q`** — backs out of selection modes: message selection in a chat, row-select lists, and the Map app.
- **Enter (in a chat)** — sends the message. Long-press the message input to open the clipboard menu (paste copied contact cards and text).

### Keyboard firmware compatibility (T-Deck only)

Full keyboard function requires LilyGo's **250620 or newer** keyboard firmware on the T-Deck's keyboard MCU (the separate ESP32-C3 that scans the keys). Units manufactured before mid-2025 shipped older keyboard firmware without raw-matrix support — on those, Meshpunk detects the mismatch after a few keypresses and automatically switches to a **legacy compatibility mode** (a notification confirms it; manual override in Settings → Device → "Legacy keyboard").

Legacy mode limitations (the old keyboard firmware reports one character per press, with no key-release or modifier information):

- Typing, WASD navigation, Enter/Backspace work — tap-based only, no key holds or repeats
- Sym/Alt tap-latches, the emoji layer, and all keyboard chords (including **Alt+Backspace quit-to-home**) are unavailable — use each app's on-screen controls, and quit native games with the **on-screen QUIT button** or a key bound to quit in the launcher (a USB keyboard's Alt+Backspace chord also works)
- The Shift+Alt on-screen-input trigger is a chord too — use the **Touch input** row in Settings → Device instead: set it to **Pad** before launching a game and the on-screen controls (including QUIT) are there
- On the oldest (2023) keyboard firmware the backlight ignores Meshpunk's brightness setting — toggle it with `Alt`+`B` (handled inside the keyboard itself)

For full function, the keyboard MCU can be reflashed with [LilyGo's keyboard firmware](https://github.com/Xinyuan-LilyGO/T-Deck/tree/master/firmware) (`T-Keyboard_Keyboard_ESP32C3_250620.bin`) via an external USB-TTL adapter on the 6-pin header next to the RST button — then turn legacy mode off in Settings → Device.

### USB accessories

The device can act as a USB host (Tools → USB Host → **Start**), so you can attach an audio adapter, microphone, keyboard, mouse, gamepad, thumb drive or webcam, several at once through a USB hub. Press **Stop** when finished — host mode runs background tasks the whole time it is on.

Power depends on the board:

- **Wio Tracker L2** powers the accessory from its USB-C port while host mode is on: 5 V turns on when an accessory is plugged in. A USB-A accessory needs a plain USB-C OTG adapter. While host mode is on, a charger plugged into the port does not charge the device — press **Stop** to charge.
- **T-Display P4**: plug accessories into the USB-A socket. It supplies 5 V whenever the board is powered through either USB-C port; on battery alone it is unpowered.
- **T-Deck and Heltec V4** supply no power over USB, as below.

**On the T-Deck and the Heltec V4 the device supplies no power over USB.** If nothing happens when you plug something in, that is almost always why. Two kinds of adapter cover everything, and any generic one of either kind works:

| You want to attach | Use | Notes |
| --- | --- | --- |
| Keyboard, mouse, gamepad, thumb drive | **USB-C OTG splitter Y-cable with PD** — USB-C plug into the device, USB-A socket for the accessory, second USB-C socket for a charger or power bank | Search for "USB-C OTG splitter" + "PD". Common ones do 100W charging and USB 2.0 at up to 480 Mbps, no drivers. **Plug the charger in as well as the accessory** — a plain OTG adapter with no power input does nothing |
| Headphones or speakers | **USB-C to 3.5mm adapter with its own USB-C charging port** — sold as a 2-in-1 audio-and-charge adapter, typically PD 60W | Has a DAC and enumerates as a USB audio device. Carries no data, which does not matter for audio. **Does not need the OTG Y-cable** — it brings its own charging port |

An accessory with its own power supply or battery works without any adapter. So does a powered USB hub that also feeds power back into the device through its USB-C plug (some do, some do not): on the T-Deck such a hub needs no adapter.

**USB hubs** work: several accessories at once, one line each in Tools → USB Host with the driver serving it. Use a hub with its own power supply — a hub that loses power drops every device on it. Each driver serves one device at a time, so a second keyboard or gamepad gets no driver until the first one is unplugged; if an accessory carries more than one kind, such as a gamepad dongle with a keyboard part, plug the keyboard in first.

- On the ESP32-S3 boards (T-Deck, Heltec V4, Wio Tracker L2) the USB port runs at full speed and has 8 channels; a hub takes two, a keyboard, mouse or display adapter two, most gamepads two or three, so a hub with two or three accessories fits. A device whose driver finds no free channel waits, and starts by itself when one is free. Some hubs bring devices of their own (a card reader, a network chip) that take channels too: Tools → USB Host → USB devices switches them off and keeps them off.
- On the T-Display P4 the port runs at high speed. A full- or low-speed accessory behind a high-speed hub (a keyboard, mouse or gamepad, and most microphones and audio adapters) restarts host mode once at full speed: from then on every accessory works at full speed, as on the ESP32-S3 boards (a thumb drive reads at about 1 MB/s). Once every accessory is unplugged, the next one plugged straight into the USB-A socket restarts host mode once more, at high speed.

**Webcams** work with the Camera app (photos) and the QR Scanner app (QR codes), through the webcam driver. The T-Display P4, which has a camera of its own, comes with the two apps and the driver installed. The ESP32-S3 boards have no camera, so there all three are downloads: installing either app from the App Library (Tools) brings the driver with it. A webcam needs the MJPEG format, which nearly every webcam has. On the ESP32-S3 boards a webcam offers only its smaller picture sizes (for example up to 800x600), some webcams send only uncompressed pictures there and cannot be used, plugging one in restarts host mode once, and a webcam and an audio adapter do not work at the same time.

**USB microphones** — a desk microphone, a headset's or a webcam's (USB Audio 1.0, 16-bit) — work with Recorder, Voice to Text and Sentry, through the microphone driver. While one is attached it is the microphone those apps use; unplugged, they go back to the one chosen before. While it records, a USB audio adapter's sound on the same device pauses and comes back afterwards. On the T-Display P4 it works in the USB-A socket or behind a hub (a full-speed microphone behind a high-speed hub restarts host mode once at full speed, as above). A microphone with its own mute button records silence while muted (on many, a blinking light means muted).

**A monitor** works through a USB 2.0 display adapter with a DisplayLink DL-1x0 or DL-1x5 chip (older USB-to-DVI and USB-to-VGA adapters; newer DisplayLink chips are not supported). The monitor shows the device's screen, apps and games alike, at the largest whole-number scale that fits, in the monitor's own preferred mode. To pick another mode: Tools → USB Host → USB drivers → **Options**. On the ESP32-S3 boards, whose USB runs at full speed, a change of the whole screen takes about a tenth of a second to arrive.

**Drivers.** The keyboard, audio adapter and thumb drive drivers are part of the firmware. The gamepad, mouse, link cable, webcam, microphone and display adapter drivers are downloads from the App Library: an app that needs one installs it along with the app, and when an accessory is plugged in whose driver is missing, Tools → USB Host shows an **Install driver** button (WiFi must be on); after the install the accessory works without being plugged in again.

### USB drive mode

Tools → USB Drive shares the SD card with a PC: plug the device into the PC, press **Start sharing**, and it appears as a removable USB drive (~0.25 MB/s on the ESP32-S3 boards, whose USB is full-speed; the T-Display P4 shares over high-speed USB from its OTG USB-C port, not the serial one). While sharing, the PC owns the card exclusively: apps lose the SD drive and the mesh radio pauses. Eject the drive on the PC, then press **Stop** (or just leave the app) — the card remounts and the mesh resumes. Internal files can be shared by copying them to SD in Tools → Files first. On the ESP32-S3 boards, USB **host** mode (Tools → USB Host) needs a reboot after a drive session; on the T-Display P4 the two modes take turns — stop one before starting the other.

### SD card wear protection

Settings → Meshpunk → **SD wear protection** lowers how often the SD card is written. Cheap cards without their own wear leveling wear out where the same spots are rewritten again and again; a high-endurance card does not need it. When it is on, received messages and their routing records wait in memory and are saved together, when 16 messages are waiting or when the oldest has waited the save time; contact updates from adverts are saved once per save time. The save time is 10 minutes unless you change it (1 to 60 minutes, same screen).

It holds about 14 KB of memory while it runs; the setting shows the exact number of bytes on your device. Switching it off saves everything waiting and gives the memory back at once; switching it on takes effect after a restart, and only while mesh storage is on the SD card. Power off, restart, firmware updates, standby, game launches and USB drive mode save the waiting messages first. If the device crashes, loses power or is reflashed, the messages still waiting are missing from the history afterwards (they were still shown and alerted when they arrived).

### Freeing up RAM

Games and emulators need a single large block of free memory, so a launch can fail even when total free memory looks like plenty — it is fragmented by whatever ran before. When a launch fails with a low-RAM notification:

1. **Restart and launch it again before opening anything else.** A fresh boot gives the largest unbroken block, and this fixes most launch failures on its own.
2. **Launch the game first, do everything else after.** Map tiles, long Messenger chats and Music leave memory broken up behind them.
3. If it still won't launch, switch off what you aren't using — each frees a modest amount: **WiFi** and the **BLE companion** (Settings → Wireless), and **USB host mode** (Tools → USB Host → Stop; its own memory use is small, but it runs background tasks while on).

## Usage

The example loads the `launcher.lua` script from the filesystem and displays a simple launcher UI. You can edit the Lua scripts in your IDE with proper syntax highlighting and then upload just the filesystem to quickly iterate on your UI design.

### Developing Lua Scripts

1. Edit the Lua scripts in `/data/lua`
2. Upload the filesystem with `pio run --target uploadfs`
3. The device will automatically load the updated scripts

### Adding Additional Scripts

You can create additional Lua scripts in the `/data/lua` directory. Scripts can be loaded from other scripts using `require`:

```lua
local utils = require('utils')
```

## PRs

Pull requests are welcome! Please keep in mind the following rules:

- should be minimal (only touch required files, minimal changes)
- respect the current code style and indentation
- be the most obvious code that will run performantly
- keep your code idiomatic unless theres a good reason not to

The goal is to make this project easy for new developers to pick up and contribute to.

## License

MIT

## Credits

- Original MeshPunk firmware, which this project is forked from and builds upon:
  - Ben Nolan — https://github.com/bnolan
  - Cameron L — https://github.com/mueslimak3r
- LuaVGL by XuNeo: https://github.com/XuNeo/luavgl
- LVGL: https://lvgl.io/
- LilyGo for the T-Deck and T-Display P4 hardware
- Heltec for the WiFi LoRa 32 V4 hardware and Expansion Kit
- Seeed Studio for the Wio Tracker L2 hardware
- MeshCore protocol via MeshCore by Scott Powell (rippleradios.com) https://github.com/meshcore-dev/MeshCore (MIT)
- MTLite's Meshtastic-compatible wire protocol via meshtastic-lite by jstockdale (Off by One) https://github.com/jstockdale/meshtastic-lite (BSD-3-Clause)
- Emojis from https://github.com/googlefonts/noto-emoji
- Emoji converted to .bin with ImageMagick
- doomgeneric https://github.com/ozkl/doomgeneric
   Doom music via Chocolate Doom's OPL/MIDI stack and the DOSBox dbopl emulator
- Pico8 emulation done with fake08 https://github.com/jtothebell/fake-08
   conversion of fake08 to meshpunk elf done by https://github.com/mintylinux
- GameBoy emulation via the gnuboy core from retro-go https://github.com/ducalex/retro-go
- NES emulation via Nofrendo (LGPL v2) (c) 1998-2000 Matthew Conte
   vendored as arduino-nofrendo; mapper and port work by Neil Stevens, Firebug,
   Benjamin C. W. Sittler and The Mighty Mike Master
- SNES emulation via the Snes9x core from retro-go, based on libretro snes9x2010
   NOTE: Snes9x is NOT free software — it may be used and distributed for
   NON-COMMERCIAL, personal use only; commercial use needs the copyright holders'
   permission. Also includes ndssfc (GPL v2) and ZSNES code (GPL v2)
- Neo Geo Pocket / Color emulation via RACE (GPL v2) by Judge_, Flavor, Thor and neopop_uk
   CZ80 by S. Dallongeville; Blip_Buffer (LGPL v2.1) by Shay Green;
   libretro-common (MIT); sound from NEOPOP, based on sn76496.c from MAME
- Sega Game Gear / Master System / SG-1000 emulation via the SMS Plus core from retro-go
   SMS Plus (GPL v2) (c) 1998-2007 Charles MacDonald, accuracy work by Eke-Eke (SMS Plus GX)
   SN76489 PSG by Maxim; YM2413 FM via emu2413 by Mitsutaka Okazaki
- DOS (386) emulation via tiny386 by Chunhui He https://github.com/hchunhui/tiny386 (BSD-3-Clause)
   Peripherals ported from QEMU/TinyEMU (MIT); VGA and IDE by Fabrice Bellard
   Adlib OPL2 via fmopl (LGPL); firmware is SeaBIOS + SeaVGABIOS (LGPL v3)
   The downloadable boot disks are FreeDOS https://www.freedos.org (GPL),
   with HIMEMX, CuteMouse (CTMOUSE) and FreeDOS Edit
- Pyxel games via a C port of the Pyxel engine by Takashi Kitao https://github.com/kitao/pyxel (MIT)
   Python by MicroPython (MIT) (c) Damien P. George and contributors https://micropython.org
   PNG and ZIP support via LodePNG (zlib) by Lode Vandevenne
- LoRaGotchi DX, the virtual pet, ported with permission https://github.com/DarkButterfly85/LoRagotchi-DX (MIT)
   by Robert Rayner (M0YNW), DrToxic, DarkButterfly85, flackrat, pelgraine, Aries Thorne,
   Todd Steinhauer and Wolf Reactive Systems / FEAR REACTIVE
- TinyPawn, the neural network opponent in Chess https://github.com/Xtardy/tinypawn (MIT)
   by Xavier Tardy, after "pawn" by Deven Joshi https://github.com/d3xvn/pawn
- USB display driver: its DisplayLink protocol handling follows Pico_USB_Disp by Hideto Kikuchi (PJラボ) https://github.com/htlabnet/Pico_USB_Disp (MIT)
- LR2021 patch RAM (PRAM) by Semtech, from https://github.com/Lora-net/usp (The Clear BSD License, notice below)

### Semtech LR2021 patch RAM

The T-Display P4 firmware loads Semtech's patch RAM into its LR2021 radio
(`lib/RadioLib/src/modules/LR2021/LR2021_pram.h`). It is distributed under
this license:

```
The Clear BSD License
Copyright Semtech Corporation 2025. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted (subject to the limitations in the disclaimer
below) provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the Semtech corporation nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE GRANTED BY
THIS LICENSE. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT
NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL SEMTECH CORPORATION BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

## Branch
This branch of the Meshpunk project focuses on extending functionality.
Some features have been added or documented with the assistance of AI 
