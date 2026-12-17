#pragma once

// badge.h: the typed C API of Solana OS apps (docs/C_API.md). It wraps the few
// imports of badge_abi.h, which work on the Lua API (docs/LUA_API.md) through a
// checked stack, so every function here is one Lua API call and means what the
// Lua reference says. Include this one file.
//
// Conventions
//   - Indices count from 0 (LEDs 0..7, list rows, results); Lua's count from 1.
//   - Status: 0 for done, BADGE_ERR (-1) for refused or failed, with the
//     reason in badge_error() until the next failure. Constructors return a
//     handle whose .ref is 0 on failure.
//   - Strings come back in buffers you pass: at most cap - 1 bytes and a NUL.
//     Functions return the full length, so a result >= cap says it was cut.
//   - Tables you send are JSON text (json_push() decodes it on the badge), or
//     built on the stack (badge_new_table(), badge_set_*).
//   - Tables you get stay on the stack as a badge_val, valid until the
//     callback returns; read documented fields with the typed helpers, the
//     rest with badge_field_*() or json_encode().
//   - Callbacks are a function pointer and a void *user. Waiting callbacks
//     take a slot each of BADGE_CALLBACKS (64): one-shot ones free theirs when
//     they run, timers on timer_cancel(), lists and links on ui_obj_remove(),
//     sockets and links after their close event. A NULL callback is allowed
//     (the call still happens; nothing runs when it answers).
//   - Every wrapper leaves the stack as it found it, except the *_push()
//     functions, which leave exactly one value for you to pop.
//
// Why a header and not a library: there's nothing to build or link, an app
// pays only for what it calls (everything is static inline, and the linker
// drops the rest), and the little shared state (the error text, the callback
// slots) is declared weak, so all of an app's files share one copy.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "badge_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BADGE_ERR (-1)
#define BADGE_CALLBACKS 64

// ============================================================================
// Colours, keys, sizes
// ============================================================================

// A colour argument is 0xRRGGBB (a fixed colour) or a theme colour, which
// follows the Dark/Light theme. In option structs 0 means "the default": use
// COL_BLACK there for black. COL_NONE means "no colour" where the Lua API
// takes none (ui_canvas_clear: see-through; a palette entry: see-through).
#define COL_TEXT 0x80000000u
#define COL_DIM 0x80000001u
#define COL_BG 0x80000002u
#define COL_PANEL 0x80000003u
#define COL_BORDER 0x80000004u
#define COL_PURPLE 0x80000005u
#define COL_GREEN 0x80000006u
#define COL_PINK 0x80000007u
#define COL_LPURPLE 0x80000008u
#define COL_BLUE 0x80000009u
#define COL_AQUA 0x8000000Au
#define COL_LIME 0x8000000Bu
#define COL_YELLOW 0x8000000Cu
#define COL_ORANGE 0x8000000Du
#define COL_BLACK 0x01000000u
#define COL_NONE 0xFFFFFFFFu

#define RGB(r, g, b) ((((uint32_t)(r) & 0xFF) << 16) | (((uint32_t)(g) & 0xFF) << 8) | ((uint32_t)(b) & 0xFF))
// A pixel for sos_blit()/ui_canvas_blit(): RGB565, as the screen stores it.
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xFF) >> 3)))
#define RGB565_HEX(hex) RGB565(((hex) >> 16) & 0xFF, ((hex) >> 8) & 0xFF, (hex) & 0xFF)
// The same pixel big-endian, the screen's own byte order (ui_frame with UI_FRAME_BE).
#define RGB565_BE(px) ((uint16_t)((((px) & 0xFF) << 8) | (((px) >> 8) & 0xFF)))

// on_key()'s keys and sys_keys()'s bits.
#define KEY_UP SOS_KEY_UP
#define KEY_DOWN SOS_KEY_DOWN
#define KEY_LEFT SOS_KEY_LEFT
#define KEY_RIGHT SOS_KEY_RIGHT
#define KEY_SELECT SOS_KEY_SELECT
#define KEY_BACK SOS_KEY_BACK // CANCEL
#define KEY_HELD(keys, k) (((keys) >> (k)) & 1u)

static inline const char *key_name(int32_t k)
{
    static const char *const names[] = {"up", "down", "left", "right", "select", "back"};
    return k >= 0 && k <= 5 ? names[k] : "?";
}

#define UI_W 320 // the app area below the status bar
#define UI_H 218
#define UI_FULL_W 320 // the app area of an app with "fullscreen": true in app.json: the whole display
#define UI_FULL_H 240
#define LED_COUNT 8 // 0..5 across the top, 6..7 on the right edge

// ============================================================================
// Handles and stack values
// ============================================================================

// An object the badge keeps for the app (a label, a canvas, a socket, ...).
// {0} is none.
typedef struct {
    int32_t ref;
} badge_obj;
typedef badge_obj ui_obj;    // label, rect, bar, gradient, list, QR, image, canvas, animation
typedef badge_obj ui_img;    // pixels from ui_load()
typedef badge_obj ble_link;  // ble_connect()
typedef badge_obj ws_socket; // ws_open()

// A value on the current stack frame (an absolute index), valid until the
// function that got it returns: a callback's argument, a field you pushed.
typedef struct {
    int32_t idx;
} badge_val;

// A run of bytes (solana_pda seeds).
typedef struct {
    const void *p;
    uint32_t len;
} badge_bytes;

// ============================================================================
// Internals (badge__*: not part of the API)
// ============================================================================

__attribute__((weak)) char badge__err[160];
__attribute__((weak)) char badge__buf[4100]; // the data of the event being delivered (ws, ble)
__attribute__((weak)) char badge__line[516]; // fs_lines' line

typedef void (*badge__fnptr)(void);
typedef struct {
    badge__fnptr fn;
    void *user;
    int32_t tag;   // timer id, or the ref of the object it belongs to
    uint16_t gen;  // bumped on every reuse, so a stale call is ignored
    uint8_t used;
    uint8_t flags; // BADGE__ONCE, BADGE__TIMER, BADGE__OWNED, BADGE__CLOSE
} badge__slot;
__attribute__((weak)) badge__slot badge__slots[BADGE_CALLBACKS];
__attribute__((weak)) int32_t badge__scan_tok; // the running ble scan's callback (token + 1)

enum { BADGE__ONCE = 1, BADGE__TIMER = 2, BADGE__OWNED = 4, BADGE__CLOSE = 8 };

static inline uint32_t badge__len(const char *s)
{
    return s ? (uint32_t)strlen(s) : 0;
}

// sos_push_str of a NUL-terminated string (nil for NULL).
static inline void sos_push_cstr(const char *s)
{
    if (s) {
        sos_push_str(s, badge__len(s));
    } else {
        sos_push_nil();
    }
}

static inline void badge__seterr(const char *s)
{
    uint32_t n = badge__len(s);
    if (n >= sizeof badge__err) {
        n = sizeof badge__err - 1;
    }
    memcpy(badge__err, s, n);
    badge__err[n] = 0;
}

// Pushes the API function (or value) at a dotted name: "ui.label".
static inline int32_t badge__fn(const char *path)
{
    return sos_global(path, badge__len(path));
}

// Calls the function below its nargs arguments. 0 with nres values pushed, or
// BADGE_ERR with nothing pushed and the error kept for badge_error().
static inline int badge__call(int32_t nargs, int32_t nres)
{
    if (sos_call(nargs, nres) == 0) {
        return 0;
    }
    sos_to_str(-1, badge__err, sizeof badge__err);
    sos_pop(1);
    return BADGE_ERR;
}

// For actions: a function that answers nothing, true, or nil plus a reason.
// 0, or BADGE_ERR with the reason. Pushes nothing.
static inline int badge__call_ok(int32_t nargs)
{
    if (badge__call(nargs, 2)) {
        return BADGE_ERR;
    }
    int failed = !sos_to_bool(-2) && sos_type(-1) == SOS_STR;
    if (failed) {
        sos_to_str(-1, badge__err, sizeof badge__err);
    }
    sos_pop(2);
    return failed ? BADGE_ERR : 0;
}

// For constructors: keeps the one result as an object.
static inline badge_obj badge__call_obj(int32_t nargs)
{
    badge_obj o = {0};
    if (badge__call(nargs, 2)) {
        return o;
    }
    if (sos_type(-2) <= SOS_NIL) {
        if (sos_type(-1) == SOS_STR) {
            sos_to_str(-1, badge__err, sizeof badge__err);
        } else {
            badge__seterr("no object");
        }
        sos_pop(2);
        return o;
    }
    sos_pop(1);
    o.ref = sos_ref();
    return o;
}

// For readers: the one result as an integer (dflt when it isn't a number).
static inline int32_t badge__call_int(int32_t nargs, int32_t dflt)
{
    if (badge__call(nargs, 1)) {
        return dflt;
    }
    int32_t t = sos_type(-1), v = t == SOS_INT || t == SOS_NUM ? sos_to_int(-1) : dflt;
    sos_pop(1);
    return v;
}

static inline int badge__call_bool(int32_t nargs)
{
    if (badge__call(nargs, 1)) {
        return 0;
    }
    int v = sos_to_bool(-1);
    sos_pop(1);
    return v;
}

// The one result as a string: its length, or BADGE_ERR (buf "") when it
// isn't one (with the second result, a reason, as the error).
static inline int32_t badge__call_str(int32_t nargs, char *buf, uint32_t cap)
{
    if (cap) {
        buf[0] = 0;
    }
    if (badge__call(nargs, 2)) {
        return BADGE_ERR;
    }
    int32_t n = BADGE_ERR;
    if (sos_type(-2) == SOS_STR) {
        n = (int32_t)sos_to_str(-2, buf, cap);
    } else if (sos_type(-1) == SOS_STR) {
        sos_to_str(-1, badge__err, sizeof badge__err);
    } else {
        badge__seterr("nil");
    }
    sos_pop(2);
    return n;
}

// Pushes obj's method `name`, then obj (self): add the arguments, then
// badge__call(1 + nargs, ...).
static inline int badge__method(badge_obj o, const char *name)
{
    if (!o.ref) {
        badge__seterr("no object");
        return BADGE_ERR;
    }
    sos_push_ref(o.ref);
    sos_get(-1, name, badge__len(name));
    sos_remove(-2);
    sos_push_ref(o.ref);
    return 0;
}

static inline void badge__push_color(uint32_t c)
{
    static const char *const theme[] = {"text", "dim", "bg", "panel", "border", "purple", "green",
                                        "pink", "lpurple", "blue", "aqua", "lime", "yellow", "orange"};
    if ((c & 0x80000000u) && (c & 0xFF) < 14) {
        sos_push_str(theme[c & 0xFF], badge__len(theme[c & 0xFF]));
    } else {
        sos_push_int((int32_t)(c & 0xFFFFFF));
    }
}

static inline void badge__push_bytes(const void *p, uint32_t n)
{
    sos_push_str((const char *)p, n);
}

// Field setters for the table on top of the stack (it stays there).
static inline void badge__set(const char *k)
{
    sos_set(-2, k, badge__len(k));
}
static inline void badge__seti(const char *k, int32_t v)
{
    sos_push_int(v);
    badge__set(k);
}
static inline void badge__setb(const char *k, int v)
{
    sos_push_bool(v);
    badge__set(k);
}
static inline void badge__sets(const char *k, const char *v)
{
    if (v) {
        sos_push_cstr(v);
        badge__set(k);
    }
}
static inline void badge__setc(const char *k, uint32_t c) // 0: leave the default
{
    if (c) {
        badge__push_color(c);
        badge__set(k);
    }
}

// A table of strings (an array) on top of the stack.
static inline void badge__push_strings(const char *const *s, int n)
{
    sos_new_table();
    for (int i = 0; i < n; i++) {
        sos_push_cstr(s[i]);
        sos_seti(-2, i + 1);
    }
}

// --- callback slots ---------------------------------------------------------

// Takes a slot for fn/user and returns its token (what the badge hands back
// as ud), or 0 when all are taken.
static inline uint32_t badge__slot_new(badge__fnptr fn, void *user, uint8_t flags)
{
    for (uint32_t i = 0; i < BADGE_CALLBACKS; i++) {
        badge__slot *s = &badge__slots[i];
        if (!s->used) {
            s->used = 1;
            s->gen++;
            s->fn = fn;
            s->user = user;
            s->tag = 0;
            s->flags = flags;
            return (uint32_t)s->gen << 8 | (i + 1);
        }
    }
    badge__seterr("badge.h: more than 64 callbacks waiting");
    return 0;
}

static inline badge__slot *badge__slot_at(uint32_t tok)
{
    uint32_t i = (tok & 0xFF) - 1;
    if (i >= BADGE_CALLBACKS || !badge__slots[i].used || badge__slots[i].gen != (uint16_t)(tok >> 8)) {
        return NULL;
    }
    return &badge__slots[i];
}

static inline void badge__slot_free(uint32_t tok)
{
    badge__slot *s = badge__slot_at(tok);
    if (s) {
        s->used = 0;
    }
}

// Frees every slot that belongs to an object (a list's on_select, a link's events).
static inline void badge__slots_free_owned(int32_t ref)
{
    for (int i = 0; i < BADGE_CALLBACKS; i++) {
        if (badge__slots[i].used && (badge__slots[i].flags & BADGE__OWNED) && badge__slots[i].tag == ref) {
            badge__slots[i].used = 0;
        }
    }
}

// The trampoline's first step: the slot's fn/user, freeing a one-shot slot.
// 0 when the slot is stale (its callback was cancelled) or the callback NULL:
// do nothing then.
static inline int badge__slot_take(void *ud, badge__fnptr *fn, void **user)
{
    uint32_t tok = (uint32_t)(uintptr_t)ud;
    badge__slot *s = badge__slot_at(tok);
    if (!s) {
        return 0;
    }
    *fn = s->fn;
    *user = s->user;
    if (s->flags & BADGE__ONCE) {
        s->used = 0;
    }
    return *fn != NULL; // a NULL callback: nothing to run
}

// Pushes a function value that runs trampoline tr for fn/user. Returns the
// token, or 0 (nothing pushed) when no slot is free.
static inline uint32_t badge__push_cb(sos_fn tr, badge__fnptr fn, void *user, uint8_t flags)
{
    uint32_t tok = badge__slot_new(fn, user, flags);
    if (tok) {
        sos_push_fn(tr, (void *)(uintptr_t)tok);
    }
    return tok;
}

// Copies the string argument at idx into buf (NULL when it isn't a string).
static inline const char *badge__argstr(int32_t idx, char *buf, uint32_t cap, uint32_t *len)
{
    if (sos_type(idx) != SOS_STR) {
        if (len) {
            *len = 0;
        }
        return NULL;
    }
    uint32_t n = sos_to_str(idx, buf, cap);
    if (len) {
        *len = n < cap ? n : cap - 1;
    }
    return buf;
}

// ============================================================================
// The stack: values, fields, JSON
// ============================================================================

static inline const char *badge_error(void)
{
    return badge__err;
}

static inline badge_val badge_arg(int32_t n) // a callback's argument n (1-based, as the frame)
{
    badge_val v = {n};
    return v;
}
static inline badge_val badge_top(void) // the value on top of the stack
{
    badge_val v = {sos_top()};
    return v;
}
static inline void badge_pop(int32_t n)
{
    sos_pop(n);
}

static inline int32_t badge_type(badge_val v)
{
    return v.idx > 0 ? sos_type(v.idx) : SOS_NONE;
}
static inline int32_t badge_int(badge_val v)
{
    return v.idx > 0 ? sos_to_int(v.idx) : 0;
}
static inline float badge_num(badge_val v)
{
    return v.idx > 0 ? sos_to_num(v.idx) : 0;
}
static inline int badge_bool(badge_val v)
{
    return v.idx > 0 ? sos_to_bool(v.idx) : 0;
}
static inline int32_t badge_str(badge_val v, char *buf, uint32_t cap) // BADGE_ERR if not a string
{
    if (cap) {
        buf[0] = 0;
    }
    return badge_type(v) == SOS_STR ? (int32_t)sos_to_str(v.idx, buf, cap) : BADGE_ERR;
}
static inline uint32_t badge_len(badge_val v) // a string's bytes, a list's length
{
    return v.idx > 0 ? sos_len(v.idx) : 0;
}

// Pushes t[key] / t[i] (i from 0) and returns it as a value: pop it when done.
static inline badge_val badge_push_field(badge_val t, const char *key)
{
    sos_get(t.idx, key, badge__len(key));
    return badge_top();
}
static inline badge_val badge_push_index(badge_val t, int32_t i)
{
    sos_geti(t.idx, i + 1);
    return badge_top();
}

static inline int32_t badge_field_type(badge_val t, const char *key)
{
    int32_t ty = sos_get(t.idx, key, badge__len(key));
    sos_pop(1);
    return ty;
}
static inline int32_t badge_field_int(badge_val t, const char *key, int32_t dflt)
{
    int32_t ty = sos_get(t.idx, key, badge__len(key));
    int32_t v = ty == SOS_INT || ty == SOS_NUM ? sos_to_int(-1) : dflt;
    sos_pop(1);
    return v;
}
static inline float badge_field_num(badge_val t, const char *key, float dflt)
{
    int32_t ty = sos_get(t.idx, key, badge__len(key));
    float v = ty == SOS_INT || ty == SOS_NUM ? sos_to_num(-1) : dflt;
    sos_pop(1);
    return v;
}
static inline int badge_field_bool(badge_val t, const char *key) // nil and false: 0
{
    sos_get(t.idx, key, badge__len(key));
    int v = sos_to_bool(-1);
    sos_pop(1);
    return v;
}
static inline int32_t badge_field_str(badge_val t, const char *key, char *buf, uint32_t cap)
{
    badge_val f = badge_push_field(t, key);
    int32_t n = badge_str(f, buf, cap);
    sos_pop(1);
    return n;
}

// Building tables: badge_new_table() pushes one; badge_set_*() set its fields
// (it stays on top); then pass it (it is the argument) or pop it.
static inline void badge_new_table(void)
{
    sos_new_table();
}
static inline void badge_set_int(const char *key, int32_t v)
{
    badge__seti(key, v);
}
static inline void badge_set_num(const char *key, float v)
{
    sos_push_num(v);
    badge__set(key);
}
static inline void badge_set_bool(const char *key, int v)
{
    badge__setb(key, v);
}
static inline void badge_set_str(const char *key, const char *v)
{
    sos_push_cstr(v);
    badge__set(key);
}
static inline void badge_set_bytes(const char *key, const void *p, uint32_t n)
{
    badge__push_bytes(p, n);
    badge__set(key);
}

// json.decode(text), pushed: 0, or BADGE_ERR with nothing pushed (bad JSON).
static inline int json_push(const char *text)
{
    badge__fn("json.decode");
    sos_push_cstr(text);
    if (badge__call(1, 2)) {
        return BADGE_ERR;
    }
    if (sos_type(-2) == SOS_NIL && sos_type(-1) == SOS_STR) {
        sos_to_str(-1, badge__err, sizeof badge__err);
        sos_pop(2);
        return BADGE_ERR;
    }
    sos_pop(1);
    return 0;
}

// json.encode of the value on top of the stack, which it pops: the text's
// length, or BADGE_ERR.
static inline int32_t badge__encode_top(char *buf, uint32_t cap)
{
    badge__fn("json.encode"); // [v f]
    sos_push_value(-2);       // [v f v]
    int32_t n = badge__call_str(1, buf, cap);
    sos_pop(1);
    return n;
}

// json.encode(v) into buf: its length, or BADGE_ERR.
static inline int32_t json_encode(badge_val v, char *buf, uint32_t cap)
{
    sos_push_value(v.idx);
    return badge__encode_top(buf, cap);
}
static inline int32_t badge_field_json(badge_val t, const char *key, char *buf, uint32_t cap)
{
    sos_get(t.idx, key, badge__len(key));
    return badge__encode_top(buf, cap);
}

// A line on the serial console, as Lua's print (no printf needed).
static inline void badge_print(const char *s)
{
    sos_log(s, badge__len(s));
}
// Stops the app with this message on the error screen.
static inline void badge_fail(const char *msg)
{
    sos_fail(msg, badge__len(msg));
}

// ============================================================================
// Generic callbacks
// ============================================================================

// cb(ok, result) of the Lua API's server calls: err is NULL and result the
// value, or err the reason ("offline", "denied", ...).
typedef void (*badge_result_fn)(void *user, badge_val result, const char *err);

static inline int32_t badge__tr_result(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    (void)nargs;
    if (sos_to_bool(1)) {
        ((badge_result_fn)fn)(user, badge_arg(2), NULL);
    } else {
        char err[160];
        if (!badge__argstr(2, err, sizeof err, NULL)) {
            badge__seterr("failed");
            memcpy(err, badge__err, sizeof err);
        }
        badge_val none = {0};
        ((badge_result_fn)fn)(user, none, err);
    }
    return 0;
}

// Calls the API function already pushed, with nargs arguments pushed, plus a
// result callback: 0 or BADGE_ERR.
static inline int badge__call_with_cb(int32_t nargs, sos_fn tr, badge__fnptr fn, void *user)
{
    uint32_t tok = badge__push_cb(tr, fn, user, BADGE__ONCE);
    if (!tok) {
        sos_pop(nargs + 1);
        return BADGE_ERR;
    }
    if (badge__call_ok(nargs + 1)) {
        badge__slot_free(tok);
        return BADGE_ERR;
    }
    return 0;
}

// ============================================================================
// ui
// ============================================================================

enum { UI_LEFT = 0, UI_CENTER = 1, UI_RIGHT = 2 };

typedef struct {
    int size;       // 12, 14 (default), 20, 32; 12 is always mono
    uint32_t color; // default COL_TEXT
    int mono;
    int w;          // width, for align
    int align;      // UI_LEFT, UI_CENTER, UI_RIGHT (needs w)
} ui_label_opts;

typedef struct {
    uint32_t color;  // default COL_PANEL
    int radius;
    uint32_t border; // a 1 px border of this colour (0: none)
} ui_rect_opts;

typedef struct {
    const char *title, *sub, *right;
} ui_row;

typedef void (*ui_select_fn)(void *user, int index);
typedef void (*ui_confirm_fn)(void *user, int yes);
typedef void (*ui_input_fn)(void *user, const char *text); // NULL: cancelled

static inline int ui_bg(uint32_t color)
{
    badge__fn("ui.bg");
    badge__push_color(color);
    return badge__call_ok(1);
}

