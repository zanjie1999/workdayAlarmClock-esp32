// main.cpp -- 启动与主循环
//
// S3（AlphaPi One）顺序：屏 -> LVGL -> 界面 -> N32 -> PCM -> 配置 -> 网络(可能要配网) -> HTTP -> 播放器
// 这里只是把各模块接起来，具体实现在各自目录里。
//
// WAC_HEADLESS=1（env:alphapi-c3）编译 AlphaPi 微控制器（ESP32-C3）分支：
// 无屏无 LVGL，5x5 LED 点阵当"屏幕"，80/8080 web 与播放器/闹钟原样保留。
//
// WAC_HEADLESS_S3=1（env:alphapi-s3-headless）编译无屏 ESP32-S3 分支：
// 硬件与 One 相同（N32 24000Hz/0~6 档音量/PSRAM），只去掉屏幕/LVGL/背光，
// 按键走 N32 的 L/R/A/B，语义对齐 C3 headless。
#include <Arduino.h>
#include <esp_heap_caps.h>

#include "app/app_cmd.h"
#include "app/app_config.h"
#include "app/app_net.h"
#include "app/player.h"
#include "board_config.h"
#include "net/web_server.h"

#if WAC_HEADLESS
// ==================== AlphaPi 微控制器 (C3, headless) ====================

#include <WiFi.h>

#include "app/alarm.h"
#include "app_bus.h"
#include "headless/keys_c3.h"
#include "headless/led_matrix.h"

