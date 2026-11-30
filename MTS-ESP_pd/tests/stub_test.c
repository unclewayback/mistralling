/*
 * Stub-based smoke test for mts_esp.c.
 *
 * Emulates the small subset of the Pd API that mts_esp.c uses, so the object
 * logic can be exercised without a running Pd. libMTSClient runs in offline
 * mode here (no libMTS installed), so tuning queries must return 12-TET.
 *
 * Build and run:  make test
 */

#define PD_CLASS_DEF 1
#include "m_pd.h"
#undef class_new

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- symbols ---------------- */

t_symbol s_float = { "float", 0 };
t_symbol s_list = { "list", 0 };
t_symbol s_signal = { "signal", 0 };

#define MAX_SYMS 64
static char g_sym_names[MAX_SYMS][64];
static t_symbol g_syms[MAX_SYMS];
static int g_sym_count = 0;

t_symbol *gensym(const char *s)
{
    int i;
    for (i = 0; i < g_sym_count; i++)
        if (!strcmp(g_sym_names[i], s))
            return &g_syms[i];
    strcpy(g_sym_names[g_sym_count], s);
    g_syms[g_sym_count].s_name = g_sym_names[g_sym_count];
    g_syms[g_sym_count].s_thing = 0;
    return &g_syms[g_sym_count++];
}

/* ---------------- classes and objects ---------------- */

typedef void (*t_floatmsg)(t_pd *, t_float);
typedef void (*t_listmsg)(t_pd *, t_symbol *, int, t_atom *);
typedef void (*t_bangmsg)(t_pd *);
typedef void (*t_gimmemethod)(t_pd *, t_symbol *, int, t_atom *);
typedef void (*t_dspmethod)(t_pd *, t_signal **);

typedef struct _stubclass
{
    const char *name;
    size_t size;
    t_newmethod newmethod;
    t_method freemethod;
    t_method bangmethod;
    t_method floatmethod;
    t_method listmethod;
    t_method anymethod;
    t_symbol *anymethod_sel;
} t_stubclass;

struct _class { char pad; };
typedef void (*t_freemsg)(t_pd *);
typedef void *(*t_newmsg)(void);

#define MAX_CLASSES 8
static t_stubclass *g_classes[MAX_CLASSES];
static int g_class_count = 0;

t_class *class_new(t_symbol *name, t_newmethod newmethod, t_method freemethod,
    size_t size, int flags, t_atomtype arg1, ...)
{
    t_stubclass *c = (t_stubclass *)calloc(1, sizeof(t_stubclass));
    (void)flags; (void)arg1;
    c->name = name->s_name;
    c->size = size;
    c->newmethod = newmethod;
    c->freemethod = freemethod;
    g_classes[g_class_count++] = c;
    return (t_class *)c;
}

void class_addbang(t_class *cls, t_method m)
{
    ((t_stubclass *)cls)->bangmethod = m;
}

void class_doaddfloat(t_class *cls, t_method m)
{
    ((t_stubclass *)cls)->floatmethod = m;
}

void class_addlist(t_class *cls, t_method m)
{
    ((t_stubclass *)cls)->listmethod = m;
}

void class_addmethod(t_class *cls, t_method m, t_symbol *sel, t_atomtype arg1, ...)
{
    (void)arg1;
    ((t_stubclass *)cls)->anymethod = m;
    ((t_stubclass *)cls)->anymethod_sel = sel;
}

void class_domainsignalin(t_class *c, int onset)
{
    (void)c; (void)onset;
}

t_pd *pd_new(t_class *cls)
{
    t_stubclass *c = (t_stubclass *)cls;
    t_pd *x = (t_pd *)calloc(1, c->size);
    *(t_stubclass **)x = c;
    return x;
}

static void pd_free_stub(t_pd *x)
{
    t_stubclass *c = *(t_stubclass **)x;
    if (c->freemethod)
        ((t_freemsg)c->freemethod)(x);
    free(x);
}

/* ---------------- inlets and outlets ---------------- */

typedef struct _stuboutlet { int index; } t_stuboutlet;
struct _outlet { char pad; };
struct _inlet { char pad; };

#define MAX_OUTLETS 32
static t_sample g_last_float[MAX_OUTLETS];
static t_sample g_last_list[MAX_OUTLETS][64];
static int g_last_list_size[MAX_OUTLETS];

t_inlet *inlet_new(t_object *owner, t_pd *dest, t_symbol *s1, t_symbol *s2)
{
    (void)owner; (void)dest; (void)s1; (void)s2;
    return (t_inlet *)calloc(1, sizeof(t_stuboutlet));
}

static int g_outlet_index = 0;

