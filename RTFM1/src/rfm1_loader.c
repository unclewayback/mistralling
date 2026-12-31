#include "rfm1_loader.h"

#include "fm1core.h"
#include "wasm_export.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RFM1_ABI 6u
#define RFM1_LAYOUT_COUNT 34
#define RFM1_STACK_SIZE (64 * 1024)
#define RFM1_HEAP_SIZE (64 * 1024)
#define RFM1_AUDIO_BYTES (RFM1_BLOCK * 2 * sizeof(int16_t))

struct rfm1_core {
    wasm_module_t module;
    wasm_module_inst_t inst;
    wasm_exec_env_t exec_env;
    uint8_t *image;
    wasm_function_inst_t f_initialize;
    wasm_function_inst_t f_version;
    wasm_function_inst_t f_get;
    wasm_function_inst_t f_layout;
    wasm_function_inst_t f_alloc;
    wasm_function_inst_t f_options;
    wasm_function_inst_t f_boot_options;
    wasm_function_inst_t f_init;
    wasm_function_inst_t f_tick;
    wasm_function_inst_t f_frame;
    wasm_function_inst_t f_idle;
    wasm_function_inst_t f_audio;
    wasm_function_inst_t f_flash_stage;
    wasm_function_inst_t f_halted;
    wasm_function_inst_t f_shutdown;
    wasm_function_inst_t f_midi_in;
    wasm_function_inst_t f_midi_out_take;
    uint32_t layout[RFM1_LAYOUT_COUNT];
    uint32_t panel_app;
    uint8_t *panel;
    uint32_t audio_buf_app;
    uint32_t midi_buf_app;
    char id[32];
    char name[128];
    char version[64];
    char error[256];
    uint32_t ms;
    uint32_t acc_tenths;
    int halted;
    int booted;
};

static uint32_t g_runtime_users;

static void set_error(rfm1_core_t *core, char *err, size_t err_size, const char *message)
{
    if (core) {
        snprintf(core->error, sizeof core->error, "%s", message);
        core->halted = 1;
    }
    if (err && err_size)
        snprintf(err, err_size, "%s", message);
}

static void set_wamr_error(rfm1_core_t *core, char *err, size_t err_size, const char *what)
{
    const char *exception = core->inst ? wasm_runtime_get_exception(core->inst) : NULL;
    char message[256];
    snprintf(message, sizeof message, "%s: %s", what, exception ? exception : "WAMR call failed");
    set_error(core, err, err_size, message);
}

static int call(rfm1_core_t *core, wasm_function_inst_t function, uint32_t *argv, uint32_t argc)
{
    uint32_t dummy[2] = {0, 0};
    if (!function)
        return 0;
    if (!argv)
        argv = dummy;
    if (!wasm_runtime_call_wasm(core->exec_env, function, argc, argv)) {
        set_wamr_error(core, NULL, 0, "WASM call failed");
        return -1;
    }
    return 0;
}

static uint32_t read_app_u32(const rfm1_core_t *core, uint32_t app_offset)
{
    uint8_t *native = wasm_runtime_addr_app_to_native(core->inst, app_offset);
    uint32_t value = 0;
    if (native)
        memcpy(&value, native, sizeof value);
    return value;
}

static void read_app_string(rfm1_core_t *core, uint32_t field_app, char *out, size_t out_size)
{
    uint32_t string_app = read_app_u32(core, field_app);
    const char *string = wasm_runtime_addr_app_to_native(core->inst, string_app);
    if (string)
        snprintf(out, out_size, "%s", string);
    else
        out[0] = '\0';
}

