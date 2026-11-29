/* korz-keys recorder state, for lights (keyfx) and displays. */
#pragma once
#include <stdint.h>
#include <zmk/event_manager.h>

enum korz_rec_mode {
	KORZ_REC_MODE_IDLE = 0,
	KORZ_REC_MODE_REC_ARMED = 1,   /* waiting for a memory key to record into */
	KORZ_REC_MODE_RECORDING = 2,   /* recording into `sel` */
	KORZ_REC_MODE_DEL_ARMED = 3,
	KORZ_REC_MODE_COPY_ARMED = 4,
	KORZ_REC_MODE_PASTE_ARMED = 5, /* `sel` = the copied slot */
};

struct korz_rec_changed {
	uint8_t mode;  /* enum korz_rec_mode */
	int8_t sel;    /* slot, -1 = none */
	uint16_t full; /* bit n set = slot n holds a recording */
};

ZMK_EVENT_DECLARE(korz_rec_changed);
