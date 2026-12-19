// web_weather.cpp -- 天气接口：/getWeather /downWeather /getWeatherCityCode
//
// 数据源对齐 Go 版 weather.go：http://d1.weather.com.cn/weather_index/<code>.html
// （要浏览器 UA + Referer，所以像 getWeatherCityCode 一样走 WiFiClient 裸 HTTP，
//   app_net 写死的请求头会 403）。拉取失败时退回 itboy 接口（同样 9 位城市码）。
//
// 状态存储（对齐 Go conf.Config，全在 workdayAlarmClock.json）：
//   weatherCityCode  城市代码        today      今天日期描述（Go sk.date）
//   todayFc/todayFd  今天高/低温     lastday*   昨天高/低温（换天才固化）
//   weatherUpdate    每天更新时间    weather.mp3  TTS 音频（配了缓存目录才有）
// RAM 里只留 s_body/s_msg/s_hour 这类"本小时节流"用的临时缓存，重启即失。
//
// 每次成功拉取都通过 app_bus_event 给 LVGL 发：
//   WEATHER <实况天气><实况温度>℃   → 时钟页顶部状态行
//   WEATHERAL <预警摘要|空>         → 时钟页底部常驻文字（空 = 清除）
#include "web_weather.h"

#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../app_bus.h"
#include "../app/app_common.h"
#include "../app/app_config.h"
#include "../app/app_net.h"

