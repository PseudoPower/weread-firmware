#include "host.h"

#include "cart_disk_v1.h"
#include "cart_esp32.h"
#include "cart_files_v1.h"
#include "cart_font.h"
#include "cart_pixel_font.h"
#include "cart_profile.h"
#include "cart_sim_pcm.h"
#include "cart_speaker.h"
#include "cart_ui_lvgl.h"
#include "disk_manifest.h"
#include "inkbook_reader_manifest.h"
#include "mod_audio.h"
#include "mod_catalog.h"
#include "mod_disk.h"
#include "mod_files.h"
#include "mod_ibreader.h"
#include "mod_keys.h"
#include "mod_power.h"
#include "mod_settings.h"
#include "mod_timer.h"
#include "music_manifest.h"
#include "native_runner.h"
#include "paper_keys.h"
#include "rv32vm_runner.h"
#include "settings_manifest.h"
#include "static_loader.h"
#include "usb_disk.h"
#if HOST_NETWORK
#include "cart_weread_v1.h"
#include "mod_weread.h"
#include "mod_wifi.h"
#include "network.h"
#include "weread_manifest.h"
#include "weread_net.h"
#endif

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define KIB(n)       ((uint32_t)(n) * 1024u)
#define HOME         "launcher"
#define READER       "inkbook_reader"
#define PLAYER       "music"
#define LENDER       "disk"
#define WEREAD       "weread"
#define SERVICES     10u
#define FONT_CACHE   KIB(256)
#define LAYOUT_STACK KIB(24)
#define AUDIO_STACK  KIB(24)
#define WEREAD_STACK KIB(20) /* TLS 握手与整理章节 */
#define CLEAR_EVERY  10u /* 攒够后等下一次操作才清残影 */
#define CARTS        32u /* 存储卡上的应用数上限 */
#define UI_PRIORITY  4u /* 高于 layout */
#define PARK_MS      2000
#define VOLUME_STEP  5
#define LINGER_MS    3000u /* 停止或暂停后功放再开这么久，换歌时不断电 */
#define GOODBYE_MS   8000 /* 重启前等提示画完 */

static const char TAG[] = "cartos";

/* embedded.S */
extern const uint8_t font_start[], font_end[], launcher_start[], launcher_end[];

extern const cart_app_entry_t app_disk;
extern const cart_app_entry_t app_inkbook_reader;
extern const cart_app_entry_t app_music;
extern const cart_app_entry_t app_settings;
extern const cart_app_entry_t app_weread;
static const cart_static_app_t apps[] = {
    {READER, inkbook_reader_name, &inkbook_reader_manifest, &app_inkbook_reader, true, inkbook_reader_icon, &inkbook_reader_scenes},
#if HOST_NETWORK
    {WEREAD, weread_name, &weread_manifest, &app_weread, true, weread_icon, &weread_scenes},
#endif
    {PLAYER, music_name, &music_manifest, &app_music, true, music_icon, NULL},
    {LENDER, disk_name, &disk_manifest, &app_disk, true, disk_icon, NULL},
    {"settings", settings_name, &settings_manifest, &app_settings, true, settings_icon, NULL}
};
static const cart_registry_t registry = {apps, sizeof(apps) / sizeof(apps[0])};

static struct {
    host_cfg_t           cfg;
    TaskHandle_t         task;
    /* 主机与各模块各有自己的锁；大块内存来自 PSRAM。 */
    cart_esp32_hal_t     hal, large, font_hal, reader_hal, audio_hal, input_hal, speaker_hal;
    cart_esp32_worker_t  refresh, layout, sound;
    cart_esp32_files_t   books, music, carts;
    mod_disk_t           disk;
    int64_t              restart_at; /* 存储卡已收回，最晚在此时重启；0 表示没有 */
    cart_eink_t          eink;
    cart_eink_input_t    input;
    cart_font_t         *font;
    cart_mem_ticket_t    font_ticket;
    cart_ui_lvgl_t      *ui;
    mod_ibreader_t      *reader;
    mod_audio_t         *audio;
    cart_speaker_t      *speaker; /* 没有喇叭的设备为 NULL，由 pcm 无声地走时间 */
    cart_sim_pcm_t       pcm;
    mod_files_t         *names;
    mod_settings_t      *settings;
    mod_timer_t         *timer;
    mod_keys_t          *keys;
    paper_feel_t         feel;
    mod_power_t          power;
#if HOST_NETWORK
    cart_esp32_hal_t     weread_hal;
    cart_esp32_worker_t  fetch;
    cart_esp32_files_t   shelf;
    mod_weread_t        *weread;
    cart_service_t       weread_service;
    mod_wifi_t           wifi;
    bool                 fetch_paused;
#endif
    cart_power_state_t   supply; /* 正在显示的 */
    cart_native_runner_t runner;
    cart_rv32vm_runner_t vm_runner;
    cart_static_loader_t loader;
    cart_loader_t        flash_loader, card_loader;
    cart_loader_pair_t   mapped_then_card, builtin_then_rest;
    cart_source_t        source;
    cart_service_t       catalog, service[SERVICES];
    cart_host_t         *host;
    cart_stop_reason_t   stop;
    bool                 suspended, sound_paused, layout_paused;
    atomic_bool          settled;
} d;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void must(cart_err_t err, const char *what)
{
    if (err == CART_OK) return;
    ESP_LOGE(TAG, "%s: error %d", what, (int)err);
    abort();
}

