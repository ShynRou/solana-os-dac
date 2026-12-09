// App manager: status bar, input routing, app switching, toasts, screenshots.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "nvs.h"
#include "esp_lvgl_port.h"
#include "mbedtls/base64.h"
#include "lvgl_private.h"
#include "bsp.h"
#include "os.h"
#include "os_idle.h"
#include "os_forceclose.h"
#include "esp_system.h"
#include "os_wifi.h"
#include "os_settings.h"
#include "os_battery.h"
#include "os_service.h"
#include "ui.h"

static const char *TAG = "os";

#define REPEAT_DELAY_MS     400
#define REPEAT_RATE_MS      90
#define TOAST_MS            2200
#define STATUS_EVERY_MS     1000

typedef enum { EV_BUTTONS, EV_KEY, EV_LAUNCH, EV_SHOT, EV_CALL, EV_FORCE_CLOSE } ev_kind_t;
typedef struct {
    ev_kind_t kind;
    uint32_t a, b;
    const os_app_t *app;
    void (*fn)(void *arg);
    void *arg;
} os_event_t;

static QueueHandle_t s_q;
static TaskHandle_t s_task;
static const os_app_t *s_app;
static lv_obj_t *s_root, *s_title, *s_wifi, *s_batt, *s_toast;
static int64_t s_toast_until;
static bool s_full;                     // os_set_fullscreen: the status bar is hidden, the app has the screen
static void (*s_usb_cb)(void);          // os_on_usb_power: waiting for USB power
static bool s_usb;                      // the last battery reading said USB (or no sense)

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// Auto-dim (Settings): the lowest backlight duty the driver takes (bsp_backlight_level
// clamps to 1 %), so the screen stays lit but as dim as it goes.
#define OS_DIM_PCT 1
static os_idle_t s_idle;

// Button activity: bring the screen back if it was dimmed.
static void idle_input(void)
{
    if (os_idle_input(&s_idle, now_ms())) {
        os_brightness_apply();
    }
}

// ---------------------------------------------------------------------------
// Key map: defaults from os_keys.h, overridden by calibration stored in NVS.

static uint32_t s_keymap[OS_KEY_COUNT] = {
    [OS_KEY_UP] = OS_BTN_UP, [OS_KEY_DOWN] = OS_BTN_DOWN, [OS_KEY_LEFT] = OS_BTN_LEFT,
    [OS_KEY_RIGHT] = OS_BTN_RIGHT, [OS_KEY_SELECT] = OS_BTN_SELECT, [OS_KEY_BACK] = OS_BTN_BACK,
    [OS_KEY_HOME] = OS_BTN_HOME,
};

os_key_t os_key_from_button(uint32_t bit)
{
    for (int k = 0; k < OS_KEY_COUNT; k++) {
        if (s_keymap[k] == bit) {
            return k;
        }
    }
    return OS_KEY_NONE;
}

uint32_t os_key_button(os_key_t k)
{
    return (k >= 0 && k < OS_KEY_COUNT) ? s_keymap[k] : 0;
}

