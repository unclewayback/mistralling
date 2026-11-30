/*
 * mts_esp.c - Pure Data port of the ODDSound MTS-ESP Max Package.
 *
 * Provides three objects sharing a single MTS-ESP client:
 *   [mts-mtof]   MIDI note to frequency (control rate)
 *   [mts-mtof~]  MIDI note to frequency (signal rate)
 *   [mts-ftom]   frequency to MIDI note
 *
 * Behaviour follows the Max package sources (MTS-ESP.mtof.c, MTS-ESP.mtof~.c,
 * MTS-ESP.ftom.c). In particular float MIDI note values are truncated to
 * int before lookup, as in the Max objects.
 *
 * Tuning queries go through libMTSClient.cpp, which connects to a running
 * MTS-ESP master via the system-installed libMTS dynamic library. When no
 * master is connected the objects fall back to 12-TET tuning.
 *
 * ISC licence applies (see libMTSClient.cpp header); original Max package:
 * https://github.com/ODDSound/MTS-ESP-Max-Package
 */

#include "m_pd.h"

#include <stdbool.h>

#include "libMTSClient.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* class_register() is required by Pd < 0.54 and does not exist afterwards */
#if defined(CLASS_BOX)
#define MTS_CLASS_REGISTER(c) class_register(CLASS_BOX, (c))
#else
#define MTS_CLASS_REGISTER(c) do {} while (0)
#endif

//////////////////////// tuning constants (as in the Max sources)

static double et[128];
static double iet[128];
static const double ratio_to_semitones = 17.31234049066756088832;

static void mts_init_tables(void)
{
    static int done = 0;
    int i;
    if (done)
        return;
    done = 1;
    for (i = 0; i < 128; i++) {
        et[i] = 440. * pow(2., (i - 69.) / 12.);
        iet[i] = 1. / et[i];
    }
}

//////////////////////// shared MTS-ESP client

/* One MTS client per binary, shared by every object instance, so a patch
 * appears as a single Client to the master (as with the Max package's
 * hidden MTS-ESP.mtsclient object). */

static MTSClient *g_mts_client = NULL;
static int g_mts_client_refs = 0;

static MTSClient *mts_client_acquire(void)
{
    if (!g_mts_client)
        g_mts_client = MTS_RegisterClient();
    if (g_mts_client)
        g_mts_client_refs++;
    return g_mts_client;
}

static void mts_client_release(void)
{
    if (g_mts_client && --g_mts_client_refs <= 0) {
        MTS_DeregisterClient(g_mts_client);
        g_mts_client = NULL;
        g_mts_client_refs = 0;
    }
}

//////////////////////// helper functions (identical to the Max sources)

static inline long clamp_note_value(long midinote)
{
    if (midinote < 0) {
        midinote = 0;
    }
    else if (midinote > 127) {
        midinote = 127;
    }
    return midinote;
}

static inline long clamp_channel_value(long midichannel)
{
    if (midichannel > 0 && midichannel <= 16) {
        return midichannel - 1;
    }
    return -1;
}

static inline double clamp_freq_value(double freq)
{
    if (freq > 0) {
        return freq;
    }
    return 0;
}

//////////////////////// mts-mtof

static t_class *mts_mtof_class;

typedef struct _mts_mtof
{
    t_object x_obj;
    MTSClient *x_client;
    long x_midinote;
    long *x_midinote_list;
    long x_midinote_list_size;
    long x_midichannel;
    long *x_midichannel_list;
    long x_midichannel_list_size;
    t_outlet *x_out_play;
    t_outlet *x_out_semitones;
    t_outlet *x_out_ratio;
    t_outlet *x_out_freq;
} t_mts_mtof;

