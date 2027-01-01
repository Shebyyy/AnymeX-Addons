#include "remux_bridge.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/bsf.h>
#include <libavcodec/codec_id.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>

typedef struct {
    atomic_int cancelled;
} AnymeXCancelToken;

static int interrupt_cb(void *opaque) {
    if (!opaque) return 0;
    AnymeXCancelToken *tok = (AnymeXCancelToken *)opaque;
    return atomic_load(&tok->cancelled) ? 1 : 0;
}

static int is_cancelled(void *opaque) {
    if (!opaque) return 0;
    AnymeXCancelToken *tok = (AnymeXCancelToken *)opaque;
    return atomic_load(&tok->cancelled) != 0;
}

ANYMEX_EXPORT void *anymex_ffmpeg_cancel_create(void) {
    AnymeXCancelToken *tok = (AnymeXCancelToken *)calloc(1, sizeof(AnymeXCancelToken));
    if (tok) {
        atomic_init(&tok->cancelled, 0);
    }
    return tok;
}

ANYMEX_EXPORT void anymex_ffmpeg_cancel_trigger(void *token) {
    if (!token) return;
    AnymeXCancelToken *tok = (AnymeXCancelToken *)token;
    atomic_store(&tok->cancelled, 1);
}

ANYMEX_EXPORT void anymex_ffmpeg_cancel_destroy(void *token) {
    free(token);
}

ANYMEX_EXPORT double anymex_ffmpeg_probe_duration(const char *input_path) {
    if (!input_path || input_path[0] == '\0') return -1.0;

    av_log_set_level(AV_LOG_ERROR);

    AVFormatContext *ctx = NULL;
    if (avformat_open_input(&ctx, input_path, NULL, NULL) < 0) {
        return -1.0;
    }

    double duration = -1.0;
    if (avformat_find_stream_info(ctx, NULL) >= 0) {
        if (ctx->duration != AV_NOPTS_VALUE && ctx->duration > 0) {
            duration = (double)ctx->duration / (double)AV_TIME_BASE;
        }
    }

    avformat_close_input(&ctx);
    return duration;
}

typedef struct {
    AVFormatContext *fmt;
    int *stream_map;       /* input stream index -> output stream index, or -1 */
    AVBSFContext **bsfs;   /* optional bitstream filter per input stream */
    int64_t *last_dts;     /* last written dts per input stream (in out tb) */
    int64_t *last_pts;     /* last written pts per input stream (in out tb) */
    AVPacket *pkt;
    int has_pkt;
    int eof;
} RemuxInput;

static void close_input(RemuxInput *in);

static int open_input(
    RemuxInput *in,
    const char *path,
    int is_local_hls,
    void *cancel_token
) {
    memset(in, 0, sizeof(*in));
    if (!path || path[0] == '\0') return AVERROR(EINVAL);

    AVFormatContext *ctx = avformat_alloc_context();
    if (!ctx) return AVERROR(ENOMEM);

    if (cancel_token) {
        ctx->interrupt_callback.callback = interrupt_cb;
        ctx->interrupt_callback.opaque = cancel_token;
    }

    AVDictionary *opts = NULL;
    const AVInputFormat *ifmt = NULL;
    if (is_local_hls) {
        av_dict_set(&opts, "allowed_extensions", "ALL", 0);
        av_dict_set(&opts, "extension_picky", "0", 0);
        ifmt = av_find_input_format("hls");
    }

    int ret = avformat_open_input(&ctx, path, ifmt, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        return ret;
    }

    ret = avformat_find_stream_info(ctx, NULL);
    if (ret < 0) {
        avformat_close_input(&ctx);
        return ret;
    }

    unsigned int n = ctx->nb_streams;
    in->fmt = ctx;
    in->stream_map = (int *)malloc(sizeof(int) * (n > 0 ? n : 1));
    in->bsfs = (AVBSFContext **)calloc(n > 0 ? n : 1, sizeof(AVBSFContext *));
    in->last_dts = (int64_t *)malloc(sizeof(int64_t) * (n > 0 ? n : 1));
    in->last_pts = (int64_t *)malloc(sizeof(int64_t) * (n > 0 ? n : 1));
    in->pkt = av_packet_alloc();

    if (!in->stream_map || !in->bsfs || !in->last_dts || !in->last_pts || !in->pkt) {
        close_input(in);
        return AVERROR(ENOMEM);
    }

    for (unsigned int i = 0; i < n; i++) {
        in->stream_map[i] = -1;
        in->last_dts[i] = AV_NOPTS_VALUE;
        in->last_pts[i] = AV_NOPTS_VALUE;
    }

    return 0;
}