void os_keys_load(void)
{
    nvs_handle_t h;
    uint32_t map[OS_KEY_FRONT_COUNT];
    size_t len = sizeof(map);
    if (nvs_open("input", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    if (nvs_get_blob(h, "map", map, &len) == ESP_OK && len == sizeof(map)) {
        memcpy(s_keymap, map, sizeof(map));
        ESP_LOGI(TAG, "using calibrated button map");
    }
    nvs_close(h);
}

void os_keys_save(const uint32_t map[OS_KEY_FRONT_COUNT])
{
    memcpy(s_keymap, map, OS_KEY_FRONT_COUNT * sizeof(uint32_t));
    nvs_handle_t h;
    if (nvs_open("input", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "map", map, OS_KEY_FRONT_COUNT * sizeof(uint32_t));
        nvs_commit(h);
        nvs_close(h);
    }
    for (int k = 0; k < OS_KEY_FRONT_COUNT; k++) {
        ESP_LOGI(TAG, "key %-6s = button 0x%02lx", os_key_name(k), (unsigned long)map[k]);
    }
}

static const char *const key_names[OS_KEY_COUNT] = {"up", "down", "left", "right", "select", "back", "home"};

const char *os_key_name(os_key_t k)
{
    return (k >= 0 && k < OS_KEY_COUNT) ? key_names[k] : "none";
}

os_key_t os_key_parse(const char *name)
{
    for (int i = 0; i < OS_KEY_COUNT; i++) {
        if (!strcmp(name, key_names[i])) {
            return i;
        }
    }
    return OS_KEY_NONE;
}

// ---------------------------------------------------------------------------
// Status bar

static lv_obj_t *s_bar;
static lv_obj_t *s_bell;     // background services' unread count (os_service_unread), hidden at 0
static lv_obj_t *s_mark;     // a service's mark (os_service_mark: Collaborator's eye), hidden without one

static void status_create(lv_obj_t *scr)
{
    lv_obj_t *bar = s_bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, BOARD_LCD_H_RES, OS_STATUS_H);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(bar, ui_col(COL_BG), 0);
    lv_obj_set_scrollable(bar, false);

    lv_obj_t *logo = lv_image_create(bar);
    lv_image_set_src(logo, &img_logomark_16);
    lv_obj_align(logo, LV_ALIGN_LEFT_MID, 6, 0);
    s_title = ui_label(bar, &sol_font_14, COL_TEXT, "Solana OS");
    lv_obj_align(s_title, LV_ALIGN_LEFT_MID, 30, 0);
    s_batt = ui_label(bar, &sol_mono_12, COL_TEXT, "");
    lv_obj_align(s_batt, LV_ALIGN_RIGHT_MID, -6, 0);
    s_wifi = ui_label(bar, &lv_font_montserrat_14, COL_DIM, LV_SYMBOL_WIFI);
    lv_obj_align(s_wifi, LV_ALIGN_RIGHT_MID, -76, 0);
    s_bell = ui_label(bar, &lv_font_montserrat_14, COL_PURPLE, "");
    lv_obj_set_hidden(s_bell, true);
    s_mark = ui_label(bar, &lv_font_montserrat_14, COL_GREEN, "");
    lv_obj_set_hidden(s_mark, true);

    // Brand gradient hairline under the bar.
    lv_obj_t *line = ui_gradient_bar(bar, 0, OS_STATUS_H - 2, BOARD_LCD_H_RES, 2);
    lv_obj_set_style_radius(line, 0, 0);
    lv_obj_set_hidden(bar, s_full);
}

static void usb_fire(void)
{
    if (s_usb && s_usb_cb) {
        void (*cb)(void) = s_usb_cb;
        s_usb_cb = NULL;
        cb();
    }
}

static void status_update(void)
{
    os_battery_tick();
    os_battery_info_t b;
    os_battery_get(&b);
    s_usb = !b.known || b.usb;
    usb_fire();
    if (!b.known || (!b.usb && b.pct < 0)) {
        lv_label_set_text(s_batt, LV_SYMBOL_BATTERY_EMPTY " --");
    } else if (b.usb) {
        // VSYS is VBUS: the cell (charging, full or absent) can't be read.
        lv_label_set_text(s_batt, LV_SYMBOL_USB " USB");
    } else {
        int pct = b.pct;
        const char *sym = pct > 80 ? LV_SYMBOL_BATTERY_FULL : pct > 55 ? LV_SYMBOL_BATTERY_3
                        : pct > 30 ? LV_SYMBOL_BATTERY_2 : pct > 10 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
        lv_label_set_text_fmt(s_batt, "%s %d%%", sym, pct);
    }
    lv_obj_align(s_batt, LV_ALIGN_RIGHT_MID, -6, 0);

    uint32_t c = COL_DIM;
    switch (os_wifi_state()) {
    case OS_WIFI_CONNECTED:  c = COL_GREEN; break;
    case OS_WIFI_CONNECTING: c = COL_YELLOW; break;
    case OS_WIFI_FAILED:     c = COL_ERR; break;
    case OS_WIFI_SUSPENDED:  c = COL_PINK; break;
    default: break;
    }
    lv_obj_set_style_text_color(s_wifi, ui_col(c), 0);
    lv_obj_align_to(s_wifi, s_batt, LV_ALIGN_OUT_LEFT_MID, -8, 0);

    uint32_t mark_col = COL_GREEN;
    const char *mark = os_service_mark(&mark_col);
    lv_obj_set_hidden(s_mark, mark == NULL);
    if (mark) {
        lv_label_set_text(s_mark, mark);
        lv_obj_set_style_text_color(s_mark, ui_col(mark_col), 0);
        lv_obj_align_to(s_mark, s_wifi, LV_ALIGN_OUT_LEFT_MID, -8, 0);
    }

    int unread = os_service_unread();
    lv_obj_set_hidden(s_bell, unread <= 0);
    if (unread > 0) {
        lv_label_set_text_fmt(s_bell, LV_SYMBOL_BELL "%d", unread > 99 ? 99 : unread);
        lv_obj_align_to(s_bell, mark ? s_mark : s_wifi, LV_ALIGN_OUT_LEFT_MID, -8, 0);
    }
}

// ---------------------------------------------------------------------------
// Fullscreen (2.6.0)

bool os_fullscreen(void)
{
    return s_full;
}

int os_root_y(void)
{
    return s_full ? 0 : OS_STATUS_H;
}

int os_root_h(void)
{
    return s_full ? BOARD_LCD_V_RES : OS_ROOT_H;
}

static void root_layout(void)
{
    lv_obj_set_hidden(s_bar, s_full);
    lv_obj_set_pos(s_root, 0, os_root_y());
    lv_obj_set_size(s_root, OS_ROOT_W, os_root_h());
}

void os_set_fullscreen(bool on)
{
    if (on != s_full) {
        s_full = on;
        root_layout();
    }
}

// ---------------------------------------------------------------------------
// Toast

#define TOAST_LEN   96

static void toast_show(const char *msg)
{
    lv_label_set_text(s_toast, msg);
    lv_obj_set_hidden(s_toast, false);
    lv_obj_move_foreground(s_toast);    // over a panel drawn after it (os_overlay)
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -22);
    s_toast_until = now_ms() + TOAST_MS;
}

