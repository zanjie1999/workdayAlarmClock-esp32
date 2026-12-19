// app_cmd.cpp -- 逐条实现 Go 版 shellInput() 的命令
//
// 协议：UI 通过 app_bus_cmd() 发一行字符串，后端通过 app_bus_event() 回一行事件。
// 未知命令只打日志，不返回错误（和 Go 一样"忽略"）。
#include "app_cmd.h"

#include <LittleFS.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <time.h>
#include <vector>

#include "alarm.h"
#include "app_bus.h"
#include "app_common.h"
#include "app_config.h"
#include "app_music.h"
#include "app_net.h"
#include "player.h"

// 只用到这两个接口，不为了它们把整条 UI 依赖拉进来（签名见 ui_port/hal/battery.h、ui/ui_bright.h）
extern "C" int battery_percent(void);
#if !WAC_HEADLESS && !WAC_HEADLESS_S3
extern "C" int ui_bright_get(void);
#endif

// ---------------------------------------------------------------- 输出

static void echo(const String &msg) { app_bus_event(("ECHO " + msg).c_str()); }

// Go 的 truncateUTF8Bytes：按 UTF-8 字符边界截到 max 字节以内（管道单行有长度上限）
static String truncate_utf8(const String &s, size_t max)
{
    if (s.length() <= max) return s;
    while (max > 0 && ((uint8_t)s[max] & 0xC0) == 0x80) max--;
    return s.substring(0, (unsigned)max);
}

// 处理外壳的 "qlist <rev> <start>"：回复 QLIST / QITEM / QEND（Go 的 QueuePipeReplyList）。
// 同一时刻只服务一个外壳，回复用互斥串行化，避免连续请求的行交错。
static SemaphoreHandle_t s_qlist_mu = nullptr;

static void qlist_reply(const String &line)
{
    if (!s_qlist_mu) s_qlist_mu = xSemaphoreCreateMutex();
    if (s_qlist_mu) xSemaphoreTake(s_qlist_mu, portMAX_DELAY);

    std::vector<String> f;
    appstr::split_ws(line, &f);
    const int rev = f.size() > 1 ? f[1].toInt() : 0;
    int start = f.size() > 2 ? f[2].toInt() : -1;
    // 版本变了：重发最新第一页，客户端看到 rev 变了会清表重填
    if (rev != 0 && rev != player_queue_rev()) start = -1;

    // 私人FM预读：剩余不足 2 首就提前取下一批
    player_queue_fm_prefetch();

    const PlayerQueueSnap snap = player_queue_page_from(start);

    char head[64];
    snprintf(head, sizeof head, "QLIST %d %d %d", snap.rev, snap.first, snap.total);
    app_bus_event(head);
    for (size_t i = 0; i < snap.items.size(); i++) {
        String it = "QITEM ";
        it += snap.items[i].index;
        it += ' ';
        it += truncate_utf8(snap.items[i].name, 420);
        app_bus_event(it.c_str());
    }
    snprintf(head, sizeof head, "QEND %d", snap.rev);
    app_bus_event(head);

    if (s_qlist_mu) xSemaphoreGive(s_qlist_mu);
}

// Go 的 alarm.Args：第一个字段是时间，第二个是类型，不传类型按一次性
static String arg_at(const std::vector<String> &v, size_t i)
{
    return i < v.size() ? v[i] : String();
}

// ---------------------------------------------------------------- 命令

static void cmd_alarmadd(const String &arg)
{
    std::vector<String> f;
    appstr::split_ws(arg, &f);
    String hhmm = arg_at(f, 0);
    String types = f.size() >= 2 ? f[1] : String("3");

    String msg;
    alarm_add(hhmm, types, &msg);
    echo(msg);
}

static void cmd_alarmdel(const String &arg)
{
    std::vector<String> f;
    appstr::split_ws(arg, &f);
    String hhmm = arg_at(f, 0);
    String types = f.size() >= 2 ? f[1] : String("3");

    String msg;
    alarm_del_types(hhmm, types, &msg);
    echo(msg);
}

static void cmd_nowplay()
{
    if (player_is_stop()) {
        echo("当前没有播放");
        return;
    }
    String name = player_now_playing();
    if (name.isEmpty()) name = "正在播放";
    echo("正在播放: " + name);
}