namespace {

// ---------------------------------------------------------------- 常量

// itboy 的城市代码和 Go 版一致（中国天气网的 9 位码，如 101280102）
const char *kApiPrefix = "http://t.weather.itboy.net/api/weather/city/";
const char *kSearchHost = "toy1.weather.com.cn";
const char *kSearchRef = "http://www.weather.com.cn/";  // 不带 Referer 搜索接口只回 "()"
// Go player.DownWeather 同款 TTS 地址，统一走 https
const char *kTtsUrl =
    "https://dds.dui.ai/runtime/v1/synthesize?voiceId=cyangfp&speed=1&volume=100&audioType=mp3&text=";
const char *kJsonType = "application/json; charset=utf-8";

// ---------------------------------------------------------------- 缓存

// RAM 临时缓存：仅供"本小时已拉过"节流和播报取词，权威状态在 g_cfg（json）
//   g_cfg.today/lastday     日期描述（Go 的 sk.date，换天判定）
//   g_cfg.todayFc/Fd        今天高/低温
//   g_cfg.lastdayFc/Fd      昨天高/低温（换天才固化，对齐 Go）
String s_msg;       // 最近一次成功拉取的播报文案（闹钟结束在线播报用）
String s_date;      // 最近拉取日期 yyyymmdd（换天/节流判定用）
uint32_t s_ts = 0;
int s_hour = -1;    // 本小时内已拉过就不再拉（RAM，重启归零）

// 天气状态字段变化后统一落盘
void cfg_flush_weather()
{
    cfg_touch();
    cfg_save();
}

void set_code(const String &code)
{
    bool changed = false;
    {
        CfgLock lk;
        if (g_cfg.weatherCityCode != code) {
            g_cfg.weatherCityCode = code;
            changed = true;
        }
    }
    if (!changed) return;
    s_msg = "";   // 换城市，旧城市的天气不能再用
    s_date = "";
    s_ts = 0;
    s_hour = -1;
    cfg_flush_weather();
}

// ---------------------------------------------------------------- 小工具

bool is_city_code(const String &s)
{
    if (s.length() != 9) return false;
    for (size_t i = 0; i < s.length(); i++)
        if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

// 取 "key":{...} 这个对象（浅层，第一个 '}' 就是结尾）
String obj_of(const char *js, const char *key)
{
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\":{", key);
    const char *p = strstr(js, pat);
    if (!p) return String();
    p += strlen(pat) - 1;  // 落在 '{' 上
    const char *e = strchr(p, '}');
    if (!e) return String();
    return String(p, (unsigned)(e - p + 1));
}

// 从 "forecast":[{...},{...}] 里挑 ymd == today 的那个，找不到就用第一个
String forecast_of(const char *js, const String &today_ymd)
{
    const char *p = strstr(js, "\"forecast\":[");
    if (!p) return String();
    p = strchr(p, '{');
    if (!p) return String();

    String first;
    for (int i = 0; p && *p == '{' && i < 20; i++) {
        const char *e = strchr(p, '}');
        if (!e) break;
        String item(p, (unsigned)(e - p + 1));
        if (!first.length()) first = item;
        String ymd;
        if (json_get_str(item.c_str(), "ymd", &ymd) && ymd == today_ymd) return item;
        p = e + 1;
        while (*p == ',' || *p == ' ') p++;
    }
    return first;  // 设备时间没同步时退回第一个（itboy 有时会给到昨天）
}

// "高温 25℃" -> 25；找不到数字回 0
int first_int(const String &s)
{
    for (size_t i = 0; i < s.length(); i++)
        if (s[i] >= '0' && s[i] <= '9') return s.substring(i).toInt();
    return 0;
}

// ymd("2026-11-19") + week("星期四") -> "11月19日(星期四)"，和 Go 版 sk["date"] 同款
String cn_date(const String &ymd, const String &week)
{
    if (ymd.length() < 10) return week;
    return String(ymd.substring(5, 7).toInt()) + "月" + String(ymd.substring(8, 10).toInt()) + "日(" +
           week + ")";
}

// ---------------------------------------------------------------- 拉取 + 解析

// 一次成功拉取的归一化结果（两种数据源都填成同一形状）
struct WxData {
    String cityname;    // 城市名（中文）
    String temp;        // 实况温度（"19.7"）
    String weather;     // 今天天气描述（"多云转小雨"）
    String now_weather; // 实况天气描述（d1 的 sk.weather；itboy 用今天 type 顶替）
    String date;        // "11月19日(星期四)"
    String week;        // "星期四"
    String ymd;         // "20261119"
    int fc = 0, fd = 0; // 今天高/低温
    int lfc = 0, lfd = 0;        // 昨天/上次高低温（有才填）
    bool has_lastday = false;
    String humidity, quality;
    String alarm;       // 预警原文（itboy 没有，空串）
};

// 中国天气网图标码 -> 文字（对齐 Go weather.go 的 weatherMap）
const char *weather_text(const String &fa)
{
    static const struct { const char *code, *text; } M[] = {
        {"00","晴"},{"01","多云"},{"02","阴"},{"03","阵雨"},{"04","雷阵雨"},
        {"05","雷阵雨伴有冰雹"},{"06","雨夹雪"},{"07","小雨"},{"08","中雨"},
        {"09","大雨"},{"10","暴雨"},{"11","大暴雨"},{"12","特大暴雨"},
        {"13","阵雪"},{"14","小雪"},{"15","中雪"},{"16","大雪"},{"17","暴雪"},
        {"18","雾"},{"19","冻雨"},{"20","沙尘暴"},{"21","小到中雨"},
        {"22","中到大雨"},{"23","大到暴雨"},{"24","暴雨到大暴雨"},
        {"25","大暴雨到特大暴雨"},{"26","小到中雪"},{"27","中到大雪"},
        {"28","大到暴雪"},{"29","浮尘"},{"30","扬沙"},{"31","强沙尘暴"},{"32","霾"},
    };
    for (size_t i = 0; i < sizeof M / sizeof M[0]; i++)
        if (fa == M[i].code) return M[i].text;
    return "";
}

// 分隔标点（Go 的 cutset "，,。；;、 \t\r\n"）。s[i] 是一个 UTF-8 字符的起点时判断它
static bool is_alarm_sep_at(const String &s, int i)
{
    if (i < 0 || i >= (int)s.length()) return false;
    const char c = s[i];
    if (c == ',' || c == ';' || c == ' ' || c == '\t' || c == '\r' || c == '\n') return true;
    if (i + 2 >= (int)s.length()) return false;
    // 全角标点都是 3 字节：，(EF BC 8C) 。(E3 80 82) ；(EF BC 9B) 、(E3 80 81)
    if ((uint8_t)c == 0xEF && (uint8_t)s[i + 1] == 0xBC &&
        ((uint8_t)s[i + 2] == 0x8C || (uint8_t)s[i + 2] == 0x9B))
        return true;
    if ((uint8_t)c == 0xE3 && (uint8_t)s[i + 1] == 0x80 &&
        ((uint8_t)s[i + 2] == 0x82 || (uint8_t)s[i + 2] == 0x81))
        return true;
    return false;
}

// 从位置 from 往前找最近的一个分隔标点，返回它的起始字节；找不到返回 -1
static int alarm_last_sep(const String &s, int from)
{
    for (int i = from; i >= 0; i--) {
        if (is_alarm_sep_at(s, i)) return i;
    }
    return -1;
}

// 两头去掉分隔标点和空白（Go 的 strings.Trim(s, cutset)）
static String trim_alarm_seps(const String &in)
{
    int b = 0, e = (int)in.length();
    while (b < e && is_alarm_sep_at(in, b)) b += (((uint8_t)in[b] & 0x80) == 0) ? 1 : 3;
    while (e > b) {
        // 往前找最后一个字符的起点
        int st = e - 1;
        while (st > b && ((uint8_t)in[st] & 0xC0) == 0x80) st--;
        if (!is_alarm_sep_at(in, st)) break;
        e = st;
    }
    return in.substring(b, e);
}

// 预警原文 -> 底部常驻短文案（逐句对齐 Go weather.go shortAlarm）
// 输入形如 "【番禺区雷雨大风黄色预警信号】受雷雨云团影响，预计未来2-3小时我区有雷雨，
//           并伴有6到8级阵风，番禺区气象台于1月30日23时15分发布雷雨大风黄色预警信号，请注意防御。"
//      或 "【番禺区寒冷黄色预警信号】预计，19日受较强冷空气影响，我区日平均气温将下降至12℃以下，
//           番禺区气象台于12月18日17时01分发布寒冷黄色预警信号，请注意防寒保暖。"
String short_alarm(const String &s)
{
    if (!s.length()) return "";
    const int a = s.indexOf("【"), b = s.indexOf("】");
    if (a < 0 || b < a + 3) return s;
    const String title = s.substring(a, b + 3);  // "【...】"（括号各 3 字节）

    // 标题之后的内容，兼容有没有"预计"、正文里带不带日期等写法
    const String rest = s.substring(b + 3);

    // 发布时间：定位到"气象台（于）"，再往后找"日"，避免误取正文开头的"19日受……"
    // 结束位置统一取"分"，兼容"分发布 / 分将……升级为 / 分继续发布"等格式
    String timePart;
    int stationIdx = rest.indexOf("气象台于");
    if (stationIdx < 0) stationIdx = rest.indexOf("气象台");
    if (stationIdx >= 0) {
        const String afterStation = rest.substring(stationIdx);
        const int d = afterStation.indexOf("日");
        if (d >= 0) {
            const String afterDay = afterStation.substring(d + 3);
            const int m = afterDay.indexOf("分");
            if (m >= 0) {
                timePart = afterDay.substring(0, m);
                timePart.replace("时", ":");
            }
        }
    }

    // 描述：标题之后到发布单位之前；有"预计"时从"预计"开始，去掉前面的铺垫
    int descEnd = (int)rest.length();
    if (stationIdx >= 0) {
        // "气象台"前面还有区域名，再往前才是分隔标点
        descEnd = stationIdx;
        const int sp = alarm_last_sep(rest, stationIdx - 1);
        if (sp >= 0) descEnd = sp;
    }

    String desc = trim_alarm_seps(rest.substring(0, descEnd));
    const int p = desc.indexOf("预计");
    if (p > 0) desc = desc.substring(p);

    return timePart + title + desc;
}

// d1.weather.com.cn（对齐 Go GetWeatherApi）：裸 HTTP，必须带 UA + Referer。
// 页面是 JS 变量串（UTF-8），切片锚点和 Go 相同：
//   dataSK = {...};var dataZS   实况（cityname/temp/weather/date）
//   "f":[{...},{"fa"            5 天预报的第 0 个（今天 fa/fb 图标、fc/fd 高低温）
//   "w9":"..." ,"w10"           预警文字（有预警才出现）
bool fetch_d1(const String &code, WxData *d)
{
    if (!net_connected()) return false;

    WiFiClient c;
    c.setTimeout(8);
    if (!c.connect("d1.weather.com.cn", 80, 8000)) {
        ALOG("weather", "d1 %s -> connect fail", code.c_str());
        return false;
    }
    String req = String("GET /weather_index/") + code +
                 ".html HTTP/1.0\r\nHost: d1.weather.com.cn\r\n"
                 "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                 "(KHTML, like Gecko) Chrome/120.0 Safari/537.36\r\nReferer: "
                 "http://www.weather.com.cn/html/weather/" + code + ".html\r\n"
                 "Accept: */*\r\nConnection: close\r\n\r\n";
    c.print(req.c_str());

    String raw;
    raw.reserve(6144);
    uint32_t t0 = millis();
    while (millis() - t0 < 8000 && raw.length() < 16384) {
        while (c.available()) {
            char buf[256];
            const int n = c.read((uint8_t *)buf, sizeof buf);
            if (n <= 0) break;
            raw.concat(buf, (unsigned)n);
        }
        // dataSK 之后的生活指数（dataZS，3KB+）对我们没用，读到就收工
        if (raw.indexOf(";var dataZS") >= 0) break;
        if (!c.connected()) break;
        delay(10);
    }
    c.stop();

    const int hdr = raw.indexOf("\r\n\r\n");
    const String body = (hdr >= 0) ? raw.substring(hdr + 4) : raw;
    int a = body.indexOf("dataSK =");
    int b = body.indexOf(";var dataZS", a);
    int fa = body.indexOf("\"f\":[");
    int fb = (fa >= 0) ? body.indexOf(",{\"fa", fa) : -1;
    if (a < 0 || b <= a || fa < 0 || fb <= fa) {
        ALOG("weather", "d1 %s -> bad page %uB", code.c_str(), (unsigned)body.length());
        return false;
    }

    const String sk = body.substring(a + 8, b);          // {...}（dataSK）
    const String fc0 = body.substring(fa + 5, fb);       // {"fa":...}（今天预报）

    json_get_str(sk.c_str(), "cityname", &d->cityname);
    json_get_str(sk.c_str(), "temp", &d->temp);
    json_get_str(sk.c_str(), "weather", &d->now_weather);
    json_get_str(sk.c_str(), "date", &d->date);          // "11月19日(星期四)"
    json_get_str(sk.c_str(), "SD", &d->humidity);

    String sfa, sfb, sfc, sfd;
    json_get_str(fc0.c_str(), "fa", &sfa);
    json_get_str(fc0.c_str(), "fb", &sfb);
    json_get_str(fc0.c_str(), "fc", &sfc);
    json_get_str(fc0.c_str(), "fd", &sfd);
    d->fc = sfc.toInt();
    d->fd = sfd.toInt();

    const char *ta = weather_text(sfa), *tb = weather_text(sfb);
    if (!*ta || !*tb) {
        d->weather = d->now_weather;  // 新图标码没收录时用实况顶替
    } else {
        d->weather = (sfa == sfb) ? ta : String(ta) + "转" + tb;
    }

    // 星期从 date 的 "(星期四)" 里抠
    const int lp = d->date.indexOf("("), rp = d->date.indexOf(")");
    if (lp >= 0 && rp > lp) d->week = d->date.substring(lp + 1, rp);
    d->ymd = time_ymd(false);

    // 预警："w9":"..." ,"w10"
    const char *p = strstr(body.c_str(), "\"w9\":\"");
    if (p) {
        p += 6;
        const char *q = strstr(p, "\",\"w10\"");
        if (q) d->alarm = String(p, (unsigned)(q - p));
    }

    if (!d->cityname.length() || !d->temp.length()) {
        ALOG("weather", "d1 %s -> empty fields", code.c_str());
        return false;
    }
    ALOG("weather", "d1 %s -> ok %s %s℃", code.c_str(), d->now_weather.c_str(),
         d->temp.c_str());
    return true;
}

// itboy 兜底源（原实现保留）：规整 JSON，但没有实况/预警，
// "现在天气"用今天预报的 type 顶替
bool fetch_itboy(const String &code, WxData *d)
{
    if (!net_connected()) return false;

    String raw;
    const String url = String(kApiPrefix) + code;
    // http_get_str 内部是 5s 连接 + 5s 读，retries=0 免得没网时在 handler 里耗太久
    if (!http_get_str(url, "", &raw, 0)) {
        ALOG("weather", "itboy city=%s -> http fail", code.c_str());
        return false;
    }
    if (raw.indexOf("\"forecast\"") < 0) {
        ALOG("weather", "itboy city=%s -> bad json %uB", code.c_str(), (unsigned)raw.length());
        return false;
    }

    json_get_str(raw.c_str(), "city", &d->cityname);
    json_get_str(raw.c_str(), "wendu", &d->temp);
    json_get_str(raw.c_str(), "shidu", &d->humidity);
    json_get_str(raw.c_str(), "quality", &d->quality);

    const String today_ymd = time_ymd(true);
    const String fcobj = forecast_of(raw.c_str(), today_ymd);
    String high, low;
    json_get_str(fcobj.c_str(), "type", &d->weather);
    json_get_str(fcobj.c_str(), "week", &d->week);
    json_get_str(fcobj.c_str(), "high", &high);
    json_get_str(fcobj.c_str(), "low", &low);
    json_get_str(fcobj.c_str(), "ymd", &d->ymd);
    d->fc = first_int(high);
    d->fd = first_int(low);
    d->now_weather = d->weather;
    d->date = cn_date(d->ymd, d->week);

    // 昨天（Go 版用 todayFc/Fd 和 lastdayFc/Fd 做冷暖对比）
    const String yobj = obj_of(raw.c_str(), "yesterday");
    String yhigh, ylow;
    json_get_str(yobj.c_str(), "high", &yhigh);
    json_get_str(yobj.c_str(), "low", &ylow);
    d->lfc = first_int(yhigh);
    d->lfd = first_int(ylow);
    d->has_lastday = (d->lfc || d->lfd);

    if (!d->cityname.length() && !d->weather.length()) {
        ALOG("weather", "itboy city=%s -> empty fields", code.c_str());
        return false;
    }
    ALOG("weather", "itboy city=%s -> ok", code.c_str());
    return true;
}

// 成功时更新 g_cfg 的天气状态（换天固化 lastday，Go 语义）并生成播报文案
bool fetch(const String &code, String *msg)
{
    WxData d;
    if (!fetch_d1(code, &d) && !fetch_itboy(code, &d)) return false;

    // 对齐 Go GetWeather：sk.date != Today 才把旧 Today 固化成 Lastday
    //（昨天的高低温取"换天前缓存的今天值"，Go 不用接口的 yesterday 字段）
    bool day_changed = false;
    {
        CfgLock lk;
        if (g_cfg.today.length() && g_cfg.today != d.date) {
            g_cfg.lastday = g_cfg.today;
            g_cfg.lastdayFc = g_cfg.todayFc;
            g_cfg.lastdayFd = g_cfg.todayFd;
            day_changed = true;
        }
        g_cfg.today = d.date;
        g_cfg.todayFc = d.fc;
        g_cfg.todayFd = d.fd;
    }
    if (day_changed) cfg_flush_weather();  // Go：只有换天才 Save

    int lfc, lfd;
    {
        CfgLock lk;
        lfc = g_cfg.lastdayFc;
        lfd = g_cfg.lastdayFd;
    }

    // ---- 播报文案，格式和 Go 版 GetWeather() 拼的一字不差
    //（首日 lastday 为 0 时 Go 也会输出"比昨天高N度"，这里保持一致）
    String m = "今天是" + d.date + "，" + d.cityname + d.weather + "，" + String(d.fc) + "到" +
               String(d.fd) + "度，";
    if (d.fc > lfc) m += "最高比昨天高" + String(d.fc - lfc) + "度，";
    else if (d.fc < lfc) m += "最高比昨天低" + String(lfc - d.fc) + "度，";
    if (d.fd > lfd) m += "最低比昨天高" + String(d.fd - lfd) + "度，";
    else if (d.fd < lfd) m += "最低比昨天低" + String(lfd - d.fd) + "度，";
    m += "现在" + d.now_weather + "，" + d.temp + "度。" + d.alarm;

    s_msg = m;
    s_date = time_ymd(false);
    s_ts = (uint32_t)time(nullptr);

    // ---- 给 LVGL 发事件（对齐 Go 的 fmt.Println("WEATHER ...")）
    String ev = d.now_weather + d.temp + "℃";
    if (ev.length() > 63) ev = ev.substring(0, 63);  // g_state.weather 上限 64
    app_bus_event(("WEATHER " + ev).c_str());
    app_bus_event(("WEATHERAL " + short_alarm(d.alarm)).c_str());

    if (msg) *msg = m;
    ALOG("weather", "fetch city=%s -> ok", code.c_str());
    return true;
}

}  // namespace

