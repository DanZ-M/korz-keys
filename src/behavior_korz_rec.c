/*
 * korz recorder: records the keys the computer receives (keycode events) with their timing
 * into one of 9 memory slots kept in flash, and plays a slot back.
 *
 *   &mrec      arm: the next &mk <n> chooses the slot and starts recording. Again = cancel.
 *   &mk <n>    armed: record into slot n.   idle: play slot n if it holds a recording.
 *   &msave     finish the recording and write it to flash.
 *   &mabort    discard a recording / stop a playing one.
 *
 * Memory: one shared RAM buffer of CONFIG_KORZ_REC_MAX_EVENTS * 4 bytes (recording and
 * playing never happen together) and 9 lengths. Flash holds only the used part of each slot.
 * Slots are read back from flash when played; at boot only their lengths are noted.
 *
 * Event, 32 bits:  bit31 pressed | bit30 page (0 keyboard 0x07, 1 consumer 0x0C) |
 *                  bits 29..20 usage id | bits 19..12 modifiers | bits 11..0 time code.
 * Time code (time since the previous event): below 2048 it is the milliseconds; from 2048 up
 * it counts in steps of 64 ms (up to about 133 s).
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/keymap.h>
#include <korz/rec.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

ZMK_EVENT_IMPL(korz_rec_changed);

#if DT_HAS_COMPAT_STATUS_OKAY(korz_behavior_rec) || DT_HAS_COMPAT_STATUS_OKAY(korz_behavior_rec_slot)

#define SLOTS 9
#define MAXEV CONFIG_KORZ_REC_MAX_EVENTS
#define MAX_HELD 12

#define PAGE_KEYBOARD 0x07
#define PAGE_CONSUMER 0x0C

enum rec_state { ST_IDLE, ST_ARMED, ST_RECORDING, ST_SAVING, ST_LOADING, ST_PLAYING,
                 ST_DEL, ST_COPY, ST_PASTE, ST_BUSY };

static enum rec_state state;
static uint32_t buf[MAXEV];
static uint16_t count;       /* events in buf */
static uint16_t play_idx;
static int8_t sel = -1;
static int8_t clip = -1;     /* slot chosen with copy, -1 = none */
static int8_t op_a, op_b;    /* pending flash operation: 0 delete(a) 1 delete all 2 paste a->b */
static uint8_t op_kind;      /* slot being recorded / played */
static uint16_t slot_len[SLOTS];
static int64_t last_ts;
static bool have_ts;
static bool overflow;

static uint16_t held[MAX_HELD]; /* (page << 10) | usage id of keys pressed and not yet released */
static uint8_t nheld;

static K_MUTEX_DEFINE(lock);

/* ------------------------------------------------------------------ state for lights */

static void notify_fn(struct k_work *work) {
    ARG_UNUSED(work);
    struct korz_rec_changed ev = {.mode = KORZ_REC_MODE_IDLE, .sel = -1, .full = 0};

    k_mutex_lock(&lock, K_FOREVER);
    switch (state) {
    case ST_ARMED:
        ev.mode = KORZ_REC_MODE_REC_ARMED;
        break;
    case ST_RECORDING:
        ev.mode = KORZ_REC_MODE_RECORDING;
        ev.sel = sel;
        break;
    case ST_DEL:
        ev.mode = KORZ_REC_MODE_DEL_ARMED;
        break;
    case ST_COPY:
        ev.mode = KORZ_REC_MODE_COPY_ARMED;
        break;
    case ST_PASTE:
        ev.mode = KORZ_REC_MODE_PASTE_ARMED;
        ev.sel = clip;
        break;
    default:
        break;
    }
    for (int i = 0; i < SLOTS; i++) {
        if (slot_len[i] > 0) {
            ev.full |= BIT(i);
        }
    }
    k_mutex_unlock(&lock);
    raise_korz_rec_changed(ev);
}

static K_WORK_DELAYABLE_DEFINE(notify_work, notify_fn);

static void notify(void) {
    k_work_reschedule(&notify_work, K_MSEC(2));
}

static int notify_boot(void) {
    k_work_reschedule(&notify_work, K_SECONDS(4)); /* flash slots are known by then */
    return 0;
}

