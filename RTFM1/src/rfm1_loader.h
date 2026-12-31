#ifndef RFM1_LOADER_H
#define RFM1_LOADER_H

#include <stddef.h>
#include <stdint.h>

#define RFM1_LCD_W 240
#define RFM1_LCD_H 240
#define RFM1_FS 44100u
#define RFM1_BLOCK 128u

typedef struct rfm1_core rfm1_core_t;

rfm1_core_t *rfm1_core_load(const char *path, char *err, size_t err_size);

uint32_t rfm1_core_step_ms(rfm1_core_t *core, int16_t *audio_out);

const char *rfm1_core_id(const rfm1_core_t *core);
const char *rfm1_core_name(const rfm1_core_t *core);
const char *rfm1_core_version(const rfm1_core_t *core);
const char *rfm1_core_error(const rfm1_core_t *core);

const uint16_t *rfm1_core_lcd(const rfm1_core_t *core);
uint32_t rfm1_core_lcd_writes(const rfm1_core_t *core);

int rfm1_core_midi_in(rfm1_core_t *core, uint32_t pkt);
int rfm1_core_midi_out_take(rfm1_core_t *core, uint32_t *pkt);

void rfm1_core_key(rfm1_core_t *core, uint32_t key, int down);
void rfm1_core_button(rfm1_core_t *core, uint32_t button, int down);
int rfm1_core_button_for_label(const rfm1_core_t *core, uint8_t label);
void rfm1_core_enc(rfm1_core_t *core, uint32_t enc, int32_t delta);
int rfm1_core_halted(rfm1_core_t *core);
void rfm1_core_free(rfm1_core_t *core);

#endif
