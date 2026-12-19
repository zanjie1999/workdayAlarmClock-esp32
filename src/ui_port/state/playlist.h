/**
 * playlist.h -- 待播放列表的状态机（协议侧）
 *
 * 与 Go 通过管道同步（见 docs/protocol.md）：
 *   发：qlist <rev> <start> / qjump <rev> <index>
 *   收：QLIST <rev> <first> <total> / QITEM <index> <name> / QEND <rev> /
 *       QJUMP OK|FAIL <rev> <first> <total>
 *
 * 按绝对下标累积所有已加载的行（与 Android PlayQueueStore 一致）；
 * 这里只维护数据，不碰任何 LVGL 控件，UI 由页面定时器按 version 刷新。
 */
#ifndef WAC_PLAYLIST_H
#define WAC_PLAYLIST_H

#ifdef __cplusplus
extern "C" {
#endif

#include "../wac.h"

#define PL_PAGE 15 /* 每页固定 15 条（与 Go 的 QueuePageSize 一致） */

/* 清空状态（上电） */
void playlist_init(void);

/* 页面可见性：只在列表可见时请求（进入/离开成对调用） */
void playlist_view_enter(void);
void playlist_view_leave(void);

/* 每 200ms 左右由 UI 定时器调一次（切歌防抖重拉、Go 重启后恢复） */
void playlist_tick(void);

/* 滚到列表底部 / 正在看的那页末尾没有更多已加载行时拉下一页 */
void playlist_request_append(void);

/* 点了绝对下标为 index 的一行 */
void playlist_jump(int index);

/* stdout 收到的行 */
void playlist_on_qlist(int rev, int first, int total);
void playlist_on_qitem(int index, const char *name);
void playlist_on_qend(int rev);
void playlist_on_qjump(bool ok, int rev, int first, int total);

/* 媒体事件（ECHO/PLAY/SONGID/STOP）：列表可见时防抖重拉一次 */
void playlist_mark_stale(void);

/* Go 子进程退出/重启：丢掉在途请求与已加载行，等新进程起来再重拉 */
void playlist_on_go_reset(void);

/* ---- 给 UI 读的状态 ---- */
int         playlist_version(void); /* 数据一改就 +1 */
int         playlist_reset_seq(void); /* 整表清空（换 rev / Go 重启）时 +1（视图回顶部） */
int         playlist_rev(void);
int         playlist_first(void);
int         playlist_total(void);
int         playlist_count(void); /* 已加载行数（无上限） */
int         playlist_index_at(int slot); /* 第 slot 行的绝对下标 */
const char *playlist_name_at(int slot);  /* 第 slot 行的歌名 */
bool        playlist_has_more(void); /* 最后一行的下标 + 1 < total */
bool        playlist_loading(void); /* 有 qlist 在途（无行时 UI 显示加载中） */

#ifdef __cplusplus
}
#endif

#endif /* WAC_PLAYLIST_H */
