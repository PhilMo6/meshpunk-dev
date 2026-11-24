// cam_lua.cpp — see cam_lua.h.

#include "cam_lua.h"
#include "cam_capture.h"
#include "cam_qr.h"
#include "../img_bridge.h"

#include <Arduino.h>
extern "C" {
#include <lauxlib.h>
}
#include <string.h>
#include <strings.h>

#include "../meshpunk_sync.h"        // SLog

static char s_owner[32] = "";
static int  s_mode = 0;              // the open session's mode index (0-based)

static int push_err(lua_State* L, const char* msg) {
  lua_pushnil(L);
  lua_pushstring(L, msg);
  return 2;
}

static void session_close(const char* reason) {
  if (!s_owner[0]) return;
  SLog.printf("[CAM] session '%s' closed: %s\n", s_owner, reason);
  cam_capture_close();
  s_owner[0] = 0;
}

// A scan of an image runs without a session, so the scanner is ended here
// and by _cam_close as well as by the session's close.
void cam_lua_close_all(const char* reason) {
  session_close(reason);
  cam_qr_end();
}

void cam_lua_standby(bool asleep) {
  if (!s_owner[0]) return;
  SLog.printf("[CAM] session '%s': %s\n", s_owner, asleep ? "stopped for standby" : "restarting after standby");
  cam_capture_standby(asleep);
}

static int l_cam_info(lua_State* L) {
  if (cam_hw_kind() == CAM_DEV_NONE && !cam_usb_supported()) { lua_pushnil(L); return 1; }
  CamCamera cams[CAM_MAX_CAMERAS];
  int n = cam_capture_cameras(cams, CAM_MAX_CAMERAS);
  if (n > CAM_MAX_CAMERAS) n = CAM_MAX_CAMERAS;
  lua_newtable(L);
  lua_newtable(L);
  for (int i = 0; i < n; i++) {
    CamMode modes[CAM_MAX_MODES];
    int m = cam_capture_modes(cams[i].id, modes, CAM_MAX_MODES);
    if (m > CAM_MAX_MODES) m = CAM_MAX_MODES;
    lua_newtable(L);
    lua_pushstring(L, cams[i].id);      lua_setfield(L, -2, "id");
    lua_pushstring(L, cams[i].name);    lua_setfield(L, -2, "name");
    lua_pushinteger(L, cams[i].rotate); lua_setfield(L, -2, "rotate");
    lua_newtable(L);
    for (int k = 0; k < m; k++) {
      lua_newtable(L);
      lua_pushinteger(L, modes[k].w);   lua_setfield(L, -2, "w");
      lua_pushinteger(L, modes[k].h);   lua_setfield(L, -2, "h");
      lua_pushinteger(L, modes[k].fps); lua_setfield(L, -2, "fps");
      lua_rawseti(L, -2, k + 1);
    }
    lua_setfield(L, -2, "modes");
    lua_rawseti(L, -2, i + 1);
  }
  lua_setfield(L, -2, "cameras");
  lua_pushboolean(L, cam_usb_supported());
  lua_setfield(L, -2, "usb");
  if (s_owner[0]) {
    CamHwStatus st;
    cam_capture_status(&st);
    int w = 0, h = 0;
    cam_capture_size(&w, &h);
    lua_newtable(L);
    lua_pushstring(L, cam_capture_camera());       lua_setfield(L, -2, "camera");
    lua_pushstring(L, s_owner);                    lua_setfield(L, -2, "owner");
    lua_pushinteger(L, s_mode + 1);                lua_setfield(L, -2, "mode");
    lua_pushinteger(L, w);                         lua_setfield(L, -2, "w");
    lua_pushinteger(L, h);                         lua_setfield(L, -2, "h");
    lua_pushboolean(L, cam_capture_running());     lua_setfield(L, -2, "running");
    lua_pushinteger(L, (lua_Integer)st.frames);    lua_setfield(L, -2, "frames");
    lua_pushinteger(L, (lua_Integer)st.rx_errors); lua_setfield(L, -2, "rx_errors");
    lua_setfield(L, -2, "session");
  }
  return 1;
}

