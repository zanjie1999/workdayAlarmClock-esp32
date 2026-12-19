// app_music.cpp -- 音乐来源分发层 + 三个平台的接口实现
//
// 对应 Go 的 nemusic 包：
//   source.go   分发 / 缓存命名 / cookie 工具        -> 本文件"公共"段
//   wyy.go      网易云（weapi 播放地址、eapi 私人FM、搜索、收藏、批量歌名）
//   qq.go       QQ 音乐（vkey 播放地址、歌单、搜索）
//   qq_like.go  QQ 音乐收藏（AES-GCM 请求体 + sign）
//   kugou.go    酷狗（老接口播放地址、歌单、签名网关、搜索、收藏）
// 网易云的 weapi 签名（AES 两次 + RSA）沿用 app_wyy.cpp 里已有的实现，这里通过
// wyy_weapi_sign() 调用。
#include "app_music.h"

#include <LittleFS.h>
#include <esp_system.h>
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha1.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include <time.h>

#include "app_common.h"
#include "app_config.h"
#include "app_net.h"
#include "app_wyy.h"

// ============================================================================
// 公共（Go source.go）
// ============================================================================

namespace {

bool music_is_netease(const String &api) { return api != "qq" && api != "kugou"; }

String cache_prefix()
{
    const String api = music_api();
    if (api == "qq") return "qq_";
    if (api == "kugou") return "kg_";
    return "";
}

// Go 的 cacheNameRe：[^0-9a-zA-Z_-] -> _
String cache_sanitize(const String &id)
{
    String o;
    o.reserve(id.length());
    for (size_t i = 0; i < id.length(); i++) {
        const char c = id[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        c == '_' || c == '-';
        o += ok ? c : '_';
    }
    return o;
}

// savePath 规整成不带尾斜杠的目录；空/根 = 缓存功能整体关闭
String cache_dir()
{
    String save;
    {
        CfgLock lk;
        save = g_cfg.savePath;
    }
    while (save.length() > 1 && save.endsWith("/")) save.remove(save.length() - 1);
    if (!save.length() || save == "/" || save == ".") return String();
    return save;
}

String cfg_cookie()
{
    String c;
    {
        CfgLock lk;
        c = g_cfg.cookie;
    }
    return c;
}

String cfg_quality()
{
    String q;
    {
        CfgLock lk;
        q = g_cfg.musicQuality;
    }
    if (!q.length()) q = "standard";
    return q;
}

// 对齐 Go 的 cookieValue：从 cookie 串里取指定 key 的值，keys 靠前的优先
String cookie_value(const String &cookie, const char *const *keys, size_t nkeys)
{
    int start = 0;
    while (start <= (int)cookie.length()) {
        const int semi = cookie.indexOf(';', start);
        String part = (semi < 0) ? cookie.substring(start) : cookie.substring(start, semi);
        part = appstr::trim(part);
        const int eq = part.indexOf('=');
        if (eq > 0) {
            const String k = appstr::trim(part.substring(0, eq));
            for (size_t i = 0; i < nkeys; i++) {
                if (k == keys[i]) return appstr::trim(part.substring(eq + 1));
            }
        }
        if (semi < 0) break;
        start = semi + 1;
    }
    return String();
}

// Go 的 digitsOnly：只保留数字，其它字符多说明不是 id
String digits_only(const String &s)
{
    if (!s.length()) return String();
    for (size_t i = 0; i < s.length(); i++) {
        if (s[i] < '0' || s[i] > '9') return String();
    }
    return s;
}

// Go 的 songLabel："歌手1 歌手2 - 歌名"，没有歌手只留歌名
String song_label(const String &name, const std::vector<String> &singers)
{
    String got;
    for (size_t i = 0; i < singers.size(); i++) {
        const String s = appstr::trim(singers[i]);
        if (!s.length()) continue;
        if (got.length()) got += ' ';
        got += s;
    }
    if (!got.length()) return name;
    return got + " - " + name;
}

bool is_direct_audio(const String &s)
{
    return s.length() && (s.startsWith("http") || s.startsWith(".") || s.startsWith("/") ||
                          (s.length() > 1 && s[1] == ':'));
}

// ---------- 极简 JSON 遍历（不引 ArduinoJson）
// 与 web_media.cpp 里同名函数语义一致，这里独立一份避免跨编译单元依赖 static

const char *js_ws(const char *p)
{
    while (p && *p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

// 跳过一个 JSON 值，返回它后面的位置
const char *js_skip(const char *p)
{
    p = js_ws(p);
    if (!p || !*p) return nullptr;

    if (*p == '"') {
        p++;
        while (*p) {
            if (*p == '\\') {
                if (!p[1]) return nullptr;
                p += 2;
                continue;
            }
            if (*p == '"') return p + 1;
            p++;
        }
        return nullptr;
    }

    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = js_skip(p);
                if (!p) return nullptr;
                continue;
            }
            if (*p == '{' || *p == '[') {
                depth++;
            } else if (*p == '}' || *p == ']') {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return nullptr;
    }

    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' &&
           *p != '\n')
        p++;
    return p;
}

// 在对象 obj 里找 key，vbeg/vend 是值的原始区间
bool js_member(const char *obj, const char *key, const char **vbeg, const char **vend)
{
    const char *p = js_ws(obj);
    if (!p || *p != '{') return false;
    p++;

    const size_t klen = strlen(key);
    for (;;) {
        p = js_ws(p);
        if (!p || *p == '}' || *p == 0) return false;
        if (*p != '"') return false;

        const char *kb = p + 1;
        const char *ke = js_skip(p);
        if (!ke) return false;

        p = js_ws(ke);
        if (*p != ':') return false;
        p = js_ws(p + 1);

        const char *ve = js_skip(p);
        if (!ve) return false;

        if ((size_t)(ke - 1 - kb) == klen && memcmp(kb, key, klen) == 0) {
            *vbeg = p;
            *vend = ve;
            return true;
        }

        p = js_ws(ve);
        if (*p == ',') {
            p++;
            continue;
        }
        return false;
    }
}

// 字符串去转义（UTF-8 原样字节保留；\u 只还原 ASCII，其余按 '?'）/ 数字原样
String js_scalar(const char *b, const char *e)
{
    b = js_ws(b);
    if (!b || b >= e) return String();

    String o;
    if (*b == '"') {
        b++;
        while (b < e) {
            const char c = *b;
            if (c == '"') break;
            if (c == '\\' && b + 1 < e) {
                const char n = b[1];
                if (n == 'n') {
                    o += '\n';
                } else if (n == 't') {
                    o += '\t';
                } else if (n == 'r') {
                    o += '\r';
                } else if (n == 'b' || n == 'f') {
                    o += ' ';
                } else if (n == 'u' && b + 5 < e) {
                    char hb[5] = {b[2], b[3], b[4], b[5], 0};
                    const long cp = strtol(hb, nullptr, 16);
                    o += (cp > 0 && cp < 128) ? (char)cp : '?';
                    b += 6;
                    continue;
                } else {
                    o += n;
                }
                b += 2;
                continue;
            }
            o += c;
            b++;
        }
        return o;
    }

    while (b < e && *b && *b != ',' && *b != '}' && *b != ']') {
        o += *b;
        b++;
    }
    o.trim();
    return o;
}

String js_get(const char *obj, const char *key)
{
    const char *b = nullptr, *e = nullptr;
    if (!js_member(obj, key, &b, &e)) return String();
    return js_scalar(b, e);
}

long js_num(const char *obj, const char *key)
{
    const String v = js_get(obj, key);
    if (!v.length()) return 0;
    for (size_t i = 0; i < v.length(); i++) {
        const char c = v[i];
        const bool ok = (c >= '0' && c <= '9') || (i == 0 && c == '-');
        if (!ok) return 0;
    }
    return v.toInt();
}

// 极简 url 解码（+ -> 空，%XX）
String web_url_decode(const String &s)
{
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    String o;
    for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && i + 2 < s.length()) {
            const int hi = hex(s[i + 1]);
            const int lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (char)((hi << 4) | lo);
                i += 2;
            }
        }
        o += c;
    }
    return o;
}

// 遍历数组：p 指向 '['，对每个元素回调一次；返回元素个数
int js_array_each(const char *p, void (*fn)(const char *item, void *ctx), void *ctx)
{
    p = js_ws(p);
    if (!p || *p != '[') return 0;
    int n = 0;
    p = js_ws(p + 1);
    while (p && *p && *p != ']') {
        const char *qe = js_skip(p);
        if (!qe) break;
        if (fn) fn(p, ctx);
        n++;
        p = js_ws(qe);
        if (*p == ',') {
            p = js_ws(p + 1);
            continue;
        }
        break;
    }
    return n;
}

// 在对象里按 key 顺序找第一个存在的字符串值
String js_get_first(const char *obj, const char *const *keys, size_t nkeys)
{
    for (size_t i = 0; i < nkeys; i++) {
        const String v = js_get(obj, keys[i]);
        if (v.length()) return v;
    }
    return String();
}

// 把 singers 数组（["a","b"] 或 [{"name":"a"}]）拼成列表
void singers_from_array(const char *arr, std::vector<String> *out)
{
    struct Ctx {
        std::vector<String> *out;
    } ctx{out};
    js_array_each(arr,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      String s = js_get(item, "name");
                      if (!s.length()) s = js_scalar(item, js_skip(item));
                      if (s.length()) x->out->push_back(s);
                  },
                  &ctx);
}

void md5_hex(const String &s, String *out)
{
    unsigned char d[16];
    mbedtls_md5_ret((const unsigned char *)s.c_str(), s.length(), d);
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
    hex[32] = 0;
    *out = String(hex);
}

void sha1_hex_upper(const String &s, String *out)
{
    unsigned char d[20];
    mbedtls_sha1_ret((const unsigned char *)s.c_str(), s.length(), d);
    char hex[41];
    for (int i = 0; i < 20; i++) snprintf(hex + i * 2, 3, "%02X", d[i]);
    hex[40] = 0;
    *out = String(hex);
}