static int read_varuint32(const uint8_t *buf, uint32_t size, uint32_t *pos, uint32_t *out)
{
    uint32_t result = 0;
    int shift = 0;
    while (shift < 35) {
        if (*pos >= size)
            return -1;
        uint8_t byte = buf[(*pos)++];
        result |= (uint32_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80)) {
            *out = result;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int has_rfm1_section(const uint8_t *buf, uint32_t size)
{
    if (size < 8 || buf[0] != 0 || memcmp(buf + 1, "asm", 3) != 0)
        return 0;
    uint32_t pos = 8;
    while (pos < size) {
        uint8_t id = buf[pos++];
        uint32_t section_size;
        if (read_varuint32(buf, size, &pos, &section_size) != 0 || section_size > size - pos)
            return 0;
        if (id == 0) {
            uint32_t name_pos = pos;
            uint32_t name_len;
            if (read_varuint32(buf, size, &name_pos, &name_len) == 0 && name_len == 4
                && name_pos + 4 <= size && memcmp(buf + name_pos, "rfm1", 4) == 0)
                return 1;
        }
        pos += section_size;
    }
    return 0;
}

static uint8_t *read_file(const char *path, uint32_t *size_out)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)size);
    if (buf && fread(buf, 1, (size_t)size, file) != (size_t)size) {
        free(buf);
        buf = NULL;
    }
    fclose(file);
    if (buf)
        *size_out = (uint32_t)size;
    return buf;
}

typedef struct {
    uint32_t abi_version, id, name, version, source_url, family, license, gated, flash_size;
    uint32_t button_names[FM1P_NB];
    uint32_t params, nparams, panel, keymap;
    uint32_t options, boot_options, init, tick, frame, idle, audio, midi_in, midi_out_take, dump, stats, ui_info,
        shutdown, halted, flash_stage, flash, flash_dirty, flash_sync, param_epoch, knob_target, credits;
} rfm1_core_w32;

static int validate_descriptor_layout(const rfm1_core_t *core)
{
    static const uint32_t expected[16] = {
        offsetof(rfm1_core_w32, abi_version), offsetof(rfm1_core_w32, id), offsetof(rfm1_core_w32, name),
        offsetof(rfm1_core_w32, version), offsetof(rfm1_core_w32, source_url), offsetof(rfm1_core_w32, family),
        offsetof(rfm1_core_w32, license), offsetof(rfm1_core_w32, gated), offsetof(rfm1_core_w32, flash_size),
        offsetof(rfm1_core_w32, button_names), offsetof(rfm1_core_w32, params), offsetof(rfm1_core_w32, nparams),
        offsetof(rfm1_core_w32, panel), offsetof(rfm1_core_w32, keymap), offsetof(rfm1_core_w32, options),
        offsetof(rfm1_core_w32, credits),
    };
    if (core->layout[17] != sizeof(rfm1_core_w32))
        return -1;
    for (int i = 0; i < 16; i++)
        if (core->layout[18 + i] != expected[i])
            return -1;
    return 0;
}

static int validate_panel_layout(const rfm1_core_t *core)
{
    static const uint32_t expected[16] = {
        offsetof(fm1panel_t, keys), offsetof(fm1panel_t, buttons),
        offsetof(fm1panel_t, keys_tap), offsetof(fm1panel_t, buttons_tap),
        offsetof(fm1panel_t, enc), offsetof(fm1panel_t, master),
        offsetof(fm1panel_t, key_vel), offsetof(fm1panel_t, key_lean),
        offsetof(fm1panel_t, led), offsetof(fm1panel_t, led_play_green),
        offsetof(fm1panel_t, lcd), offsetof(fm1panel_t, lcd_writes),
        offsetof(fm1panel_t, btn_id), offsetof(fm1panel_t, enc_id),
        offsetof(fm1panel_t, enc_dir), offsetof(fm1panel_t, ready),
    };
    if (core->layout[0] != sizeof(fm1panel_t))
        return -1;
    for (int i = 0; i < 16; i++)
        if (core->layout[1 + i] != expected[i])
            return -1;
    return 0;
}

static uint32_t alloc_app(rfm1_core_t *core, uint32_t size)
{
    uint32_t argv[1] = {size};
    if (call(core, core->f_alloc, argv, 1) != 0)
        return 0;
    return argv[0];
}