static int l_cam_open(lua_State* L) {
  const char* name = luaL_optstring(L, 1, "app");
  int mode = 1;
  const char* want = NULL;
  if (lua_istable(L, 2)) {
    lua_getfield(L, 2, "mode");
    if (!lua_isnil(L, -1)) mode = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 2, "camera");
    if (!lua_isnil(L, -1)) want = luaL_checkstring(L, -1);
    lua_pop(L, 1);                   // the string stays alive in the options table
  }
  if (s_owner[0]) {
    lua_pushnil(L);
    lua_pushfstring(L, "in use by %s", s_owner);
    return 2;
  }
  CamCamera cams[CAM_MAX_CAMERAS];
  int n = cam_capture_cameras(cams, CAM_MAX_CAMERAS);
  if (n > CAM_MAX_CAMERAS) n = CAM_MAX_CAMERAS;
  if (n <= 0) return push_err(L, "no camera");
  const char* id = NULL;
  if (!want) {
    id = cams[0].id;
  } else {
    for (int i = 0; i < n; i++)
      if (strcmp(cams[i].id, want) == 0) id = cams[i].id;
    if (!id) return push_err(L, "no such camera now");
  }
  CamMode modes[CAM_MAX_MODES];
  int m = cam_capture_modes(id, modes, CAM_MAX_MODES);
  if (m > CAM_MAX_MODES) m = CAM_MAX_MODES;
  if (mode < 1 || mode > m) return push_err(L, "no such mode");
  if (!cam_capture_open(id, mode - 1)) return push_err(L, "camera start failed (see the log)");
  strncpy(s_owner, name, sizeof(s_owner) - 1);
  s_owner[sizeof(s_owner) - 1] = 0;
  s_mode = mode - 1;
  SLog.printf("[CAM] session '%s' opened: %s, %ux%u\n", s_owner, id, modes[s_mode].w, modes[s_mode].h);
  lua_pushboolean(L, 1);
  return 1;
}

static int l_cam_close(lua_State* L) {
  (void)L;
  session_close("closed by its owner");
  cam_qr_end();
  return 0;
}

static int l_cam_owner(lua_State* L) {
  if (s_owner[0]) lua_pushstring(L, s_owner);
  else            lua_pushnil(L);
  return 1;
}

static int l_cam_grab(lua_State* L) {
  if (!s_owner[0]) return push_err(L, "no session");
  lua_Integer t = luaL_optinteger(L, 1, 1000);
  if (t < 0) t = 0;
  if (t > 10000) t = 10000;
  if (!cam_capture_camera_present()) return push_err(L, "the camera is gone");
  if (!cam_capture_running()) return push_err(L, "the camera is stopped (standby, or it did not restart: see the log)");
  if (!cam_capture_grab((uint32_t)t)) return push_err(L, "no frame");
  const CamFrame* f = cam_capture_frame();
  lua_pushinteger(L, (lua_Integer)f->seq);
  lua_pushinteger(L, f->w);
  lua_pushinteger(L, f->h);
  return 3;
}

static int l_cam_stats(lua_State* L) {
  if (!s_owner[0]) return push_err(L, "no session");
  const lua_Integer nb = luaL_optinteger(L, 1, 0);
  if (nb < 0 || nb > CAM_STATS_MAX_BANDS) return push_err(L, "bands is 0..32");
  CamStats st;
  uint8_t bands[CAM_STATS_MAX_BANDS][3];
  if (!cam_capture_stats(&st, bands, (int)nb)) return push_err(L, "no frame (call _cam_grab first)");
  lua_newtable(L);
  lua_pushinteger(L, st.mean[0]);   lua_setfield(L, -2, "r");
  lua_pushinteger(L, st.mean[1]);   lua_setfield(L, -2, "g");
  lua_pushinteger(L, st.mean[2]);   lua_setfield(L, -2, "b");
  lua_pushinteger(L, st.luma_min);  lua_setfield(L, -2, "luma_min");
  lua_pushinteger(L, st.luma_max);  lua_setfield(L, -2, "luma_max");
  lua_pushinteger(L, st.luma_mean); lua_setfield(L, -2, "luma_mean");
  lua_newtable(L);
  for (int i = 0; i < 16; i++) { lua_pushinteger(L, st.hist[i]); lua_rawseti(L, -2, i + 1); }
  lua_setfield(L, -2, "hist");
  if (nb > 0) {
    lua_newtable(L);
    for (int i = 0; i < (int)nb; i++) {
      lua_newtable(L);
      for (int k = 0; k < 3; k++) { lua_pushinteger(L, bands[i][k]); lua_rawseti(L, -2, k + 1); }
      lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "bands");
  }
  return 1;
}

static bool ends_with_nocase(const char* s, const char* tail) {
  const size_t n = strlen(s), m = strlen(tail);
  return n >= m && strcasecmp(s + n - m, tail) == 0;
}