String b64(const uint8_t *data, size_t len)
{
    size_t need = 4 * ((len + 2) / 3) + 1;
    std::vector<uint8_t> buf(need);
    size_t olen = 0;
    if (mbedtls_base64_encode(buf.data(), need, &olen, data, len) != 0) return String();
    return String((const char *)buf.data(), (unsigned)olen);
}

// PKCS7 填充后 AES-128-ECB 加密，返回大写 hex（网易云 eapi）
bool aes128_ecb_hex(const char *key16, const String &plain, String *out)
{
    const size_t n = plain.length();
    const size_t pad = 16 - (n % 16);
    std::vector<uint8_t> in(n + pad), enc(n + pad);
    memcpy(in.data(), plain.c_str(), n);
    memset(in.data() + n, (int)pad, pad);

    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    bool ok = mbedtls_aes_setkey_enc(&ctx, (const unsigned char *)key16, 128) == 0;
    for (size_t i = 0; ok && i < in.size(); i += 16)
        ok = mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, in.data() + i, enc.data() + i) == 0;
    mbedtls_aes_free(&ctx);
    if (!ok) return false;

    static const char *hx = "0123456789ABCDEF";
    String hex;
    hex.reserve(enc.size() * 2);
    for (size_t i = 0; i < enc.size(); i++) {
        hex += hx[enc[i] >> 4];
        hex += hx[enc[i] & 0x0F];
    }
    *out = hex;
    return true;
}

// 整包下载到文件；失败删半成品
bool download_to_file(const String &url, const String &path)
{
    HttpStream *h = http_stream_open(url, "", nullptr);
    if (!h) return false;
    File f = LittleFS.open(path, "w");
    if (!f) {
        http_stream_close(h);
        return false;
    }
    uint8_t buf[2048];
    bool ok = true;
    for (;;) {
        int n = http_stream_read(h, buf, sizeof buf, 10000);
        if (n < 0) continue;
        if (n == 0) break;
        if (f.write(buf, (size_t)n) != (size_t)n) {
            ok = false;
            break;
        }
    }
    http_stream_close(h);
    f.close();
    if (!ok) LittleFS.remove(path);
    return ok;
}

// 对齐 Go removeOldestMp3IfFull：目录里 .mp3 总量超 cacheLimit(MB) 就删最旧一个
void trim_music_cache()
{
    const String dir = cache_dir();
    if (!dir.length()) return;
    int64_t limit_mb;
    {
        CfgLock lk;
        limit_mb = g_cfg.cacheLimit;
    }
    const int64_t bytes_per_mb = 1024 * 1024;
    if (limit_mb <= 0 || limit_mb > (int64_t)0x7fffffffffffffffLL / bytes_per_mb) return;

    File d = LittleFS.open(dir, "r");
    if (!d || !d.isDirectory()) return;
    int64_t total = 0;
    String oldest;
    time_t oldest_time = 0;
    File e = d.openNextFile();
    while (e) {
        String nm = e.name();
        if (!nm.startsWith("/")) nm = "/" + nm;
        String low = nm;
        low.toLowerCase();
        if (!e.isDirectory() && low.endsWith(".mp3")) {
            total += (int64_t)e.size();
            const time_t mt = e.getLastWrite();
            if (!oldest.length() || mt < oldest_time) {
                oldest = nm;
                oldest_time = mt;
            }
        }
        e.close();
        e = d.openNextFile();
    }
    d.close();

    if (total < limit_mb * bytes_per_mb) return;
    if (oldest.length()) {
        LittleFS.remove(oldest);
        ALOG("music", "缓存达到上限，删除最旧文件 %s", oldest.c_str());
    }
}

}  // namespace

// ============================================================================
// 网易云（Go wyy.go）
// ============================================================================

namespace {

// 注意：Go 版这几个接口写的是 http://music.163.com，但 esp32 实测 80 端口会被对端
// 丢 SYN（见 app_wyy.cpp 顶部注释），这里统一走 https，路径不变。
const char *kWyySearchApi = "https://music.163.com/api/search/get";
const char *kWyyLikeApi = "https://music.163.com/weapi/song/like";
const char *kWyyFMApi = "https://interface.music.163.com/eapi/v1/radio/get";
const char *kWyyFMPath = "/api/v1/radio/get";
const char *kWyyClientCookieExt = "; os=pc; appver=8.9.75";
const char *kWyyEAPIKey = "e82ckenh8dichen8";
const char *kWyyEAPISep = "-36cd479b6b5-";
const char *kWyyEAPIPrefix = "nobody";
const char *kWyyEAPIInfix = "use";
const char *kWyyEAPISuffix = "md5forencrypt";

// 网易云歌名缓存（Go 的 songNameCache：sync.Map），LRU 上限 256
std::vector<String> s_wyy_name_ids;
std::vector<String> s_wyy_name_vals;
SemaphoreHandle_t s_wyy_name_mu = nullptr;

void wyy_name_cache_put(const String &id, const String &name)
{
    if (!name.length() || !id.length()) return;
    if (!s_wyy_name_mu) s_wyy_name_mu = xSemaphoreCreateMutex();
    if (!s_wyy_name_mu) return;
    xSemaphoreTake(s_wyy_name_mu, portMAX_DELAY);
    for (size_t i = 0; i < s_wyy_name_ids.size(); i++) {
        if (s_wyy_name_ids[i] == id) {
            s_wyy_name_vals[i] = name;
            xSemaphoreGive(s_wyy_name_mu);
            return;
        }
    }
    if (s_wyy_name_ids.size() >= 256) {
        s_wyy_name_ids.erase(s_wyy_name_ids.begin());
        s_wyy_name_vals.erase(s_wyy_name_vals.begin());
    }
    s_wyy_name_ids.push_back(id);
    s_wyy_name_vals.push_back(name);
    xSemaphoreGive(s_wyy_name_mu);
}

String wyy_name_cache_get(const String &id)
{
    if (!s_wyy_name_mu) return String();
    xSemaphoreTake(s_wyy_name_mu, portMAX_DELAY);
    String r;
    for (size_t i = 0; i < s_wyy_name_ids.size(); i++) {
        if (s_wyy_name_ids[i] == id) {
            r = s_wyy_name_vals[i];
            break;
        }
    }
    xSemaphoreGive(s_wyy_name_mu);
    return r;
}

// eapi 签名：MD5 摘要 + AES-128-ECB，结果是大写十六进制
bool wyy_eapi_sign(const char *path, const char *body, String *out)
{
    String digest;
    String src = String(kWyyEAPIPrefix) + path + kWyyEAPIInfix + body + kWyyEAPISuffix;
    md5_hex(src, &digest);
    // Go 的 hex.EncodeToString 是小写
    digest.toLowerCase();
    const String plain = String(path) + kWyyEAPISep + body + kWyyEAPISep + digest;
    return aes128_ecb_hex(kWyyEAPIKey, plain, out);
}

bool wyy_search(const String &keyword, std::vector<String> *ids, std::vector<String> *names, String *err)
{
    const String target = String(kWyySearchApi) + "?s=" + url_encode(keyword) +
                          "&type=1&offset=0&limit=100&total=true";
    String resp;
    if (!http_request(target, cfg_cookie(), "Referer: https://music.163.com/\r\n", String(), nullptr,
                      &resp)) {
        *err = "请求搜索接口出错";
        return false;
    }
    const long code = js_num(resp.c_str(), "code");
    if (code != 200) {
        *err = "搜索接口返回异常: " + String((int)code);
        return false;
    }
    const char *rb = nullptr, *re = nullptr;
    if (!js_member(resp.c_str(), "result", &rb, &re)) {
        *err = "搜索返回解析失败";
        return false;
    }
    const char *sb = nullptr, *se = nullptr;
    if (!js_member(rb, "songs", &sb, &se)) {
        *err = "没有搜到歌曲";
        return false;
    }

    struct Ctx {
        std::vector<String> *ids;
        std::vector<String> *names;
    } ctx{ids, names};
    js_array_each(sb,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      const String id = js_get(item, "id");
                      if (!id.length() || id == "0") return;
                      const String name = js_get(item, "name");
                      std::vector<String> singers;
                      const char *ab = nullptr, *ae = nullptr;
                      if (js_member(item, "artists", &ab, &ae)) singers_from_array(ab, &singers);
                      x->ids->push_back(id);
                      x->names->push_back(song_label(name, singers));
                  },
                  &ctx);
    if (ids->empty()) {
        *err = "没有搜到歌曲";
        return false;
    }
    return true;
}

bool wyy_like(const String &id, String *err)
{
    if (!digits_only(id).length()) {
        *err = "歌曲id无效";
        return false;
    }
    const String cookie = cfg_cookie();
    if (!appstr::trim(cookie).length()) {
        *err = "未登录，请先填写Cookie";
        return false;
    }
    const String csrf = wyy_csrf_from_cookie(cookie);
    const String body = "{\"trackId\":" + id + ",\"like\":\"true\",\"time\":25,\"csrf_token\":\"" +
                        csrf + "\"}";
    String params, enc_sec_key;
    if (!wyy_weapi_sign(body, &params, &enc_sec_key)) {
        *err = "加密收藏参数失败";
        return false;
    }
    const String form = "params=" + url_encode(params) + "&encSecKey=" + enc_sec_key;
    String resp;
    if (!http_request(String(kWyyLikeApi) + "?csrf_token=" + csrf, cookie,
                      "Referer: https://music.163.com/\r\n", form, "application/x-www-form-urlencoded",
                      &resp)) {
        *err = "请求收藏接口出错";
        return false;
    }
    const long code = js_num(resp.c_str(), "code");
    if (code != 200) {
        *err = "收藏失败: " + String((int)code) + " " + js_get(resp.c_str(), "message");
        return false;
    }
    return true;
}

