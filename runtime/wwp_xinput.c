#include "wwp_runtime.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// XINPUT1_3.dll (#2 = XInputGetState) native gamepad bridge.
// Feeds Bluetooth / USB controller state directly to w2.exe's XInput polling.

typedef struct {
    pthread_mutex_t mu;
    bool connected;
    uint32_t packet_num;
    uint16_t buttons;
    uint8_t left_trigger;
    uint8_t right_trigger;
    int16_t thumb_lx;
    int16_t thumb_ly;
    int16_t thumb_rx;
    int16_t thumb_ry;
} WWPXInputState;

static WWPXInputState* ensure_xinput(WWPProcess* p) {
    if (p->xinput_state) return (WWPXInputState*)p->xinput_state;
    WWPXInputState* st = (WWPXInputState*)calloc(1, sizeof(WWPXInputState));
    pthread_mutex_init(&st->mu, NULL);
    p->xinput_state = st;
    return st;
}

void wwp_xinput_set_state(WWPProcess* p, bool connected, uint16_t buttons,
                          uint8_t lt, uint8_t rt, int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
    if (!p) return;
    WWPXInputState* st = ensure_xinput(p);
    pthread_mutex_lock(&st->mu);
    st->connected = connected;
    st->buttons = buttons;
    st->left_trigger = lt;
    st->right_trigger = rt;
    st->thumb_lx = lx;
    st->thumb_ly = ly;
    st->thumb_rx = rx;
    st->thumb_ry = ry;
    st->packet_num++;
    pthread_mutex_unlock(&st->mu);
}

bool wwp_xinput_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcmp(name, "ord_2") || !strcmp(name, "XInputGetState")) {
        uint32_t user_idx = wwp_arg(c, 0);
        uint32_t state_va = wwp_arg(c, 1);
        WWPXInputState* st = ensure_xinput(p);
        pthread_mutex_lock(&st->mu);
        bool conn = (user_idx == 0u) && st->connected;
        if (conn && state_va) {
            mem_wr32(c->mem, state_va + 0u, st->packet_num);
            mem_wr16(c->mem, state_va + 4u, st->buttons);
            mem_wr8(c->mem,  state_va + 6u, st->left_trigger);
            mem_wr8(c->mem,  state_va + 7u, st->right_trigger);
            mem_wr16(c->mem, state_va + 8u, (uint16_t)st->thumb_lx);
            mem_wr16(c->mem, state_va + 10u, (uint16_t)st->thumb_ly);
            mem_wr16(c->mem, state_va + 12u, (uint16_t)st->thumb_rx);
            mem_wr16(c->mem, state_va + 14u, (uint16_t)st->thumb_ry);
        }
        pthread_mutex_unlock(&st->mu);
        // ERROR_SUCCESS (0) if connected, else ERROR_DEVICE_NOT_CONNECTED (0x48f)
        wwp_ret(c, 2, conn ? 0u : 0x0000048fu);
        return true;
    }
    return false;
}
