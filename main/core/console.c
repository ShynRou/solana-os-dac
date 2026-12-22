// UART0 command console. Besides the hardware commands from the reference
// firmware it can drive the UI (open, key, shot), which is how the OS is
// tested without touching the buttons: see tools/badge.py.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "bsp.h"
#include "console.h"
#include "os.h"
#include "os_wifi.h"
#include "os_cloud.h"
#include "os_cmd.h"
#include "os_http.h"
#include "os_mem.h"

static const char *TAG = "console";

static int cmd_heap(int argc, char **argv);

static int cmd_info(int argc, char **argv)
{
    printf("Solana OS %s\nBoard: ESP32-C5 badge\n"
           "  SPI2 SCK=%d MOSI=%d MISO=%d | LCD CS=%d DC=%d RST=%d BL=%d | SD CS=%d\n"
           "  I2C SCL=%d SDA=%d TCA9534@0x%02X INT=%d | BOOT=%d | WS2812 x%d on %d\n"
           "  Battery ADC GPIO%d (x%d) | UART0 TX=%d RX=%d\n",
           esp_app_get_description()->version, BOARD_SPI_SCK, BOARD_SPI_MOSI, BOARD_SPI_MISO, BOARD_LCD_CS, BOARD_LCD_DC, BOARD_LCD_RST, BOARD_LCD_BL,
           BOARD_SD_CS, BOARD_I2C_SCL, BOARD_I2C_SDA, BOARD_TCA9534_ADDR, BOARD_TCA9534_INT, BOARD_BOOT_BTN,
           BOARD_RGB_COUNT, BOARD_RGB_GPIO, BOARD_BAT_ADC_GPIO, BOARD_BAT_DIVIDER, BOARD_UART_TX, BOARD_UART_RX);
    char batt[40];
    os_battery_text(batt, sizeof(batt));
    printf("Battery: %s\nButtons: 0x%02lX\nHeap: %u bytes free\n", batt,
           (unsigned long)bsp_buttons_get(), (unsigned)heap_caps_get_free_size(OS_MEM_SRAM));
    if (os_mem_psram()) {
        printf("PSRAM: %u KB, %u KB free\n", (unsigned)(heap_caps_get_total_size(OS_MEM_PSRAM) / 1024),
               (unsigned)(heap_caps_get_free_size(OS_MEM_PSRAM) / 1024));
    } else {
        printf("PSRAM: none\n");
    }
    printf("LCD: colour inversion %s\n", bsp_display_inverted() ? "on" : "off");
    bsp_sd_print_card();
    return 0;
}