static inline ui_obj ui_label(int x, int y, const char *text, const ui_label_opts *o)
{
    static const char *const align[] = {"left", "center", "right"};
    badge__fn("ui.label");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_cstr(text ? text : "");
    sos_new_table();
    if (o) {
        if (o->size) {
            badge__seti("size", o->size);
        }
        badge__setc("color", o->color);
        if (o->mono) {
            badge__setb("mono", 1);
        }
        if (o->w) {
            badge__seti("w", o->w);
        }
        if (o->align > 0 && o->align <= 2) {
            badge__sets("align", align[o->align]);
        }
    }
    return badge__call_obj(4);
}

static inline int ui_label_text(ui_obj l, const char *text)
{
    if (badge__method(l, "text")) {
        return BADGE_ERR;
    }
    sos_push_cstr(text ? text : "");
    return badge__call_ok(2);
}

static inline int ui_label_color(ui_obj l, uint32_t color)
{
    if (badge__method(l, "color")) {
        return BADGE_ERR;
    }
    badge__push_color(color);
    return badge__call_ok(2);
}

static inline ui_obj ui_rect(int x, int y, int w, int h, const ui_rect_opts *o)
{
    badge__fn("ui.rect");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    sos_new_table();
    if (o) {
        badge__setc("color", o->color);
        if (o->radius) {
            badge__seti("radius", o->radius);
        }
        badge__setc("border", o->border);
    }
    return badge__call_obj(5);
}

static inline int ui_rect_size(ui_obj r, int w, int h)
{
    if (badge__method(r, "size")) {
        return BADGE_ERR;
    }
    sos_push_int(w);
    sos_push_int(h);
    return badge__call_ok(3);
}

static inline int ui_rect_color(ui_obj r, uint32_t color)
{
    return ui_label_color(r, color); // the same method
}

static inline ui_obj ui_bar(int x, int y, int w, int h, int value)
{
    badge__fn("ui.bar");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    sos_push_int(value);
    return badge__call_obj(5);
}

static inline int ui_bar_set(ui_obj b, int value) // 0..100
{
    if (badge__method(b, "set")) {
        return BADGE_ERR;
    }
    sos_push_int(value);
    return badge__call_ok(2);
}

static inline ui_obj ui_gradient(int x, int y, int w, int h)
{
    badge__fn("ui.gradient");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    return badge__call_obj(4);
}

// --- any object --------------------------------------------------------------

static inline int ui_obj_pos(ui_obj o, int x, int y)
{
    if (badge__method(o, "pos")) {
        return BADGE_ERR;
    }
    sos_push_int(x);
    sos_push_int(y);
    return badge__call_ok(3);
}

static inline int ui_obj_show(ui_obj o, int show)
{
    if (badge__method(o, "show")) {
        return BADGE_ERR;
    }
    sos_push_bool(show);
    return badge__call_ok(2);
}

// Forgets a handle without removing anything (an image from ui_load, a link
// or socket you no longer need to reach). Frees its callbacks' slots.
static inline void badge_obj_free(badge_obj *o)
{
    if (o->ref) {
        badge__slots_free_owned(o->ref);
        sos_unref(o->ref);
        o->ref = 0;
    }
}

// Removes the object from the screen and frees the handle (o becomes {0}).
static inline int ui_obj_remove(ui_obj *o)
{
    if (badge__method(*o, "remove")) {
        return BADGE_ERR;
    }
    int r = badge__call_ok(1);
    badge_obj_free(o);
    return r;
}

// --- lists ---------------------------------------------------------------------

static inline int32_t badge__tr_select(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (badge__slot_take(ud, &fn, &user)) {
        ((ui_select_fn)fn)(user, sos_to_int(1) - 1);
    }
    return 0;
}

static inline void badge__push_rows(const ui_row *rows, int n)
{
    sos_new_table();
    for (int i = 0; i < n; i++) {
        sos_new_table();
        badge__sets("title", rows[i].title);
        badge__sets("sub", rows[i].sub);
        badge__sets("right", rows[i].right);
        sos_seti(-2, i + 1);
    }
}

// ui.list with the items table already pushed above the function, x, y, w, h.
static inline ui_obj badge__list(ui_select_fn on_select, void *user)
{
    ui_obj l = {0};
    uint32_t tok = 0;
    sos_new_table();
    if (on_select) {
        tok = badge__push_cb(badge__tr_select, (badge__fnptr)on_select, user, BADGE__OWNED);
        if (!tok) {
            sos_pop(7);
            return l;
        }
        badge__set("on_select");
    }
    l = badge__call_obj(6);
    badge__slot *s = tok ? badge__slot_at(tok) : NULL;
    if (s && l.ref) {
        s->tag = l.ref;
    } else if (tok) {
        badge__slot_free(tok);
    }
    return l;
}

// A list of one-line items; on_select(user, index) on SELECT (may be NULL).
// The list takes UP/DOWN. Rows are 36 px.
static inline ui_obj ui_list(int x, int y, int w, int h, const char *const *items, int n, ui_select_fn on_select,
                             void *user)
{
    badge__fn("ui.list");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    badge__push_strings(items, n);
    return badge__list(on_select, user);
}

// A list of rows with a title, a second line and a right-hand text.
static inline ui_obj ui_list_rows(int x, int y, int w, int h, const ui_row *rows, int n, ui_select_fn on_select,
                                  void *user)
{
    badge__fn("ui.list");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    badge__push_rows(rows, n);
    return badge__list(on_select, user);
}

static inline int ui_list_items(ui_obj list, const char *const *items, int n)
{
    if (badge__method(list, "items")) {
        return BADGE_ERR;
    }
    badge__push_strings(items, n);
    return badge__call_ok(2);
}

static inline int ui_list_set_rows(ui_obj list, const ui_row *rows, int n)
{
    if (badge__method(list, "items")) {
        return BADGE_ERR;
    }
    badge__push_rows(rows, n);
    return badge__call_ok(2);
}

static inline int ui_list_selected(ui_obj list) // the row, or -1
{
    if (badge__method(list, "selected")) {
        return BADGE_ERR;
    }
    return badge__call_int(1, 0) - 1;
}

static inline int ui_list_select(ui_obj list, int index)
{
    if (badge__method(list, "select")) {
        return BADGE_ERR;
    }
    sos_push_int(index + 1);
    return badge__call_ok(2);
}

// --- QR codes, hints, dialogs ---------------------------------------------------

// Black on white, size x size px (25..218), text <= 256 bytes. One at a time.
static inline ui_obj ui_qr(int x, int y, int size, const char *text)
{
    badge__fn("ui.qr");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(size);
    sos_push_cstr(text);
    return badge__call_obj(4);
}

static inline int ui_qr_text(ui_obj q, const char *text)
{
    return ui_label_text(q, text); // the same method name
}

// The app area's size now: UI_W x UI_H, or UI_FULL_W x UI_FULL_H when app.json says "fullscreen": true.
static inline int ui_width(void)
{
    badge__fn("ui.W");
    int v = sos_to_int(-1);
    sos_pop(1);
    return v;
}

static inline int ui_height(void)
{
    badge__fn("ui.H");
    int v = sos_to_int(-1);
    sos_pop(1);
    return v;
}

static inline int ui_hint(const char *text) // pinned to the bottom (16 px)
{
    badge__fn("ui.hint");
    sos_push_cstr(text);
    return badge__call_ok(1);
}

static inline int ui_toast(const char *text)
{
    badge__fn("ui.toast");
    sos_push_cstr(text);
    return badge__call_ok(1);
}

static inline int32_t badge__tr_confirm(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (badge__slot_take(ud, &fn, &user)) {
        ((ui_confirm_fn)fn)(user, sos_to_bool(1));
    }
    return 0;
}

// A modal question: SELECT = yes, CANCEL = no.
static inline int ui_confirm(const char *text, ui_confirm_fn cb, void *user)
{
    badge__fn("ui.confirm");
    sos_push_cstr(text);
    return badge__call_with_cb(1, badge__tr_confirm, (badge__fnptr)cb, user);
}

static inline int32_t badge__tr_input(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (badge__slot_take(ud, &fn, &user)) {
        char text[260];
        ((ui_input_fn)fn)(user, badge__argstr(1, text, sizeof text, NULL));
    }
    return 0;
}

// The d-pad keyboard: cb(user, text), text NULL when cancelled.
static inline int ui_input(const char *prompt, int maxlen, ui_input_fn cb, void *user)
{
    badge__fn("ui.input");
    sos_push_cstr(prompt);
    sos_push_int(maxlen);
    return badge__call_with_cb(2, badge__tr_input, (badge__fnptr)cb, user);
}

// Removes every object. Handles you still hold point at nothing: free them
// with badge_obj_free().
static inline int ui_clear(void)
{
    badge__fn("ui.clear");
    return badge__call_ok(0);
}

// --- images ----------------------------------------------------------------------

// A pixel-art palette entry: character ch is colour (COL_NONE: see-through).
typedef struct {
    char ch;
    uint32_t color;
} ui_pal;

static inline void badge__push_palette(const ui_pal *pal, int n)
{
    sos_new_table();
    for (int i = 0; i < n; i++) {
        if (pal[i].color == COL_NONE) {
            sos_push_bool(0);
        } else {
            badge__push_color(pal[i].color);
        }
        sos_set(-2, &pal[i].ch, 1);
    }
}

// An image's options: {scale = s, palette = ...}.
static inline void badge__push_img_opts(int scale, const ui_pal *pal, int npal)
{
    sos_new_table();
    if (scale) {
        badge__seti("scale", scale);
    }
    if (pal && npal) {
        badge__push_palette(pal, npal);
        badge__set("palette");
    }
}

// Loads a bundled PNG or GIF (its first frame) once, to show or draw often.
static inline ui_img ui_load(const char *path)
{
    badge__fn("ui.load");
    sos_push_cstr(path);
    return badge__call_obj(1);
}

// Loads pixel art: one character per pixel ("..pp..", LUA_API.md "Images").
static inline ui_img ui_load_rows(const char *const *rows, int n, const ui_pal *pal, int npal)
{
    badge__fn("ui.load");
    badge__push_strings(rows, n);
    badge__push_img_opts(0, pal, npal);
    return badge__call_obj(2);
}

static inline int ui_img_size(ui_img img, int *w, int *h)
{
    if (badge__method(img, "size") || badge__call(1, 2)) {
        return BADGE_ERR;
    }
    if (w) {
        *w = sos_to_int(-2);
    }
    if (h) {
        *h = sos_to_int(-1);
    }
    sos_pop(2);
    return 0;
}

// ui.image(x, y, <source>, {scale}) with the source pushed above x, y.
static inline ui_obj badge__image(int scale, const ui_pal *pal, int npal)
{
    badge__push_img_opts(scale, pal, npal);
    return badge__call_obj(4);
}

static inline ui_obj ui_image(int x, int y, const char *path, int scale) // scale 0: 1
{
    badge__fn("ui.image");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_cstr(path);
    return badge__image(scale, NULL, 0);
}

static inline ui_obj ui_image_of(int x, int y, ui_img img, int scale)
{
    badge__fn("ui.image");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_ref(img.ref);
    return badge__image(scale, NULL, 0);
}

static inline ui_obj ui_image_rows(int x, int y, const char *const *rows, int n, const ui_pal *pal, int npal,
                                   int scale)
{
    badge__fn("ui.image");
    sos_push_int(x);
    sos_push_int(y);
    badge__push_strings(rows, n);
    return badge__image(scale, pal, npal);
}

static inline int ui_image_set(ui_obj o, const char *path)
{
    if (badge__method(o, "set")) {
        return BADGE_ERR;
    }
    sos_push_cstr(path);
    return badge__call_ok(2);
}

static inline int ui_image_set_img(ui_obj o, ui_img img)
{
    if (badge__method(o, "set")) {
        return BADGE_ERR;
    }
    sos_push_ref(img.ref);
    return badge__call_ok(2);
}

static inline int ui_image_scale(ui_obj o, int scale) // 1..16; animations too
{
    if (badge__method(o, "scale")) {
        return BADGE_ERR;
    }
    sos_push_int(scale);
    return badge__call_ok(2);
}

// --- canvas ------------------------------------------------------------------------

// w x h pixels shown at scale (0: 1), filled with color (0: see-through).
static inline ui_obj ui_canvas(int x, int y, int w, int h, int scale, uint32_t color)
{
    badge__fn("ui.canvas");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    sos_new_table();
    if (scale) {
        badge__seti("scale", scale);
    }
    badge__setc("color", color);
    return badge__call_obj(5);
}

static inline int ui_canvas_clear(ui_obj c, uint32_t color) // COL_NONE: see-through
{
    if (badge__method(c, "clear")) {
        return BADGE_ERR;
    }
    if (color == COL_NONE) {
        return badge__call_ok(1);
    }
    badge__push_color(color);
    return badge__call_ok(2);
}

static inline int ui_canvas_pixel(ui_obj c, int x, int y, uint32_t color)
{
    if (badge__method(c, "pixel")) {
        return BADGE_ERR;
    }
    sos_push_int(x);
    sos_push_int(y);
    badge__push_color(color);
    return badge__call_ok(4);
}

static inline int ui_canvas_rect(ui_obj c, int x, int y, int w, int h, uint32_t color) // filled
{
    if (badge__method(c, "rect")) {
        return BADGE_ERR;
    }
    sos_push_int(x);
    sos_push_int(y);
    sos_push_int(w);
    sos_push_int(h);
    badge__push_color(color);
    return badge__call_ok(6);
}

static inline int ui_canvas_line(ui_obj c, int x1, int y1, int x2, int y2, uint32_t color)
{
    if (badge__method(c, "line")) {
        return BADGE_ERR;
    }
    sos_push_int(x1);
    sos_push_int(y1);
    sos_push_int(x2);
    sos_push_int(y2);
    badge__push_color(color);
    return badge__call_ok(6);
}

// Stamps an image; its see-through pixels leave the canvas as it was.
static inline int ui_canvas_image(ui_obj c, ui_img img, int x, int y)
{
    if (badge__method(c, "image")) {
        return BADGE_ERR;
    }
    sos_push_ref(img.ref);
    sos_push_int(x);
    sos_push_int(y);
    return badge__call_ok(4);
}

static inline int ui_canvas_image_path(ui_obj c, const char *path, int x, int y)
{
    if (badge__method(c, "image")) {
        return BADGE_ERR;
    }
    sos_push_cstr(path);
    sos_push_int(x);
    sos_push_int(y);
    return badge__call_ok(4);
}

// 0xRRGGBB, or -1 where it's see-through or outside.
static inline int32_t ui_canvas_get(ui_obj c, int x, int y)
{
    if (badge__method(c, "get")) {
        return -1;
    }
    sos_push_int(x);
    sos_push_int(y);
    return badge__call_int(3, -1);
}

// A whole frame straight to the screen, past the UI (sos_frame): w x h RGB565
// pixels scaled to dw x dh at (x, y) of the app area. UI_FRAME_BE: the pixels
// are big-endian (RGB565_BE()), which lets an unscaled frame in a 64-byte-aligned
// buffer go to the screen without a copy. 1 shown, 0 hidden (a dialog or the
// badge's panel is over the app), BADGE_ERR outside the app area.
#define UI_FRAME_BE SOS_FRAME_BE
static inline int ui_frame(const uint16_t *px, int w, int h, int x, int y, int dw, int dh, int flags)
{
    int32_t r = sos_frame(px, w, h, x, y, dw, dh, (uint32_t)flags);
    if (r < 0) {
        badge__seterr("the frame is outside the app area");
        return BADGE_ERR;
    }
    return r;
}

// w x h RGB565 pixels from your memory onto the canvas at (x, y), clipped:
// the fast way to draw a whole frame (sos_blit). 0, or BADGE_ERR.
static inline int ui_canvas_blit(ui_obj c, const uint16_t *px, int x, int y, int w, int h)
{
    if (!c.ref) {
        badge__seterr("no object");
        return BADGE_ERR;
    }
    sos_push_ref(c.ref);
    int32_t r = sos_blit(-1, px, x, y, w, h);
    sos_pop(1);
    if (r) {
        badge__seterr("not a canvas");
        return BADGE_ERR;
    }
    return 0;
}

// --- animations ----------------------------------------------------------------------

enum { UI_LOOP_FILE = 0, UI_LOOP_FOREVER = -1, UI_LOOP_ONCE = -2 }; // or a number of times

typedef struct {
    int scale; // 0: 1
    int loop;  // UI_LOOP_FILE (what the GIF says), UI_LOOP_FOREVER, UI_LOOP_ONCE, or n > 0
} ui_anim_opts;

// A bundled GIF, playing.
static inline ui_obj ui_anim(int x, int y, const char *path, const ui_anim_opts *o)
{
    badge__fn("ui.anim");
    sos_push_int(x);
    sos_push_int(y);
    sos_push_cstr(path);
    sos_new_table();
    if (o && o->scale) {
        badge__seti("scale", o->scale);
    }
    if (o && o->loop == UI_LOOP_FOREVER) {
        badge__setb("loop", 1);
    } else if (o && o->loop == UI_LOOP_ONCE) {
        badge__setb("loop", 0);
    } else if (o && o->loop > 0) {
        badge__seti("loop", o->loop);
    }
    return badge__call_obj(4);
}

static inline int ui_anim_play(ui_obj a) // after the end it starts over
{
    return badge__method(a, "play") ? BADGE_ERR : badge__call_ok(1);
}
static inline int ui_anim_stop(ui_obj a)
{
    return badge__method(a, "stop") ? BADGE_ERR : badge__call_ok(1);
}
static inline int ui_anim_playing(ui_obj a)
{
    return badge__method(a, "playing") ? 0 : badge__call_bool(1);
}

// ============================================================================
// led (permission "led")
// ============================================================================

static inline int led_set(int i, int r, int g, int b) // i 0..7; 0..255 each, scaled to the badge's cap
{
    badge__fn("led.set");
    sos_push_int(i + 1);
    sos_push_int(r);
    sos_push_int(g);
    sos_push_int(b);
    return badge__call_ok(4);
}

static inline int led_hex(int i, uint32_t hex)
{
    badge__fn("led.hex");
    sos_push_int(i + 1);
    sos_push_int((int32_t)(hex & 0xFFFFFF));
    return badge__call_ok(2);
}

static inline int led_fill(int r, int g, int b)
{
    badge__fn("led.fill");
    sos_push_int(r);
    sos_push_int(g);
    sos_push_int(b);
    return badge__call_ok(3);
}

static inline int led_off(void)
{
    badge__fn("led.off");
    return badge__call_ok(0);
}

// ============================================================================
// audio (permission "audio", Solana OS 2.2.0; docs/LUA_API.md "audio")
// ============================================================================
//
// Synth and sampler voices on the headphone jack of a badge with the optional
// TLV320DAC3100 DAC. These wrap the Lua `audio` module call for call. Without the
// DAC audio_available() is 0 and every other call does nothing. Handles (synth,
// bank, note) are small integers, errors are BADGE_ERR (< 0); a song is an object.
// Channels are 0..15, notes and velocities 0..127, delays milliseconds from the call.

typedef badge_obj audio_song; // audio_song_load()

typedef struct {
    float attack_ms, decay_ms, sustain, release_ms; // sustain 0..1
} audio_adsr;

typedef enum { AUDIO_FILTER_LOWPASS = 0, AUDIO_FILTER_TILT = 1 } audio_filter_mode;

typedef struct {
    float cutoff, res, env; // 0..1 (env -1..1): the resonant low-pass
    // Added after the first release of this struct: zero leaves the default.
    audio_filter_mode mode; // AUDIO_FILTER_TILT: one control, -1 low-pass .. 0 bypass .. +1 high-pass
    float tilt;             // -1..1, with AUDIO_FILTER_TILT
    float key_track;        // 0..1: the cutoff follows the note
} audio_filter;

typedef struct {
    float rate, vibrato, tremolo, cutoff, delay_ms; // Hz, semitones, 0..1, 0..1, ms
    float phase;                                    // degrees 0..360: where the LFO starts at each note
} audio_lfo;

// Two-operator FM: a sine at ratio * the note's frequency modulates the voice's wave.
typedef struct {
    float ratio;      // 1.05..10 (0: the default, 1.05)
    float depth;      // 0..1 (0: off)
    const char *mode; // "free" (default) or "harmony": ratio snaps to a harmonic interval
} audio_fm;

// What a zero field, or a NULL pointer, leaves at the engine's default.
typedef struct {
    const char *wave;           // "sine" "pulse" "saw" "triangle" "noise" (default "sine")
    const char *noise;          // with wave "noise": "white" "pink" "brown" "metallic" "digital"
    float pw;                   // pulse width 0.05..0.95
    int voices;                 // 0 no cap, 1 mono, 2..16 a cap
    int legato;                 // with voices 1: keep the envelope running
    const audio_adsr *adsr;
    const audio_filter *filter;
    const audio_lfo *lfo;
    float volume;               // 0..2 (0: 1)
    float pan;                  // -1..1
    float detune;               // cents
    float portamento;           // ms
    // Added after the first release of this struct: zero / NULL leaves the default.
    int reserve;                // voices of its channel that other channels may not take
    int bits;                   // bit crusher: 4, 8, 12 (16 and 0: off)
    int echo;                   // one repeat of every note, this many ticks later (0: off)
    const audio_fm *fm;
    int balance;                // attack/decay balance -8..8 (0: as set): attack + decay keeps its total, negative = sharper attack
    float damping;              // low-pass on each note 0..1 (0: off, the default): softens square and saw edges
} audio_synth_opts;

// One sample of a bank: a mono WAV (PCM 8/16 bit or IMA ADPCM) bundled with the app.
typedef struct {
    const char *file;           // "smp/kick.wav"
    int root;                   // the note it sounds at
    int key_lo, key_hi;         // the notes it answers (both 0: just root)
    const audio_adsr *adsr;     // NULL: the engine's default
    int loop_start, loop_end;   // sustain loop in frames (both 0: none)
} audio_sample;

typedef struct {
    float cpu, peak_cpu; // % of the core the mixer uses
    int32_t underruns, dropped_events, voices_active, pool_used, pool_free;
    int32_t rate, channels, stale, ignored, latency;
    int running, dac_awake;
    // Added after the first release of this struct (0 on a badge whose firmware lacks them):
    int32_t ramps_dropped, tl_rejected, tl_late, timeline_free, timeline_size, voices_stolen, echo_dropped,
        clipped;
    int transport_running;
} audio_stats_t;

typedef struct {
    int32_t ppqn, beat, bar; // ticks: a bar is ppqn * beats (default: 960, 960, 3840)
    float bpm;
} audio_grid_t;