// ---------------------------------------------------------------- 闹钟结束播报源

String weather_play_url()
{
    // 1) 本地缓存里已经有 /downWeather 下载好的音频
    String save;
    {
        CfgLock lk;
        save = g_cfg.savePath;
    }
    while (save.length() > 1 && save.endsWith("/")) save.remove(save.length() - 1);
    if (save.length() && save != "/" && save != ".") {
        const String p = save + "/weather.mp3";
        if (LittleFS.exists(p)) return p;
    }
    // 2) RAM 里有文案就现场生成 TTS 地址（流式播放；打开用长超时，见 player.cpp）
    if (s_msg.length()) return String(kTtsUrl) + url_encode(s_msg);
    return String();
}

// ---------------------------------------------------------------- 定时刷新

// 对齐 Go 的定时器：整点/开机/weatherUpdate 各拉一次，本小时内已有数据就跳过。
// alarm_tick 的整点 + NTP 同步后的开机首次都会调这里。
void weather_refresh()
{
    String code;
    {
        CfgLock lk;
        code = g_cfg.weatherCityCode;
    }
    if (!is_city_code(code)) return;  // 没设城市码：什么都不做（对齐 Go GetWeather("")）

    const String today = time_ymd(false);
    if (!today.length()) return;  // 时间没同步，拉了也存不对日期

    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    if (s_date == today && s_hour == lt.tm_hour) return;  // 本小时内已拉过

    String msg;
    if (fetch(code, &msg)) s_hour = lt.tm_hour;
}

