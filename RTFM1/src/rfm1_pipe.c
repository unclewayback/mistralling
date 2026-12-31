#include "rfm1_pipe.h"

#include <samplerate.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RFM1_PIPE_AUDIO_FRAMES (44100 * 2)
#define RFM1_PIPE_INPUT_EVENTS 256
#define RFM1_PIPE_OUTPUT_EVENTS 256
#define RFM1_PIPE_SRC_FIFO_FRAMES 8192
#define RFM1_PIPE_SRC_CHUNK_FRAMES 512
#define RFM1_CORE_FS 44100u

struct rfm1_pipe {
    rfm1_spsc_t audio;
    rfm1_spsc_t input;
    rfm1_spsc_t output;
    uint32_t out_rate;
    int src_enabled;
    SRC_STATE *src;
    double ratio;
    float *fifo;
    uint32_t fifo_read;
    uint32_t fifo_write;
    float *chunk;
    atomic_uint_fast32_t underruns;
};

int rfm1_spsc_init(rfm1_spsc_t *ring, uint32_t capacity, uint32_t element_size)
{
    ring->data = malloc((size_t)capacity * element_size);
    if (!ring->data)
        return -1;
    ring->capacity = capacity;
    ring->element_size = element_size;
    atomic_init(&ring->read_pos, 0);
    atomic_init(&ring->write_pos, 0);
    atomic_init(&ring->dropped, 0);
    return 0;
}

void rfm1_spsc_destroy(rfm1_spsc_t *ring)
{
    free(ring->data);
    ring->data = NULL;
}

void rfm1_spsc_reset(rfm1_spsc_t *ring)
{
    atomic_store_explicit(&ring->read_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->write_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&ring->dropped, 0, memory_order_relaxed);
}

uint32_t rfm1_spsc_available(const rfm1_spsc_t *ring)
{
    uint32_t write_pos = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
    uint32_t read_pos = atomic_load_explicit(&ring->read_pos, memory_order_relaxed);
    return write_pos - read_pos;
}

uint32_t rfm1_spsc_dropped(const rfm1_spsc_t *ring)
{
    return atomic_load_explicit(&ring->dropped, memory_order_relaxed);
}

uint32_t rfm1_spsc_write(rfm1_spsc_t *ring, const void *elements, uint32_t count)
{
    uint32_t write_pos = atomic_load_explicit(&ring->write_pos, memory_order_relaxed);
    uint32_t read_pos = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
    uint32_t free_frames = ring->capacity - (write_pos - read_pos);
    if (count > free_frames) {
        atomic_fetch_add_explicit(&ring->dropped, count - free_frames, memory_order_relaxed);
        count = free_frames;
    }
    if (!count)
        return 0;
    const uint8_t *src = elements;
    uint32_t first = ring->capacity - (write_pos % ring->capacity);
    if (first > count)
        first = count;
    memcpy(ring->data + (size_t)(write_pos % ring->capacity) * ring->element_size, src,
           (size_t)first * ring->element_size);
    if (count > first)
        memcpy(ring->data, src + (size_t)first * ring->element_size,
               (size_t)(count - first) * ring->element_size);
    atomic_store_explicit(&ring->write_pos, write_pos + count, memory_order_release);
    return count;
}

uint32_t rfm1_spsc_read(rfm1_spsc_t *ring, void *elements, uint32_t count)
{
    uint32_t read_pos = atomic_load_explicit(&ring->read_pos, memory_order_relaxed);
    uint32_t write_pos = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
    uint32_t available = write_pos - read_pos;
    if (count > available)
        count = available;
    if (!count)
        return 0;
    uint8_t *dst = elements;
    uint32_t first = ring->capacity - (read_pos % ring->capacity);
    if (first > count)
        first = count;
    memcpy(dst, ring->data + (size_t)(read_pos % ring->capacity) * ring->element_size,
           (size_t)first * ring->element_size);
    if (count > first)
        memcpy(dst + (size_t)first * ring->element_size, ring->data,
               (size_t)(count - first) * ring->element_size);
    atomic_store_explicit(&ring->read_pos, read_pos + count, memory_order_release);
    return count;
}