t_outlet *outlet_new(t_object *owner, t_symbol *type)
{
    t_stuboutlet *o = (t_stuboutlet *)calloc(1, sizeof(t_stuboutlet));
    (void)owner; (void)type;
    o->index = g_outlet_index++;
    return (t_outlet *)o;
}

void outlet_float(t_outlet *op, t_float f)
{
    g_last_float[((t_stuboutlet *)op)->index] = (t_sample)f;
}

void outlet_list(t_outlet *op, t_symbol *s, int argc, t_atom *argv)
{
    int i;
    int idx = ((t_stuboutlet *)op)->index;
    (void)s;
    g_last_list_size[idx] = argc;
    for (i = 0; i < argc && i < 64; i++)
        g_last_list[idx][i] = atom_getfloat(argv + i);
}

t_float atom_getfloat(const t_atom *a)
{
    return (a->a_type == A_FLOAT) ? a->a_w.w_float : 0;
}

/* ---------------- memory and dsp ---------------- */

void *getbytes(size_t n) { return malloc(n ? n : 1); }
void freebytes(void *p, size_t n) { (void)n; free(p); }

static t_perfroutine g_dsp_fn = 0;
static t_int *g_dsp_w = 0;

void dsp_add(t_perfroutine fn, int n, ...)
{
    va_list ap;
    int i;
    free(g_dsp_w);
    g_dsp_w = (t_int *)calloc((size_t)n + 1, sizeof(t_int));
    g_dsp_w[0] = n;
    va_start(ap, n);
    for (i = 1; i <= n; i++)
        g_dsp_w[i] = va_arg(ap, t_int);
    va_end(ap);
    g_dsp_fn = fn;
}

/* ---------------- test helpers ---------------- */

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } \
} while (0)

static void reset_outlet_counter(void)
{
    g_outlet_index = 0;
}

static void reset_outlets(void)
{
    memset(g_last_float, 0, sizeof(g_last_float));
    memset(g_last_list, 0, sizeof(g_last_list));
    memset(g_last_list_size, 0, sizeof(g_last_list_size));
}

static void set_atom_float(t_atom *a, t_float f)
{
    a->a_type = A_FLOAT;
    a->a_w.w_float = f;
}

static int close_to(t_sample a, double b)
{
    double scale = fabs(b) > 1.0 ? fabs(b) : 1.0;
    return fabs(a - b) <= 1e-5 * scale;
}

/* ---------------- tests ---------------- */

extern void mts_esp_setup(void);