static void mts_mtof_output_single(t_mts_mtof *x)
{
    long midinote = x->x_midinote;
    long midichannel = x->x_midichannel;

    if (x->x_client) {
        double freq = MTS_NoteToFrequency(x->x_client, (char)midinote, (signed char)midichannel);
        double ratio = 1.;
        double semitones = 0.;
        if (MTS_HasMaster(x->x_client)) {
            ratio = freq * iet[midinote];
            semitones = ratio_to_semitones * log(ratio);
        }
        outlet_float(x->x_out_play, !MTS_ShouldFilterNote(x->x_client, (char)midinote, (signed char)midichannel));
        outlet_float(x->x_out_semitones, semitones);
        outlet_float(x->x_out_ratio, ratio);
        outlet_float(x->x_out_freq, freq);
    }
    else {
        outlet_float(x->x_out_play, 1);
        outlet_float(x->x_out_semitones, 0.);
        outlet_float(x->x_out_ratio, 1.);
        outlet_float(x->x_out_freq, et[midinote]);
    }
}

static void mts_mtof_output_list(t_mts_mtof *x, long n, const long *midinotes)
{
    t_atom *out_list_play = (t_atom *)getbytes(n * sizeof(t_atom));
    t_atom *out_list_semitones = (t_atom *)getbytes(n * sizeof(t_atom));
    t_atom *out_list_ratio = (t_atom *)getbytes(n * sizeof(t_atom));
    t_atom *out_list_freq = (t_atom *)getbytes(n * sizeof(t_atom));
    long i;

    if (!out_list_play || !out_list_semitones || !out_list_ratio || !out_list_freq) {
        if (out_list_play)
            freebytes(out_list_play, n * sizeof(t_atom));
        if (out_list_semitones)
            freebytes(out_list_semitones, n * sizeof(t_atom));
        if (out_list_ratio)
            freebytes(out_list_ratio, n * sizeof(t_atom));
        if (out_list_freq)
            freebytes(out_list_freq, n * sizeof(t_atom));
        return;
    }

    for (i = 0; i < n; i++) {
        long midichannel = x->x_midichannel;
        if (i < x->x_midichannel_list_size && x->x_midichannel_list) {
            midichannel = x->x_midichannel_list[i];
        }
        if (x->x_client) {
            double freq = MTS_NoteToFrequency(x->x_client, (char)midinotes[i], (signed char)midichannel);
            double ratio = 1.;
            double semitones = 0.;
            if (MTS_HasMaster(x->x_client)) {
                ratio = freq * iet[midinotes[i]];
                semitones = ratio_to_semitones * log(ratio);
            }
            SETFLOAT(out_list_play + i, !MTS_ShouldFilterNote(x->x_client, (char)midinotes[i], (signed char)midichannel));
            SETFLOAT(out_list_semitones + i, semitones);
            SETFLOAT(out_list_ratio + i, ratio);
            SETFLOAT(out_list_freq + i, freq);
        }
        else {
            SETFLOAT(out_list_play + i, 1);
            SETFLOAT(out_list_semitones + i, 0.);
            SETFLOAT(out_list_ratio + i, 1.);
            SETFLOAT(out_list_freq + i, et[midinotes[i]]);
        }
    }

    outlet_list(x->x_out_play, &s_list, n, out_list_play);
    outlet_list(x->x_out_semitones, &s_list, n, out_list_semitones);
    outlet_list(x->x_out_ratio, &s_list, n, out_list_ratio);
    outlet_list(x->x_out_freq, &s_list, n, out_list_freq);

    freebytes(out_list_play, n * sizeof(t_atom));
    freebytes(out_list_semitones, n * sizeof(t_atom));
    freebytes(out_list_ratio, n * sizeof(t_atom));
    freebytes(out_list_freq, n * sizeof(t_atom));
}

static void mts_mtof_update_outlets(t_mts_mtof *x)
{
    if (x->x_midinote_list_size && x->x_midinote_list)
        mts_mtof_output_list(x, x->x_midinote_list_size, x->x_midinote_list);
    else
        mts_mtof_output_single(x);
}

static void mts_mtof_bang(t_mts_mtof *x)
{
    mts_mtof_update_outlets(x);
}

static void mts_mtof_float(t_mts_mtof *x, t_float f)
{
    if (x->x_midinote_list) {
        freebytes(x->x_midinote_list, x->x_midinote_list_size * sizeof(long));
        x->x_midinote_list = NULL;
    }
    x->x_midinote_list_size = 0;
    x->x_midinote = clamp_note_value((long)f);
    mts_mtof_update_outlets(x);
}

