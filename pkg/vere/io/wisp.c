/// @file
///
///  wisp: an in-Vere graphics driver (experiment) — vane-driven.
///
///  Lifecycle now flows through the %wisp vane (no polling): an agent
///  %spawns a named wisp running a clay module; the vane gives this driver a
///  %spawn effect (kick), and the driver opens a window and runs the module.
///  The module reads app state via the generic scry import and acts via the
///  commit import, which routes back through the vane (%soak) to the owning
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
  c3_c           nam_c[32];     //  wisp name (routes %soak back to its owner)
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

/* commit(data, data_len) : inject the bytes as a %soak to the %wisp vane,
**   which routes them to this wisp's owner agent. The app owns the format.
*/
m3ApiRawFunction(_wisp_im_commit)
{
  u3_wisp* wis_u = (u3_wisp*)m3_GetUserData(runtime);
  m3ApiGetArg(uint32_t, dt_off)
  m3ApiGetArg(int32_t,  dt_len)

  c3_w dn_w = (dt_len < 0) ? 0 : (c3_w)dt_len;
  u3_noun data = u3i_bytes(dn_w, (c3_y*)_mem + dt_off);

  //  [%soak name data]  -> vane %w
  u3_noun card = u3nt(u3i_string("soak"), u3i_string(wis_u->nam_c), data);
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
  m3_LinkRawFunction(mod_u, "wisp", "scry",       "i(iiii)",  &_wisp_im_scry);
  m3_LinkRawFunction(mod_u, "wisp", "mouse_x",    "f()",      &_wisp_im_mouse_x);
  m3_LinkRawFunction(mod_u, "wisp", "mouse_y",    "f()",      &_wisp_im_mouse_y);
  m3_LinkRawFunction(mod_u, "wisp", "click",      "i()",      &_wisp_im_click);
  m3_LinkRawFunction(mod_u, "wisp", "commit",     "v(ii)",    &_wisp_im_commit);
  m3_LinkRawFunction(mod_u, "wisp", "feed",       "i(ii)",    &_wisp_im_feed);
  m3_LinkRawFunction(mod_u, "wisp", "tick_in",    "v(i)",     &_wisp_im_tick_in);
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
  //  the timer is armed on %spawn (and re-armed by the module's tick_in)
  car_u->liv_o = c3y;
}

/* _wisp_io_kick(): handle %spawn / %kill effects from the %wisp vane.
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
      if ( c3y == u3r_sing(tag, u3i_string("spawn")) ) {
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