static int sd_speed_test(void)
{
    const char *path = BSP_SD_MOUNT "/speed.bin";
    const int chunk = 4096, total = 256 * 1024;
    uint8_t *buf = malloc(chunk);
    if (!buf) {
        return 1;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("open for write failed\n");
        free(buf);
        return 1;
    }
    int64_t t0 = esp_timer_get_time();
    for (int off = 0; off < total; off += chunk) {
        for (int i = 0; i < chunk; i++) {
            buf[i] = (uint8_t)((off + i) * 7);
        }
        fwrite(buf, 1, chunk, f);
    }
    fclose(f);
    int64_t t1 = esp_timer_get_time();
    f = fopen(path, "rb");
    int bad = f ? 0 : 1;
    for (int off = 0; f && off < total; off += chunk) {
        if (fread(buf, 1, chunk, f) != chunk) {
            bad++;
            break;
        }
        for (int i = 0; i < chunk; i++) {
            if (buf[i] != (uint8_t)((off + i) * 7)) {
                bad++;
                break;
            }
        }
    }
    if (f) {
        fclose(f);
    }
    int64_t t2 = esp_timer_get_time();
    unlink(path);
    free(buf);
    printf("SD test: wrote %d KB at %lld KB/s, read+verify at %lld KB/s -> %s\n", total / 1024,
           (int64_t)total * 1000 / (t1 - t0), (int64_t)total * 1000 / (t2 - t1), bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}

// Writes 1 MB to the card in 4 KB write() calls like the recorder does, reads it back, and prints how long the
// writes took (a histogram and the slowest ones). Compare `sd single off` with `sd single on`.
static int sd_write_times(void)
{
    const int chunk = 4096, n = 256;
    static const int edges_ms[] = { 2, 5, 10, 20, 50, 100, 250, 1000 };
    int hist[sizeof(edges_ms) / sizeof(edges_ms[0]) + 1] = { 0 };
    int slow_ms[3] = { 0, 0, 0 }, slow_at[3] = { 0, 0, 0 };
    char path[64];
    snprintf(path, sizeof(path), "%s/wtest.bin", BSP_SD_MOUNT);
    uint8_t *buf = malloc(chunk);
    if (!buf) {
        return 1;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        printf("open for write failed\n");
        free(buf);
        return 1;
    }
    int bad = 0;
    int64_t t_all = esp_timer_get_time();
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < chunk; i++) {
            buf[i] = (uint8_t)((k * chunk + i) * 7 + k);
        }
        int64_t t0 = esp_timer_get_time();
        if (write(fd, buf, chunk) != chunk) {
            bad++;
            break;
        }
        int ms = (int)((esp_timer_get_time() - t0 + 500) / 1000);
        int b = 0;
        while (b < (int)(sizeof(edges_ms) / sizeof(edges_ms[0])) && ms >= edges_ms[b]) {
            b++;
        }
        hist[b]++;
        for (int s = 0; s < 3; s++) {
            if (ms > slow_ms[s]) {
                for (int q = 2; q > s; q--) {
                    slow_ms[q] = slow_ms[q - 1];
                    slow_at[q] = slow_at[q - 1];
                }
                slow_ms[s] = ms;
                slow_at[s] = k;
                break;
            }
        }
    }
    close(fd);
    int64_t t_w = esp_timer_get_time() - t_all;
    fd = open(path, O_RDONLY);
    for (int k = 0; fd >= 0 && k < n && !bad; k++) {
        if (read(fd, buf, chunk) != chunk) {
            bad++;
            break;
        }
        for (int i = 0; i < chunk; i++) {
            if (buf[i] != (uint8_t)((k * chunk + i) * 7 + k)) {
                bad++;
                break;
            }
        }
    }
    if (fd >= 0) {
        close(fd);
    } else {
        bad++;
    }
    unlink(path);
    free(buf);
    bsp_sd_wstats_t st;
    bsp_sd_write_stats(&st);
    printf("SD write times (%s): %d KB in %lld ms, read back %s\n", bsp_sd_single_block_writes_get() ? "single blocks" : "ESP-IDF multi-block",
           chunk * n / 1024, (long long)(t_w / 1000), bad ? "FAILED" : "ok");
    printf("  4 KB writes by time:");
    for (size_t b = 0; b < sizeof(hist) / sizeof(hist[0]); b++) {
        if (b < sizeof(edges_ms) / sizeof(edges_ms[0])) {
            printf("  <%dms %d", edges_ms[b], hist[b]);
        } else {
            printf("  >=%dms %d", edges_ms[b - 1], hist[b]);
        }
    }
    printf("\n  slowest: %d ms (write %d), %d ms (%d), %d ms (%d)\n", slow_ms[0], slow_at[0], slow_ms[1], slow_at[1], slow_ms[2], slow_at[2]);
    if (bsp_sd_single_block_writes_get()) {
        printf("  blocks %u, card still busy and the bus handed back %u times, longest wait for ready %u us\n", (unsigned)st.blocks,
               (unsigned)st.defers, (unsigned)st.max_wait_us);
    }
    return bad ? 1 : 0;
}