static int l_cam_save(lua_State* L) {
  if (!s_owner[0]) return push_err(L, "no session");
  const char* path = luaL_checkstring(L, 1);
  CamFileKind kind = ends_with_nocase(path, ".bmp") ? CAM_FILE_BMP : CAM_FILE_JPEG;
  int quality = 90;
  int turn = 0;
  if (lua_istable(L, 2)) {
    lua_getfield(L, 2, "format");
    if (lua_isstring(L, -1)) {
      const char* fmt = lua_tostring(L, -1);
      if (strcasecmp(fmt, "bmp") == 0) {
        kind = CAM_FILE_BMP;
      } else if (strcasecmp(fmt, "jpg") == 0 || strcasecmp(fmt, "jpeg") == 0) {
        kind = CAM_FILE_JPEG;
      } else {
        lua_pop(L, 1);
        return push_err(L, "format is \"jpg\" or \"bmp\"");
      }
    }
    lua_pop(L, 1);
    lua_getfield(L, 2, "quality");
    if (!lua_isnil(L, -1)) quality = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 2, "rotate");
    if (!lua_isnil(L, -1)) turn = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
  }
  size_t bytes = 0;
  char err[96];
  err[0] = 0;
  const uint32_t t0 = millis();
  if (!cam_capture_save(path, kind, quality, turn, &bytes, err, sizeof(err))) {
    SLog.printf("[CAM] save %s failed: %s\n", path, err);
    return push_err(L, err);
  }
  SLog.printf("[CAM] saved %s: %u bytes in %lu ms\n", path, (unsigned)bytes, (unsigned long)(millis() - t0));
  lua_pushinteger(L, (lua_Integer)bytes);
  return 1;
}

static int l_cam_view(lua_State* L) {
  if (!s_owner[0]) return push_err(L, "no session");
  const int max_w = (int)luaL_checkinteger(L, 1);
  const int max_h = (int)luaL_checkinteger(L, 2);
  int turn = 0;
  bool mirror = false;
  if (lua_istable(L, 3)) {
    lua_getfield(L, 3, "rotate");
    if (!lua_isnil(L, -1)) turn = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 3, "mirror");
    mirror = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
  }
  int w = 0, h = 0;
  const void* dsc = cam_capture_view_new(max_w, max_h, turn, mirror, &w, &h);
  if (!dsc) return push_err(L, "no picture for that box (its size, the rotate value, or memory)");
  lua_pushlightuserdata(L, (void*)dsc);
  lua_pushinteger(L, w);
  lua_pushinteger(L, h);
  return 3;
}

static int l_cam_view_update(lua_State* L) {
  if (!s_owner[0]) return push_err(L, "no session");
  const void* dsc = lua_touserdata(L, 1);
  if (!dsc) return push_err(L, "not a viewfinder picture");
  if (!cam_capture_view_update(dsc)) return push_err(L, "not updated (no frame, or not a picture of this session)");
  lua_pushboolean(L, 1);
  return 1;
}

// name -> control; boolean = the control is an on/off one.
static bool control_of(const char* name, CamControl* c, bool* boolean) {
  if (strcmp(name, "hflip") == 0)             { *c = CAM_CTL_HFLIP;        *boolean = true;  return true; }
  if (strcmp(name, "vflip") == 0)             { *c = CAM_CTL_VFLIP;        *boolean = true;  return true; }
  if (strcmp(name, "test_pattern") == 0)      { *c = CAM_CTL_TEST_PATTERN; *boolean = true;  return true; }
  if (strcmp(name, "ae_level") == 0)          { *c = CAM_CTL_AE_LEVEL;     *boolean = false; return true; }
  return false;
}

static int l_cam_set(lua_State* L) {
  if (!s_owner[0]) return push_err(L, "no session");
  const char* name = luaL_checkstring(L, 1);
  CamControl c;
  bool boolean = false;
  if (!control_of(name, &c, &boolean)) return push_err(L, "no such control");
  if (!cam_capture_has_controls()) return push_err(L, "this camera has no controls");
  int v;
  if (boolean) {
    v = lua_toboolean(L, 2) ? 1 : 0;
  } else {
    v = (int)luaL_checkinteger(L, 2);
    if (v < 2 || v > 235) return push_err(L, "ae_level is 2..235");
  }
  if (!cam_capture_set(c, v)) return push_err(L, "the sensor did not take it (see the log)");
  lua_pushboolean(L, 1);
  return 1;
}

