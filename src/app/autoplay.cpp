// autoplay.cpp -- 闹钟自动选曲
//
// 策略（对应 Go player.PlayAlarm，但更偏向"断网也要立刻响"）：
//   1. nePlayListId 是 URL          -> 直接放
//   2. 本地有歌单缓存 + 对应 mp3     -> 不联网，直接随机播缓存（最先尝试）
//   3. 没有缓存                     -> 走网易云取歌单/地址，随机且避开最近 50 首
//   "不重复"用配置里的 nePlayed（最近 50 首），都放过了就重置再来一轮。
//   全放不了时退到 /music 下的任意 mp3，单曲循环，保证闹钟一定会响。
#include "autoplay.h"

#include <LittleFS.h>
#include <algorithm>
#include <vector>

#include "app_common.h"
#include "app_config.h"
#include "app_music.h"
#include "app_net.h"

#define SCAN_LIMIT 300

static void scan_rec(File &dir, std::vector<String> *out, int depth)
{
    while ((int)out->size() < SCAN_LIMIT) {
        File f = dir.openNextFile();
        if (!f) break;
        String name = f.name();
        if (!name.startsWith("/")) name = "/" + name;
        if (f.isDirectory()) {
            if (depth < 3) scan_rec(f, out, depth + 1);
        } else {
            String low = name;
            low.toLowerCase();
            if (low.endsWith(".mp3")) out->push_back(name);
        }
        f.close();
    }
}

int autoplay_scan_dir(const String &dir_in, SongList *out)
{
    String dir = dir_in;
    while (dir.startsWith("./")) dir = dir.substring(2);
    if (dir.isEmpty() || dir == ".") dir = "/";
    if (!dir.startsWith("/")) dir = "/" + dir;
    if (dir.length() > 1 && dir.endsWith("/")) dir.remove(dir.length() - 1);

    // 直接指到一个文件也认
    File probe = LittleFS.open(dir, "r");
    if (probe && !probe.isDirectory()) {
        probe.close();
        String low = dir;
        low.toLowerCase();
        if (low.endsWith(".mp3")) out->push(dir);
        ALOG("autoplay", "单文件歌单: %s", dir.c_str());
        return out->n;
    }
    if (probe) probe.close();

    File root = LittleFS.open(dir);
    if (!root || !root.isDirectory()) {
        ALOG("autoplay", "目录打不开: %s", dir.c_str());
        if (root) root.close();
        return 0;
    }

    std::vector<String> all;
    scan_rec(root, &all, 0);
    root.close();

    if (all.size() > 1) std::sort(all.begin(), all.end());
    for (size_t i = 0; i < all.size(); i++) out->push(all[i]);
    ALOG("autoplay", "扫描 %s：%u 个 mp3", dir.c_str(), (unsigned)all.size());
    return (int)all.size();
}

// 歌单里的 id 换成对应的缓存文件，只有真存在缓存才收。
// savePath 为空时整个函数是 no-op（对齐 Go：没设缓存目录就没有本地缓存可选）
static void build_cached(const std::vector<String> &ids, bool ignore_played, SongList *out,
                         std::vector<String> *names, const std::vector<String> &src_names)
{
    for (size_t i = 0; i < ids.size(); i++) {
        const String &id = ids[i];
        if (!ignore_played && cfg_was_played(id)) continue;
        const String p = music_song_cache_path(id);
        if (p.length() && LittleFS.exists(p)) {
            out->push(p);
            names->push_back(i < src_names.size() ? src_names[i] : String());
        }
    }
}

static void build_remote(const std::vector<String> &ids, bool ignore_played, SongList *out,
                         std::vector<String> *names, const std::vector<String> &src_names)
{
    for (size_t i = 0; i < ids.size(); i++) {
        if (ignore_played || !cfg_was_played(ids[i])) {
            out->push(ids[i]);
            names->push_back(i < src_names.size() ? src_names[i] : String());
        }
    }
}

// 同步打乱 id 和名字
static void shuffle_both(SongList *ids, std::vector<String> *names)
{
    for (int i = ids->n - 1; i > 0; i--) {
        const int j = (int)(esp_random() % (uint32_t)(i + 1));
        char *t = ids->v[i];
        ids->v[i] = ids->v[j];
        ids->v[j] = t;
        if ((int)names->size() == ids->n) std::swap((*names)[i], (*names)[j]);
    }
}

