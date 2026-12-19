// player.h -- 本地播放器（对应 Go player/player.go）
//
// 线程模型：
//   UI 任务 --(player_xxx，只入队)--> ctrl 任务 --(曲目任务)--> stream 任务
//   stream 任务负责 HTTP/本地文件读取 + MP3 解码 + pcm_out_push，自己按实时速率节流。
//   ctrl 任务负责歌单/上一首/下一首/音量/闹钟状态机，所有网络请求（取地址、取歌名）
//   都在 ctrl 任务里做，stream 任务只管流式解码。
#pragma once

#include <Arduino.h>
#include <vector>

// 歌单：字符串放 PSRAM，几百首也不吃内部 RAM（对应要求里"歌单列表 ps_malloc"）
struct SongList {
    char **v = nullptr;
    int n = 0;
    int cap = 0;
    ~SongList() { clear(); if (v) { free(v); v = nullptr; cap = 0; } }
    bool push(const String &s);
    void clear();
    String at(int i) const;
    void remove_front(int k = 1);
    bool insert_front(const String &s);
    void shuffle();
    void swap(SongList &o);
    bool empty() const { return n == 0; }
};

void player_begin();

// 命令入口（都在任意任务里调，内部只入队）
void player_stop();
void player_pause();
void player_resume();
void player_set_paused_flag(bool paused);  // pause0 / pause1
void player_vol_up();
void player_vol_down();
void player_set_vol(int v);
void player_stop_in(float minutes);        // stop <分钟>

void player_next();
void player_prev();
void player_onkey();
// 连按 next 一次跳 n 首（Go 的 NextN）：中间 n-1 首直接弹出列表，不查地址不播放
void player_next_n(int n);
void player_play_url(const String &url);
void player_play_playlist(const String &id, bool random);
void player_play_music(const String &id);
// 前端解析好的歌曲 id 列表（对应 Go 的 PlayNeMusicList，/playmusiclist POST 用）
void player_play_music_list(const std::vector<String> &ids, const String &playlist_id, bool random);
// 搜索歌曲并播放：第一页结果整个当播放列表（Go 的 PlaySearch）。
// 同步执行（含网络请求），返回语义文案
String player_play_search(const String &keyword);
void player_play_alarm();

// ---- 待播放列表（Go 的 Queue* 系列，Android/LVGL 管道与浏览器 HTTP 共用）
// 列表对外下标是本版绝对下标：s.playlist[i] 的下标 = queue_base + i；
// queue_cur_idx 是当前正在播那首的绝对下标（从队列弹出来播的才有，否则 -1）。
// first = 当前播的那首（有的话），没在播就是第一首待播。行范围 [first, total)。
// 换歌单/搜索/清空/重排时 rev +1、下标归零。
struct PlayerQueueItem {
    int index;
    String id;
    String name;
};
struct PlayerQueueSnap {
    int rev = 0;
    int first = 0;
    int total = 0;
    std::vector<PlayerQueueItem> items;
};
int player_queue_rev();
int player_queue_first();
int player_queue_total();
int player_queue_cur_index();
// 取绝对下标从 start 开始、最多一页（15 条）的行；rev 对不上时忽略 start 回最新第一页。
// 缺的歌名当场批量查（只等一次接口）
PlayerQueueSnap player_queue_page(int rev, int page);
// 外壳管道用：从绝对下标 start 开始取一页（start<0 表示最新第一页），缺的名字查到后写回队列
PlayerQueueSnap player_queue_page_from(int start);
// 私人FM预读：当前是 FM 且剩余不足 2 首就取下一批追加到尾部
void player_queue_fm_prefetch();
// 点了待播放列表里绝对下标 index 的那一行：跳到这首。成功返回 true
bool player_queue_jump(int rev, int index);
// 当前播的是直链/单曲（不是从队列弹出来的）时，列表里不再把它当当前项
void player_queue_clear_current();
// 待播放列表是否是私人FM（无限续播）
bool player_is_fm();
// 清掉私人FM续播状态，切到普通播放（直接播 URL 等）时调用（Go 的 ClearFM）
void player_clear_fm();
// 外壳（UI）通过 app_bus 发 "qlist <rev> <start>" / "qjump <rev> <index>"，由这里处理，不走 ctrl 队列

// ---------------------------------------------------------------- 循环模式
// Go 版只有一个 bool LoopMode（true = 单曲循环，false = 顺序），这里按同一语义
// 展开成 4 档，0 是默认值，行为与改动前完全一致：
//   0 = 顺序（队列放完就停）  1 = 单曲循环（next 重播当前曲）
//   2 = 随机（每次从剩余队列随机取一首，复用 SongList::shuffle）
//   3 = 单次（本曲放完即停，用户手动 next 仍可前进）
#define PLAYER_LOOP_SEQUENTIAL 0
#define PLAYER_LOOP_SINGLE 1
#define PLAYER_LOOP_SHUFFLE 2
#define PLAYER_LOOP_ONCE 3

void player_set_loop_mode(int mode);  // 越界值按 0 处理

bool player_is_stop();
bool player_is_paused();
bool player_is_alarm();
String player_now_playing();
int player_vol();
uint32_t player_name_gen();        // 曲名代次：s.name 每次变化 +1（web 切歌接口等它）

// 最近一次 next/prev/playlist 操作的语义文案（对齐 Go Next()/Prev()/PlayNePlaylist
// 的返回值："上一首"/"随机播放列表"/"播放默认歌单<id>"/播放地址/歌单名/"停止播放"）。
// 每次变化代次 +1，web 端等代次变化再回页面。
String player_status_line();
uint32_t player_status_gen();

// ---------------------------------------------------------------- 只读状态（/status 用）
// 对应 Go 版 player 包导出的字段，取不到的返回空串/0。
String player_now_url();
String player_prev_url();
String player_now_id();
String player_playlist_id();       // 当前歌单 id
int player_playlist_count();       // 待播队列长度（对应 Go 的 len(PlayList)）
String player_playlist_at(int i);  // 待播队列第 i 项，越界返回空串
int player_stop_sec();             // 距定时停止还有几秒，0 = 没设定时停止
int player_loop_mode();            // 当前循环模式（见上）
uint32_t player_start_unix();      // 会话开始播放的 unix 时间戳，0 = 未播放

// 跳过 N 次闹钟（skipAlarm，语义同 Go：闹钟触发时先扣次数）
int player_skip_alarm();
void player_skip_alarm_add(int delta);  // delta<0 表示清零
uint32_t player_pos_ms_atomic();        // 已解码毫秒（原子读）：诊断解码速率