static void log_line(void *ctx, const char *app_id, int level, const char *msg, size_t len)
{
    (void)ctx;
    ESP_LOGI(TAG, "%s (%d): %.*s", app_id, level, (int)len, msg);
}

/* 卡上的应用不能与内置应用同名，见 cart_source_add_file。 */
static bool authorize(void *ctx, const char *app_id, const char *service, uint16_t version)
{
    (void)ctx;
    (void)version;
#if HOST_NETWORK
    if (strcmp(service, CART_WIFI_SERVICE) == 0) return strcmp(app_id, "settings") == 0;
    if (strcmp(service, CART_WEREAD_SERVICE) == 0) return strcmp(app_id, WEREAD) == 0;
#endif
    if (strcmp(service, CART_KEYS_SERVICE) == 0) { /* 两个阅读应用只用来判断有没有这一页设置 */
        return strcmp(app_id, "settings") == 0 || strcmp(app_id, READER) == 0 || strcmp(app_id, WEREAD) == 0;
    }
    if (strcmp(service, CART_FILES_SERVICE) == 0) return strcmp(app_id, PLAYER) == 0 || strcmp(app_id, READER) == 0;
    return strcmp(service, CART_DISK_SERVICE) != 0 || strcmp(app_id, LENDER) == 0;
}

static void wake_main(void *ctx)
{
    (void)ctx;
    xTaskNotifyGive(d.task);
}

/* 桌面在 Flash 中原地执行。 */
static cart_err_t find_in_flash(void *ctx, const char *id, cart_location_t *out)
{
    (void)ctx;
    if (strcmp(id, HOME) != 0) return CART_ERR_NOT_FOUND;
    out->mapped = launcher_start;
    out->mapped_bytes = (uint32_t)(launcher_end - launcher_start);
    return CART_OK;
}

static uint64_t pcm_clock(void *ctx)
{
    (void)ctx;
    return (uint64_t)esp_timer_get_time();
}

static cart_sys_hal_t large_heap(cart_esp32_hal_t *h, TaskHandle_t wake)
{
    cart_esp32_hal_init(h, wake);
    h->psram_from = 1u;
    return cart_esp32_hal_interface(h);
}

static void start_panel(void)
{
    const host_cfg_t *c = &d.cfg;
    const cart_eink_cfg_t eink = {
        .sys = cart_esp32_hal_interface(&d.large), .board = c->board, .display = c->display,
        .work = {cart_esp32_worker_notify, &d.refresh}, .done = {wake_main, NULL},
        .guard = c->refreshing, .clear_every = CLEAR_EVERY
    };
    must(cart_eink_init(&d.eink, &eink), "panel");
    must(cart_esp32_worker_start(&d.refresh, "refresh", KIB(8), 4u, tskNO_AFFINITY, cart_eink_work, &d.eink), "refresh");
    cart_esp32_hal_init(&d.input_hal, d.task);
    const cart_sys_hal_t input = cart_esp32_hal_interface(&d.input_hal);
    cart_eink_input_init(&d.input, &input, c->board);
}

static cart_font_cfg_t font_cfg(void)
{
    return d.cfg.font
        ? (cart_font_cfg_t){.data = d.cfg.font, .size = d.cfg.font_size, .cache_bytes = FONT_CACHE,
                            .more = font_start, .more_size = (size_t)(font_end - font_start)} /* 缺的字从自带字体取 */
        : (cart_font_cfg_t){.data = font_start, .size = (size_t)(font_end - font_start), .cache_bytes = FONT_CACHE};
}

static void start_font(void)
{
    const cart_sys_hal_t sys = large_heap(&d.font_hal, NULL);
    cart_font_cfg_t cfg = font_cfg();
    if (d.cfg.font && cart_font_create(&sys, &cfg, &d.font) != CART_OK) {
        d.cfg.font = NULL; /* 不能用时换回自带字体 */
        cfg = font_cfg();
    }
    if (!d.font) must(cart_font_create(&sys, &cfg, &d.font), "font");
}

static void charge_font(void)
{
    const cart_font_cfg_t cfg = font_cfg();
    const size_t bytes = cart_font_footprint(&cfg);
    cart_mem_account_t account = {.pool = CART_MEM_SYSTEM};
    must(cart_bind_service(d.host, CART_UI_SERVICE, CART_UI_VERSION, &account.svc_id), "font account");
    must(cart_mem_reserve(cart_host_memory(d.host), account, bytes, &d.font_ticket), "font memory");
    must(cart_mem_commit(cart_host_memory(d.host), d.font_ticket, bytes), "font memory");
}

/* ---- 微信读书：自己的任务、文件与锁，也只在 470 上 ---- */

#if HOST_NETWORK
static bool weread_picture(void *ctx, const uint8_t *data, size_t len, uint16_t max, uint8_t *grey, uint16_t *side)
{
    (void)ctx;
    return mod_ibreader_picture(d.reader, data, len, max, grey, side);
}