void setup()
{
    Serial.begin(115200);  // -> WacLog 环形缓冲，80 端口 GET /log 查看
    delay(50);
    Serial.printf("\n[ boot ] headless build %s %s\n", __DATE__, __TIME__);
    Serial.printf("[ boot ] AlphaPi 微控制器 C3, psram=%u KB, flash=%u MB\n",
                  (unsigned)(ESP.getPsramSize() / 1024),
                  (unsigned)(ESP.getFlashChipSize() >> 20));

    // 电池/电量监测：GPIO0~5 扫描结论（2026-11-21 夜）——没有分压脚、没有电量计
    //（I2C 总线仅 0x18 加速度计），battery_percent 维持 -1（web 显示无电量数据）。
    // 若后续硬件资料给出分压脚，用 -DBATTERY_ADC_PIN=n 接入即可。

    // 2) 配置存储：LittleFS 挂载，player_begin 读音量缓存依赖它
    cfg_begin();

    // 3) 点阵显示 + 按键。app_bus 必须在 player_begin 之前接好，
    //    不然启动早期的 PLAY/VOL 事件没人消费
    app_bus_init(led_matrix_on_event);
    led_matrix_begin();
    keys_c3_begin();

    // 4) 网络（没凭据会进 AP 配网，配好自动重启）
    net_begin();
    time_begin();

    // 5) 等 WiFi + NTP，然后**立刻**做节假日查询——TLS 会话 ~35KB 是堆杀手，
    //    必须赶在 netbuf/解码器等大块常驻内存分配之前用掉（工作日 API 必须
    //    可用，用户定稿的启动顺序）。超时则跳过（周末规则兜底）。
    {
        uint32_t t0 = millis();
        while (millis() - t0 < 25000) {
            net_loop();
            if (WiFi.status() == WL_CONNECTED && time_valid()) break;
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        alarm_begin();
        alarm_workday_refresh();  // 强制节假日查询（此刻堆最干净）
        alarm_tick();             // 顺带天气首拉
    }

    // 6) 大块常驻内存（节假日查询之后才分配）+ web + 播放器
    netbuf_boot();
    web_server_start(8080);
    player_begin();   // 内部会 n32_init + pcm_out_begin + 解码器预分配
    app_cmd_init();   // 内部会起闹钟
    Serial.printf("[mem ] free=%u maxblk=%u\n", (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    Serial.println("[ boot ] ready");
}

void loop()
{
    // 无屏无 LVGL：net_loop/alarm_tick 由 alarm 任务每秒调，这里空转即可
    vTaskDelay(pdMS_TO_TICKS(1000));
}

#elif WAC_HEADLESS_S3
// ==================== 无屏 ESP32-S3（One 硬件 - 屏幕）====================
//
// 音频/web/播放器与 One 完全一致（N32 460800、24000Hz、0~6 档音量、PSRAM，
// 走的就是 One 的那些 #if !WAC_HEADLESS 分支），只是没有屏/LVGL/背光：
// 不调 display_* / ui_app_init / backlight，loopTask 空转。
// 按键走 N32 寄存器 0x00 的 L/R/A/B（keys_s3_begin），事件总线没人消费
// （app_bus_init 不调，weak 默认空回调），player/web 的 POS/VOL 事件自然丢弃。
#include <WiFi.h>

#include "app/alarm.h"
#include "headless/keys_n32.h"

void setup()
{
    Serial.begin(115200);
    delay(300);
    Serial.printf("\n[ boot ] build %s %s\n", __DATE__, __TIME__);
    Serial.printf("[ boot ] AlphaPi 无屏 S3, psram=%u KB, flash=%u MB\n",
                  (unsigned)(ESP.getPsramSize() / 1024),
                  (unsigned)(ESP.getFlashChipSize() >> 20));

    // 1) 配置存储：LittleFS 挂载，player_begin 读音量缓存依赖它
    cfg_begin();

    // 2) 按键（N32 上的 L/R/A/B）。n32 本体由 player_begin 里的 n32_init 兜底，
    //    按键任务在 N32 未初始化时轮询拿不到数据，只是空转。
    keys_s3_begin();

    // 3) 网络（没凭据会进 AP 配网，配好自动重启）
    net_begin();
    time_begin();

    // 4) 等 WiFi + NTP，然后立刻做节假日查询（TLS 会话 ~35KB 是堆大户，
    //    赶在大块常驻内存分配之前用掉）。超时则跳过（周末规则兜底）。
    {
        uint32_t t0 = millis();
        while (millis() - t0 < 25000) {
            net_loop();
            if (WiFi.status() == WL_CONNECTED && time_valid()) break;
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        alarm_begin();
        alarm_workday_refresh();  // 强制节假日查询（此刻堆最干净）
        alarm_tick();             // 顺带天气首拉
    }

    // 5) web + 播放器
    web_server_start(8080);
    player_begin();   // 内部会 n32_init + pcm_out_begin
    app_cmd_init();   // 内部会起闹钟
    Serial.printf("[mem ] free=%u maxblk=%u\n", (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    Serial.println("[ boot ] ready");
}

void loop()
{
    // 无屏无 LVGL：net_loop/alarm_tick 由 alarm 任务每秒调，这里空转即可
    vTaskDelay(pdMS_TO_TICKS(1000));
}

#else
// ==================== AlphaPi One (S3) ====================

#include <lvgl.h>

#include "app/alarm.h"
#include "display_st7789.h"
#include "n32_link.h"
#include "pcm_out.h"
#include "ui_port/ui_app.h"

static lv_display_t *s_disp = NULL;

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    display_push_area((uint16_t)area->x1, (uint16_t)area->y1,
                      (uint16_t)area->x2, (uint16_t)area->y2, px_map);
    lv_display_flush_ready(disp);
}

static void lvgl_init(void)
{
    lv_init();
    lv_tick_set_cb([]() -> uint32_t { return (uint32_t)millis(); });

    s_disp = lv_display_create(LCD_H_RES, LCD_V_RES);
    if (!s_disp) {
        Serial.println("[lcd] lv_display_create 失败");
        return;
    }

    // 双缓冲：一屏 160*128*2 = 40KB。先要 PSRAM，拿不到就退内部 RAM。
    // 注意：ps_malloc 返回 NULL 时直接把空指针交给 LVGL 会当场崩溃（LoadProhibited），
    // 表现出来就是开机重启 + 屏全黑，所以这里必须逐级兜底。
    size_t px = (size_t)LCD_H_RES * 40;
    uint8_t *b1 = (uint8_t *)ps_malloc(px * 2);
    uint8_t *b2 = (uint8_t *)ps_malloc(px * 2);
    Serial.printf("[lcd] lvgl buf ps_malloc: b1=%s b2=%s (%u B each)\n",
                  b1 ? "ok" : "NULL", b2 ? "ok" : "NULL", (unsigned)(px * 2));

    if (!b1 || !b2) {
        if (b1) { free(b1); b1 = nullptr; }
        if (b2) { free(b2); b2 = nullptr; }
        px = (size_t)LCD_H_RES * 16;        // 160x16 = 2560B/块，内部 RAM 也放得下
        b1 = (uint8_t *)malloc(px * 2);
        b2 = (uint8_t *)malloc(px * 2);
        Serial.printf("[lcd] lvgl buf -> 内部 RAM %u B (b1=%p b2=%p)\n",
                      (unsigned)(px * 2), (void *)b1, (void *)b2);
    }
    if (!b1) {
        // 最后兜底：静态缓冲，单缓冲也能刷，只是会撕裂
        static uint8_t s_buf[LCD_H_RES * 8 * 2];
        b1 = s_buf;
        b2 = nullptr;
        px = (size_t)LCD_H_RES * 8;
        Serial.println("[lcd] lvgl buf -> 静态兜底 160x8");
    }

    lv_display_set_buffers(s_disp, b1, b2, px * 2, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, flush_cb);
    Serial.printf("[lcd] lvgl %dx%d, partial buf %u 行\n",
                  LCD_H_RES, LCD_V_RES, (unsigned)(px / LCD_H_RES));
}

void setup()
{
    Serial.begin(115200);
    delay(300);
    Serial.printf("\n[ boot ] build %s %s\n", __DATE__, __TIME__);
    Serial.printf("[ boot ] AlphaPi One, psram=%u KB, flash=%u MB\n",
                  (unsigned)(ESP.getPsramSize() / 1024), (unsigned)(ESP.getFlashChipSize() >> 20));

    // 1) 背光通路：只动 BL 一脚，不依赖 PSRAM / LVGL / SPI。
    //    这一步闪不起来，后面怎么改代码都白搭 —— 先查硬件/引脚/极性。
#if LCD_SELFTEST
    display_backlight_probe();
    // probe 结束时背光是灭的；先点亮，否则下面的 RGB 自检根本看不见
    display_set_backlight(100);
#endif

    // 2) 面板：SPI + 复位 + 初始化序列
    display_init();

    // 3) 面板自检：整屏红/绿/蓝，不经过 LVGL
#if LCD_SELFTEST
    display_selftest();
#endif

    display_set_backlight(80);
    Serial.println("[ boot ] panel ok");

    // 4) 配置存储：LittleFS 挂载必须放在界面之前 ——
    //    ui_app_init 会读 /littlefs/wac_ui.conf 恢复上次设置，
    //    以前挂在它后面，开机读文件必然失败回默认，看起来就是"设置没保存"。
    cfg_begin();

    // 5) LVGL + 界面
    lvgl_init();
    ui_app_init();
    Serial.println("[ boot ] ui ok");

    if (!n32_init()) Serial.println("[ boot ] N32 无响应（音频/按键会不可用）");
    if (!pcm_out_begin()) Serial.println("[ boot ] pcm_out 启动失败");

    net_begin();  // 没有凭据会进 AP 配网，配好自动重启
    time_begin();

    web_server_start(8080);
    player_begin();
    app_cmd_init();  // 内部会起闹钟
    Serial.println("[ boot ] ready");
}

void loop()
{
    // 只喂 LVGL：net_loop/alarm_tick 由 alarm_task 每秒调（alarm_begin 里启动）。
    // 以前在这里调会把天气/工作日的阻塞 HTTP 拉到 LVGL 任务里，界面冻好几秒。
    lv_timer_handler();
    delay(5);
}

#endif  // WAC_HEADLESS / WAC_HEADLESS_S3 / One