static inline int audio_available(void) // 1 when a DAC answered at boot
{
    badge__fn("audio.available");
    return badge__call_bool(0);
}

// Optional, before making anything: 22050, 32000 (default) or 48000; 1 or 2 channels.
static inline int audio_init(int rate, int channels)
{
    badge__fn("audio.init");
    sos_new_table();
    badge__seti("rate", rate);
    badge__seti("channels", channels);
    return badge__call_ok(1);
}

static inline int audio_reset(void) // forget everything made and stop; audio_init may then change the format
{
    badge__fn("audio.reset");
    return badge__call_ok(0);
}

static inline void badge__push_audio_adsr(const char *k, const audio_adsr *a)
{
    if (a) {
        sos_new_table();
        sos_push_num(a->attack_ms);
        sos_seti(-2, 1);
        sos_push_num(a->decay_ms);
        sos_seti(-2, 2);
        sos_push_num(a->sustain);
        sos_seti(-2, 3);
        sos_push_num(a->release_ms);
        sos_seti(-2, 4);
        badge__set(k);
    }
}

static inline void badge__setn(const char *k, float v) // a number field, left out when 0
{
    if (v != 0.0f) {
        badge_set_num(k, v);
    }
}

// A constructor that answers a number: that, or nil and a reason (BADGE_ERR, the reason kept).
static inline int badge__call_handle(int32_t nargs)
{
    if (badge__call(nargs, 2)) {
        return BADGE_ERR;
    }
    int h = BADGE_ERR;
    if (sos_type(-2) == SOS_INT || sos_type(-2) == SOS_NUM) {
        h = sos_to_int(-2);
    } else if (sos_type(-1) == SOS_STR) {
        sos_to_str(-1, badge__err, sizeof badge__err);
    } else {
        badge__seterr("failed");
    }
    sos_pop(2);
    return h;
}

// Pushes the table audio.synth / audio.synth_set / audio.configure take for o (NULL: empty).
static inline void badge__push_audio_synth(const audio_synth_opts *o)
{
    sos_new_table();
    if (!o) {
        return;
    }
    badge__sets("wave", o->wave);
    badge__sets("noise", o->noise);
    badge__setn("pw", o->pw);
    if (o->voices) {
        badge__seti("voices", o->voices);
    }
    if (o->legato) {
        badge__setb("legato", 1);
    }
    if (o->reserve) {
        badge__seti("reserve", o->reserve);
    }
    if (o->bits) {
        badge__seti("bits", o->bits);
    }
    if (o->echo) {
        badge__seti("echo", o->echo);
    }
    if (o->balance) {
        badge__seti("balance", o->balance);
    }
    if (o->damping > 0) {
        badge_set_num("damping", o->damping);
    }
    badge__push_audio_adsr("adsr", o->adsr);
    if (o->filter) {
        sos_new_table();
        badge_set_num("cutoff", o->filter->cutoff);
        badge_set_num("res", o->filter->res);
        badge_set_num("env", o->filter->env);
        if (o->filter->mode == AUDIO_FILTER_TILT) {
            badge__sets("mode", "tilt");
        }
        badge__setn("tilt", o->filter->tilt);
        badge__setn("key_track", o->filter->key_track);
        badge__set("filter");
    }
    if (o->lfo) {
        sos_new_table();
        badge_set_num("rate", o->lfo->rate);
        badge_set_num("vibrato", o->lfo->vibrato);
        badge_set_num("tremolo", o->lfo->tremolo);
        badge_set_num("cutoff", o->lfo->cutoff);
        badge_set_num("delay", o->lfo->delay_ms);
        badge__setn("phase", o->lfo->phase);
        badge__set("lfo");
    }
    if (o->fm) {
        sos_new_table();
        badge_set_num("ratio", o->fm->ratio);
        badge_set_num("depth", o->fm->depth);
        if (o->fm->mode) {
            badge_set_str("mode", o->fm->mode);
        }
        badge__set("fm");
    }
    badge__setn("volume", o->volume);
    badge__setn("pan", o->pan);
    badge__setn("detune", o->detune);
    badge__setn("portamento", o->portamento);
}

// A synth patch: its handle, or BADGE_ERR.
static inline int audio_synth_new(const audio_synth_opts *o)
{
    badge__fn("audio.synth");
    badge__push_audio_synth(o);
    return badge__call_handle(1);
}

// New settings for a synth: notes started afterwards use them.
static inline int audio_synth_set(int synth, const audio_synth_opts *o)
{
    badge__fn("audio.synth_set");
    sos_push_int(synth);
    badge__push_audio_synth(o);
    return badge__call_ok(2);
}

static inline void badge__push_audio_sample(const audio_sample *s)
{
    sos_new_table();
    badge__sets("file", s->file);
    badge__seti("root", s->root);
    if (s->key_lo || s->key_hi) {
        sos_new_table();
        sos_push_int(s->key_lo);
        sos_seti(-2, 1);
        sos_push_int(s->key_hi);
        sos_seti(-2, 2);
        badge__set("keys");
    }
    badge__push_audio_adsr("adsr", s->adsr);
    if (s->loop_start || s->loop_end) {
        sos_new_table();
        sos_push_int(s->loop_start);
        sos_seti(-2, 1);
        sos_push_int(s->loop_end);
        sos_seti(-2, 2);
        badge__set("loop");
    }
}

// A bank of n samples (1 or more): its handle, or BADGE_ERR with the reason (badge_error()).
static inline int audio_bank_new(const audio_sample *s, int n)
{
    badge__fn("audio.bank");
    sos_new_table();
    for (int i = 0; i < n; i++) {
        badge__push_audio_sample(&s[i]);
        sos_seti(-2, i + 1);
    }
    return badge__call_handle(1);
}

static inline int audio_bank_add(int bank, const audio_sample *s)
{
    badge__fn("audio.bank_add");
    sos_push_int(bank);
    badge__push_audio_sample(s);
    return badge__call_ok(2);
}

static inline int audio_assign(int channel, int synth_or_bank) // a channel plays one; unassigned: silent
{
    badge__fn("audio.assign");
    sos_push_int(channel);
    sos_push_int(synth_or_bank);
    return badge__call_ok(2);
}

// Starts a note: its handle (>= 0x40000000), or BADGE_ERR when the event queue is full.
static inline int32_t audio_note_on(int channel, int note, int velocity, int delay_ms)
{
    badge__fn("audio.note_on");
    sos_push_int(channel);
    sos_push_int(note);
    sos_push_int(velocity);
    sos_push_int(delay_ms);
    return badge__call_int(4, BADGE_ERR);
}

static inline int audio_note_off(int32_t handle, int delay_ms) // by the handle audio_note_on gave
{
    badge__fn("audio.note_off");
    sos_push_int(handle);
    sos_push_int(delay_ms);
    return badge__call_ok(2);
}

static inline int audio_note_off_ch(int channel, int note, int delay_ms) // by channel and note
{
    badge__fn("audio.note_off");
    sos_push_int(channel);
    sos_push_int(note);
    sos_push_int(delay_ms);
    return badge__call_ok(3);
}

static inline int audio_cc(int channel, int controller, int value, int delay_ms) // 74 cutoff, 10 pan, 7 volume, ...
{
    badge__fn("audio.cc");
    sos_push_int(channel);
    sos_push_int(controller);
    sos_push_int(value);
    sos_push_int(delay_ms);
    return badge__call_ok(4);
}

static inline int audio_bend(int channel, float amount) // -1..1 of the bend range (2 semitones)
{
    badge__fn("audio.bend");
    sos_push_int(channel);
    sos_push_num(amount);
    return badge__call_ok(2);
}

// One parameter of the whole channel: "cutoff" "resonance" "volume" "pan" ... (docs/LUA_API.md).
static inline int audio_param(int channel, const char *name, float value, int delay_ms)
{
    badge__fn("audio.param");
    sos_push_int(channel);
    sos_push_cstr(name);
    sos_push_num(value);
    sos_push_int(delay_ms);
    return badge__call_ok(4);
}

static inline int audio_note_param(int32_t handle, const char *name, float value, int delay_ms) // one note
{
    badge__fn("audio.note_param");
    sos_push_int(handle);
    sos_push_cstr(name);
    sos_push_num(value);
    sos_push_int(delay_ms);
    return badge__call_ok(4);
}

static inline int audio_note_ramp(int32_t handle, const char *name, float value, int ms) // a sweep the mixer computes
{
    badge__fn("audio.note_ramp");
    sos_push_int(handle);
    sos_push_cstr(name);
    sos_push_num(value);
    sos_push_int(ms);
    return badge__call_ok(4);
}

static inline int audio_note_bend(int32_t handle, float semitones) // this note only
{
    badge__fn("audio.note_bend");
    sos_push_int(handle);
    sos_push_num(semitones);
    return badge__call_ok(2);
}

static inline int audio_all_off(int kill) // release every voice (kill: a 2 ms fade instead of the release)
{
    badge__fn("audio.all_off");
    sos_push_bool(kill);
    return badge__call_ok(1);
}

static inline int audio_volume(float v) // the app's volume 0..1, under the Settings volume
{
    badge__fn("audio.volume");
    sos_push_num(v);
    return badge__call_ok(1);
}

// A bundled Standard MIDI File (format 0 or 1): its object, or {0} with the reason in badge_error().
static inline audio_song audio_song_load(const char *path)
{
    badge__fn("audio.song");
    sos_push_cstr(path);
    return badge__call_obj(1);
}

// Plays from the start or where it paused. tempo 1.0 is the file's own; quant "now" starts at once.
static inline int audio_song_play(audio_song s, int loop, float tempo)
{
    if (badge__method(s, "play")) {
        return BADGE_ERR;
    }
    sos_new_table();
    badge__setb("loop", loop);
    badge_set_num("tempo", tempo > 0.0f ? tempo : 1.0f);
    badge__sets("quant", "now");
    return badge__call_ok(2);
}

static inline int audio_song_pause(audio_song s)
{
    if (badge__method(s, "pause")) {
        return BADGE_ERR;
    }
    return badge__call_ok(1);
}

static inline int audio_song_stop(audio_song s) // and back to the start
{
    if (badge__method(s, "stop")) {
        return BADGE_ERR;
    }
    return badge__call_ok(1);
}

// Stops one channel (0..15) at once: its notes release; -1 stops all of them, the song and delayed events.
static inline int audio_stop(int channel)
{
    badge__fn("audio.stop");
    sos_new_table();
    if (channel < 0) {
        badge__sets("channel", "all");
    } else {
        badge__seti("channel", channel);
    }
    return badge__call_ok(1);
}

// The tick clock (docs/LUA_API.md "Clock, grid and timelines").
static inline int audio_transport(float bpm, int ppqn, int beats) // 0 leaves ppqn or beats as they are (default 960 ppqn)
{
    badge__fn("audio.transport");
    sos_new_table();
    badge_set_num("bpm", bpm);
    if (ppqn) {
        badge__seti("ppqn", ppqn);
    }
    if (beats) {
        badge__seti("beats", beats);
    }
    return badge__call_ok(1);
}

static inline int audio_grid(audio_grid_t *g)
{
    badge__fn("audio.grid");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = {sos_top()};
    g->ppqn = badge_field_int(t, "ppqn", 0);
    g->beat = badge_field_int(t, "beat", 0);
    g->bar = badge_field_int(t, "bar", 0);
    g->bpm = badge_field_num(t, "bpm", 0);
    sos_pop(1);
    return 0;
}

static inline int32_t audio_clock(void) // the tick being rendered now
{
    badge__fn("audio.clock");
    return badge__call_int(0, 0);
}

static inline int32_t audio_heard(void) // the tick at the jack now: for lights and displays
{
    badge__fn("audio.heard");
    return badge__call_int(0, 0);
}

static inline int audio_stats(audio_stats_t *s)
{
    badge__fn("audio.stats");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = {sos_top()};
    s->cpu = badge_field_num(t, "cpu", 0);
    s->peak_cpu = badge_field_num(t, "peak_cpu", 0);
    s->underruns = badge_field_int(t, "underruns", 0);
    s->dropped_events = badge_field_int(t, "dropped_events", 0);
    s->voices_active = badge_field_int(t, "voices_active", 0);
    s->pool_used = badge_field_int(t, "pool_used", 0);
    s->pool_free = badge_field_int(t, "pool_free", 0);
    s->rate = badge_field_int(t, "rate", 0);
    s->channels = badge_field_int(t, "channels", 0);
    s->stale = badge_field_int(t, "stale", 0);
    s->ignored = badge_field_int(t, "ignored", 0);
    s->latency = badge_field_int(t, "latency", 0);
    s->running = badge_field_bool(t, "running");
    s->dac_awake = badge_field_bool(t, "dac_awake");
    s->ramps_dropped = badge_field_int(t, "ramps_dropped", 0);
    s->tl_rejected = badge_field_int(t, "tl_rejected", 0);
    s->tl_late = badge_field_int(t, "tl_late", 0);
    s->timeline_free = badge_field_int(t, "timeline_free", 0);
    s->timeline_size = badge_field_int(t, "timeline_size", 0);
    s->voices_stolen = badge_field_int(t, "voices_stolen", 0);
    s->echo_dropped = badge_field_int(t, "echo_dropped", 0);
    s->clipped = badge_field_int(t, "clipped", 0);
    s->transport_running = badge_field_bool(t, "transport_running");
    sos_pop(1);
    return 0;
}

// ----------------------------------------------------------------------------
// audio recording (needs the "audio" and "files" permissions; docs/LUA_API.md "Recording")
// ----------------------------------------------------------------------------
// What the mixer renders, to a 16 bit WAV in the app's rec/ folder on the microSD card.
// Only the app on the screen records (not its service). audio_record_start() replaces a
// file of the same name; opts->replace also deletes every file there starting with it.

typedef enum { AUDIO_REC_PRIO_RECORDING = 0, AUDIO_REC_PRIO_PLAYBACK = 1 } audio_record_priority;
// Why a recording ended (audio_record_status_t.reason).
typedef enum {
    AUDIO_REC_NONE = 0, AUDIO_REC_USER, AUDIO_REC_CARD_FULL, AUDIO_REC_IO_ERROR, AUDIO_REC_STALLED, AUDIO_REC_SIZE
} audio_record_reason;

typedef struct {
    int channels;                     // 1 mono, 2 stereo, 0: as the engine renders
    audio_record_priority priority;   // when the writer can't keep up: RECORDING keeps the file whole (the sound may stutter), PLAYBACK keeps the sound smooth (the file gets silence for the lost blocks)
    int limit_pct;                    // stop when the card is this full, 1..100; 0: 90
    int ring_kb;                      // 0: the firmware's default
    const char *replace;              // NULL: only a file called name is replaced
} audio_record_opts;

typedef struct {
    int active;                       // recording now
    audio_record_reason reason;       // why the last recording ended (AUDIO_REC_NONE while active)
    int32_t channels, rate;
    int32_t bytes, ms;                // written to the card so far, and as time
    int32_t dropped_blocks;           // 256-frame blocks left out of the file (PLAYBACK priority)
    int32_t stalls, stall_ms;         // times the sound waited for the card, and for how long (RECORDING priority)
    int32_t ring_used, card_used;     // percent
} audio_record_status_t;

static inline int audio_record_start(const char *name, const audio_record_opts *o)
{
    badge__fn("audio.record_start");
    sos_push_cstr(name);
    if (o) {
        sos_new_table();
        if (o->channels) {
            badge__seti("channels", o->channels);
        }
        badge__sets("priority", o->priority == AUDIO_REC_PRIO_PLAYBACK ? "playback" : "recording");
        if (o->limit_pct) {
            badge__seti("limit", o->limit_pct);
        }
        if (o->ring_kb) {
            badge__seti("ring_kb", o->ring_kb);
        }
        if (o->replace && o->replace[0]) {
            badge__sets("replace", o->replace);
        }
        return badge__call_ok(2);
    }
    return badge__call_ok(1);
}

static inline void badge__read_record_status(badge_val t, audio_record_status_t *s)
{
    char why[16] = "";
    badge_field_str(t, "reason", why, sizeof why);
    s->active = badge_field_bool(t, "active");
    s->reason = !strcmp(why, "user") ? AUDIO_REC_USER : !strcmp(why, "card_full") ? AUDIO_REC_CARD_FULL
              : !strcmp(why, "io_error") ? AUDIO_REC_IO_ERROR : !strcmp(why, "stalled") ? AUDIO_REC_STALLED
              : !strcmp(why, "size") ? AUDIO_REC_SIZE : AUDIO_REC_NONE;
    s->channels = badge_field_int(t, "channels", 0);
    s->rate = badge_field_int(t, "rate", 0);
    s->bytes = badge_field_int(t, "bytes", 0);
    s->ms = badge_field_int(t, "ms", 0);
    s->dropped_blocks = badge_field_int(t, "dropped_blocks", 0);
    s->stalls = badge_field_int(t, "stalls", 0);
    s->stall_ms = badge_field_int(t, "stall_ms", 0);
    s->ring_used = badge_field_int(t, "ring_used", 0);
    s->card_used = badge_field_int(t, "card_used", 0);
}

// Ends the recording and closes the file; out (may be NULL) gets the final figures. Also after a
// recording that ended by itself: it frees what that one still held. BADGE_ERR: there was none.
static inline int audio_record_stop(audio_record_status_t *out)
{
    badge__fn("audio.record_stop");
    if (badge__call(0, 2)) {
        return BADGE_ERR;
    }
    if (sos_type(-2) != SOS_TABLE) {
        if (sos_type(-1) == SOS_STR) {
            sos_to_str(-1, badge__err, sizeof badge__err);
        }
        sos_pop(2);
        return BADGE_ERR;
    }
    sos_pop(1);
    if (out) {
        badge_val t = {sos_top()};
        badge__read_record_status(t, out);
    }
    sos_pop(1);
    return 0;
}

// Poll it (a few times a second) while recording: active turns 0 when the recording ended by
// itself, and reason says why (AUDIO_REC_CARD_FULL: the card reached the limit).
static inline int audio_record_status(audio_record_status_t *out)
{
    badge__fn("audio.record_status");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = {sos_top()};
    badge__read_record_status(t, out);
    sos_pop(1);
    return 0;
}

// ----------------------------------------------------------------------------
// audio: the rest of the module. Everything below wraps the Lua call of the same
// name (docs/LUA_API.md "audio" has the behaviour and limits). The functions marked
// "after 2.5.1" need a firmware newer than 2.5.1 (the audio engine features of the
// next release); the calls above them work from 2.2.0. Nothing here changes SOS_ABI:
// they are all sos_global("audio.*") calls, like the calls above.
// ----------------------------------------------------------------------------

// The names the engine's parameters go by. audio_param_name() gives the string that
// audio_param(), audio_note_param() and audio_note_ramp() take; the functions and
// timeline items below take the enum itself.
typedef enum {
    AUDIO_PARAM_VOLUME,
    AUDIO_PARAM_PAN,
    AUDIO_PARAM_CUTOFF,
    AUDIO_PARAM_RESONANCE,
    AUDIO_PARAM_ATTACK,
    AUDIO_PARAM_DECAY,
    AUDIO_PARAM_SUSTAIN,
    AUDIO_PARAM_RELEASE,
    AUDIO_PARAM_VIBRATO_RATE,
    AUDIO_PARAM_VIBRATO_DEPTH,
    AUDIO_PARAM_VIBRATO_DELAY,
    AUDIO_PARAM_TREMOLO_DEPTH,
    AUDIO_PARAM_PULSE_WIDTH,
    AUDIO_PARAM_DETUNE,
    AUDIO_PARAM_FILTER_ENV,
    AUDIO_PARAM_PORTAMENTO,
    AUDIO_PARAM_FM_RATIO,
    AUDIO_PARAM_FM_DEPTH,
    AUDIO_PARAM_TILT,
    AUDIO_PARAM_LFO_PHASE,
    AUDIO_PARAM_BITS,
    AUDIO_PARAM_ECHO,
    AUDIO_PARAM_BALANCE,
    AUDIO_PARAM_DAMPING,
    AUDIO_PARAM_COUNT
} audio_param_t;

static inline const char *audio_param_name(audio_param_t p)
{
    static const char *const names[AUDIO_PARAM_COUNT] = {
        "volume",       "pan",           "cutoff",         "resonance",  "attack",   "decay",
        "sustain",      "release",       "vibrato_rate",   "vibrato_depth", "vibrato_delay", "tremolo_depth",
        "pulse_width",  "detune",        "filter_env",     "portamento", "fm_ratio", "fm_depth",
        "tilt",         "lfo_phase",     "bits",           "echo",       "balance",
        "damping"};
    return (unsigned)p < AUDIO_PARAM_COUNT ? names[p] : "";
}

// audio_synth_opts.wave and .noise, by name: .wave = audio_wave_name(AUDIO_WAVE_SAW).
typedef enum {
    AUDIO_WAVE_SINE,
    AUDIO_WAVE_PULSE,
    AUDIO_WAVE_SAW,
    AUDIO_WAVE_TRIANGLE,
    AUDIO_WAVE_NOISE,
    AUDIO_WAVE_SQUARE // a pulse at width 0.5
} audio_wave;

typedef enum {
    AUDIO_NOISE_WHITE,
    AUDIO_NOISE_PINK,
    AUDIO_NOISE_BROWN,
    AUDIO_NOISE_METALLIC, // with a short envelope: hats and cymbals
    AUDIO_NOISE_DIGITAL   // the 8-bit consoles' "periodic" noise
} audio_noise;

static inline const char *audio_wave_name(audio_wave w)
{
    static const char *const names[] = {"sine", "pulse", "saw", "triangle", "noise", "square"};
    return (unsigned)w < 6 ? names[w] : "sine";
}

static inline const char *audio_noise_name(audio_noise n)
{
    static const char *const names[] = {"white", "pink", "brown", "metallic", "digital"};
    return (unsigned)n < 5 ? names[n] : "white";
}

