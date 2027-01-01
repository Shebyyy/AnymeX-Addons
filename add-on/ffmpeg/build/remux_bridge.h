#ifndef ANYMEX_FFMPEG_REMUX_BRIDGE_H
#define ANYMEX_FFMPEG_REMUX_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define ANYMEX_EXPORT __attribute__((visibility("default")))
#else
#define ANYMEX_EXPORT
#endif

typedef void (*anymex_ffmpeg_progress_cb)(double progress, void *user_data);

ANYMEX_EXPORT void *anymex_ffmpeg_cancel_create(void);
ANYMEX_EXPORT void anymex_ffmpeg_cancel_trigger(void *token);
ANYMEX_EXPORT void anymex_ffmpeg_cancel_destroy(void *token);

/* Probes media duration in seconds. Returns -1.0 on failure. */
ANYMEX_EXPORT double anymex_ffmpeg_probe_duration(const char *input_path);

/* Losslessly remuxes local video input (file or local HLS playlist) with
 * optional external audio tracks, subtitle tracks, and ffmetadata chapters
 * into a Matroska (.mkv) container. Writes atomically to <output_path>.remux.tmp
 * and renames on success. Returns 0 on success, non-zero on error/cancel. */
ANYMEX_EXPORT int anymex_ffmpeg_remux_to_mkv(
    const char *video_input,
    const char *output_path,
    int is_local_hls,
    const char *const *audio_paths,
    const char *const *audio_titles,
    const char *const *audio_langs,
    int audio_count,
    const char *const *sub_paths,
    const char *const *sub_titles,
    const char *const *sub_langs,
    int sub_count,
    const char *chapters_path,
    double duration_hint_seconds,
    void *cancel_token,
    anymex_ffmpeg_progress_cb progress_cb,
    void *user_data
);

#ifdef __cplusplus
}
#endif

#endif /* ANYMEX_FFMPEG_REMUX_BRIDGE_H */
