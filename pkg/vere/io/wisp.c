/// @file
///
///  wisp: an in-Vere graphics driver (experiment) — vane-driven.
///
///  Lifecycle now flows through the %wisp vane (no polling): an agent
///  %casts a named wisp running a clay module; the vane gives this driver a
///  %cast effect (kick), and the driver opens a window and runs the module.
///  The module reads app state via the generic scry import and acts via the
///  gist import, which routes back through the vane (%gist) to the owning
///  agent. The driver knows no app schema, opens no window unless asked, and
///  persists nothing.

#include "vere.h"
#include "noun.h"
#include "raylib.h"
#include "wasm3.h"

/* _wisp_path: a cached scry path (agent/path -> last-fetched bytes).
*/
typedef struct _wisp_path {
  c3_c   pax_c[64];
  c3_y*  byt_y;
  c3_w   len_w;
  c3_o   hav_o;
  c3_o   fly_o;
  c3_d   las_d;
} _wisp_path;

/* u3_wisp: graphics driver state.
*/
typedef struct _u3_wisp {
  u3_auto        car_u;
  uv_timer_t     tim_u;
  c3_o           win_o;         //  window open
  //  current wisp
  c3_c           nam_c[32];     //  wisp name (routes %gist back to its owner)
  u3_noun        mod_p;         //  module clay path (spur), or 0
  c3_o           mod_o, try_o, pnd_o;
  c3_y*          byt_y;
  c3_w           len_w;
  c3_d           lod_d;
  IM3Environment env_u;
  IM3Runtime     rt_u;
  IM3Function    frm_u;
  //  generic scry cache
  c3_w           che_w;
  _wisp_path     che_u[8];
  //  pushed feed (agent -> vane -> here; no polling)
  c3_y*          fed_y;
  c3_w           fed_w;
  //  self-scheduling: the module requests its own next tick
  c3_i           nxt_i;         //  ms until next frame (set by tick_in); -1 = sleep
  c3_o           arm_o;         //  a one-shot timer is pending
} u3_wisp;

static void _wisp_tick(uv_timer_t* tim_u);

/* _wisp_arm(): (re)arm the render timer as a one-shot in ms_d ms.
*/
static void
_wisp_arm(u3_wisp* wis_u, c3_d ms_d)
{
  uv_timer_start(&wis_u->tim_u, _wisp_tick, ms_d, 0);
  wis_u->arm_o = c3y;
}

static Color
_wisp_rgba(c3_w w)
{
  return (Color){ (w >> 24) & 0xff, (w >> 16) & 0xff, (w >> 8) & 0xff, w & 0xff };
}

//  --- draw + input ABI (raylib-backed) ---------------------------------

m3ApiRawFunction(_wisp_im_now)     { m3ApiReturnType(float)   m3ApiReturn((float)GetTime()); }
m3ApiRawFunction(_wisp_im_mouse_x) { m3ApiReturnType(float)   m3ApiReturn((float)GetMouseX()); }
m3ApiRawFunction(_wisp_im_mouse_y) { m3ApiReturnType(float)   m3ApiReturn((float)GetMouseY()); }
m3ApiRawFunction(_wisp_im_click)   { m3ApiReturnType(int32_t) m3ApiReturn(IsMouseButtonPressed(MOUSE_BUTTON_LEFT) ? 1 : 0); }
m3ApiRawFunction(_wisp_im_screen_w){ m3ApiReturnType(int32_t) m3ApiReturn(GetScreenWidth()); }
m3ApiRawFunction(_wisp_im_screen_h){ m3ApiReturnType(int32_t) m3ApiReturn(GetScreenHeight()); }

m3ApiRawFunction(_wisp_im_clear)
{
  m3ApiGetArg(uint32_t, rgba)
  ClearBackground(_wisp_rgba(rgba));
  m3ApiSuccess();
}

m3ApiRawFunction(_wisp_im_circle)
{
  m3ApiGetArg(float, x)  m3ApiGetArg(float, y)  m3ApiGetArg(float, r)  m3ApiGetArg(uint32_t, rgba)
  DrawCircleV((Vector2){ x, y }, r, _wisp_rgba(rgba));
  m3ApiSuccess();
}

/* gpu_rect(x, y, w, h, rgba) : filled rounded rectangle. */
m3ApiRawFunction(_wisp_im_rect)
{
  m3ApiGetArg(float, x)  m3ApiGetArg(float, y)  m3ApiGetArg(float, w)
  m3ApiGetArg(float, h)  m3ApiGetArg(uint32_t, rgba)
  DrawRectangleRounded((Rectangle){ x, y, w, h }, 0.18f, 8, _wisp_rgba(rgba));
  m3ApiSuccess();
}

/* gpu_text(x, y, size, rgba, ptr, len) : draw a label from module memory.
**   ptr/len point at UTF-8 bytes in the module's linear memory.
*/
m3ApiRawFunction(_wisp_im_text)
{
  m3ApiGetArg(float,    x)    m3ApiGetArg(float,   y)
  m3ApiGetArg(int32_t,  size) m3ApiGetArg(uint32_t, rgba)
  m3ApiGetArg(uint32_t, off)  m3ApiGetArg(int32_t,  len)
  c3_c buf_c[256];
  c3_i n_i = (len < 255) ? len : 255;
  if ( n_i < 0 ) n_i = 0;
  memcpy(buf_c, (c3_y*)_mem + off, n_i);
  buf_c[n_i] = 0;
  DrawText(buf_c, (c3_i)x, (c3_i)y, size, _wisp_rgba(rgba));
  m3ApiSuccess();
}