static int boot_fresh_flash(rfm1_core_t *core)
{
    uint32_t argv[4];

    argv[0] = 0;
    argv[1] = 0;
    if (call(core, core->f_flash_stage, argv, 2) != 0)
        return -1;

    const char *staged = FM1CORE_FLASH_STAGED;
    uint32_t string_app = alloc_app(core, (uint32_t)strlen(staged) + 1);
    if (!string_app) {
        set_error(core, NULL, 0, "rfm1_alloc failed for flash path");
        return -1;
    }
    uint8_t *native = wasm_runtime_addr_app_to_native(core->inst, string_app);
    if (!native) {
        set_error(core, NULL, 0, "rfm1_alloc returned invalid offset");
        return -1;
    }
    memcpy(native, staged, strlen(staged) + 1);

    argv[0] = string_app;
    argv[1] = 0;
    argv[2] = 0;
    argv[3] = 1;
    if (call(core, core->f_options, argv, 4) != 0)
        return -1;

    if (core->f_boot_options) {
        argv[0] = (uint32_t)-1;
        argv[1] = 0;
        argv[2] = (uint32_t)-1;
        if (call(core, core->f_boot_options, argv, 3) != 0)
            return -1;
    }

    core->panel[core->layout[16]] = 2;

    argv[0] = 0;
    if (call(core, core->f_init, argv, 1) != 0)
        return -1;

    core->audio_buf_app = alloc_app(core, RFM1_AUDIO_BYTES);
    if (!core->audio_buf_app) {
        set_error(core, NULL, 0, "rfm1_alloc failed for audio buffer");
        return -1;
    }
    if (core->f_midi_out_take) {
        core->midi_buf_app = alloc_app(core, sizeof(uint32_t));
        if (!core->midi_buf_app) {
            set_error(core, NULL, 0, "rfm1_alloc failed for MIDI buffer");
            return -1;
        }
    }
    return 0;
}

int rfm1_core_midi_in(rfm1_core_t *core, uint32_t pkt)
{
    if (!core->f_midi_in)
        return -1;
    uint32_t argv[1] = {pkt};
    if (call(core, core->f_midi_in, argv, 1) != 0)
        return -1;
    return (int)argv[0];
}

int rfm1_core_midi_out_take(rfm1_core_t *core, uint32_t *pkt)
{
    if (!core->f_midi_out_take || !core->midi_buf_app)
        return 0;
    uint32_t argv[1] = {core->midi_buf_app};
    if (call(core, core->f_midi_out_take, argv, 1) != 0 || !argv[0])
        return 0;
    uint8_t *native = wasm_runtime_addr_app_to_native(core->inst, core->midi_buf_app);
    if (!native)
        return 0;
    memcpy(pkt, native, sizeof *pkt);
    return 1;
}