bool wyy_fm_playlist(std::vector<String> *ids, std::vector<String> *names, String *err)
{
    String params;
    if (!wyy_eapi_sign(kWyyFMPath, "{}", &params)) {
        *err = "加密私人FM请求参数失败";
        return false;
    }
    const String cookie = cfg_cookie() + kWyyClientCookieExt;
    const String form = "params=" + url_encode(params);
    String resp;
    if (!http_request(kWyyFMApi, cookie,
                      "Referer: https://music.163.com/\r\nUser-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n",
                      form, "application/x-www-form-urlencoded", &resp)) {
        *err = "请求私人FM出错";
        return false;
    }
    const long code = js_num(resp.c_str(), "code");
    if (code != 200) {
        *err = "私人FM接口返回异常: " + String((int)code);
        return false;
    }
    const char *db = nullptr, *de = nullptr;
    if (!js_member(resp.c_str(), "data", &db, &de)) {
        *err = "私人FM接口没有返回歌曲";
        return false;
    }

    struct Ctx {
        std::vector<String> *ids;
        std::vector<String> *names;
    } ctx{ids, names};
    js_array_each(db,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      const String id = js_get(item, "id");
                      if (!id.length() || id == "0") return;
                      const String name = js_get(item, "name");
                      std::vector<String> singers;
                      const char *ab = nullptr, *ae = nullptr;
                      if (js_member(item, "artists", &ab, &ae)) singers_from_array(ab, &singers);
                      x->ids->push_back(id);
                      x->names->push_back(song_label(name, singers));
                  },
                  &ctx);
    if (ids->empty()) {
        *err = "私人FM接口没有返回歌曲";
        return false;
    }
    return true;
}

// 批量查名请求串行化 + 最小间隔（网易云短时间请求多了会回 code 406）
SemaphoreHandle_t s_wyy_batch_mu = nullptr;
int64_t s_wyy_batch_last_us = 0;

bool wyy_song_names_request(const std::vector<String> &nums, std::map<String, String> *out)
{
    String joined;
    for (size_t i = 0; i < nums.size(); i++) {
        if (i) joined += ',';
        joined += nums[i];
    }
    const String target = String("https://music.163.com/api/song/detail?ids=") +
                          url_encode("[" + joined + "]");
    String resp;
    if (!http_request(target, cfg_cookie(), "Referer: https://music.163.com/\r\n", String(), nullptr,
                      &resp, nullptr, 0, 3000)) {
        return false;
    }
    if (js_num(resp.c_str(), "code") != 200) return false;
    const char *sb = nullptr, *se = nullptr;
    if (!js_member(resp.c_str(), "songs", &sb, &se)) return false;

    struct Ctx {
        std::map<String, String> *out;
    } ctx{out};
    js_array_each(sb,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      const String id = js_get(item, "id");
                      const String name = js_get(item, "name");
                      if (!id.length() || !name.length()) return;
                      std::vector<String> singers;
                      const char *ab = nullptr, *ae = nullptr;
                      if (js_member(item, "artists", &ab, &ae))
                          singers_from_array(ab, &singers);
                      else if (js_member(item, "ar", &ab, &ae))
                          singers_from_array(ab, &singers);
                      (*x->out)[id] = song_label(name, singers);
                  },
                  &ctx);
    return true;
}

std::map<String, String> wyy_song_names(const std::vector<String> &ids)
{
    std::map<String, String> out;
    std::vector<String> wanted;
    for (size_t i = 0; i < ids.size(); i++) {
        const String id = appstr::trim(ids[i]);
        if (!digits_only(id).length()) continue;
        bool dup = false;
        for (size_t j = 0; j < wanted.size(); j++) {
            if (wanted[j] == id) dup = true;
        }
        if (!dup) wanted.push_back(id);
    }
    if (wanted.empty()) return out;

    if (!s_wyy_batch_mu) s_wyy_batch_mu = xSemaphoreCreateMutex();
    if (!s_wyy_batch_mu) return out;
    xSemaphoreTake(s_wyy_batch_mu, portMAX_DELAY);

    std::vector<String> nums;
    for (size_t i = 0; i < wanted.size(); i++) {
        const String name = wyy_name_cache_get(wanted[i]);
        if (name.length()) {
            out[wanted[i]] = name;
            continue;
        }
        nums.push_back(wanted[i]);
    }

    if (nums.size()) {
        for (int attempt = 0; attempt < 2; attempt++) {
            if (attempt > 0) vTaskDelay(pdMS_TO_TICKS(300));
            const int64_t now = esp_timer_get_time();
            const int64_t wait_us = 200000 - (now - s_wyy_batch_last_us);
            if (wait_us > 0) vTaskDelay(pdMS_TO_TICKS((uint32_t)(wait_us / 1000)));
            s_wyy_batch_last_us = esp_timer_get_time();

            std::map<String, String> got;
            if (wyy_song_names_request(nums, &got)) {
                for (auto it = got.begin(); it != got.end(); ++it) {
                    out[it->first] = it->second;
                    wyy_name_cache_put(it->first, it->second);
                }
                break;
            }
            ALOG("wyy", "批量查歌曲名失败（第 %d 次）", attempt + 1);
        }
    }
    xSemaphoreGive(s_wyy_batch_mu);
    return out;
}

// 歌单详情（Go wyyPlayListIDs）：n=30 只多带回前 30 条完整曲目，trackIds 始终全量。
// 名字按 id 映射回填；其余位置是空串，交给批量查名。
bool wyy_playlist_ids(const String &id, std::vector<String> *ids, std::vector<String> *names,
                      String *name)
{
    const String target = "https://music.163.com/api/v6/playlist/detail?n=30&id=" + id;
    size_t len = 0;
    char *buf = http_get_ps(target, cfg_cookie(), 512 * 1024, &len, 2);
    if (!buf) return false;

    std::map<String, String> known;
    ids->clear();
    names->clear();

    const char *pb = nullptr, *pe = nullptr;
    if (js_num(buf, "code") == 200 && js_member(buf, "playlist", &pb, &pe)) {
        *name = js_get(pb, "name");

        // tracks：接口自带歌名，按 id 对回去
        const char *tb = nullptr, *te = nullptr;
        if (js_member(pb, "tracks", &tb, &te)) {
            struct Ctx {
                std::map<String, String> *known;
            } ctx{&known};
            js_array_each(tb,
                          [](const char *item, void *c) {
                              auto *x = (Ctx *)c;
                              const String sid = js_get(item, "id");
                              const String nm = js_get(item, "name");
                              if (!sid.length() || !nm.length()) return;
                              std::vector<String> singers;
                              const char *ab = nullptr, *ae = nullptr;
                              if (js_member(item, "ar", &ab, &ae)) singers_from_array(ab, &singers);
                              (*x->known)[sid] = song_label(nm, singers);
                          },
                          &ctx);
        }

        // trackIds：全量 id
        const char *ib = nullptr, *ie = nullptr;
        if (js_member(pb, "trackIds", &ib, &ie)) {
            struct Ctx {
                std::vector<String> *ids;
            } ctx{ids};
            js_array_each(ib,
                          [](const char *item, void *c) {
                              auto *x = (Ctx *)c;
                              const String sid = js_get(item, "id");
                              if (sid.length()) x->ids->push_back(sid);
                          },
                          &ctx);
        }
    }
    free(buf);

    if (ids->empty()) return false;
    names->resize(ids->size());
    for (size_t i = 0; i < ids->size(); i++) {
        const auto it = known.find((*ids)[i]);
        if (it != known.end()) {
            (*names)[i] = it->second;
            wyy_name_cache_put((*ids)[i], it->second);
        }
    }
    return true;
}

}  // namespace

// ============================================================================
// QQ 音乐（Go qq.go + qq_like.go）
// ============================================================================