static void mts_mtof_list(t_mts_mtof *x, t_symbol *s, int argc, t_atom *argv)
{
    long *midinotes = (long *)getbytes(argc * sizeof(long));
    long i, n = 0;
    t_atom *ap;

    (void)s;
    if (!midinotes)
        return;

    for (i = 0, ap = argv; i < argc; i++, ap++) {
        if (ap->a_type == A_FLOAT) {
            midinotes[n++] = clamp_note_value((long)atom_getfloat(ap));
        }
    }

    if (n) {
        if (x->x_midinote_list) {
            freebytes(x->x_midinote_list, x->x_midinote_list_size * sizeof(long));
        }
        x->x_midinote_list = midinotes;
        x->x_midinote_list_size = n;
        mts_mtof_output_list(x, n, midinotes);
    }
    else {
        freebytes(midinotes, argc * sizeof(long));
    }
}

static void mts_mtof_setchannel(t_mts_mtof *x, t_symbol *s, int argc, t_atom *argv)
{
    long i, n = 0;
    t_atom *ap;

    (void)s;
    if (argc < 1)
        return;

    if (argc == 1) {
        if (argv[0].a_type != A_FLOAT)
            return;
        x->x_midichannel = clamp_channel_value((long)atom_getfloat(argv));
        if (x->x_midichannel_list) {
            freebytes(x->x_midichannel_list, x->x_midichannel_list_size * sizeof(long));
            x->x_midichannel_list = NULL;
        }
        x->x_midichannel_list_size = 0;
        return;
    }

    if (x->x_midichannel_list)
        freebytes(x->x_midichannel_list, x->x_midichannel_list_size * sizeof(long));
    x->x_midichannel_list = (long *)getbytes(argc * sizeof(long));
    if (!x->x_midichannel_list) {
        x->x_midichannel_list_size = 0;
        return;
    }
    for (i = 0, ap = argv; i < argc; i++, ap++) {
        if (ap->a_type == A_FLOAT) {
            x->x_midichannel_list[n++] = clamp_channel_value((long)atom_getfloat(ap));
        }
    }
    if (n) {
        x->x_midichannel_list_size = n;
        x->x_midichannel = x->x_midichannel_list[n - 1];
    }
    else {
        freebytes(x->x_midichannel_list, argc * sizeof(long));
        x->x_midichannel_list = NULL;
        x->x_midichannel_list_size = 0;
    }
}

static void *mts_mtof_new(void)
{
    t_mts_mtof *x = (t_mts_mtof *)pd_new(mts_mtof_class);

    x->x_client = mts_client_acquire();
    x->x_midinote = 69;
    x->x_midinote_list = NULL;
    x->x_midinote_list_size = 0;
    x->x_midichannel = -1;
    x->x_midichannel_list = NULL;
    x->x_midichannel_list_size = 0;
    inlet_new(&x->x_obj, &x->x_obj.ob_pd, &s_float, gensym("setch"));
    x->x_out_freq = outlet_new(&x->x_obj, &s_float);
    x->x_out_ratio = outlet_new(&x->x_obj, &s_float);
    x->x_out_semitones = outlet_new(&x->x_obj, &s_float);
    x->x_out_play = outlet_new(&x->x_obj, &s_float);
    return (void *)x;
}

static void mts_mtof_free(t_mts_mtof *x)
{
    if (x->x_midinote_list) {
        freebytes(x->x_midinote_list, x->x_midinote_list_size * sizeof(long));
    }
    if (x->x_midichannel_list) {
        freebytes(x->x_midichannel_list, x->x_midichannel_list_size * sizeof(long));
    }
    mts_client_release();
}

static void mts_mtof_setup(void)
{
    mts_mtof_class = class_new(gensym("mts-mtof"), (t_newmethod)mts_mtof_new,
        (t_method)mts_mtof_free, sizeof(t_mts_mtof), CLASS_DEFAULT, A_NULL);
    class_addbang(mts_mtof_class, (t_method)mts_mtof_bang);
    class_addfloat(mts_mtof_class, (t_method)mts_mtof_float);
    class_addlist(mts_mtof_class, (t_method)mts_mtof_list);
    class_addmethod(mts_mtof_class, (t_method)mts_mtof_setchannel, gensym("setch"), A_GIMME, 0);
    MTS_CLASS_REGISTER(mts_mtof_class);
}