/* 先于阅读模块：它从这里取书。图片由阅读模块解码。 */
static void create_weread(mod_ibreader_cfg_t *reader)
{
    const cart_sys_hal_t sys = large_heap(&d.weread_hal, d.task);
    wr_hal_t net;
    must(WereadNetCreate(&net) ? CART_OK : CART_ERR_NOMEM, "WeRead net");
    const mod_weread_cfg_t cfg = {
        .sys = &sys, .net = &net, .cancel = WereadNetCancel, .root = d.cfg.card_root,
        .files = cart_esp32_files_interface(&d.shelf), .store = cart_esp32_store_interface(&d.shelf),
        .notify = {cart_esp32_worker_notify, &d.fetch}, .picture = weread_picture
    };
    must(mod_weread_create(&cfg, &d.weread), "WeRead");
    reader->books = mod_weread_books(d.weread);
}

static bool weread_busy(void) { return mod_weread_busy(d.weread); }
static bool weread_still(void) { return d.fetch_paused; }
static void weread_root(const char *root) { d.shelf.root = root; }

/* 先结束请求，再等这一步做完。正在握手时等不到，由调用者决定是否继续。 */
static void weread_hold(void)
{
    WereadNetHold(true);
    d.fetch_paused = cart_esp32_worker_pause(&d.fetch, pdMS_TO_TICKS(PARK_MS));
    if (d.fetch_paused) cart_esp32_files_suspend(&d.shelf);
    else ESP_LOGW(TAG, "close: WeRead still at work");
}

static void weread_go_on(void)
{
    if (d.fetch_paused) cart_esp32_worker_resume(&d.fetch);
    d.fetch_paused = false;
    WereadNetHold(false);
}
#else
static bool weread_busy(void) { return false; }
static bool weread_still(void) { return true; }
static void weread_root(const char *root) { (void)root; }
static void weread_hold(void) { }
static void weread_go_on(void) { }
#endif

/* ---- 停下读文件的任务，关闭文件 ---- */

static void close_files(void)
{
    const int64_t until = now_ms() + PARK_MS;
    while (!mod_audio_park(d.audio) && now_ms() < until) vTaskDelay(pdMS_TO_TICKS(10));
    (void)mod_audio_tick(d.audio);
    weread_hold();
    mod_ibreader_hold(d.reader, true); /* 转换停在当前一步 */
    d.sound_paused = cart_esp32_worker_pause(&d.sound, pdMS_TO_TICKS(PARK_MS));
    d.layout_paused = cart_esp32_worker_pause(&d.layout, pdMS_TO_TICKS(PARK_MS));
    /* 仍在读文件的一方留着句柄，另一侧会等它，等不到就取消。 */
    if (d.sound_paused) cart_esp32_files_suspend(&d.music);
    if (d.layout_paused) cart_esp32_files_suspend(&d.books);
    if (!d.sound_paused || !d.layout_paused) {
        ESP_LOGW(TAG, "close: audio %d, layout %d", (int)d.sound_paused, (int)d.layout_paused);
    }
    cart_esp32_files_suspend(&d.carts);
}

static void resume_workers(void)
{
    if (d.sound_paused) cart_esp32_worker_resume(&d.sound);
    if (d.layout_paused) cart_esp32_worker_resume(&d.layout);
    d.sound_paused = d.layout_paused = false;
    mod_ibreader_hold(d.reader, false);
    weread_go_on();
}

/* ---- 借给电脑的存储卡 ---- */

static cart_disk_state_t disk_state(void *ctx)
{
    (void)ctx;
    switch (usb_disk_state()) {
    case USB_DISK_WAITING: return CART_DISK_WAITING;
    case USB_DISK_IN_USE:  return CART_DISK_LENT;
    case USB_DISK_EJECTED: return CART_DISK_EJECTED;
    case USB_DISK_FAILED:  return CART_DISK_FAILED;
    default:               return d.music.root ? CART_DISK_OURS : CART_DISK_NO_CARD;
    }
}

static cart_err_t disk_lend(void *ctx)
{
    (void)ctx;
    close_files();
    if (d.sound_paused && d.layout_paused && weread_still() && d.cfg.lend_card()) {
        d.books.root = d.music.root = d.carts.root = NULL; /* 从此不再打开文件 */
        weread_root(NULL);
        resume_workers();
        return CART_OK;
    }
    resume_workers();
    d.cfg.look_for_card();
    return CART_ERR_IO;
}

/* 提示画完后由 host_step 重启。 */
static void disk_take_back(void *ctx)
{
    (void)ctx;
    d.cfg.take_back_card();
    d.restart_at = now_ms() + GOODBYE_MS;
    host_notice("U 盘", "正在重新读取存储卡。");
}

bool host_card_lent(void) { return d.restart_at != 0 || mod_disk_is_lent(&d.disk); }

