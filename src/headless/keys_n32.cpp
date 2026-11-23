// keys_n32.cpp -- 无屏 S3 的按键：L/R/A/B 挂在 N32 协处理器上（与 One 硬件相同）
//
// 位定义（n32_link.h / keys_bridge.cpp 实测）：R=bit0 L=bit1 A=bit2 B=bit3，
// 置位=按下，四个键同在 0x00 的一个字节里，一次 n32_read_keys 全拿到。
// 语义对齐 C3 headless（keys_c3.cpp）：
//   L 短按音量减 / 长按上一首；R 短按音量加 / 长按下一首；
//   A 短按播放暂停（停止态=一键播） / 长按停止；B 预留（暂不响应）。
//   响铃例外：任何键直接 player_stop()（对齐 One 的响铃语义）。
// 读失败（UART 忙/超时）保持上次状态，不把"没读到"当"全松开"（keys_bridge 同款）。
// 时序沿用实测参数：30ms 去抖 / 600ms 长按 / 5s 卡键复位 / 20ms 轮询。
#include "keys_n32.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "../app/player.h"
#include "../n32_link.h"

namespace {

constexpr uint32_t POLL_MS = 20;
constexpr uint32_t DEBOUNCE_MS = 30;
constexpr uint32_t LONG_MS = 600;
constexpr uint32_t STUCK_MS = 5000;

enum { ACT_NONE = 0, ACT_VOLDOWN, ACT_VOLUP, ACT_PLAY };

struct N32Key {
    uint8_t bit;
    const char *name;
    uint8_t action;
    bool down;
    bool long_sent;
    uint32_t down_at;
    uint32_t up_at;
};

N32Key s_keys[] = {
    {N32_KEY_L, "vol-", ACT_VOLDOWN, false, false, 0, 0},
    {N32_KEY_R, "vol+", ACT_VOLUP, false, false, 0, 0},
    {N32_KEY_A, "play", ACT_PLAY, false, false, 0, 0},
    {N32_KEY_B, "b", ACT_NONE, false, false, 0, 0},  // 预留，暂不响应
};
constexpr int kKeys = sizeof(s_keys) / sizeof(s_keys[0]);

bool ringing(void) { return player_is_alarm(); }

void act_short(N32Key &k)
{
    Serial.printf("[keys] n32 %s short%s\n", k.name, ringing() ? " (ringing->stop)" : "");
    if (ringing()) {
        player_stop();
        return;
    }
    switch (k.action) {
        case ACT_VOLDOWN: player_vol_down(); break;
        case ACT_VOLUP: player_vol_up(); break;
        case ACT_PLAY:
            if (player_is_stop())
                player_onkey();  // 停止态一键播默认歌单
            else if (player_is_paused())
                player_resume();
            else
                player_pause();
            break;
        default: break;  // ACT_NONE（B 键）
    }
}

void act_long(N32Key &k)
{
    Serial.printf("[keys] n32 %s long%s\n", k.name, ringing() ? " (ringing->stop)" : "");
    if (ringing()) {
        player_stop();
        return;
    }
    switch (k.action) {
        case ACT_VOLDOWN: player_prev(); break;
        case ACT_VOLUP: player_next(); break;
        case ACT_PLAY: player_stop(); break;
        default: break;  // ACT_NONE（B 键）
    }
}

void poll_n32(void)
{
    uint8_t raw = 0;
    if (!n32_read_keys(&raw)) return;  // 读失败保持上次状态，别当"全松开"
    const uint32_t now = millis();
    for (int i = 0; i < kKeys; i++) {
        N32Key &k = s_keys[i];
        const bool pressed = (raw & k.bit) != 0;
        if (pressed && !k.down) {
            if (k.up_at && now - k.up_at < DEBOUNCE_MS) continue;
            k.down = true;
            k.long_sent = false;
            k.down_at = now;
            Serial.printf("[keys] n32 %s down (bit=0x%02x)\n", k.name, k.bit);
        } else if (!pressed && k.down) {
            k.down = false;
            k.up_at = now;
            Serial.printf("[keys] n32 %s up\n", k.name);
            if (!k.long_sent && now - k.down_at >= DEBOUNCE_MS) act_short(k);
        } else if (pressed && k.down) {
            if (!k.long_sent && now - k.down_at >= LONG_MS) {
                k.long_sent = true;
                act_long(k);
            }
            if (now - k.down_at > STUCK_MS) {  // 抬起丢失安全阀
                Serial.printf("[keys] n32 %s stuck, reset\n", k.name);
                k.down = false;
                k.long_sent = false;
                k.up_at = now;
            }
        }
    }
}

void keys_task(void *)
{
    for (;;) {
        poll_n32();
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

}  // namespace

void keys_s3_begin(void)
{
    xTaskCreatePinnedToCore(keys_task, "keys", 3072, nullptr, 3, nullptr, 1);
    Serial.println("[keys] 无屏 S3 按键任务启动（N32 0x00：L=音量减 R=音量加 A=播放暂停 B=预留）");
}