//////////////////////// mts-mtof~

static t_class *mts_mtof_tilde_class;

typedef struct _mts_mtof_tilde
{
    t_object x_obj;
    MTSClient *x_client;
    t_float x_f;            /* midinote fallback for an unconnected left inlet */
    t_outlet *x_out_freq;
    t_outlet *x_out_ratio;
    t_outlet *x_out_semitones;
} t_mts_mtof_tilde;

static t_int *mts_mtof_tilde_perform(t_int *w)
{
    t_mts_mtof_tilde *x = (t_mts_mtof_tilde *)w[1];
    t_sample *in1 = (t_sample *)w[2];
    t_sample *in2 = (t_sample *)w[3];
    t_sample *out1 = (t_sample *)w[4];
    t_sample *out2 = (t_sample *)w[5];
    t_sample *out3 = (t_sample *)w[6];
    int sampleframes = (int)w[7];
    MTSClient *client = x->x_client;

    double last_freq = 0.;
    long last_midinote = -1;
    long last_midichannel = -1;
    double ratio = 1.;
    double semitones = 0.;

    while (sampleframes--) {
        long midinote = clamp_note_value((long)*in1);
        long midichannel = clamp_channel_value((long)*in2);
        if (client) {
            double freq = MTS_NoteToFrequency(client, (char)midinote, (signed char)midichannel);
            if (midinote != last_midinote || midichannel != last_midichannel || freq != last_freq) {
                if (MTS_HasMaster(client)) {
                    ratio = freq * iet[midinote];
                    semitones = ratio_to_semitones * log(ratio);
                }
                else {
                    ratio = 1.;
                    semitones = 0.;
                }
            }
            last_freq = freq;
            last_midinote = midinote;
            last_midichannel = midichannel;

            *out1++ = (t_sample)freq;
            *out2++ = (t_sample)ratio;
            *out3++ = (t_sample)semitones;
        }
        else {
            *out1++ = (t_sample)et[midinote];
            *out2++ = 1.;
            *out3++ = 0.;
        }
        in1++;
        in2++;
    }
    return (w + 8);
}

static void mts_mtof_tilde_dsp(t_mts_mtof_tilde *x, t_signal **sp)
{
    dsp_add(mts_mtof_tilde_perform, 7, x,
        sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[3]->s_vec, sp[4]->s_vec,
        (t_int)sp[0]->s_n);
}

static void *mts_mtof_tilde_new(void)
{
    t_mts_mtof_tilde *x = (t_mts_mtof_tilde *)pd_new(mts_mtof_tilde_class);

    x->x_client = mts_client_acquire();
    x->x_f = 69;
    inlet_new(&x->x_obj, &x->x_obj.ob_pd, &s_signal, &s_signal);
    x->x_out_freq = outlet_new(&x->x_obj, &s_signal);
    x->x_out_ratio = outlet_new(&x->x_obj, &s_signal);
    x->x_out_semitones = outlet_new(&x->x_obj, &s_signal);
    return (void *)x;
}

static void mts_mtof_tilde_free(t_mts_mtof_tilde *x)
{
    (void)x;
    mts_client_release();
}

static void mts_mtof_tilde_setup(void)
{
    mts_mtof_tilde_class = class_new(gensym("mts-mtof~"), (t_newmethod)mts_mtof_tilde_new,
        (t_method)mts_mtof_tilde_free, sizeof(t_mts_mtof_tilde), CLASS_DEFAULT, A_NULL);
    class_addmethod(mts_mtof_tilde_class, (t_method)mts_mtof_tilde_dsp, gensym("dsp"), A_CANT, 0);
    CLASS_MAINSIGNALIN(mts_mtof_tilde_class, t_mts_mtof_tilde, x_f);
    MTS_CLASS_REGISTER(mts_mtof_tilde_class);
}

//////////////////////// mts-ftom

static t_class *mts_ftom_class;

