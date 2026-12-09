#pragma once

// Solana OS app manager.
//
// One app runs at a time. The OS owns the status bar and hands the app a root
// container. Every app callback runs on the OS task with the LVGL lock held,
// so apps may touch LVGL freely there, and must not block for long. Work that
// blocks (scans, SD I/O) belongs in the app's own task or driver callbacks;
// on_tick then renders the results.

#include <stdbool.h>
#include "lvgl.h"
#include "os_keys.h"
#include "theme.h"
#include "os_battery.h"   // the battery as the OS reads it (2.4.0)

#define OS_TICK_MS      100

typedef struct {
    const char *id;                 // short name for the console: "open wifi"
    const char *name;               // launcher / status bar title
    const char *symbol;             // LV_SYMBOL_* launcher icon, or NULL to use icon
    const lv_image_dsc_t *icon;
    uint32_t accent;
    void (*on_enter)(lv_obj_t *root);
    void (*on_exit)(void);          // stop tasks/radios/timers, free memory
    bool (*on_key)(os_key_t key, bool repeat);  // false = not handled (Back then exits)
    void (*on_tick)(void);          // every OS_TICK_MS
    void (*on_button)(uint32_t bit); // optional: raw presses instead of keys (calibration)
    bool (*visible)(void);          // optional: in the launcher only while true (Beacon); "open <id>" works anyway
    // optional (2.5.0): a key whose press on_key got was let go, held_ms after it went down.
    // Never HOME; never a key a dialog or the OS took; a console "key" is a press and its release.
    void (*on_key_up)(os_key_t key, uint32_t held_ms);
    // optional: the force-close combination (SELECT + CANCEL held 5 s) fired. Called from
    // the timer task, not the OS task, while the app may be stuck: only set flags the app
    // watches so it stops soon (never take the LVGL lock, never block). The OS then goes
    // home and runs on_exit on the OS task as for any exit.
    void (*on_abort)(void);
} os_app_t;

// apps/registry.c
extern const os_app_t *const os_apps[];
extern const int os_app_count;
extern const os_app_t os_launcher;
extern const os_app_t os_calibrate;     // hidden system app
extern const os_app_t app_update;       // hidden: Settings > Software update (apps/update)
extern const os_app_t app_sound;        // hidden: Settings > Sound (apps/sound, the audio module)

void os_start(void);
void os_splash(void);

// Safe from any task. Takes effect after the current callback returns.
void os_launch(const os_app_t *app);
void os_launch_id(const char *id);
void os_inject_key(os_key_t key);

// Run fn(arg) on the OS task with the LVGL lock held, after the current
// callback. Safe from any task (mesh handlers, API callbacks, timers). Returns
// false if the queue is full; then fn is not called.
bool os_post(void (*fn)(void *arg), void *arg);
void os_toast(const char *fmt, ...);         // any task
// The toast's rows on screen while one shows (y0..y1, inclusive), for a C
// app's frames past LVGL (ui_frame), which keep off them. LVGL locked.
bool os_toast_rows(int *y0, int *y1);
// Calls cb once, on the OS task, the first time the battery sense says USB
// power (over 4.3 V, the status bar's rule; also when there is no battery
// sense), now if it already does. One callback at a time; any task.
void os_on_usb_power(void (*cb)(void));
const os_app_t *os_current(void);

// Fullscreen (2.6.0): the app uses the whole 320 x 240 display, the status bar hidden. An app
// opts in once, when it is entered (the Lua host does for a manifest's "fullscreen": true),
// and the OS puts the status bar and the 320 x 218 area back when it exits. OS task, LVGL
// locked. os_root_y() / os_root_h() are the app area's top and height now; anything that
// sizes itself to the app area uses them instead of OS_STATUS_H / OS_ROOT_H.
void os_set_fullscreen(bool on);
bool os_fullscreen(void);
int os_root_y(void);
int os_root_h(void);

// Force-close combination (2.6.0): SELECT and CANCEL held together for OS_FC_HOLD_MS (5 s)
// close the app on screen and go home, from the button task and a timer, not the OS task or
// the app: an app that is hung, or whose on_key takes CANCEL, can't stop it. The app's
// on_abort runs first so it stops; if the OS task itself doesn't answer within 3 s the badge
// restarts. Not while os_hold() keeps an app (a firmware update writing flash).

// OS-drawn confirm dialog over the current app: SELECT = yes, CANCEL = no.
// The app (or a Lua script) never sees those keys, so it can't answer for
// the user: spending !LAMPs, transfers, factory reset. done(yes, ctx) runs on
// the OS task. Leaving the app (HOME, os_launch) answers no before the app's
// on_exit. If a confirm is already open, done(false) runs right away. Safe
// from any task (the text is copied).
typedef void (*os_confirm_cb_t)(bool yes, void *ctx);
void os_confirm(const char *text, os_confirm_cb_t done, void *ctx);
bool os_confirm_open(void);
// Close the open confirm if it was opened with `done` (its question no longer
// applies): done(false, ctx) runs as if CANCEL was pressed. OS task.
void os_confirm_dismiss(os_confirm_cb_t done);

// An OS-drawn panel over the current app (the bridge code, core/os_bridge.c),
// so an app, Lua ones included, can show it without being left. While open it
// gets every key but HOME (on_key returning false closes it) and a tick every
// OS_TICK_MS after the app's. Leaving the app, HOME and a theme change close
// it; on_close deletes its objects. A confirm dialog still goes on top. OS task.
typedef struct {
    bool (*on_key)(os_key_t key, bool repeat);
    void (*on_tick)(void);
    void (*on_close)(void);
} os_overlay_t;
void os_overlay_open(const os_overlay_t *o);    // closes another one first
void os_overlay_close(void);
const os_overlay_t *os_overlay(void);           // the open one, or NULL

// Keep the current app on screen (a firmware update writing the flash): while
// held, HOME toasts `why` instead of going home and os_launch() is ignored.
// NULL releases it. OS task.
void os_hold(const char *why);

// Is the current app held (os_hold)? OS task.
bool os_held(void);

// esp_timer ms of the last key the OS handed out (buttons, console `key`), 0
// before the first: how long the owner has left the badge alone. Any task.
int64_t os_last_key_ms(void);

// Rebuild the UI in the current theme (OS task, LVGL locked; the Settings app).
void os_theme_apply(void);

// Set the backlight from the Brightness setting (any task; at boot and when
// Settings changes it).
void os_brightness_apply(void);
// Settings > Auto-dim: after the setting's idle time with no button press the
// backlight drops to OS_DIM_PCT (still on); any press restores the Brightness
// setting. Call after changing OS_SET_AUTODIM.
void os_autodim_apply(void);

// Set the panel's colour inversion from the Invert colours setting (any task
// but the LVGL task; at boot and when Settings changes it). See bsp.h.
void os_invert_apply(void);

// Screenshot of the live screen over the console, see tools/badge.py.
void os_screenshot(void);