rfm1_core_t *rfm1_core_load(const char *path, char *err, size_t err_size)
{
    char local_err[256];
    if (!err || !err_size) {
        err = local_err;
        err_size = sizeof local_err;
    }
    err[0] = '\0';

    rfm1_core_t *core = calloc(1, sizeof *core);
    if (!core) {
        set_error(NULL, err, err_size, "out of memory");
        return NULL;
    }

    if (g_runtime_users == 0) {
        RuntimeInitArgs init_args;
        memset(&init_args, 0, sizeof init_args);
        init_args.mem_alloc_type = Alloc_With_System_Allocator;
        if (!wasm_runtime_full_init(&init_args)) {
            set_error(core, err, err_size, "wasm_runtime_full_init failed");
            free(core);
            return NULL;
        }
    }
    g_runtime_users++;

    uint32_t image_size = 0;
    core->image = read_file(path, &image_size);
    if (!core->image) {
        set_error(core, err, err_size, "cannot read firmware file");
        goto fail;
    }
    if (!has_rfm1_section(core->image, image_size)) {
        set_error(core, err, err_size, "not an .rfm1 module (missing rfm1 custom section)");
        goto fail;
    }

    core->module = wasm_runtime_load(core->image, image_size, err, (uint32_t)err_size);
    if (!core->module)
        goto fail;

    core->inst = wasm_runtime_instantiate(core->module, RFM1_STACK_SIZE, RFM1_HEAP_SIZE, err,
                                          (uint32_t)err_size);
    if (!core->inst)
        goto fail;

    core->exec_env = wasm_runtime_create_exec_env(core->inst, RFM1_STACK_SIZE);
    if (!core->exec_env) {
        set_error(core, err, err_size, "wasm_runtime_create_exec_env failed");
        goto fail;
    }

    core->f_initialize = wasm_runtime_lookup_function(core->inst, "_initialize");
    core->f_version = wasm_runtime_lookup_function(core->inst, "rfm1_version");
    core->f_get = wasm_runtime_lookup_function(core->inst, "rfm1_get");
    core->f_layout = wasm_runtime_lookup_function(core->inst, "rfm1_layout");
    core->f_alloc = wasm_runtime_lookup_function(core->inst, "rfm1_alloc");
    core->f_options = wasm_runtime_lookup_function(core->inst, "rfm1_options");
    core->f_boot_options = wasm_runtime_lookup_function(core->inst, "rfm1_boot_options");
    core->f_init = wasm_runtime_lookup_function(core->inst, "rfm1_init");
    core->f_tick = wasm_runtime_lookup_function(core->inst, "rfm1_tick");
    core->f_frame = wasm_runtime_lookup_function(core->inst, "rfm1_frame");
    core->f_idle = wasm_runtime_lookup_function(core->inst, "rfm1_idle");
    core->f_audio = wasm_runtime_lookup_function(core->inst, "rfm1_audio");
    core->f_flash_stage = wasm_runtime_lookup_function(core->inst, "rfm1_flash_stage");
    core->f_halted = wasm_runtime_lookup_function(core->inst, "rfm1_halted");
    core->f_shutdown = wasm_runtime_lookup_function(core->inst, "rfm1_shutdown");
    core->f_midi_in = wasm_runtime_lookup_function(core->inst, "rfm1_midi_in");
    core->f_midi_out_take = wasm_runtime_lookup_function(core->inst, "rfm1_midi_out_take");

    const struct {
        wasm_function_inst_t function;
        const char *name;
    } required[] = {
        {core->f_version, "rfm1_version"}, {core->f_get, "rfm1_get"},
        {core->f_layout, "rfm1_layout"},   {core->f_alloc, "rfm1_alloc"},
        {core->f_options, "rfm1_options"}, {core->f_init, "rfm1_init"},
        {core->f_tick, "rfm1_tick"},       {core->f_frame, "rfm1_frame"},
        {core->f_idle, "rfm1_idle"},       {core->f_audio, "rfm1_audio"},
        {core->f_flash_stage, "rfm1_flash_stage"},
    };
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if (!required[i].function) {
            char message[128];
            snprintf(message, sizeof message, "missing required export %s", required[i].name);
            set_error(core, err, err_size, message);
            goto fail;
        }
    }

    if (core->f_initialize && call(core, core->f_initialize, NULL, 0) != 0)
        goto fail;

    uint32_t argv[4];
    if (call(core, core->f_version, argv, 0) != 0)
        goto fail;
    if (argv[0] != 1) {
        set_error(core, err, err_size, "unsupported .rfm1 format version");
        goto fail;
    }

    argv[0] = RFM1_ABI;
    if (call(core, core->f_get, argv, 1) != 0)
        goto fail;
    uint32_t desc_app = argv[0];
    if (!desc_app) {
        set_error(core, err, err_size, "module does not provide an ABI 6 descriptor");
        goto fail;
    }

    for (uint32_t i = 0; i < RFM1_LAYOUT_COUNT; i++) {
        argv[0] = i;
        if (call(core, core->f_layout, argv, 1) != 0)
            goto fail;
        if ((int32_t)argv[0] < 0) {
            set_error(core, err, err_size, "rfm1_layout returned unexpected index");
            goto fail;
        }
        core->layout[i] = argv[0];
    }
    if (validate_panel_layout(core) != 0 || validate_descriptor_layout(core) != 0) {
        set_error(core, err, err_size, "ABI 6 layout mismatch");
        goto fail;
    }

    core->panel_app = read_app_u32(core, desc_app + core->layout[30]);
    core->panel = wasm_runtime_addr_app_to_native(core->inst, core->panel_app);
    if (!core->panel) {
        set_error(core, err, err_size, "descriptor has no valid panel");
        goto fail;
    }

    read_app_string(core, desc_app + core->layout[19], core->id, sizeof core->id);
    read_app_string(core, desc_app + core->layout[20], core->name, sizeof core->name);
    read_app_string(core, desc_app + core->layout[21], core->version, sizeof core->version);

    if (boot_fresh_flash(core) != 0) {
        if (!err[0])
            snprintf(err, err_size, "%s", core->error);
        goto fail;
    }
    core->booted = 1;
    return core;

fail:
    if (!err[0])
        snprintf(err, err_size, "%s", core->error[0] ? core->error : "failed to load firmware");
    rfm1_core_free(core);
    return NULL;
}

