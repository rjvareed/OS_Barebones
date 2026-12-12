#pragma once

/* Find every Intel HDA controller, configure the analogue outputs of its
 * codecs and start looping audio.wav on them. */
void sound_init(void);

/* Call from the idle loop: logs when playback wraps around. */
void sound_poll(void);
