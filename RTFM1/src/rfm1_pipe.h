#ifndef RFM1_PIPE_H
#define RFM1_PIPE_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

typedef struct {
    uint8_t *data;
    uint32_t capacity;
    uint32_t element_size;
    atomic_uint_fast32_t read_pos;
    atomic_uint_fast32_t write_pos;
    atomic_uint_fast32_t dropped;
} rfm1_spsc_t;

int rfm1_spsc_init(rfm1_spsc_t *ring, uint32_t capacity, uint32_t element_size);
void rfm1_spsc_destroy(rfm1_spsc_t *ring);
void rfm1_spsc_reset(rfm1_spsc_t *ring);
uint32_t rfm1_spsc_available(const rfm1_spsc_t *ring);
uint32_t rfm1_spsc_dropped(const rfm1_spsc_t *ring);
uint32_t rfm1_spsc_write(rfm1_spsc_t *ring, const void *elements, uint32_t count);
uint32_t rfm1_spsc_read(rfm1_spsc_t *ring, void *elements, uint32_t count);

typedef enum {
    RFM1_INPUT_KEY = 1,
    RFM1_INPUT_BUTTON = 2,
    RFM1_INPUT_ENC = 3,
    RFM1_INPUT_MIDI = 4,
} rfm1_input_type_t;

typedef struct {
    uint32_t type;
    int32_t a;
    int32_t b;
} rfm1_input_event_t;

typedef enum {
    RFM1_OUTPUT_MIDI = 1,
    RFM1_OUTPUT_HALTED = 2,
    RFM1_OUTPUT_STATUS = 3,
} rfm1_output_type_t;

typedef struct {
    uint32_t type;
    int32_t a;
    int32_t b;
    int32_t c;
} rfm1_output_event_t;

typedef struct rfm1_pipe rfm1_pipe_t;

rfm1_pipe_t *rfm1_pipe_create(uint32_t out_rate, char *err, size_t err_size);
void rfm1_pipe_destroy(rfm1_pipe_t *pipe);
void rfm1_pipe_reset(rfm1_pipe_t *pipe);
int rfm1_pipe_set_rate(rfm1_pipe_t *pipe, uint32_t out_rate);
uint32_t rfm1_pipe_out_rate(const rfm1_pipe_t *pipe);

uint32_t rfm1_pipe_available(const rfm1_pipe_t *pipe);
uint32_t rfm1_pipe_read(rfm1_pipe_t *pipe, float *out, uint32_t frames);
uint32_t rfm1_pipe_underruns(const rfm1_pipe_t *pipe);
uint32_t rfm1_pipe_dropped(const rfm1_pipe_t *pipe);

void rfm1_pipe_push_audio(rfm1_pipe_t *pipe, const int16_t *stereo, uint32_t frames);

int rfm1_pipe_push_input(rfm1_pipe_t *pipe, uint32_t type, int32_t a, int32_t b);
int rfm1_pipe_pop_input(rfm1_pipe_t *pipe, rfm1_input_event_t *event);
int rfm1_pipe_push_output(rfm1_pipe_t *pipe, uint32_t type, int32_t a, int32_t b, int32_t c);
int rfm1_pipe_pop_output(rfm1_pipe_t *pipe, rfm1_output_event_t *event);

#endif
