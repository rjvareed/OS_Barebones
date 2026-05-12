#pragma once

/* Detect Intel HDA controller, configure codec, start looping audio.wav. */
void sound_init(void);

/* Call from main loop: slides BDL window forward on each 23-second cycle,
 * allowing playback of WAV files longer than 256 × 4096 = 1 MB. */
void sound_poll(void);

/* No-op stub retained for boot.asm irq5_stub linkage. */
void sb16_irq_handler(void);
