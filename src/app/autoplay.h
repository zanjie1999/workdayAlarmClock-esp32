// autoplay.h -- 闹钟自动选曲 + 本地目录歌单扫描
#pragma once

#include <Arduino.h>

#include "player.h"

// 闹钟响时的播放列表（对应 Go 的 PlayAlarm，这里偏向"断网也要立刻响"）：
//   配置是 URL   -> 直接放
//   有本地缓存   -> 只放 <savePath>/<id>.mp3（断网也能响）
//   没有缓存     -> 走当前平台取歌单/地址，随机且避开最近 50 首
//   配置是私人FM -> 无限列表，跳过去重/重置，只记录已播放
// loop_fallback = true 表示整张列表都放不了，退化成单曲循环本地文件。
// names 与 out 同下标对应（接口自带歌名的那些），对不上的位置是空串。
bool autoplay_alarm_build(SongList *out, std::vector<String> *names, bool *loop_fallback, String *label,
                          const String &pid, bool fm);

// 扫描目录下所有 .mp3（递归，最多 3 层，上限 300 个），按路径排序
int autoplay_scan_dir(const String &dir, SongList *out);