static int cmd_sd(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "info";
    esp_err_t err = ESP_OK;
    if (!strcmp(sub, "info")) {
        bsp_sd_print_card();
        return 0;
    } else if (!strcmp(sub, "mount")) {
        err = bsp_sd_mount();
    } else if (!strcmp(sub, "unmount")) {
        err = bsp_sd_unmount();
    } else if (!strcmp(sub, "format")) {
        if (argc < 3 || strcmp(argv[2], "yes")) {
            printf("This erases the card. Run: sd format yes\n");
            return 1;
        }
        err = bsp_sd_format();
    } else if (!strcmp(sub, "single")) {
        if (argc < 3) {
            printf("single block writes: %s (sd single on|off)\n", bsp_sd_single_block_writes_get() ? "on" : "off");
            return 0;
        }
        bsp_sd_single_block_writes(!strcmp(argv[2], "on"));
        printf("single block writes: %s\n", bsp_sd_single_block_writes_get() ? "on" : "off");
        return 0;
    } else if (!strcmp(sub, "wtest")) {
        int rc = sd_write_times();
        bsp_sd_refresh_usage();
        return rc;
    } else if (!strcmp(sub, "test")) {
        int rc = sd_speed_test();
        bsp_sd_refresh_usage();
        return rc;
    } else {
        printf("usage: sd [info|mount|unmount|format yes|test|wtest|single on|off]\n");
        return 1;
    }
    printf("%s\n", esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_ls(int argc, char **argv)
{
    char path[128];
    snprintf(path, sizeof(path), "%s%s%s", BSP_SD_MOUNT, argc > 1 && argv[1][0] != '/' ? "/" : "", argc > 1 ? argv[1] : "");
    DIR *d = opendir(path);
    if (!d) {
        printf("cannot open %s\n", path);
        return 1;
    }
    struct dirent *de;
    while ((de = readdir(d))) {
        char full[400];
        struct stat st = {0};
        snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        stat(full, &st);
        printf("%s %10ld  %s\n", de->d_type == DT_DIR ? "d" : "-", (long)st.st_size, de->d_name);
    }
    closedir(d);
    return 0;
}

static int cmd_cat(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: cat <file>\n");
        return 1;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", BSP_SD_MOUNT, argv[1][0] == '/' ? argv[1] + 1 : argv[1]);
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("cannot open %s\n", path);
        return 1;
    }
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        fputs(line, stdout);
    }
    fclose(f);
    printf("\n");
    return 0;
}

static int cmd_rgb(int argc, char **argv)
{
    if (argc != 5) {
        printf("usage: rgb <0-%d|all> <r> <g> <b>   (0-255)\n", BOARD_RGB_COUNT - 1);
        return 1;
    }
    int r = atoi(argv[2]), g = atoi(argv[3]), b = atoi(argv[4]);
    if (!strcmp(argv[1], "all")) {
        bsp_rgb_fill(r, g, b);
    } else {
        bsp_rgb_set(atoi(argv[1]), r, g, b);
    }
    bsp_rgb_show();
    return 0;
}

static int cmd_apps(int argc, char **argv)
{
    const os_app_t *cur = os_current();
    for (int i = 0; i < os_app_count; i++) {
        printf("%c %-8s %s\n", os_apps[i] == cur ? '*' : ' ', os_apps[i]->id, os_apps[i]->name);
    }
    return 0;
}

static int cmd_open(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: open <app id|home>\n");
        return 1;
    }
    os_launch_id(argv[1]);
    return 0;
}

static int cmd_key(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: key <up|down|left|right|select|back|home>... \n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        os_key_t k = os_key_parse(argv[i]);
        if (k == OS_KEY_NONE) {
            printf("unknown key '%s'\n", argv[i]);
            return 1;
        }
        os_inject_key(k);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    return 0;
}

static int cmd_wifi(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "connect") && argc >= 3) {
        // Optional channel: join the SSID's AP there (like picking a band row in the app).
        return os_wifi_connect_ch(argv[2], argc > 3 ? argv[3] : "", argc > 4 ? atoi(argv[4]) : 0) == ESP_OK ? 0 : 1;
    } else if (!strcmp(sub, "forget")) {
        os_wifi_forget();
        return 0;
    } else if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
        os_wifi_set_enabled(!strcmp(sub, "on"));
        return 0;
    } else if (strcmp(sub, "status")) {
        printf("usage: wifi [status|on|off|connect <ssid> [pass [channel]]|forget]\n");
        return 1;
    }
    static const char *names[] = {"idle", "connecting", "connected", "failed", "suspended"};
    os_wifi_info_t in;
    os_wifi_get_info(&in);
    printf("wifi: %s (%s)  ssid='%s' ip=%s rssi=%d ch=%d %s\n", names[in.state], in.enabled ? "on" : "off", in.ssid,
           in.ip, in.rssi, in.channel, in.fail_reason ? in.fail_reason : "");
    return 0;
}