static int l_cam_get(lua_State* L) {
  const char* name = luaL_checkstring(L, 1);
  CamControl c;
  bool boolean = false;
  int v = 0;
  if (!s_owner[0] || !control_of(name, &c, &boolean) || !cam_capture_get(c, &v)) {
    lua_pushnil(L);
  } else if (boolean) {
    lua_pushboolean(L, v != 0);
  } else {
    lua_pushinteger(L, v);
  }
  return 1;
}

static int l_cam_qr_scan(lua_State* L) {
  int scale = 0;
  bool has_image = false;
  const void* image = NULL;
  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "scale");
    if (!lua_isnil(L, -1)) scale = (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "image");
    if (!lua_isnil(L, -1)) {
      has_image = true;
      image = lua_touserdata(L, -1);
    }
    lua_pop(L, 1);
  }
  char err[64];
  err[0] = 0;
  if (has_image) {
    const uint16_t* px = NULL;
    uint32_t w = 0, h = 0;
    if (!image || !img_bridge_rgb565(image, &px, &w, &h)) return push_err(L, "not an open image");
    if (w > 0xFFFFu || h > 0xFFFFu) return push_err(L, "the image is too big");
    CamFrame f;
    memset(&f, 0, sizeof(f));
    f.data = (const uint8_t*)px;
    f.len  = (size_t)w * h * 2;
    f.w    = (uint16_t)w;
    f.h    = (uint16_t)h;
    if (!cam_qr_scan(&f, scale, err, sizeof(err))) return push_err(L, err);
    lua_pushboolean(L, 1);
    return 1;
  }
  if (!s_owner[0]) return push_err(L, "no session");
  const CamFrame* f = cam_capture_frame();
  if (!f) return push_err(L, "no frame (call _cam_grab first)");
  if (!cam_qr_scan(f, scale, err, sizeof(err))) return push_err(L, err);
  lua_pushboolean(L, 1);
  return 1;
}

static const char* qr_type_name(int t) {
  switch (t) {
    case 1:  return "numeric";
    case 2:  return "alphanumeric";
    case 4:  return "byte";
    case 8:  return "kanji";
    default: return "unknown";
  }
}

static int l_cam_qr_poll(lua_State* L) {
  CamQrResult r;
  if (!cam_qr_poll(&r)) { lua_pushnil(L); return 1; }
  lua_newtable(L);
  lua_pushinteger(L, r.codes);   lua_setfield(L, -2, "codes");
  if (r.text) {
    const char ecc[2] = { r.ecc, 0 };
    lua_pushlstring(L, (const char*)r.text, r.len); lua_setfield(L, -2, "text");
    lua_pushinteger(L, r.version);                  lua_setfield(L, -2, "version");
    lua_pushstring(L, ecc);                         lua_setfield(L, -2, "ecc");
    lua_pushstring(L, qr_type_name(r.data_type));   lua_setfield(L, -2, "type");
    if (r.eci) { lua_pushinteger(L, (lua_Integer)r.eci); lua_setfield(L, -2, "eci"); }
  } else if (r.error) {
    lua_pushstring(L, r.error); lua_setfield(L, -2, "error");
  }
  lua_pushinteger(L, r.w);                        lua_setfield(L, -2, "w");
  lua_pushinteger(L, r.h);                        lua_setfield(L, -2, "h");
  lua_pushboolean(L, r.bright);                   lua_setfield(L, -2, "bright");
  lua_pushinteger(L, (lua_Integer)r.grey_ms);     lua_setfield(L, -2, "grey_ms");
  lua_pushinteger(L, (lua_Integer)r.scan_ms);     lua_setfield(L, -2, "scan_ms");
  return 1;
}

void cam_register_lua(lua_State* L) {
  lua_register(L, "_cam_qr_scan",     l_cam_qr_scan);
  lua_register(L, "_cam_qr_poll",     l_cam_qr_poll);
  lua_register(L, "_cam_info",        l_cam_info);
  lua_register(L, "_cam_open",        l_cam_open);
  lua_register(L, "_cam_close",       l_cam_close);
  lua_register(L, "_cam_owner",       l_cam_owner);
  lua_register(L, "_cam_grab",        l_cam_grab);
  lua_register(L, "_cam_stats",       l_cam_stats);
  lua_register(L, "_cam_save",        l_cam_save);
  lua_register(L, "_cam_view",        l_cam_view);
  lua_register(L, "_cam_view_update", l_cam_view_update);
  lua_register(L, "_cam_set",         l_cam_set);
  lua_register(L, "_cam_get",         l_cam_get);
}
