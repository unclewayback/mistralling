#include "rfm1_loader.h"

#include <stdio.h>
#include <stdlib.h>

static int dump_ppm(const char *path, const uint16_t *lcd, long *non_black_out)
{
    FILE *file = fopen(path, "wb");
    if (!file)
        return -1;
    fprintf(file, "P6\n%d %d\n255\n", RFM1_LCD_W, RFM1_LCD_H);
    long non_black = 0;
    for (int i = 0; i < RFM1_LCD_W * RFM1_LCD_H; i++) {
        uint16_t value = lcd[i];
        uint8_t rgb[3];
        rgb[0] = (uint8_t)(((value >> 11) & 0x1F) * 255 / 31);
        rgb[1] = (uint8_t)(((value >> 5) & 0x3F) * 255 / 63);
        rgb[2] = (uint8_t)((value & 0x1F) * 255 / 31);
        if (value)
            non_black++;
        fwrite(rgb, 1, 3, file);
    }
    fclose(file);
    *non_black_out = non_black;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <firmware.rfm1> [out.ppm] [milliseconds]\n", argv[0]);
        fprintf(stderr, "taps all matrix buttons at ms 500..1340, holds note key 0 from ms 1500..4000\n");
        return 2;
    }
    const char *path = argv[1];
    const char *ppm_path = argc > 2 ? argv[2] : "framebuffer.ppm";
    int run_ms = argc > 3 ? atoi(argv[3]) : 6000;

    char err[256] = {0};
    rfm1_core_t *core = rfm1_core_load(path, err, sizeof err);
    if (!core) {
        fprintf(stderr, "load failed: %s\n", err);
        return 1;
    }
    printf("loaded: id=%s name=%s version=%s\n", rfm1_core_id(core), rfm1_core_name(core),
           rfm1_core_version(core));

    int16_t audio[RFM1_BLOCK * 2];
    long total_frames = 0;
    long non_zero = 0;
    int peak = 0;
    int halted_at = -1;

    for (int ms = 0; ms < run_ms; ms++) {
        if (ms >= 500 && ms < 500 + 14 * 60) {
            uint32_t button = (uint32_t)(ms - 500) / 60;
            rfm1_core_button(core, button, (ms - 500) % 60 < 30);
        }
        if (ms == 1500)
            rfm1_core_key(core, 0, 1);
        if (ms == 4000)
            rfm1_core_key(core, 0, 0);

        uint32_t frames = rfm1_core_step_ms(core, audio);
        for (uint32_t i = 0; i < frames * 2; i++) {
            int value = audio[i];
            if (value)
                non_zero++;
            int magnitude = value < 0 ? -value : value;
            if (magnitude > peak)
                peak = magnitude;
        }
        total_frames += frames;
        if (rfm1_core_halted(core)) {
            halted_at = ms;
            break;
        }
    }

    printf("ran %d ms: %ld audio frames (%ld blocks), %ld non-zero samples, peak %d\n", run_ms,
           total_frames, total_frames / RFM1_BLOCK, non_zero, peak);
    if (halted_at >= 0)
        printf("firmware halted at ms %d: %s\n", halted_at, rfm1_core_error(core));

    long non_black = 0;
    if (dump_ppm(ppm_path, rfm1_core_lcd(core), &non_black) != 0) {
        fprintf(stderr, "cannot write %s\n", ppm_path);
        rfm1_core_free(core);
        return 1;
    }
    printf("framebuffer: %ld/%d pixels non-black, lcd_writes=%u -> %s\n", non_black,
           RFM1_LCD_W * RFM1_LCD_H, rfm1_core_lcd_writes(core), ppm_path);

    int ok = halted_at < 0 && total_frames > 0 && (non_zero > 0 || non_black > 0);
    if (halted_at < 0 && non_zero == 0)
        printf("note: silent audio; this firmware may need specific panel input to sound\n");
    printf(ok ? "PASS\n" : "FAIL\n");

    rfm1_core_free(core);
    return ok ? 0 : 1;
}