// 城市名 -> 9 位代码。toy1 的搜索接口必须带 Referer，而 http_get_str 的请求头
// 是写死的，所以这里用 WiFiClient 发一条最小 GET（HTTP/1.0，服务器回 Content-Length）。
bool lookup_city_code(const String &name, String *code_out)
{
    const String q = appstr::trim(name);
    if (!q.length() || !net_connected()) return false;

    WiFiClient c;
    c.setTimeout(8);  // 8 秒：连接 + 读完都在这个上限内
    if (!c.connect(kSearchHost, 80, 8000)) {
        ALOG("weather", "search %s -> connect fail", q.c_str());
        return false;
    }
    String req = String("GET /search?cityname=") + url_encode(q) + " HTTP/1.0\r\nHost: " +
                 kSearchHost + "\r\nUser-Agent: Mozilla/5.0 (ESP32) workdayAlarmClock\r\nReferer: " +
                 kSearchRef + "\r\nAccept: */*\r\nConnection: close\r\n\r\n";
    c.print(req.c_str());

    String raw;
    raw.reserve(2048);
    uint32_t t0 = millis();
    while (millis() - t0 < 8000 && raw.length() < 4096) {
        while (c.available()) {
            char buf[256];
            const int n = c.read((uint8_t *)buf, sizeof buf);
            if (n <= 0) break;
            raw.concat(buf, (unsigned)n);
        }
        if (!c.connected()) break;
        delay(10);
    }
    c.stop();

    // 去掉响应头：([{"ref":"101280102~guangdong~番禺~..."},...])
    const int hdr = raw.indexOf("\r\n\r\n");
    const char *p = (hdr >= 0) ? raw.c_str() + hdr + 4 : raw.c_str();
    for (const char *k = p; (k = strstr(k, "\"ref\":\"")) != nullptr; k += 7) {
        const char *s = k + 7;
        const char *e = s;
        while (*e && *e != '~' && *e != '"') e++;
        if (e - s != 9) continue;  // 街道/乡镇是 12 位，景点带字母，都查不到天气
        String code(s, (unsigned)(e - s));
        if (!is_city_code(code)) continue;
        *code_out = code;
        ALOG("weather", "search %s -> %s", q.c_str(), code.c_str());
        return true;
    }
    ALOG("weather", "search %s -> no result", q.c_str());
    return false;
}

