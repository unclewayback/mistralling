#include "rfm1_pipe.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                            \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

static int test_spsc(void)
{
    rfm1_spsc_t ring;
    CHECK(rfm1_spsc_init(&ring, 8, sizeof(uint32_t)) == 0);

    uint32_t values[6] = {1, 2, 3, 4, 5, 6};
    CHECK(rfm1_spsc_write(&ring, values, 6) == 6);

    uint32_t out[8] = {0};
    CHECK(rfm1_spsc_read(&ring, out, 4) == 4);
    CHECK(out[0] == 1 && out[1] == 2 && out[2] == 3 && out[3] == 4);

    uint32_t more[6] = {7, 8, 9, 10, 11, 12};
    CHECK(rfm1_spsc_write(&ring, more, 6) == 6);
    CHECK(rfm1_spsc_available(&ring) == 8);

    uint32_t extra[4] = {13, 14, 15, 16};
    CHECK(rfm1_spsc_write(&ring, extra, 4) == 0);
    CHECK(rfm1_spsc_dropped(&ring) == 4);

    CHECK(rfm1_spsc_read(&ring, out, 8) == 8);
    for (int i = 0; i < 8; i++)
        CHECK(out[i] == (uint32_t)(5 + i));
    CHECK(rfm1_spsc_available(&ring) == 0);

    rfm1_spsc_reset(&ring);
    CHECK(rfm1_spsc_available(&ring) == 0);
    CHECK(rfm1_spsc_dropped(&ring) == 0);
    rfm1_spsc_destroy(&ring);
    return 0;
}

static int test_pipe_bypass(void)
{
    char err[128] = {0};
    rfm1_pipe_t *pipe = rfm1_pipe_create(44100, err, sizeof err);
    CHECK(pipe != NULL);

    int16_t block[128 * 2];
    for (int b = 0; b < 10; b++) {
        for (int i = 0; i < 128 * 2; i++)
            block[i] = (int16_t)(b * 100 + i);
        rfm1_pipe_push_audio(pipe, block, 128);
    }
    CHECK(rfm1_pipe_available(pipe) == 10 * 128);

    float out[128 * 2];
    uint32_t total = 0;
    while (rfm1_pipe_available(pipe)) {
        uint32_t block_index = total / 128;
        uint32_t got = rfm1_pipe_read(pipe, out, 128);
        CHECK(got == 128);
        for (uint32_t i = 0; i < 128 * 2; i++) {
            float expected = (float)(block_index * 100 + i) / 32768.0f;
            CHECK(fabsf(out[i] - expected) < 0.0001f);
        }
        total += got;
    }
    CHECK(total == 10 * 128);
    CHECK(rfm1_pipe_underruns(pipe) == 0);

    rfm1_pipe_destroy(pipe);
    return 0;
}

static int test_pipe_src(void)
{
    char err[128] = {0};
    rfm1_pipe_t *pipe = rfm1_pipe_create(48000, err, sizeof err);
    CHECK(pipe != NULL);

    const int blocks = 100;
    for (int b = 0; b < blocks; b++) {
        int16_t audio[128 * 2];
        for (int i = 0; i < 128; i++) {
            double t = (double)(b * 128 + i) / 44100.0;
            int16_t sample = (int16_t)(sin(2.0 * M_PI * 440.0 * t) * 12000.0);
            audio[i * 2] = sample;
            audio[i * 2 + 1] = sample;
        }
        rfm1_pipe_push_audio(pipe, audio, 128);
    }

    double expected = (double)blocks * 128 * 48000.0 / 44100.0;
    float out[64 * 2];
    uint64_t total = 0;
    int non_zero = 0;
    while (rfm1_pipe_available(pipe)) {
        uint32_t got = rfm1_pipe_read(pipe, out, 64);
        for (uint32_t i = 0; i < got * 2; i++) {
            CHECK(isfinite(out[i]));
            if (out[i] != 0.0f)
                non_zero++;
        }
        total += got;
    }
    printf("src 44100->48000: %llu frames out, expected ~%.0f\n", (unsigned long long)total, expected);
    CHECK(total > (uint64_t)(expected - 2048) && total < (uint64_t)(expected + 64));
    CHECK(non_zero > 1000);

    rfm1_pipe_destroy(pipe);
    return 0;
}

static int test_events(void)
{
    char err[128] = {0};
    rfm1_pipe_t *pipe = rfm1_pipe_create(44100, err, sizeof err);
    CHECK(pipe != NULL);

    for (int i = 0; i < 256; i++)
        CHECK(rfm1_pipe_push_input(pipe, RFM1_INPUT_KEY, i, i * 2) == 0);
    CHECK(rfm1_pipe_push_input(pipe, RFM1_INPUT_KEY, 1, 1) == -1);

    for (int i = 0; i < 256; i++) {
        rfm1_input_event_t event;
        CHECK(rfm1_pipe_pop_input(pipe, &event) == 0);
        CHECK(event.type == RFM1_INPUT_KEY && event.a == i && event.b == i * 2);
    }
    rfm1_input_event_t event;
    CHECK(rfm1_pipe_pop_input(pipe, &event) == -1);

    CHECK(rfm1_pipe_push_output(pipe, RFM1_OUTPUT_MIDI, 0x90, 60, 127) == 0);
    rfm1_output_event_t out;
    CHECK(rfm1_pipe_pop_output(pipe, &out) == 0);
    CHECK(out.type == RFM1_OUTPUT_MIDI && out.a == 0x90 && out.b == 60 && out.c == 127);
    CHECK(rfm1_pipe_pop_output(pipe, &out) == -1);

    rfm1_pipe_destroy(pipe);
    return 0;
}

typedef struct {
    rfm1_pipe_t *pipe;
    int blocks;
} writer_args_t;

static void *writer_main(void *arg)
{
    writer_args_t *args = arg;
    for (int b = 0; b < args->blocks; b++) {
        int16_t audio[128 * 2];
        for (int i = 0; i < 128; i++) {
            int16_t value = (int16_t)(b * 128 + i);
            audio[i * 2] = value;
            audio[i * 2 + 1] = value;
        }
        rfm1_pipe_push_audio(args->pipe, audio, 128);
    }
    return NULL;
}

static int test_pipe_threads(void)
{
    char err[128] = {0};
    rfm1_pipe_t *pipe = rfm1_pipe_create(44100, err, sizeof err);
    CHECK(pipe != NULL);

    const int blocks = 200;
    writer_args_t args = {pipe, blocks};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, writer_main, &args) == 0);

    float out[64 * 2];
    uint64_t frame_index = 0;
    while (frame_index < (uint64_t)blocks * 128) {
        if (rfm1_pipe_available(pipe) < 64)
            continue;
        CHECK(rfm1_pipe_read(pipe, out, 64) == 64);
        for (int i = 0; i < 64; i++) {
            float expected = (float)frame_index / 32768.0f;
            CHECK(fabsf(out[i * 2] - expected) < 0.001f);
            CHECK(out[i * 2] == out[i * 2 + 1]);
            frame_index++;
        }
    }
    pthread_join(thread, NULL);
    CHECK(rfm1_pipe_available(pipe) == 0);
    CHECK(rfm1_pipe_dropped(pipe) == 0);

    rfm1_pipe_destroy(pipe);
    return 0;
}

int main(void)
{
    if (test_spsc() || test_pipe_bypass() || test_pipe_src() || test_events() || test_pipe_threads())
        return 1;
    printf("PASS: all pipe tests\n");
    return 0;
}