/* text_width(ptr, len, size) -> i32 : measured pixel width, for centering. */
m3ApiRawFunction(_wisp_im_text_width)
{
  m3ApiReturnType(int32_t)
  m3ApiGetArg(uint32_t, off)  m3ApiGetArg(int32_t, len)  m3ApiGetArg(int32_t, size)
  c3_c buf_c[256];
  c3_i n_i = (len < 255) ? len : 255;
  if ( n_i < 0 ) n_i = 0;
  memcpy(buf_c, (c3_y*)_mem + off, n_i);
  buf_c[n_i] = 0;
  m3ApiReturn(MeasureText(buf_c, size));
}

/* gist(data, data_len) : inject the bytes as a %gist to the %wisp vane,
**   which routes them to this wisp's owner agent. The app owns the format.
*/
m3ApiRawFunction(_wisp_im_gist)
{
  u3_wisp* wis_u = (u3_wisp*)m3_GetUserData(runtime);
  m3ApiGetArg(uint32_t, dt_off)
  m3ApiGetArg(int32_t,  dt_len)

  c3_w dn_w = (dt_len < 0) ? 0 : (c3_w)dt_len;
  u3_noun data = u3i_bytes(dn_w, (c3_y*)_mem + dt_off);

  //  [%gist name data]  -> vane %w
  u3_noun card = u3nt(u3i_string("gist"), u3i_string(wis_u->nam_c), data);
  u3_noun wire = u3nc(u3i_string("wisp"), u3_nul);
  u3_auto_plan(&wis_u->car_u, u3_ovum_init(0, u3i_string("w"), wire, card));
  m3ApiSuccess();
}

/* feed(out, out_cap) -> i32 : copy the latest agent-pushed packet into the
**   module's memory; -1 if nothing pushed yet. No polling — updated only
**   when the owner agent pushes (vane %feed).
*/
m3ApiRawFunction(_wisp_im_feed)
{
  u3_wisp* wis_u = (u3_wisp*)m3_GetUserData(runtime);
  m3ApiReturnType(int32_t)
  m3ApiGetArg(uint32_t, out_off)
  m3ApiGetArg(int32_t,  out_cap)
  if ( wis_u->fed_y && (wis_u->fed_w > 0) ) {
    c3_i len_i = (c3_i)wis_u->fed_w;
    if ( len_i > out_cap ) len_i = out_cap;
    memcpy((c3_y*)_mem + out_off, wis_u->fed_y, len_i);
    m3ApiReturn(len_i);
  }
  m3ApiReturn(-1);
}

/* tick_in(ms) : request the next frame() in `ms` ms. No call = sleep until
**   an event (feed) wakes us. This is the self-scheduling knob — graphics
**   asks ~16, compute asks 0, idle asks large or nothing.
*/
m3ApiRawFunction(_wisp_im_tick_in)
{
  u3_wisp* wis_u = (u3_wisp*)m3_GetUserData(runtime);
  m3ApiGetArg(int32_t, ms)
  wis_u->nxt_i = ms;
  m3ApiSuccess();
}

//  --- generic scry ABI -------------------------------------------------

static _wisp_path*
_wisp_path_find(u3_wisp* wis_u, const c3_c* pax_c)
{
  for ( c3_w i = 0; i < wis_u->che_w; i++ ) {
    if ( 0 == strcmp(wis_u->che_u[i].pax_c, pax_c) ) return &wis_u->che_u[i];
  }
  if ( wis_u->che_w < 8 ) {
    _wisp_path* p = &wis_u->che_u[wis_u->che_w++];
    strncpy(p->pax_c, pax_c, sizeof(p->pax_c) - 1);
    p->pax_c[sizeof(p->pax_c) - 1] = 0;
    p->byt_y = 0; p->len_w = 0; p->hav_o = c3n; p->fly_o = c3n; p->las_d = 0;
    return p;
  }
  return 0;
}

m3ApiRawFunction(_wisp_im_scry)
{
  u3_wisp* wis_u = (u3_wisp*)m3_GetUserData(runtime);
  m3ApiReturnType(int32_t)
  m3ApiGetArg(uint32_t, pax_off)
  m3ApiGetArg(int32_t,  pax_len)
  m3ApiGetArg(uint32_t, out_off)
  m3ApiGetArg(int32_t,  out_cap)

  c3_c pax_c[64];
  c3_i n_i = (pax_len < 63) ? pax_len : 63;
  if ( n_i < 0 ) n_i = 0;
  memcpy(pax_c, (c3_y*)_mem + pax_off, n_i);
  pax_c[n_i] = 0;

  _wisp_path* p = _wisp_path_find(wis_u, pax_c);
  if ( p && (c3y == p->hav_o) ) {
    c3_i len_i = (c3_i)p->len_w;
    if ( len_i > out_cap ) len_i = out_cap;
    memcpy((c3_y*)_mem + out_off, p->byt_y, len_i);
    m3ApiReturn(len_i);
  }
  m3ApiReturn(-1);
}