// ---------------------------------------------------------------- HTTP 小工具

esp_err_t send_json(httpd_req_t *req, const String &body, const char *status = "200 OK")
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, kJsonType);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // 长度显式给，httpd 会算成准确的 Content-Length
    return httpd_resp_send(req, body.c_str(), (ssize_t)body.length());
}

esp_err_t send_text(httpd_req_t *req, const String &body)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, body.c_str(), (ssize_t)body.length());
}

// Go router.go 的 js2home 逐字一致（/downWeather 的返回页用）
const char JS2HOME[] =
    "\n<script>setInterval(function(){window.history.go(-1)},3000);</script>"
    "<style>@media(prefers-color-scheme:dark){body{color:#e0e0e0;background-color:#121212;}</style>";

esp_err_t send_html(httpd_req_t *req, const String &body)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body.c_str(), (ssize_t)body.length());
}

int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void url_decode(const char *s, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        char c = s[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && i + 2 < n) {
            const int hi = hex_val(s[i + 1]);
            const int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (char)((hi << 4) | lo);
                i += 2;
            }
        }
        out[o++] = c;
    }
    out[o] = 0;
}

// 取查询参数，值做 urldecode（q 可能是中文）
bool query_get(httpd_req_t *req, const char *key, char *out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = 0;

    const size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen >= 512) return false;

    char q[512];
    if (httpd_req_get_url_query_str(req, q, sizeof q) != ESP_OK) return false;

    char raw[256];
    if (httpd_query_key_value(q, key, raw, sizeof raw) != ESP_OK) return false;

    url_decode(raw, strlen(raw), out, cap);
    return true;
}

