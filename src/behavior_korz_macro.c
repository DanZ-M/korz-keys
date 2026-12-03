/*
 * korz macro: ZMK's macro (same bindings and timing rules) run step by step, so that
 *   - &macro_beat stops the macro until the beat key is pressed (the wait_time before the
 *     stop is a minimum: an early beat is kept, a late beat releases the next part at once),
 *   - the abort key stops any korz macro and lets go of the keys it still holds.
 * Zero-parameter macros only (compatible = "korz,behavior-macro").
 *
 * The macro control bindings (macro_tap, macro_wait_time ...) are ZMK's own nodes.
 *
 * Copyright (c) 2022 The ZMK Contributors (macro semantics)
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT korz_behavior_macro

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>
#include <zmk/behavior.h>
#include <zmk/keymap.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <korz/macro.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

ZMK_EVENT_IMPL(korz_macro_changed);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

enum macro_mode { MODE_TAP, MODE_PRESS, MODE_RELEASE };

struct trig_state {
    uint32_t wait_ms;
    uint32_t tap_ms;
    enum macro_mode mode;
    uint16_t start_index;
    uint16_t count;
};

struct macro_state {
    struct trig_state release_state;
    uint32_t press_count;
};

struct macro_config {
    uint32_t default_wait_ms;
    uint32_t default_tap_ms;
    uint32_t count;
    struct zmk_behavior_binding bindings[];
};

#define NODE_NAME_IS(a, b) (strcmp(a, b) == 0)

#define TAP_MODE DEVICE_DT_NAME(DT_INST(0, zmk_macro_control_mode_tap))
#define PRESS_MODE DEVICE_DT_NAME(DT_INST(0, zmk_macro_control_mode_press))
#define REL_MODE DEVICE_DT_NAME(DT_INST(0, zmk_macro_control_mode_release))
#define TAP_TIME DEVICE_DT_NAME(DT_INST(0, zmk_macro_control_tap_time))
#define WAIT_TIME DEVICE_DT_NAME(DT_INST(0, zmk_macro_control_wait_time))
#define WAIT_REL DEVICE_DT_NAME(DT_INST(0, zmk_macro_pause_for_release))

#if DT_HAS_COMPAT_STATUS_OKAY(korz_macro_control_beat)
#define BEAT_NODE DEVICE_DT_NAME(DT_INST(0, korz_macro_control_beat))
#define IS_BEAT(dev) NODE_NAME_IS(dev, BEAT_NODE)
#else
#define IS_BEAT(dev) false
#endif

#define IS_PAUSE(dev) NODE_NAME_IS(dev, WAIT_REL)

static bool handle_control(struct trig_state *st, const struct zmk_behavior_binding *b) {
    if (NODE_NAME_IS(b->behavior_dev, TAP_MODE)) {
        st->mode = MODE_TAP;
    } else if (NODE_NAME_IS(b->behavior_dev, PRESS_MODE)) {
        st->mode = MODE_PRESS;
    } else if (NODE_NAME_IS(b->behavior_dev, REL_MODE)) {
        st->mode = MODE_RELEASE;
    } else if (NODE_NAME_IS(b->behavior_dev, TAP_TIME)) {
        st->tap_ms = b->param1;
    } else if (NODE_NAME_IS(b->behavior_dev, WAIT_TIME)) {
        st->wait_ms = b->param1;
    } else {
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- running macros */

#define MAX_HELD 12

struct run {
    bool active;
    bool at_beat;
    uint8_t pending_beats;
    uint8_t phase; /* tap mode: 0 = press next, 1 = release next */
    const struct macro_config *cfg;
    struct trig_state st;
    uint16_t idx;
    uint16_t end;
    struct zmk_behavior_binding_event ev;
    struct k_work_delayable work;
    struct zmk_behavior_binding held[MAX_HELD];
    uint8_t nheld;
};