SYS_INIT(notify_boot, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* ------------------------------------------------------------------ event format */

#define EV_PRESSED(e) (((e) >> 31) & 1)
#define EV_PAGE(e) (((e) >> 30) & 1)
#define EV_ID(e) (((e) >> 20) & 0x3FF)
#define EV_MODS(e) (((e) >> 12) & 0xFF)
#define EV_TIME(e) ((e) & 0xFFF)

static uint32_t ev_make(bool pressed, uint8_t page, uint16_t id, uint8_t mods, uint16_t tcode) {
    return ((uint32_t)pressed << 31) | ((uint32_t)page << 30) | ((uint32_t)(id & 0x3FF) << 20) |
           ((uint32_t)mods << 12) | (tcode & 0xFFF);
}

static uint16_t ms_to_code(int64_t ms) {
    int64_t cap = (int64_t)CONFIG_KORZ_REC_MAX_GAP_S * 1000;

    if (ms < 0) {
        ms = 0;
    }
    if (ms > cap) {
        ms = cap;
    }
    if (ms < 2048) {
        return (uint16_t)ms;
    }
    int64_t c = (ms - 2048 + 32) / 64;
    if (c > 2047) {
        c = 2047;
    }
    return (uint16_t)(2048 + c);
}

static uint32_t code_to_ms(uint16_t code) {
    return code < 2048 ? code : 2048 + (uint32_t)(code - 2048) * 64;
}

/* ------------------------------------------------------------------ held keys */

static void held_add(uint16_t key) {
    for (int i = 0; i < nheld; i++) {
        if (held[i] == key) {
            return;
        }
    }
    if (nheld < MAX_HELD) {
        held[nheld++] = key;
    }
}

static bool held_remove(uint16_t key) {
    for (int i = 0; i < nheld; i++) {
        if (held[i] == key) {
            held[i] = held[--nheld];
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ recording */

static void record_event(const struct zmk_keycode_state_changed *ev) {
    uint8_t page;

    if (ev->usage_page == PAGE_KEYBOARD) {
        page = 0;
    } else if (ev->usage_page == PAGE_CONSUMER) {
        page = 1;
    } else {
        return;
    }
    if (ev->keycode > 0x3FF) {
        return;
    }

    uint16_t key = ((uint16_t)page << 10) | (uint16_t)ev->keycode;
    uint8_t mods = ev->implicit_modifiers | ev->explicit_modifiers;
    uint16_t tcode = have_ts ? ms_to_code(ev->timestamp - last_ts) : 0;

    if (ev->state) {
        /* keep room for the releases of the keys still down */
        if (count + nheld + 2 > MAXEV) {
            if (!overflow) {
                overflow = true;
                LOG_WRN("korz-rec: slot full, the rest is not recorded");
            }
            return;
        }
        held_add(key);
    } else if (!held_remove(key)) {
        return; /* released a key that was pressed before the recording started */
    }

    LOG_INF("korz-rec: %s page %d key 0x%x after %d ms", ev->state ? "down" : "up", page,
            ev->keycode, (int)code_to_ms(tcode));
    buf[count++] = ev_make(ev->state, page, ev->keycode, mods, tcode);
    last_ts = ev->timestamp;
    have_ts = true;
}

static int rec_keycode_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    k_mutex_lock(&lock, K_FOREVER);
    if (state == ST_RECORDING) {
        record_event(ev);
    }
    k_mutex_unlock(&lock);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(korz_rec, rec_keycode_listener);
ZMK_SUBSCRIPTION(korz_rec, zmk_keycode_state_changed);

/* ------------------------------------------------------------------ flash */

static void slot_name(char *out, int slot) {
    strcpy(out, "korz_rec/");
    out[9] = '0' + slot;
    out[10] = '\0';
}

static int rec_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    ARG_UNUSED(read_cb);
    ARG_UNUSED(cb_arg);

    if (name[0] >= '0' && name[0] < '0' + SLOTS && name[1] == '\0') {
        slot_len[name[0] - '0'] = len / 4;
    }
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(korz_rec, "korz_rec", NULL, rec_set, NULL, NULL);

static int load_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
                   void *param) {
    int want = *(int *)param;
    const char *k = strrchr(key, '/');

    k = k ? k + 1 : key;
    if (k[0] != '0' + want || k[1] != '\0') {
        return 0;
    }
    size_t n = len < sizeof(buf) ? len : sizeof(buf);
    ssize_t r = read_cb(cb_arg, buf, n);
    count = r > 0 ? (uint16_t)(r / 4) : 0;
    return 0;
}

static void save_fn(struct k_work *work) {
    ARG_UNUSED(work);
    char name[16];

    k_mutex_lock(&lock, K_FOREVER);
    slot_name(name, sel);
    int ret = settings_save_one(name, buf, (size_t)count * 4);
    if (ret < 0) {
        LOG_ERR("korz-rec: saving slot %d failed (%d)", sel, ret);
    } else {
        slot_len[sel] = count;
        LOG_INF("korz-rec: saved slot %d, %d events", sel, count);
    }
    state = ST_IDLE;
    notify();
    k_mutex_unlock(&lock);
}

static K_WORK_DEFINE(save_work, save_fn);

static void op_fn(struct k_work *work) {
    ARG_UNUSED(work);
    char name[16];

    k_mutex_lock(&lock, K_FOREVER);
    if (op_kind == 0 || op_kind == 1) {
        for (int i = 0; i < SLOTS; i++) {
            if ((op_kind == 1 || i == op_a) && slot_len[i] > 0) {
                slot_name(name, i);
                int ret = settings_delete(name);
                if (ret < 0) {
                    LOG_ERR("korz-rec: deleting slot %d failed (%d)", i, ret);
                } else {
                    slot_len[i] = 0;
                    if (clip == i) {
                        clip = -1;
                    }
                    LOG_INF("korz-rec: deleted slot %d", i);
                }
            }
        }
    } else {
        int want = op_a;
        count = 0;
        settings_load_subtree_direct("korz_rec", load_cb, &want);
        if (count == 0) {
            LOG_WRN("korz-rec: slot %d could not be read", op_a);
        } else {
            slot_name(name, op_b);
            int ret = settings_save_one(name, buf, (size_t)count * 4);
            if (ret < 0) {
                LOG_ERR("korz-rec: pasting into slot %d failed (%d)", op_b, ret);
            } else {
                slot_len[op_b] = count;
                LOG_INF("korz-rec: copied slot %d to slot %d, %d events", op_a, op_b, count);
            }
        }
    }
    state = ST_IDLE;
    notify();
    k_mutex_unlock(&lock);
}

static K_WORK_DEFINE(op_work, op_fn);

/* ------------------------------------------------------------------ playing */

static void play_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(play_work, play_fn);

static void play_release_all(void) {
    while (nheld > 0) {
        uint16_t key = held[--nheld];
        raise_zmk_keycode_state_changed_from_encoded(
            ((uint32_t)(key >> 10) ? PAGE_CONSUMER : PAGE_KEYBOARD) << 16 | (key & 0x3FF), false,
            k_uptime_get());
    }
}

static void play_stop(void) {
    k_work_cancel_delayable(&play_work);
    play_release_all();
    state = ST_IDLE;
}

static void play_fn(struct k_work *work) {
    ARG_UNUSED(work);

    k_mutex_lock(&lock, K_FOREVER);

    if (state == ST_LOADING) {
        int want = sel;
        count = 0;
        settings_load_subtree_direct("korz_rec", load_cb, &want);
        if (count == 0) {
            LOG_WRN("korz-rec: slot %d could not be read", sel);
            state = ST_IDLE;
            k_mutex_unlock(&lock);
            return;
        }
        play_idx = 0;
        nheld = 0;
        state = ST_PLAYING;
        LOG_INF("korz-rec: playing slot %d, %d events", sel, count);
    }

    if (state != ST_PLAYING) {
        k_mutex_unlock(&lock);
        return;
    }

    while (play_idx < count) {
        uint32_t e = buf[play_idx];
        uint8_t page = EV_PAGE(e) ? PAGE_CONSUMER : PAGE_KEYBOARD;
        uint16_t key = ((uint16_t)EV_PAGE(e) << 10) | EV_ID(e);
        uint32_t encoded = ((uint32_t)EV_MODS(e) << 24) | ((uint32_t)page << 16) | EV_ID(e);

        if (EV_PRESSED(e)) {
            held_add(key);
        } else {
            held_remove(key);
        }
        raise_zmk_keycode_state_changed_from_encoded(encoded, EV_PRESSED(e), k_uptime_get());
        play_idx++;

        if (play_idx < count) {
            uint32_t wait = code_to_ms(EV_TIME(buf[play_idx]));
            if (wait > 0) {
                k_work_schedule(&play_work, K_MSEC(wait));
                k_mutex_unlock(&lock);
                return;
            }
        }
    }

    play_release_all();
    state = ST_IDLE;
    LOG_INF("korz-rec: done");
    k_mutex_unlock(&lock);
}

/* ------------------------------------------------------------------ key actions */

static void do_del(void) {
    if (state == ST_IDLE) {
        state = ST_DEL;
        LOG_INF("korz-rec: delete armed, choose a memory key");
    } else if (state == ST_DEL) {
        state = ST_IDLE;
        LOG_INF("korz-rec: cancelled");
    }
}

static void do_delall(void) {
    if (state != ST_IDLE) {
        return;
    }
    op_kind = 1;
    state = ST_BUSY;
    k_work_submit(&op_work);
}

static void do_copy(void) {
    if (state == ST_IDLE) {
        state = ST_COPY;
        LOG_INF("korz-rec: copy armed, choose the source slot");
    } else if (state == ST_COPY) {
        state = ST_IDLE;
        LOG_INF("korz-rec: cancelled");
    }
}

static void do_paste(void) {
    if (state == ST_IDLE) {
        if (clip < 0) {
            LOG_INF("korz-rec: nothing copied");
            return;
        }
        state = ST_PASTE;
        LOG_INF("korz-rec: paste armed, choose the target slot");
    } else if (state == ST_PASTE) {
        state = ST_IDLE;
        LOG_INF("korz-rec: cancelled");
    }
}

static void do_rec(void) {
    if (state == ST_IDLE) {
        state = ST_ARMED;
        LOG_INF("korz-rec: armed, choose a memory key");
    } else if (state == ST_ARMED) {
        state = ST_IDLE;
        LOG_INF("korz-rec: cancelled");
    } else if (state == ST_RECORDING) {
        state = ST_IDLE;
        LOG_INF("korz-rec: recording discarded");
    }
}

/* Drop what was recorded at or after `from` (ms): the keys that only led back to the macro layer.
 * Events are kept as time steps, so each one's time is worked out backwards from the last. */
static void trim_tail(int64_t from) {
    int64_t at = last_ts;
    int dropped = 0;

    while (count > 0 && at >= from) {
        uint32_t e = buf[count - 1];
        uint16_t key = ((uint16_t)EV_PAGE(e) << 10) | EV_ID(e);

        if (EV_PRESSED(e)) {
            held_remove(key);
        } else {
            held_add(key);
        }
        at -= code_to_ms(EV_TIME(e));
        count--;
        dropped++;
    }
    if (dropped > 0) {
        LOG_INF("korz-rec: trimmed %d event(s) from the end", dropped);
    }
}

static void do_save(void) {
    if (state != ST_RECORDING) {
        return;
    }
    /* let go of the keys still down at the end */
    while (nheld > 0) {
        uint16_t key = held[--nheld];
        buf[count++] = ev_make(false, key >> 10, key & 0x3FF, 0, 0);
    }
    if (count == 0) {
        state = ST_IDLE;
        LOG_INF("korz-rec: nothing recorded");
        return;
    }
    uint32_t span = 0;
    for (int i = 1; i < count; i++) {
        span += code_to_ms(EV_TIME(buf[i]));
    }
    LOG_INF("korz-rec: %d events, %u ms from the first key to the last", count, span);
    state = ST_SAVING;
    k_work_submit(&save_work);
}

static void do_abort(void) {
    if (state == ST_RECORDING || state == ST_ARMED || state == ST_DEL || state == ST_COPY ||
        state == ST_PASTE) {
        state = ST_IDLE;
        LOG_INF("korz-rec: aborted");
    } else if (state == ST_PLAYING || state == ST_LOADING) {
        play_stop();
        LOG_INF("korz-rec: playing stopped");
    }
}

static void do_slot(int slot) {
    if (slot < 0 || slot >= SLOTS) {
        return;
    }
    if (state == ST_ARMED) {
        sel = slot;
        count = 0;
        nheld = 0;
        have_ts = false;
        overflow = false;
        state = ST_RECORDING;
        LOG_INF("korz-rec: recording into slot %d", slot);
        zmk_keymap_layer_to(CONFIG_KORZ_REC_BASE_LAYER, true);
    } else if (state == ST_DEL) {
        if (slot_len[slot] == 0) {
            LOG_INF("korz-rec: slot %d is empty", slot);
            state = ST_IDLE;
            return;
        }
        op_kind = 0;
        op_a = slot;
        state = ST_BUSY;
        k_work_submit(&op_work);
    } else if (state == ST_COPY) {
        if (slot_len[slot] == 0) {
            LOG_INF("korz-rec: slot %d is empty", slot);
        } else {
            clip = slot;
            LOG_INF("korz-rec: copied slot %d, choose paste and a target", slot);
        }
        state = ST_IDLE;
    } else if (state == ST_PASTE) {
        if (slot == clip) {
            state = ST_IDLE;
            return;
        }
        op_kind = 2;
        op_a = clip;
        op_b = slot;
        state = ST_BUSY;
        k_work_submit(&op_work);
    } else if (state == ST_IDLE) {
        if (slot_len[slot] == 0) {
            LOG_INF("korz-rec: slot %d is empty", slot);
            return;
        }
        sel = slot;
        state = ST_LOADING;
        k_work_schedule(&play_work, K_NO_WAIT);
    }
}

/* ------------------------------------------------------------------ position listener:
 * the abort key stops a playing recording and is not typed */

static bool abort_swallowed_pos[2]; /* [0] abort key, [1] save key: swallow the release too */

static int rec_pos_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    int ret = ZMK_EV_EVENT_BUBBLE;

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    bool is_abort = CONFIG_KORZ_REC_ABORT_POSITION >= 0 &&
                    (int)ev->position == CONFIG_KORZ_REC_ABORT_POSITION;
    bool is_save = CONFIG_KORZ_REC_SAVE_POSITION >= 0 &&
                   (int)ev->position == CONFIG_KORZ_REC_SAVE_POSITION;

    if (!is_abort && !is_save) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    int idx = is_abort ? 0 : 1;

    k_mutex_lock(&lock, K_FOREVER);
    if (!ev->state) {
        if (abort_swallowed_pos[idx]) {
            abort_swallowed_pos[idx] = false;
            ret = ZMK_EV_EVENT_HANDLED;
        }
    } else if (is_abort && state != ST_IDLE && state != ST_SAVING && state != ST_BUSY) {
        do_abort();
        abort_swallowed_pos[idx] = true;
        ret = ZMK_EV_EVENT_HANDLED;
    } else if (is_save && state == ST_RECORDING) {
        do_save();
        abort_swallowed_pos[idx] = true;
        ret = ZMK_EV_EVENT_HANDLED;
    }
    notify();
    k_mutex_unlock(&lock);
    return ret;
}

ZMK_LISTENER(korz_rec_pos, rec_pos_listener);
ZMK_SUBSCRIPTION(korz_rec_pos, zmk_position_state_changed);

/* ------------------------------------------------------------------ layer listener:
 * coming back to the macro layer while recording ends and saves the recording; whatever was
 * recorded from that moment on (the keys that led back) is not kept */

#if CONFIG_KORZ_REC_SAVE_LAYER >= 0
static int rec_layer_listener(const zmk_event_t *eh) {
    const struct zmk_layer_state_changed *ev = as_zmk_layer_state_changed(eh);

    if (ev == NULL || !ev->state || ev->layer != CONFIG_KORZ_REC_SAVE_LAYER) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    k_mutex_lock(&lock, K_FOREVER);
    if (state == ST_RECORDING) {
        LOG_INF("korz-rec: macro layer reached, saving");
        trim_tail(ev->timestamp - CONFIG_KORZ_REC_TRIM_TAIL_MS);
        do_save();
        notify();
    }
    k_mutex_unlock(&lock);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(korz_rec_layer, rec_layer_listener);
ZMK_SUBSCRIPTION(korz_rec_layer, zmk_layer_state_changed);
#endif

/* ------------------------------------------------------------------ behavior drivers */

struct rec_config {
    uint8_t op;
};

static int rec_pressed(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct rec_config *cfg = dev->config;

    k_mutex_lock(&lock, K_FOREVER);
    switch (cfg->op) {
    case 0:
        do_rec();
        break;
    case 1:
        do_save();
        break;
    case 2:
        do_abort();
        break;
    case 3:
        do_del();
        break;
    case 4:
        do_delall();
        break;
    case 5:
        do_copy();
        break;
    case 6:
        do_paste();
        break;
    }
    notify();
    k_mutex_unlock(&lock);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int rec_released(struct zmk_behavior_binding *binding,
                        struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api rec_api = {
    .binding_pressed = rec_pressed,
    .binding_released = rec_released,
};

static int slot_pressed(struct zmk_behavior_binding *binding,
                        struct zmk_behavior_binding_event event) {
    k_mutex_lock(&lock, K_FOREVER);
    do_slot((int)binding->param1);
    notify();
    k_mutex_unlock(&lock);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api slot_api = {
    .binding_pressed = slot_pressed,
    .binding_released = rec_released,
};

#define REC_INST(node)                                                                             \
    static const struct rec_config rec_config_##node = {.op = DT_PROP(node, op)};                  \
    BEHAVIOR_DT_DEFINE(node, NULL, NULL, NULL, &rec_config_##node, POST_KERNEL,                    \
                       CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &rec_api);

#define SLOT_INST(node)                                                                            \
    BEHAVIOR_DT_DEFINE(node, NULL, NULL, NULL, NULL, POST_KERNEL,                                  \
                       CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &slot_api);

DT_FOREACH_STATUS_OKAY(korz_behavior_rec, REC_INST)
DT_FOREACH_STATUS_OKAY(korz_behavior_rec_slot, SLOT_INST)

#endif