/* _wisp_octs_cb(): generic "octs at a path" callback used by scry + module
**   fetch. extracts the [len bytes] payload and hands it to fn(ptr,...).
*/
static c3_o
_wisp_octs(u3_noun res, c3_y** byt_y, c3_w* len_w)
{
  c3_o ret_o = c3n;
  if ( c3y == u3du(res) ) {
    u3_noun cask = u3t(res);
    if ( c3y == u3du(cask) ) {
      u3_noun cage = ( c3y == u3r_sing(u3h(cask), c3__omen) ) ? u3t(u3t(cask)) : cask;
      if ( c3y == u3du(cage) ) {
        u3_noun oct = u3t(cage);
        if ( c3y == u3du(oct) ) {
          c3_w l_w = u3r_word(0, u3h(oct));
          c3_w cap_w = l_w ? l_w : 1;
          c3_y* b_y = c3_malloc(cap_w);
          memset(b_y, 0, cap_w);
          u3r_bytes(0, l_w, b_y, u3t(oct));
          *byt_y = b_y; *len_w = l_w; ret_o = c3y;
        }
      }
    }
  }
  return ret_o;
}

static void
_wisp_path_cb(void* ptr_v, u3_noun res)
{
  _wisp_path* p = (_wisp_path*)ptr_v;
  c3_y* b_y; c3_w l_w;
  p->fly_o = c3n;
  if ( c3y == _wisp_octs(res, &b_y, &l_w) ) {
    if ( p->byt_y ) c3_free(p->byt_y);
    p->byt_y = b_y; p->len_w = l_w; p->hav_o = c3y;
  }
  u3z(res);
}

static void
_wisp_path_poll(u3_wisp* wis_u, _wisp_path* p)
{
  p->fly_o = c3y;
  c3_c tmp_c[64];
  strncpy(tmp_c, p->pax_c, sizeof(tmp_c) - 1);
  tmp_c[sizeof(tmp_c) - 1] = 0;

  c3_c* tok_c[16]; c3_i n_i = 0; c3_c* sav_c = 0;
  for ( c3_c* t = strtok_r(tmp_c, "/", &sav_c); t && (n_i < 16); t = strtok_r(0, "/", &sav_c) ) {
    tok_c[n_i++] = t;
  }
  if ( n_i < 1 ) { p->fly_o = c3n; return; }

  u3_noun spur = u3nc(u3i_string("noun"), u3_nul);
  for ( c3_i i = n_i - 1; i >= 1; i-- ) spur = u3nc(u3i_string(tok_c[i]), spur);
  u3_noun onc = u3nq(c3__once, u3i_string("gx"), u3i_string(tok_c[0]), spur);
  u3_pier_peek(wis_u->car_u.pir_u, u3nc(u3_nul, u3_nul), u3nc(c3n, onc), p, _wisp_path_cb);
}

//  --- %ui-v0 profile: command-buffer drawing + input -------------------
//
//  The module builds a little-endian command buffer in its own memory and
//  submits it once per frame via draw(ptr,len). The host decodes it here and
//  issues raylib calls. Query/input imports stay individual (they return
//  values). See ~/Notes/depths/urbit/wisp/08-ui-abi.md for the spec.
//  (Single-wisp v0: draws straight to the window; compositor/layers later.)

enum {
  WUI_CLEAR = 0, WUI_RECT = 1, WUI_RRECT = 2, WUI_BORDER = 3, WUI_LINE = 4,
  WUI_CIRCLE = 5, WUI_TEXT = 6, WUI_IMAGE = 7,
  WUI_CLIP_PUSH = 8, WUI_CLIP_POP = 9, WUI_OFFSET_PUSH = 10, WUI_OFFSET_POP = 11
};

static float _wui_fin(float x) {                 //  sanitize NaN/Inf -> 0
  return (x == x && x < 1e30f && x > -1e30f) ? x : 0.0f;
}
static c3_w _wui_u32(const c3_y* b) {
  return (c3_w)b[0] | ((c3_w)b[1] << 8) | ((c3_w)b[2] << 16) | ((c3_w)b[3] << 24);
}
static float _wui_f32(const c3_y* b) {
  union { c3_w u; float f; } v; v.u = _wui_u32(b); return _wui_fin(v.f);
}
static Rectangle _wui_isect(Rectangle a, Rectangle b) {
  float x1 = a.x > b.x ? a.x : b.x,  y1 = a.y > b.y ? a.y : b.y;
  float ax = a.x + a.width,  ay = a.y + a.height,  bx = b.x + b.width,  by = b.y + b.height;
  float x2 = ax < bx ? ax : bx,  y2 = ay < by ? ay : by;
  return (Rectangle){ x1, y1, x2 > x1 ? x2 - x1 : 0, y2 > y1 ? y2 - y1 : 0 };
}