namespace {

const char *kQqPlaylistApi = "https://c.y.qq.com/qzone/fcg-bin/fcg_ucc_getcdinfo_byids_cp.fcg";
const char *kQqMusicuApi = "https://u.y.qq.com/cgi-bin/musicu.fcg";
const char *kQqSearchApi = "https://c.y.qq.com/soso/fcgi-bin/client_search_cp";
const char *kQqSmartboxApi = "https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg";
const char *kQqWriteApi = "https://u6.y.qq.com/cgi-bin/musics.fcg";
const char *kQqSongDetailApi = "https://c.y.qq.com/v8/fcg-bin/fcg_play_single_song.fcg";
const char *kQqReferer = "https://y.qq.com/";
const char *kQqGuid = "10000";
const char *kQqExtra = "Referer: https://y.qq.com/\r\n";

String qq_uin(const String &cookie)
{
    static const char *const kKeys[] = {"uin", "qqmusic_uin", "p_uin", "ptui_loginuin", "luin"};
    String raw = cookie_value(cookie, kKeys, sizeof kKeys / sizeof kKeys[0]);
    if (raw.startsWith("o")) raw.remove(0, 1);
    return digits_only(raw);
}

// Go 的 qqQuality：音质 -> 文件名前缀 / 扩展名。解码器只有 mp3，无损档降到 M800。
void qq_quality(const String &quality, String *prefix, String *ext)
{
    *ext = ".mp3";
    *prefix = (quality == "exhigh" || quality == "lossless" || quality == "hires") ? "M800" : "M500";
}

bool qq_song_url(const String &mid, const String &quality, String *url)
{
    String uin = qq_uin(cfg_cookie());
    if (!uin.length()) uin = "0";
    String prefix, ext;
    qq_quality(quality, &prefix, &ext);

    // 与 Go 的 qqMusicuRequest 结构一致
    const String body = "{\"comm\":{\"uin\":\"" + uin + "\",\"format\":\"json\",\"ct\":24,\"cv\":0},"
                        "\"req_0\":{\"module\":\"vkey.GetVkeyServer\",\"method\":\"CgiGetVkey\","
                        "\"param\":{\"guid\":\"" +
                        kQqGuid + "\",\"songmid\":[\"" + mid + "\"],\"songtype\":[0],\"uin\":\"" + uin +
                        "\",\"loginflag\":1,\"platform\":\"20\",\"filename\":[\"" + prefix + mid + mid +
                        ext + "\"]}}}";
    String resp;
    if (!http_request(kQqMusicuApi, cfg_cookie(), kQqExtra, body, "application/json", &resp)) {
        ALOG("qq", "vkey 请求失败");
        return false;
    }
    const char *rb = nullptr, *re = nullptr;
    if (!js_member(resp.c_str(), "req_0", &rb, &re) || js_num(rb, "code") != 0) {
        ALOG("qq", "vkey 接口异常 code=%d", (int)js_num(rb ? rb : "", "code"));
        return false;
    }
    const char *db = nullptr, *de = nullptr;
    if (!js_member(rb, "data", &db, &de)) return false;

    // sip 数组的第一个
    String sip;
    const char *sb = nullptr, *se = nullptr;
    if (js_member(db, "sip", &sb, &se)) {
        struct Ctx {
            String *sip;
        } ctx{&sip};
        js_array_each(sb,
                      [](const char *item, void *c) {
                          auto *x = (Ctx *)c;
                          if (!x->sip->length()) *x->sip = js_scalar(item, js_skip(item));
                      },
                      &ctx);
    }

    // midurlinfo[0].purl
    String purl;
    const char *mb = nullptr, *me = nullptr;
    if (js_member(db, "midurlinfo", &mb, &me)) {
        struct Ctx {
            String *purl;
        } ctx{&purl};
        js_array_each(mb,
                      [](const char *item, void *c) {
                          auto *x = (Ctx *)c;
                          if (!x->purl->length()) *x->purl = js_get(item, "purl");
                      },
                      &ctx);
    }
    if (!purl.length()) {
        ALOG("qq", "没有拿到播放地址（可能需要VIP或没有版权）mid=%s", mid.c_str());
        return false;
    }
    *url = sip + purl;
    return true;
}

bool qq_playlist_ids(const String &id, std::vector<String> *ids, std::vector<String> *names, String *name)
{
    const String target = String(kQqPlaylistApi) +
                          "?type=1&json=1&utf8=1&onlysong=0&format=json&disstid=" + url_encode(id) +
                          "&g_tk=5381&loginUin=0&hostUin=0&inCharset=utf8&outCharset=utf-8&notice=0"
                          "&platform=yqq.json&needNewCode=0";
    size_t len = 0;
    // 经由 http_request 走 64KB 上限不够放几百首的歌单，用大缓冲的 http_get_ps + 附加头版本
    char *buf = http_get_ps_headers(target, cfg_cookie(), 512 * 1024, &len, kQqExtra);
    if (!buf) return false;

    ids->clear();
    names->clear();
    const char *cb = nullptr, *ce = nullptr;
    if (js_member(buf, "cdlist", &cb, &ce)) {
        const char *p = js_ws(cb);
        p = js_ws(p + 1);  // 跳过 '['
        if (p && *p == '{') {
            *name = js_get(p, "dissname");
            const char *lb = nullptr, *le = nullptr;
            if (js_member(p, "songlist", &lb, &le)) {
                struct Ctx {
                    std::vector<String> *ids;
                    std::vector<String> *names;
                } ctx{ids, names};
                js_array_each(lb,
                              [](const char *item, void *c) {
                                  auto *x = (Ctx *)c;
                                  const String mid = js_get(item, "songmid");
                                  if (!mid.length()) return;
                                  std::vector<String> singers;
                                  const char *ab = nullptr, *ae = nullptr;
                                  if (js_member(item, "singer", &ab, &ae)) singers_from_array(ab, &singers);
                                  x->ids->push_back(mid);
                                  x->names->push_back(song_label(js_get(item, "songname"), singers));
                              },
                              &ctx);
            }
        }
    }
    free(buf);
    return !ids->empty();
}

bool qq_search_legacy(const String &keyword, std::vector<String> *ids, std::vector<String> *names,
                      String *err)
{
    const String target = String(kQqSearchApi) + "?w=" + url_encode(keyword) +
                          "&p=1&n=90&format=json&cr=1&t=0";
    String resp;
    if (!http_request(target, cfg_cookie(), kQqExtra, String(), nullptr, &resp)) {
        *err = "请求搜索接口出错";
        return false;
    }
    if (js_num(resp.c_str(), "code") != 0) {
        *err = "搜索接口返回异常";
        return false;
    }
    const char *db = nullptr, *de = nullptr;
    if (!js_member(resp.c_str(), "data", &db, &de)) {
        *err = "没有搜到歌曲";
        return false;
    }
    const char *sb = nullptr, *se = nullptr;
    if (!js_member(db, "song", &sb, &se) || !js_member(sb, "list", &sb, &se)) {
        *err = "没有搜到歌曲";
        return false;
    }

    struct Ctx {
        std::vector<String> *ids;
        std::vector<String> *names;
    } ctx{ids, names};
    js_array_each(sb,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      const String mid = js_get(item, "songmid");
                      if (!mid.length()) return;
                      std::vector<String> singers;
                      const char *ab = nullptr, *ae = nullptr;
                      if (js_member(item, "singer", &ab, &ae)) singers_from_array(ab, &singers);
                      x->ids->push_back(mid);
                      x->names->push_back(song_label(js_get(item, "songname"), singers));
                  },
                  &ctx);
    if (ids->empty()) {
        *err = "没有搜到歌曲";
        return false;
    }
    return true;
}

bool qq_smartbox_search(const String &keyword, std::vector<String> *ids, std::vector<String> *names,
                        String *err)
{
    const String target = String(kQqSmartboxApi) +
                          "?is_xml=0&format=json&key=" + url_encode(keyword) +
                          "&g_tk=5381&loginUin=0&hostUin=0&inCharset=utf8&outCharset=utf-8&notice=0"
                          "&platform=yqq.json&needNewCode=0";
    String resp;
    if (!http_request(target, String(), kQqExtra, String(), nullptr, &resp)) {
        *err = "请求搜索建议接口出错";
        return false;
    }
    if (js_num(resp.c_str(), "code") != 0) {
        *err = "搜索建议接口返回异常";
        return false;
    }
    const char *db = nullptr, *de = nullptr;
    if (!js_member(resp.c_str(), "data", &db, &de) || !js_member(db, "song", &db, &de) ||
        !js_member(db, "itemlist", &db, &de)) {
        *err = "没有搜到歌曲";
        return false;
    }

    struct Ctx {
        std::vector<String> *ids;
        std::vector<String> *names;
    } ctx{ids, names};
    js_array_each(db,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      const String mid = js_get(item, "mid");
                      if (!mid.length()) return;
                      // singer 字段是 "a/b" 形式
                      const String sg = js_get(item, "singer");
                      std::vector<String> singers;
                      int b = 0;
                      for (;;) {
                          const int e = sg.indexOf('/', b);
                          const String one = (e < 0) ? sg.substring(b) : sg.substring(b, e);
                          if (one.length()) singers.push_back(one);
                          if (e < 0) break;
                          b = e + 1;
                      }
                      x->ids->push_back(mid);
                      x->names->push_back(song_label(js_get(item, "name"), singers));
                  },
                  &ctx);
    if (ids->empty()) {
        *err = "没有搜到歌曲";
        return false;
    }
    return true;
}

bool qq_search(const String &keyword, std::vector<String> *ids, std::vector<String> *names, String *err)
{
    const String cookie = cfg_cookie();
    if (appstr::trim(cookie).length() && qq_uin(cookie).length()) {
        String e;
        if (qq_search_legacy(keyword, ids, names, &e)) return true;
        ALOG("qq", "搜索接口出错，改用免登录接口: %s", e.c_str());
    }
    return qq_smartbox_search(keyword, ids, names, err);
}

// ---- 收藏（Go qq_like.go）

const uint8_t kQqAGRequestKey[16] = {0xbd, 0x30, 0x5f, 0x10, 0xd0, 0xff, 0x74, 0xb6,
                                    0xef, 0x54, 0xda, 0xb8, 0x35, 0xb5, 0xe1, 0xcf};
const uint8_t kQqAGResponseKey[21] = {0x7a, 0x3f, 0x8c, 0x1d, 0x5e, 0x9b, 0x2f, 0x0a, 0x6c, 0x4d, 0x7e,
                                     0x8b, 0x1f, 0x3a, 0x5c, 0x9d, 0x0e, 0x2b, 0x6f, 0x4a, 0x81};
const int kQqSignScramble[20] = {89, 39, 179, 150, 218, 82, 58, 252, 177, 52,
                                 186, 123, 120, 64, 242, 133, 143, 161, 121, 179};
const int kQqSignPart1[8] = {6, 7, 2, 3, 12, 13, 34, 35};
const int kQqSignPart2[8] = {32, 33, 24, 25, 16, 17, 10, 11};

// sign = "zzc" + sha1(明文)取 8 位 + (20 字节异或扰码后 base64 去掉 \ / + =) + 再取 8 位，全小写
String qq_sign(const String &payload)
{
    String h;
    sha1_hex_upper(payload, &h);
    String sb = "zzc";
    for (int i = 0; i < 8; i++) sb += h[kQqSignPart1[i]];
    uint8_t part3[20];
    for (int i = 0; i < 20; i++) {
        char hb[3] = {h[i * 2], h[i * 2 + 1], 0};
        part3[i] = (uint8_t)kQqSignScramble[i] ^ (uint8_t)strtol(hb, nullptr, 16);
    }
    String b = b64(part3, 20);
    // 网页端会把 base64 里的 \ / + = 去掉
    b.replace("\\", "");
    b.replace("/", "");
    b.replace("+", "");
    b.replace("=", "");
    sb += b;
    for (int i = 0; i < 8; i++) sb += h[kQqSignPart2[i]];
    sb.toLowerCase();
    return sb;
}

// 请求体加密：AES-GCM，随机 nonce 拼在密文前面一起 base64
bool qq_encrypt(const String &plain, String *out)
{
    uint8_t nonce[12];
    esp_fill_random(nonce, sizeof nonce);
    std::vector<uint8_t> ct(plain.length() + 16);
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    bool ok = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, kQqAGRequestKey, 128) == 0;
    if (ok)
        ok = mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, plain.length(), nonce, sizeof nonce,
                                       nullptr, 0, (const uint8_t *)plain.c_str(), ct.data(), 16,
                                       ct.data() + plain.length()) == 0;
    mbedtls_gcm_free(&ctx);
    if (!ok) return false;

    std::vector<uint8_t> all(sizeof nonce + ct.size());
    memcpy(all.data(), nonce, sizeof nonce);
    memcpy(all.data() + sizeof nonce, ct.data(), ct.size());
    *out = b64(all.data(), all.size());
    return true;
}

