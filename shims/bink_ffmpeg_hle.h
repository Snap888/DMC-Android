#ifndef DMC_BINK_FFMPEG_HLE_H
#define DMC_BINK_FFMPEG_HLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t movies_opened;
    uint32_t movies_closed;
    uint32_t movies_open_failed;
    uint64_t video_frames_decoded;
    uint64_t audio_frames_decoded;
    uint32_t last_width;
    uint32_t last_height;
    uint32_t last_total_frames;
    char     last_movie_name[256];
} dmc_bink_stats_t;

void dmc_register_bink_hle(void);
void dmc_bink_shutdown(void);
void dmc_bink_get_stats(dmc_bink_stats_t *out);
void dmc_bink_set_realtime_pacing(int enable);
void dmc_bink_set_skip_startup_logos(int enable);

/* Touch-HUD UI context: which kinds of Bink movies are currently open. */
#define DMC_UICTX_FULLSCREEN_MOVIE 0x1u /* cutscene / logo / save notice (not front-end) */
#define DMC_UICTX_MENU_MOVIE       0x2u /* FrontEnd_* menu background loop */
uint32_t dmc_bink_ui_context_flags(void);

#ifdef __cplusplus
}
#endif

#endif /* DMC_BINK_FFMPEG_HLE_H */