typedef struct _mts_ftom
{
    t_object x_obj;
    MTSClient *x_client;
    double x_freq;
    double *x_freq_list;
    long x_freq_list_size;
    long x_midichannel;
    long *x_midichannel_list;
    long x_midichannel_list_size;
    t_outlet *x_out_midichannel;
    t_outlet *x_out_midinote;
} t_mts_ftom;

static void mts_ftom_output_single(t_mts_ftom *x)
{
    long midichannel = x->x_midichannel;

    if (x->x_client) {
        if (midichannel & ~15) {
            signed char chan = 0;
            long note = MTS_FrequencyToNoteAndChannel(x->x_client, x->x_freq, &chan);
            outlet_float(x->x_out_midichannel, chan + 1);
            outlet_float(x->x_out_midinote, note);
        }
        else {
            outlet_float(x->x_out_midichannel, midichannel + 1);
            outlet_float(x->x_out_midinote, MTS_FrequencyToNote(x->x_client, x->x_freq, (signed char)midichannel));
        }
    }
    else {
        if (midichannel & ~15)
            midichannel = 0;
        outlet_float(x->x_out_midichannel, midichannel + 1);
        outlet_float(x->x_out_midinote, MTS_FrequencyToNote(NULL, x->x_freq, (signed char)midichannel));
    }
}

static void mts_ftom_output_list(t_mts_ftom *x, long n, const double *freqs)
{
    t_atom *out_list_midichannel = (t_atom *)getbytes(n * sizeof(t_atom));
    t_atom *out_list_midinote = (t_atom *)getbytes(n * sizeof(t_atom));
    long i;

    if (!out_list_midichannel || !out_list_midinote) {
        if (out_list_midichannel)
            freebytes(out_list_midichannel, n * sizeof(t_atom));
        if (out_list_midinote)
            freebytes(out_list_midinote, n * sizeof(t_atom));
        return;
    }

    for (i = 0; i < n; i++) {
        long midichannel = x->x_midichannel;
        if (i < x->x_midichannel_list_size && x->x_midichannel_list) {
            midichannel = x->x_midichannel_list[i];
        }
        if (x->x_client) {
            if (midichannel & ~15) {
                signed char chan = 0;
                SETFLOAT(out_list_midinote + i, MTS_FrequencyToNoteAndChannel(x->x_client, freqs[i], &chan));
                midichannel = chan;
            }
            else {
                SETFLOAT(out_list_midinote + i, MTS_FrequencyToNote(x->x_client, freqs[i], (signed char)midichannel));
            }
            SETFLOAT(out_list_midichannel + i, midichannel + 1);
        }
        else {
            if (midichannel & ~15)
                midichannel = 0;
            SETFLOAT(out_list_midinote + i, MTS_FrequencyToNote(NULL, freqs[i], (signed char)midichannel));
            SETFLOAT(out_list_midichannel + i, midichannel + 1);
        }
    }

    outlet_list(x->x_out_midichannel, &s_list, n, out_list_midichannel);
    outlet_list(x->x_out_midinote, &s_list, n, out_list_midinote);

    freebytes(out_list_midichannel, n * sizeof(t_atom));
    freebytes(out_list_midinote, n * sizeof(t_atom));
}

static void mts_ftom_update_outlets(t_mts_ftom *x)
{
    if (x->x_freq_list_size && x->x_freq_list)
        mts_ftom_output_list(x, x->x_freq_list_size, x->x_freq_list);
    else
        mts_ftom_output_single(x);
}

static void mts_ftom_bang(t_mts_ftom *x)
{
    mts_ftom_update_outlets(x);
}

static void mts_ftom_float(t_mts_ftom *x, t_float f)
{
    if (x->x_freq_list) {
        freebytes(x->x_freq_list, x->x_freq_list_size * sizeof(double));
        x->x_freq_list = NULL;
    }
    x->x_freq_list_size = 0;
    x->x_freq = clamp_freq_value((double)f);
    mts_ftom_update_outlets(x);
}