// 响应用固定密钥循环异或
String qq_decrypt_response(const String &raw)
{
    String o;
    o.reserve(raw.length());
    for (size_t i = 0; i < raw.length(); i++)
        o += (char)((uint8_t)raw[i] ^ kQqAGResponseKey[i % sizeof kQqAGResponseKey]);
    return o;
}

// cookie 转 g_tk 的老算法
uint32_t qq_hash33(const String &s)
{
    uint32_t h = 5381;
    for (size_t i = 0; i < s.length(); i++) h += (h << 5) + (uint8_t)s[i];
    return h & 0x7fffffff;
}

// 单曲详情里取数字 songId（写入接口只认这个）
bool qq_song_id(const String &mid, String *song_id)
{
    const String target = String(kQqSongDetailApi) + "?songmid=" + mid +
                          "&format=json&platform=yqq&inCharset=utf8&outCharset=utf-8";
    String resp;
    if (!http_request(target, cfg_cookie(), kQqExtra, String(), nullptr, &resp)) return false;
    if (js_num(resp.c_str(), "code") != 0) return false;
    const char *db = nullptr, *de = nullptr;
    if (!js_member(resp.c_str(), "data", &db, &de)) return false;
    String id;
    struct Ctx {
        String *id;
    } ctx{&id};
    js_array_each(db,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      if (!x->id->length()) *x->id = js_get(item, "id");
                  },
                  &ctx);
    if (!id.length() || id == "0") return false;
    *song_id = id;
    return true;
}

bool qq_add_like(const String &mid, String *err)
{
    if (!mid.length()) {
        *err = "歌曲id为空";
        return false;
    }
    const String cookie = cfg_cookie();
    const String uin = qq_uin(cookie);
    static const char *const kKey[] = {"qqmusic_key", "qm_keyst"};
    const String key = cookie_value(cookie, kKey, 2);
    if (!uin.length() || !key.length()) {
        *err = "未登录，请先填写Cookie";
        return false;
    }
    String song_id;
    if (!qq_song_id(mid, &song_id)) {
        *err = "没查到歌曲信息";
        return false;
    }
    const String gtk = String((unsigned long)qq_hash33(key));
    const String payload = "{\"comm\":{\"cv\":4747474,\"ct\":24,\"format\":\"json\",\"inCharset\":\"utf-8\","
                           "\"outCharset\":\"utf-8\",\"notice\":0,\"platform\":\"yqq.json\",\"needNewCode\":1,"
                           "\"uin\":" +
                           uin + ",\"g_tk_new_20200303\":" + gtk + ",\"g_tk\":" + gtk +
                           "},\"req_1\":{\"module\":\"music.musicasset.PlaylistDetailWrite\","
                           "\"method\":\"AddSonglist\",\"param\":{\"dirId\":201,\"v_songInfo\":[{\"songType\":0,"
                           "\"songId\":" +
                           song_id + "}]}}}";
    String body;
    if (!qq_encrypt(payload, &body)) {
        *err = "加密收藏请求失败";
        return false;
    }
    const String target = String(kQqWriteApi) + "?_=" + String((unsigned long)(millis())) +
                          "&encoding=ag-1&sign=" + qq_sign(payload);
    const String extra = String(kQqExtra) + "Accept: application/octet-stream\r\n";
    String resp;
    int status = 0;
    if (!http_request(target, cookie, extra, body, "text/plain", &resp, &status)) {
        *err = "请求收藏接口出错";
        return false;
    }
    const String text = qq_decrypt_response(resp);
    const char *rb = nullptr, *re = nullptr;
    if (!js_member(text.c_str(), "req_1", &rb, &re)) {
        *err = "收藏返回解析失败";
        return false;
    }
    const long code = js_num(rb, "code");
    if (code == 0) return true;
    if (code == 1000) *err = "未登录或登录已失效";
    else if (code == 500026) *err = "收藏被拒绝，Cookie 可能已过期，请重新登录";
    else {
        const char *db = nullptr, *de = nullptr;
        String msg = js_member(rb, "data", &db, &de) ? js_get(db, "msg") : String();
        *err = "收藏失败: " + String((int)code) + " " + msg;
    }
    return false;
}

}  // namespace

// ============================================================================
// 酷狗（Go kugou.go）
// ============================================================================

namespace {

const char *kKgSongApi = "https://mobileservice.kugou.com/api/v3/special/song";
const char *kKgSearchApi = "https://mobileservice.kugou.com/api/v3/search/song";
const char *kKgReferer = "https://www.kugou.com/";
const char *kKgDefaultMid = "2b1a8f4c9d3e7a6b5c4d3e2f1a0b9c8d";
const char *kKgGateway = "https://gateway.kugou.com";
const char *kKgSignSalt = "OIlwieks28dk2k092lksi2UIkp";
const char *kKgListFileApi = "/pubsongs/v2/get_other_list_file_nofilt";
const char *kKgUserListApi = "/v7/get_all_list";
const char *kKgCollectionPrefix = "collection_";
const char *kKgExtra = "Referer: https://www.kugou.com/\r\n";

struct KgAuth {
    const char *appid;
    const char *ver;
    const char *salt;
};
const KgAuth kKgAuths[] = {
    {"1005", "20489", "OIlwieks28dk2k092lksi2UIkp"},
    {"1005", "1000", "OIlwieks28dk2k092lksi2UIkp"},
    {"3116", "11440", "LnT6xpN3khm36zse0QzvmgTZ3waWdRSA"},
};
const int kKgAuthCount = (int)(sizeof kKgAuths / sizeof kKgAuths[0]);

String kugou_mid(const String &cookie)
{
    static const char *const kKeys[] = {"kg_mid"};
    const String v = cookie_value(cookie, kKeys, 1);
    return v.length() ? v : String(kKgDefaultMid);
}

String kugou_dfid(const String &cookie)
{
    static const char *const kKeys[] = {"kg_dfid", "dfid"};
    const String v = cookie_value(cookie, kKeys, 2);
    return v.length() ? v : String("-");
}

// k=v&k2=v2 里抠一个 key（KuGoo=... 这种复合字段用）
String kg_inner_value(const String &v, const char *key)
{
    const String needle = String(key) + "=";
    const int i = v.indexOf(needle);
    if (i < 0) return String();
    String r = v.substring(i + needle.length());
    const int amp = r.indexOf('&');
    const int semi = r.indexOf(';');
    int cut = amp;
    if (cut < 0 || (semi >= 0 && semi < cut)) cut = semi;
    if (cut >= 0) r = r.substring(0, cut);
    r = appstr::trim(r);
    if (r.startsWith("\"")) r.remove(0, 1);
    if (r.endsWith("\"")) r.remove(r.length() - 1);
    return r;
}

// Go 的 kugouCookieInner：有的 cookie 把 userid/token 塞在内层字段里，还可能 URL 编码
String kugou_cookie_inner(const String &cookie, const char *key)
{
    int start = 0;
    while (start <= (int)cookie.length()) {
        const int semi = cookie.indexOf(';', start);
        const String part = (semi < 0) ? cookie.substring(start) : cookie.substring(start, semi);
        const int eq = part.indexOf('=');
        if (eq > 0) {
            const String raw = appstr::trim(part.substring(eq + 1));
            String v = kg_inner_value(web_url_decode(raw), key);
            if (v.isEmpty()) v = kg_inner_value(raw, key);
            if (v.length()) return v;
        }
        if (semi < 0) break;
        start = semi + 1;
    }
    return String();
}

String kugou_user_id(const String &cookie)
{
    static const char *const kKeys[] = {"userid", "uid", "KugooID"};
    const String v = digits_only(cookie_value(cookie, kKeys, 3));
    if (v.length()) return v;
    return digits_only(kugou_cookie_inner(cookie, "userid"));
}

int kg_token_candidates(const String &cookie, String *out, int cap)
{
    static const char *const kTok[] = {"token"};
    static const char *const kT[] = {"t"};
    String all[4];
    all[0] = cookie_value(cookie, kTok, 1);
    all[1] = kugou_cookie_inner(cookie, "token");
    all[2] = kugou_cookie_inner(cookie, "t");
    all[3] = cookie_value(cookie, kT, 1);

    int n = 0;
    for (int i = 0; i < 4 && n < cap; i++) {
        if (!all[i].length()) continue;
        bool dup = false;
        for (int j = 0; j < n; j++) {
            if (out[j] == all[i]) dup = true;
        }
        if (!dup) out[n++] = all[i];
    }
    return n;
}

struct KgParam {
    const char *k;
    String v;
};

void kg_param_add(KgParam *p, int *n, int cap, const char *k, const String &v)
{
    if (*n >= cap) return;
    p[*n].k = k;
    p[*n].v = v;
    (*n)++;
}

// 参数按 key 升序（Go 的 sort.Strings），盐前后各拼一次，body 夹在中间
String kg_sign(const char *salt, KgParam *p, int n, const String &body)
{
    for (int i = 1; i < n; i++) {
        const KgParam t = p[i];
        int j = i - 1;
        while (j >= 0 && strcmp(p[j].k, t.k) > 0) {
            p[j + 1] = p[j];
            j--;
        }
        p[j + 1] = t;
    }
    String b = salt;
    for (int i = 0; i < n; i++) {
        b += p[i].k;
        b += '=';
        b += p[i].v;
    }
    b += body;
    b += salt;
    String hex;
    md5_hex(b, &hex);
    return hex;
}

String kg_query(const KgParam *p, int n)
{
    String q;
    for (int i = 0; i < n; i++) {
        if (i) q += '&';
        q += p[i].k;
        q += '=';
        q += url_encode(p[i].v);
    }
    return q;
}

// 带公众参数和签名的网关请求；extra 是各业务自己的 query 参数
bool kg_gateway(const KgAuth &a, const char *method, const char *path, const char *router,
                const KgParam *extra, int nextra, const String &body, String *out)
{
    const String cookie = cfg_cookie();
    const String mid = kugou_mid(cookie);
    const String dfid = kugou_dfid(cookie);
    const String ct = String((unsigned long)time(nullptr));

    KgParam p[24];
    int n = 0;
    kg_param_add(p, &n, 24, "appid", a.appid);
    kg_param_add(p, &n, 24, "clientver", a.ver);
    kg_param_add(p, &n, 24, "clienttime", ct);
    kg_param_add(p, &n, 24, "dfid", dfid);
    kg_param_add(p, &n, 24, "mid", mid);
    kg_param_add(p, &n, 24, "uuid", "-");
    for (int i = 0; i < nextra && n < 24; i++) p[n++] = extra[i];
    kg_param_add(p, &n, 24, "signature", kg_sign(a.salt, p, n, body));

    String url = kKgGateway;
    url += path;
    url += '?';
    url += kg_query(p, n);

    String hdr = kKgExtra;
    hdr += "mid: ";
    hdr += mid;
    hdr += "\r\ndfid: ";
    hdr += dfid;
    hdr += "\r\nclienttime: ";
    hdr += ct;
    hdr += "\r\n";
    if (router && *router) {
        hdr += "x-router: ";
        hdr += router;
        hdr += "\r\n";
    }
    hdr += "User-Agent: Android9-AndroidPhone-";
    hdr += a.ver;
    hdr += "-18-0-playlist-wifi\r\n";

    return http_request(url, String(), hdr, body, "application/json;charset=utf-8", out);
}

// 单曲 id：没有专辑号就只用 hash
String kugou_song_id(const String &hash, const String &album_id)
{
    if (!album_id.length() || album_id == "0") return hash;
    return hash + "_" + album_id;
}

void split_kugou_id(const String &id, String *hash, String *album_id)
{
    const int u = id.indexOf('_');
    *hash = (u < 0) ? id : id.substring(0, u);
    *album_id = (u < 0) ? String() : id.substring(u + 1);
}

bool kugou_song_url(const String &id, String *url)
{
    String hash, album_id;
    split_kugou_id(id, &hash, &album_id);
    if (!hash.length()) return false;
    // 这个老接口不需要签名，返回 url 或备用地址
    const String target = "https://m.kugou.com/app/i/getSongInfo.php?cmd=playInfo&hash=" + url_encode(hash);
    String resp;
    if (!http_request(target, cfg_cookie(), "Referer: https://m.kugou.com/\r\n", String(), nullptr, &resp)) {
        return false;
    }
    const String u = js_get(resp.c_str(), "url");
    if (u.length()) {
        *url = u;
        return true;
    }
    // 主地址没给时试备用地址（backup_url 为空时是 {}，有地址时是数组）
    const char *bb = nullptr, *be = nullptr;
    if (js_member(resp.c_str(), "backup_url", &bb, &be) && *js_ws(bb) == '[') {
        String first;
        struct Ctx {
            String *first;
        } ctx{&first};
        js_array_each(bb,
                      [](const char *item, void *c) {
                          auto *x = (Ctx *)c;
                          if (!x->first->length()) *x->first = js_scalar(item, js_skip(item));
                      },
                      &ctx);
        if (first.length()) {
            *url = first;
            return true;
        }
    }
    return false;
}

bool kugou_search(const String &keyword, std::vector<String> *ids, std::vector<String> *names, String *err)
{
    const String target = String(kKgSearchApi) + "?keyword=" + url_encode(keyword) +
                          "&page=1&pagesize=100&plat=0&version=9108&appid=1005&clientver=9108&mid=" +
                          url_encode(kugou_mid(cfg_cookie()));
    String resp;
    if (!http_request(target, cfg_cookie(), kKgExtra, String(), nullptr, &resp)) {
        *err = "请求搜索接口出错";
        return false;
    }
    if (js_num(resp.c_str(), "status") != 1) {
        *err = "搜索接口返回异常";
        return false;
    }
    const char *db = nullptr, *de = nullptr;
    if (!js_member(resp.c_str(), "data", &db, &de) || !js_member(db, "info", &db, &de)) {
        *err = "没有搜到歌曲";
        return false;
    }

    struct Ctx {
        std::vector<String> *ids;
        std::vector<String> *names;
    } ctx{ids, names};
    js_array_each(db,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      const String hash = js_get(item, "hash");
                      if (!hash.length()) return;
                      // filename 一般就是"歌手 - 歌名"，没有再用歌名和歌手拼一份
                      String name = js_get(item, "filename");
                      if (!name.length()) {
                          std::vector<String> singers;
                          singers.push_back(js_get(item, "singername"));
                          name = song_label(js_get(item, "songname"), singers);
                      }
                      x->ids->push_back(kugou_song_id(hash, js_get(item, "album_id")));
                      x->names->push_back(name);
                  },
                  &ctx);
    if (ids->empty()) {
        *err = "没有搜到歌曲";
        return false;
    }
    return true;
}