// Go strings.Trim(q, "区县市")：把两端的 区/县/市 字符去掉（UTF-8 每字 3 字节）
String go_trim_chars(String s, const char *set3)
{
    for (;;) {
        bool changed = false;
        for (int i = 0; i < 3; i++) {
            const char *c = set3 + i * 3;
            if (s.length() >= 3 && s.startsWith(c)) {
                s = s.substring(3);
                changed = true;
                break;
            }
            if (s.length() >= 3 && s.endsWith(c)) {
                s = s.substring(0, s.length() - 3);
                changed = true;
                break;
            }
        }
        if (!changed) break;
    }
    return s;
}

// ---------------------------------------------------------------- 路由

// GET /getWeather[?code=xxx]：对齐 Go——回纯文本播报文案，失败回空串（都是 200）
esp_err_t h_get_weather(httpd_req_t *req)
{
    char v[24];
    const String param =
        query_get(req, "code", v, sizeof v) ? appstr::trim(String(v)) : String();

    String code;
    if (is_city_code(param)) {
        code = param;  // 临时查询别的城市，不改存档（对齐 Go ?code=）
    } else {
        CfgLock lk;
        code = g_cfg.weatherCityCode;
    }
    if (!is_city_code(code)) return send_text(req, "");  // Go："没有code查什么？"-> 空串

    String msg;
    if (!fetch(code, &msg)) return send_text(req, "");  // 失败已打日志，回空串
    return send_text(req, msg);
}