static void close_input(RemuxInput *in) {
    if (in->fmt && in->bsfs) {
        for (unsigned int i = 0; i < in->fmt->nb_streams; i++) {
            if (in->bsfs[i]) {
                av_bsf_free(&in->bsfs[i]);
            }
        }
    }
    free(in->bsfs);
    in->bsfs = NULL;
    free(in->stream_map);
    in->stream_map = NULL;
    free(in->last_dts);
    in->last_dts = NULL;
    free(in->last_pts);
    in->last_pts = NULL;
    if (in->pkt) {
        av_packet_free(&in->pkt);
    }
    if (in->fmt) {
        avformat_close_input(&in->fmt);
    }
}

static int add_mapped_stream(
    AVFormatContext *out_ctx,
    RemuxInput *in,
    unsigned int in_idx,
    const char *title,
    const char *lang,
    int is_default
) {
    AVStream *in_st = in->fmt->streams[in_idx];
    AVStream *out_st = avformat_new_stream(out_ctx, NULL);
    if (!out_st) return AVERROR(ENOMEM);

    int ret = avcodec_parameters_copy(out_st->codecpar, in_st->codecpar);
    if (ret < 0) return ret;

    out_st->codecpar->codec_tag = 0;
    out_st->time_base = in_st->time_base;

    /* Copy existing metadata first, then override title/language if provided. */
    if (in_st->metadata) {
        av_dict_copy(&out_st->metadata, in_st->metadata, 0);
    }
    if (title && title[0] != '\0') {
        av_dict_set(&out_st->metadata, "title", title, 0);
    }
    if (lang && lang[0] != '\0') {
        av_dict_set(&out_st->metadata, "language", lang, 0);
    }
    if (is_default) {
        out_st->disposition |= AV_DISPOSITION_DEFAULT;
    }

    /* Insert aac_adtstoasc automatically for ADTS AAC streams (e.g. HLS .ts). */
    if (in_st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
        in_st->codecpar->codec_id == AV_CODEC_ID_AAC &&
        in_st->codecpar->extradata_size == 0) {
        const AVBitStreamFilter *bsf = av_bsf_get_by_name("aac_adtstoasc");
        if (bsf) {
            AVBSFContext *bsf_ctx = NULL;
            if (av_bsf_alloc(bsf, &bsf_ctx) >= 0) {
                if (avcodec_parameters_copy(bsf_ctx->par_in, in_st->codecpar) >= 0) {
                    bsf_ctx->time_base_in = in_st->time_base;
                    if (av_bsf_init(bsf_ctx) >= 0) {
                        avcodec_parameters_copy(out_st->codecpar, bsf_ctx->par_out);
                        out_st->codecpar->codec_tag = 0;
                        in->bsfs[in_idx] = bsf_ctx;
                    } else {
                        av_bsf_free(&bsf_ctx);
                    }
                } else {
                    av_bsf_free(&bsf_ctx);
                }
            }
        }
    }

    in->stream_map[in_idx] = out_st->index;
    return 0;
}

static int write_scaled_packet(
    AVFormatContext *out_ctx,
    RemuxInput *in,
    unsigned int in_idx,
    AVPacket *pkt,
    double total_duration,
    double *last_reported_progress,
    anymex_ffmpeg_progress_cb progress_cb,
    void *user_data
) {
    int out_idx = in->stream_map[in_idx];
    if (out_idx < 0) return 0;

    AVStream *in_st = in->fmt->streams[in_idx];
    AVStream *out_st = out_ctx->streams[out_idx];

    av_packet_rescale_ts(pkt, in_st->time_base, out_st->time_base);
    pkt->stream_index = out_idx;
    pkt->pos = -1;

    if (pkt->dts == AV_NOPTS_VALUE && pkt->pts != AV_NOPTS_VALUE) {
        pkt->dts = pkt->pts;
    } else if (pkt->pts == AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE) {
        pkt->pts = pkt->dts;
    } else if (pkt->dts == AV_NOPTS_VALUE && pkt->pts == AV_NOPTS_VALUE) {
        int64_t next = (in->last_dts[in_idx] != AV_NOPTS_VALUE)
            ? (in->last_dts[in_idx] + 1)
            : 0;
        pkt->dts = next;
        pkt->pts = next;
    }

    if (in->last_dts[in_idx] != AV_NOPTS_VALUE && pkt->dts <= in->last_dts[in_idx]) {
        int64_t delta = (in->last_dts[in_idx] + 1) - pkt->dts;
        pkt->dts += delta;
        if (pkt->pts != AV_NOPTS_VALUE) {
            pkt->pts += delta;
        }
    }
    if (pkt->pts < pkt->dts) {
        pkt->pts = pkt->dts;
    }

    in->last_dts[in_idx] = pkt->dts;
    in->last_pts[in_idx] = pkt->pts;

    if (progress_cb && total_duration > 0.0 && pkt->pts != AV_NOPTS_VALUE) {
        double sec = (double)pkt->pts * av_q2d(out_st->time_base);
        double frac = sec / total_duration;
        if (frac > 1.0) frac = 1.0;
        if (frac > *last_reported_progress + 0.01) {
            *last_reported_progress = frac;
            progress_cb(frac, user_data);
        }
    }

    return av_interleaved_write_frame(out_ctx, pkt);
}