static void mts_ftom_list(t_mts_ftom *x, t_symbol *s, int argc, t_atom *argv)
{
    double *freqs = (double *)getbytes(argc * sizeof(double));
    long i, n = 0;
    t_atom *ap;

    (void)s;
    if (!freqs)
        return;

    for (i = 0, ap = argv; i < argc; i++, ap++) {
        if (ap->a_type == A_FLOAT) {
            freqs[n++] = clamp_freq_value((double)atom_getfloat(ap));
        }
    }

    if (n) {
        if (x->x_freq_list) {
            freebytes(x->x_freq_list, x->x_freq_list_size * sizeof(double));
        }
        x->x_freq_list = freqs;
        x->x_freq_list_size = n;
        mts_ftom_output_list(x, n, freqs);
    }
    else {
        freebytes(freqs, argc * sizeof(double));
    }
}

static void mts_ftom_setchannel(t_mts_ftom *x, t_symbol *s, int argc, t_atom *argv)
{
    long i, n = 0;
    t_atom *ap;

    (void)s;
    if (argc < 1)
        return;

    if (argc == 1) {
        if (argv[0].a_type != A_FLOAT)
            return;
        x->x_midichannel = clamp_channel_value((long)atom_getfloat(argv));
        if (x->x_midichannel_list) {
            freebytes(x->x_midichannel_list, x->x_midichannel_list_size * sizeof(long));
            x->x_midichannel_list = NULL;
        }
        x->x_midichannel_list_size = 0;
        return;
    }

    if (x->x_midichannel_list)
        freebytes(x->x_midichannel_list, x->x_midichannel_list_size * sizeof(long));
    x->x_midichannel_list = (long *)getbytes(argc * sizeof(long));
    if (!x->x_midichannel_list) {
        x->x_midichannel_list_size = 0;
        return;
    }
    for (i = 0, ap = argv; i < argc; i++, ap++) {
        if (ap->a_type == A_FLOAT) {
            x->x_midichannel_list[n++] = clamp_channel_value((long)atom_getfloat(ap));
        }
    }
    if (n) {
        x->x_midichannel_list_size = n;
        x->x_midichannel = x->x_midichannel_list[n - 1];
    }
    else {
        freebytes(x->x_midichannel_list, argc * sizeof(long));
        x->x_midichannel_list = NULL;
        x->x_midichannel_list_size = 0;
    }
}

static void *mts_ftom_new(void)
{
    t_mts_ftom *x = (t_mts_ftom *)pd_new(mts_ftom_class);

    x->x_client = mts_client_acquire();
    x->x_freq = 440.;
    x->x_freq_list = NULL;
    x->x_freq_list_size = 0;
    x->x_midichannel = -1;
    x->x_midichannel_list = NULL;
    x->x_midichannel_list_size = 0;
    inlet_new(&x->x_obj, &x->x_obj.ob_pd, &s_float, gensym("setch"));
    x->x_out_midinote = outlet_new(&x->x_obj, &s_float);
    x->x_out_midichannel = outlet_new(&x->x_obj, &s_float);
    return (void *)x;
}

static void mts_ftom_free(t_mts_ftom *x)
{
    if (x->x_freq_list) {
        freebytes(x->x_freq_list, x->x_freq_list_size * sizeof(double));
    }
    if (x->x_midichannel_list) {
        freebytes(x->x_midichannel_list, x->x_midichannel_list_size * sizeof(long));
    }
    mts_client_release();
}

static void mts_ftom_setup(void)
{
    mts_ftom_class = class_new(gensym("mts-ftom"), (t_newmethod)mts_ftom_new,
        (t_method)mts_ftom_free, sizeof(t_mts_ftom), CLASS_DEFAULT, A_NULL);
    class_addbang(mts_ftom_class, (t_method)mts_ftom_bang);
    class_addfloat(mts_ftom_class, (t_method)mts_ftom_float);
    class_addlist(mts_ftom_class, (t_method)mts_ftom_list);
    class_addmethod(mts_ftom_class, (t_method)mts_ftom_setchannel, gensym("setch"), A_GIMME, 0);
    MTS_CLASS_REGISTER(mts_ftom_class);
}

//////////////////////// library setup

void mts_esp_setup(void)
{
    mts_init_tables();
    mts_mtof_setup();
    mts_mtof_tilde_setup();
    mts_ftom_setup();
}

void setup(void)
{
    mts_esp_setup();
}