// Controller numbers for audio_cc() and AUDIO_ITEM_CC.
enum {
    AUDIO_CC_MODULATION = 1, // vibrato depth
    AUDIO_CC_PORTAMENTO_TIME = 5,
    AUDIO_CC_VOLUME = 7,
    AUDIO_CC_PAN = 10,
    AUDIO_CC_EXPRESSION = 11,
    AUDIO_CC_SUSTAIN_PEDAL = 64,
    AUDIO_CC_PORTAMENTO = 65,
    AUDIO_CC_SOSTENUTO = 66,
    AUDIO_CC_SOFT = 67,
    AUDIO_CC_LEGATO = 68,
    AUDIO_CC_SAMPLE_LAYER = 70,
    AUDIO_CC_RESONANCE = 71,
    AUDIO_CC_RELEASE = 72,
    AUDIO_CC_ATTACK = 73,
    AUDIO_CC_CUTOFF = 74,
    AUDIO_CC_DECAY = 75,
    AUDIO_CC_VIBRATO_RATE = 76,
    AUDIO_CC_VIBRATO_DEPTH = 77,
    AUDIO_CC_VIBRATO_DELAY = 78,
    AUDIO_CC_TREMOLO = 92,
    AUDIO_CC_DETUNE = 94,
    AUDIO_CC_ALL_SOUND_OFF = 120,
    AUDIO_CC_RESET = 121,
    AUDIO_CC_ALL_NOTES_OFF = 123
};

// The LSB audio_nrpn() takes (the MSB is always 1).
enum {
    AUDIO_NRPN_WAVE = 0,
    AUDIO_NRPN_PULSE_WIDTH = 1,        // percent
    AUDIO_NRPN_FILTER_ENV = 2,         // percent
    AUDIO_NRPN_KEY_TRACK = 3,          // percent
    AUDIO_NRPN_VIBRATO_RATE = 4,       // 1/100 Hz
    AUDIO_NRPN_LFO_TARGETS = 5,
    AUDIO_NRPN_SUSTAIN = 6,            // percent
    AUDIO_NRPN_FILTER_ON = 7,          // 2 selects the tilt filter
    AUDIO_NRPN_SAMPLE_LOOP = 8,
    AUDIO_NRPN_SAMPLE_FINE = 9,        // 8192 + cents
    AUDIO_NRPN_NOISE = 10,             // an audio_noise
    AUDIO_NRPN_FM_RATIO = 11,          // 1/100
    AUDIO_NRPN_FM_DEPTH = 12,          // percent
    AUDIO_NRPN_TILT = 13,              // 8192 + percent
    AUDIO_NRPN_LFO_PHASE = 14,         // degrees
    AUDIO_NRPN_BITS = 15,
    AUDIO_NRPN_ECHO = 16,              // ticks
    AUDIO_NRPN_VIBRATO_RATE_FINE = 17  // 1/10 Hz, up to 500 Hz
};

// The number audio_rpn() takes.
enum { AUDIO_RPN_BEND_RANGE = 0, AUDIO_RPN_FINE_TUNING = 1, AUDIO_RPN_COARSE_TUNING = 2 };

// ---- live events not wrapped above ------------------------------------------

// A parameter and its value: a note's own bundle, or a timeline note's params.
typedef struct {
    audio_param_t param;
    float value;
} audio_param_value;

// audio_note_on() with up to 8 parameters that apply from the note's first sample (on top of
// the synth and the channel): a handle, or BADGE_ERR.
static inline int32_t audio_note_on_with(int channel, int note, int velocity, int delay_ms,
                                         const audio_param_value *params, int n)
{
    badge__fn("audio.note_on");
    sos_push_int(channel);
    sos_push_int(note);
    sos_push_int(velocity);
    sos_push_int(delay_ms);
    sos_new_table();
    for (int i = 0; i < n; i++) {
        badge_set_num(audio_param_name(params[i].param), params[i].value);
    }
    return badge__call_int(5, BADGE_ERR);
}

// n notes (1..24) at once, or each strum_ms after the one before. Their handles go to
// handles[n] (0 for a note that could not start; NULL: not wanted). Returns n, or BADGE_ERR.
static inline int audio_chord(int channel, const int *notes, int n, int velocity, int delay_ms, int strum_ms,
                              int32_t *handles)
{
    badge__fn("audio.chord");
    sos_push_int(channel);
    sos_new_table();
    for (int i = 0; i < n; i++) {
        sos_push_int(notes[i]);
        sos_seti(-2, i + 1);
    }
    sos_push_int(velocity);
    sos_push_int(delay_ms);
    sos_push_int(strum_ms);
    if (badge__call(5, 2)) {
        return BADGE_ERR;
    }
    if (sos_type(-2) != SOS_TABLE) {
        if (sos_type(-1) == SOS_STR) {
            sos_to_str(-1, badge__err, sizeof badge__err);
        } else {
            badge__seterr("failed");
        }
        sos_pop(2);
        return BADGE_ERR;
    }
    for (int i = 0; i < n; i++) {
        int32_t ty = sos_geti(-2, i + 1);
        if (handles) {
            handles[i] = ty == SOS_INT || ty == SOS_NUM ? sos_to_int(-1) : 0;
        }
        sos_pop(1);
    }
    sos_pop(2);
    return n;
}

// Releases a chord's notes (the handles audio_chord gave; 0 entries are skipped).
static inline int audio_chord_off(const int32_t *handles, int n, int delay_ms)
{
    badge__fn("audio.note_off");
    sos_new_table();
    for (int i = 0; i < n; i++) {
        if (handles[i]) {
            sos_push_int(handles[i]);
        } else {
            sos_push_bool(0);
        }
        sos_seti(-2, i + 1);
    }
    sos_push_int(delay_ms);
    return badge__call_ok(2);
}

static inline int audio_pressure(int channel, float amount, int delay_ms) // channel aftertouch 0..1
{
    badge__fn("audio.pressure");
    sos_push_int(channel);
    sos_push_num(amount);
    sos_push_int(delay_ms);
    return badge__call_ok(3);
}

static inline int audio_note_pressure(int32_t handle, float amount, int delay_ms) // polyphonic aftertouch
{
    badge__fn("audio.note_pressure");
    sos_push_int(handle);
    sos_push_num(amount);
    sos_push_int(delay_ms);
    return badge__call_ok(3);
}

static inline int audio_midi(int status, int data1, int data2, int delay_ms) // a raw message: 0x90 | channel, ...
{
    badge__fn("audio.midi");
    sos_push_int(status);
    sos_push_int(data1);
    sos_push_int(data2);
    sos_push_int(delay_ms);
    return badge__call_ok(4);
}

// What a program change (in a song or on a timeline) selects: program number -> synth or bank handle.
static inline int audio_program(int bank_msb, int program, int synth_or_bank)
{
    badge__fn("audio.program");
    sos_push_int(bank_msb);
    sos_push_int(program);
    sos_push_int(synth_or_bank);
    return badge__call_ok(3);
}

static inline int audio_nrpn(int channel, int lsb, int value) // AUDIO_NRPN_*; value 0..16383
{
    badge__fn("audio.nrpn");
    sos_push_int(channel);
    sos_push_int(lsb);
    sos_push_int(value);
    return badge__call_ok(3);
}

static inline int audio_rpn(int channel, int rpn, int value) // AUDIO_RPN_*
{
    badge__fn("audio.rpn");
    sos_push_int(channel);
    sos_push_int(rpn);
    sos_push_int(value);
    return badge__call_ok(3);
}

// Makes controller `cc` move a parameter of the channel between lo and hi.
static inline int audio_map_cc(int channel, int cc, audio_param_t param, float lo, float hi)
{
    badge__fn("audio.map_cc");
    sos_push_int(channel);
    sos_push_int(cc);
    sos_push_cstr(audio_param_name(param));
    sos_push_num(lo);
    sos_push_num(hi);
    return badge__call_ok(5);
}

// What channel pressure moves, and how far (0..1 of the parameter's range).
static inline int audio_pressure_target(int channel, audio_param_t param, float amount)
{
    badge__fn("audio.pressure_target");
    sos_push_int(channel);
    sos_push_cstr(audio_param_name(param));
    sos_push_num(amount);
    return badge__call_ok(3);
}

// MPE: each note gets its own channel from first..last. audio_mpe_off() ends it.
static inline int audio_mpe(int first, int last)
{
    badge__fn("audio.mpe");
    sos_new_table();
    badge__seti("first", first);
    badge__seti("last", last);
    return badge__call_ok(1);
}

static inline int audio_mpe_off(void)
{
    badge__fn("audio.mpe");
    sos_push_bool(0);
    return badge__call_ok(1);
}

// ---- channels: mute, level, configure ---------------------------------------

// A flag apart from the level: the timeline keeps running. After 2.5.1.
static inline int audio_mute(int channel, int muted, int delay_ms)
{
    badge__fn("audio.mute");
    sos_push_int(channel);
    sos_push_bool(muted);
    sos_push_int(delay_ms);
    return badge__call_ok(3);
}

// The channel's level as a slider shows it, 0..1 (the gain is its square), smoothed over 5 ms. After 2.5.1.
static inline int audio_level(int channel, float level, int delay_ms)
{
    badge__fn("audio.level");
    sos_push_int(channel);
    sos_push_num(level);
    sos_push_int(delay_ms);
    return badge__call_ok(3);
}

// One entry of audio_configure(): the channel and the synth it should play.
typedef struct {
    int channel;
    audio_synth_opts synth;
} audio_channel_config;

// New instruments for several channels (1..16) in one atomic step at the start of the next
// block: their sounding notes fade over 2 ms, their controllers reset, the clock and the
// queued items run on. It makes no handles, so call it as often as the patches change. After 2.5.1.
static inline int audio_configure(const audio_channel_config *c, int n)
{
    badge__fn("audio.configure");
    sos_new_table();
    sos_new_table();
    for (int i = 0; i < n; i++) {
        badge__push_audio_synth(&c[i].synth);
        badge__seti("channel", c[i].channel);
        sos_seti(-2, i + 1);
    }
    badge__set("channels");
    return badge__call_ok(1);
}

// ---- the tick clock and the timelines ---------------------------------------

// When an edit or a tempo change takes effect: a tick count (> 0), or one of these. An edit
// lands on the first boundary after the mixer's lock point (one block ahead), and at or after
// the edit's `at`.
typedef int32_t audio_quant;
enum {
    AUDIO_QUANT_NOW = 0,   // the default: the next block
    AUDIO_QUANT_TICK = -1, // the next tick
    AUDIO_QUANT_BEAT = -2,
    AUDIO_QUANT_BAR = -3
};

static inline void badge__setq(const char *k, audio_quant q) // left out for NOW
{
    if (q > 0) {
        badge__seti(k, q);
    } else if (q == AUDIO_QUANT_TICK) {
        badge__sets(k, "tick");
    } else if (q == AUDIO_QUANT_BEAT) {
        badge__sets(k, "beat");
    } else if (q == AUDIO_QUANT_BAR) {
        badge__sets(k, "bar");
    }
}

// A call that answers a tick: that tick, or BADGE_ERR with the reason. `true` (no tick) is 0.
static inline int32_t badge__call_tick(int32_t nargs)
{
    if (badge__call(nargs, 2)) {
        return BADGE_ERR;
    }
    int32_t t = BADGE_ERR, ty = sos_type(-2);
    if (ty == SOS_INT || ty == SOS_NUM) {
        t = sos_to_int(-2);
    } else if (ty == SOS_BOOL && sos_to_bool(-2)) {
        t = 0;
    } else if (sos_type(-1) == SOS_STR) {
        sos_to_str(-1, badge__err, sizeof badge__err);
    } else {
        badge__seterr("failed");
    }
    sos_pop(2);
    return t;
}

typedef enum {
    AUDIO_RUN_KEEP = 0, // leave the transport as it is
    AUDIO_RUN_START,
    AUDIO_RUN_STOP      // freeze the clock and the timelines and release their notes
} audio_run;

typedef struct {
    float bpm;          // 0 keeps the tempo
    int ppqn;           // 24..960; 0 keeps it (a new grid restarts the transport)
    int beats;          // beats to a bar; 0 keeps it
    audio_quant quant;  // when a tempo change applies (NOW keeps the clock continuous)
    audio_run run;
    int reset;          // the playhead to 0 and every timeline cleared, frozen or not
} audio_transport_opts;

// Everything audio.transport{} does in one call, in its order: reset, then tempo, then run.
// Returns the tick a tempo change applies at (0 when there was none), or BADGE_ERR.
// `run` and `reset` need a firmware after 2.5.1.
static inline int32_t audio_transport_set(const audio_transport_opts *o)
{
    badge__fn("audio.transport");
    sos_new_table();
    if (o->bpm > 0.0f) {
        badge_set_num("bpm", o->bpm);
    }
    if (o->ppqn) {
        badge__seti("ppqn", o->ppqn);
    }
    if (o->beats) {
        badge__seti("beats", o->beats);
    }
    badge__setq("quant", o->quant);
    if (o->run != AUDIO_RUN_KEEP) {
        badge__setb("run", o->run == AUDIO_RUN_START);
    }
    if (o->reset) {
        badge__setb("reset", 1);
    }
    return badge__call_tick(1);
}

static inline int audio_transport_run(int run) // freeze (0) or resume (1) the clock; after 2.5.1
{
    audio_transport_opts o = {.run = run ? AUDIO_RUN_START : AUDIO_RUN_STOP};
    return audio_transport_set(&o) < 0 ? BADGE_ERR : 0;
}

static inline int audio_transport_reset(void) // the playhead to 0, timelines cleared; after 2.5.1
{
    audio_transport_opts o = {.reset = 1};
    return audio_transport_set(&o) < 0 ? BADGE_ERR : 0;
}

static inline int32_t audio_tempo(float bpm, audio_quant quant) // the tick it applies at, or BADGE_ERR
{
    audio_transport_opts o = {.bpm = bpm, .quant = quant};
    return audio_transport_set(&o);
}

static inline int audio_transport_stop(void) // the clock back to 0, every timeline cleared
{
    badge__fn("audio.transport_stop");
    return badge__call_ok(0);
}

typedef enum {
    AUDIO_ITEM_NOTE,     // a note, a chord, an arpeggio or a slide
    AUDIO_ITEM_CC,       // controller, value
    AUDIO_ITEM_BEND,     // pitch bend (with ref: semitones, that note only)
    AUDIO_ITEM_PRESSURE, // channel pressure 0..1
    AUDIO_ITEM_PROGRAM,  // select a program (audio_program)
    AUDIO_ITEM_PARAM     // set a parameter of the channel (with ref: of that note)
} audio_item_kind;

typedef enum {
    AUDIO_MODE_CHORD, // all notes at once (the default)
    AUDIO_MODE_ARP,   // one note every `step` ticks, cycling, until the length is up
    AUDIO_MODE_SLIDE  // one voice gliding through the notes, `step` ticks apart
} audio_note_mode;

#define AUDIO_ITEM_NOTES 4   // a note item holds up to 4 notes
#define AUDIO_ITEM_PARAMS 11 // and up to 11 parameters
#define AUDIO_EDIT_ITEMS 256 // an edit holds at most 256 items

// One node of a channel's timeline. Build one with the audio_item_*() functions below, then
// set the optional fields (.mode, .step, .params, .id, .ref) on it.
typedef struct {
    int32_t tick;                    // from the edit's start: audio_insert's returned tick, audio_update's `from`
    audio_item_kind kind;
    int notes[AUDIO_ITEM_NOTES];     // AUDIO_ITEM_NOTE: 1..4 notes
    int n_notes;
    int velocity, length;            // AUDIO_ITEM_NOTE: 0..127, ticks
    audio_note_mode mode;
    int step;                        // ticks, for ARP and SLIDE (0: the length divided by the notes)
    const audio_param_value *params; // AUDIO_ITEM_NOTE: applied from the note's first sample
    int n_params;
    int controller, value;           // CC: controller and value; PROGRAM: value
    float amount;                    // BEND, PRESSURE, PARAM
    audio_param_t param;             // PARAM
    int id;                          // a name (1..255) for this note, inside this edit ...
    int ref;                         // ... and, on an item, the note (id) it applies to
    int split;                       // AUDIO_ITEM_NOTE, 2..15: cut the note into this many equal notes (one note: a retrigger; a list: an arpeggio of exactly this many steps); replaces step (0 and 1: off)
} audio_item;

static inline audio_item audio_item_note(int32_t tick, int note, int velocity, int length)
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_NOTE, .n_notes = 1, .velocity = velocity, .length = length};
    it.notes[0] = note;
    return it;
}

static inline audio_item audio_item_chord(int32_t tick, const int *notes, int n, int velocity, int length)
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_NOTE, .velocity = velocity, .length = length};
    it.n_notes = n > AUDIO_ITEM_NOTES ? AUDIO_ITEM_NOTES : n;
    for (int i = 0; i < it.n_notes; i++) {
        it.notes[i] = notes[i];
    }
    return it;
}

static inline audio_item audio_item_cc(int32_t tick, int controller, int value)
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_CC, .controller = controller, .value = value};
    return it;
}

static inline audio_item audio_item_bend(int32_t tick, float amount) // -1..1 of the range
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_BEND, .amount = amount};
    return it;
}

static inline audio_item audio_item_pressure(int32_t tick, float amount)
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_PRESSURE, .amount = amount};
    return it;
}

static inline audio_item audio_item_program(int32_t tick, int program)
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_PROGRAM, .value = program};
    return it;
}

static inline audio_item audio_item_param(int32_t tick, audio_param_t param, float value)
{
    audio_item it = {.tick = tick, .kind = AUDIO_ITEM_PARAM, .param = param, .amount = value};
    return it;
}

// Options of the timeline edits (all zero: at the next block, no trimming).
typedef struct {
    int32_t at;         // audio_insert: the tick the items' offsets count from (0: the quantised moment)
    audio_quant quant;
    int trim;           // release a note that began before the edit and is still sounding in its range
    int kill;           // audio_timeline_stop: a 2 ms fade instead of the release
    int reset;          // audio_timeline_stop: also reset the channel's controllers
} audio_edit_opts;

static inline void badge__push_audio_item(const audio_item *it)
{
    static const char *const kinds[] = {"note", "cc", "bend", "pressure", "program", "param"};
    sos_new_table();
    sos_push_int(it->tick);
    sos_seti(-2, 1);
    sos_push_cstr(kinds[(unsigned)it->kind < 6 ? it->kind : 0]);
    sos_seti(-2, 2);
    switch (it->kind) {
    case AUDIO_ITEM_NOTE:
        if (it->n_notes > 1) {
            sos_new_table();
            for (int i = 0; i < it->n_notes; i++) {
                sos_push_int(it->notes[i]);
                sos_seti(-2, i + 1);
            }
        } else {
            sos_push_int(it->notes[0]);
        }
        sos_seti(-2, 3);
        sos_push_int(it->velocity);
        sos_seti(-2, 4);
        sos_push_int(it->length);
        sos_seti(-2, 5);
        if (it->mode == AUDIO_MODE_ARP) {
            badge__sets("mode", "arp");
        } else if (it->mode == AUDIO_MODE_SLIDE) {
            badge__sets("mode", "slide");
        }
        if (it->step) {
            badge__seti("step", it->step);
        }
        if (it->split > 1) {
            badge__seti("split", it->split);
        }
        if (it->params && it->n_params > 0) {
            sos_new_table();
            for (int i = 0; i < it->n_params; i++) {
                badge_set_num(audio_param_name(it->params[i].param), it->params[i].value);
            }
            badge__set("params");
        }
        break;
    case AUDIO_ITEM_CC:
        sos_push_int(it->controller);
        sos_seti(-2, 3);
        sos_push_int(it->value);
        sos_seti(-2, 4);
        break;
    case AUDIO_ITEM_BEND:
    case AUDIO_ITEM_PRESSURE:
        sos_push_num(it->amount);
        sos_seti(-2, 3);
        break;
    case AUDIO_ITEM_PROGRAM:
        sos_push_int(it->value);
        sos_seti(-2, 3);
        break;
    case AUDIO_ITEM_PARAM:
        sos_push_cstr(audio_param_name(it->param));
        sos_seti(-2, 3);
        sos_push_num(it->amount);
        sos_seti(-2, 4);
        break;
    }
    if (it->id) {
        badge__seti("id", it->id);
    }
    if (it->ref) {
        badge__seti("ref", it->ref);
    }
}

static inline void badge__push_audio_items(const audio_item *items, int n)
{
    sos_new_table();
    for (int i = 0; i < n; i++) {
        badge__push_audio_item(&items[i]);
        sos_seti(-2, i + 1);
    }
}

static inline void badge__push_audio_edit(const audio_edit_opts *o)
{
    sos_new_table();
    if (!o) {
        return;
    }
    if (o->at > 0) {
        badge__seti("at", o->at);
    }
    badge__setq("quant", o->quant);
    if (o->trim) {
        badge__setb("trim", 1);
    }
    if (o->kill) {
        badge__setb("kill", 1);
    }
    if (o->reset) {
        badge__setb("reset", 1);
    }
}

// Adds up to 256 items to a channel's timeline. Returns the tick the items' offsets count from
// (o->at, or the first boundary after the lock point), or BADGE_ERR (the timelines hold 1,024
// items in all and an edit that doesn't fit is refused whole: "full"). o may be NULL.
static inline int32_t audio_insert(int channel, const audio_item *items, int n, const audio_edit_opts *o)
{
    badge__fn("audio.insert");
    sos_push_int(channel);
    badge__push_audio_items(items, n);
    badge__push_audio_edit(o);
    return badge__call_tick(3);
}

// Replaces what starts in [from, to) with items. Item ticks count from `from` (not absolute: the engine adds `from`,
// so an item at tick 0 starts at `from`). Returns the tick it applied at.
static inline int32_t audio_update(int channel, int32_t from, int32_t to, const audio_item *items, int n,
                                   const audio_edit_opts *o)
{
    badge__fn("audio.update");
    sos_push_int(channel);
    sos_push_int(from);
    sos_push_int(to);
    badge__push_audio_items(items, n);
    badge__push_audio_edit(o);
    return badge__call_tick(5);
}

// Removes what starts in [from, to).
static inline int32_t audio_delete(int channel, int32_t from, int32_t to, const audio_edit_opts *o)
{
    badge__fn("audio.delete");
    sos_push_int(channel);
    sos_push_int(from);
    sos_push_int(to);
    badge__push_audio_edit(o);
    return badge__call_tick(4);
}

// Clears one channel's timeline (0..15, or -1 for every channel, the song and delayed events) and
// releases its notes, at o->quant. audio_stop() is this at once, without options.
static inline int32_t audio_timeline_stop(int channel, const audio_edit_opts *o)
{
    badge__fn("audio.stop");
    badge__push_audio_edit(o);
    if (channel < 0) {
        badge__sets("channel", "all");
    } else {
        badge__seti("channel", channel);
    }
    return badge__call_tick(1);
}

// ---- songs, with the quant and tempo options ---------------------------------

typedef struct {
    int loop;
    float tempo;           // a factor of the file's tempo, 0.25..4 (0: 1.0)
    int ignore_song_tempo; // 1: the file's own tempo changes are not followed
    audio_quant quant;
} audio_song_opts;