/* _wui_decode(): walk the command buffer and draw it. `b` points at the
**   buffer (already bounds-checked so [0,len) is valid module memory).
*/
static void
_wui_decode(const c3_y* b, c3_w len)
{
  float    ofs[16][2]; c3_w od = 0;  float ox = 0, oy = 0;   //  offset stack
  Rectangle clp[16];   c3_w cd = 0;                          //  clip stack
  c3_w pos = 0, guard = 0;

  while ( (pos + 4 <= len) && (guard++ < 1000000) ) {
    const c3_y* p = b + pos;
    c3_w op = _wui_u32(p);
    switch ( op ) {
      case WUI_CLEAR: {
        if ( pos + 8 > len ) goto done;
        ClearBackground(_wisp_rgba(_wui_u32(p + 4)));
        pos += 8;
      } break;
      case WUI_RECT: {
        if ( pos + 24 > len ) goto done;
        DrawRectangleRec((Rectangle){ _wui_f32(p+4)+ox, _wui_f32(p+8)+oy, _wui_f32(p+12), _wui_f32(p+16) },
                         _wisp_rgba(_wui_u32(p+20)));
        pos += 24;
      } break;
      case WUI_RRECT: {
        if ( pos + 28 > len ) goto done;
        float w = _wui_f32(p+12), h = _wui_f32(p+16), r = _wui_f32(p+20);
        float m = (w < h ? w : h), rn = (m > 0) ? (2.0f * r / m) : 0;  if ( rn > 1 ) rn = 1;
        DrawRectangleRounded((Rectangle){ _wui_f32(p+4)+ox, _wui_f32(p+8)+oy, w, h }, rn, 8,
                             _wisp_rgba(_wui_u32(p+24)));
        pos += 28;
      } break;
      case WUI_BORDER: {                            //  v0.1: square outline (radius TODO)
        if ( pos + 32 > len ) goto done;
        DrawRectangleLinesEx((Rectangle){ _wui_f32(p+4)+ox, _wui_f32(p+8)+oy, _wui_f32(p+12), _wui_f32(p+16) },
                             _wui_f32(p+24), _wisp_rgba(_wui_u32(p+28)));
        pos += 32;
      } break;
      case WUI_LINE: {
        if ( pos + 28 > len ) goto done;
        DrawLineEx((Vector2){ _wui_f32(p+4)+ox, _wui_f32(p+8)+oy },
                   (Vector2){ _wui_f32(p+12)+ox, _wui_f32(p+16)+oy },
                   _wui_f32(p+20), _wisp_rgba(_wui_u32(p+24)));
        pos += 28;
      } break;
      case WUI_CIRCLE: {
        if ( pos + 20 > len ) goto done;
        DrawCircleV((Vector2){ _wui_f32(p+4)+ox, _wui_f32(p+8)+oy }, _wui_f32(p+12),
                    _wisp_rgba(_wui_u32(p+16)));
        pos += 20;
      } break;
      case WUI_TEXT: {
        if ( pos + 24 > len ) goto done;
        c3_w tl = _wui_u32(p + 20);            //  len @ 20 (size @ 12, rgba @ 16)
        c3_w adv = 24 + ((tl + 3) & ~3u);
        if ( (pos + adv > len) || (tl > 4096) ) goto done;
        c3_c txt[4097];
        memcpy(txt, p + 24, tl); txt[tl] = 0;
        DrawText(txt, (c3_i)(_wui_f32(p+4)+ox), (c3_i)(_wui_f32(p+8)+oy),
                 (c3_i)_wui_u32(p+12), _wisp_rgba(_wui_u32(p+12+4)));
        pos += adv;
      } break;
      case WUI_IMAGE: {                             //  v0.1: stub (img_* not yet implemented)
        if ( pos + 28 > len ) goto done;
        pos += 28;
      } break;
      case WUI_CLIP_PUSH: {
        if ( pos + 20 > len ) goto done;
        Rectangle r = { _wui_f32(p+4)+ox, _wui_f32(p+8)+oy, _wui_f32(p+12), _wui_f32(p+16) };
        if ( cd > 0 ) r = _wui_isect(r, clp[cd-1]);
        if ( cd < 16 ) {
          clp[cd++] = r;
          BeginScissorMode((c3_i)r.x, (c3_i)r.y, (c3_i)r.width, (c3_i)r.height);
        }
        pos += 20;
      } break;
      case WUI_CLIP_POP: {
        if ( cd > 0 ) {
          cd--;
          if ( cd > 0 ) BeginScissorMode((c3_i)clp[cd-1].x, (c3_i)clp[cd-1].y,
                                         (c3_i)clp[cd-1].width, (c3_i)clp[cd-1].height);
          else EndScissorMode();
        }
        pos += 4;
      } break;
      case WUI_OFFSET_PUSH: {
        if ( pos + 12 > len ) goto done;
        if ( od < 16 ) { ofs[od][0] = ox; ofs[od][1] = oy; od++; }
        ox += _wui_f32(p+4); oy += _wui_f32(p+8);
        pos += 12;
      } break;
      case WUI_OFFSET_POP: {
        if ( od > 0 ) { od--; ox = ofs[od][0]; oy = ofs[od][1]; }
        pos += 4;
      } break;
      default: goto done;                           //  unknown opcode: stop
    }
  }
done:
  if ( cd > 0 ) EndScissorMode();                   //  never leak scissor into next frame
}

/* draw(ptr, len) : submit + replay this frame's command buffer. */
m3ApiRawFunction(_wisp_im_draw)
{
  m3ApiGetArg(uint32_t, off)
  m3ApiGetArg(int32_t,  len)
  c3_w msz = 0; m3_GetMemory(runtime, &msz, 0);
  c3_w l = (len < 0) ? 0 : (c3_w)len;
  if ( off >= msz ) m3ApiSuccess();
  if ( off + l > msz ) l = msz - off;
  _wui_decode((c3_y*)_mem + off, l);
  m3ApiSuccess();
}

//  input + query imports