bool os_toast_rows(int *y0, int *y1)
{
    if (!s_toast || lv_obj_is_hidden(s_toast)) {
        return false;
    }
    lv_area_t a;
    lv_obj_update_layout(s_toast);
    lv_obj_get_coords(s_toast, &a);
    *y0 = a.y1;
    *y1 = a.y2;
    return true;
}

static void toast_posted(void *arg)
{
    toast_show(arg);
    free(arg);
}

// Other tasks hand the text to the OS task instead of waiting for the LVGL
// lock: a mesh or API handler must never block on the UI.
void os_toast(const char *fmt, ...)
{
    char msg[TOAST_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (s_task && xTaskGetCurrentTaskHandle() == s_task) {
        toast_show(msg);
        return;
    }
    char *copy = strdup(msg);
    if (copy && !os_post(toast_posted, copy)) {
        free(copy);
    }
}

static void toast_create(void)
{
    s_toast = ui_label(lv_layer_top(), &sol_font_14, COL_BG, "");
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_toast, ui_col(COL_GREEN), 0);
    lv_obj_set_style_radius(s_toast, 12, 0);
    lv_obj_set_style_pad_hor(s_toast, 12, 0);
    lv_obj_set_style_pad_ver(s_toast, 4, 0);
    lv_obj_set_style_max_width(s_toast, BOARD_LCD_H_RES - 20, 0);
    lv_label_set_long_mode(s_toast, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_hidden(s_toast, true);
}

// ---------------------------------------------------------------------------
// Confirm dialog (OS task, LVGL locked)

#define CONFIRM_W   280
// SELECT answers yes only this long after the dialog shows: an app can open one
// (a purchase, a transfer) just as the player presses SELECT for something else,
// and that press mustn't count as reading and agreeing. CANCEL works at once.
#define CONFIRM_ARM_MS  800

static lv_obj_t *s_modal;
static int64_t s_modal_armed;           // now_ms() from which SELECT counts
static const char *s_hold;              // os_hold(): why the app can't be left now
static os_confirm_cb_t s_modal_cb;
static void *s_modal_ctx;

typedef struct {
    os_confirm_cb_t done;
    void *ctx;
    char text[];
} confirm_req_t;

static void confirm_close(bool yes)
{
    if (!s_modal) {
        return;
    }
    lv_obj_delete(s_modal);
    s_modal = NULL;
    os_confirm_cb_t cb = s_modal_cb;
    s_modal_cb = NULL;
    if (cb) {
        cb(yes, s_modal_ctx);
    }
}

static void confirm_show(const char *text, os_confirm_cb_t done, void *ctx)
{
    if (s_modal) {
        if (done) {
            done(false, ctx);
        }
        return;
    }
    s_modal_cb = done;
    s_modal_ctx = ctx;
    s_modal_armed = now_ms() + CONFIRM_ARM_MS;
    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_modal);
    lv_obj_set_size(s_modal, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(s_modal, lv_color_black(), 0);
    lv_obj_set_scrollable(s_modal, false);

    lv_obj_t *box = ui_panel(s_modal, 0, 0, CONFIRM_W, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(box, ui_col(COL_PANEL_HI), 0);
    lv_obj_set_style_border_color(box, ui_col(COL_PURPLE), 0);
    lv_obj_set_style_pad_all(box, 12, 0);
    lv_obj_set_style_pad_top(box, 16, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(box, 12, 0);
    ui_gradient_bar(box, 0, 0, CONFIRM_W - 26, 3);
    lv_obj_t *msg = ui_label(box, &sol_font_14, COL_TEXT, text);
    lv_obj_set_width(msg, CONFIRM_W - 26);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    ui_label(box, &sol_mono_12, COL_DIM, "SELECT yes     CANCEL no");
    lv_obj_center(box);
}

static void confirm_posted(void *arg)
{
    confirm_req_t *r = arg;
    confirm_show(r->text, r->done, r->ctx);
    free(r);
}

void os_confirm(const char *text, os_confirm_cb_t done, void *ctx)
{
    text = text ? text : "";
    if (s_task && xTaskGetCurrentTaskHandle() == s_task) {
        confirm_show(text, done, ctx);
        return;
    }
    confirm_req_t *r = malloc(sizeof(*r) + strlen(text) + 1);
    if (r) {
        r->done = done;
        r->ctx = ctx;
        strcpy(r->text, text);
    }
    if (!r || !os_post(confirm_posted, r)) {
        free(r);
        ESP_LOGE(TAG, "confirm dropped: OS queue full");
    }
}

bool os_confirm_open(void)
{
    return s_modal != NULL;
}

void os_confirm_dismiss(os_confirm_cb_t done)
{
    if (s_modal && s_modal_cb == done) {
        confirm_close(false);
    }
}

// The dialog takes SELECT and CANCEL; everything else is swallowed. HOME
// answers no and goes home. SELECT before CONFIRM_ARM_MS is swallowed too.
static bool confirm_key(os_key_t key, bool repeat)
{
    if (!s_modal) {
        return false;
    }
    if (key == OS_KEY_SELECT && now_ms() < s_modal_armed) {
        return true;
    }
    if (!repeat && (key == OS_KEY_SELECT || key == OS_KEY_BACK || key == OS_KEY_HOME)) {
        confirm_close(key == OS_KEY_SELECT);
    }
    return key != OS_KEY_HOME;
}

// ---------------------------------------------------------------------------
// Overlay (OS task, LVGL locked)

static const os_overlay_t *s_overlay;

void os_overlay_open(const os_overlay_t *o)
{
    if (o != s_overlay) {
        os_overlay_close();
        s_overlay = o;
    }
}

void os_overlay_close(void)
{
    const os_overlay_t *o = s_overlay;
    s_overlay = NULL;
    if (o && o->on_close) {
        o->on_close();
    }
}

const os_overlay_t *os_overlay(void)
{
    return s_overlay;
}

static bool overlay_key(os_key_t key, bool repeat)
{
    if (!s_overlay || key == OS_KEY_HOME) {
        return false;
    }
    if (!s_overlay->on_key || !s_overlay->on_key(key, repeat)) {
        os_overlay_close();
    }
    return true;
}

// ---------------------------------------------------------------------------
// App switching (OS task, LVGL locked)

static void repin_display_events(void);

// Keys whose press went to the app (bit per os_key_t) and when, for on_key_up.
static uint32_t s_down;
static int64_t s_down_ms[OS_KEY_COUNT];

static void switch_to(const os_app_t *app)
{
    if (app == s_app) {
        return;
    }
    if (s_hold) {
        ESP_LOGW(TAG, "held: not switching to %s", app->id);
        return;
    }
    confirm_close(false);           // the dialog belongs to the app that is leaving
    os_overlay_close();
    if (s_app && s_app->on_exit) {
        s_app->on_exit();
    }
    s_down = 0;                     // presses the old app got: their releases are nobody's
    os_set_fullscreen(false);       // an app asks again in its on_enter
    lv_obj_clean(s_root);
    lv_obj_scroll_to(s_root, 0, 0, LV_ANIM_OFF);
    repin_display_events();         // the app's memory is free now
    s_app = app;
    idle_input();                   // auto-dim only counts on the launcher: restart the count on every switch
    lv_label_set_text(s_title, app == &os_launcher ? "Solana OS" : app->name);
    ESP_LOGI(TAG, "app: %s", app->id);
    if (app->on_enter) {
        app->on_enter(s_root);
    }
}

static volatile int64_t s_last_key_ms;     // os_last_key_ms()

int64_t os_last_key_ms(void)
{
    return s_last_key_ms;
}

bool os_held(void)
{
    return s_hold != NULL;
}

// True when the app on screen got it (and is still the one on screen).
static bool dispatch(os_key_t key, bool repeat)
{
    s_last_key_ms = now_ms();
    if (confirm_key(key, repeat) || overlay_key(key, repeat)) {
        return false;
    }
    if (key == OS_KEY_HOME) {
        if (!repeat && s_hold) {
            os_toast("%s", s_hold);
        } else if (!repeat) {
            switch_to(&os_launcher);
        }
        return false;
    }
    const os_app_t *app = s_app;
    bool handled = app->on_key && app->on_key(key, repeat);
    if (!handled && key == OS_KEY_BACK && !repeat && s_app != &os_launcher) {
        switch_to(&os_launcher);
    }
    return s_app == app;
}

// A press the app got: its release goes to on_key_up.
static void press_to_app(os_key_t k)
{
    if (s_app->on_key_up && k >= 0 && k < OS_KEY_COUNT) {
        s_down |= 1u << k;
        s_down_ms[k] = now_ms();
    }
}

static void release(os_key_t k)
{
    if (k < 0 || k >= OS_KEY_COUNT || !(s_down & (1u << k))) {
        return;
    }
    s_down &= ~(1u << k);
    if (s_app->on_key_up) {
        int64_t ms = now_ms() - s_down_ms[k];
        s_app->on_key_up(k, (uint32_t)(ms < 0 ? 0 : ms));
    }
}

static bool post(os_event_t ev)
{
    return s_q && xQueueSend(s_q, &ev, 0) == pdTRUE;
}

static void usb_arm(void *arg)
{
    (void)arg;
    usb_fire();
}

void os_on_usb_power(void (*cb)(void))
{
    s_usb_cb = cb;
    os_post(usb_arm, NULL);     // checked on the OS task, which reads the battery every second
}

bool os_post(void (*fn)(void *arg), void *arg)
{
    return post((os_event_t){ .kind = EV_CALL, .fn = fn, .arg = arg });
}

void os_launch(const os_app_t *app)
{
    post((os_event_t){ .kind = EV_LAUNCH, .app = app });
}

void os_launch_id(const char *id)
{
    if (!strcmp(id, "home") || !strcmp(id, os_launcher.id)) {
        os_launch(&os_launcher);
        return;
    }
    if (!strcmp(id, os_calibrate.id)) {
        os_launch(&os_calibrate);
        return;
    }
    if (!strcmp(id, app_update.id)) {
        os_launch(&app_update);
        return;
    }
    for (int i = 0; i < os_app_count; i++) {
        if (!strcmp(os_apps[i]->id, id)) {
            os_launch(os_apps[i]);
            return;
        }
    }
    printf("no app '%s'\n", id);
}

void os_inject_key(os_key_t key)
{
    post((os_event_t){ .kind = EV_KEY, .a = key });
}

const os_app_t *os_current(void)
{
    return s_app;
}

// ---------------------------------------------------------------------------
// Force close: SELECT + CANCEL held OS_FC_HOLD_MS (os.h)
//
// Nothing here runs on the OS task or in the app. The button task (bsp_buttons) arms a
// one-shot esp_timer when both keys go down; its callback checks the buttons are still down
// and tells the app to stop (on_abort: flags only), then queues EV_FORCE_CLOSE at the front
// for the OS task. If the OS task doesn't pick that up within FC_ACK_MS (it, or the LVGL
// lock it needs, is stuck), a second timer restarts the badge.

#define FC_ACK_MS   3000

static os_fc_t s_fc;
static portMUX_TYPE s_fc_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_fc_timer, s_fc_wd;
static volatile uint32_t s_fc_ack;      // EV_FORCE_CLOSE handled (OS task)
static uint32_t s_fc_ack_want;          // s_fc_ack when the watchdog was armed

static esp_timer_handle_t fc_timer_create(const char *name, esp_timer_cb_t cb)
{
    esp_timer_handle_t h = NULL;
    const esp_timer_create_args_t a = { .callback = cb, .name = name };
    if (esp_timer_create(&a, &h) != ESP_OK) {
        ESP_LOGE(TAG, "force close: no timer %s", name);
    }
    return h;
}

// Button task, on every button event (pressed: the bits down now).
static void fc_buttons(uint32_t pressed)
{
    uint32_t sel = s_keymap[OS_KEY_SELECT], back = s_keymap[OS_KEY_BACK];
    os_fc_act_t act;
    portENTER_CRITICAL(&s_fc_mux);
    act = os_fc_update(&s_fc, sel && (pressed & sel), back && (pressed & back), now_ms());
    portEXIT_CRITICAL(&s_fc_mux);
    if (!s_fc_timer) {
        return;
    }
    if (act == OS_FC_ARM) {
        esp_timer_stop(s_fc_timer);
        esp_timer_start_once(s_fc_timer, (uint64_t)OS_FC_HOLD_MS * 1000);
    } else if (act == OS_FC_DISARM) {
        esp_timer_stop(s_fc_timer);
    }
}

static void fc_watchdog_fire(void *arg)
{
    (void)arg;
    if (s_fc_ack == s_fc_ack_want) {
        ESP_LOGE(TAG, "force close: the OS task didn't answer in %d ms; restarting", FC_ACK_MS);
        esp_restart();
    }
}

// esp_timer task.
static void fc_hold_fire(void *arg)
{
    (void)arg;
    bool due;
    portENTER_CRITICAL(&s_fc_mux);
    due = os_fc_due(&s_fc, now_ms());
    portEXIT_CRITICAL(&s_fc_mux);
    uint32_t sel = s_keymap[OS_KEY_SELECT], back = s_keymap[OS_KEY_BACK];
    uint32_t down = bsp_buttons_get();
    if (!due || !sel || !back || !(down & sel) || !(down & back)) {
        return;
    }
    const os_app_t *app = s_app;
    if (s_hold) {
        os_toast("%s", s_hold);
        return;
    }
    if (!app || app == &os_launcher) {
        return;                         // nothing to close
    }
    ESP_LOGW(TAG, "force close: %s", app->id);
    if (app->on_abort) {
        app->on_abort();
    }
    s_fc_ack_want = s_fc_ack;
    esp_timer_stop(s_fc_wd);
    esp_timer_start_once(s_fc_wd, (uint64_t)FC_ACK_MS * 1000);
    os_event_t ev = { .kind = EV_FORCE_CLOSE, .app = app };
    if (!s_q || xQueueSendToFront(s_q, &ev, 0) != pdTRUE) {
        // The queue is full of events the OS task isn't taking: it is stuck.
        ESP_LOGE(TAG, "force close: the OS queue is full");
    }
}

// OS task: go home, if the app that was asked to close is still the one on screen.
static void force_close(const os_app_t *app)
{
    s_fc_ack++;
    if (s_app == app && app != &os_launcher) {
        os_toast("%s was force-closed", app->name ? app->name : app->id);
        switch_to(&os_launcher);
    }
}

static void on_buttons(uint32_t pressed, uint32_t changed)
{
    fc_buttons(pressed);        // before the queue: it must not depend on the OS task
    post((os_event_t){ .kind = EV_BUTTONS, .a = pressed, .b = changed });
}

// ---------------------------------------------------------------------------
// Screenshot: re-render the whole screen and print every flushed area as
// base64 RGB565 rows. tools/badge.py reassembles them into a PNG. The render
// happens on the LVGL task, like every frame: a deep object tree (the Guide's
// pack reveal) needs more stack than the OS task has.

static lv_display_flush_cb_t s_orig_flush;
static volatile bool s_capturing;

static void capture_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    if (s_capturing) {
        int w = lv_area_get_width(area);
        static unsigned char b64[BOARD_LCD_H_RES * 2 * 4 / 3 + 8];
        // A C app's frame went to the panel past LVGL (bsp_display_frame):
        // the shot shows it as the panel did, over what LVGL has there.
        int fx, fy, fw, fh;
        const uint16_t *frame = bsp_display_frame_last(&fx, &fy, &fw, &fh);
        static uint16_t row[BOARD_LCD_H_RES];
        for (int y = area->y1; y <= area->y2; y++) {
            size_t n = 0;
            const uint8_t *line = px + (y - area->y1) * w * 2;
            if (frame && y >= fy && y < fy + fh && area->x1 < fx + fw && area->x2 >= fx) {
                memcpy(row, line, (size_t)w * 2);
                for (int x = fx > area->x1 ? fx : area->x1; x < fx + fw && x <= area->x2; x++) {
                    uint16_t v = frame[(y - fy) * fw + (x - fx)];
                    row[x - area->x1] = (uint16_t)(v << 8 | v >> 8);
                }
                line = (const uint8_t *)row;
            }
            mbedtls_base64_encode(b64, sizeof(b64), &n, line, w * 2);
            b64[n] = 0;
            printf("SHOT %d %d %d %s\n", (int)area->x1, y, w, b64);
        }
    }
    s_orig_flush(disp, area, px);
}

// LVGL task: the refresh that drew the invalidated screen is done.
static void capture_done(lv_event_t *e)
{
    if (!s_capturing) {
        return;
    }
    lv_display_t *disp = lv_display_get_default();
    s_capturing = false;
    disp->flush_cb = s_orig_flush;
    printf("SHOT-END\n");
    fflush(stdout);
    esp_log_level_set("*", ESP_LOG_INFO);
}

// Moves the display's event callback list to a fresh allocation, between
// apps. LVGL 9.6 labels add a display callback each time their text or style
// changes and remove it once layout is done (lv_label.c), and every removal
// shrinks the list to fit (lv_array_resize), so the next one reallocates it:
// mid-app it lands wherever the heap has room, often the middle of the app's
// memory, and stayed there after the app closed: the largest free block went
// from 72 KB to ~45 KB after the first app, for good. Allocated again once the
// app's memory is free, it goes at the start of a free block (TLSF), and its
// old place joins the free space around it. (A buffer LVGL didn't allocate
// isn't an option: its cleanup counts on the resize to set the list's size.)
static void repin_display_events(void)
{
    lv_display_t *d = lv_display_get_default();
    lv_array_t *a = &d->event_list.array;
    if (!a->inner_alloc || !a->data || !a->capacity || d->event_list.is_traversing) {
        return;
    }
    size_t bytes = (size_t)a->capacity * a->element_size;
    uint8_t *p = lv_malloc(bytes);
    if (p) {
        memcpy(p, a->data, (size_t)a->size * a->element_size);
        lv_free(a->data);
        a->data = p;
    }
}

// OS task (LVGL locked): arm the capture; the LVGL task renders it next.
static void take_screenshot(void)
{
    if (s_capturing) {
        return;
    }
    lv_display_t *disp = lv_display_get_default();
    s_orig_flush = disp->flush_cb;
    disp->flush_cb = capture_flush;
    esp_log_level_set("*", ESP_LOG_NONE);
    printf("\nSHOT-BEGIN %d %d\n", BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    s_capturing = true;
    lv_obj_invalidate(lv_screen_active());
    lv_obj_invalidate(lv_layer_top());
}

void os_screenshot(void)
{
    post((os_event_t){ .kind = EV_SHOT });
}

// ---------------------------------------------------------------------------

// The repeating key let go: another one still held in `pressed` (a diagonal in a
// game) takes over at the repeat rate, rather than going quiet until pressed again.
// Called from the release event and from the repeat check, whichever sees it first.
static void take_over_repeat(uint32_t pressed, os_key_t *held, int64_t *next_repeat, uint32_t *held_bit)
{
    *held = OS_KEY_NONE;
    *held_bit = 0;
    for (uint32_t bit = 1; pressed && !s_app->on_button; bit <<= 1) {
        if (!(pressed & bit)) {
            continue;
        }
        pressed &= ~bit;
        os_key_t k = os_key_from_button(bit);
        if (k != OS_KEY_NONE && k != OS_KEY_SELECT && k != OS_KEY_HOME) {
            *held = k;
            *held_bit = bit;
            *next_repeat = now_ms() + REPEAT_RATE_MS;
            return;
        }
    }
}

static void handle(const os_event_t *ev, os_key_t *held, int64_t *next_repeat, uint32_t *held_bit)
{
    switch (ev->kind) {
    case EV_BUTTONS: {
        uint32_t down = ev->a & ev->b, up = ~ev->a & ev->b;
        idle_input();           // any button event counts as activity
        if (*held_bit && !(ev->a & *held_bit)) {
            take_over_repeat(ev->a & ~down, held, next_repeat, held_bit);
        }
        for (uint32_t bit = 1; up; bit <<= 1) {
            if (up & bit) {
                up &= ~bit;
                release(os_key_from_button(bit));
            }
        }
        for (uint32_t bit = 1; down; bit <<= 1) {
            if (!(down & bit)) {
                continue;
            }
            down &= ~bit;
            os_key_t k = os_key_from_button(bit);
            ESP_LOGI(TAG, "button 0x%02lx -> %s", (unsigned long)bit, os_key_name(k));
            if (s_app->on_button && k != OS_KEY_HOME && !s_modal && !s_overlay) {
                s_app->on_button(bit);
                continue;
            }
            if (k == OS_KEY_NONE) {
                continue;
            }
            if (dispatch(k, false)) {
                press_to_app(k);
            }
            if (k != OS_KEY_SELECT && k != OS_KEY_HOME) {
                *held = k;
                *held_bit = bit;
                *next_repeat = now_ms() + REPEAT_DELAY_MS;
            }
        }
        break;
    }
    case EV_KEY:
        idle_input();
        // The console's keys are taps: a press, then its release.
        if (dispatch(ev->a, false)) {
            press_to_app(ev->a);
            release(ev->a);
        }
        break;
    case EV_LAUNCH:
        switch_to(ev->app);
        break;
    case EV_SHOT:
        take_screenshot();
        break;
    case EV_FORCE_CLOSE:
        force_close(ev->app);
        break;
    case EV_CALL:
        ev->fn(ev->arg);
        break;
    }
}

static void os_task(void *arg)
{
    os_key_t held = OS_KEY_NONE;
    uint32_t held_bit = 0;
    int64_t next_repeat = 0, next_tick = 0, next_status = 0;

    os_idle_init(&s_idle, os_setting(OS_SET_AUTODIM), now_ms());
    lvgl_port_lock(0);
    switch_to(&os_launcher);
    status_update();
    lvgl_port_unlock();

    for (;;) {
        int64_t now = now_ms();
        int64_t wake = next_tick;
        if (held != OS_KEY_NONE && next_repeat < wake) {
            wake = next_repeat;
        }
        os_event_t ev;
        bool got = xQueueReceive(s_q, &ev, wake > now ? pdMS_TO_TICKS(wake - now) : 0);

        lvgl_port_lock(0);
        if (got) {
            handle(&ev, &held, &next_repeat, &held_bit);
        }
        now = now_ms();
        if (held != OS_KEY_NONE && now >= next_repeat) {
            uint32_t pressed = bsp_buttons_get();
            if (pressed & held_bit) {
                idle_input();       // a held key is still activity
                dispatch(held, true);
                next_repeat = now + REPEAT_RATE_MS;
            } else {
                take_over_repeat(pressed, &held, &next_repeat, &held_bit);
            }
        }
        if (now >= next_tick) {
            next_tick = now + OS_TICK_MS;
            // Auto-dim is for the launcher only: never dim while an app is open.
            if (s_app == &os_launcher && os_idle_poll(&s_idle, now)) {
                bsp_backlight_level(OS_DIM_PCT);
            }
            if (s_app->on_tick) {
                s_app->on_tick();
            }
            if (s_overlay && s_overlay->on_tick) {
                s_overlay->on_tick();
            }
            if (s_toast_until && now >= s_toast_until) {
                lv_obj_set_hidden(s_toast, true);
                s_toast_until = 0;
            }
        }
        if (now >= next_status) {
            next_status = now + STATUS_EVERY_MS;
            status_update();
        }
        lvgl_port_unlock();
    }
}

// Brightness levels as backlight PWM duty: perceived brightness follows duty
// roughly as a power curve, so the steps are spaced to look even.
static const uint8_t s_bright_pct[OS_BRIGHTNESS_MAX] = {6, 15, 30, 55, 100};

void os_brightness_apply(void)
{
    int level = os_setting(OS_SET_BRIGHTNESS);
    if (level < OS_BRIGHTNESS_MIN || level > OS_BRIGHTNESS_MAX) {
        level = OS_BRIGHTNESS_MAX;
    }
    bsp_backlight_level(s_bright_pct[level - 1]);
}

void os_autodim_apply(void)
{
    os_idle_set_timeout(&s_idle, os_setting(OS_SET_AUTODIM), now_ms());
    if (s_idle.dimmed) {
        os_idle_input(&s_idle, now_ms());
        os_brightness_apply();
    }
}

void os_invert_apply(void)
{
    bsp_display_invert(os_setting(OS_SET_LCD_INVERT) != 0);
}

void os_splash(void)
{
    os_brightness_apply();
    os_invert_apply();
    lvgl_port_lock(0);
    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, ui_col(COL_BG), 0);
    lv_obj_t *logo = lv_image_create(scr);
    lv_image_set_src(logo, &img_logomark_72);
    lv_obj_align(logo, LV_ALIGN_CENTER, 0, -42);
    lv_obj_t *name = ui_label(scr, &sol_font_32, COL_TEXT, "Solana OS");
    lv_obj_align(name, LV_ALIGN_CENTER, 0, 28);
    lv_obj_t *ver = ui_label(scr, &sol_mono_12, COL_DIM, "");
    lv_label_set_text_fmt(ver, "v%s  " LV_SYMBOL_BULLET "  ESP32-C5", esp_app_get_description()->version);
    lv_obj_align(ver, LV_ALIGN_CENTER, 0, 58);
    ui_gradient_bar(scr, 60, 208, 200, 4);
    lvgl_port_unlock();
}

void os_start(void)
{
    s_q = xQueueCreate(32, sizeof(os_event_t));
    os_keys_load();

    lvgl_port_lock(0);
    lv_display_add_event_cb(lv_display_get_default(), capture_done, LV_EVENT_REFR_READY, NULL);
    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, ui_col(COL_BG), 0);
    lv_obj_set_scrollable(scr, false);
    status_create(scr);
    s_root = lv_obj_create(scr);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_pos(s_root, 0, OS_STATUS_H);
    lv_obj_set_size(s_root, OS_ROOT_W, OS_ROOT_H);
    lv_obj_set_scrollable(s_root, false);
    os_fc_init(&s_fc);
    s_fc_timer = fc_timer_create("fc_hold", fc_hold_fire);
    s_fc_wd = fc_timer_create("fc_wd", fc_watchdog_fire);
    toast_create();
    lvgl_port_unlock();

    if (bsp_buttons_start(on_buttons) != ESP_OK) {
        ESP_LOGE(TAG, "buttons unavailable; use the console 'key' command");
    }
    xTaskCreate(os_task, "os", 6144, NULL, 4, &s_task);
}

void os_hold(const char *why)
{
    s_hold = why;
}

// Settings changed the theme: rebuild everything that holds colours, then
// re-enter the current app so it draws itself in the new palette.
void os_theme_apply(void)
{
    os_overlay_close();
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, ui_col(COL_BG), 0);
    lv_obj_delete(s_bar);
    status_create(scr);
    status_update();
    lv_obj_delete(s_toast);
    toast_create();
    if (s_app->on_exit) {
        s_app->on_exit();
    }
    lv_obj_clean(s_root);
    lv_label_set_text(s_title, s_app == &os_launcher ? "Solana OS" : s_app->name);
    if (s_app->on_enter) {
        s_app->on_enter(s_root);
    }
}