int main(void)
{
    t_pd *mtof, *mtof_tilde, *ftom;
    t_stubclass *mtof_c, *mtof_tilde_c, *ftom_c;
    t_atom argv[8];
    t_sample in1[4] = { 69, 60, 69.9, 127.5 };
    t_sample in2[4] = { 0, 0, 0, 0 };
    t_sample out1[4] = { 0, 0, 0, 0 };
    t_sample out2[4] = { 0, 0, 0, 0 };
    t_sample out3[4] = { 0, 0, 0, 0 };

    mts_esp_setup();

    CHECK(g_class_count == 3);
    mtof_c = g_classes[0];
    mtof_tilde_c = g_classes[1];
    ftom_c = g_classes[2];
    CHECK(mtof_c && !strcmp(mtof_c->name, "mts-mtof"));
    CHECK(mtof_tilde_c && !strcmp(mtof_tilde_c->name, "mts-mtof~"));
    CHECK(ftom_c && !strcmp(ftom_c->name, "mts-ftom"));

    /* ---- mts-mtof: single note, offline 12-TET fallback ---- */
    reset_outlet_counter();
    mtof = (t_pd *)((t_newmsg)mtof_c->newmethod)();
    reset_outlets();
    ((t_floatmsg)mtof_c->floatmethod)(mtof, 69.0);
    CHECK(close_to(g_last_float[0], 440.0));   /* frequency outlet */
    CHECK(close_to(g_last_float[1], 1.0));     /* ratio outlet */
    CHECK(close_to(g_last_float[2], 0.0));     /* semitones outlet */
    CHECK(close_to(g_last_float[3], 1.0));     /* play flag outlet */

    reset_outlets();
    ((t_floatmsg)mtof_c->floatmethod)(mtof, 60.0);
    CHECK(close_to(g_last_float[0], 261.6255653));
    CHECK(close_to(g_last_float[3], 1.0));

    /* truncation of float notes */
    reset_outlets();
    ((t_floatmsg)mtof_c->floatmethod)(mtof, 69.9);
    CHECK(close_to(g_last_float[0], 440.0));
    reset_outlets();
    ((t_floatmsg)mtof_c->floatmethod)(mtof, -3.7);
    CHECK(close_to(g_last_float[0], 8.1757989)); /* clamped to note 0 */

    /* note list */
    reset_outlets();
    set_atom_float(&argv[0], 60);
    set_atom_float(&argv[1], 64);
    set_atom_float(&argv[2], 67);
    ((t_listmsg)mtof_c->listmethod)(mtof, &s_list, 3, argv);
    CHECK(g_last_list_size[0] == 3);
    CHECK(close_to(g_last_list[0][0], 261.6255653));
    CHECK(close_to(g_last_list[0][1], 329.6275569));
    CHECK(close_to(g_last_list[0][2], 391.9954360));
    CHECK(g_last_list_size[3] == 3);
    CHECK(close_to(g_last_list[3][0], 1.0));

    /* bang re-outputs the stored list */
    reset_outlets();
    ((t_bangmsg)mtof_c->bangmethod)(mtof);
    CHECK(g_last_list_size[0] == 3);
    CHECK(close_to(g_last_list[0][1], 329.6275569));

    /* channel list on right inlet, then single note again */
    set_atom_float(&argv[0], 1);
    set_atom_float(&argv[1], 2);
    ((t_gimmemethod)mtof_c->anymethod)(mtof, mtof_c->anymethod_sel, 2, argv);
    reset_outlets();
    ((t_floatmsg)mtof_c->floatmethod)(mtof, 69.0);
    CHECK(close_to(g_last_float[0], 440.0));

    pd_free_stub(mtof);

    /* ---- mts-mtof~: perform loop ---- */
    reset_outlet_counter();
    mtof_tilde = (t_pd *)((t_newmsg)mtof_tilde_c->newmethod)();
    CHECK(g_dsp_fn == 0); /* dsp not invoked by stub pd_new */
    {
        t_signal sigs[5];
        t_signal *sp[5];
        int i;
        for (i = 0; i < 5; i++) {
            memset(&sigs[i], 0, sizeof(t_signal));
            sigs[i].s_n = 4;
            sp[i] = &sigs[i];
        }
        sigs[0].s_vec = in1;
        sigs[1].s_vec = in2;
        sigs[2].s_vec = out1;
        sigs[3].s_vec = out2;
        sigs[4].s_vec = out3;
        ((t_dspmethod)mtof_tilde_c->anymethod)(mtof_tilde, sp);
    }
    CHECK(g_dsp_fn != 0);
    g_dsp_fn(g_dsp_w);
    CHECK(close_to(out1[0], 440.0));
    CHECK(close_to(out1[1], 261.6255653));
    CHECK(close_to(out1[2], 440.0));         /* 69.9 truncated to 69 */
    CHECK(close_to(out1[3], 12543.853951));  /* 127.5 clamped to 127 */
    CHECK(close_to(out2[0], 1.0));
    CHECK(close_to(out3[0], 0.0));
    pd_free_stub(mtof_tilde);

    /* ---- mts-ftom: frequency to note, offline ---- */
    reset_outlet_counter();
    ftom = (t_pd *)((t_newmsg)ftom_c->newmethod)();
    reset_outlets();
    ((t_floatmsg)ftom_c->floatmethod)(ftom, 440.0);
    /* outlet creation order: midinote (index 0), midichannel (index 1) */
    CHECK(close_to(g_last_float[0], 69.0));
    CHECK(close_to(g_last_float[1], 1.0)); /* unknown channel: lib prescribes channel 1 */

    reset_outlets();
    ((t_floatmsg)ftom_c->floatmethod)(ftom, 500.0);
    CHECK(close_to(g_last_float[0], 71.0));

    reset_outlets();
    ((t_floatmsg)ftom_c->floatmethod)(ftom, -5.0);
    CHECK(close_to(g_last_float[0], 0.0)); /* clamped freq 0 -> note 0 */

    /* frequency list */
    reset_outlets();
    set_atom_float(&argv[0], 440);
    set_atom_float(&argv[1], 261.63);
    ((t_listmsg)ftom_c->listmethod)(ftom, &s_list, 2, argv);
    CHECK(g_last_list_size[0] == 2);
    CHECK(close_to(g_last_list[0][0], 69.0));
    CHECK(close_to(g_last_list[0][1], 60.0));
    CHECK(g_last_list_size[1] == 2); /* channel list outlet */
    CHECK(close_to(g_last_list[1][0], 1.0)); /* unknown channel: lib prescribes channel 1 */

    pd_free_stub(ftom);

    if (g_failures == 0)
        printf("all tests passed\n");
    return g_failures ? 1 : 0;
}