static struct run runs[CONFIG_KORZ_MACRO_SLOTS];
static K_MUTEX_DEFINE(lock);
static bool beat_auto = IS_ENABLED(CONFIG_KORZ_MACRO_BEAT_AUTO_DEFAULT);

/* state for lights: told to whoever listens, a moment after it changed */
static void notify_fn(struct k_work *work) {
    ARG_UNUSED(work);
    struct korz_macro_changed ev = {.waiting = false, .automatic = beat_auto,
                                    .beat_pos = CONFIG_KORZ_MACRO_BEAT_POSITION};

    k_mutex_lock(&lock, K_FOREVER);
    for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
        if (runs[i].active && runs[i].at_beat) {
            ev.waiting = true;
        }
    }
    ev.automatic = beat_auto;
    k_mutex_unlock(&lock);
    raise_korz_macro_changed(ev);
}

static K_WORK_DELAYABLE_DEFINE(notify_work, notify_fn);

static void notify(void) {
    k_work_reschedule(&notify_work, K_MSEC(2));
}

static int notify_boot(void) {
    k_work_reschedule(&notify_work, K_SECONDS(4));
    return 0;
}

SYS_INIT(notify_boot, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static void track(struct run *r, const struct zmk_behavior_binding *b, bool pressed) {
    if (pressed) {
        if (r->nheld < MAX_HELD) {
            r->held[r->nheld++] = *b;
        }
        return;
    }
    for (int i = 0; i < r->nheld; i++) {
        if (strcmp(r->held[i].behavior_dev, b->behavior_dev) == 0 && r->held[i].param1 == b->param1 &&
            r->held[i].param2 == b->param2) {
            r->held[i] = r->held[--r->nheld];
            return;
        }
    }
}

static void invoke(struct run *r, const struct zmk_behavior_binding *b, bool pressed) {
    r->ev.timestamp = k_uptime_get();
    track(r, b, pressed);
    struct zmk_behavior_binding copy = *b;
    zmk_behavior_invoke_binding(&copy, r->ev, pressed);
}

static bool beats_left(const struct run *r) {
    for (int i = r->idx; i < r->end; i++) {
        if (IS_BEAT(r->cfg->bindings[i].behavior_dev)) {
            return true;
        }
    }
    return false;
}

static void run_step(struct run *r) {
    while (r->active) {
        if (r->idx >= r->end) {
            LOG_DBG("korz-macro: done");
            r->active = false;
            r->at_beat = false;
            notify();
            return;
        }

        const struct zmk_behavior_binding *b = &r->cfg->bindings[r->idx];

        if (handle_control(&r->st, b)) {
            r->idx++;
            continue;
        }

        if (IS_BEAT(b->behavior_dev)) {
            r->idx++;
            if (beat_auto) {
                LOG_DBG("korz-macro: automatic, no wait");
                continue;
            }
            if (r->pending_beats > 0) {
                r->pending_beats--;
                LOG_DBG("korz-macro: beat already given");
                continue;
            }
            r->at_beat = true;
            LOG_INF("korz-macro: waiting for the beat");
            notify();
            return;
        }

        uint32_t delay = 0;

        switch (r->st.mode) {
        case MODE_TAP:
            if (r->phase == 0) {
                invoke(r, b, true);
                r->phase = 1;
                delay = r->st.tap_ms;
            } else {
                invoke(r, b, false);
                r->phase = 0;
                r->idx++;
                delay = r->st.wait_ms;
            }
            break;
        case MODE_PRESS:
            invoke(r, b, true);
            r->idx++;
            delay = r->st.wait_ms;
            break;
        case MODE_RELEASE:
            invoke(r, b, false);
            r->idx++;
            delay = r->st.wait_ms;
            break;
        }

        if (delay > 0) {
            k_work_schedule(&r->work, K_MSEC(delay));
            return;
        }
    }
}

static void run_work_handler(struct k_work *item) {
    struct k_work_delayable *d = k_work_delayable_from_work(item);
    struct run *r = CONTAINER_OF(d, struct run, work);

    k_mutex_lock(&lock, K_FOREVER);
    if (r->active && !r->at_beat) {
        run_step(r);
    }
    k_mutex_unlock(&lock);
}

static bool any_active(void) {
    for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
        if (runs[i].active) {
            return true;
        }
    }
    return false;
}