static int cmd_server(int argc, char **argv)
{
    if (argc > 2) {
        printf("usage: server [url|clear]\n");
        return 1;
    }
    if (argc == 2) {
        const char *url = argv[1];
        if (!strcmp(url, "clear")) {
            url = "";
        } else if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) {
            printf("the server must start with http:// or https://\n");
            return 1;
        }
        os_cloud_set_server(url);
    }
    os_cloud_info_t in;
    os_cloud_get_info(&in);
    printf("server: %s\n", in.server[0] ? in.server : "(not set)");
    return 0;
}

static int cmd_cloud(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "hangup")) {
        // Drops the kept-alive connection but keeps its session ticket, so the next
        // request resumes the TLS session: the path a connection the network reset takes.
        os_http_hangup();
        printf("cloud: connection closed; the next request resumes the TLS session\n");
        return 0;
    }
    static const char *names[] = {"offline", "connecting", "unclaimed", "claimed", "error", "linked elsewhere"};
    os_cloud_info_t in;
    os_cloud_get_info(&in);
    printf("cloud: %s%s  server=%s\n  id=%s owner=%s\n  claim=%s\n", names[in.state], in.busy ? " (busy)" : "",
           in.server[0] ? in.server : "(not set)", in.id[0] ? in.id : "-", in.owner[0] ? in.owner : "-",
           in.claim_url[0] ? in.claim_url : "-");
    printf("  last http=%d next hello in %d s%s%s\n", in.http_status, in.retry_s, in.error ? "  error: " : "",
           in.error ? in.error : "");
    if (in.message[0]) {
        printf("  server: %s\n", in.message);
    }
    uint32_t requests, connects;
    os_http_stats(&requests, &connects);
    printf("  http: %lu requests on %lu connections, %s\n", (unsigned long)requests, (unsigned long)connects,
           os_http_connected() ? "connection open" : "no connection");
    return cmd_heap(0, NULL);
}

static int cmd_shot(int argc, char **argv)
{
    os_screenshot();
    vTaskDelay(pdMS_TO_TICKS(100));
    return 0;
}

static int cmd_heap(int argc, char **argv)
{
    // The first line is the SRAM, as in 1.x (the heap whose limits matter
    // most: stacks, DMA, LVGL, Bluetooth); PSRAM follows when there is some.
    printf("heap: %u free, %u min, %u largest block\n", (unsigned)heap_caps_get_free_size(OS_MEM_SRAM),
           (unsigned)heap_caps_get_minimum_free_size(OS_MEM_SRAM),
           (unsigned)heap_caps_get_largest_free_block(OS_MEM_SRAM));
    if (os_mem_psram()) {
        // Of that, what malloc can still take: not the 32 KB DMA pool (os_mem.h).
        // Its low point only as a range: os_mem_sram_malloc_min() says why.
        printf("sram: %u free for malloc, %u to %u min\n", (unsigned)os_mem_sram_malloc_free(),
               (unsigned)os_mem_sram_malloc_min(), (unsigned)heap_caps_get_minimum_free_size(OS_MEM_SRAM_MALLOC));
        printf("psram: %u free, %u min, %u largest block, %u total\n", (unsigned)heap_caps_get_free_size(OS_MEM_PSRAM),
               (unsigned)heap_caps_get_minimum_free_size(OS_MEM_PSRAM),
               (unsigned)heap_caps_get_largest_free_block(OS_MEM_PSRAM),
               (unsigned)heap_caps_get_total_size(OS_MEM_PSRAM));
    }
    if (argc > 1 && !strcmp(argv[1], "stacks")) {
        // Bytes each task has never touched since boot (its worst case so far).
        static const char *const names[] = {"taskLVGL", "os", "mesh", "cloud", "lua", "console_repl", "lua_inst", "buttons"};
        for (int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            TaskHandle_t t = xTaskGetHandle(names[i]);
            if (t) {
                printf("  %-12s %5u B of stack never used\n", names[i], (unsigned)uxTaskGetStackHighWaterMark(t));
            }
        }
    }
    return 0;
}