m3ApiRawFunction(_wisp_im_pointer_x){ m3ApiReturnType(float)   m3ApiReturn((float)GetMouseX()); }
m3ApiRawFunction(_wisp_im_pointer_y){ m3ApiReturnType(float)   m3ApiReturn((float)GetMouseY()); }
m3ApiRawFunction(_wisp_im_wheel)    { m3ApiReturnType(float)   m3ApiReturn(GetMouseWheelMove()); }
m3ApiRawFunction(_wisp_im_scale)    { m3ApiReturnType(float)   m3ApiReturn(GetWindowScaleDPI().x); }

m3ApiRawFunction(_wisp_im_ptr_down)
{ m3ApiReturnType(int32_t) m3ApiGetArg(int32_t,b) m3ApiReturn(IsMouseButtonDown(b)?1:0); }
m3ApiRawFunction(_wisp_im_ptr_pressed)
{ m3ApiReturnType(int32_t) m3ApiGetArg(int32_t,b) m3ApiReturn(IsMouseButtonPressed(b)?1:0); }
m3ApiRawFunction(_wisp_im_ptr_released)
{ m3ApiReturnType(int32_t) m3ApiGetArg(int32_t,b) m3ApiReturn(IsMouseButtonReleased(b)?1:0); }

static void _wui_keys(c3_i code, c3_i* k1, c3_i* k2) {
  *k1 = -1; *k2 = -1;
  switch ( code ) {
    case 1:  *k1 = KEY_ENTER;     break;  case 2:  *k1 = KEY_BACKSPACE; break;
    case 3:  *k1 = KEY_DELETE;    break;  case 4:  *k1 = KEY_TAB;       break;
    case 5:  *k1 = KEY_ESCAPE;    break;  case 6:  *k1 = KEY_LEFT;      break;
    case 7:  *k1 = KEY_RIGHT;     break;  case 8:  *k1 = KEY_UP;        break;
    case 9:  *k1 = KEY_DOWN;      break;  case 10: *k1 = KEY_HOME;      break;
    case 11: *k1 = KEY_END;       break;  case 12: *k1 = KEY_PAGE_UP;   break;
    case 13: *k1 = KEY_PAGE_DOWN; break;
    case 20: *k1 = KEY_LEFT_SHIFT;   *k2 = KEY_RIGHT_SHIFT;   break;
    case 21: *k1 = KEY_LEFT_CONTROL; *k2 = KEY_RIGHT_CONTROL; break;
    case 22: *k1 = KEY_LEFT_ALT;     *k2 = KEY_RIGHT_ALT;     break;
    case 23: *k1 = KEY_LEFT_SUPER;   *k2 = KEY_RIGHT_SUPER;   break;
  }
}
m3ApiRawFunction(_wisp_im_key_down)
{
  m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, code)
  c3_i k1, k2; _wui_keys(code, &k1, &k2);
  m3ApiReturn(((k1 >= 0 && IsKeyDown(k1)) || (k2 >= 0 && IsKeyDown(k2))) ? 1 : 0);
}
m3ApiRawFunction(_wisp_im_key_pressed)
{
  m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, code)
  c3_i k1, k2; _wui_keys(code, &k1, &k2);
  m3ApiReturn(((k1 >= 0 && IsKeyPressed(k1)) || (k2 >= 0 && IsKeyPressed(k2))) ? 1 : 0);
}

m3ApiRawFunction(_wisp_im_measure)
{
  m3ApiReturnType(float)
  m3ApiGetArg(uint32_t, off)  m3ApiGetArg(int32_t, len)  m3ApiGetArg(int32_t, size)
  c3_w msz = 0; m3_GetMemory(runtime, &msz, 0);
  c3_i n = (len < 511) ? len : 511;  if ( n < 0 ) n = 0;
  if ( (off >= msz) || (off + (c3_w)n > msz) ) m3ApiReturn(0.0f);
  c3_c buf[512];
  memcpy(buf, (c3_y*)_mem + off, n); buf[n] = 0;
  m3ApiReturn((float)MeasureText(buf, size));
}

static c3_i _wui_utf8(c3_i cp, c3_y* o) {
  if ( cp < 0x80 )    { o[0] = cp; return 1; }
  if ( cp < 0x800 )   { o[0] = 0xC0|(cp>>6);  o[1] = 0x80|(cp&0x3F); return 2; }
  if ( cp < 0x10000 ) { o[0] = 0xE0|(cp>>12); o[1] = 0x80|((cp>>6)&0x3F); o[2] = 0x80|(cp&0x3F); return 3; }
  o[0]=0xF0|(cp>>18); o[1]=0x80|((cp>>12)&0x3F); o[2]=0x80|((cp>>6)&0x3F); o[3]=0x80|(cp&0x3F); return 4;
}
m3ApiRawFunction(_wisp_im_chars)
{
  m3ApiReturnType(int32_t)
  m3ApiGetArg(uint32_t, off)  m3ApiGetArg(int32_t, cap)
  c3_w msz = 0; m3_GetMemory(runtime, &msz, 0);
  if ( off >= msz ) m3ApiReturn(0);
  c3_w room = msz - off;  if ( (cap >= 0) && ((c3_w)cap < room) ) room = (c3_w)cap;
  c3_y* out = (c3_y*)_mem + off;
  c3_w n = 0;
  for ( ;; ) {
    c3_i cp = GetCharPressed();
    if ( !cp ) break;
    c3_y tmp[4]; c3_i k = _wui_utf8(cp, tmp);
    if ( n + (c3_w)k > room ) break;
    for ( c3_i i = 0; i < k; i++ ) out[n+i] = tmp[i];
    n += k;
  }
  m3ApiReturn((int32_t)n);
}