static int pipe_src_setup(rfm1_pipe_t *pipe)
{
    if (pipe->src) {
        src_delete(pipe->src);
        pipe->src = NULL;
    }
    pipe->src_enabled = pipe->out_rate != RFM1_CORE_FS;
    pipe->ratio = (double)pipe->out_rate / RFM1_CORE_FS;
    pipe->fifo_read = 0;
    pipe->fifo_write = 0;
    if (!pipe->src_enabled)
        return 0;
    int error = 0;
    pipe->src = src_new(SRC_SINC_MEDIUM_QUALITY, 2, &error);
    if (!pipe->src)
        return error;
    return 0;
}

rfm1_pipe_t *rfm1_pipe_create(uint32_t out_rate, char *err, size_t err_size)
{
    rfm1_pipe_t *pipe = calloc(1, sizeof *pipe);
    if (!pipe)
        return NULL;
    pipe->out_rate = out_rate ? out_rate : RFM1_CORE_FS;
    atomic_init(&pipe->underruns, 0);
    if (rfm1_spsc_init(&pipe->audio, RFM1_PIPE_AUDIO_FRAMES * 2, sizeof(float)) != 0 ||
        rfm1_spsc_init(&pipe->input, RFM1_PIPE_INPUT_EVENTS, sizeof(rfm1_input_event_t)) != 0 ||
        rfm1_spsc_init(&pipe->output, RFM1_PIPE_OUTPUT_EVENTS, sizeof(rfm1_output_event_t)) != 0) {
        if (err && err_size)
            snprintf(err, err_size, "out of memory");
        rfm1_pipe_destroy(pipe);
        return NULL;
    }
    pipe->fifo = malloc((size_t)RFM1_PIPE_SRC_FIFO_FRAMES * 2 * sizeof(float));
    pipe->chunk = malloc((size_t)RFM1_PIPE_SRC_CHUNK_FRAMES * 2 * sizeof(float));
    if (!pipe->fifo || !pipe->chunk || pipe_src_setup(pipe) != 0) {
        if (err && err_size)
            snprintf(err, err_size, "cannot initialise sample rate converter");
        rfm1_pipe_destroy(pipe);
        return NULL;
    }
    return pipe;
}

void rfm1_pipe_destroy(rfm1_pipe_t *pipe)
{
    if (!pipe)
        return;
    if (pipe->src)
        src_delete(pipe->src);
    rfm1_spsc_destroy(&pipe->audio);
    rfm1_spsc_destroy(&pipe->input);
    rfm1_spsc_destroy(&pipe->output);
    free(pipe->fifo);
    free(pipe->chunk);
    free(pipe);
}

void rfm1_pipe_reset(rfm1_pipe_t *pipe)
{
    rfm1_spsc_reset(&pipe->audio);
    pipe_src_setup(pipe);
}

int rfm1_pipe_set_rate(rfm1_pipe_t *pipe, uint32_t out_rate)
{
    if (!out_rate || out_rate == pipe->out_rate)
        return 0;
    pipe->out_rate = out_rate;
    rfm1_spsc_reset(&pipe->audio);
    return pipe_src_setup(pipe);
}

uint32_t rfm1_pipe_out_rate(const rfm1_pipe_t *pipe)
{
    return pipe->out_rate;
}

uint32_t rfm1_pipe_available(const rfm1_pipe_t *pipe)
{
    return rfm1_spsc_available(&pipe->audio) / 2;
}

uint32_t rfm1_pipe_read(rfm1_pipe_t *pipe, float *out, uint32_t frames)
{
    uint32_t got = rfm1_spsc_read(&pipe->audio, out, frames * 2) / 2;
    if (got < frames) {
        memset(out + got * 2, 0, (size_t)(frames - got) * 2 * sizeof(float));
        atomic_fetch_add_explicit(&pipe->underruns, 1, memory_order_relaxed);
    }
    return got;
}

uint32_t rfm1_pipe_underruns(const rfm1_pipe_t *pipe)
{
    return atomic_load_explicit(&pipe->underruns, memory_order_relaxed);
}

uint32_t rfm1_pipe_dropped(const rfm1_pipe_t *pipe)
{
    return rfm1_spsc_dropped(&pipe->audio) / 2;
}

static uint32_t fifo_available(const rfm1_pipe_t *pipe)
{
    return pipe->fifo_write - pipe->fifo_read;
}

