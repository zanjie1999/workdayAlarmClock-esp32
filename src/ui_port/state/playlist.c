/**
 * playlist.c -- 待播放列表状态机（管道侧，不碰 LVGL 控件）
 *
 * 与 Android 侧 PlayQueueStore 同语义，简单直接：
 *   - 所有已加载的行按绝对下标排序保存（动态数组，不设窗口上限）；
 *   - QLIST 头只更新 rev/first/total，并剪掉 index < first 的行；
 *     rev 变化（换歌单/搜索/清空）才清空全部；
 *   - QITEM 按 index upsert（同下标覆盖、其他行保留）；
 *   - QEND 解除单飞 loading；
 *   - QJUMP 只按回执头校正并剪枝，不重拉、不清空；
 *   - 只有在列表滚到底部时才拉下一页，不提前预加载。
 */
#include "playlist.h"

#include <stdlib.h>

#define PL_NAME 120 /* 单条歌名上限（UTF-8 字节，按字符边界截断） */

typedef struct {
    int  idx; /* 当前 rev 内的绝对下标 */
    char name[PL_NAME];
} pl_item_t;

typedef struct {
    int rev;
    int first;
    int total;

    bool ever;    /* 拿到过权威状态 */
    bool stale;   /* 媒体事件后需要重拉 */
    int  visible; /* 当前可见的列表视图数 */

    /* 在途 qlist（单飞） */
    bool awaiting;
    bool drop_reply; /* 被 qjump 抢先，丢弃这次回复直到 QEND */
    bool pending_refresh;

    /* 本次回复的头与页 */
    bool h_got;
    int  h_rev, h_first, h_total;
    int  pg_n;
    int  pg_idx[PL_PAGE];
    char pg_name[PL_PAGE][PL_NAME];

    uint32_t refresh_due;
    uint32_t ignore_events_until;

    int version;
    int reset_seq;

    /* 已加载行（按 idx 升序） */
    pl_item_t *items;
    int        n;
    int        cap;
} pl_state_t;

static pl_state_t s;

static void bump(void)
{
    s.version++;
}

static void copy_name(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) src = "";

    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1;
        /* 别切在多字节字符中间：回退到 UTF-8 起始字节 */
        while (len > 0 && (((unsigned char)src[len]) & 0xC0) == 0x80) len--;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static bool ensure_cap(int need)
{
    if (need <= s.cap) return true;
    int        ncap = s.cap ? s.cap * 2 : 32;
    if (ncap < need) ncap = need;
    pl_item_t *p = (pl_item_t *)realloc(s.items, (size_t)ncap * sizeof(pl_item_t));
    if (!p) {
        WAC_LOG("playlist: out of memory (need %d)", ncap);
        return false;
    }
    s.items = p;
    s.cap   = ncap;
    return true;
}

static void clear_items(void)
{
    s.n = 0;
}

/* 剪掉 index < first 的行（与 Android pruneLocked 一致） */
static void prune_first(void)
{
    int pos = 0;
    while (pos < s.n && s.items[pos].idx < s.first) pos++;
    if (pos <= 0) return;

    if (pos < s.n) {
        memmove(s.items, s.items + pos, (size_t)(s.n - pos) * sizeof(pl_item_t));
    }
    s.n -= pos;
    bump();
}

/* 按绝对下标 upsert（调用方负责最后 bump） */
static void upsert_item(int idx, const char *name)
{
    int lo = 0, hi = s.n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (s.items[mid].idx < idx) lo = mid + 1;
        else hi = mid;
    }

    if (lo < s.n && s.items[lo].idx == idx) {
        copy_name(s.items[lo].name, PL_NAME, name);
        return;
    }

    if (!ensure_cap(s.n + 1)) return;
    if (lo < s.n) {
        memmove(s.items + lo + 1, s.items + lo, (size_t)(s.n - lo) * sizeof(pl_item_t));
    }
    s.items[lo].idx = idx;
    copy_name(s.items[lo].name, PL_NAME, name);
    s.n++;
}

static void send_qlist(int start)
{
    /* 先置位再发命令：模拟器里 mock 可能同步回灌，顺序反了会被覆盖 */
    s.awaiting        = true;
    s.drop_reply      = false;
    s.pending_refresh = false;
    s.h_got           = false;
    s.pg_n            = 0;

    if (start == 0) s.stale = false;

    wac_cmd("qlist %d %d", s.rev, start);
}

static void finish_qend(void)
{
    bool need = s.pending_refresh || s.stale;
    s.pending_refresh = false;

    if (need) {
        s.stale = true;
        if (s.visible <= 0) return; /* 留着 stale，下次展开再拉 */
        if (!g_state.go_alive) return;
        s.stale = false;
        send_qlist(0);
        return;
    }

    /* 清表之后（换 rev 等）还没有任何行：从 first 起拉一页 */
    if (s.visible > 0 && !s.awaiting && s.ever && s.n == 0 && playlist_has_more()) {
        send_qlist(s.first);
    }
}

/* ------------------------------------------------------------------ API */

void playlist_init(void)
{
    free(s.items);
    memset(&s, 0, sizeof(s));
}

bool playlist_has_more(void)
{
    if (!s.ever) return false;
    if (s.n > 0) return s.items[s.n - 1].idx + 1 < s.total;
    return s.first < s.total;
}

void playlist_view_enter(void)
{
    s.visible++;

    if (s.visible == 1) {
        s.refresh_due = 0;
        if (s.awaiting) {
            /* 请求已在途（例如先从播放页内联视图进来）：等它回来即可 */
        }
        else if (!s.ever || s.stale || s.pending_refresh) {
            if (g_state.go_alive) {
                s.stale           = false;
                s.pending_refresh = false;
                send_qlist(0);
            }
        }
        else if (s.n == 0 && playlist_has_more() && g_state.go_alive) {
            send_qlist(s.first);
        }
    }
}