// 新版 collection_ 歌单歌曲接口的参数，begin_idx 是偏移不是页数
bool kugou_collection_page(const String &id, int begin, int pagesize, String *out)
{
    KgParam qp[12];
    int qn = 0;
    kg_param_add(qp, &qn, 12, "global_collection_id", id);
    kg_param_add(qp, &qn, 12, "begin_idx", String(begin));
    kg_param_add(qp, &qn, 12, "pagesize", String(pagesize));
    kg_param_add(qp, &qn, 12, "area_code", "1");
    kg_param_add(qp, &qn, 12, "plat", "1");
    kg_param_add(qp, &qn, 12, "type", "1");
    kg_param_add(qp, &qn, 12, "mode", "1");
    kg_param_add(qp, &qn, 12, "personal_switch", "1");
    kg_param_add(qp, &qn, 12, "userid", "0");
    kg_param_add(qp, &qn, 12, "module", "CloudMusic");
    kg_param_add(qp, &qn, 12, "need_sort", "1");
    kg_param_add(qp, &qn, 12, "need_rd", "0");
    return kg_gateway(kKgAuths[0], "GET", kKgListFileApi, "", qp, qn, String(), out);
}

bool kugou_collection_list_ids(const String &id, std::vector<String> *ids, std::vector<String> *names,
                               String *name)
{
    const int pagesize = 300;
    for (int begin = 0;; begin += pagesize) {
        String raw;
        if (!kugou_collection_page(id, begin, pagesize, &raw)) return false;
        if (js_num(raw.c_str(), "error_code") != 0) return false;
        const char *db = nullptr, *de = nullptr;
        if (!js_member(raw.c_str(), "data", &db, &de)) return false;

        const char *lb = nullptr, *le = nullptr;
        if (js_member(db, "list_info", &lb, &le)) {
            const String n = js_get(lb, "name");
            if (n.length()) *name = n;
        }
        const char *sb = nullptr, *se = nullptr;
        if (!js_member(db, "songs", &sb, &se)) return false;

        int before = (int)ids->size();
        struct Ctx {
            std::vector<String> *ids;
            std::vector<String> *names;
        } ctx{ids, names};
        js_array_each(sb,
                      [](const char *item, void *c) {
                          auto *x = (Ctx *)c;
                          const String hash = js_get(item, "hash");
                          if (!hash.length()) return;
                          x->ids->push_back(kugou_song_id(hash, js_get(item, "album_id")));
                          x->names->push_back(js_get(item, "name"));
                      },
                      &ctx);
        // 这一页没新增说明取完了
        if ((int)ids->size() == before) break;
        const int count = (int)js_num(db, "count");
        if (count > 0 && (int)ids->size() >= count) break;
    }
    return !ids->empty();
}

bool kugou_playlist_ids(const String &id, std::vector<String> *ids, std::vector<String> *names, String *name)
{
    // 账号里的歌单多是新版 collection_ 的 id，老接口只认数字，只能走网关
    if (id.startsWith(kKgCollectionPrefix)) return kugou_collection_list_ids(id, ids, names, name);

    // 老接口不返回歌单名，取不到就留空
    name->clear();
    const String target = String(kKgSongApi) + "?specialid=" + url_encode(id) +
                          "&page=1&pagesize=-1&plat=0&version=9108&appid=1005&clientver=9108&mid=" +
                          kugou_mid(cfg_cookie());
    size_t len = 0;
    char *buf = http_get_ps_headers(target, cfg_cookie(), 512 * 1024, &len, kKgExtra);
    if (!buf) return false;

    ids->clear();
    names->clear();
    const char *db = nullptr, *de = nullptr;
    if (js_member(buf, "data", &db, &de)) {
        const char *ib = nullptr, *ie = nullptr;
        if (js_member(db, "info", &ib, &ie)) {
            struct Ctx {
                std::vector<String> *ids;
                std::vector<String> *names;
            } ctx{ids, names};
            js_array_each(ib,
                          [](const char *item, void *c) {
                              auto *x = (Ctx *)c;
                              const String hash = js_get(item, "hash");
                              if (!hash.length()) return;
                              x->ids->push_back(kugou_song_id(hash, js_get(item, "album_id")));
                              x->names->push_back(js_get(item, "filename"));
                          },
                          &ctx);
        }
    }
    free(buf);
    return !ids->empty();
}

