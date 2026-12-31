#include "m_pd.h"

#include "rfm1_loader.h"
#include "rfm1_pipe.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef SETFLOAT
#define SETFLOAT SET_FLOAT
#endif
#ifndef SETSYMBOL
#define SETSYMBOL SET_SYMBOL
#endif

#define FM1_MAX_BLOCK 512
#define FM1_CMD_NONE 0
#define FM1_CMD_LOAD 1
#define FM1_CMD_QUIT 2

typedef struct t_fm1_core {
    t_object x_obj;
    t_outlet *out_events;
    t_clock *clock;
    rfm1_pipe_t *pipe;
    pthread_t thread;
    pthread_mutex_t load_mutex;
    char load_path[1024];
    char status_text[256];
    atomic_int cmd;
    atomic_int thread_running;
    atomic_int active;
    atomic_uint sample_rate;
    atomic_int reconfig;
    uint32_t midi_pending;
    int midi_pending_valid;
    int halted_reported;
    float io_buf[FM1_MAX_BLOCK * 2];
} t_fm1_core;

static t_class *fm1_core_class;

static void fm1_core_request_load(t_fm1_core *x, const char *path)
{
    pthread_mutex_lock(&x->load_mutex);
    snprintf(x->load_path, sizeof x->load_path, "%s", path);
    atomic_store_explicit(&x->cmd, FM1_CMD_LOAD, memory_order_release);
    pthread_mutex_unlock(&x->load_mutex);
}

static void fm1_core_report(t_fm1_core *x, const char *text)
{
    pthread_mutex_lock(&x->load_mutex);
    snprintf(x->status_text, sizeof x->status_text, "%s", text);
    pthread_mutex_unlock(&x->load_mutex);
    rfm1_pipe_push_output(x->pipe, RFM1_OUTPUT_STATUS, 0, 0, 0);
}

static void fm1_core_apply_input(t_fm1_core *x, rfm1_core_t *core, const rfm1_input_event_t *event)
{
    switch (event->type) {
    case RFM1_INPUT_KEY:
        rfm1_core_key(core, (uint32_t)event->a, event->b != 0);
        break;
    case RFM1_INPUT_BUTTON:
        rfm1_core_button(core, (uint32_t)event->a, event->b != 0);
        break;
    case RFM1_INPUT_ENC:
        rfm1_core_enc(core, (uint32_t)event->a, event->b);
        break;
    case RFM1_INPUT_MIDI: {
        uint32_t pkt;
        memcpy(&pkt, &event->a, sizeof pkt);
        if (rfm1_core_midi_in(core, pkt) == 0) {
            x->midi_pending = pkt;
            x->midi_pending_valid = 1;
        }
        break;
    }
    }
}

static void fm1_core_sleep_ms(struct timespec *next, long ms)
{
    next->tv_nsec += ms * 1000000L;
    if (next->tv_nsec >= 1000000000L) {
        next->tv_nsec -= 1000000000L;
        next->tv_sec++;
    }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, next, NULL);
}