// GET /downWeather：对齐 Go player.DownWeather——重取天气并把 TTS 下载成
// <savePath>/weather.mp3（配了缓存目录才有地方存，flash 大小不可控）。
// TTS 服务器生成音频要几秒到几十秒，打开流用长超时。
esp_err_t h_down_weather(httpd_req_t *req)
{
    String code, save;
    {
        CfgLock lk;
        code = g_cfg.weatherCityCode;
        save = g_cfg.savePath;
    }
    while (save.length() > 1 && save.endsWith("/")) save.remove(save.length() - 1);
    if (!save.length() || save == "/" || save == ".") {
        return send_html(req, String("<h1>未配置缓存目录，天气音频没地方存</h1>") + JS2HOME);
    }

    // Go：先删掉旧的，取文案，有文案才下载
    LittleFS.remove(save + "/weather.mp3");
    LittleFS.remove(save + "/weather2.mp3");

    String msg;
    if (!is_city_code(code) || !fetch(code, &msg) || !msg.length()) {
        return send_html(req, String("<h1>下载完毕</h1>") + JS2HOME);  // Go 同款文案
    }

    const String url = String(kTtsUrl) + url_encode(msg);
    const String tmp = save + "/weather2.mp3";
    const String dst = save + "/weather.mp3";
    int status = 0;
    HttpStream *h = http_stream_open_to(url, "", &status, 30000);  // 首包等 30s
    if (!h) {
        ALOG("weather", "tts 下载失败 status=%d", status);
        return send_html(req, String("<h1>下载完毕</h1>") + JS2HOME);
    }

    File f = LittleFS.open(tmp, "w");
    if (!f) {
        http_stream_close(h);
        return send_html(req, String("<h1>下载完毕</h1>") + JS2HOME);
    }
    uint8_t buf[1024];
    size_t total = 0;
    for (;;) {
        int n = http_stream_read(h, buf, sizeof buf, 10000);
        if (n < 0) continue;  // 慢，接着等
        if (n == 0) break;
        if (f.write(buf, (size_t)n) != (size_t)n) break;
        total += (size_t)n;
    }
    http_stream_close(h);
    f.close();

    if (total > 0 && LittleFS.rename(tmp, dst)) {
        ALOG("weather", "tts 下载完成 %uB -> %s", (unsigned)total, dst.c_str());
    } else {
        LittleFS.remove(tmp);
        ALOG("weather", "tts 下载失败（%uB），已清理", (unsigned)total);
    }
    return send_html(req, String("<h1>下载完毕</h1>") + JS2HOME);
}