// Plays from the start or where it paused. Returns the tick it starts at, or BADGE_ERR.
static inline int32_t audio_song_start(audio_song s, const audio_song_opts *o)
{
    if (badge__method(s, "play")) {
        return BADGE_ERR;
    }
    sos_new_table();
    if (o) {
        badge__setb("loop", o->loop);
        badge_set_num("tempo", o->tempo > 0.0f ? o->tempo : 1.0f);
        if (o->ignore_song_tempo) {
            badge__setb("follow_song_tempo", 0);
        }
        badge__setq("quant", o->quant);
    }
    return badge__call_tick(2);
}

static inline int32_t audio_song_pause_at(audio_song s, audio_quant quant)
{
    if (badge__method(s, "pause")) {
        return BADGE_ERR;
    }
    sos_new_table();
    badge__setq("quant", quant);
    return badge__call_tick(2);
}

static inline int32_t audio_song_stop_at(audio_song s, audio_quant quant) // and back to the start
{
    if (badge__method(s, "stop")) {
        return BADGE_ERR;
    }
    sos_new_table();
    badge__setq("quant", quant);
    return badge__call_tick(2);
}

// ============================================================================
// timer
// ============================================================================

typedef void (*timer_fn)(void *user);

static inline int32_t badge__tr_timer(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (badge__slot_take(ud, &fn, &user)) {
        ((timer_fn)fn)(user);
    }
    return 0;
}

static inline int32_t badge__timer(const char *which, int32_t ms, timer_fn fn, void *user, uint8_t flags)
{
    badge__fn(which);
    sos_push_int(ms);
    uint32_t tok = badge__push_cb(badge__tr_timer, (badge__fnptr)fn, user, flags | BADGE__TIMER);
    if (!tok) {
        sos_pop(2);
        return BADGE_ERR;
    }
    int32_t id = badge__call_int(2, 0);
    badge__slot *s = badge__slot_at(tok);
    if (id <= 0) {
        badge__slot_free(tok);
        return BADGE_ERR;
    }
    if (s) {
        s->tag = id;
    }
    return id;
}

// Runs fn(user) once after ms (less than 20 is taken as 20). The timer's id
// (> 0), or BADGE_ERR (8 at a time).
static inline int32_t timer_after(int32_t ms, timer_fn fn, void *user)
{
    return badge__timer("timer.after", ms, fn, user, BADGE__ONCE);
}

// Runs fn(user) every ms until timer_cancel().
static inline int32_t timer_every(int32_t ms, timer_fn fn, void *user)
{
    return badge__timer("timer.every", ms, fn, user, 0);
}

static inline void timer_cancel(int32_t id)
{
    if (id <= 0) {
        return;
    }
    badge__fn("timer.cancel");
    sos_push_int(id);
    badge__call_ok(1);
    for (int i = 0; i < BADGE_CALLBACKS; i++) {
        badge__slot *s = &badge__slots[i];
        if (s->used && (s->flags & BADGE__TIMER) && s->tag == id) {
            s->used = 0;
        }
    }
}

// ============================================================================
// sys, badge
// ============================================================================

static inline uint32_t sys_millis(void) // ms since the app started
{
    return sos_millis();
}

static inline uint32_t sys_keys(void) // the keys held now: KEY_HELD(sys_keys(), KEY_LEFT)
{
    return sos_keys();
}

static inline int32_t sys_time(void) // unix seconds from the server clock, 0 if never synced
{
    badge__fn("sys.time");
    return badge__call_int(0, 0);
}

static inline int32_t sys_battery(void) // percent, or -1 on USB / unknown
{
    badge__fn("sys.battery");
    return badge__call_int(0, -1);
}

// The app's heap and its cap (6 MB with PSRAM): the Lua state behind the API
// (labels' text, loaded images, ...) and WAMR's share (the module, its
// instance, your linear memory with its stack and malloc, WAMR's own stack)
// together, as one cap covers them (docs/C_API.md "Limits").
static inline int sys_memory(int32_t *used, int32_t *max)
{
    badge__fn("sys.memory");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    if (used) {
        *used = badge_field_int(t, "used", 0);
    }
    if (max) {
        *max = badge_field_int(t, "max", 0);
    }
    sos_pop(1);
    return 0;
}

// on_tick's period from now on, 16..1000 ms (the default is 30): a game that
// wants every 16.7 ms frame asks 16 or 17. Returns the period before, or
// BADGE_ERR. (sys.tick, Solana OS 2.3.0)
static inline int32_t sys_tick(int32_t ms)
{
    badge__fn("sys.tick");
    sos_push_int(ms);
    return badge__call_int(1, BADGE_ERR);
}

static inline void sys_exit(void) // closes the app after this callback
{
    badge__fn("sys.exit");
    badge__call_ok(0);
}

static inline int32_t badge_id(char *buf, uint32_t cap) // "7K2Q9M"; BADGE_ERR before the first hello
{
    badge__fn("badge.id");
    return badge__call_str(0, buf, cap);
}

static inline int32_t badge_owner(char *buf, uint32_t cap) // "@toly"; BADGE_ERR while unclaimed
{
    badge__fn("badge.owner");
    return badge__call_str(0, buf, cap);
}

static inline int badge_online(void)
{
    badge__fn("badge.online");
    return badge__call_bool(0);
}

// ============================================================================
// storage (always allowed): 16 KB of JSON-encodable values per app
// ============================================================================

// Pushes storage.get(key) (nil when unset): pop it when done.
static inline badge_val storage_push(const char *key)
{
    badge__fn("storage.get");
    sos_push_cstr(key);
    if (badge__call(1, 1)) {
        sos_push_nil();
    }
    return badge_top();
}

static inline int32_t storage_get_int(const char *key, int32_t dflt)
{
    badge_val v = storage_push(key);
    int32_t t = badge_type(v), r = t == SOS_INT || t == SOS_NUM ? badge_int(v) : dflt;
    sos_pop(1);
    return r;
}

static inline int32_t storage_get_str(const char *key, char *buf, uint32_t cap) // BADGE_ERR: unset
{
    badge_val v = storage_push(key);
    int32_t n = badge_str(v, buf, cap);
    sos_pop(1);
    return n;
}

static inline int32_t storage_get_json(const char *key, char *buf, uint32_t cap) // "null" when unset
{
    storage_push(key);
    return badge__encode_top(buf, cap);
}

// storage.set(key, <the value on top of the stack>), which it pops.
static inline int badge__storage_set_top(const char *key)
{
    badge__fn("storage.set"); // [v f]
    sos_push_cstr(key);       // [v f k]
    sos_push_value(-3);       // [v f k v]
    sos_remove(-4);           // [f k v]
    return badge__call_ok(2);
}

static inline int storage_set_int(const char *key, int32_t v)
{
    sos_push_int(v);
    return badge__storage_set_top(key);
}
static inline int storage_set_bool(const char *key, int v)
{
    sos_push_bool(v);
    return badge__storage_set_top(key);
}
static inline int storage_set_str(const char *key, const char *v)
{
    sos_push_cstr(v);
    return badge__storage_set_top(key);
}
static inline int storage_set_json(const char *key, const char *json)
{
    if (json_push(json)) {
        return BADGE_ERR;
    }
    return badge__storage_set_top(key);
}
static inline int storage_remove(const char *key)
{
    badge__fn("storage.remove");
    sos_push_cstr(key);
    return badge__call_ok(1);
}

// ============================================================================
// files (permission "files", Solana OS 2.3.0): the app's own folder on the
// card, hh/files/<app id>/: files the badge's owner copied there (read-only)
// and the app's saves in save/ ("save/<name>", read and write)
// ============================================================================

// The folder as the owner sees it on the card: "hh/files/<id>/".
static inline int32_t files_dir(char *buf, uint32_t cap)
{
    badge__fn("files.dir");
    return badge__call_str(0, buf, cap);
}

static inline int32_t files_size(const char *name) // bytes, or -1
{
    badge__fn("files.size");
    sos_push_cstr(name);
    return badge__call_int(1, -1);
}

// Up to len (<= 256 KB) bytes from offset into buf, straight into your memory
// (no copy on the way): how many (0 at the end), or BADGE_ERR (no such file,
// or the card failed).
static inline int32_t files_read(const char *name, uint32_t offset, void *buf, uint32_t len)
{
    int32_t n = sos_file_read(name, badge__len(name), offset, buf, len);
    if (n < 0) {
        badge__seterr("can't read it (no such file?)");
        return BADGE_ERR;
    }
    return n;
}

// Writes len (<= 256 KB) bytes at offset of "save/<name>" (offset at most its
// size; a new file from 0): 0, or BADGE_ERR ("a save file is at most 1 MB",
// "at most 32 files in save/", ...).
static inline int files_write(const char *name, uint32_t offset, const void *data, uint32_t len)
{
    badge__fn("files.write");
    sos_push_cstr(name);
    sos_push_int((int32_t)offset);
    badge__push_bytes(data, len);
    return badge__call_ok(3);
}

static inline int files_remove(const char *name) // a save only; 1 removed
{
    badge__fn("files.remove");
    sos_push_cstr(name);
    return badge__call_bool(1);
}

// Calls fn(user, name, size) for each file, the owner's first, then the saves
// ("save/<name>"), at most 128. Returns how many, or BADGE_ERR.
static inline int32_t files_list(void (*fn)(void *user, const char *name, int32_t size), void *user)
{
    badge__fn("files.list");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    int32_t n = (int32_t)badge_len(t);
    for (int32_t i = 0; i < n; i++) {
        char name[80];
        badge_val v = badge_push_index(t, i);
        badge_field_str(v, "name", name, sizeof name);
        int32_t size = badge_field_int(v, "size", 0);
        sos_pop(1);
        fn(user, name, size);
    }
    sos_pop(1);
    return n;
}

// ============================================================================
// fs (always allowed): the app's bundled files, read-only
// ============================================================================

static inline int fs_exists(const char *path) // a file or a folder
{
    badge__fn("fs.exists");
    sos_push_cstr(path);
    return badge__call_bool(1);
}

static inline int32_t fs_size(const char *path) // bytes, or -1
{
    badge__fn("fs.size");
    sos_push_cstr(path);
    return badge__call_int(1, -1);
}

// The whole file (<= 256 KB) into buf: its length (cap must be one more for
// all of it), or BADGE_ERR ("not found"). Binary data is fine.
static inline int32_t fs_read(const char *path, void *buf, uint32_t cap)
{
    badge__fn("fs.read");
    sos_push_cstr(path);
    return badge__call_str(1, (char *)buf, cap);
}

// len bytes from offset (counting from 0); "" past the end.
static inline int32_t fs_read_at(const char *path, int32_t offset, int32_t len, void *buf, uint32_t cap)
{
    badge__fn("fs.read");
    sos_push_cstr(path);
    sos_push_int(offset);
    sos_push_int(len);
    return badge__call_str(3, (char *)buf, cap);
}