static void *fm1_core_thread(void *arg)
{
    t_fm1_core *x = arg;
    rfm1_core_t *core = NULL;
    struct timespec next;
    uint32_t ms_count = 0;
    clock_gettime(CLOCK_MONOTONIC, &next);

    while (atomic_load_explicit(&x->thread_running, memory_order_acquire)) {
        int cmd = atomic_load_explicit(&x->cmd, memory_order_acquire);
        if (cmd == FM1_CMD_QUIT)
            break;
        if (cmd == FM1_CMD_LOAD) {
            char path[1024];
            int take = 0;
            pthread_mutex_lock(&x->load_mutex);
            if (atomic_load_explicit(&x->cmd, memory_order_relaxed) == FM1_CMD_LOAD) {
                memcpy(path, x->load_path, sizeof path);
                atomic_store_explicit(&x->cmd, FM1_CMD_NONE, memory_order_relaxed);
                take = 1;
            }
            pthread_mutex_unlock(&x->load_mutex);
            if (take) {
                atomic_store_explicit(&x->active, 0, memory_order_release);
                if (core) {
                    rfm1_core_free(core);
                    core = NULL;
                }
                char err[256] = {0};
                core = rfm1_core_load(path, err, sizeof err);
                if (core) {
                    char text[256];
                    snprintf(text, sizeof text, "loaded %s %s %s", rfm1_core_id(core), rfm1_core_name(core),
                             rfm1_core_version(core));
                    fm1_core_report(x, text);
                    x->halted_reported = 0;
                    x->midi_pending_valid = 0;
                    rfm1_pipe_reset(x->pipe);
                    atomic_store_explicit(&x->active, 1, memory_order_release);
                } else {
                    char text[300];
                    snprintf(text, sizeof text, "load failed: %s", err);
                    fm1_core_report(x, text);
                }
                clock_gettime(CLOCK_MONOTONIC, &next);
            }
        }
        if (!core) {
            fm1_core_sleep_ms(&next, 10);
            continue;
        }

        if (atomic_exchange_explicit(&x->reconfig, 0, memory_order_acq_rel))
            rfm1_pipe_set_rate(x->pipe, atomic_load_explicit(&x->sample_rate, memory_order_relaxed));

        if (x->midi_pending_valid) {
            if (rfm1_core_midi_in(core, x->midi_pending) != 0)
                x->midi_pending_valid = 0;
        }

        rfm1_input_event_t event;
        while (rfm1_pipe_pop_input(x->pipe, &event) == 0)
            fm1_core_apply_input(x, core, &event);

        int16_t audio[RFM1_BLOCK * 2];
        uint32_t frames = rfm1_core_step_ms(core, audio);
        if (frames)
            rfm1_pipe_push_audio(x->pipe, audio, frames);

        uint32_t pkt;
        while (rfm1_core_midi_out_take(core, &pkt))
            rfm1_pipe_push_output(x->pipe, RFM1_OUTPUT_MIDI, (int32_t)pkt, 0, 0);

        if ((ms_count++ & 63) == 0 && !x->halted_reported && rfm1_core_halted(core)) {
            x->halted_reported = 1;
            rfm1_pipe_push_output(x->pipe, RFM1_OUTPUT_HALTED, 0, 0, 0);
        }

        fm1_core_sleep_ms(&next, 1);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t behind = (int64_t)(now.tv_sec - next.tv_sec) * 1000 + (now.tv_nsec - next.tv_nsec) / 1000000;
        if (behind > 50) {
            next = now;
            next.tv_nsec += 1000000L;
            if (next.tv_nsec >= 1000000000L) {
                next.tv_nsec -= 1000000000L;
                next.tv_sec++;
            }
        }
    }

    if (core)
        rfm1_core_free(core);
    atomic_store_explicit(&x->active, 0, memory_order_release);
    return NULL;
}

static t_int *fm1_core_perform(t_int *w)
{
    t_fm1_core *x = (t_fm1_core *)w[1];
    t_sample *left = (t_sample *)w[2];
    t_sample *right = (t_sample *)w[3];
    int n = (int)w[4];

    if (!atomic_load_explicit(&x->active, memory_order_acquire)) {
        for (int i = 0; i < n; i++)
            left[i] = right[i] = 0;
        return w + 5;
    }

    int done = 0;
    while (done < n) {
        int chunk = n - done;
        if (chunk > FM1_MAX_BLOCK)
            chunk = FM1_MAX_BLOCK;
        rfm1_pipe_read(x->pipe, x->io_buf, (uint32_t)chunk);
        for (int i = 0; i < chunk; i++) {
            left[done + i] = x->io_buf[i * 2];
            right[done + i] = x->io_buf[i * 2 + 1];
        }
        done += chunk;
    }
    return w + 5;
}