//  resource imports (textures) — STUBBED in v0.1; img_* + WUI_IMAGE TODO.
m3ApiRawFunction(_wisp_im_img_load)
{ m3ApiReturnType(int32_t) m3ApiGetArg(uint32_t,o) m3ApiGetArg(int32_t,l) m3ApiReturn(-1); }
m3ApiRawFunction(_wisp_im_img_info)
{ m3ApiReturnType(int32_t) m3ApiGetArg(int32_t,h) m3ApiGetArg(uint32_t,o) m3ApiReturn(0); }
m3ApiRawFunction(_wisp_im_img_free)
{ m3ApiGetArg(int32_t,h) m3ApiSuccess(); }

//  --- module loading + lifecycle ---------------------------------------

static void
_wisp_instantiate(u3_wisp* wis_u, c3_y* byt_y, c3_w len_w)
{
  M3Result err;
  u3l_log("wisp: instantiate '%s' %u bytes, magic %02x %02x %02x %02x",
          wis_u->nam_c, len_w, byt_y[0], byt_y[1], byt_y[2], byt_y[3]);
  wis_u->env_u = m3_NewEnvironment();
  wis_u->rt_u  = m3_NewRuntime(wis_u->env_u, 256 * 1024, wis_u, 0);
  IM3Module mod_u;
  if ( (err = m3_ParseModule(wis_u->env_u, &mod_u, byt_y, len_w)) ) { u3l_log("wisp: parse: %s", err); return; }
  if ( (err = m3_LoadModule(wis_u->rt_u, mod_u)) )                  { u3l_log("wisp: load: %s", err); return; }
  m3_LinkRawFunction(mod_u, "wisp", "now",        "f()",      &_wisp_im_now);
  m3_LinkRawFunction(mod_u, "wisp", "gpu_clear",  "v(i)",     &_wisp_im_clear);
  m3_LinkRawFunction(mod_u, "wisp", "gpu_circle", "v(fffi)",  &_wisp_im_circle);
  m3_LinkRawFunction(mod_u, "wisp", "gpu_rect",   "v(ffffi)", &_wisp_im_rect);
  m3_LinkRawFunction(mod_u, "wisp", "gpu_text",   "v(ffiiii)",&_wisp_im_text);
  m3_LinkRawFunction(mod_u, "wisp", "text_width", "i(iii)",   &_wisp_im_text_width);
  m3_LinkRawFunction(mod_u, "wisp", "scry",       "i(iiii)",  &_wisp_im_scry);
  m3_LinkRawFunction(mod_u, "wisp", "mouse_x",    "f()",      &_wisp_im_mouse_x);
  m3_LinkRawFunction(mod_u, "wisp", "mouse_y",    "f()",      &_wisp_im_mouse_y);
  m3_LinkRawFunction(mod_u, "wisp", "click",      "i()",      &_wisp_im_click);
  m3_LinkRawFunction(mod_u, "wisp", "screen_w",   "i()",      &_wisp_im_screen_w);
  m3_LinkRawFunction(mod_u, "wisp", "screen_h",   "i()",      &_wisp_im_screen_h);
  m3_LinkRawFunction(mod_u, "wisp", "gist",       "v(ii)",    &_wisp_im_gist);
  m3_LinkRawFunction(mod_u, "wisp", "feed",       "i(ii)",    &_wisp_im_feed);
  m3_LinkRawFunction(mod_u, "wisp", "tick_in",    "v(i)",     &_wisp_im_tick_in);
  //  %ui-v0 profile
  m3_LinkRawFunction(mod_u, "wisp", "draw",            "v(ii)",   &_wisp_im_draw);
  m3_LinkRawFunction(mod_u, "wisp", "pointer_x",       "f()",     &_wisp_im_pointer_x);
  m3_LinkRawFunction(mod_u, "wisp", "pointer_y",       "f()",     &_wisp_im_pointer_y);
  m3_LinkRawFunction(mod_u, "wisp", "pointer_down",    "i(i)",    &_wisp_im_ptr_down);
  m3_LinkRawFunction(mod_u, "wisp", "pointer_pressed", "i(i)",    &_wisp_im_ptr_pressed);
  m3_LinkRawFunction(mod_u, "wisp", "pointer_released","i(i)",    &_wisp_im_ptr_released);
  m3_LinkRawFunction(mod_u, "wisp", "wheel",           "f()",     &_wisp_im_wheel);
  m3_LinkRawFunction(mod_u, "wisp", "scale",           "f()",     &_wisp_im_scale);
  m3_LinkRawFunction(mod_u, "wisp", "chars",           "i(ii)",   &_wisp_im_chars);
  m3_LinkRawFunction(mod_u, "wisp", "key_down",        "i(i)",    &_wisp_im_key_down);
  m3_LinkRawFunction(mod_u, "wisp", "key_pressed",     "i(i)",    &_wisp_im_key_pressed);
  m3_LinkRawFunction(mod_u, "wisp", "measure",         "f(iii)",  &_wisp_im_measure);
  m3_LinkRawFunction(mod_u, "wisp", "img_load",        "i(ii)",   &_wisp_im_img_load);
  m3_LinkRawFunction(mod_u, "wisp", "img_info",        "i(ii)",   &_wisp_im_img_info);
  m3_LinkRawFunction(mod_u, "wisp", "img_free",        "v(i)",    &_wisp_im_img_free);
  if ( (err = m3_FindFunction(&wis_u->frm_u, wis_u->rt_u, "frame")) ) { u3l_log("wisp: no frame: %s", err); return; }
  wis_u->mod_o = c3y;
  u3l_log("wisp: '%s' running (%u bytes)", wis_u->nam_c, len_w);
}