static cart_pcm_api_t start_sound(void)
{
    const bsp_audio_t *audio = bsp_audio_get();
    if (audio) {
        d.speaker = (cart_speaker_t *)heap_caps_malloc(sizeof(*d.speaker), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        must(d.speaker ? CART_OK : CART_ERR_NOMEM, "speaker");
        cart_esp32_hal_init(&d.speaker_hal, NULL);
        const cart_speaker_cfg_t cfg = {
            .sys = cart_esp32_hal_interface(&d.speaker_hal), .audio = audio, .running = d.cfg.playing, .linger_ms = LINGER_MS
        };
        must(cart_speaker_init(d.speaker, &cfg), "speaker");
        return cart_speaker_pcm(d.speaker);
    }
    cart_sim_pcm_init(&d.pcm, pcm_clock, NULL);
    return cart_sim_pcm_interface(&d.pcm);
}

/* 时钟没有设置过时为 0。2025 年起才算。 */
static uint64_t unix_s(void)
{
    const time_t t = time(NULL);
    return t >= 1735689600 ? (uint64_t)t : 0u;
}

/* 划线与笔记的标识。 */
static void random_id(uint8_t *out, size_t n) { esp_fill_random(out, n); }

/* ---- 震动：按键由 mod_keys、点屏幕由 ui_lvgl 报告，何时震与各档的值在 paper_keys.c ---- */

static void buzz(void *ctx, const paper_buzz_t *how)
{
    (void)ctx;
    d.cfg.buzz(NULL, how->strength, how->ms);
}

static uint32_t buzz_level(void) { return mod_settings_get(d.settings, CART_SETTING_HAPTIC); }

static void felt(void *ctx)
{
    (void)ctx;
    paper_feel_now(&d.feel, buzz_level());
}

static void tapped(void *ctx)
{
    (void)ctx;
    paper_feel_tapped(&d.feel);
}

static void apply_setting(void *ctx, uint32_t id, uint32_t value)
{
    if (id != CART_SETTING_HAPTIC) d.cfg.apply(ctx, id, value);
    else if (d.settings) paper_feel_now(&d.feel, value); /* 换档时震一下供比较，启动时不震 */
}

/* 见“输入”一节。 */
static const char *scene(void *ctx);
static void act(void *ctx, uint32_t action);

static void create_keys(const cart_sys_hal_t *sys)
{
    const mod_keys_cfg_t cfg = {
        .sys = sys, .device = &paper_keys, .missing = paper_keys_missing(d.cfg.board->key_mask),
        .changeable = HOST_KEYS, .light = bsp_has_cap(BSP_CAP_FRONTLIGHT), .scenes = cart_source_scenes(&d.source),
        .scene = scene, .act = act, .felt = felt, .load = d.cfg.load_keys, .save = d.cfg.save_keys
    };
    must(mod_keys_create(&cfg, &d.keys), "keys");
}

/* ---- 下拉菜单：有前光的机型才有 ---- */

static void key(uint32_t k);

static uint32_t pull_get(void *ctx, cart_ui_lvgl_pull_t what)
{
    (void)ctx;
    switch (what) {
    case CART_UI_LVGL_PULL_LIGHT:  return mod_settings_get(d.settings, CART_SETTING_LIGHT);
    case CART_UI_LVGL_PULL_WARMTH:
        return bsp_has_cap(BSP_CAP_FRONTLIGHT_WARM) ? mod_settings_get(d.settings, CART_SETTING_WARMTH) : CART_UI_LVGL_PULL_NONE;
#if HOST_NETWORK
    case CART_UI_LVGL_PULL_WIFI:   return mod_wifi_status(&d.wifi);
#else
    case CART_UI_LVGL_PULL_WIFI:   return CART_UI_LVGL_PULL_NONE;
#endif
    default:                       return 0u;
    }
}

static void open_settings(void)
{
    if (mod_disk_is_lent(&d.disk)) {
        key(CART_KEY_BACK); /* 与回桌面相同，由应用先问一次 */
        return;
    }
    const char *front = cart_host_app_id(d.host);
    if (!front || strcmp(front, "settings") != 0) (void)cart_host_request_switch(d.host, "settings", NULL, 0u);
}

static void pull_set(void *ctx, cart_ui_lvgl_pull_t what, uint32_t value)
{
    (void)ctx;
    switch (what) {
    case CART_UI_LVGL_PULL_LIGHT:    mod_settings_set(d.settings, d.host, CART_SETTING_LIGHT, value); break;
    case CART_UI_LVGL_PULL_WARMTH:   mod_settings_set(d.settings, d.host, CART_SETTING_WARMTH, value); break;
#if HOST_NETWORK
    case CART_UI_LVGL_PULL_WIFI:     (void)mod_wifi_switch(&d.wifi, value != 0u); break; /* 忙时不理会 */
#endif
    case CART_UI_LVGL_PULL_SETTINGS: open_settings(); break;
    default:                         break;
    }
}

static void create_modules(void)
{
    d.feel = (paper_feel_t){.buzz = buzz};
    const cart_sys_hal_t sys = cart_esp32_hal_interface(&d.hal), large = cart_esp32_hal_interface(&d.large);
    const cart_ui_lvgl_cfg_t ui = {
        .sys = large, .panel = cart_eink_panel(&d.eink, CART_UI_CAP_GRAY | CART_UI_CAP_TOUCH | CART_UI_CAP_SLOW), .font = d.font,
        .fallback = &cart_pixel_12, .icons = cart_source_icons(&d.source), .two_tone = true,
        .status_bar = true, .full = {.load = d.cfg.load_full, .save = d.cfg.save_full},
        .pulldown = {.get = bsp_has_cap(BSP_CAP_FRONTLIGHT) ? pull_get : NULL, .set = pull_set},
        .touch = {.tapped = tapped}
    };
    must(cart_ui_lvgl_create(&ui, &d.ui), "interface");

    const cart_sys_hal_t reading = large_heap(&d.reader_hal, d.task);
    mod_ibreader_cfg_t reader = {
        .sys = &reading, .files = cart_esp32_files_interface(&d.books), .font = d.font, .two_tone = true,
        .store = cart_esp32_store_interface(&d.books), .dirs = cart_esp32_dirs_interface(&d.books),
        .notify = {cart_esp32_worker_notify, &d.layout}, .unix_s = unix_s, .random = random_id, .doc_bytes = KIB(1024)
    };
    if (d.cfg.device_id) memcpy(reader.device_id, d.cfg.device_id, sizeof(reader.device_id));
#if HOST_NETWORK
    create_weread(&reader);
#endif
    must(mod_ibreader_create(&reader, &d.reader), "reader");

    const cart_sys_hal_t playing = large_heap(&d.audio_hal, NULL);
    const mod_audio_cfg_t audio = {
        .sys = &playing, .files = cart_esp32_files_interface(&d.music), .dirs = cart_esp32_dirs_interface(&d.music),
        .pcm = start_sound(), .notify = {cart_esp32_worker_notify, &d.sound}, /* 刷屏最长 1.5 秒，期间解码速度减半，要靠预存的声音接上。 */
        .volume = 50u, .queue_ms = 1000u
    };
    must(mod_audio_create(&audio, &d.audio), "audio");

    const mod_settings_cfg_t settings = {
        .sys = &sys, .load = d.cfg.load, .save = d.cfg.save, .apply = apply_setting,
        .offered = 1u << CART_SETTING_SLEEP |
                   (bsp_has_cap(BSP_CAP_HAPTIC) ? 1u << CART_SETTING_HAPTIC : 0u) |
                   (bsp_has_cap(BSP_CAP_FRONTLIGHT) ? 1u << CART_SETTING_LIGHT : 0u) |
                   (bsp_has_cap(BSP_CAP_FRONTLIGHT_WARM) ? 1u << CART_SETTING_WARMTH : 0u)
    };
    must(mod_settings_create(&settings, &d.settings), "settings");
    const mod_files_cfg_t names = {.sys = &large, .dirs = cart_esp32_dirs_interface(&d.music)};
    must(mod_files_create(&names, &d.names), "files");
    must(mod_timer_create(&sys, &d.timer), "timer");
    create_keys(&large);
    mod_disk_init(&d.disk, &(mod_disk_port_t){.state = disk_state, .lend = disk_lend, .take_back = disk_take_back});
    mod_power_init(&d.power, &(mod_power_cfg_t){.sys = &sys, .read = d.cfg.read_supply});
    d.supply.percent = CART_POWER_NO_BATTERY;
#if HOST_NETWORK
    mod_wifi_init(&d.wifi, NetworkPort());
    NetworkStart(wake_main, NULL);
#endif
}

static void create_host(void)
{
    const cart_sys_hal_t sys = cart_esp32_hal_interface(&d.hal), large = cart_esp32_hal_interface(&d.large);
    cart_native_runner_init(&d.runner, &large, &registry);
    cart_rv32vm_runner_init(&d.vm_runner, &large);
    cart_static_loader_init(&d.loader, &registry);
    cart_loader_init(&d.flash_loader, &(cart_loader_cfg_t){
        .sys = large, .isa_flags = cart_rv32vm_isa_flags(), .find = find_in_flash
    });
    cart_loader_init(&d.card_loader, &(cart_loader_cfg_t){
        .sys = large, .files = cart_esp32_files_interface(&d.carts), .isa_flags = cart_rv32vm_isa_flags(),
        .find = cart_source_find_location, .find_ctx = &d.source
    });
    /* 内置应用、Flash 中的桌面、存储卡，前者优先。 */
    const cart_app_loader_t builtin = cart_static_loader_interface(&d.loader);
    const cart_app_loader_t mapped = cart_loader_interface(&d.flash_loader);
    const cart_app_loader_t card = cart_loader_interface(&d.card_loader);
    cart_loader_pair_init(&d.mapped_then_card, &mapped, &card);
    const cart_app_loader_t rest = cart_loader_pair_interface(&d.mapped_then_card);
    cart_loader_pair_init(&d.builtin_then_rest, &builtin, &rest);

    cart_host_cfg_t cfg = {
        .sys = sys, .mode = CART_HOST_MODE_LAUNCHER, .home_app_id = HOME, .fallback_app_id = HOME,
        .supported_abi_ver = CART_GUEST_ABI_VERSION, .memory = cart_profile_paper.memory,
        .max_app_ram_bytes = KIB(256), .max_app_image_bytes = KIB(256), .authorize_svc = authorize,
        /* 只防应用卡死。实测回桌面最长 570 ms，打开音乐 260 ms，超时会结束应用，桌面自己超时则整机停住。 */
        .event_exec_timeout_ms = 5000u, .event_wall_timeout_ms = 10000u,
        .pause_budget_insns = 20000u, .pause_wall_timeout_ms = 500u, .log_fn = log_line
    };
    cfg.runners[CART_ARCH_NATIVE] = cart_native_runner_interface(&d.runner);
    cfg.runners[CART_ARCH_RV32IM] = cart_rv32vm_runner_interface(&d.vm_runner);
    cfg.loader = cart_loader_pair_interface(&d.builtin_then_rest);
    d.host = cart_host_create(&cfg);
    if (!d.host) must(CART_ERR_NOMEM, "host");
    d.catalog = cart_mod_catalog_source_service(&d.source);
    must(cart_register_service(d.host, &d.catalog, NULL), "catalog");
    const cart_service_t impls[] = {
        cart_ui_lvgl_service(d.ui), mod_timer_service(d.timer), mod_power_service(&d.power),
        mod_settings_service(d.settings), mod_ibreader_service(d.reader), mod_files_service(d.names),
        mod_audio_service(d.audio), mod_disk_service(&d.disk),
#if HOST_KEYS
        mod_keys_service(d.keys),
#endif
#if HOST_NETWORK
        mod_wifi_service(&d.wifi)
#endif
    };
    const size_t count = sizeof(impls) / sizeof(impls[0]);
    _Static_assert(sizeof(impls) / sizeof(impls[0]) <= SERVICES, "SERVICES");
    must(cart_profile_assemble(d.host, &cart_profile_paper, impls, count, d.service, SERVICES, NULL), "services");
#if HOST_NETWORK
    d.weread_service = mod_weread_service(d.weread);
    must(cart_register_service(d.host, &d.weread_service, NULL), "WeRead service");
#endif
    charge_font();
}

void host_start(const host_cfg_t *cfg)
{
    d.cfg = *cfg;
    d.task = xTaskGetCurrentTaskHandle();
    vTaskPrioritySet(NULL, UI_PRIORITY); /* 转换一本书要几分钟，期间点按仍要立刻有反应 */
    cart_esp32_hal_init(&d.hal, d.task);
    (void)large_heap(&d.large, NULL);
    cart_source_init(&d.source, &registry, NULL, 0u);
    start_panel();
    start_font();
    create_modules();
    create_host();
    must(cart_esp32_worker_start(&d.layout, "layout", LAYOUT_STACK, 3u, tskNO_AFFINITY, mod_ibreader_work, d.reader), "layout task");
    must(cart_esp32_worker_start(&d.sound, "audio", AUDIO_STACK, 10u, 1, mod_audio_work, d.audio), "audio task");
#if HOST_NETWORK
    must(cart_esp32_worker_start(&d.fetch, "weread", WEREAD_STACK, 3u, tskNO_AFFINITY, mod_weread_work, d.weread), "WeRead task");
#endif
    must(cart_host_start(d.host, HOME, NULL, 0u), "desktop");
}

/* ---- 存储卡 ---- */

static void look_for_carts(void)
{
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    d.source.ext = (cart_ext_app_t *)heap_caps_calloc(CARTS, sizeof(cart_ext_app_t), caps);
    if (!d.source.ext) return;
    d.source.icons = (uint8_t *)heap_caps_malloc(CARTS * CART_ICON_BYTES, caps); /* 没有也能用 */
    d.source.icon_side = CART_ICON_SIDE;
#if HOST_KEYS
    d.source.scenes = (cart_ext_scenes_t *)heap_caps_calloc(CARTS, sizeof(cart_ext_scenes_t), caps); /* 同上 */
#endif
    d.source.cap = (uint16_t)CARTS;
    const cart_dir_api_t dirs = cart_esp32_dirs_interface(&d.carts);
    (void)cart_source_add_dir(&d.source, &d.card_loader, &dirs, "", true); /* 多数卡上没有这个目录 */
    if (d.source.count == 0u) {
        heap_caps_free(d.source.ext);
        heap_caps_free(d.source.icons);
        heap_caps_free(d.source.scenes);
        d.source.ext = NULL;
        d.source.icons = NULL;
        d.source.scenes = NULL;
        d.source.cap = 0u;
    } else if (d.source.count < d.source.cap) {
        cart_ext_app_t *ext = (cart_ext_app_t *)heap_caps_realloc(d.source.ext, d.source.count * sizeof(*ext), caps);
        if (ext) d.source.ext = ext;
        if (d.source.icons) {
            uint8_t *icons = (uint8_t *)heap_caps_realloc(d.source.icons, d.source.count * CART_ICON_BYTES, caps);
            if (icons) d.source.icons = icons;
        }
        if (d.source.scenes) {
            cart_ext_scenes_t *scenes = (cart_ext_scenes_t *)heap_caps_realloc(d.source.scenes, d.source.count * sizeof(*scenes), caps);
            if (scenes) d.source.scenes = scenes;
        }
        d.source.cap = d.source.count;
    }
    ESP_LOGI(TAG, "%u applications on the card", d.source.count);
}

void host_card(const host_card_t *card)
{
    d.books.root = d.music.root = card ? card->files : NULL;
    d.carts.root = card ? card->apps : NULL;
    weread_root(d.books.root);
    if (!card || d.source.ext) return;
    look_for_carts();
    /* 桌面只在启动时数应用。 */
    const char *front = cart_host_app_id(d.host);
    if (d.source.count != 0u && front && strcmp(front, HOME) == 0) {
        (void)cart_host_request_switch(d.host, HOME, NULL, 0u);
    }
}

/* ---- 输入 ---- */

void host_input(const bsp_input_event_t *event) { cart_eink_input_put(event, &d.input); }

static void key(uint32_t k)
{
    if (cart_ui_lvgl_pull_up(d.ui)) return; /* 下拉菜单开着时，按键只收起它 */
    /* 翻页键先给列表或书页，都不需要时再交给应用。 */
    if ((k == CART_KEY_PREV || k == CART_KEY_NEXT) && cart_ui_lvgl_turn(d.ui, k == CART_KEY_NEXT ? 1 : -1)) return;
    const cart_event_t ev = {.type = CART_EV_KEY, .target_app_gen = cart_host_app_gen(d.host), .arg0 = k};
    if (ev.target_app_gen != 0u) (void)cart_post_event(d.host, &ev);
}

static void go_home(void)
{
    (void)cart_ui_lvgl_pull_up(d.ui);
    if (mod_disk_is_lent(&d.disk)) {
        key(CART_KEY_BACK); /* 由应用先问一次 */
        return;
    }
    const char *front = cart_host_app_id(d.host);
    if (!front || strcmp(front, HOME) != 0) (void)cart_host_request_switch(d.host, HOME, NULL, 0u);
}

static void change_volume(int way)
{
    const int to = (int)mod_audio_volume(d.audio) + VOLUME_STEP * way;
    mod_audio_set_volume(d.audio, d.host, (uint8_t)(to < 0 ? 0 : to > 100 ? 100 : to));
    cart_ui_lvgl_level(d.ui, "音量", mod_audio_volume(d.audio));
}

static void change_light(int way)
{
    cart_ui_lvgl_level(d.ui, "前光", mod_settings_step(d.settings, d.host, CART_SETTING_LIGHT, way));
}

static const char *scene(void *ctx)
{
    (void)ctx;
    return cart_ui_lvgl_scene(d.ui);
}

/* 待机与关机由电源策略执行，不从这里经过。 */
static void act(void *ctx, uint32_t action)
{
    (void)ctx;
    if (d.suspended || d.stop != CART_STOP_NONE) return;
    mod_power_used(&d.power); /* 一直按着也算 */
    cart_eink_used(&d.eink);
    switch (action) {
    case CART_ACTION_NONE:        break;
    case CART_ACTION_HOME:        go_home(); break;
    case CART_ACTION_VOLUME_UP:   change_volume(1); break;
    case CART_ACTION_VOLUME_DOWN: change_volume(-1); break;
    case CART_ACTION_LIGHT_UP:    change_light(1); break;
    case CART_ACTION_LIGHT_DOWN:  change_light(-1); break;
    default:
        if (action <= CART_ACTION_SCENE_LAST) key(action);
        break;
    }
}

static bool listens(void)
{
    if (d.suspended || d.stop != CART_STOP_NONE) return false;
    mod_power_used(&d.power);
    cart_eink_used(&d.eink);
    return true;
}

static void press(bsp_key_t k, host_press_t how, uint64_t at_us)
{
    if (k == BSP_KEY_POWER || !listens()) return;
    if (how == HOST_KEY_DOWN) mod_keys_down(d.keys, (uint16_t)k, at_us);
    else if (how == HOST_KEY_UP) mod_keys_up(d.keys, (uint16_t)k, at_us);
    else mod_keys_long(d.keys, (uint16_t)k);
}

void host_key(bsp_key_t k, host_press_t how) { press(k, how, 0u); }
void host_keys_cancel(void) { mod_keys_cancel(d.keys); }

static void read_input(void)
{
    cart_eink_event_t e;
    while (cart_eink_input_take(&d.input, &e)) {
        if (!e.touch) {
            press(e.key, e.pressed ? HOST_KEY_DOWN : HOST_KEY_UP, e.at_us);
            continue;
        }
        if (!listens()) continue;
        cart_ui_lvgl_pointer(d.ui, e.x, e.y, e.pressed);
    }
}

/* ---- 提示、待机 ---- */

void host_redraw(void)
{
    atomic_store(&d.settled, false);
    cart_ui_lvgl_redraw(d.ui, CART_REFRESH_FULL);
    xTaskNotifyGive(d.task);
}

void host_notice(const char *title, const char *text)
{
    cart_ui_lvgl_notice(d.ui, title, text);
    host_redraw();
}

bool host_settled(void) { return atomic_load(&d.settled); }
bool host_panel_ready(void) { return cart_eink_ready(&d.eink); }

void host_suspend(void)
{
    if (d.suspended) return;
    (void)cart_ui_lvgl_pull_up(d.ui);
    if (mod_disk_is_lent(&d.disk)) d.cfg.take_back_card(); /* 关机：让写入中的扇区写完 */
    close_files();
    if (d.speaker) (void)cart_speaker_rest(d.speaker, true);
    d.suspended = true;
    paper_feel_forget(&d.feel);
    mod_keys_cancel(d.keys);
    d.cfg.buzz(NULL, 0u, 0u);
}

void host_resume(void)
{
    if (!d.suspended) return;
    d.suspended = false;
    resume_workers();
    mod_power_used(&d.power);
}

host_frames_t host_frames(void)
{
    return (host_frames_t){atomic_load(&d.eink.shown), atomic_load(&d.eink.failed), !cart_eink_ready(&d.eink)};
}

/* ---- 运行 ---- */

static uint32_t tick_power(void)
{
    const mod_power_rules_t rules = {
        .sleep_s = mod_settings_get(d.settings, CART_SETTING_SLEEP),
        .busy = mod_audio_is_playing(d.audio) || host_card_lent() || mod_ibreader_busy(d.reader) /* 也在转换电子书时 */ || weread_busy()
    };
    mod_power_due_t due;
    const uint32_t wait = mod_power_tick(&d.power, d.host, &rules, &due);
    if (due == MOD_POWER_SLEEP) d.cfg.sleep();
    const cart_power_state_t s = mod_power_state(&d.power);
    if (s.percent != d.supply.percent || s.flags != d.supply.flags) {
        d.supply = s;
        cart_ui_lvgl_battery(d.ui, s.percent, mod_power_note(&s));
    }
    if (mod_power_low(&d.power)) cart_ui_lvgl_level(d.ui, "电量低", s.percent);
    return wait;
}

/* 时钟没有设置过时不显示时间。 */
static void tick_status(void)
{
    char name[96];
    mod_audio_name(d.audio, name, sizeof(name));
    cart_ui_lvgl_playing(d.ui, name);
#if HOST_NETWORK
    cart_ui_lvgl_network(d.ui, mod_wifi_connected(&d.wifi) ? CART_UI_LVGL_ONLINE : CART_UI_LVGL_OFFLINE);
#endif
    struct tm t;
    const time_t now = time(NULL);
    const bool known = localtime_r(&now, &t) && t.tm_year >= 125; /* 2025 年起 */
    cart_ui_lvgl_clock(d.ui, known ? t.tm_hour * 60 + t.tm_min : -1);
}

static void draw(uint32_t *wait)
{
    if (!cart_eink_ready(&d.eink)) return; /* 刷新结束会唤醒主任务 */
    tick_status();
    cart_eink_policy(&d.eink, cart_ui_lvgl_clear_every(d.ui));
    const uint32_t ui = cart_ui_lvgl_tick(d.ui);
    if (ui < *wait) *wait = ui;
    if (cart_eink_ready(&d.eink) && ui != 0u) atomic_store(&d.settled, true);
}

uint32_t host_step(void)
{
    uint32_t wait = UINT32_MAX;
    if (d.restart_at != 0) {
        if ((host_settled() && host_panel_ready()) || now_ms() >= d.restart_at) {
            d.cfg.buzz(NULL, 0u, 0u); /* 引脚的电平会留到重启之后 */
            esp_restart();
        }
        wait = 50u;
    }
    read_input();
    if (d.suspended) {
        /* 只画完待机提示，之后面板交给电源侧。 */
        if (!host_settled()) draw(&wait);
        return wait;
    }
    bool more = false;
    if (d.stop == CART_STOP_NONE) {
        const cart_pump_result_t r = cart_host_pump(d.host, 50000u, 4000u);
        more = r.needs_more || r.waiting_load;
        d.stop = r.stop_reason;
        if (d.stop != CART_STOP_NONE) {
            ESP_LOGE(TAG, "stopped, reason %d", (int)d.stop);
            host_notice("CartOS", "桌面无法运行，请重新开机。");
        }
    }
    paper_feel_due(&d.feel, buzz_level()); /* 应用已收到这次点按；先震再画 */
    if (mod_files_tick(d.names)) more = true;
#if HOST_NETWORK
    mod_wifi_tick(&d.wifi, d.host);
#endif
    draw(&wait);
    paper_feel_due(&d.feel, buzz_level()); /* 按住后开始连续动作的那一下 */
    const uint32_t due[] = {mod_timer_tick(d.timer), mod_settings_tick(d.settings), mod_audio_tick(d.audio), tick_power(),
                            mod_disk_tick(&d.disk, d.host), mod_keys_tick(d.keys),
                            d.speaker ? cart_speaker_rest(d.speaker, false) : UINT32_MAX};
    for (size_t i = 0u; i < sizeof(due) / sizeof(due[0]); ++i) {
        if (due[i] < wait) wait = due[i];
    }
    return more ? 0u : wait;
}

bool host_running(void) { return d.stop == CART_STOP_NONE; }

void host_report(void)
{
    const uint32_t in = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, ext = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "internal free %u least %u largest %u; psram free %u least %u largest %u",
             (unsigned)heap_caps_get_free_size(in), (unsigned)heap_caps_get_minimum_free_size(in),
             (unsigned)heap_caps_get_largest_free_block(in), (unsigned)heap_caps_get_free_size(ext),
             (unsigned)heap_caps_get_minimum_free_size(ext), (unsigned)heap_caps_get_largest_free_block(ext));
    ESP_LOGI(TAG, "stack left: main %u refresh %u layout %u audio %u; pictures %u, failed %u; slowest read %u us; sound gaps %u",
             (unsigned)uxTaskGetStackHighWaterMark(d.task), (unsigned)uxTaskGetStackHighWaterMark(d.refresh.task),
             (unsigned)uxTaskGetStackHighWaterMark(d.layout.task), (unsigned)uxTaskGetStackHighWaterMark(d.sound.task),
             (unsigned)atomic_load(&d.eink.shown), (unsigned)atomic_load(&d.eink.failed), (unsigned)d.books.slowest_us,
             d.speaker ? (unsigned)atomic_load(&d.speaker->gaps) : 0u);
#if HOST_NETWORK
    ESP_LOGI(TAG, "stack left: weread %u", (unsigned)uxTaskGetStackHighWaterMark(d.fetch.task));
#endif
}
