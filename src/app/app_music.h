// app_music.h -- 音乐来源分发层（对应 Go 的 nemusic/source.go + nemusic.go）
//
// 三个平台（网易云 netease / QQ 音乐 qq / 酷狗 kugou）各实现一份"取歌单 / 取播放地址 /
// 搜歌名 / 搜索 / 收藏 / 私人FM"，播放器只面向这一层，按 g_cfg.musicApi 分发。
//
// 歌曲 id 的形态由各平台决定：网易云是数字串，QQ 是 songmid（字母数字），酷狗是
// "hash" 或 "hash_albumid"。待播放列表里存的就是这些 id。
// 本地路径 / 直链（/xxx、./xxx、http(s)://）不经过这里，播放器自己直接放。
#pragma once

#include <Arduino.h>
#include <map>
#include <vector>

// 一页待播放列表 / 批量查歌名固定 15 条（Go 的 nemusic.SongNameBatch）
const int kMusicSongNameBatch = 15;

// 私人FM：歌单 id 填这个就播私人FM（Go 的 fmPlaylistID，大小写与首尾空格不敏感）
bool music_is_fm_id(const String &id);

// 当前配置的音乐平台（"netease" / "qq" / "kugou"，未知值按 netease）
String music_api();

// ---- id 归一化（对应 Go nemusic.ParseID）
// 把分享链接或裸 id 归一化成平台 id；本地路径原样返回。
// kind："playlist" 或 "song"。网易云 / QQ 支持 163cn.tv、c6.y.qq.com 短链（会发请求跟随跳转）。
String music_parse_id(const char *kind, const String &raw);

// ---- 缓存文件名（对齐 Go 的 CacheBase / listCachePath / saveListCache）
// 歌曲缓存 <savePath>/<prefix><id>.mp3，歌单缓存 <savePath>/<prefix><id>.list。
// prefix：网易云 ""、QQ "qq_"、酷狗 "kg_"；id 里非 [0-9a-zA-Z_-] 的字符换成 _
String music_cache_base(const String &id);
String music_song_cache_path(const String &id);   // 没配缓存目录返回空串
String music_list_cache_path(const String &id);
void music_save_list_cache(const String &id, const std::vector<String> &ids);
bool music_load_list_cache(const String &id, std::vector<String> *ids);

// ---- 歌单（对应 Go nemusic.PlayList）
// 返回 false = 彻底拿不到歌单。ids 与 names 同下标一一对应，接口没给歌名的位置是空串。
// name 是歌单名。from_cache 表示用的是本地缓存（断网兜底）。
// id 是本地路径时由调用方（播放器）自己扫描目录，不进这里。
bool music_playlist(const String &id, std::vector<String> *ids, std::vector<String> *names,
                    String *name, bool *from_cache);

// ---- 播放地址（对应 Go nemusic.MusicUrl，含缓存）
// 缓存命中直接给本地路径；否则取在线地址，配了缓存目录就下载进缓存（失败回退在线地址）。
// dur_ms 非空时带回歌曲总时长（拿不到 = 0）。
bool music_url(const String &id, String *url, uint32_t *dur_ms = nullptr);

// ---- 歌名
// 单个查（优先缓存）。批量查一次最多 kMusicSongNameBatch 个，返回 id → "歌手 - 歌名"，
// 查不到的 id 不出现在结果里。内部有 200ms 最小间隔 + 串行化（避免拉爆接口）。
String music_song_name(const String &id);
String music_cached_song_name(const String &id);
std::map<String, String> music_song_names(const std::vector<String> &ids);

// ---- 搜索（对应 Go nemusic.SearchSongs）：第一页结果的 id 和歌名
bool music_search(const String &keyword, std::vector<String> *ids, std::vector<String> *names,
                  String *err);

// ---- 收藏：加进账号的默认收藏歌单（网易云"xx喜欢的音乐"，QQ/酷狗"我喜欢"）
bool music_like(const String &id, const String &name, String *err);

// ---- 私人FM：取一批（接口给几首就几首），目前只有网易云实现
bool music_fm_playlist(std::vector<String> *ids, std::vector<String> *names, String *err);

// ---- 登录态刷新（对应 Go nemusic.RefreshCookie）
// 网易云：用 eapi 请求 login/token/refresh，把返回的 Set-Cookie 合并回配置并保存。
// 没填 cookie 或请求失败时不动现有配置，只返回 false。
bool music_refresh_cookie(String *err);
// 启动后在后台跑一次 music_refresh_cookie（不阻塞启动；非网易云平台直接跳过）
void music_start_cookie_refresh();