bool autoplay_alarm_build(SongList *out, std::vector<String> *names, bool *loop_fallback, String *label,
                          const String &pid, bool fm)
{
    *loop_fallback = false;
    label->clear();
    names->clear();

    // 1) 直接配了个 URL
    if (pid.startsWith("http")) {
        out->push(pid);
        names->push_back(String());
        *label = pid;
        return out->n > 0;
    }

    // 2) 配的是本地目录（Go 的 LocalPlayList）
    const bool local_pid = pid.startsWith("/") || pid.startsWith("./") || pid.startsWith("../");
    if (local_pid) {
        autoplay_scan_dir(pid, out);
        *label = pid;
        if (!out->empty()) {
            shuffle_both(out, names);
            return true;
        }
        ALOG("autoplay", "本地闹钟歌单为空，尝试 /music");
    }

    std::vector<String> ids;
    std::vector<String> src_names;
    String name;

    // 3) 私人FM：无限列表，不会放完，跳过去重/重置，只记录已播放
    if (!local_pid && !pid.isEmpty() && fm) {
        String err;
        if (music_fm_playlist(&ids, &src_names, &err) && !ids.empty()) {
            for (size_t i = 0; i < ids.size(); i++) out->push(ids[i]);
            *names = src_names;
            *label = "私人FM";
            // FM 的名字是接口自带的，跟着一起打乱就能直接显示
            shuffle_both(out, names);
            ALOG("autoplay", "闹钟用私人FM %d 首", out->n);
            return true;
        }
        // 第一批都没拿到，走兜底（下面的 4）
        ALOG("autoplay", "私人FM取不到，改用本地音乐: %s", err.c_str());
        *loop_fallback = false;
    }

    // 3a) 没联网才退到本地歌单缓存；联网时优先走网络歌单（3b）
    if (!local_pid && !pid.isEmpty() && !fm && !net_connected()) {
        std::vector<String> cids;
        String cname;
        if (music_load_list_cache(pid, &cids) && !cids.empty()) {
            SongList cached;
            std::vector<String> cnames;
            build_cached(cids, false, &cached, &cnames, std::vector<String>());
            if (cached.empty()) build_cached(cids, true, &cached, &cnames, std::vector<String>());
            if (!cached.empty()) {
                shuffle_both(&cached, &cnames);
                out->swap(cached);
                *names = cnames;
                *label = cname.isEmpty() ? String("本地缓存") : cname;
                ALOG("autoplay", "闹钟用本地缓存 %d 首（未联网）", out->n);
                return true;
            }
        }
    }

    // 3b) 缓存里没有 mp3，才走网络
    if (!local_pid && !pid.isEmpty() && !fm) {
        ids.clear();
        src_names.clear();
        bool from_cache = false;
        if (music_playlist(pid, &ids, &src_names, &name, &from_cache) && !ids.empty()) {
            if (from_cache) src_names.clear();
            SongList cached;
            std::vector<String> cnames;
            build_cached(ids, false, &cached, &cnames, src_names);
            if (cached.empty()) build_cached(ids, true, &cached, &cnames, src_names);
            if (!cached.empty()) {
                shuffle_both(&cached, &cnames);
                out->swap(cached);
                *names = cnames;
                *label = name;
                ALOG("autoplay", "闹钟用本地缓存 %d 首", out->n);
                return true;
            }

            SongList remote;
            std::vector<String> rnames;
            build_remote(ids, false, &remote, &rnames, src_names);
            if (remote.empty()) build_remote(ids, true, &remote, &rnames, src_names);
            if (!remote.empty()) {
                shuffle_both(&remote, &rnames);
                out->swap(remote);
                *names = rnames;
                *label = name;
                ALOG("autoplay", "闹钟用在线曲目 %d 首（无本地缓存）", out->n);
                // 万一每首都取不到地址，后面还垫一个兜底文件（同 Go 的 music.mp3 垫底）
                const String fb = cfg_music_fallback_path();
                if (fb.length()) {
                    out->push(fb);
                    names->push_back(String());
                }
                return true;
            }
        } else {
            ALOG("autoplay", "歌单 %s 取不到，改用本地音乐", pid.c_str());
        }
    }

    // 4) 兜底：/music 下任意 mp3，单曲循环
    out->clear();
    names->clear();
    autoplay_scan_dir("/music", out);
    if (out->empty()) return false;

    shuffle_both(out, names);
    String first = out->at(0);
    out->clear();
    out->push(first);
    names->clear();
    names->push_back(String());
    *loop_fallback = true;
    *label = "本地兜底";
    ALOG("autoplay", "闹钟没有可用歌单，单曲循环 %s", first.c_str());
    return true;
}