// Calls fn(user, name) for each entry, sorted, folders ending in "/"
// (path NULL: the top). Returns how many, or BADGE_ERR.
static inline int32_t fs_list(const char *path, void (*fn)(void *user, const char *name), void *user)
{
    badge__fn("fs.list");
    if (path) {
        sos_push_cstr(path);
    }
    if (badge__call(path ? 1 : 0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    int32_t n = (int32_t)badge_len(t);
    for (int32_t i = 0; i < n; i++) {
        char name[72];
        badge_val v = badge_push_index(t, i);
        badge_str(v, name, sizeof name);
        sos_pop(1);
        fn(user, name);
    }
    sos_pop(1);
    return n;
}

// Calls fn(user, line, len) for each line, without its "\n" or "\r\n"
// (<= 512 bytes; longer lines come in pieces). Returns how many, or BADGE_ERR.
static inline int32_t fs_lines(const char *path, void (*fn)(void *user, const char *line, uint32_t len), void *user)
{
    badge__fn("fs.lines");
    sos_push_cstr(path);
    if (badge__call(1, 1)) {
        return BADGE_ERR;
    }
    int32_t n = 0;
    for (;;) {
        sos_push_value(-1); // [it it]
        if (badge__call(0, 1)) {
            n = BADGE_ERR;
            break;
        }
        if (sos_type(-1) != SOS_STR) {
            sos_pop(1);
            break;
        }
        uint32_t len = sos_to_str(-1, badge__line, 513);
        sos_pop(1);
        fn(user, badge__line, len < 513 ? len : 512);
        n++;
    }
    sos_pop(1);
    return n;
}

// Pushes fs.json(path), the decoded file: 0, or BADGE_ERR with nothing pushed.
static inline int fs_json_push(const char *path)
{
    badge__fn("fs.json");
    sos_push_cstr(path);
    if (badge__call(1, 2)) {
        return BADGE_ERR;
    }
    if (sos_type(-2) == SOS_NIL && sos_type(-1) == SOS_STR) {
        sos_to_str(-1, badge__err, sizeof badge__err);
        sos_pop(2);
        return BADGE_ERR;
    }
    sos_pop(1);
    return 0;
}

// ============================================================================
// wifi (permission "wifi")
// ============================================================================

enum { WIFI_OFF, WIFI_CONNECTING, WIFI_ON, WIFI_FAILED };

static inline int wifi_status(void) // WIFI_*, or BADGE_ERR
{
    static const char *const names[] = {"off", "connecting", "on", "failed"};
    char s[16];
    badge__fn("wifi.status");
    if (badge__call_str(0, s, sizeof s) < 0) {
        return BADGE_ERR;
    }
    for (int i = 0; i < 4; i++) {
        if (!strcmp(s, names[i])) {
            return i;
        }
    }
    return BADGE_ERR;
}

static inline int32_t wifi_ssid(char *buf, uint32_t cap) // the saved network, BADGE_ERR if none
{
    badge__fn("wifi.ssid");
    return badge__call_str(0, buf, cap);
}

static inline int wifi_on(void) // joins the saved network
{
    badge__fn("wifi.on");
    return badge__call_ok(0);
}

static inline int wifi_off(void)
{
    badge__fn("wifi.off");
    return badge__call_ok(0);
}

// ============================================================================
// mesh (permission "mesh")
// ============================================================================

typedef struct {
    char id[8];     // "7K2Q9M"
    char name[32];  // "@toly", "" when none
    char kind[8];   // "badge" or "beacon"
    int32_t level;
    int32_t rssi;   // 0 for a bridged badge
    int bridged;
    int app;        // mesh_scan_peer: heard sending this app's messages
} mesh_peer;

static inline void badge__peer(badge_val p, mesh_peer *out)
{
    badge_field_str(p, "id", out->id, sizeof out->id);
    badge_field_str(p, "name", out->name, sizeof out->name);
    badge_field_str(p, "kind", out->kind, sizeof out->kind);
    out->level = badge_field_int(p, "level", 0);
    out->rssi = badge_field_int(p, "rssi", 0);
    out->bridged = badge_field_bool(p, "bridged");
    out->app = badge_field_bool(p, "app");
}

// Badges and beacons in range or bridged, strongest first, into out[0..max):
// returns how many there are (may be more than max), or BADGE_ERR.
static inline int mesh_nearby(mesh_peer *out, int max)
{
    badge__fn("mesh.nearby");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    int n = (int)badge_len(t);
    for (int i = 0; i < n && i < max; i++) {
        badge__peer(badge_push_index(t, i), &out[i]);
        sos_pop(1);
    }
    sos_pop(1);
    return n;
}

// Sends a message (a JSON object, <= 200 bytes as JSON) to a badge id, or to
// every badge running this app ("*" or NULL). on_mesh() gets it there.
static inline int mesh_send(const char *to, const char *json)
{
    badge__fn("mesh.send");
    sos_push_cstr(to ? to : "*");
    if (json_push(json)) {
        sos_pop(2);
        return BADGE_ERR;
    }
    return badge__call_ok(2);
}

// The same, with a table you built on top of the stack (popped).
static inline int mesh_send_top(const char *to)
{
    badge__fn("mesh.send");   // [t f]
    sos_push_cstr(to ? to : "*"); // [t f to]
    sos_push_value(-3);       // [t f to t]
    sos_remove(-4);           // [f to t]
    return badge__call_ok(2);
}

static inline int mesh_bridge(void) // shows this badge's bridge code over the app
{
    badge__fn("mesh.bridge");
    return badge__call_ok(0);
}

static inline int mesh_pause(void) // gives the radio back to Wi-Fi
{
    badge__fn("mesh.pause");
    return badge__call_ok(0);
}

static inline int mesh_resume(void)
{
    badge__fn("mesh.resume");
    return badge__call_ok(0);
}

typedef struct {
    int32_t channel; // the channel the app's mesh uses now
    int32_t event;   // the event's channel, outside the app
    char band[4];    // "2.4" or "5"
    int online;      // Wi-Fi joined on the mesh channel
    int paused;
    int scanning;
} mesh_info_t;

static inline int mesh_info(mesh_info_t *out)
{
    badge__fn("mesh.info");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    out->channel = badge_field_int(t, "channel", 0);
    out->event = badge_field_int(t, "event", 0);
    badge_field_str(t, "band", out->band, sizeof out->band);
    out->online = badge_field_bool(t, "online");
    out->paused = badge_field_bool(t, "paused");
    out->scanning = badge_field_bool(t, "scanning");
    sos_pop(1);
    return 0;
}

// Moves this badge's mesh to channel n while the app runs; 0 goes back.
static inline int mesh_channel(int n)
{
    badge__fn("mesh.channel");
    sos_push_int(n);
    return badge__call_ok(1);
}

typedef struct {
    const int *channels; // the channels to visit, in order (up to 22), or NULL
    int nchannels;
    const char *band;    // instead: "2.4", "5" or "all" (NULL: the badge's band)
    int dwell;           // ms per channel, 500..5000 (0: 2600)
} mesh_scan_opts;

// cb(user, channels, count): one entry per channel visited, read with
// mesh_scan_channel() and mesh_scan_peer() during the callback.
typedef void (*mesh_scan_fn)(void *user, badge_val channels, int count);

typedef struct {
    int32_t channel, badges, beacons, app, npeers;
    char band[4];
} mesh_channel_t;

static inline int32_t badge__tr_scan(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (badge__slot_take(ud, &fn, &user)) {
        ((mesh_scan_fn)fn)(user, badge_arg(1), (int)sos_len(1));
    }
    return 0;
}

static inline int mesh_scan(const mesh_scan_opts *o, mesh_scan_fn cb, void *user)
{
    badge__fn("mesh.scan");
    sos_new_table();
    if (o && o->channels && o->nchannels) {
        sos_new_table();
        for (int i = 0; i < o->nchannels; i++) {
            sos_push_int(o->channels[i]);
            sos_seti(-2, i + 1);
        }
        badge__set("channels");
    }
    if (o) {
        badge__sets("band", o->band);
        if (o->dwell) {
            badge__seti("dwell", o->dwell);
        }
    }
    return badge__call_with_cb(1, badge__tr_scan, (badge__fnptr)cb, user);
}

static inline int mesh_scan_channel(badge_val channels, int i, mesh_channel_t *out)
{
    badge_val c = badge_push_index(channels, i);
    if (badge_type(c) != SOS_TABLE) {
        sos_pop(1);
        badge__seterr("no such channel");
        return BADGE_ERR;
    }
    out->channel = badge_field_int(c, "channel", 0);
    out->badges = badge_field_int(c, "badges", 0);
    out->beacons = badge_field_int(c, "beacons", 0);
    out->app = badge_field_int(c, "app", 0);
    badge_field_str(c, "band", out->band, sizeof out->band);
    badge_val p = badge_push_field(c, "peers");
    out->npeers = (int32_t)badge_len(p);
    sos_pop(2);
    return 0;
}

static inline int mesh_scan_peer(badge_val channels, int i, int j, mesh_peer *out)
{
    badge_val c = badge_push_index(channels, i);
    badge_val p = badge_push_field(c, "peers");
    badge_val e = badge_push_index(p, j);
    int ok = badge_type(e) == SOS_TABLE;
    if (ok) {
        badge__peer(e, out);
    } else {
        badge__seterr("no such peer");
    }
    sos_pop(3);
    return ok ? 0 : BADGE_ERR;
}

// --- meets (MESH.md "Meets"): a statement both badges sign ---------------------

// err NULL: both signed (peer, their data table); else "refused", "no answer", ...
typedef void (*mesh_meet_fn)(void *user, const char *peer, badge_val data, const char *err);

static inline int32_t badge__tr_meet(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    badge_val none = {0};
    char s[160];
    if (!sos_to_bool(1)) {
        if (!badge__argstr(2, s, sizeof s, NULL)) {
            memcpy(s, "failed", 7);
        }
        ((mesh_meet_fn)fn)(user, NULL, none, s);
        return 0;
    }
    badge_val r = badge_arg(2);
    badge_field_str(r, "peer", s, sizeof s);
    badge_val d = badge_push_field(r, "data");
    ((mesh_meet_fn)fn)(user, s, d, NULL);
    sos_pop(1);
    return 0;
}

// Asks badge `id` for a meet; data: a JSON object, <= 100 bytes, ASCII.
static inline int mesh_meet(const char *id, const char *data_json, mesh_meet_fn cb, void *user)
{
    badge__fn("mesh.meet");
    sos_push_cstr(id);
    if (json_push(data_json ? data_json : "{}")) {
        sos_pop(2);
        return BADGE_ERR;
    }
    return badge__call_with_cb(2, badge__tr_meet, (badge__fnptr)cb, user);
}

// In on_meet(): accept, signing your side's data (a JSON object). Returns
// what on_meet() returns: `return mesh_meet_accept("{\"caught\":1}");`.
// Bad JSON refuses (0).
static inline int32_t mesh_meet_accept(const char *data_json)
{
    return json_push(data_json ? data_json : "{}") ? 0 : 1;
}

// The meets the server holds for this badge's owner, oldest first, after the
// id `after` (0: from the start): result {items = {...}, next = id or nil}.
static inline int mesh_meets(int32_t after, badge_result_fn cb, void *user)
{
    badge__fn("mesh.meets");
    if (after > 0) {
        sos_push_int(after);
    }
    return badge__call_with_cb(after > 0 ? 1 : 0, badge__tr_result, (badge__fnptr)cb, user);
}

// ============================================================================
// mail (permission "mail", Solana OS 2.3.0)
// ============================================================================

typedef struct {
    int32_t id, at, exp, read;  // at, exp: unix seconds
    char from[8];       // a badge id, "server" or "solana"
    char by[25];        // the sender's owner label for badge mail, "" otherwise
    char title[33];
    char text[201];     // mail_get only ("" from mail_item)
    char data[129];     // mail_get only: the data as compact JSON, "" when none
} mail_t;

static inline void badge__mail(badge_val m, mail_t *out, int full)
{
    out->id = badge_field_int(m, "id", 0);
    out->at = badge_field_int(m, "at", 0);
    out->exp = badge_field_int(m, "exp", 0);
    out->read = badge_field_bool(m, "read");
    badge_field_str(m, "from", out->from, sizeof out->from);
    badge_field_str(m, "by", out->by, sizeof out->by);
    badge_field_str(m, "title", out->title, sizeof out->title);
    out->text[0] = out->data[0] = 0;
    if (full) {
        badge_field_str(m, "text", out->text, sizeof out->text);
        if (badge_field_type(m, "data") == SOS_TABLE && badge_field_json(m, "data", out->data, sizeof out->data) < 0) {
            out->data[0] = 0;
        }
    }
}

// Queues a notification for the owner of badge `to`, who must have this app
// too (the server checks): 0, or BADGE_ERR and badge_error() ("bad id",
// "title: 1-32 printable ASCII", "not linked", "full", "busy" ...). data_json:
// NULL or a JSON object of <= 128 bytes.
static inline int mail_send(const char *to, const char *title, const char *text, const char *data_json)
{
    badge__fn("mail.send");
    sos_push_cstr(to ? to : "");
    sos_push_cstr(title ? title : "");
    sos_push_cstr(text ? text : "");
    if (data_json && json_push(data_json)) {
        sos_pop(4);
        return BADGE_ERR;
    }
    return badge__call_ok(data_json ? 4 : 3);
}

// This app's mail on the badge, newest first: how many (<= 50), or BADGE_ERR.
static inline int mail_count(void)
{
    badge__fn("mail.list");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    int n = (int)badge_len(badge_top());
    sos_pop(1);
    return n;
}

// The i-th (0-based) of mail_count()'s: 0, or BADGE_ERR past the end. No text or data.
static inline int mail_item(int i, mail_t *out)
{
    badge__fn("mail.list");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    int ok = i >= 0 && i < (int)badge_len(t);
    if (ok) {
        badge__mail(badge_push_index(t, i), out, 0);
        sos_pop(1);
    }
    sos_pop(1);
    if (!ok) {
        badge__seterr("no such mail");
    }
    return ok ? 0 : BADGE_ERR;
}

// One of this app's messages in full, by id: 0, or BADGE_ERR when it's gone.
static inline int mail_get(int32_t id, mail_t *out)
{
    badge__fn("mail.get");
    sos_push_int(id);
    if (badge__call(1, 1)) {
        return BADGE_ERR;
    }
    int ok = sos_type(-1) == SOS_TABLE;
    if (ok) {
        badge__mail(badge_top(), out, 1);
    } else {
        badge__seterr("no such mail");
    }
    sos_pop(1);
    return ok ? 0 : BADGE_ERR;
}

// In on_mail(): the mail that arrived (badge_arg(1)), as mail_get gives it.
static inline void mail_arg(mail_t *out)
{
    badge__mail(badge_arg(1), out, 1);
}

// ============================================================================
// ble (permission "ble", Solana OS 1.0.0)
// ============================================================================

enum { BLE_EV_OPEN, BLE_EV_NOTIFY, BLE_EV_CLOSE, BLE_EV_WRITE, BLE_EV_SUBSCRIBE };
enum { BLE_CONNECTING, BLE_OPEN, BLE_CLOSED };

typedef struct {
    char addr[18];        // "7c:df:a1:00:12:34"
    int32_t rssi;
    char name[30];        // "" when none
    char services[4][37]; // lower case, 4 hex digits or the 128-bit form
    int nservices;
    int32_t company;      // -1 if none (0xffff: a badge app)
    uint8_t data[32];     // manufacturer data after the company id
    int data_len;
    int connectable;
    int random;           // the address kind (ble_connect needs it)
} ble_dev;

typedef struct {
    int type;            // BLE_EV_*
    const char *chr;     // NOTIFY, WRITE, SUBSCRIBE: the characteristic
    const char *addr;    // OPEN of a served service: who connected
    const uint8_t *data; // NOTIFY, WRITE
    uint32_t len;
    int on;              // SUBSCRIBE
    const char *reason;  // CLOSE: "closed", "peer closed", "lost", "unreachable", "busy", "off"
} ble_event;

typedef void (*ble_scan_fn)(void *user, const ble_dev *dev);
typedef void (*ble_event_fn)(void *user, const ble_event *ev);
typedef void (*ble_read_fn)(void *user, const uint8_t *data, uint32_t len, const char *err);
typedef void (*ble_done_fn)(void *user, const char *err);

static inline int ble_on(void) // 0, or BADGE_ERR: "not enough memory", "unavailable"
{
    badge__fn("ble.on");
    return badge__call_ok(0);
}

static inline int ble_off(void)
{
    badge__fn("ble.off");
    return badge__call_ok(0);
}

static inline int ble_state(void) // 1 on, 0 off
{
    char s[8];
    badge__fn("ble.state");
    return badge__call_str(0, s, sizeof s) > 0 && !strcmp(s, "on");
}

static inline int32_t ble_address(char *buf, uint32_t cap)
{
    badge__fn("ble.address");
    return badge__call_str(0, buf, cap);
}

typedef struct {
    const char *name;    // <= 29 printable ASCII (NULL: "Badge <id>")
    const char *service; // one service UUID
    const void *data;    // <= 24 bytes (20 with a 16-bit service, 6 with a 128-bit one)
    uint32_t data_len;
    int connectable;
    int interval;        // ms, 20..10000 (0: 100)
} ble_adv;

// Starts or replaces the advertisement; NULL stops it.
static inline int ble_advertise(const ble_adv *a)
{
    badge__fn("ble.advertise");
    if (!a) {
        sos_push_bool(0);
        return badge__call_ok(1);
    }
    sos_new_table();
    badge__sets("name", a->name);
    badge__sets("service", a->service);
    if (a->data) {
        badge__push_bytes(a->data, a->data_len);
        badge__set("data");
    }
    if (a->connectable) {
        badge__setb("connectable", 1);
    }
    if (a->interval) {
        badge__seti("interval", a->interval);
    }
    return badge__call_ok(1);
}

typedef struct {
    const char *service; // only devices advertising it
    const char *name;    // only names starting with it (needs active)
    int active;
    int seconds;         // 0: until ble_scan_stop()
    int duty;            // 10..100 (0: 30)
} ble_scan_opts;

static inline int32_t badge__tr_blescan(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    ble_dev d;
    memset(&d, 0, sizeof d);
    badge_val t = badge_arg(1);
    badge_field_str(t, "addr", d.addr, sizeof d.addr);
    d.rssi = badge_field_int(t, "rssi", 0);
    badge_field_str(t, "name", d.name, sizeof d.name);
    d.company = badge_field_int(t, "company", -1);
    char data[33];
    int32_t n = badge_field_str(t, "data", data, sizeof data);
    d.data_len = n < 0 ? 0 : n > 32 ? 32 : n;
    memcpy(d.data, data, (size_t)d.data_len);
    d.connectable = badge_field_bool(t, "connectable");
    d.random = badge_field_bool(t, "random");
    badge_val s = badge_push_field(t, "services");
    for (int i = 0; i < 4 && i < (int)badge_len(s); i++) {
        badge_str(badge_push_index(s, i), d.services[i], sizeof d.services[i]);
        sos_pop(1);
        d.nservices++;
    }
    sos_pop(1);
    ((ble_scan_fn)fn)(user, &d);
    return 0;
}

// Calls cb(user, dev) for each device heard (at most once a second each).
// One scan at a time: a new one replaces it.
static inline int ble_scan(const ble_scan_opts *o, ble_scan_fn cb, void *user)
{
    if (badge__scan_tok) {
        badge__slot_free((uint32_t)badge__scan_tok);
        badge__scan_tok = 0;
    }
    badge__fn("ble.scan");
    sos_new_table();
    if (o) {
        badge__sets("service", o->service);
        badge__sets("name", o->name);
        if (o->active) {
            badge__setb("active", 1);
        }
        if (o->seconds) {
            badge__seti("seconds", o->seconds);
        }
        if (o->duty) {
            badge__seti("duty", o->duty);
        }
    }
    uint32_t tok = badge__push_cb(badge__tr_blescan, (badge__fnptr)cb, user, 0);
    if (!tok) {
        sos_pop(2);
        return BADGE_ERR;
    }
    if (badge__call_ok(2)) {
        badge__slot_free(tok);
        return BADGE_ERR;
    }
    badge__scan_tok = (int32_t)tok;
    return 0;
}

static inline int ble_scan_stop(void)
{
    badge__fn("ble.scan");
    sos_push_bool(0);
    int r = badge__call_ok(1);
    if (badge__scan_tok) {
        badge__slot_free((uint32_t)badge__scan_tok);
        badge__scan_tok = 0;
    }
    return r;
}

// One trampoline for a link's and a served service's events.
static inline int32_t badge__tr_bleev(void *ud, int32_t nargs)
{
    uint32_t tok = (uint32_t)(uintptr_t)ud;
    badge__slot *s = badge__slot_at(tok);
    if (!s) {
        return 0;
    }
    ble_event_fn fn = (ble_event_fn)s->fn;
    void *user = s->user;
    char what[12], a[40];
    ble_event ev;
    memset(&ev, 0, sizeof ev);
    badge__argstr(1, what, sizeof what, NULL);
    (void)nargs;
    if (!strcmp(what, "open")) {
        ev.type = BLE_EV_OPEN;
        ev.addr = badge__argstr(2, a, sizeof a, NULL);
    } else if (!strcmp(what, "notify") || !strcmp(what, "write")) {
        ev.type = what[0] == 'n' ? BLE_EV_NOTIFY : BLE_EV_WRITE;
        ev.chr = badge__argstr(2, a, sizeof a, NULL);
        ev.data = (const uint8_t *)badge__argstr(3, badge__buf, 245, &ev.len);
    } else if (!strcmp(what, "subscribe")) {
        ev.type = BLE_EV_SUBSCRIBE;
        ev.chr = badge__argstr(2, a, sizeof a, NULL);
        ev.on = sos_to_bool(3);
    } else if (!strcmp(what, "close")) {
        ev.type = BLE_EV_CLOSE;
        ev.reason = badge__argstr(2, a, sizeof a, NULL);
        if (s->flags & BADGE__CLOSE) { // a link's close is its last event
            s->used = 0;
        }
    } else {
        return 0;
    }
    if (fn) {
        fn(user, &ev);
    }
    return 0;
}

// Connects to a device from a scan; events open, notify, close (the last).
static inline ble_link ble_connect(const ble_dev *dev, ble_event_fn cb, void *user)
{
    ble_link l = {0};
    badge__fn("ble.connect");
    sos_new_table();
    badge__sets("addr", dev->addr);
    badge__setb("random", dev->random);
    uint32_t tok = badge__push_cb(badge__tr_bleev, (badge__fnptr)cb, user, BADGE__OWNED | BADGE__CLOSE);
    if (!tok) {
        sos_pop(2);
        return l;
    }
    l = badge__call_obj(2);
    badge__slot *s = badge__slot_at(tok);
    if (l.ref && s) {
        s->tag = l.ref;
    } else if (!l.ref) {
        badge__slot_free(tok);
    }
    return l;
}

static inline int32_t badge__tr_bleread(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    uint32_t len = 0;
    if (sos_to_bool(1)) {
        const char *d = badge__argstr(2, badge__buf, 245, &len);
        ((ble_read_fn)fn)(user, (const uint8_t *)d, len, NULL);
    } else {
        char err[64];
        if (!badge__argstr(2, err, sizeof err, NULL)) {
            memcpy(err, "failed", 7);
        }
        ((ble_read_fn)fn)(user, NULL, 0, err);
    }
    return 0;
}

static inline int32_t badge__tr_bledone(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    char err[64];
    if (sos_to_bool(1)) {
        ((ble_done_fn)fn)(user, NULL);
    } else {
        if (!badge__argstr(2, err, sizeof err, NULL)) {
            memcpy(err, "failed", 7);
        }
        ((ble_done_fn)fn)(user, err);
    }
    return 0;
}

static inline int ble_link_read(ble_link l, const char *service, const char *chr, ble_read_fn cb, void *user)
{
    if (badge__method(l, "read")) {
        return BADGE_ERR;
    }
    sos_push_cstr(service);
    sos_push_cstr(chr);
    return badge__call_with_cb(3, badge__tr_bleread, (badge__fnptr)cb, user);
}

// Without an answer (fast, may be lost).
static inline int ble_link_write(ble_link l, const char *service, const char *chr, const void *data, uint32_t len)
{
    if (badge__method(l, "write")) {
        return BADGE_ERR;
    }
    sos_push_cstr(service);
    sos_push_cstr(chr);
    badge__push_bytes(data, len);
    return badge__call_ok(4);
}

// Waiting for the device to confirm: cb(user, err), err NULL when it did.
static inline int ble_link_write_cb(ble_link l, const char *service, const char *chr, const void *data,
                                    uint32_t len, ble_done_fn cb, void *user)
{
    if (badge__method(l, "write")) {
        return BADGE_ERR;
    }
    sos_push_cstr(service);
    sos_push_cstr(chr);
    badge__push_bytes(data, len);
    return badge__call_with_cb(4, badge__tr_bledone, (badge__fnptr)cb, user);
}

static inline int ble_link_subscribe(ble_link l, const char *service, const char *chr, int on)
{
    if (badge__method(l, "subscribe")) {
        return BADGE_ERR;
    }
    sos_push_cstr(service);
    sos_push_cstr(chr);
    sos_push_bool(on);
    return badge__call_ok(4);
}

static inline int ble_link_close(ble_link l) // the close event follows
{
    return badge__method(l, "close") ? BADGE_ERR : badge__call_ok(1);
}

static inline int ble_link_state(ble_link l) // BLE_CONNECTING, BLE_OPEN, BLE_CLOSED
{
    char s[16];
    if (badge__method(l, "state") || badge__call_str(1, s, sizeof s) < 0) {
        return BADGE_ERR;
    }
    return !strcmp(s, "open") ? BLE_OPEN : !strcmp(s, "connecting") ? BLE_CONNECTING : BLE_CLOSED;
}

typedef struct {
    const char *uuid;
    int read, write, notify;
    const void *value; // the first value a read gets
    uint32_t value_len;
} ble_char;

typedef struct {
    const char *service;
    const ble_char *chars; // 1 to 4
    int nchars;
} ble_service;

// Serves one service; events open (addr), write, subscribe, close.
static inline int ble_serve(const ble_service *svc, ble_event_fn cb, void *user)
{
    badge__fn("ble.serve");
    sos_new_table();
    badge__sets("service", svc->service);
    sos_new_table();
    for (int i = 0; i < svc->nchars; i++) {
        const ble_char *c = &svc->chars[i];
        sos_new_table();
        badge__sets("uuid", c->uuid);
        if (c->read) {
            badge__setb("read", 1);
        }
        if (c->write) {
            badge__setb("write", 1);
        }
        if (c->notify) {
            badge__setb("notify", 1);
        }
        if (c->value) {
            badge__push_bytes(c->value, c->value_len);
            badge__set("value");
        }
        sos_seti(-2, i + 1);
    }
    badge__set("chars");
    uint32_t tok = badge__push_cb(badge__tr_bleev, (badge__fnptr)cb, user, 0);
    if (!tok) {
        sos_pop(2);
        return BADGE_ERR;
    }
    if (badge__call_ok(2)) {
        badge__slot_free(tok);
        return BADGE_ERR;
    }
    return 0;
}

static inline int ble_set(const char *chr, const void *data, uint32_t len) // the value a device reads
{
    badge__fn("ble.set");
    sos_push_cstr(chr);
    badge__push_bytes(data, len);
    return badge__call_ok(2);
}

static inline int ble_notify(const char *chr, const void *data, uint32_t len) // set and push
{
    badge__fn("ble.notify");
    sos_push_cstr(chr);
    badge__push_bytes(data, len);
    return badge__call_ok(2);
}

static inline int ble_drop(void) // disconnects the device that connected to us
{
    badge__fn("ble.drop");
    return badge__call_ok(0);
}

// ============================================================================
// lamps (permission "lamps")
// ============================================================================

typedef struct {
    int32_t balance;
    int32_t awarded;  // lamps_award
    int needs_x;      // lamps_award: the owner must link X to earn
    char id[24];      // lamps_deposit: the ledger entry
} lamps_result;

typedef void (*lamps_fn)(void *user, const lamps_result *r, const char *err);

static inline int32_t badge__tr_lamps(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    lamps_result r;
    memset(&r, 0, sizeof r);
    char err[160];
    if (!sos_to_bool(1)) {
        if (!badge__argstr(2, err, sizeof err, NULL)) {
            memcpy(err, "failed", 7);
        }
        ((lamps_fn)fn)(user, NULL, err);
        return 0;
    }
    badge_val v = badge_arg(2);
    if (badge_type(v) == SOS_TABLE) {
        r.balance = badge_field_int(v, "balance", 0);
        r.awarded = badge_field_int(v, "awarded", 0);
        r.needs_x = badge_field_bool(v, "needsX");
        if (badge_field_str(v, "id", r.id, sizeof r.id) < 0 && badge_field_type(v, "id") == SOS_INT) {
            int32_t id = badge_field_int(v, "id", 0), k = 0;
            char t[12];
            do {
                t[k++] = (char)('0' + id % 10);
                id /= 10;
            } while (id && k < 11);
            for (int i = 0; i < k; i++) {
                r.id[i] = t[k - 1 - i];
            }
        }
    } else {
        r.balance = badge_int(v);
    }
    ((lamps_fn)fn)(user, &r, NULL);
    return 0;
}

static inline int lamps_balance(lamps_fn cb, void *user)
{
    badge__fn("lamps.balance");
    return badge__call_with_cb(0, badge__tr_lamps, (badge__fnptr)cb, user);
}

// An in-app purchase paid to the app's author; the badge asks the owner first.
static inline int lamps_spend(int32_t amount, const char *sku, lamps_fn cb, void *user)
{
    badge__fn("lamps.spend");
    sos_push_int(amount);
    sos_push_cstr(sku);
    return badge__call_with_cb(2, badge__tr_lamps, (badge__fnptr)cb, user);
}

static inline int lamps_transfer(const char *badge_id, int32_t amount, const char *memo, lamps_fn cb, void *user)
{
    badge__fn("lamps.transfer");
    sos_push_cstr(badge_id);
    sos_push_int(amount);
    sos_push_cstr(memo);
    return badge__call_with_cb(3, badge__tr_lamps, (badge__fnptr)cb, user);
}

static inline int lamps_deposit(const char *address, int32_t amount, const char *memo, lamps_fn cb, void *user)
{
    badge__fn("lamps.deposit");
    sos_push_cstr(address);
    sos_push_int(amount);
    sos_push_cstr(memo);
    return badge__call_with_cb(3, badge__tr_lamps, (badge__fnptr)cb, user);
}

static inline int lamps_award(int32_t amount, const char *reason, lamps_fn cb, void *user)
{
    badge__fn("lamps.award");
    sos_push_int(amount);
    sos_push_cstr(reason);
    return badge__call_with_cb(2, badge__tr_lamps, (badge__fnptr)cb, user);
}

// ============================================================================
// items (permission "items")
// ============================================================================

typedef struct {
    char id[40];
    char kind[32];
    char name[48];
    int tradable;
} item_t;

// The documented fields of an item table (its data: badge_field_json(item, "data", ...)).
static inline void item_info(badge_val item, item_t *out)
{
    badge_field_str(item, "id", out->id, sizeof out->id);
    badge_field_str(item, "kind", out->kind, sizeof out->kind);
    badge_field_str(item, "name", out->name, sizeof out->name);
    out->tradable = badge_field_bool(item, "tradable");
}

// result: a list of items (badge_len, badge_push_index, item_info).
static inline int items_list(badge_result_fn cb, void *user)
{
    badge__fn("items.list");
    return badge__call_with_cb(0, badge__tr_result, (badge__fnptr)cb, user);
}

static inline int items_all(badge_result_fn cb, void *user)
{
    badge__fn("items.all");
    return badge__call_with_cb(0, badge__tr_result, (badge__fnptr)cb, user);
}

// data: JSON, <= 1 KB. result: the new item.
static inline int items_grant(const char *kind, const char *name, const char *data_json, badge_result_fn cb,
                              void *user)
{
    badge__fn("items.grant");
    sos_push_cstr(kind);
    sos_push_cstr(name);
    if (json_push(data_json ? data_json : "{}")) {
        sos_pop(3);
        return BADGE_ERR;
    }
    return badge__call_with_cb(3, badge__tr_result, (badge__fnptr)cb, user);
}

static inline int items_update(const char *id, const char *data_json, badge_result_fn cb, void *user)
{
    badge__fn("items.update");
    sos_push_cstr(id);
    if (json_push(data_json ? data_json : "{}")) {
        sos_pop(2);
        return BADGE_ERR;
    }
    return badge__call_with_cb(2, badge__tr_result, (badge__fnptr)cb, user);
}

static inline int items_remove(const char *id, badge_result_fn cb, void *user)
{
    badge__fn("items.remove");
    sos_push_cstr(id);
    return badge__call_with_cb(1, badge__tr_result, (badge__fnptr)cb, user);
}

// ============================================================================
// profile (permission "profile")
// ============================================================================

typedef struct {
    char name[48];   // the name people see, "" if none
    char x[32];      // the X handle without "@", "" without X
    char x_name[64];
    char solana[48]; // the linked Solana address (base58), "" if none or private
    int32_t level;
    int32_t lamps;   // profile_me only
    int32_t pages;   // profile_me only
    char badge[8];   // profile_me only
} profile_t;

typedef void (*profile_fn)(void *user, const profile_t *p, const char *err);

static inline int32_t badge__tr_profile(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    profile_t p;
    memset(&p, 0, sizeof p);
    char err[160];
    if (!sos_to_bool(1)) {
        if (!badge__argstr(2, err, sizeof err, NULL)) {
            memcpy(err, "failed", 7);
        }
        ((profile_fn)fn)(user, NULL, err);
        return 0;
    }
    badge_val t = badge_arg(2);
    badge_field_str(t, "name", p.name, sizeof p.name);
    badge_field_str(t, "x", p.x, sizeof p.x);
    badge_field_str(t, "xName", p.x_name, sizeof p.x_name);
    badge_field_str(t, "solana", p.solana, sizeof p.solana);
    badge_field_str(t, "badge", p.badge, sizeof p.badge);
    p.level = badge_field_int(t, "level", 0);
    p.lamps = badge_field_int(t, "lamps", 0);
    p.pages = badge_field_int(t, "pages", 0);
    ((profile_fn)fn)(user, &p, NULL);
    return 0;
}

static inline int profile_me(profile_fn cb, void *user)
{
    badge__fn("profile.me");
    return badge__call_with_cb(0, badge__tr_profile, (badge__fnptr)cb, user);
}

static inline int profile_get(const char *badge_id, profile_fn cb, void *user)
{
    badge__fn("profile.get");
    sos_push_cstr(badge_id);
    return badge__call_with_cb(1, badge__tr_profile, (badge__fnptr)cb, user);
}

// ============================================================================
// the player's inventory: profile_items, profile_pages (permission "inventory", Solana OS 2.3.0)
// ============================================================================

// One page of what the badge's owner holds. cursor: NULL or "" for the first page,
// else the previous result's "next" (badge_field_str(result, "next", ...); nil at the
// end). result: {items = {...}, next = "...", total = n} / {pages = {...}, next =
// "...", owned = n, total = n}; walk its list with badge_push_field, badge_len and
// badge_push_index, and read each entry with profile_item_info / profile_page_info.
typedef struct {
    char id[24];
    char kind[33];
    char name[41];
    char app[25];    // the store app that made it, "" if none
    char quest[49];  // the quest that gave it, "" if none
    int tradable;
} profile_item_t;

typedef struct {
    char id[49];
    char title[49];
    char category[16];
    char rarity[16];
    int32_t number;
    int32_t count;   // copies held
} profile_page_t;

static inline void profile_item_info(badge_val item, profile_item_t *out)
{
    memset(out, 0, sizeof *out);
    badge_field_str(item, "id", out->id, sizeof out->id);
    badge_field_str(item, "kind", out->kind, sizeof out->kind);
    badge_field_str(item, "name", out->name, sizeof out->name);
    badge_field_str(item, "app", out->app, sizeof out->app);
    badge_field_str(item, "quest", out->quest, sizeof out->quest);
    out->tradable = badge_field_bool(item, "tradable");
}

static inline void profile_page_info(badge_val page, profile_page_t *out)
{
    memset(out, 0, sizeof *out);
    badge_field_str(page, "id", out->id, sizeof out->id);
    badge_field_str(page, "title", out->title, sizeof out->title);
    badge_field_str(page, "category", out->category, sizeof out->category);
    badge_field_str(page, "rarity", out->rarity, sizeof out->rarity);
    out->number = badge_field_int(page, "number", 0);
    out->count = badge_field_int(page, "count", 0);
}

// Each wrapper names its function in a literal of its own: the store's code check credits
// a name to badge.h only where a wrapper spells it out (server/src/capi.ts).
static inline int profile_items(const char *cursor, badge_result_fn cb, void *user)
{
    badge__fn("profile.items");
    int n = cursor && cursor[0] ? 1 : 0;
    if (n) {
        sos_push_cstr(cursor);
    }
    return badge__call_with_cb(n, badge__tr_result, (badge__fnptr)cb, user);
}

static inline int profile_pages(const char *cursor, badge_result_fn cb, void *user)
{
    badge__fn("profile.pages");
    int n = cursor && cursor[0] ? 1 : 0;
    if (n) {
        sos_push_cstr(cursor);
    }
    return badge__call_with_cb(n, badge__tr_result, (badge__fnptr)cb, user);
}

// ============================================================================
// quest (permission "quest")
// ============================================================================

typedef struct {
    char id[40];
    char title[64];
    char step[64]; // the current step's title
} quest_t;

static inline void quest_info(badge_val q, quest_t *out)
{
    badge_field_str(q, "id", out->id, sizeof out->id);
    badge_field_str(q, "title", out->title, sizeof out->title);
    badge_field_str(q, "step", out->step, sizeof out->step);
}

static inline int quest_report(const char *event, const char *data_json, badge_result_fn cb, void *user)
{
    badge__fn("quest.report");
    sos_push_cstr(event);
    if (json_push(data_json ? data_json : "{}")) {
        sos_pop(2);
        return BADGE_ERR;
    }
    if (!cb) {
        return badge__call_ok(2);
    }
    return badge__call_with_cb(2, badge__tr_result, (badge__fnptr)cb, user);
}

// result: a list of quests (badge_len, badge_push_index, quest_info).
static inline int quest_active(badge_result_fn cb, void *user)
{
    badge__fn("quest.active");
    return badge__call_with_cb(0, badge__tr_result, (badge__fnptr)cb, user);
}

// ============================================================================
// http (permission "http", the app's hosts)
// ============================================================================

typedef struct {
    int32_t status;   // check it: a 404 is an answer too
    char type[64];    // Content-Type
    int truncated;    // the body was cut at about 3.5 KB
    badge_val body;   // the text: badge_str(res->body, buf, cap), or http_body()
    badge_val location; // a 3xx's Location (not followed), else nil
} http_response;

typedef void (*http_fn)(void *user, const http_response *res, const char *err);

typedef struct {
    const char *name, *value;
} http_header;

typedef struct {
    const char *method;  // NULL: GET, or POST with a body
    const char *url;     // https:// only
    const http_header *headers; // up to 8
    int nheaders;
    const char *body;    // NULL: none
    uint32_t body_len;   // 0: strlen(body)
    int json;            // body is JSON text: send it as a table (JSON, with its content type)
} http_req;

static inline int32_t http_body(const http_response *res, char *buf, uint32_t cap)
{
    return badge_str(res->body, buf, cap);
}

static inline int32_t badge__tr_http(void *ud, int32_t nargs)
{
    badge__fnptr fn;
    void *user;
    (void)nargs;
    if (!badge__slot_take(ud, &fn, &user)) {
        return 0;
    }
    char err[160];
    if (!sos_to_bool(1)) {
        if (!badge__argstr(2, err, sizeof err, NULL)) {
            memcpy(err, "failed", 7);
        }
        ((http_fn)fn)(user, NULL, err);
        return 0;
    }
    http_response r;
    memset(&r, 0, sizeof r);
    badge_val t = badge_arg(2);
    r.status = badge_field_int(t, "status", 0);
    badge_field_str(t, "type", r.type, sizeof r.type);
    r.truncated = badge_field_bool(t, "truncated");
    r.body = badge_push_field(t, "body");
    r.location = badge_push_field(t, "location");
    ((http_fn)fn)(user, &r, NULL);
    sos_pop(2);
    return 0;
}

static inline void badge__push_headers(const http_header *h, int n)
{
    sos_new_table();
    for (int i = 0; i < n; i++) {
        sos_push_cstr(h[i].value);
        sos_set(-2, h[i].name, badge__len(h[i].name));
    }
}

static inline int http_get(const char *url, http_fn cb, void *user)
{
    badge__fn("http.get");
    sos_push_cstr(url);
    return badge__call_with_cb(1, badge__tr_http, (badge__fnptr)cb, user);
}

static inline int http_get_headers(const char *url, const http_header *h, int n, http_fn cb, void *user)
{
    badge__fn("http.get");
    sos_push_cstr(url);
    badge__push_headers(h, n);
    return badge__call_with_cb(2, badge__tr_http, (badge__fnptr)cb, user);
}

// body: text, sent as it is (text/plain; charset=utf-8).
static inline int http_post(const char *url, const char *body, http_fn cb, void *user)
{
    badge__fn("http.post");
    sos_push_cstr(url);
    sos_push_cstr(body ? body : "");
    return badge__call_with_cb(2, badge__tr_http, (badge__fnptr)cb, user);
}

// json: JSON text, sent as JSON (application/json).
static inline int http_post_json(const char *url, const char *json, http_fn cb, void *user)
{
    badge__fn("http.post");
    sos_push_cstr(url);
    if (json_push(json)) {
        sos_pop(2);
        return BADGE_ERR;
    }
    return badge__call_with_cb(2, badge__tr_http, (badge__fnptr)cb, user);
}

static inline int http_request(const http_req *q, http_fn cb, void *user)
{
    badge__fn("http.request");
    sos_new_table();
    badge__sets("method", q->method);
    badge__sets("url", q->url);
    if (q->headers && q->nheaders) {
        badge__push_headers(q->headers, q->nheaders);
        badge__set("headers");
    }
    if (q->body) {
        if (q->json) {
            if (json_push(q->body)) {
                sos_pop(2);
                return BADGE_ERR;
            }
        } else {
            sos_push_str(q->body, q->body_len ? q->body_len : badge__len(q->body));
        }
        badge__set("body");
    }
    return badge__call_with_cb(1, badge__tr_http, (badge__fnptr)cb, user);
}

// ============================================================================
// ws (permission "http", the app's hosts; Solana OS 0.5.1)
// ============================================================================

enum { WS_EV_OPEN, WS_EV_MESSAGE, WS_EV_CLOSE };
enum { WS_CONNECTING, WS_OPEN, WS_CLOSED };

typedef struct {
    int type;           // WS_EV_*
    const char *data;   // MESSAGE: the bytes (<= 4 KB), NUL-terminated
    uint32_t len;
    const char *reason; // CLOSE: "closed", "host closed", "lost", "offline", ...
    int32_t code;       // CLOSE: the host's close code, or -1
} ws_event;

typedef void (*ws_fn)(void *user, const ws_event *ev);

static inline int32_t badge__tr_ws(void *ud, int32_t nargs)
{
    uint32_t tok = (uint32_t)(uintptr_t)ud;
    badge__slot *s = badge__slot_at(tok);
    (void)nargs;
    if (!s) {
        return 0;
    }
    ws_fn fn = (ws_fn)s->fn;
    void *user = s->user;
    char what[12], reason[48];
    ws_event ev;
    memset(&ev, 0, sizeof ev);
    ev.code = -1;
    badge__argstr(1, what, sizeof what, NULL);
    if (!strcmp(what, "open")) {
        ev.type = WS_EV_OPEN;
    } else if (!strcmp(what, "message")) {
        ev.type = WS_EV_MESSAGE;
        ev.data = badge__argstr(2, badge__buf, sizeof badge__buf, &ev.len);
    } else if (!strcmp(what, "close")) {
        ev.type = WS_EV_CLOSE;
        ev.reason = badge__argstr(2, reason, sizeof reason, NULL);
        if (sos_type(3) == SOS_INT) {
            ev.code = sos_to_int(3);
        }
        s->used = 0; // always the last event
    } else {
        return 0;
    }
    if (fn) {
        fn(user, &ev);
    }
    return 0;
}

// Opens a WebSocket (wss://, to one of the app's hosts); protocols may be NULL.
static inline ws_socket ws_open(const char *url, const char *const *protocols, int nprotocols, ws_fn cb, void *user)
{
    ws_socket w = {0};
    badge__fn("ws.open");
    sos_push_cstr(url);
    sos_new_table();
    if (protocols && nprotocols) {
        badge__push_strings(protocols, nprotocols);
        badge__set("protocols");
    }
    uint32_t tok = badge__push_cb(badge__tr_ws, (badge__fnptr)cb, user, BADGE__OWNED);
    if (!tok) {
        sos_pop(3);
        return w;
    }
    w = badge__call_obj(3);
    badge__slot *s = badge__slot_at(tok);
    if (w.ref && s) {
        s->tag = w.ref;
    } else if (!w.ref) {
        badge__slot_free(tok);
    }
    return w;
}

static inline int ws_send_bytes(ws_socket w, const void *data, uint32_t len)
{
    if (badge__method(w, "send")) {
        return BADGE_ERR;
    }
    badge__push_bytes(data, len);
    return badge__call_ok(2);
}

static inline int ws_send(ws_socket w, const char *text)
{
    return ws_send_bytes(w, text, badge__len(text));
}

static inline int ws_send_json(ws_socket w, const char *json) // sent as a table, re-encoded
{
    if (badge__method(w, "send")) {
        return BADGE_ERR;
    }
    if (json_push(json)) {
        sos_pop(2);
        return BADGE_ERR;
    }
    return badge__call_ok(2);
}

static inline int ws_close(ws_socket w) // the close event follows
{
    return badge__method(w, "close") ? BADGE_ERR : badge__call_ok(1);
}

static inline int ws_state(ws_socket w) // WS_CONNECTING, WS_OPEN, WS_CLOSED
{
    char s[16];
    if (badge__method(w, "state") || badge__call_str(1, s, sizeof s) < 0) {
        return BADGE_ERR;
    }
    return !strcmp(s, "open") ? WS_OPEN : !strcmp(s, "connecting") ? WS_CONNECTING : WS_CLOSED;
}

// ============================================================================
// rpc (permission "rpc", Solana OS 0.5.2)
// ============================================================================

// Solana JSON-RPC: params is the params array as JSON (NULL: none), cluster
// "mainnet" (NULL) or "devnet". result: the call's result (integers beyond
// 32 bits come as decimal strings).
static inline int rpc_call(const char *method, const char *params_json, const char *cluster, badge_result_fn cb,
                           void *user)
{
    badge__fn("rpc.call");
    sos_push_cstr(method);
    if (!params_json) {
        sos_push_nil();
    } else if (json_push(params_json)) {
        sos_pop(2);
        return BADGE_ERR;
    }
    int n = 2;
    if (cluster) {
        sos_new_table();
        badge__sets("cluster", cluster);
        n = 3;
    }
    return badge__call_with_cb(n, badge__tr_result, (badge__fnptr)cb, user);
}

// ============================================================================
// crypto and solana (always allowed, Solana OS 2.1.0)
// ============================================================================

// Reads the one result, a string of exactly n bytes, into out.
static inline int badge__call_bytes(int32_t nargs, uint8_t *out, uint32_t n)
{
    char tmp[129];
    if (n > 128) {
        badge__seterr("too long");
        return BADGE_ERR;
    }
    int32_t got = badge__call_str(nargs, tmp, n + 1);
    if (got != (int32_t)n) {
        if (got >= 0) {
            badge__seterr("unexpected length");
        }
        return BADGE_ERR;
    }
    memcpy(out, tmp, n);
    return 0;
}

static inline int crypto_sha256(const void *data, uint32_t len, uint8_t out[32])
{
    badge__fn("crypto.sha256");
    badge__push_bytes(data, len);
    return badge__call_bytes(1, out, 32);
}

static inline int crypto_on_curve(const uint8_t bytes[32]) // 1: a point of the Ed25519 curve
{
    badge__fn("crypto.on_curve");
    badge__push_bytes(bytes, 32);
    return badge__call_bool(1);
}

// 1 when sig (64 bytes) is key's (32 bytes) over msg (verify_strict).
static inline int crypto_verify(const uint8_t key[32], const void *msg, uint32_t len, const uint8_t sig[64])
{
    badge__fn("crypto.verify");
    badge__push_bytes(key, 32);
    badge__push_bytes(msg, len);
    badge__push_bytes(sig, 64);
    return badge__call_bool(3);
}

// Base58 of up to 128 bytes into out: its length (an address: 32..44).
static inline int32_t solana_encode(const void *bytes, uint32_t len, char *out, uint32_t cap)
{
    badge__fn("solana.encode");
    badge__push_bytes(bytes, len);
    return badge__call_str(1, out, cap);
}

// The bytes of base58 text: how many (check: an address is 32), or BADGE_ERR
// ("not base58", "too long").
static inline int32_t solana_decode(const char *text, uint8_t *out, uint32_t cap)
{
    char tmp[129];
    badge__fn("solana.decode");
    sos_push_cstr(text);
    int32_t n = badge__call_str(1, tmp, sizeof tmp);
    if (n < 0) {
        return BADGE_ERR;
    }
    if ((uint32_t)n > cap) {
        badge__seterr("buffer too small");
        return BADGE_ERR;
    }
    memcpy(out, tmp, (size_t)n);
    return n;
}

// A program-derived address (32 bytes) and its bump, as findProgramAddress.
static inline int solana_pda(const badge_bytes *seeds, int nseeds, const uint8_t program[32], uint8_t out[32],
                             int *bump)
{
    char tmp[33];
    badge__fn("solana.pda");
    sos_new_table();
    for (int i = 0; i < nseeds; i++) {
        badge__push_bytes(seeds[i].p, seeds[i].len);
        sos_seti(-2, i + 1);
    }
    badge__push_bytes(program, 32);
    if (badge__call(2, 2)) {
        return BADGE_ERR;
    }
    int ok = sos_type(-2) == SOS_STR && sos_to_str(-2, tmp, sizeof tmp) == 32;
    if (ok) {
        memcpy(out, tmp, 32);
        if (bump) {
            *bump = sos_to_int(-1);
        }
    } else {
        badge__seterr("no bump works");
    }
    sos_pop(2);
    return ok ? 0 : BADGE_ERR;
}

// ============================================================================
// service (permission "background", Solana OS 2.3.0, C_API.md "service")
// ============================================================================

// 1 in a service instance (started at on_service_start), 0 in the app.
static inline int sys_is_service(void)
{
    badge__fn("service.status");        // only a service has it
    int is = sos_type(-1) == SOS_FN;
    sos_pop(1);
    return is;
}

// service.send's answer: 0, or BADGE_ERR ("not running", the queue full, too big).
static inline int badge__call_sent(int32_t nargs)
{
    if (badge__call(nargs, 2)) {
        return BADGE_ERR;
    }
    int ok = sos_to_bool(-2);
    if (!ok) {
        if (sos_type(-1) == SOS_STR) {
            sos_to_str(-1, badge__err, sizeof badge__err);
        } else {
            badge__seterr("not running");
        }
    }
    sos_pop(2);
    return ok ? 0 : BADGE_ERR;
}

// In the app: start its service. The first time the badge asks the owner;
// cb(user, result, err): err NULL when it runs, else "denied", "full",
// "low battery", "busy", ... (LUA_API.md "service").
static inline int service_start(badge_result_fn cb, void *user)
{
    badge__fn("service.start");
    return badge__call_with_cb(0, badge__tr_result, (badge__fnptr)cb, user);
}

// Stops it (from either side); it won't start at boot until started again.
static inline int service_stop(void)
{
    badge__fn("service.stop");
    if (badge__call(0, 0)) {
        return BADGE_ERR;
    }
    return 0;
}

// In the app: 1 while its service runs.
static inline int service_running(void)
{
    badge__fn("service.running");
    return badge__call_bool(0);
}

// A message (JSON, <= 1 KB): from the app to the service's on_message(),
// from the service to the app's on_service() (only while the app is open).
static inline int service_send(const char *json)
{
    badge__fn("service.send");
    if (json_push(json)) {
        sos_pop(1);
        return BADGE_ERR;
    }
    return badge__call_sent(1);
}

// In the service: the line Services shows (<= 48 printable ASCII; "" = "Running").
static inline int service_status(const char *line)
{
    badge__fn("service.status");
    sos_push_cstr(line ? line : "");
    if (badge__call(1, 0)) {
        return BADGE_ERR;
    }
    return 0;
}

// In the service: a toast "<App>: text" (<= 80 characters), led 0xRRGGBB or
// 0; one every 10 s. 0, or BADGE_ERR when it was dropped.
static inline int service_notify(const char *text, uint32_t led)
{
    badge__fn("service.notify");
    sos_push_cstr(text ? text : "");
    sos_new_table();
    if (led) {
        sos_push_int((int32_t)(led & 0xFFFFFF));
        sos_set(-2, "led", 3);
    }
    if (!badge__call_bool(2)) {
        badge__seterr("dropped: one notice every 10 s");
        return BADGE_ERR;
    }
    return 0;
}

// ============================================================================
// gossip (permission "gossip", Solana OS 2.4.0; docs/C_API.md "gossip")
// ============================================================================

// Reading (any app with "gossip", services too). Times are unix seconds.

#define GOSSIP_ADDR 45      // a base58 address and its NUL

typedef struct {
    char id[8];             // this badge
    int on;                 // gossip runs (Settings > Gossip, claimed)
    int32_t synced;         // the last sync, 0 = none since the badge started
    int32_t incubating;     // programs exposed, waiting for the server
    char cls;               // 'r' RPC Node, 'v' Validator, 'i' Indexer, 'b' Builder, 0 none
    int32_t cls_at;         // when the class may change again
    int32_t stake, rank, credits;       // rank 0 Localnet .. 3 Mainnet
    int32_t held, deployed, deploys, adopted, boost, items_n;
    int32_t nslots, ninbox;
    char act[GOSSIP_ADDR];  // the program it gossips, "" none
    int pub;                // shown on the Network board
    int earns;
    char why[72];           // when it doesn't earn: why
    int lead;               // the "May become a leader" setting
    int32_t name_nodes;     // adoptions before a program can be named (Cfg nameNodes)
    int32_t ach_n, ach_pts; // achievements earned and their points (Node.ach)
    char site[96];          // the website's address from hello ("" not told yet), for a "how to play" link
} gossip_me_t;

// The node: 0, or BADGE_ERR while the badge is unclaimed ("not linked").
static inline int gossip_me(gossip_me_t *out)
{
    memset(out, 0, sizeof *out);
    badge__fn("gossip.me");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val m = badge_top();
    int ok = badge_type(m) == SOS_TABLE;
    if (ok) {
        char c[2];
        badge_field_str(m, "id", out->id, sizeof out->id);
        out->on = badge_field_bool(m, "on");
        out->synced = badge_field_int(m, "synced", 0);
        out->incubating = badge_field_int(m, "incubating", 0);
        out->cls = badge_field_str(m, "cls", c, sizeof c) == 1 ? c[0] : 0;
        out->cls_at = badge_field_int(m, "clsAt", 0);
        out->stake = badge_field_int(m, "stake", 0);
        out->rank = badge_field_int(m, "rank", 0);
        out->credits = badge_field_int(m, "credits", 0);
        out->held = badge_field_int(m, "held", 0);
        out->deployed = badge_field_int(m, "deployed", 0);
        out->deploys = badge_field_int(m, "deploys", 0);
        out->adopted = badge_field_int(m, "adopted", 0);
        out->boost = badge_field_int(m, "boost", 0);
        out->items_n = badge_field_int(m, "itemsN", 0);
        badge_val s = badge_push_field(m, "slots");
        out->nslots = (int32_t)badge_len(s);
        sos_pop(1);
        s = badge_push_field(m, "inbox");
        out->ninbox = (int32_t)badge_len(s);
        sos_pop(1);
        badge_field_str(m, "act", out->act, sizeof out->act);
        out->pub = badge_field_bool(m, "pub");
        out->earns = badge_field_bool(m, "earns");
        badge_field_str(m, "why", out->why, sizeof out->why);
        out->lead = badge_field_bool(m, "lead");
        out->name_nodes = badge_field_int(m, "name_nodes", 50);
        badge_field_str(m, "site", out->site, sizeof out->site);
        badge_val a = badge_push_field(m, "ach");
        if (badge_type(a) == SOS_TABLE) {
            out->ach_n = badge_field_int(a, "n", 0);
            out->ach_pts = badge_field_int(a, "pts", 0);
        }
        sos_pop(1);
    } else {
        badge__seterr("not linked");
    }
    sos_pop(1);
    return ok ? 0 : BADGE_ERR;
}

// The whole Node (with items, effects, immunity and objectives) as JSON:
// its length, or BADGE_ERR.
static inline int32_t gossip_me_json(char *buf, uint32_t cap)
{
    badge__fn("gossip.me");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    if (sos_type(-1) != SOS_TABLE) {
        sos_pop(1);
        badge__seterr("not linked");
        return BADGE_ERR;
    }
    return badge__encode_top(buf, cap);
}

enum { GOSSIP_COMMON, GOSSIP_RARE, GOSSIP_EPIC, GOSSIP_LEGENDARY };

// A program: its genome (docs/GOSSIP.md §3) and, from its record, the rest.
typedef struct {
    char a[GOSSIP_ADDR];
    char par[GOSSIP_ADDR];  // "" for a root (or no record)
    char name[17];          // "" unnamed
    int32_t gen;            // generation, 0 for a root
    int32_t nodes;          // adoptions, -1 when not known
    int verified;           // the record's signature checked
    int spam;
    uint32_t colour;        // 0xRRGGBB, also the LED colour
    int32_t hue, body, eyes, marks, mark_seed;
    int32_t traits[3], ntraits;     // 0 Gossip-native .. 5 Off-peak
    int32_t vir, hard, stab;        // 1..10
    int32_t rarity;                 // GOSSIP_COMMON .. GOSSIP_LEGENDARY
} gossip_program_t;

static inline void badge__gossip_prog(badge_val p, gossip_program_t *out)
{
    static const char *const rar[] = {"common", "rare", "epic", "legendary"};
    char r[12];
    memset(out, 0, sizeof *out);
    badge_field_str(p, "a", out->a, sizeof out->a);
    badge_field_str(p, "par", out->par, sizeof out->par);
    badge_field_str(p, "name", out->name, sizeof out->name);
    out->gen = badge_field_int(p, "gen", 0);
    out->nodes = badge_field_int(p, "nodes", -1);
    out->verified = badge_field_bool(p, "verified");
    out->spam = badge_field_bool(p, "spam");
    out->colour = (uint32_t)badge_field_int(p, "colour", 0);
    out->hue = badge_field_int(p, "hue", 0);
    out->body = badge_field_int(p, "body", 0);
    out->eyes = badge_field_int(p, "eyes", 0);
    out->marks = badge_field_int(p, "marks", 0);
    out->mark_seed = badge_field_int(p, "mark_seed", 0);
    badge_val t = badge_push_field(p, "traits");
    out->ntraits = (int32_t)badge_len(t);
    for (int i = 0; i < out->ntraits && i < 3; i++) {
        out->traits[i] = badge_int(badge_push_index(t, i));
        sos_pop(1);
    }
    sos_pop(1);
    out->vir = badge_field_int(p, "vir", 0);
    out->hard = badge_field_int(p, "hard", 0);
    out->stab = badge_field_int(p, "stab", 0);
    badge_field_str(p, "rarity", r, sizeof r);
    for (int i = 0; i < 4; i++) {
        if (!strcmp(r, rar[i])) {
            out->rarity = i;
        }
    }
}

static inline int badge__gossip_one(int nargs, gossip_program_t *out, const char *missing)
{
    if (badge__call(nargs, 1)) {
        return BADGE_ERR;
    }
    int ok = sos_type(-1) == SOS_TABLE;
    if (ok) {
        badge__gossip_prog(badge_top(), out);
    } else {
        memset(out, 0, sizeof *out);
        badge__seterr(missing);
    }
    sos_pop(1);
    return ok ? 0 : BADGE_ERR;
}

// A program this badge holds a record of: 0, or BADGE_ERR ("unknown").
static inline int gossip_program(const char *a, gossip_program_t *out)
{
    badge__fn("gossip.program");
    sos_push_cstr(a ? a : "");
    return badge__gossip_one(1, out, "unknown");
}

// Any address's genome alone (pure): 0, or BADGE_ERR ("bad address").
static inline int gossip_genome(const char *a, gossip_program_t *out)
{
    badge__fn("gossip.genome");
    sos_push_cstr(a ? a : "");
    return badge__gossip_one(1, out, "bad address");
}

// Slot i (0-based) or inbox entry i: 1 with *out filled, 0 when the slot is
// empty or past the end, BADGE_ERR on an error. Slots and the inbox count are
// in gossip_me (nslots, ninbox).
static inline int badge__gossip_held(const char *which, int i, gossip_program_t *out)
{
    memset(out, 0, sizeof *out);
    badge__fn("gossip.programs");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    int got = 0;
    if (sos_type(-1) == SOS_TABLE) {
        badge_val l = badge_push_field(badge_top(), which);
        if (i >= 0 && i < (int)badge_len(l)) {
            badge_val p = badge_push_index(l, i);
            if (badge_type(p) == SOS_TABLE) {
                badge__gossip_prog(p, out);
                got = 1;
            }
            sos_pop(1);
        }
        sos_pop(1);
    }
    sos_pop(1);
    return got;
}
static inline int gossip_slot(int i, gossip_program_t *out)
{
    return badge__gossip_held("slots", i, out);
}
static inline int gossip_inbox(int i, gossip_program_t *out)
{
    return badge__gossip_held("inbox", i, out);
}

typedef struct {
    char id[8];
    char name[25];
    int role;               // a role identity (Leader, MEV Bot, ...), not a badge
    char ro;                // its role: 'l', 'm', 'a', 'z'; 0 for a badge
    int real;               // the server lists that role as live
    char cls;               // 'r','v','i','b', 0 none or not heard
    int32_t rssi;
    char st[GOSSIP_ADDR];   // the program it gossips, "" none
    int32_t boost;
} gossip_peer_t;

// The radar, strongest first: how many (<= 20), or BADGE_ERR.
static inline int gossip_nearby(gossip_peer_t *out, int max)
{
    badge__fn("gossip.nearby");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    int n = (int)badge_len(t);
    for (int i = 0; i < n && i < max; i++) {
        badge_val p = badge_push_index(t, i);
        gossip_peer_t *o = &out[i];
        char k[8], c[2];
        memset(o, 0, sizeof *o);
        badge_field_str(p, "id", o->id, sizeof o->id);
        badge_field_str(p, "name", o->name, sizeof o->name);
        badge_field_str(p, "kind", k, sizeof k);
        o->role = !strcmp(k, "role");
        o->ro = badge_field_str(p, "role", c, sizeof c) == 1 ? c[0] : 0;
        o->real = badge_field_bool(p, "real");
        o->cls = badge_field_str(p, "class", c, sizeof c) == 1 ? c[0] : 0;
        o->rssi = badge_field_int(p, "rssi", 0);
        badge_field_str(p, "st", o->st, sizeof o->st);
        o->boost = badge_field_int(p, "boost", 0);
        sos_pop(1);
    }
    sos_pop(1);
    return n;
}

enum { GOSSIP_HEARING, GOSSIP_EXPOSED, GOSSIP_INCUBATING };
typedef struct {
    char a[GOSSIP_ADDR];
    int32_t pct;            // 0..100 of the way to exposed
    int32_t state;          // GOSSIP_HEARING, GOSSIP_EXPOSED, GOSSIP_INCUBATING
    char from[8];
    int32_t rssi;
} gossip_heard_t;

// The programs being heard (<= 8): how many, or BADGE_ERR.
static inline int gossip_hearing(gossip_heard_t *out, int max)
{
    badge__fn("gossip.hearing");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    badge_val t = badge_top();
    int n = (int)badge_len(t);
    for (int i = 0; i < n && i < max; i++) {
        badge_val p = badge_push_index(t, i);
        char st[12];
        badge_field_str(p, "a", out[i].a, sizeof out[i].a);
        out[i].pct = badge_field_int(p, "pct", 0);
        badge_field_str(p, "state", st, sizeof st);
        out[i].state = !strcmp(st, "incubating") ? GOSSIP_INCUBATING : !strcmp(st, "exposed") ? GOSSIP_EXPOSED : GOSSIP_HEARING;
        badge_field_str(p, "from", out[i].from, sizeof out[i].from);
        out[i].rssi = badge_field_int(p, "rssi", 0);
        sos_pop(1);
    }
    sos_pop(1);
    return n;
}

// In on_gossip(): the event (badge_arg(1)) as JSON, and its kind ("exposed",
// "result", "node", "event", and the role side's), each a length or BADGE_ERR.
static inline int32_t gossip_event_json(char *buf, uint32_t cap)
{
    return json_encode(badge_arg(1), buf, cap);
}
static inline int32_t gossip_event_kind(char *buf, uint32_t cap)
{
    return badge_field_str(badge_arg(1), "t", buf, cap);
}

// Acting: the Lab (gossip-lab) only; elsewhere BADGE_ERR "lab only". Each
// queues an action for the next sync: 0, or BADGE_ERR ("busy" with 4
// waiting, "gossip is off", or the argument that's wrong). The answer comes
// as on_gossip {t = "result"}. Slots are 0-based here (1-based in Lua).
static inline int gossip_set_class(char c)
{
    char s[2] = {c, 0};
    badge__fn("gossip.set_class");
    sos_push_cstr(s);
    return badge__call_ok(1);
}
static inline int gossip_activate(const char *a)
{
    badge__fn("gossip.activate");
    sos_push_cstr(a ? a : "");
    return badge__call_ok(1);
}
static inline int gossip_place(const char *a, int slot)
{
    badge__fn("gossip.place");
    sos_push_cstr(a ? a : "");
    sos_push_int(slot + 1);
    return badge__call_ok(2);
}
static inline int gossip_drop(int slot)
{
    badge__fn("gossip.drop");
    sos_push_int(slot + 1);
    return badge__call_ok(1);
}
// item: a Deploy Buffer's or Genesis Relic's id, or NULL for the free deploy.
static inline int gossip_deploy(const char *item)
{
    badge__fn("gossip.deploy");
    if (item) {
        sos_push_cstr(item);
    }
    return badge__call_ok(item ? 1 : 0);
}
// p, q: programs or NULL; trait: 0..5 or -1.
static inline int gossip_use(const char *item, const char *p, const char *q, int trait)
{
    badge__fn("gossip.use");
    sos_push_cstr(item ? item : "");
    sos_new_table();
    if (p) {
        badge__sets("p", p);
    }
    if (q) {
        badge__sets("q", q);
    }
    if (trait >= 0) {
        badge__seti("trait", trait);
    }
    return badge__call_ok(2);
}
static inline int gossip_name(const char *a, const char *text)
{
    badge__fn("gossip.name");
    sos_push_cstr(a ? a : "");
    sos_push_cstr(text ? text : "");
    return badge__call_ok(2);
}
static inline int gossip_public(int on)
{
    badge__fn("gossip.public");
    sos_push_bool(on);
    return badge__call_ok(1);
}
// The "May become a leader" setting.
static inline int gossip_lead(int on)
{
    badge__fn("gossip.lead");
    sos_push_bool(on);
    return badge__call_ok(1);
}

// The role side:

// This badge's role (gossip.role()): kind "" (none), "offer", "session" or "ended".
typedef struct {
    char kind[8];
    int32_t sid;
    char ro;                // 'l' Leader, 'm' MEV Bot, 'a' Anonymous Deployer, 'z' Byzantine Leader
    char id[8];             // session: the role's id on the air
    char name[25];          // session: its name on the air
    int32_t since, until;   // unix seconds (offer: until only)
    int32_t left;           // offer: seconds before it accepts by itself; session: seconds to go
    int answer;             // offer: 1 yes, 0 no, -1 not answered yet
    int on_air;
    int32_t boost;
    char st[4][45];         // session: the program(s) it gossips
    int nst;
    int32_t bpm, beats;     // a boss
    int32_t min_beats;      // a boss: the block can't be rooted before this beat (2.4.0, bossMinBeats)
    char on_air_p[45];      // session: the program in its HELLO now ("" none; a Leader's block turns every 10 s)
    char by[12];            // ended: why ("time", "owner" ...)
    int32_t stake, lamps;   // ended: what it paid
} gossip_role_t;

// 1 and *out filled when there is an offer, a session or a recent end; 0 when none.
static inline int gossip_role(gossip_role_t *out)
{
    memset(out, 0, sizeof *out);
    out->answer = -1;
    badge__fn("gossip.role");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    if (sos_type(-1) != SOS_TABLE) {
        sos_pop(1);
        return 0;
    }
    badge_val t = badge_top();
    const char *kinds[] = {"offer", "ended"};
    int found = 0;
    for (int k = 0; k < 2 && !found; k++) {
        if (badge_field_type(t, kinds[k]) == SOS_TABLE) {
            badge_val o = badge_push_field(t, kinds[k]);
            strcpy(out->kind, kinds[k]);
            out->sid = badge_field_int(o, "sid", 0);
            char ro[4] = "";
            badge_field_str(o, "ro", ro, sizeof ro);
            out->ro = ro[0];
            out->until = badge_field_int(o, "until", 0);
            out->left = badge_field_int(o, "left", 0);
            if (badge_field_type(o, "answer") != SOS_NIL) {
                out->answer = badge_field_bool(o, "answer");
            }
            badge_field_str(o, "by", out->by, sizeof out->by);
            out->stake = badge_field_int(o, "stake", 0);
            out->lamps = badge_field_int(o, "lamps", 0);
            sos_pop(1);
            found = 1;
        }
    }
    if (!found) {
        strcpy(out->kind, "session");
        out->sid = badge_field_int(t, "sid", 0);
        char ro[4] = "";
        badge_field_str(t, "ro", ro, sizeof ro);
        out->ro = ro[0];
        badge_field_str(t, "id", out->id, sizeof out->id);
        badge_field_str(t, "n", out->name, sizeof out->name);
        out->since = badge_field_int(t, "since", 0);
        out->until = badge_field_int(t, "until", 0);
        out->left = badge_field_int(t, "left", 0);
        out->on_air = badge_field_bool(t, "on_air");
        badge_field_str(t, "on_air_p", out->on_air_p, sizeof out->on_air_p);
        out->boost = badge_field_int(t, "boost", 0);
        if (badge_field_type(t, "st") == SOS_TABLE) {
            badge_val st = badge_push_field(t, "st");
            uint32_t n = badge_len(st);
            for (uint32_t i = 0; i < n && i < 4; i++) {
                badge_val a = badge_push_index(st, (int32_t)i);
                if (badge_str(a, out->st[out->nst], sizeof out->st[0]) >= 0) {
                    out->nst++;
                }
                sos_pop(1);
            }
            sos_pop(1);
        }
        if (badge_field_type(t, "boss") == SOS_TABLE) {
            badge_val b = badge_push_field(t, "boss");
            out->bpm = badge_field_int(b, "bpm", 0);
            out->beats = badge_field_int(b, "beats", 0);
            out->min_beats = badge_field_int(b, "minBeats", 60);
            sos_pop(1);
        }
    }
    sos_pop(1);
    return 1;
}

// The fight heard nearby (gossip.boss()), beat and ms moved forward to now.
typedef struct {
    char id[8];             // the boss's role id
    int32_t sid, beat, ms;  // ms: to the next beat (phase 0: to beat 0)
    int32_t bpm, fork;      // fork: the fork beat, -1 none
    int32_t p, phase;       // p: % of voters confirmed; phase 0 countdown, 1 fight, 2 players won, 3 boss won
    int32_t rssi;
    int real;               // the server lists that role as live
    int32_t min_beats;      // the block can't be rooted before this beat (bossMinBeats; 60 when not heard)
} gossip_boss_t;

static inline void badge__gossip_boss(badge_val b, gossip_boss_t *out)
{
    badge_field_str(b, "id", out->id, sizeof out->id);
    out->sid = badge_field_int(b, "sid", 0);
    out->beat = badge_field_int(b, "beat", 0);
    out->ms = badge_field_int(b, "ms", 0);
    out->bpm = badge_field_int(b, "bpm", 0);
    out->fork = badge_field_int(b, "fork", -1);
    out->p = badge_field_int(b, "p", 0);
    out->phase = badge_field_int(b, "phase", 0);
    out->rssi = badge_field_int(b, "rssi", 0);
    out->real = badge_field_bool(b, "real");
    out->min_beats = badge_field_int(b, "minBeats", 60);
}

// 1 and *out filled while a fight is heard, else 0.
static inline int gossip_boss(gossip_boss_t *out)
{
    memset(out, 0, sizeof *out);
    badge__fn("gossip.boss");
    if (badge__call(0, 1)) {
        return BADGE_ERR;
    }
    int have = sos_type(-1) == SOS_TABLE;
    if (have) {
        badge__gossip_boss(badge_top(), out);
    }
    sos_pop(1);
    return have;
}

// In on_gossip() with t "boss": the fight as gossip_boss gives it.
static inline void gossip_boss_arg(gossip_boss_t *out)
{
    memset(out, 0, sizeof *out);
    badge__gossip_boss(badge_arg(1), out);
}

// The Lab only (others: BADGE_ERR, "lab only"). 0 when done or queued, else
// BADGE_ERR and badge_error() says why (LUA_API.md "gossip").
static inline int gossip_role_answer(int yes)
{
    badge__fn("gossip.role_answer");
    sos_push_bool(yes);
    return badge__call_ok(1);
}
static inline int gossip_role_end(void)
{
    badge__fn("gossip.role_end");
    return badge__call_ok(0);
}
static inline int gossip_bid(const char *role, const char *addr, int fee)
{
    badge__fn("gossip.bid");
    sos_push_cstr(role ? role : "");
    sos_push_cstr(addr ? addr : "");
    sos_push_bool(fee);
    return badge__call_ok(3);
}
static inline int gossip_claim(const char *role, int32_t c)
{
    badge__fn("gossip.claim");
    sos_push_cstr(role ? role : "");
    sos_push_int(c);
    return badge__call_ok(2);
}
static inline int gossip_cure(const char *id)
{
    badge__fn("gossip.cure");
    sos_push_cstr(id ? id : "");
    return badge__call_ok(1);
}
// During a fight: your votes in time and lockout (0-32); the OS paces the sends.
static inline int gossip_vote(int32_t votes, int32_t lockout)
{
    badge__fn("gossip.vote");
    sos_push_int(votes);
    sos_push_int(lockout);
    return badge__call_ok(2);
}
static inline int gossip_fork(void)
{
    badge__fn("gossip.fork");
    return badge__call_ok(0);
}

// A Leader's block: <= 4 programs and the badge whose bid each was ("" none).
typedef struct {
    char p[45];
    char by[8];
} gossip_pick_t;
static inline int gossip_block(const gossip_pick_t *picks, int n)
{
    badge__fn("gossip.block");
    sos_new_table();
    for (int i = 0; i < n; i++) {
        sos_new_table();
        badge_set_str("p", picks[i].p);
        badge_set_str("by", picks[i].by);
        sos_seti(-2, i + 1);
    }
    return badge__call_ok(1);
}

// A Leader's bids heard, latest per badge: how many filled (<= max), 0 when
// not a Leader, or BADGE_ERR.
typedef struct {
    char from[8];
    char name[25];
    char p[45];
    int fee;
    int32_t rssi, age;      // age: seconds since it came
} gossip_bid_t;
static inline int gossip_bids(gossip_bid_t *out, int max)
{
    badge__fn("gossip.bids");
    if (badge__call(0, 2)) {
        return BADGE_ERR;
    }
    if (sos_type(-2) != SOS_TABLE) {
        int err = sos_type(-1) == SOS_STR;
        if (err) {
            sos_to_str(-1, badge__err, sizeof badge__err);
        }
        sos_pop(2);
        return err ? BADGE_ERR : 0;
    }
    sos_pop(1);                         // the second result (nil)
    badge_val t = badge_top();
    int n = (int)badge_len(t);
    n = n < max ? n : max;
    for (int i = 0; i < n; i++) {
        badge_val b = badge_push_index(t, i);
        memset(&out[i], 0, sizeof out[i]);
        badge_field_str(b, "from", out[i].from, sizeof out[i].from);
        badge_field_str(b, "name", out[i].name, sizeof out[i].name);
        badge_field_str(b, "p", out[i].p, sizeof out[i].p);
        out[i].fee = badge_field_bool(b, "fee");
        out[i].rssi = badge_field_int(b, "rssi", 0);
        out[i].age = badge_field_int(b, "age", 0);
        sos_pop(1);
    }
    sos_pop(1);
    return n;
}

// The boss's voters: 1 and *out filled while this badge is the boss, else 0.
typedef struct {
    int32_t voters, conf, fin, p;   // the last 10 s: voters, confirmed, finalized, % confirmed
    int32_t all, beat, beats, fork, phase;
    int32_t min_beats;              // no rooting before this beat
} gossip_voters_t;
static inline int gossip_voters(gossip_voters_t *out)
{
    memset(out, 0, sizeof *out);
    badge__fn("gossip.voters");
    if (badge__call(0, 2)) {
        return BADGE_ERR;
    }
    if (sos_type(-2) != SOS_TABLE) {
        int err = sos_type(-1) == SOS_STR;
        if (err) {
            sos_to_str(-1, badge__err, sizeof badge__err);
        }
        sos_pop(2);
        return err ? BADGE_ERR : 0;
    }
    sos_pop(1);
    badge_val v = badge_top();
    out->voters = badge_field_int(v, "voters", 0);
    out->conf = badge_field_int(v, "conf", 0);
    out->fin = badge_field_int(v, "fin", 0);
    out->p = badge_field_int(v, "p", 0);
    out->all = badge_field_int(v, "all", 0);
    out->beat = badge_field_int(v, "beat", 0);
    out->beats = badge_field_int(v, "beats", 0);
    out->fork = badge_field_int(v, "fork", -1);
    out->phase = badge_field_int(v, "phase", 0);
    out->min_beats = badge_field_int(v, "minBeats", 60);
    sos_pop(1);
    return 1;
}

#ifdef __cplusplus
}
#endif