// 设备状态（对应 Go command.Status()）。esp32 上没有的直接给 -1 / 合理值：
//   screen       背光是否亮（UI 板上有 g_set.brightness；无 UI 构建没有，按 on）
//   brightness   UI 的亮度百分比，无 UI 为 -1
//   cpuCores     ESP32-S3 双核
//   cpuLoadPercent 本平台不统计，-1
//   cpuMaxFreqMHz  当前 CPU 频率
String app_sysinfo_json()
{
    const int battery = battery_percent();

    int brightness = -1;
    const char *screen = "on";
#if !WAC_HEADLESS && !WAC_HEADLESS_S3
    brightness = ui_bright_get();
    if (brightness <= 0) screen = "off";
#endif

    String ip = net_ip();
    const uint64_t total_bytes = LittleFS.totalBytes();
    const uint64_t used_bytes = LittleFS.usedBytes();
    const long storage_free_mb =
        total_bytes ? (long)((total_bytes - used_bytes) / (1024 * 1024)) : -1;
    const long mem_free_mb = (long)(ESP.getFreeHeap() / 1024);
    const long cpu_mhz = (long)(getCpuFrequencyMhz());

    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    static const char *WD[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    char when[40];
    snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d %s", lt.tm_year + 1900, lt.tm_mon + 1,
             lt.tm_mday, lt.tm_hour, lt.tm_min, WD[lt.tm_wday]);

    const bool playing = !player_is_stop() && !player_is_paused();

    String js;
    js.reserve(384);
    js += "{\"battery\":";
    js += battery;
    js += ",\"charging\":false";  // 本板没有充电状态读取
    js += ",\"screen\":\"";
    js += screen;
    js += "\",\"brightness\":";
    js += brightness;
    js += ",\"ip\":\"";
    js += ip;
    js += "\",\"storageFreeMB\":";
    js += storage_free_mb;
    js += ",\"memFreeMB\":";
    js += mem_free_mb;
    js += ",\"cpuCores\":2";
    js += ",\"cpuLoadPercent\":-1";
    js += ",\"cpuMaxFreqMHz\":";
    js += cpu_mhz;
    js += ",\"time\":\"";
    js += when;
    js += "\",\"playing\":";
    js += playing ? "true" : "false";
    js += ",\"version\":\"esp32-";
    js += __DATE__;
    js += " ";
    js += __TIME__;
    js += "\",\"volume\":";
    js += player_vol();
    js += "}";
    return js;
}

// 连按 next 的防抖（Go shellInput 里的 200ms 窗口）：按一下记一次，停手超过窗口期
// 才一次跳到位（player_next_n）。不能在 app_cmd_feed 里等——它跑在 UI 任务里。
static SemaphoreHandle_t s_next_mu = nullptr;
static volatile int s_next_count = 0;
static esp_timer_handle_t s_next_timer = nullptr;

static void next_flush(void *arg)
{
    (void)arg;
    if (!s_next_mu) return;
    xSemaphoreTake(s_next_mu, portMAX_DELAY);
    const int n = s_next_count;
    s_next_count = 0;
    xSemaphoreGive(s_next_mu);
    if (n > 0) player_next_n(n);
}

static void note_next()
{
    if (!s_next_mu) {
        s_next_mu = xSemaphoreCreateMutex();
        const esp_timer_create_args_t a = {.callback = next_flush, .name = "next"};
        esp_timer_create(&a, &s_next_timer);
    }
    if (!s_next_mu || !s_next_timer) {
        player_next();
        return;
    }
    xSemaphoreTake(s_next_mu, portMAX_DELAY);
    s_next_count++;
    xSemaphoreGive(s_next_mu);
    // 还在连按，窗口往后延
    esp_timer_stop(s_next_timer);
    esp_timer_start_once(s_next_timer, 200000);
}

