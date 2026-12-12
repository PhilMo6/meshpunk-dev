// plugin.h — loader for plugin modules (plugin_abi.h) and their Lua
// bindings. FW_API 17 (the loader of FW_API 16 was audio/audio_plugin.h:
// `_audio_plug_*`, "<id>.audioplug.elf", ABI 2).
//
//   _plugin_load(path) -> name | nil, err        one session plugin and one
//                                                resident plugin at a time (the
//                                                lifetime of plugin_abi.h); path
//                                                names the ".elf" form
//                                                (_elf_arch_path picks this
//                                                CPU's file); name is the
//                                                plugin's own, which every call
//                                                below takes first
//   _plugin_unload(name) -> bool                 stop the worker, free everything
//   _plugin_loaded([name]) -> name, running | nil  running = its worker has not
//                                                returned; without a name: the
//                                                session plugin that is loaded
//   _plugin_write(name, cmd) -> true | nil, err  queue a command (<= 256 bytes)
//   _plugin_read(name) -> result | nil           the oldest published result
//   _plugin_status(name) -> line | nil           the plugin's status line
//   _plugin_picture(name [, opts]) -> true, w, h | nil, err
//                                                hand the worker a grey picture
//                                                of the camera session's latched
//                                                frame, or of opts.image (an
//                                                image of _img_open /
//                                                _img_scale), reduced by
//                                                opts.scale (1..4; without one,
//                                                2 above a million pixels);
//                                                refused while the worker has
//                                                the picture before it

#pragma once

extern "C" {
#include <lua.h>
}

void plugin_register_lua(lua_State* L);

// Stop and unload the session plugin, if one is loaded (Lua teardown for a
// game); a resident plugin stays. Blocks until the plugin's worker has
// returned. Standby leaves the loaded plugins as they are.
void plugin_unload_session(const char* reason);

// A loaded plugin holds auto standby off (plugin_abi.h hold). Any task.
bool plugin_standby_held(void);