// 在"我的歌单"里找默认收藏歌单"我喜欢"，找不到就退回第一个歌单
bool kugou_like_list_id(const String &user_id, const String &token, const KgAuth &a, String *list_id,
                        String *err)
{
    KgParam qp[4];
    int qn = 0;
    kg_param_add(qp, &qn, 4, "plat", "1");
    kg_param_add(qp, &qn, 4, "userid", user_id);
    kg_param_add(qp, &qn, 4, "token", token);

    const String body = "{\"userid\":\"" + user_id + "\",\"token\":\"" + token +
                        "\",\"total_ver\":979,\"type\":2,\"page\":1,\"pagesize\":200}";
    String raw;
    if (!kg_gateway(a, "POST", kKgUserListApi, "cloudlist.service.kugou.com", qp, qn, body, &raw)) {
        *err = "获取歌单列表失败";
        return false;
    }
    const long code = js_num(raw.c_str(), "error_code");
    if (code != 0) {
        *err = "获取歌单列表失败: 错误码 " + String((int)code);
        return false;
    }
    const char *db = nullptr, *de = nullptr;
    if (!js_member(raw.c_str(), "data", &db, &de)) {
        *err = "歌单列表解析失败";
        return false;
    }
    const char *ib = js_ws(db);
    const char *items = nullptr;
    const char *ie = nullptr;
    if (js_member(db, "info", &ib, &ie)) items = ib;
    else if (js_member(db, "list", &ib, &ie)) items = ib;
    if (!items) {
        *err = "歌单列表里没有可用的歌单";
        return false;
    }

    String first_id, first_name;
    struct Ctx {
        String *first_id;
        String *first_name;
        String *hit;
    } ctx{&first_id, &first_name, list_id};
    js_array_each(items,
                  [](const char *item, void *c) {
                      auto *x = (Ctx *)c;
                      static const char *const kName[] = {"name", "specialname", "listname"};
                      static const char *const kId[] = {"listid", "list_id", "global_collection_id"};
                      const String name = js_get_first(item, kName, 3);
                      const String id = js_get_first(item, kId, 3);
                      if (!id.length()) return;
                      if (!x->first_id->length()) {
                          *x->first_id = id;
                          *x->first_name = name;
                      }
                      if (name.indexOf("我喜欢") >= 0 && !x->hit->length()) *x->hit = id;
                  },
                  &ctx);
    if (list_id->length()) return true;
    if (first_id.length()) {
        ALOG("kg", "没有'我喜欢'歌单，用第一个歌单: %s", first_name.c_str());
        *list_id = first_id;
        return true;
    }
    *err = "歌单列表里没有可用的歌单";
    return false;
}

bool kugou_add_song_to_list(const KgAuth &a, const String &user_id, const String &token,
                            const String &list_id, const String &hash, const String &album_id,
                            const String &name, String *err)
{
    const String nm = name.length() ? name : hash;
    const String body = "{\"userid\":" + user_id + ",\"token\":\"" + token + "\",\"listid\":\"" + list_id +
                        "\",\"list_ver\":0,\"type\":0,\"slow_upload\":1,\"scene\":\"false;null\","
                        "\"data\":[{\"number\":1,\"name\":\"" +
                        nm + "\",\"hash\":\"" + hash + "\",\"size\":0,\"sort\":0,\"timelen\":0,\"bitrate\":0,"
                        "\"album_id\":" +
                        (album_id.length() ? album_id : String("0")) + ",\"mixsongid\":0}]}";

    KgParam qp[4];
    int qn = 0;
    kg_param_add(qp, &qn, 4, "last_time", String((unsigned long)time(nullptr)));
    kg_param_add(qp, &qn, 4, "last_area", "gztx");
    kg_param_add(qp, &qn, 4, "userid", user_id);
    kg_param_add(qp, &qn, 4, "token", token);

    String raw;
    if (!kg_gateway(a, "POST", "/v6/add_song", "cloudlist.service.kugou.com", qp, qn, body, &raw)) {
        *err = "请求加歌接口失败";
        return false;
    }
    if (js_num(raw.c_str(), "status") != 1 || js_num(raw.c_str(), "error_code") != 0) {
        *err = "加歌失败: " + js_get(raw.c_str(), "error");
        return false;
    }
    return true;
}

// 加收藏。token 和客户端身份都可能只对某一套有效，挨个试，能成功的组合就直接返回
bool kugou_add_like(const String &id, const String &name, String *err)
{
    String hash, album_id;
    split_kugou_id(id, &hash, &album_id);
    if (!hash.length()) {
        *err = "歌曲id无效";
        return false;
    }
    const String cookie = cfg_cookie();
    const String user_id = kugou_user_id(cookie);
    if (!user_id.length()) {
        *err = "未登录，请先填写Cookie";
        return false;
    }
    String tokens[4];
    const int nt = kg_token_candidates(cookie, tokens, 4);
    if (nt == 0) {
        *err = "Cookie里没有token";
        return false;
    }
    String last;
    for (int ti = 0; ti < nt; ti++) {
        for (int ai = 0; ai < kKgAuthCount; ai++) {
            String list_id;
            if (!kugou_like_list_id(user_id, tokens[ti], kKgAuths[ai], &list_id, &last)) continue;
            if (kugou_add_song_to_list(kKgAuths[ai], user_id, tokens[ti], list_id, hash, album_id, name,
                                       &last))
                return true;
        }
    }
    *err = last.length() ? last : String("收藏失败");
    return false;
}

}  // namespace

// ============================================================================
// 分发层（Go source.go / nemusic.go 的公开函数）
// ============================================================================

bool music_is_fm_id(const String &id)
{
    String s = appstr::trim(id);
    s.toLowerCase();
    return s == "fm";
}

String music_api()
{
    String api;
    {
        CfgLock lk;
        api = g_cfg.musicApi;
    }
    return (api == "qq" || api == "kugou") ? api : String("netease");
}

String music_cache_base(const String &id) { return cache_prefix() + cache_sanitize(id); }

String music_song_cache_path(const String &id)
{
    const String dir = cache_dir();
    if (!dir.length()) return String();
    return dir + "/" + music_cache_base(id) + ".mp3";
}

String music_list_cache_path(const String &id)
{
    const String dir = cache_dir();
    if (!dir.length()) return String();
    return dir + "/" + music_cache_base(id) + ".list";
}

// 对齐 Go：歌单缓存用 gob 存 id 数组。esp32 没法读 gob，用一行一个 id 的文本，
// 文件名与 Go 一致（<prefix><id>.list），但内容格式不互通。
void music_save_list_cache(const String &id, const std::vector<String> &ids)
{
    const String path = music_list_cache_path(id);
    if (!path.length()) return;
    File f = LittleFS.open(path, "w");
    if (!f) {
        ALOG("music", "歌单缓存写入失败 %s", path.c_str());
        return;
    }
    for (size_t i = 0; i < ids.size(); i++) f.println(ids[i]);
    f.close();
}

bool music_load_list_cache(const String &id, std::vector<String> *ids)
{
    const String path = music_list_cache_path(id);
    if (!path.length()) return false;
    File f = LittleFS.open(path, "r");
    if (!f) return false;
    ids->clear();
    while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length()) ids->push_back(line);
    }
    f.close();
    return !ids->empty();
}

bool music_playlist(const String &id, std::vector<String> *ids, std::vector<String> *names, String *name,
                    bool *from_cache)
{
    ids->clear();
    names->clear();
    name->clear();
    *from_cache = false;

    const String api = music_api();
    bool ok = false;
    if (api == "qq") {
        ok = qq_playlist_ids(id, ids, names, name);
    } else if (api == "kugou") {
        ok = kugou_playlist_ids(id, ids, names, name);
    } else {
        ok = wyy_playlist_ids(id, ids, names, name);
    }
    if (ok) {
        // 私人FM不是固定列表，不写缓存（Go 同款）
        if (!music_is_fm_id(id)) music_save_list_cache(id, *ids);
        return true;
    }

    // 接口不通时放缓存，断网闹钟也能响
    if (music_load_list_cache(id, ids)) {
        *name = "缓存";
        *from_cache = true;
        names->clear();
        ALOG("music", "使用歌单缓存 %s（%u 首）", id.c_str(), (unsigned)ids->size());
        return true;
    }
    return false;
}

bool music_url(const String &id, String *url, uint32_t *dur_ms)
{
    if (dur_ms) *dur_ms = 0;
    const String cache_file = music_song_cache_path(id);
    if (cache_file.length()) {
        File cf = LittleFS.open(cache_file, "r");
        if (cf) {
            const size_t sz = cf.size();
            cf.close();
            if (sz > 0) {
                ALOG("music", "播放缓存 %s", cache_file.c_str());
                *url = cache_file;
                return true;
            }
        }
    }

    const String api = music_api();
    String online;
    if (api == "qq") {
        if (!qq_song_url(id, cfg_quality(), &online)) return false;
    } else if (api == "kugou") {
        if (!kugou_song_url(id, &online)) return false;
    } else {
        // 网易云沿用 app_wyy.cpp 里带时长解析的实现
        if (!wyy_song_url(id, &online, dur_ms)) return false;
    }
    *url = online;
    if (!cache_file.length()) return true;  // 没配缓存目录：纯在线播放

    trim_music_cache();
    const String tmp = cache_file + ".tmp";
    if (download_to_file(online, tmp) && LittleFS.rename(tmp, cache_file)) *url = cache_file;
    else LittleFS.remove(tmp);  // 下载失败回退在线地址（Go 同款行为）
    return true;
}

String music_cached_song_name(const String &id)
{
    if (!music_is_netease(music_api())) return String();
    return wyy_name_cache_get(id);
}

String music_song_name(const String &id)
{
    std::vector<String> one;
    one.push_back(id);
    const std::map<String, String> m = wyy_song_names(one);
    const auto it = m.find(appstr::trim(id));
    return (it == m.end()) ? String() : it->second;
}

std::map<String, String> music_song_names(const std::vector<String> &ids)
{
    std::map<String, String> out;
    if (!music_is_netease(music_api())) return out;
    return wyy_song_names(ids);
}

bool music_search(const String &keyword, std::vector<String> *ids, std::vector<String> *names, String *err)
{
    ids->clear();
    names->clear();
    err->clear();
    const String kw = appstr::trim(keyword);
    if (!kw.length()) {
        *err = "搜索关键词为空";
        return false;
    }
    const String api = music_api();
    if (api == "qq") return qq_search(kw, ids, names, err);
    if (api == "kugou") return kugou_search(kw, ids, names, err);
    return wyy_search(kw, ids, names, err);
}

bool music_like(const String &id, const String &name, String *err)
{
    err->clear();
    const String api = music_api();
    if (api == "qq") return qq_add_like(id, err);
    if (api == "kugou") return kugou_add_like(id, name, err);
    return wyy_like(id, err);
}

bool music_fm_playlist(std::vector<String> *ids, std::vector<String> *names, String *err)
{
    ids->clear();
    names->clear();
    err->clear();
    if (!music_is_netease(music_api())) {
        *err = "当前音乐来源不支持私人FM";
        return false;
    }
    return wyy_fm_playlist(ids, names, err);
}