static void abort_all(void) {
    for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
        struct run *r = &runs[i];
        if (!r->active) {
            continue;
        }
        k_work_cancel_delayable(&r->work);
        r->active = false;
        r->at_beat = false;
        while (r->nheld > 0) {
            struct zmk_behavior_binding b = r->held[--r->nheld];
            r->ev.timestamp = k_uptime_get();
            zmk_behavior_invoke_binding(&b, r->ev, false);
        }
        LOG_INF("korz-macro: aborted");
    }
    notify();
}

static void start_run(const struct macro_config *cfg, const struct trig_state *st,
                      const struct zmk_behavior_binding_event *event) {
    for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
        if (runs[i].active && runs[i].cfg == cfg) {
            LOG_INF("korz-macro: already running, trigger ignored");
            return;
        }
    }
    for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
        struct run *r = &runs[i];
        if (r->active) {
            continue;
        }
        r->cfg = cfg;
        r->st = *st;
        r->idx = st->start_index;
        r->end = st->start_index + st->count;
        r->phase = 0;
        r->at_beat = false;
        r->pending_beats = 0;
        r->nheld = 0;
        r->ev = *event;
        r->active = true;
        run_step(r);
        return;
    }
    LOG_WRN("korz-macro: no free slot, trigger ignored");
}

/* ---------------------------------------------------------------- behavior driver */

