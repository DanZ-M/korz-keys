/*
 * korz-keys: back to the default layer after a quiet period.
 * Quiet = no key pressed, no layer change and no pointing input (joystick, air mouse) for
 * KORZ_LAYER_TIMEOUT_S seconds, and no key held down. Layers in KORZ_LAYER_TIMEOUT_KEEP_MASK
 * (bit = layer number) are left alone. Caps word ends too (KORZ_LAYER_TIMEOUT_CAPS_WORD).
 */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#if IS_ENABLED(CONFIG_INPUT)
#include <zephyr/input/input.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_KORZ_LAYER_TIMEOUT_CAPS_WORD)
void korz_caps_word_stop(void); /* behavior_korz_caps_word.c */
#endif

static struct k_work_delayable idle_work;
/* One bit per key position. Combos and hold-taps replay captured presses, so a plain counter
 * sees some presses twice and never gets back to zero: a bit is set or cleared, never counted. */
static uint32_t down_bits[8];

static int keys_down_count(void)
{
	int n = 0;

	for (int i = 0; i < ARRAY_SIZE(down_bits); i++) {
		n += __builtin_popcount(down_bits[i]);
	}
	return n;
}

static void restart(void)
{
	k_work_reschedule(&idle_work, K_SECONDS(CONFIG_KORZ_LAYER_TIMEOUT_S));
}

static void idle_fn(struct k_work *work)
{
	if (keys_down_count() > 0) { /* something is held: not idle */
		LOG_INF("korz-timeout: not idle, %d key(s) held", keys_down_count());
		restart();
		return;
	}

#if IS_ENABLED(CONFIG_KORZ_LAYER_TIMEOUT_CAPS_WORD)
	korz_caps_word_stop();
#endif

	zmk_keymap_layers_state_t state = zmk_keymap_layer_state();

	LOG_INF("korz-timeout: quiet for %d s, layers 0x%x", CONFIG_KORZ_LAYER_TIMEOUT_S,
		(unsigned int)state);

	for (int i = 0; i < ZMK_KEYMAP_LAYERS_LEN; i++) {
		if ((state & BIT(i)) && i != zmk_keymap_layer_default() &&
		    !(CONFIG_KORZ_LAYER_TIMEOUT_KEEP_MASK & BIT(i))) {
			LOG_INF("layer timeout: leaving layer %d", i);
			zmk_keymap_layer_deactivate(i, true); /* true: also clears a toggle */
		}
	}
}

static int on_position(const zmk_event_t *eh)
{
	const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

	if (ev == NULL) {
		LOG_INF("korz-timeout: restart by layer change");
	} else {
		if (ev->position < 256) {
			if (ev->state) {
				down_bits[ev->position / 32] |= BIT(ev->position % 32);
			} else {
				down_bits[ev->position / 32] &= ~BIT(ev->position % 32);
			}
		}
		LOG_INF("korz-timeout: restart by key %d %s (held now %d)", ev->position,
			ev->state ? "down" : "up", keys_down_count());
	}
	restart();
	return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(korz_layer_timeout, on_position);
ZMK_SUBSCRIPTION(korz_layer_timeout, zmk_position_state_changed);
ZMK_SUBSCRIPTION(korz_layer_timeout, zmk_layer_state_changed);

#if IS_ENABLED(CONFIG_INPUT)
static int64_t last_input_ms;

static void on_input(struct input_event *evt, void *user_data)
{
	int64_t now = k_uptime_get();

	if (now - last_input_ms > 1000) { /* a pointer sends many events: look once a second */
		last_input_ms = now;
		LOG_INF("korz-timeout: restart by input from %s (type %d code %d value %d)",
			evt->dev ? evt->dev->name : "?", evt->type, evt->code, (int)evt->value);
		restart();
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);
#endif

static int layer_timeout_init(void)
{
	k_work_init_delayable(&idle_work, idle_fn);
	LOG_INF("korz-timeout: enabled, %d s, keep mask 0x%x, caps word %d", CONFIG_KORZ_LAYER_TIMEOUT_S,
		(unsigned int)CONFIG_KORZ_LAYER_TIMEOUT_KEEP_MASK,
		IS_ENABLED(CONFIG_KORZ_LAYER_TIMEOUT_CAPS_WORD));
	restart();
	return 0;
}
SYS_INIT(layer_timeout_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