void app_cmd_feed(const char *raw)
{
    if (!raw) return;
    app_cmd_init();  // 幂等；main 忘了调也不会空转

    String cmd = appstr::trim(String(raw));
    if (cmd.isEmpty()) return;

    // ---- 精确命令（对应 switch cmd）
    if (cmd == "pause0") { player_set_paused_flag(false); return; }
    if (cmd == "pause1") { player_set_paused_flag(true); return; }
    if (cmd == "stop") { player_stop(); return; }
    if (cmd == "pause") { player_pause(); return; }
    if (cmd == "resume") { player_resume(); return; }
    if (cmd == "volp") { player_vol_up(); return; }
    if (cmd == "volm") { player_vol_down(); return; }
    if (cmd == "next") { note_next(); return; }
    if (cmd == "prev") { player_prev(); return; }
    if (cmd == "1key") { player_onkey(); return; }
    if (cmd == "wake") { alarm_tick(); return; }
    if (cmd == "testalarm") { player_play_alarm(); return; }
    if (cmd == "ip") {
        String ip = net_ip();
        ALOG("cmd", "ip %s", ip.c_str());
        echo(ip);
        return;
    }
    if (cmd == "play") {
        // 没参数时一键：停止 -> 一键播放，暂停 -> 继续，播放 -> 暂停
        if (player_is_stop())
            player_onkey();
        else if (player_is_paused())
            player_resume();
        else
            player_pause();
        return;
    }
    if (cmd == "alarmlist") {
        app_bus_event(alarm_list_json().c_str());
        return;
    }
    if (cmd == "nowplay") { cmd_nowplay(); return; }
    if (cmd == "like") {
        // 收藏当前这首：没有正在播的歌（或放的是本地文件/链接）就没法收藏
        const String id = player_now_id();
        if (!id.length()) {
            echo("当前没有正在播放的歌曲");
            return;
        }
        String err;
        if (!music_like(id, player_now_playing(), &err)) {
            echo("收藏失败: " + err);
            return;
        }
        const String name = player_now_playing();
        echo(name.length() ? ("已收藏 " + name) : String("已收藏"));
        return;
    }
    if (cmd == "sysinfo") {
        echo(app_sysinfo_json());
        return;
    }
    if (cmd.startsWith("qlist ")) {
        // 外壳拉一页待播放列表。缺的歌名可能要等网络，不能堵 UI 任务：另起任务回复
        char *arg = strdup(cmd.c_str());
        xTaskCreatePinnedToCore(
            [](void *p) {
                char *a = (char *)p;
                String line(a);
                free(a);
                qlist_reply(line);
                vTaskDelete(nullptr);
            },
            "qlist", 8192, arg, 3, nullptr, 0);
        return;
    }
    if (cmd.startsWith("qjump ")) {
        std::vector<String> f;
        appstr::split_ws(cmd, &f);
        const int rev = f.size() > 1 ? f[1].toInt() : 0;
        const int index = f.size() > 2 ? f[2].toInt() : -1;
        const bool ok = index >= 0 && player_queue_jump(rev, index);
        char b[96];
        snprintf(b, sizeof b, "QJUMP %s %d %d %d", ok ? "OK" : "FAIL", player_queue_rev(),
                 player_queue_first(), player_queue_total());
        app_bus_event(b);
        return;
    }
    if (cmd == "weather") {
        // 天气本期不实现，接口位置留着
        ALOG("cmd", "天气播报未实现");
        return;
    }

    // ---- 带参数的命令（对应 default 分支的 HasPrefix 顺序）
    if (cmd.startsWith("search ")) {
        echo(player_play_search(appstr::trim(cmd.substring(7))));
        return;
    }
    if (cmd.startsWith("play ")) {
        // 直接播 URL：清掉私人FM续播状态；直链不是从待播放队列弹出来的，不当当前项
        player_clear_fm();
        player_queue_clear_current();
        player_play_url(appstr::trim(cmd.substring(5)));
        return;
    }
    if (cmd.startsWith("vol ")) {
        int v = appstr::trim(cmd.substring(4)).toInt();
        player_set_vol(v);
        return;
    }
    if (cmd.startsWith("echo ")) {
        app_bus_event(cmd.substring(5).c_str());
        return;
    }
    if (cmd.startsWith("playlist ")) {
        player_play_playlist(appstr::trim(cmd.substring(9)), false);
        return;
    }
    if (cmd.startsWith("playmusic ")) {
        player_play_music(appstr::trim(cmd.substring(10)));
        return;
    }
    if (cmd.startsWith("alarmadd ")) {
        cmd_alarmadd(appstr::trim(cmd.substring(9)));
        return;
    }
    if (cmd.startsWith("alarmdel ")) {
        cmd_alarmdel(appstr::trim(cmd.substring(9)));
        return;
    }
    if (cmd.startsWith("stop ")) {
        float min = appstr::trim(cmd.substring(5)).toFloat();
        if (min > 0)
            ALOG("cmd", "将在 %.1f 分钟后停止播放", min);
        else
            ALOG("cmd", "已取消定时停止");
        player_stop_in(min);
        return;
    }

    ALOG("cmd", "unknown: %s", cmd.c_str());
}

// ---------------------------------------------------------------- 初始化

void app_cmd_init()
{
    static bool inited = false;
    if (inited) return;
    inited = true;

    if (!g_cfg_mu) cfg_begin();  // 没被系统任务初始化时自己兜底（幂等）

    player_begin();
    alarm_begin();
    ALOG("cmd", "命令处理就绪");
}

// ---------------------------------------------------------------- app_bus 兜底
//
// 正式实现由系统/界面任务提供（app_bus.h 的三个函数）。这里给弱定义，
// 保证单独编译本目录时也能链接通过、单任务下也能跑；有强符号时链接器会用强的。
static app_bus_event_cb_t s_ev_cb = nullptr;

extern "C" __attribute__((weak)) void app_bus_init(app_bus_event_cb_t on_event)
{
    s_ev_cb = on_event;
}

extern "C" __attribute__((weak)) void app_bus_cmd(const char *line)
{
    app_cmd_feed(line);
}

extern "C" __attribute__((weak)) void app_bus_event(const char *line)
{
    if (s_ev_cb) s_ev_cb(line);
}