static int korz_macro_init(const struct device *dev) {
    const struct macro_config *cfg = dev->config;
    struct macro_state *state = dev->data;

    state->press_count = cfg->count;
    state->release_state.start_index = cfg->count;
    state->release_state.count = 0;

    for (int i = 0; i < cfg->count; i++) {
        if (handle_control(&state->release_state, &cfg->bindings[i])) {
            /* state before the pause is the starting state on release */
        } else if (IS_PAUSE(cfg->bindings[i].behavior_dev)) {
            state->release_state.start_index = i + 1;
            state->release_state.count = cfg->count - state->release_state.start_index;
            state->press_count = i;
            break;
        }
    }
    return 0;
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct macro_config *cfg = dev->config;
    struct macro_state *state = dev->data;
    struct trig_state st = {.mode = MODE_TAP,
                            .tap_ms = cfg->default_tap_ms,
                            .wait_ms = cfg->default_wait_ms,
                            .start_index = 0,
                            .count = state->press_count};

    k_mutex_lock(&lock, K_FOREVER);
    start_run(cfg, &st, &event);
    k_mutex_unlock(&lock);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct macro_config *cfg = dev->config;
    struct macro_state *state = dev->data;

    if (state->release_state.count == 0) {
        return ZMK_BEHAVIOR_OPAQUE;
    }
    k_mutex_lock(&lock, K_FOREVER);
    start_run(cfg, &state->release_state, &event);
    k_mutex_unlock(&lock);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api korz_macro_driver_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

/* ---------------------------------------------------------------- beat and abort keys */

static bool beat_swallowed;
static bool abort_swallowed;

static int korz_macro_ctl_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (!ev->state) {
        if (beat_swallowed && (int)ev->position == CONFIG_KORZ_MACRO_BEAT_POSITION) {
            beat_swallowed = false;
            return ZMK_EV_EVENT_HANDLED;
        }
        if (abort_swallowed && (int)ev->position == CONFIG_KORZ_MACRO_ABORT_POSITION) {
            abort_swallowed = false;
            return ZMK_EV_EVENT_HANDLED;
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    int ret = ZMK_EV_EVENT_BUBBLE;

    k_mutex_lock(&lock, K_FOREVER);

    if ((int)ev->position == CONFIG_KORZ_MACRO_ABORT_POSITION && any_active()) {
        abort_all();
        abort_swallowed = true;
        ret = ZMK_EV_EVENT_HANDLED;
    } else if ((int)ev->position == CONFIG_KORZ_MACRO_BEAT_POSITION) {
        struct run *waiting = NULL;
        struct run *coming = NULL;

        for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
            struct run *r = &runs[i];
            if (!r->active) {
                continue;
            }
            if (r->at_beat) {
                waiting = r;
                break;
            }
            if (coming == NULL && beats_left(r)) {
                coming = r;
            }
        }

        if (waiting != NULL) {
            waiting->at_beat = false;
            LOG_INF("korz-macro: beat");
            k_work_schedule(&waiting->work, K_NO_WAIT);
            notify();
            beat_swallowed = true;
            ret = ZMK_EV_EVENT_HANDLED;
        } else if (coming != NULL) {
            /* the beat came early: keep it for the next stop (one at most) */
            if (coming->pending_beats < 1) {
                coming->pending_beats++;
            }
            beat_swallowed = true;
            ret = ZMK_EV_EVENT_HANDLED;
        }
    }

    k_mutex_unlock(&lock);
    return ret;
}

ZMK_LISTENER(korz_macro_ctl, korz_macro_ctl_listener);
ZMK_SUBSCRIPTION(korz_macro_ctl, zmk_position_state_changed);

static int korz_macro_sys_init(void) {
    for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
        k_work_init_delayable(&runs[i].work, run_work_handler);
    }
    return 0;
}
SYS_INIT(korz_macro_sys_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#define TRANSFORMED_BEHAVIORS(n)                                                                   \
    {LISTIFY(DT_PROP_LEN(n, bindings), ZMK_KEYMAP_EXTRACT_BINDING, (, ), n)},

#define MACRO_INST(inst)                                                                           \
    static struct macro_state macro_state_##inst = {};                                             \
    static const struct macro_config macro_config_##inst = {                                       \
        .default_wait_ms = DT_PROP_OR(inst, wait_ms, CONFIG_ZMK_MACRO_DEFAULT_WAIT_MS),            \
        .default_tap_ms = DT_PROP_OR(inst, tap_ms, CONFIG_ZMK_MACRO_DEFAULT_TAP_MS),               \
        .count = DT_PROP_LEN(inst, bindings),                                                      \
        .bindings = TRANSFORMED_BEHAVIORS(inst)};                                                  \
    BEHAVIOR_DT_DEFINE(inst, korz_macro_init, NULL, &macro_state_##inst, &macro_config_##inst,     \
                       POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                           \
                       &korz_macro_driver_api);

DT_FOREACH_STATUS_OKAY(korz_behavior_macro, MACRO_INST)

/* ---------------------------------------------------------------- beat mode key */

static int beat_mode_pressed(struct zmk_behavior_binding *binding,
                             struct zmk_behavior_binding_event event) {
    k_mutex_lock(&lock, K_FOREVER);
    beat_auto = !beat_auto;
    LOG_INF("korz-macro: beat mode %s", beat_auto ? "automatic" : "wait for the beat key");
    if (beat_auto) { /* let go of any macro that is waiting now */
        for (int i = 0; i < CONFIG_KORZ_MACRO_SLOTS; i++) {
            if (runs[i].active && runs[i].at_beat) {
                runs[i].at_beat = false;
                k_work_schedule(&runs[i].work, K_NO_WAIT);
            }
        }
    }
    notify();
    k_mutex_unlock(&lock);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int beat_mode_released(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api beat_mode_api = {
    .binding_pressed = beat_mode_pressed,
    .binding_released = beat_mode_released,
};

#define BEAT_MODE_INST(node)                                                                       \
    BEHAVIOR_DT_DEFINE(node, NULL, NULL, NULL, NULL, POST_KERNEL,                                  \
                       CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &beat_mode_api);

DT_FOREACH_STATUS_OKAY(korz_behavior_macro_beat_mode, BEAT_MODE_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