static void fifo_push(rfm1_pipe_t *pipe, const float *stereo, uint32_t frames)
{
    uint32_t space = RFM1_PIPE_SRC_FIFO_FRAMES - fifo_available(pipe);
    if (frames > space)
        frames = space;
    for (uint32_t i = 0; i < frames; i++) {
        uint32_t pos = (pipe->fifo_write + i) % RFM1_PIPE_SRC_FIFO_FRAMES;
        pipe->fifo[pos * 2] = stereo[i * 2];
        pipe->fifo[pos * 2 + 1] = stereo[i * 2 + 1];
    }
    pipe->fifo_write += frames;
}

static uint32_t fifo_peek(rfm1_pipe_t *pipe, float *out, uint32_t frames)
{
    if (frames > fifo_available(pipe))
        frames = fifo_available(pipe);
    for (uint32_t i = 0; i < frames; i++) {
        uint32_t pos = (pipe->fifo_read + i) % RFM1_PIPE_SRC_FIFO_FRAMES;
        out[i * 2] = pipe->fifo[pos * 2];
        out[i * 2 + 1] = pipe->fifo[pos * 2 + 1];
    }
    return frames;
}

static void pipe_src_drain(rfm1_pipe_t *pipe)
{
    while (fifo_available(pipe)) {
        uint32_t contiguous = RFM1_PIPE_SRC_FIFO_FRAMES - (pipe->fifo_read % RFM1_PIPE_SRC_FIFO_FRAMES);
        if (contiguous > fifo_available(pipe))
            contiguous = fifo_available(pipe);
        float input[RFM1_PIPE_SRC_CHUNK_FRAMES * 2];
        uint32_t input_frames = contiguous;
        if (input_frames > RFM1_PIPE_SRC_CHUNK_FRAMES)
            input_frames = RFM1_PIPE_SRC_CHUNK_FRAMES;
        fifo_peek(pipe, input, input_frames);

        SRC_DATA data;
        memset(&data, 0, sizeof data);
        data.data_in = input;
        data.input_frames = input_frames;
        data.data_out = pipe->chunk;
        data.output_frames = RFM1_PIPE_SRC_CHUNK_FRAMES;
        data.src_ratio = pipe->ratio;
        if (src_process(pipe->src, &data) != 0)
            return;
        pipe->fifo_read += data.input_frames_used;
        if (data.output_frames_gen)
            rfm1_spsc_write(&pipe->audio, pipe->chunk, data.output_frames_gen * 2);
        if (!data.input_frames_used && !data.output_frames_gen)
            break;
    }
}

void rfm1_pipe_push_audio(rfm1_pipe_t *pipe, const int16_t *stereo, uint32_t frames)
{
    uint32_t done = 0;
    while (done < frames) {
        uint32_t n = frames - done;
        if (n > RFM1_PIPE_SRC_CHUNK_FRAMES)
            n = RFM1_PIPE_SRC_CHUNK_FRAMES;
        for (uint32_t i = 0; i < n * 2; i++)
            pipe->chunk[i] = stereo[done * 2 + i] / 32768.0f;
        if (!pipe->src_enabled) {
            rfm1_spsc_write(&pipe->audio, pipe->chunk, n * 2);
        } else {
            fifo_push(pipe, pipe->chunk, n);
            pipe_src_drain(pipe);
        }
        done += n;
    }
}

int rfm1_pipe_push_input(rfm1_pipe_t *pipe, uint32_t type, int32_t a, int32_t b)
{
    rfm1_input_event_t event = {type, a, b};
    return rfm1_spsc_write(&pipe->input, &event, 1) == 1 ? 0 : -1;
}

int rfm1_pipe_pop_input(rfm1_pipe_t *pipe, rfm1_input_event_t *event)
{
    return rfm1_spsc_read(&pipe->input, event, 1) == 1 ? 0 : -1;
}

int rfm1_pipe_push_output(rfm1_pipe_t *pipe, uint32_t type, int32_t a, int32_t b, int32_t c)
{
    rfm1_output_event_t event = {type, a, b, c};
    return rfm1_spsc_write(&pipe->output, &event, 1) == 1 ? 0 : -1;
}

int rfm1_pipe_pop_output(rfm1_pipe_t *pipe, rfm1_output_event_t *event)
{
    return rfm1_spsc_read(&pipe->output, event, 1) == 1 ? 0 : -1;
}