uint32_t rfm1_core_step_ms(rfm1_core_t *core, int16_t *audio_out)
{
    uint32_t argv[4];
    uint32_t written = 0;

    if (core->halted)
        return 0;

    argv[0] = core->ms;
    if (call(core, core->f_tick, argv, 1) == 0) {
        if (core->ms % 15 == 0) {
            if (call(core, core->f_frame, NULL, 0) != 0)
                core->halted = 1;
        } else {
            if (call(core, core->f_idle, NULL, 0) != 0)
                core->halted = 1;
        }
    }

    core->acc_tenths += 441;
    if (!core->halted && core->acc_tenths >= RFM1_BLOCK * 10) {
        argv[0] = core->audio_buf_app;
        argv[1] = RFM1_BLOCK;
        if (call(core, core->f_audio, argv, 2) == 0) {
            const uint8_t *native = wasm_runtime_addr_app_to_native(core->inst, core->audio_buf_app);
            if (native) {
                memcpy(audio_out, native, RFM1_AUDIO_BYTES);
                written = RFM1_BLOCK;
            }
        }
        core->acc_tenths -= RFM1_BLOCK * 10;
    }

    core->ms++;
    return written;
}

const char *rfm1_core_id(const rfm1_core_t *core) { return core->id; }
const char *rfm1_core_name(const rfm1_core_t *core) { return core->name; }
const char *rfm1_core_version(const rfm1_core_t *core) { return core->version; }
const char *rfm1_core_error(const rfm1_core_t *core) { return core->error; }

const uint16_t *rfm1_core_lcd(const rfm1_core_t *core)
{
    return (const uint16_t *)(core->panel + core->layout[11]);
}

uint32_t rfm1_core_lcd_writes(const rfm1_core_t *core)
{
    return read_app_u32(core, core->panel_app + core->layout[12]);
}

void rfm1_core_key(rfm1_core_t *core, uint32_t key, int down)
{
    if (key >= FM1P_NKEY)
        return;
    uint8_t *keys = core->panel + core->layout[1];
    uint32_t value;
    memcpy(&value, keys, sizeof value);
    if (down)
        value |= 1u << key;
    else
        value &= ~(1u << key);
    memcpy(keys, &value, sizeof value);
}

void rfm1_core_button(rfm1_core_t *core, uint32_t button, int down)
{
    if (button >= FM1P_NBTN)
        return;
    uint8_t *buttons = core->panel + core->layout[2];
    uint32_t value;
    memcpy(&value, buttons, sizeof value);
    if (down)
        value |= 1u << button;
    else
        value &= ~(1u << button);
    memcpy(buttons, &value, sizeof value);
}

int rfm1_core_button_for_label(const rfm1_core_t *core, uint8_t label)
{
    if (label >= FM1P_NB)
        return -1;
    uint8_t id = core->panel[core->layout[13] + label];
    return id < FM1P_NBTN ? (int)id : -1;
}

void rfm1_core_enc(rfm1_core_t *core, uint32_t enc, int32_t delta)
{
    if (enc >= FM1P_NENC)
        return;
    uint8_t *encoders = core->panel + core->layout[5];
    int32_t value;
    memcpy(&value, encoders + 4 * enc, sizeof value);
    value += delta;
    memcpy(encoders + 4 * enc, &value, sizeof value);
}

int rfm1_core_halted(rfm1_core_t *core)
{
    if (core->halted)
        return 1;
    if (!core->f_halted)
        return 0;
    uint32_t argv[1] = {0};
    if (call(core, core->f_halted, argv, 1) != 0)
        return 1;
    return (int)argv[0];
}

void rfm1_core_free(rfm1_core_t *core)
{
    if (!core)
        return;
    if (core->booted && core->f_shutdown && core->inst && core->exec_env) {
        uint32_t argv[1] = {0};
        wasm_runtime_call_wasm(core->exec_env, core->f_shutdown, 0, argv);
    }
    if (core->exec_env)
        wasm_runtime_destroy_exec_env(core->exec_env);
    if (core->inst)
        wasm_runtime_deinstantiate(core->inst);
    if (core->module)
        wasm_runtime_unload(core->module);
    free(core->image);
    free(core);
    if (g_runtime_users > 0 && --g_runtime_users == 0)
        wasm_runtime_destroy();
}