static int cmd_reboot(int argc, char **argv)
{
    esp_restart();
    return 0;
}

// The REPL waits in our command meanwhile, so the UART is ours: read its
// driver directly (the REPL installed it). stdin's VFS would add nothing, and
// in the console's CR mode it holds no byte back.
int console_stream_read(void *buf, size_t n, int timeout_ms)
{
    if (!n) {
        return 0;                           // asking whether this console streams: it does
    }
    int got = uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, buf, n, pdMS_TO_TICKS(timeout_ms));
    return got < 0 ? -1 : got;
}

static void start_now(void)
{
    esp_console_repl_t *repl;
    esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    // One line of history, not 32: each line is a small strdup in SRAM that lives
    // until it's pushed out, the last long-lived thing splitting the heap after an
    // app (measured on 2.2.0). The console mostly talks to tools, and over most
    // serial links it runs in dumb mode, where arrow-key recall doesn't work anyway.
    repl_cfg.max_history_len = 1;
    repl_cfg.prompt = "sol>";
    // lua list, sums and recv parse manifests and hash files on this task:
    // with the default 4 KB, lua list left ~600 bytes of it unused.
    repl_cfg.task_stack_size = 5 * 1024;
    esp_console_dev_uart_config_t uart_cfg = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&uart_cfg, &repl_cfg, &repl));

    const esp_console_cmd_t cmds[] = {
        { .command = "info", .help = "Board pinout, battery, buttons, SD card", .func = cmd_info },
        { .command = "sd", .help = "sd [info|mount|unmount|format yes|test|wtest|single on|off]", .func = cmd_sd },
        { .command = "ls", .help = "ls [dir] - list files on the SD card", .func = cmd_ls },
        { .command = "cat", .help = "cat <file> - print a text file from the SD card", .func = cmd_cat },
        { .command = "rgb", .help = "rgb <index|all> <r> <g> <b>", .func = cmd_rgb },
        { .command = "apps", .help = "List installed apps", .func = cmd_apps },
        { .command = "open", .help = "open <app id|home> - launch an app", .func = cmd_open },
        { .command = "key", .help = "key <up|down|left|right|select|back|home>... - press keys", .func = cmd_key },
        { .command = "wifi", .help = "wifi [status|on|off|connect <ssid> [pass [channel]]|forget]", .func = cmd_wifi },
        { .command = "server", .help = "server [url|clear] - show or set the badge server", .func = cmd_server },
        { .command = "cloud", .help = "cloud [hangup] - badge server link: state, badge ID, owner, claim URL; hangup closes the connection", .func = cmd_cloud },
        { .command = "shot", .help = "Dump a screenshot (decode with tools/badge.py)", .func = cmd_shot },
        { .command = "heap", .help = "heap [stacks] - heap usage, and the tasks' stack margins", .func = cmd_heap },
        { .command = "reboot", .help = "Restart the badge", .func = cmd_reboot },
    };
    for (int i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    }
    // Commands from portable code (os_cmd.h): same signature as esp_console's.
    for (int i = 0; i < os_cmd_count(); i++) {
        const os_cmd_t *c = os_cmd_get(i);
        const esp_console_cmd_t ec = { .command = c->name, .help = c->help, .func = c->fn };
        ESP_ERROR_CHECK(esp_console_cmd_register(&ec));
    }
    esp_console_register_help_command();
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    ESP_LOGI(TAG, "console ready, type 'help'");
}

// The REPL task, the UART driver and the command table hold ~8 KB of heap
// that a badge on battery has no one to talk to with: they start when USB
// power is present (the status bar's rule), at boot or once plugged in.
void console_start(void)
{
    os_on_usb_power(start_now);
}