static void
_wisp_module_cb(void* ptr_v, u3_noun res)
{
  u3_wisp* wis_u = (u3_wisp*)ptr_v;
  c3_y* b_y; c3_w l_w;
  wis_u->try_o = c3n;
  if ( (c3n == wis_u->mod_o) && (c3y == _wisp_octs(res, &b_y, &l_w)) ) {
    wis_u->byt_y = b_y; wis_u->len_w = l_w; wis_u->pnd_o = c3y;
  }
  u3z(res);
}

static void
_wisp_load(u3_wisp* wis_u)
{
  if ( !wis_u->mod_p ) return;
  wis_u->try_o = c3y;
  u3_noun onc = u3nq(c3__once, u3i_string("cx"), u3i_string("base"), u3k(wis_u->mod_p));
  u3_pier_peek(wis_u->car_u.pir_u, u3nc(u3_nul, u3_nul), u3nc(c3n, onc), wis_u, _wisp_module_cb);
}

/* _wisp_unload(): free the running module (keep mod_p, for swap/reload).
*/
static void
_wisp_unload(u3_wisp* wis_u)
{
  if ( wis_u->rt_u )  { m3_FreeRuntime(wis_u->rt_u);  wis_u->rt_u  = 0; }
  if ( wis_u->env_u ) { m3_FreeEnvironment(wis_u->env_u); wis_u->env_u = 0; }
  wis_u->frm_u = 0; wis_u->mod_o = c3n; wis_u->pnd_o = c3n; wis_u->lod_d = 0;
  for ( c3_w i = 0; i < wis_u->che_w; i++ ) {
    if ( wis_u->che_u[i].byt_y ) c3_free(wis_u->che_u[i].byt_y);
  }
  wis_u->che_w = 0;
  memset(wis_u->che_u, 0, sizeof(wis_u->che_u));
}

/* _wisp_spawn(): run module `mod` (clay path) as wisp `nam`.
*/
static void
_wisp_spawn(u3_wisp* wis_u, u3_noun nam, u3_noun mod)
{
  c3_w nl_w = u3r_met(3, nam);
  if ( nl_w > 31 ) nl_w = 31;
  u3r_bytes(0, nl_w, (c3_y*)wis_u->nam_c, nam);
  wis_u->nam_c[nl_w] = 0;

  if ( wis_u->mod_p ) u3z(wis_u->mod_p);
  wis_u->mod_p = u3k(mod);

  _wisp_unload(wis_u);                         //  swap: drop any current module

  if ( c3n == wis_u->win_o ) {
    SetTraceLogLevel(LOG_WARNING);
    InitWindow(800, 600, "wisp");
    //  NB: no SetTargetFPS — that sleeps in EndDrawing on the king thread.
    //  pacing is the libuv timer, driven by the module's tick_in().
    wis_u->win_o = c3y;
  }
  _wisp_arm(wis_u, 0);                           //  kick off the load/render loop
  u3l_log("wisp: spawn '%s'", wis_u->nam_c);
}

/* _wisp_kill(): tear down the wisp and close the window.
*/
static void
_wisp_kill(u3_wisp* wis_u)
{
  uv_timer_stop(&wis_u->tim_u);
  wis_u->arm_o = c3n;
  _wisp_unload(wis_u);
  if ( wis_u->mod_p ) { u3z(wis_u->mod_p); wis_u->mod_p = 0; }
  if ( wis_u->fed_y ) { c3_free(wis_u->fed_y); wis_u->fed_y = 0; wis_u->fed_w = 0; }
  wis_u->nam_c[0] = 0;
  if ( c3y == wis_u->win_o ) { CloseWindow(); wis_u->win_o = c3n; }
  u3l_log("wisp: kill");
}

//  --- the render tick --------------------------------------------------

