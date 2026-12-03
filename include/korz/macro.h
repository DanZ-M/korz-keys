/* korz-keys macro state, for lights (keyfx) and displays. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <zmk/event_manager.h>

struct korz_macro_changed {
	bool waiting;     /* a macro is stopped at a &macro_beat and waits for the beat key */
	bool automatic;   /* beat mode is automatic: the stops do not wait */
	int16_t beat_pos; /* position of the beat key, -1 = none */
};

ZMK_EVENT_DECLARE(korz_macro_changed);