static int copy_chapters(AVFormatContext *dst, AVFormatContext *src) {
    if (!src || src->nb_chapters == 0) return 0;

    AVChapter **chapters = (AVChapter **)av_calloc(src->nb_chapters, sizeof(AVChapter *));
    if (!chapters) return AVERROR(ENOMEM);

    unsigned int count = 0;
    for (unsigned int i = 0; i < src->nb_chapters; i++) {
        AVChapter *in_ch = src->chapters[i];
        AVChapter *out_ch = (AVChapter *)av_mallocz(sizeof(AVChapter));
        if (!out_ch) continue;
        out_ch->id = in_ch->id;
        out_ch->time_base = in_ch->time_base;
        out_ch->start = in_ch->start;
        out_ch->end = in_ch->end;
        if (in_ch->metadata) {
            av_dict_copy(&out_ch->metadata, in_ch->metadata, 0);
        }
        chapters[count++] = out_ch;
    }

    dst->chapters = chapters;
    dst->nb_chapters = count;
    return 0;
}

static int read_next_mapped_packet(RemuxInput *in) {
    while (!in->eof && !in->has_pkt) {
        int ret = av_read_frame(in->fmt, in->pkt);
        if (ret < 0) {
            in->eof = 1;
            return ret;
        }
        unsigned int idx = (unsigned int)in->pkt->stream_index;
        if (idx < in->fmt->nb_streams && in->stream_map[idx] >= 0) {
            in->has_pkt = 1;
            return 0;
        }
        av_packet_unref(in->pkt);
    }
    return in->has_pkt ? 0 : AVERROR_EOF;
}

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
) {
    if (!video_input || !output_path || video_input[0] == '\0' || output_path[0] == '\0') {
        return -1;
    }
    if (is_cancelled(cancel_token)) return -2;

    av_log_set_level(AV_LOG_ERROR);

    if (audio_count < 0) audio_count = 0;
    if (sub_count < 0) sub_count = 0;

    int total_inputs = 1 + audio_count + sub_count;
    RemuxInput *inputs = (RemuxInput *)calloc((size_t)total_inputs, sizeof(RemuxInput));
    if (!inputs) return -3;

    int ret = 0;
    int opened_inputs = 0;
    AVFormatContext *out_ctx = NULL;
    AVFormatContext *chapters_ctx = NULL;
    AVPacket *bsf_pkt = NULL;

    size_t tmp_len = strlen(output_path) + 16;
    char *tmp_path = (char *)malloc(tmp_len);
    if (!tmp_path) {
        free(inputs);
        return -3;
    }
    snprintf(tmp_path, tmp_len, "%s.remux.tmp", output_path);
    unlink(tmp_path);

    /* Open main video input (index 0). */
    ret = open_input(&inputs[0], video_input, is_local_hls, cancel_token);
    if (ret < 0) goto cleanup;
    opened_inputs = 1;

    /* Open external audio inputs. */
    for (int i = 0; i < audio_count; i++) {
        if (is_cancelled(cancel_token)) {
            ret = AVERROR_EXIT;
            goto cleanup;
        }
        int idx = 1 + i;
        if (open_input(&inputs[idx], audio_paths[i], 0, cancel_token) < 0) {
            close_input(&inputs[idx]);
        }
        opened_inputs = idx + 1;
    }

    /* Open external subtitle inputs. */
    for (int i = 0; i < sub_count; i++) {
        if (is_cancelled(cancel_token)) {
            ret = AVERROR_EXIT;
            goto cleanup;
        }
        int idx = 1 + audio_count + i;
        if (open_input(&inputs[idx], sub_paths[i], 0, cancel_token) < 0) {
            close_input(&inputs[idx]);
        }
        opened_inputs = idx + 1;
    }

    /* Open optional chapters ffmetadata input. */
    if (chapters_path && chapters_path[0] != '\0') {
        if (avformat_open_input(&chapters_ctx, chapters_path, NULL, NULL) >= 0) {
            if (avformat_find_stream_info(chapters_ctx, NULL) < 0) {
                avformat_close_input(&chapters_ctx);
            }
        }
    }

    ret = avformat_alloc_output_context2(&out_ctx, NULL, "matroska", tmp_path);
    if (ret < 0 || !out_ctx) goto cleanup;

    if (cancel_token) {
        out_ctx->interrupt_callback.callback = interrupt_cb;
        out_ctx->interrupt_callback.opaque = cancel_token;
    }

    /* Map video streams from input 0. */
    int video_mapped = 0;
    for (unsigned int i = 0; i < inputs[0].fmt->nb_streams; i++) {
        enum AVMediaType type = inputs[0].fmt->streams[i]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO) {
            if (add_mapped_stream(out_ctx, &inputs[0], i, NULL, NULL, 0) >= 0) {
                video_mapped++;
            }
        }
    }
    if (video_mapped == 0) {
        ret = AVERROR_STREAM_NOT_FOUND;
        goto cleanup;
    }

    /* Map external audio streams first, then embedded audio from input 0. */
    int audio_mapped = 0;
    for (int i = 0; i < audio_count; i++) {
        int idx = 1 + i;
        if (!inputs[idx].fmt) continue;
        const char *title = audio_titles ? audio_titles[i] : NULL;
        const char *lang = audio_langs ? audio_langs[i] : NULL;
        for (unsigned int s = 0; s < inputs[idx].fmt->nb_streams; s++) {
            if (inputs[idx].fmt->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                if (add_mapped_stream(out_ctx, &inputs[idx], s, title, lang, audio_mapped == 0) >= 0) {
                    audio_mapped++;
                }
            }
        }
    }
    for (unsigned int s = 0; s < inputs[0].fmt->nb_streams; s++) {
        if (inputs[0].fmt->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (add_mapped_stream(out_ctx, &inputs[0], s, NULL, NULL, audio_mapped == 0) >= 0) {
                audio_mapped++;
            }
        }
    }

    /* Map external subtitle streams, then embedded subtitles/attachments from input 0. */
    for (int i = 0; i < sub_count; i++) {
        int idx = 1 + audio_count + i;
        if (!inputs[idx].fmt) continue;
        const char *title = sub_titles ? sub_titles[i] : NULL;
        const char *lang = sub_langs ? sub_langs[i] : NULL;
        for (unsigned int s = 0; s < inputs[idx].fmt->nb_streams; s++) {
            if (inputs[idx].fmt->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                add_mapped_stream(out_ctx, &inputs[idx], s, title, lang, 0);
            }
        }
    }
    for (unsigned int s = 0; s < inputs[0].fmt->nb_streams; s++) {
        enum AVMediaType type = inputs[0].fmt->streams[s]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_SUBTITLE || type == AVMEDIA_TYPE_ATTACHMENT) {
            add_mapped_stream(out_ctx, &inputs[0], s, NULL, NULL, 0);
        }
    }

    if (chapters_ctx && chapters_ctx->nb_chapters > 0) {
        copy_chapters(out_ctx, chapters_ctx);
    } else if (inputs[0].fmt->nb_chapters > 0) {
        copy_chapters(out_ctx, inputs[0].fmt);
    }

    if (!(out_ctx->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&out_ctx->pb, tmp_path, AVIO_FLAG_WRITE);
        if (ret < 0) goto cleanup;
    }

    ret = avformat_write_header(out_ctx, NULL);
    if (ret < 0) goto cleanup;

    double total_duration = duration_hint_seconds;
    if (total_duration <= 0.0 &&
        inputs[0].fmt->duration != AV_NOPTS_VALUE &&
        inputs[0].fmt->duration > 0) {
        total_duration = (double)inputs[0].fmt->duration / (double)AV_TIME_BASE;
    }
    double last_progress = -1.0;

    bsf_pkt = av_packet_alloc();
    if (!bsf_pkt) {
        ret = AVERROR(ENOMEM);
        goto cleanup;
    }

    /* Interleaved packet copy loop picking earliest timestamp across inputs. */
    while (1) {
        if (is_cancelled(cancel_token)) {
            ret = AVERROR_EXIT;
            goto cleanup;
        }

        int best_input = -1;
        int64_t best_ts = 0;
        AVRational best_tb = {1, 1};

        for (int i = 0; i < total_inputs; i++) {
            if (!inputs[i].fmt || inputs[i].eof) continue;
            if (!inputs[i].has_pkt) {
                read_next_mapped_packet(&inputs[i]);
            }
            if (!inputs[i].has_pkt) continue;

            unsigned int in_idx = (unsigned int)inputs[i].pkt->stream_index;
            AVRational tb = inputs[i].fmt->streams[in_idx]->time_base;
            int64_t ts = (inputs[i].pkt->dts != AV_NOPTS_VALUE)
                ? inputs[i].pkt->dts
                : inputs[i].pkt->pts;
            if (ts == AV_NOPTS_VALUE) ts = 0;

            if (best_input < 0 || av_compare_ts(ts, tb, best_ts, best_tb) < 0) {
                best_input = i;
                best_ts = ts;
                best_tb = tb;
            }
        }

        if (best_input < 0) break;

        RemuxInput *in = &inputs[best_input];
        unsigned int in_idx = (unsigned int)in->pkt->stream_index;
        AVBSFContext *bsf = in->bsfs[in_idx];

        if (bsf) {
            ret = av_bsf_send_packet(bsf, in->pkt);
            av_packet_unref(in->pkt);
            in->has_pkt = 0;
            if (ret < 0) {
                /* Skip bad packet rather than aborting entire remux. */
                continue;
            }
            while (av_bsf_receive_packet(bsf, bsf_pkt) == 0) {
                ret = write_scaled_packet(
                    out_ctx,
                    in,
                    in_idx,
                    bsf_pkt,
                    total_duration,
                    &last_progress,
                    progress_cb,
                    user_data
                );
                av_packet_unref(bsf_pkt);
                if (ret < 0) goto cleanup;
            }
        } else {
            ret = write_scaled_packet(
                out_ctx,
                in,
                in_idx,
                in->pkt,
                total_duration,
                &last_progress,
                progress_cb,
                user_data
            );
            av_packet_unref(in->pkt);
            in->has_pkt = 0;
            if (ret < 0) goto cleanup;
        }
    }

    /* Flush any buffered bitstream filters. */
    for (int i = 0; i < total_inputs; i++) {
        if (!inputs[i].fmt || !inputs[i].bsfs) continue;
        for (unsigned int s = 0; s < inputs[i].fmt->nb_streams; s++) {
            AVBSFContext *bsf = inputs[i].bsfs[s];
            if (!bsf) continue;
            if (av_bsf_send_packet(bsf, NULL) == 0) {
                while (av_bsf_receive_packet(bsf, bsf_pkt) == 0) {
                    write_scaled_packet(
                        out_ctx,
                        &inputs[i],
                        s,
                        bsf_pkt,
                        total_duration,
                        &last_progress,
                        progress_cb,
                        user_data
                    );
                    av_packet_unref(bsf_pkt);
                }
            }
        }
    }

    ret = av_write_trailer(out_ctx);
    if (ret < 0) goto cleanup;

    if (!(out_ctx->oformat->flags & AVFMT_NOFILE) && out_ctx->pb) {
        avio_closep(&out_ctx->pb);
    }

    if (progress_cb) {
        progress_cb(1.0, user_data);
    }

    unlink(output_path);
    if (rename(tmp_path, output_path) != 0) {
        ret = AVERROR(EIO);
    }

cleanup:
    if (bsf_pkt) av_packet_free(&bsf_pkt);
    if (out_ctx) {
        if (!(out_ctx->oformat->flags & AVFMT_NOFILE) && out_ctx->pb) {
            avio_closep(&out_ctx->pb);
        }
        avformat_free_context(out_ctx);
    }
    if (chapters_ctx) {
        avformat_close_input(&chapters_ctx);
    }
    for (int i = 0; i < opened_inputs; i++) {
        close_input(&inputs[i]);
    }
    free(inputs);
    if (ret != 0) {
        unlink(tmp_path);
    }
    free(tmp_path);
    return ret;
}