// ============================================================================
// id 归一化（Go nemusic.ParseID + 各平台的 ParsePlaylistID / ParseSongID）
// ============================================================================

namespace {

// Go 的 followShortLink：补上协议头，请求一次拿最终 URL；打不开返回空串
String follow_short_link(const String &u)
{
    String url = u;
    if (!url.startsWith("http://") && !url.startsWith("https://")) url = "https://" + url;
    return http_resolve_url(url);
}

// 在 s 里找 needle，从它后面取第一段连续的数字（Go 正则里的 (\d+)）。找不到返回空串
String digits_after(const String &s, const String &needle, int from = 0)
{
    const int p = s.indexOf(needle, from);
    if (p < 0) return String();
    int i = p + (int)needle.length();
    while (i < (int)s.length() && (s[i] == ' ' || s[i] == '=' || s[i] == '/' || s[i] == '?')) i++;
    String d;
    while (i < (int)s.length() && s[i] >= '0' && s[i] <= '9') d += s[i++];
    return d;
}

// 取 needle 后面第一段 8~20 位字母数字（QQ 的 songmid）
String alnum_after(const String &s, const String &needle)
{
    const int p = s.indexOf(needle);
    if (p < 0) return String();
    int i = p + (int)needle.length();
    String d;
    while (i < (int)s.length() && d.length() < 20) {
        const char c = s[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!ok) break;
        d += c;
        i++;
    }
    return (d.length() >= 8) ? d : String();
}

bool is_alnum_8_20(const String &s)
{
    if (s.length() < 8 || s.length() > 20) return false;
    for (size_t i = 0; i < s.length(); i++) {
        const char c = s[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!ok) return false;
    }
    return true;
}

// 酷狗单曲 id：32 位 hex，可带 _<albumid>
bool is_kugou_hash(const String &s)
{
    if (s.length() != 32) return false;
    for (size_t i = 0; i < 32; i++) {
        const char c = s[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

bool is_kugou_song_id(const String &s)
{
    const int u = s.indexOf('_');
    if (u < 0) return is_kugou_hash(s);
    if (!is_kugou_hash(s.substring(0, u))) return false;
    const String album = s.substring(u + 1);
    return album.length() && digits_only(album).length() > 0;
}

String netease_parse_id(const String &raw, bool song)
{
    String s = raw;
    if (digits_only(s).length()) return s;
    // 短链 163cn.tv/xxx：先跟随跳转拿到真实地址
    int p = s.indexOf("163cn.tv/");
    if (p >= 0) {
        int b = p;
        while (b > 0 && !(s[b - 1] == ' ' || s[b - 1] == '/' || s[b - 1] == '"')) b--;
        int e = p + 9;
        while (e < (int)s.length() && s[e] != ' ' && s[e] != '"' && s[e] != '<' && s[e] != '\'') e++;
        const String url = follow_short_link(s.substring(b, e));
        if (url.length()) s = url;
    }
    // playlist?...id=123 / song?...id=123（中间不能跨过 #）
    const String key = song ? "song?" : "playlist?";
    int q = s.indexOf(key);
    if (q < 0) return s;
    int hash = s.indexOf('#', q);
    if (hash < 0) hash = (int)s.length();
    const String id = digits_after(s, "id=", q);
    // id= 必须出现在 # 之前
    const int idp = s.indexOf("id=", q);
    if (id.length() && idp >= 0 && idp < hash) return id;
    return s;
}

String qq_parse_id(const String &raw, bool song)
{
    String s = raw;
    // 短链 c6.y.qq.com/xxx
    int p = s.indexOf("c6.y.qq.com/");
    if (p >= 0) {
        int b = p;
        while (b > 0 && !(s[b - 1] == ' ' || s[b - 1] == '/' || s[b - 1] == '"')) b--;
        if (b >= 7 && s.substring(b - 7, b) == "http://") b -= 7;
        else if (b >= 8 && s.substring(b - 8, b) == "https://") b -= 8;
        int e = p + 12;
        while (e < (int)s.length() && s[e] != ' ' && s[e] != '"' && s[e] != '<' && s[e] != '\'') e++;
        const String url = follow_short_link(s.substring(b, e));
        if (url.length()) s = url;
    }
    if (song) {
        String m = alnum_after(s, "songDetail/");
        if (m.length()) return m;
        m = alnum_after(s, "songmid=");
        if (m.length()) return m;
        return s;
    }
    String id = digits_after(s, "playlist/");
    if (id.length()) return id;
    id = digits_after(s, "disstid=");
    if (id.length()) return id;
    // taoge.html?...id=123
    const int t = s.indexOf("taoge.html");
    if (t >= 0) {
        int hash = s.indexOf('#', t);
        if (hash < 0) hash = (int)s.length();
        const String d = digits_after(s, "id=", t);
        const int idp = s.indexOf("id=", t);
        if (d.length() && idp >= 0 && idp < hash) return d;
    }
    return s;
}

String kugou_parse_id(const String &raw, bool song)
{
    String s = raw;
    if (song) {
        if (is_kugou_song_id(s)) return s;
        const int i = s.indexOf("hash=");
        if (i >= 0) {
            String rest = s.substring(i + 5);
            // 到 & 或 # 为止，取先出现的那个
            int stop = (int)rest.length();
            const int amp = rest.indexOf('&'), hash = rest.indexOf('#');
            if (amp >= 0 && amp < stop) stop = amp;
            if (hash >= 0 && hash < stop) stop = hash;
            rest = appstr::trim(rest.substring(0, stop));
            if (is_kugou_song_id(rest)) return rest;
        }
        return s;
    }
    if (digits_only(s).length()) return s;
    String id = digits_after(s, "special/single/");
    if (id.length()) return id;
    id = digits_after(s, "specialid=");
    if (id.length()) return id;
    return s;
}

// Go 的 mergeCookie：原有顺序保留，updates 里有的换值，没有的新名字按字母序追加
String merge_cookie(const String &original, const std::map<String, String> &updates)
{
    std::vector<String> names;
    std::vector<String> parts;
    int start = 0;
    while (start <= (int)original.length()) {
        const int semi = original.indexOf(';', start);
        String part = (semi < 0) ? original.substring(start) : original.substring(start, semi);
        part = appstr::trim(part);
        const int eq = part.indexOf('=');
        if (eq > 0) {
            const String name = appstr::trim(part.substring(0, eq));
            bool seen = false;
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == name) seen = true;
            }
            if (name.length() && !seen) {
                names.push_back(name);
                const auto it = updates.find(name);
                parts.push_back(it != updates.end() ? name + "=" + it->second : part);
            }
        }
        if (semi < 0) break;
        start = semi + 1;
    }
    for (auto it = updates.begin(); it != updates.end(); ++it) {
        bool seen = false;
        for (size_t i = 0; i < names.size(); i++) {
            if (names[i] == it->first) seen = true;
        }
        if (!seen) parts.push_back(it->first + "=" + it->second);
    }
    String out;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) out += "; ";
        out += parts[i];
    }
    return out;
}

const char *kWyyRefreshApi = "https://interface.music.163.com/eapi/login/token/refresh";
const char *kWyyRefreshPath = "/api/login/token/refresh";

}  // namespace

String music_parse_id(const char *kind, const String &raw)
{
    String s = appstr::trim(raw);
    if (!s.length()) return s;
    // 本地路径原样返回（player 自己会扫目录）
    if (s[0] == '/' || s.startsWith("./") || s.startsWith("../")) return s;

    const bool song = kind && !strcmp(kind, "song");
    const String api = music_api();
    if (api == "qq") return qq_parse_id(s, song);
    if (api == "kugou") return kugou_parse_id(s, song);
    return netease_parse_id(s, song);
}

bool music_refresh_cookie(String *err)
{
    err->clear();
    if (!music_is_netease(music_api())) {
        *err = "非网易云平台";
        return false;
    }
    const String original = appstr::trim(cfg_cookie());
    if (!original.length()) {
        *err = "没有可刷新的Cookie";
        return false;
    }
    String params;
    if (!wyy_eapi_sign(kWyyRefreshPath, "{}", &params)) {
        *err = "加密刷新请求失败";
        return false;
    }
    const String form = "params=" + url_encode(params);
    const String extra = "Referer: https://music.163.com/\r\n"
                         "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n";
    String resp;
    std::vector<String> set_cookies;
    if (!http_post_collect_cookies(kWyyRefreshApi, original + kWyyClientCookieExt, extra, form,
                                   "application/x-www-form-urlencoded", &resp, &set_cookies)) {
        *err = "请求刷新接口出错";
        return false;
    }
    if (js_num(resp.c_str(), "code") != 200) {
        *err = "刷新接口返回异常: " + js_get(resp.c_str(), "code");
        return false;
    }
    std::map<String, String> updates;
    for (size_t i = 0; i < set_cookies.size(); i++) {
        const int eq = set_cookies[i].indexOf('=');
        if (eq > 0) updates[set_cookies[i].substring(0, eq)] = set_cookies[i].substring(eq + 1);
    }
    if (updates.empty()) {
        *err = "刷新接口没有返回可用Cookie";
        return false;
    }

    const String merged = merge_cookie(original, updates);
    if (merged == original) {
        ALOG("music", "Cookie刷新成功，内容未变化");
        return true;
    }
    {
        CfgLock lk;
        g_cfg.cookie = merged;
    }
    cfg_save();
    ALOG("music", "Cookie刷新成功，已写回配置");
    return true;
}

void music_start_cookie_refresh()
{
    // 网易云才有登录态可刷；没填 cookie 就不用起任务
    if (!music_is_netease(music_api()) || !cfg_cookie().length()) return;
    xTaskCreatePinnedToCore(
        [](void *p) {
            (void)p;
            String err;
            if (!music_refresh_cookie(&err)) ALOG("music", "Cookie刷新失败: %s", err.c_str());
            vTaskDelete(nullptr);
        },
        "cookie_refresh", 8192, nullptr, 3, nullptr, 0);
}