static void fm1_core_dsp(t_fm1_core *x, t_signal **sp)
{
    uint32_t sr = (uint32_t)sp[0]->s_sr;
    if (sr && sr != rfm1_pipe_out_rate(x->pipe)) {
        atomic_store_explicit(&x->sample_rate, sr, memory_order_relaxed);
        atomic_store_explicit(&x->reconfig, 1, memory_order_release);
    }
    dsp_add(fm1_core_perform, 4, x, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
}

static void fm1_core_poll(t_fm1_core *x)
{
    rfm1_output_event_t event;
    while (rfm1_pipe_pop_output(x->pipe, &event) == 0) {
        if (event.type == RFM1_OUTPUT_MIDI) {
            uint32_t pkt = (uint32_t)event.a;
            t_atom midi[3];
            SETFLOAT(&midi[0], (pkt >> 8) & 0xFF);
            SETFLOAT(&midi[1], (pkt >> 16) & 0xFF);
            SETFLOAT(&midi[2], (pkt >> 24) & 0xFF);
            outlet_anything(x->out_events, gensym("midi"), 3, midi);
        } else if (event.type == RFM1_OUTPUT_HALTED) {
            post("fm1_core~: firmware halted");
            t_atom status;
            SETSYMBOL(&status, gensym("halted"));
            outlet_anything(x->out_events, gensym("status"), 1, &status);
        } else if (event.type == RFM1_OUTPUT_STATUS) {
            char text[256];
            pthread_mutex_lock(&x->load_mutex);
            memcpy(text, x->status_text, sizeof text);
            pthread_mutex_unlock(&x->load_mutex);
            post("fm1_core~: %s", text);
            t_atom status;
            SETSYMBOL(&status, gensym(text));
            outlet_anything(x->out_events, gensym("status"), 1, &status);
        }
    }
    clock_delay(x->clock, 20);
}

static void fm1_core_anything(t_fm1_core *x, t_symbol *s, int argc, t_atom *argv)
{
    if (s == gensym("key") && argc >= 2) {
        rfm1_pipe_push_input(x->pipe, RFM1_INPUT_KEY, (int32_t)atom_getfloat(argv),
                             (int32_t)atom_getfloat(argv + 1) != 0);
    } else if (s == gensym("btn") && argc >= 2) {
        rfm1_pipe_push_input(x->pipe, RFM1_INPUT_BUTTON, (int32_t)atom_getfloat(argv),
                             (int32_t)atom_getfloat(argv + 1) != 0);
    } else if (s == gensym("enc") && argc >= 2) {
        rfm1_pipe_push_input(x->pipe, RFM1_INPUT_ENC, (int32_t)atom_getfloat(argv),
                             (int32_t)atom_getfloat(argv + 1));
    } else if (s == gensym("midi") && argc >= 3) {
        int b1 = (int)atom_getfloat(argv) & 0xFF;
        int b2 = (int)atom_getfloat(argv + 1) & 0xFF;
        int b3 = (int)atom_getfloat(argv + 2) & 0xFF;
        uint32_t cin = (b1 >= 0x80 && b1 < 0xF0) ? (uint32_t)(b1 >> 4) : 0xF;
        uint32_t pkt = cin | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
        int32_t packed;
        memcpy(&packed, &pkt, sizeof pkt);
        rfm1_pipe_push_input(x->pipe, RFM1_INPUT_MIDI, packed, 0);
    } else if (s == gensym("load") && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        fm1_core_request_load(x, argv[0].a_w.w_symbol->s_name);
    } else {
        pd_error(x, "fm1_core~: don't know how to %s", s->s_name);
    }
}

static void *fm1_core_new(t_symbol *s, int argc, t_atom *argv)
{
    if (argc < 2 || argv[0].a_type != A_SYMBOL || argv[1].a_type != A_SYMBOL) {
        pd_error(0, "fm1_core~: usage: [fm1_core~ <name> <firmware.rfm1>]");
        return NULL;
    }

    char err[256] = {0};
    t_fm1_core *x = (t_fm1_core *)pd_new(fm1_core_class);
    outlet_new(&x->x_obj, &s_signal);
    outlet_new(&x->x_obj, &s_signal);
    x->out_events = outlet_new(&x->x_obj, &s_anything);
    x->clock = clock_new(x, (t_method)fm1_core_poll);
    x->pipe = rfm1_pipe_create((uint32_t)sys_getsr(), err, sizeof err);
    if (!x->pipe) {
        pd_error(x, "fm1_core~: %s", err);
        clock_free(x->clock);
        return NULL;
    }
    pthread_mutex_init(&x->load_mutex, NULL);
    atomic_init(&x->cmd, FM1_CMD_NONE);
    atomic_init(&x->thread_running, 1);
    atomic_init(&x->active, 0);
    atomic_init(&x->sample_rate, (unsigned)sys_getsr());
    atomic_init(&x->reconfig, 0);
    x->midi_pending_valid = 0;
    x->halted_reported = 0;

    fm1_core_request_load(x, argv[1].a_w.w_symbol->s_name);
    if (pthread_create(&x->thread, NULL, fm1_core_thread, x) != 0) {
        pd_error(x, "fm1_core~: cannot start core thread");
        atomic_store(&x->thread_running, 0);
        rfm1_pipe_destroy(x->pipe);
        clock_free(x->clock);
        pthread_mutex_destroy(&x->load_mutex);
        return NULL;
    }
    clock_delay(x->clock, 50);
    return x;
}

static void fm1_core_free(t_fm1_core *x)
{
    clock_unset(x->clock);
    atomic_store_explicit(&x->cmd, FM1_CMD_QUIT, memory_order_release);
    atomic_store_explicit(&x->thread_running, 0, memory_order_release);
    pthread_join(x->thread, NULL);
    rfm1_pipe_destroy(x->pipe);
    clock_free(x->clock);
    pthread_mutex_destroy(&x->load_mutex);
}

void fm1_core_tilde_setup(void)
{
    union fm1_constructor {
        void *(*fn)(t_symbol *, int, t_atom *);
        t_newmethod method;
    } constructor;
    constructor.fn = fm1_core_new;
    fm1_core_class = class_new(gensym("fm1_core~"), constructor.method, (t_method)fm1_core_free,
                               sizeof(t_fm1_core), CLASS_DEFAULT, A_GIMME, 0);
    class_addmethod(fm1_core_class, (t_method)fm1_core_dsp, gensym("dsp"), A_CANT, 0);
    class_addmethod(fm1_core_class, (t_method)fm1_core_anything, gensym("anything"), A_GIMME, 0);
    class_sethelpsymbol(fm1_core_class, gensym("fm1_core~-help"));
}