// GET /getWeatherCityCode?code=101280102  或  ?q=番禺
esp_err_t h_city_code(httpd_req_t *req)
{
    char v[256];
    if (query_get(req, "code", v, sizeof v)) {
        const String code = appstr::trim(String(v));
        if (!is_city_code(code))
            return send_json(req, "{\"ok\":false,\"error\":\"bad code\"}", "400 Bad Request");
        set_code(code);
        return send_json(req, "{\"ok\":true,\"code\":\"" + code + "\"}");
    }

    if (query_get(req, "q", v, sizeof v)) {
        const String q = appstr::trim(String(v));
        if (is_city_code(q)) {
            set_code(q);
            return send_json(req, "{\"ok\":true,\"code\":\"" + q + "\"}");
        }
        String code;
        if (!lookup_city_code(q, &code)) {
            // 对齐 Go GetCityCode：查不到时去掉"区县市"后缀再试一次
            const String s2 = go_trim_chars(q, "区县市");
            if (s2.length() && s2 != q && lookup_city_code(s2, &code)) {
                set_code(code);  // 顺手存档，页面上填的代码刷新后不丢
                return send_text(req, code);
            }
            // 文案和 Go 版的 errNoResult 一致；alarm.html 会把它直接塞进输入框
            return send_text(req, "没有结果");
        }
        set_code(code);
        return send_text(req, code);  // 成功时回纯文本代码，和 Go 版一致
    }

    return send_json(req, "{\"ok\":false,\"error\":\"missing code\"}", "400 Bad Request");
}

// ---------------------------------------------------------------- 注册

esp_err_t web_weather_register(httpd_handle_t srv)
{
    if (!srv) return ESP_ERR_INVALID_ARG;

    static const struct {
        const char *uri;
        esp_err_t (*handler)(httpd_req_t *);
    } items[] = {
        {"/getWeather", h_get_weather},
        {"/downWeather", h_down_weather},
        {"/getWeatherCityCode", h_city_code},
    };

    int okn = 0, bad = 0;
    for (size_t i = 0; i < sizeof items / sizeof items[0]; i++) {
        httpd_uri_t u = {};
        u.uri = items[i].uri;
        u.method = HTTP_GET;
        u.handler = items[i].handler;
        u.user_ctx = nullptr;
        esp_err_t e = httpd_register_uri_handler(srv, &u);
        if (e == ESP_OK) {
            okn++;
        } else {
            bad++;
            // 槽位不够会报 ESP_ERR_HTTPD_HANDLERS_FULL，顺带提示一下占用方
            ALOG("weather", "注册 %s 失败: 0x%x", items[i].uri, (unsigned)e);
        }
    }

    ALOG("weather", "接口注册 %d 条成功, %d 条失败", okn, bad);
    return bad ? ESP_FAIL : ESP_OK;
}