static void
_wisp_tick(uv_timer_t* tim_u)
{
  u3_wisp* wis_u = tim_u->data;
  wis_u->arm_o = c3n;                            //  this one-shot has fired

  if ( c3n == wis_u->win_o ) return;
  if ( WindowShouldClose() ) { _wisp_kill(wis_u); return; }
  c3_d now_d = (c3_d)(GetTime() * 1000.0);

  //  still loading: fetch + instantiate, retrying, drawing a loading frame
  if ( (0 != wis_u->mod_p) && (c3n == wis_u->mod_o) ) {
    if ( c3y == wis_u->pnd_o ) {
      wis_u->pnd_o = c3n;
      _wisp_instantiate(wis_u, wis_u->byt_y, wis_u->len_w);
    }
    else if ( (c3n == wis_u->try_o) && ((now_d - wis_u->lod_d) > 500) ) {
      wis_u->lod_d = now_d; _wisp_load(wis_u);
    }
    if ( c3n == wis_u->mod_o ) {                 //  not ready yet
      BeginDrawing();
      ClearBackground((Color){ 20, 18, 14, 255 });
      DrawText(TextFormat("wisp: loading %s...", wis_u->nam_c), 14, 14, 18,
               (Color){ 154, 164, 178, 255 });
      EndDrawing();
      _wisp_arm(wis_u, 50);                       //  retry soon
      return;
    }
    _wisp_arm(wis_u, 0);                          //  just loaded: first frame ASAP
    return;
  }

  if ( c3y == wis_u->mod_o ) {
    //  refresh any arbitrary scry paths the module reads (lazy poll)
    for ( c3_w i = 0; i < wis_u->che_w; i++ ) {
      _wisp_path* p = &wis_u->che_u[i];
      if ( (c3n == p->fly_o) && ((now_d - p->las_d) > 100) ) {
        p->las_d = now_d; _wisp_path_poll(wis_u, p);
      }
    }
    wis_u->nxt_i = -1;                            //  module sets via tick_in() this frame
    BeginDrawing();
    M3Result err = m3_CallV(wis_u->frm_u);
    EndDrawing();
    if ( err ) { u3l_log("wisp: frame: %s", err); _wisp_unload(wis_u); return; }
    if ( wis_u->nxt_i >= 0 ) {                    //  module asked for a next tick
      _wisp_arm(wis_u, (c3_d)wis_u->nxt_i);
    }
    else if ( c3y == wis_u->win_o ) {             //  windowed wisp must stay pumped
      _wisp_arm(wis_u, 100);                      //  keep-alive (else the OS beachballs)
    }                                             //  (headless wisps may truly sleep)
  }
}

//  --- driver plumbing --------------------------------------------------

/* _wisp_io_talk(): announce %born to the vane; start the tick (no window).
*/
static void
_wisp_io_talk(u3_auto* car_u)
{
  u3_wisp* wis_u = (u3_wisp*)car_u;
  u3_noun wire = u3nc(u3i_string("wisp"), u3_nul);
  u3_noun card = u3nc(u3i_string("born"), u3_nul);
  u3_auto_plan(&wis_u->car_u, u3_ovum_init(0, u3i_string("w"), wire, card));

  uv_timer_init(u3L, &wis_u->tim_u);
  wis_u->tim_u.data = wis_u;
  //  the timer is armed on %cast (and re-armed by the module's tick_in)
  car_u->liv_o = c3y;
}

/* _wisp_io_kick(): handle %cast / %kill effects from the %wisp vane.
*/
static c3_o
_wisp_io_kick(u3_auto* car_u, u3_noun wir, u3_noun cad)
{
  u3_wisp* wis_u = (u3_wisp*)car_u;
  u3_noun i_wir, tag, tmp;
  c3_o ret_o = c3n;

  if (  (c3y == u3r_cell(wir, &i_wir, 0))
     && (c3y == u3r_sing(i_wir, u3i_string("wisp"))) )
  {
    ret_o = c3y;                                //  consume anything on our wire
    if ( c3y == u3r_cell(cad, &tag, &tmp) ) {
      if ( c3y == u3r_sing(tag, u3i_string("cast")) ) {
        u3_noun nam, mod;
        if ( c3y == u3r_cell(tmp, &nam, &mod) ) _wisp_spawn(wis_u, nam, mod);
      }
      else if ( c3y == u3r_sing(tag, u3i_string("kill")) ) {
        _wisp_kill(wis_u);
      }
      else if ( c3y == u3r_sing(tag, u3i_string("feed")) ) {
        //  tmp = [name octs] ; octs = [len bytes]
        u3_noun nam, oct;
        if ( (c3y == u3r_cell(tmp, &nam, &oct)) && (c3y == u3du(oct)) ) {
          c3_w len_w = u3r_word(0, u3h(oct));
          c3_w cap_w = len_w ? len_w : 1;
          if ( wis_u->fed_y ) c3_free(wis_u->fed_y);
          wis_u->fed_y = c3_malloc(cap_w);
          memset(wis_u->fed_y, 0, cap_w);
          u3r_bytes(0, len_w, wis_u->fed_y, u3t(oct));
          wis_u->fed_w = len_w;
          //  wake a sleeping wisp to render the new state
          if ( (c3y == wis_u->mod_o) && (c3n == wis_u->arm_o) ) {
            _wisp_arm(wis_u, 0);
          }
        }
      }
    }
  }
  u3z(wir); u3z(cad);
  return ret_o;
}

static void
_wisp_io_exit(u3_auto* car_u)
{
  u3_wisp* wis_u = (u3_wisp*)car_u;
  _wisp_kill(wis_u);
  c3_free(wis_u);
}

u3_auto*
u3_wisp_io_init(u3_pier* pir_u)
{
  u3_wisp* wis_u = c3_calloc(sizeof(*wis_u));
  wis_u->win_o = c3n;
  wis_u->mod_o = c3n;
  wis_u->try_o = c3n;
  wis_u->pnd_o = c3n;
  wis_u->arm_o = c3n;
  wis_u->nxt_i = -1;

  u3_auto* car_u   = &wis_u->car_u;
  car_u->nam_m     = c3_s4('w','i','s','p');
  car_u->liv_o     = c3n;
  car_u->io.talk_f = _wisp_io_talk;
  car_u->io.kick_f = _wisp_io_kick;
  car_u->io.exit_f = _wisp_io_exit;
  return car_u;
}