void playlist_view_leave(void)
{
    if (s.visible > 0) s.visible--;
}

void playlist_request_append(void)
{
    if (s.visible <= 0 || s.awaiting || s.stale || s.pending_refresh) return;
    if (!s.ever || !playlist_has_more()) return;

    int start = (s.n > 0) ? (s.items[s.n - 1].idx + 1) : s.first;
    send_qlist(start);
}

void playlist_jump(int index)
{
    if (index < 0) return;
    wac_cmd("qjump %d %d", s.rev, index);
}

void playlist_tick(void)
{
    uint32_t now = wac_millis();

    if (s.visible > 0 && !s.awaiting && g_state.go_alive) {
        if ((s.stale || !s.ever) && s.refresh_due == 0) s.refresh_due = now + 20;
    }

    if (s.refresh_due && (int32_t)(now - s.refresh_due) >= 0) {
        s.refresh_due = 0;
        if (s.visible > 0) {
            if (s.awaiting) {
                s.pending_refresh = true;
            }
            else if (g_state.go_alive && (s.stale || s.pending_refresh || !s.ever)) {
                s.stale           = false;
                s.pending_refresh = false;
                send_qlist(0);
            }
        }
    }
}

void playlist_mark_stale(void)
{
    uint32_t now = wac_millis();
    if (s.ignore_events_until && (int32_t)(now - s.ignore_events_until) < 0) return;

    s.stale = true;
    if (s.visible > 0) {
        /* 切歌会连续来 ECHO/RESUME/SONGID，防抖合并成一次 */
        s.refresh_due = now + 120;
    }
}

void playlist_on_go_reset(void)
{
    s.awaiting        = false;
    s.drop_reply      = false;
    s.pending_refresh = false;
    s.h_got           = false;
    s.pg_n            = 0;
    s.ever            = false;
    s.stale           = true;
    s.rev             = 0;
    s.first           = 0;
    s.total           = 0;
    s.refresh_due     = 0;
    clear_items();
    s.reset_seq++;
    bump();
}

/* ------------------------------------------------------------ stdout 事件 */

void playlist_on_qlist(int rev, int first, int total)
{
    if (!s.awaiting || s.drop_reply) return;

    s.h_got   = true;
    s.h_rev   = rev;
    if (first < 0) first = 0;
    s.h_first = first;
    s.h_total = (total < 0) ? 0 : total;
}

void playlist_on_qitem(int index, const char *name)
{
    if (!s.awaiting || s.drop_reply || !s.h_got) return;
    if (s.pg_n >= PL_PAGE) return;
    if (index < 0) return;

    s.pg_idx[s.pg_n] = index;
    copy_name(s.pg_name[s.pg_n], PL_NAME, name ? name : "");
    s.pg_n++;
}

void playlist_on_qend(int rev)
{
    LV_UNUSED(rev);
    if (!s.awaiting) return;

    s.awaiting = false;

    if (s.drop_reply) {
        s.drop_reply = false;
        s.h_got      = false;
        s.pg_n       = 0;
        finish_qend();
        return;
    }

    if (!s.h_got) {
        s.pg_n = 0;
        finish_qend();
        return;
    }

    const int h_rev   = s.h_rev;
    const int h_first = s.h_first;
    const int h_total = s.h_total;
    s.h_got           = false;

    if (h_rev != s.rev) {
        /* 只有换版本才清空重来 */
        s.rev = h_rev;
        clear_items();
        s.reset_seq++;
    }

    s.first = h_first;
    s.total = h_total;
    s.ever  = true;

    prune_first();

    for (int k = 0; k < s.pg_n; k++) {
        int idx = s.pg_idx[k];
        if (idx < s.first || idx >= s.total) continue;
        upsert_item(idx, s.pg_name[k]);
    }
    s.pg_n = 0;
    bump();

    finish_qend();
}

void playlist_on_qjump(bool ok, int rev, int first, int total)
{
    uint32_t now = wac_millis();

    /* 跳转后 Go 会补发 ECHO/RESUME，别把它们又当成一次新切歌触发重拉 */
    s.ignore_events_until = now + 600;

    if (first < 0) first = 0;
    if (total < 0) total = 0;

    bool changed = (!ok) || rev != s.rev || first != s.first || total != s.total;
    if (!changed) return; /* 点的就是当前行，状态没变 */

    if (rev != s.rev) {
        s.rev = rev;
        clear_items();
        s.reset_seq++;
    }

    s.first = first;
    s.total = total;
    s.ever  = true;
    s.stale = false;
    s.refresh_due = 0;

    prune_first();
    bump();

    if (s.awaiting) {
        /* 途中的 qlist 回复可能基于旧状态：丢掉它，QEND 后再按需补 */
        s.drop_reply = true;
    }
    else if (s.visible > 0 && s.n == 0 && playlist_has_more() && g_state.go_alive) {
        send_qlist(s.first);
    }
}

/* ------------------------------------------------------------ UI 读取 */

int playlist_version(void) { return s.version; }
int playlist_reset_seq(void) { return s.reset_seq; }
int playlist_rev(void) { return s.rev; }
int playlist_first(void) { return s.first; }
int playlist_total(void) { return s.total; }
int playlist_count(void) { return s.n; }

int playlist_index_at(int slot)
{
    if (slot < 0 || slot >= s.n) return -1;
    return s.items[slot].idx;
}

const char *playlist_name_at(int slot)
{
    if (slot < 0 || slot >= s.n) return "";
    return s.items[slot].name;
}

bool playlist_loading(void) { return s.awaiting; }
