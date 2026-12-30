/*
 * swaymusic - tiny music player that lives inside the SwayNC control center.
 *
 *   FFmpeg  : demux + decode (+ sample format conversion only when required)
 *   ALSA    : output ("default" goes through PipeWire; SWAYMUSIC_DEVICE=hw:X,Y for direct)
 *   MPRIS   : SwayNC's "mpris" widget draws cover, previous, play/pause, next
 *
 * Threads: the main thread runs the GLib loop (D-Bus, playlist, metadata),
 * one audio thread decodes and writes to ALSA. They share only `ctl`, under a mutex.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP "swaymusic"
#define BUS_NAME "org.mpris.MediaPlayer2." APP
#define OBJ_PATH "/org/mpris/MediaPlayer2"
#define IF_ROOT "org.mpris.MediaPlayer2"
#define IF_PLAYER "org.mpris.MediaPlayer2.Player"
#define BAR_CELLS 14
#define SKIP_US (10 * 1000000LL)
#define IDLE_QUIT_SECONDS 600

/* ------------------------------------------------------------------ shared */

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    char *path;          /* pending track, owned here until the audio thread takes it */
    unsigned gen;        /* bumped for every new track / stop */
    int64_t seek_us;     /* pending seek, -1 = none */
    int64_t pos_us;      /* published playback position */
    gboolean paused;
    gboolean quit;
} ctl = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, 0, -1, 0, FALSE, FALSE };

typedef struct { unsigned gen; gboolean failed; } TrackEnd;

/* ------------------------------------------------------------- main state */

static struct {
    GMainLoop *loop;
    GDBusConnection *bus;
    char *file;                  /* current absolute path */
    char *title, *artist;
    char *art_file;              /* private copy of the cover, in art_dir */
    char *art_dir;
    int64_t length_us;
    unsigned gen;
    unsigned serial;             /* unique cover file names, so SwayNC reloads them */
    const char *status;          /* "Playing" | "Paused" | "Stopped" */
    char *last_line;             /* last progress text sent */
    unsigned idle_ticks;
    int errors_in_row;
    gboolean text_bar;
} app = { .status = "Stopped", .text_bar = TRUE };

static gboolean on_track_end(gpointer data);

/* =================================================================== audio */

typedef struct {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    AVPacket *pkt;
    AVFrame *frame;
    SwrContext *swr;
    snd_pcm_t *pcm;
    int stream;
    /* input layout the output chain was built for */
    int in_rate, in_fmt, in_ch;
    /* output */
    snd_pcm_format_t out_alsa;
    enum AVSampleFormat out_av;
    unsigned out_rate, out_ch;
    int can_pause;
    uint8_t *buf;
    int buf_frames;
    uint8_t *pack;               /* S24_3LE packing */
    int64_t written_us;          /* stream time at the end of what ALSA holds */
    int64_t skip_until_us;       /* accurate seek */
} Player;

static void player_close(Player *p)
{
    if (p->pcm) snd_pcm_close(p->pcm);
    swr_free(&p->swr);
    av_frame_free(&p->frame);
    av_packet_free(&p->pkt);
    avcodec_free_context(&p->dec);
    avformat_close_input(&p->fmt);
    av_freep(&p->buf);
    av_freep(&p->pack);
    memset(p, 0, sizeof *p);
}

static int player_open(Player *p, const char *path)
{
    const AVCodec *codec = NULL;
    char *url = g_strconcat("file:", path, NULL);   /* "a:b.flac" is not a protocol */
    int err = avformat_open_input(&p->fmt, url, NULL, NULL);
    g_free(url);
    if (err < 0 || avformat_find_stream_info(p->fmt, NULL) < 0)
        return -1;
    p->stream = av_find_best_stream(p->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (p->stream < 0 || !codec)
        return -1;
    p->dec = avcodec_alloc_context3(codec);
    if (!p->dec ||
        avcodec_parameters_to_context(p->dec, p->fmt->streams[p->stream]->codecpar) < 0)
        return -1;
    p->dec->pkt_timebase = p->fmt->streams[p->stream]->time_base;
    if (avcodec_open2(p->dec, codec, NULL) < 0)
        return -1;
    p->pkt = av_packet_alloc();
    p->frame = av_frame_alloc();
    return p->pkt && p->frame ? 0 : -1;
}

static snd_pcm_format_t alsa_for(enum AVSampleFormat f)
{
    switch (av_get_packed_sample_fmt(f)) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_S16: return SND_PCM_FORMAT_S16;
    case AV_SAMPLE_FMT_FLT: return SND_PCM_FORMAT_FLOAT;
    default:                return SND_PCM_FORMAT_S32;
    }
}

/* Pick an ALSA format: the source's own first, then the widest the device has. */
static int pick_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw, snd_pcm_format_t want,
                       snd_pcm_format_t *got)
{
    const snd_pcm_format_t order[] = { want, SND_PCM_FORMAT_S32, SND_PCM_FORMAT_S24_3LE,
                                       SND_PCM_FORMAT_FLOAT, SND_PCM_FORMAT_S16 };
    for (size_t i = 0; i < G_N_ELEMENTS(order); i++)
        if (snd_pcm_hw_params_test_format(pcm, hw, order[i]) == 0) {
            *got = order[i];
            return snd_pcm_hw_params_set_format(pcm, hw, order[i]);
        }
    return -1;
}

static int output_open(Player *p, const AVFrame *f)
{
    const char *dev = g_getenv("SWAYMUSIC_DEVICE");
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_uframes_t period, buffer;
    unsigned buffer_time = 250000, period_time = 25000, rate, ch;

    if (p->pcm) {
        snd_pcm_drain(p->pcm);
        snd_pcm_close(p->pcm);
        p->pcm = NULL;
    }
    swr_free(&p->swr);
    av_freep(&p->buf);
    av_freep(&p->pack);
    p->buf_frames = 0;

    if (!dev || !*dev) dev = "default";
    if (snd_pcm_open(&p->pcm, dev, SND_PCM_STREAM_PLAYBACK, 0) < 0) {
        g_printerr(APP ": cannot open '%s', using 'default'\n", dev);
        if (snd_pcm_open(&p->pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0)
            return -1;
    }

    rate = f->sample_rate;
    ch = f->ch_layout.nb_channels > 2 ? 2 : f->ch_layout.nb_channels;
    snd_pcm_hw_params_alloca(&hw);
    if (snd_pcm_hw_params_any(p->pcm, hw) < 0 ||
        snd_pcm_hw_params_set_access(p->pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0 ||
        pick_format(p->pcm, hw, alsa_for(f->format), &p->out_alsa) < 0 ||
        snd_pcm_hw_params_set_channels_near(p->pcm, hw, &ch) < 0 ||
        snd_pcm_hw_params_set_rate_near(p->pcm, hw, &rate, NULL) < 0)
        return -1;
    snd_pcm_hw_params_set_buffer_time_near(p->pcm, hw, &buffer_time, NULL);
    snd_pcm_hw_params_set_period_time_near(p->pcm, hw, &period_time, NULL);
    if (snd_pcm_hw_params(p->pcm, hw) < 0)
        return -1;
    p->can_pause = snd_pcm_hw_params_can_pause(hw);
    snd_pcm_get_params(p->pcm, &buffer, &period);
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(p->pcm, sw) == 0) {
        snd_pcm_sw_params_set_start_threshold(p->pcm, sw, buffer / 2);
        snd_pcm_sw_params(p->pcm, sw);
    }

    p->out_rate = rate;
    p->out_ch = ch;
    switch (p->out_alsa) {
    case SND_PCM_FORMAT_S16:   p->out_av = AV_SAMPLE_FMT_S16; break;
    case SND_PCM_FORMAT_FLOAT: p->out_av = AV_SAMPLE_FMT_FLT; break;
    default:                   p->out_av = AV_SAMPLE_FMT_S32; break;
    }

    AVChannelLayout out_layout;
    av_channel_layout_default(&out_layout, ch);
    int err = swr_alloc_set_opts2(&p->swr, &out_layout, p->out_av, rate,
                                  &f->ch_layout, f->format, f->sample_rate, 0, NULL);
    av_channel_layout_uninit(&out_layout);
    if (err < 0)
        return -1;
    /* only matter if the device forced a conversion */
    av_opt_set_int(p->swr, "filter_size", 64, 0);
    av_opt_set_double(p->swr, "cutoff", 0.97, 0);
    if (p->out_av == AV_SAMPLE_FMT_S16 && alsa_for(f->format) != SND_PCM_FORMAT_S16)
        av_opt_set_int(p->swr, "dither_method", SWR_DITHER_TRIANGULAR, 0);
    if (swr_init(p->swr) < 0)
        return -1;

    p->in_rate = f->sample_rate;
    p->in_fmt = f->format;
    p->in_ch = f->ch_layout.nb_channels;
    g_message("%s: %d Hz %s %dch -> %u Hz %s %uch", dev, p->in_rate,
              av_get_sample_fmt_name(f->format), p->in_ch, rate,
              snd_pcm_format_name(p->out_alsa), ch);
    return 0;
}

static void publish_position(Player *p, unsigned gen)
{
    snd_pcm_sframes_t delay = 0;
    int64_t pos = p->written_us;
    if (p->pcm && p->out_rate && snd_pcm_delay(p->pcm, &delay) == 0 && delay > 0)
        pos -= (int64_t)delay * 1000000 / p->out_rate;
    pthread_mutex_lock(&ctl.lock);
    if (ctl.gen == gen && ctl.seek_us < 0)
        ctl.pos_us = MAX(pos, 0);
    pthread_mutex_unlock(&ctl.lock);
}

/* TRUE when the current track must be abandoned. */
static gboolean interrupted(unsigned gen)
{
    pthread_mutex_lock(&ctl.lock);
    gboolean r = ctl.quit || ctl.gen != gen || ctl.seek_us >= 0;
    pthread_mutex_unlock(&ctl.lock);
    return r;
}

/* Block while paused. */
static void wait_if_paused(Player *p, unsigned gen)
{
    pthread_mutex_lock(&ctl.lock);
    if (!ctl.paused || ctl.quit || ctl.gen != gen || ctl.seek_us >= 0) {
        pthread_mutex_unlock(&ctl.lock);
        return;
    }
    pthread_mutex_unlock(&ctl.lock);

    publish_position(p, gen);
    gboolean held = p->pcm && p->can_pause && snd_pcm_pause(p->pcm, 1) == 0;
    int64_t resume_at = -1;
    if (p->pcm && !held) {           /* no hardware pause: drop, re-decode on resume */
        pthread_mutex_lock(&ctl.lock);
        resume_at = ctl.pos_us;
        pthread_mutex_unlock(&ctl.lock);
        snd_pcm_drop(p->pcm);
        snd_pcm_prepare(p->pcm);
    }

    pthread_mutex_lock(&ctl.lock);
    while (ctl.paused && !ctl.quit && ctl.gen == gen && ctl.seek_us < 0)
        pthread_cond_wait(&ctl.cond, &ctl.lock);
    if (resume_at >= 0 && ctl.gen == gen && ctl.seek_us < 0)
        ctl.seek_us = resume_at;
    pthread_mutex_unlock(&ctl.lock);

    if (held && (interrupted(gen) || snd_pcm_pause(p->pcm, 0) < 0)) {
        snd_pcm_drop(p->pcm);        /* don't replay stale audio after a seek */
        snd_pcm_prepare(p->pcm);
    }
}

/* Write interleaved frames of `samples`; returns -1 if interrupted or the device is gone. */
static int pcm_write(Player *p, unsigned gen, const uint8_t *data, int frames)
{
    size_t bpf = (size_t)av_get_bytes_per_sample(p->out_av) * p->out_ch;

    if (p->out_alsa == SND_PCM_FORMAT_S24_3LE) {
        const int32_t *in = (const int32_t *)data;
        uint8_t *o = p->pack;
        for (size_t i = 0; i < (size_t)frames * p->out_ch; i++) {
            uint32_t v = (uint32_t)in[i];
            *o++ = v >> 8;
            *o++ = v >> 16;
            *o++ = v >> 24;
        }
        data = p->pack;
        bpf = 3u * p->out_ch;
    }

    while (frames > 0) {
        wait_if_paused(p, gen);
        if (interrupted(gen))
            return -1;
        snd_pcm_uframes_t n = MIN(frames, 1024);
        snd_pcm_sframes_t w = snd_pcm_writei(p->pcm, data, n);
        if (w < 0) {
            if (snd_pcm_recover(p->pcm, (int)w, 1) < 0)
                return -1;
            continue;
        }
        data += (size_t)w * bpf;
        frames -= (int)w;
        p->written_us += (int64_t)w * 1000000 / p->out_rate;
        publish_position(p, gen);
    }
    return 0;
}

/* Convert (or flush when in == NULL) and play. */
static int convert_and_write(Player *p, unsigned gen, const uint8_t **in, int in_count)
{
    int need = swr_get_out_samples(p->swr, in_count);
    if (need <= 0)
        return 0;
    if (need > p->buf_frames) {
        av_freep(&p->buf);
        av_freep(&p->pack);
        p->buf_frames = 0;
        if (av_samples_alloc(&p->buf, NULL, p->out_ch, need, p->out_av, 0) < 0)
            return -1;
        if (p->out_alsa == SND_PCM_FORMAT_S24_3LE &&
            !(p->pack = av_malloc((size_t)need * p->out_ch * 3)))
            return -1;
        p->buf_frames = need;
    }
    int got = swr_convert(p->swr, &p->buf, need, in, in_count);
    return got > 0 ? pcm_write(p, gen, p->buf, got) : got;
}

static int play_frame(Player *p, unsigned gen)
{
    AVFrame *f = p->frame;
    AVStream *st = p->fmt->streams[p->stream];
    const uint8_t *in[64];
    int ch = f->ch_layout.nb_channels, offset = 0;

    if (ch < 1 || ch > 64 || f->sample_rate <= 0)
        return 0;

    if (f->best_effort_timestamp != AV_NOPTS_VALUE) {
        int64_t start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
        int64_t t = av_rescale_q(f->best_effort_timestamp - start, st->time_base,
                                 AV_TIME_BASE_Q);
        if (p->skip_until_us > t) {
            int64_t drop = av_rescale(p->skip_until_us - t, f->sample_rate, 1000000);
            if (drop >= f->nb_samples)
                return 0;
            offset = (int)drop;
            t = p->skip_until_us;
        }
        if (p->skip_until_us >= 0) {
            p->written_us = t;
            p->skip_until_us = -1;
        }
    }

    if (!p->swr || f->sample_rate != p->in_rate || f->format != p->in_fmt || ch != p->in_ch)
        if (output_open(p, f) < 0)
            return -1;

    int bps = av_get_bytes_per_sample(f->format);
    if (av_sample_fmt_is_planar(f->format))
        for (int i = 0; i < ch; i++)
            in[i] = f->extended_data[i] + (size_t)offset * bps;
    else
        in[0] = f->extended_data[0] + (size_t)offset * bps * ch;

    return convert_and_write(p, gen, in, f->nb_samples - offset);
}

static void do_seek(Player *p, int64_t us)
{
    AVStream *st = p->fmt->streams[p->stream];
    int64_t start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    /* land slightly early (Opus needs pre-roll), then discard up to the target */
    int64_t ts = start + av_rescale_q(MAX(us - 100000, 0), AV_TIME_BASE_Q, st->time_base);

    if (av_seek_frame(p->fmt, p->stream, ts, AVSEEK_FLAG_BACKWARD) < 0)
        return;
    avcodec_flush_buffers(p->dec);
    if (p->pcm) {
        snd_pcm_drop(p->pcm);
        snd_pcm_prepare(p->pcm);
    }
    if (p->swr)
        swr_init(p->swr);        /* discards buffered samples */
    p->skip_until_us = us;
    p->written_us = us;
}

/* Decode one track until end, stop, or track change. */
static void play_track(const char *path, unsigned gen)
{
    Player p = { 0 };
    gboolean failed = FALSE, produced = FALSE;

    if (player_open(&p, path) < 0) {
        failed = TRUE;
        goto done;
    }
    p.skip_until_us = -1;

    for (;;) {
        wait_if_paused(&p, gen);

        pthread_mutex_lock(&ctl.lock);
        gboolean leave = ctl.quit || ctl.gen != gen;
        int64_t seek = ctl.seek_us;
        if (!leave) {            /* a pending seek may belong to the next track */
            ctl.seek_us = -1;
            if (seek >= 0)
                ctl.pos_us = seek;
        }
        pthread_mutex_unlock(&ctl.lock);
        if (leave)
            goto out;
        if (seek >= 0)
            do_seek(&p, seek);

        int r = av_read_frame(p.fmt, p.pkt);
        gboolean eof = r < 0;
        if (!eof && p.pkt->stream_index != p.stream) {
            av_packet_unref(p.pkt);
            continue;
        }
        r = avcodec_send_packet(p.dec, eof ? NULL : p.pkt);
        av_packet_unref(p.pkt);
        if (r < 0 && !eof)
            continue;                /* damaged packet: skip it */

        gboolean cut = FALSE;
        while (avcodec_receive_frame(p.dec, p.frame) >= 0) {
            int w = play_frame(&p, gen);
            av_frame_unref(p.frame);
            if (w < 0) {
                if (!interrupted(gen)) {
                    failed = TRUE;
                    goto done;
                }
                cut = TRUE;
                break;
            }
            produced = TRUE;
        }
        if (eof && !cut) {
            if (p.swr)
                convert_and_write(&p, gen, NULL, 0);
            if (interrupted(gen)) {  /* seek or change during the tail */
                pthread_mutex_lock(&ctl.lock);
                gboolean seeking = !ctl.quit && ctl.gen == gen;
                pthread_mutex_unlock(&ctl.lock);
                if (seeking)
                    continue;
                goto out;
            }
            if (p.pcm)
                snd_pcm_drain(p.pcm);
            failed = !produced;
            break;
        }
    }

done: {
        TrackEnd *e = g_new(TrackEnd, 1);
        e->gen = gen;
        e->failed = failed;
        g_idle_add_full(G_PRIORITY_DEFAULT, on_track_end, e, g_free);
    }
out:
    if (p.pcm && interrupted(gen))
        snd_pcm_drop(p.pcm);
    player_close(&p);
}

static void *audio_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&ctl.lock);
    while (!ctl.quit) {
        if (!ctl.path) {
            pthread_cond_wait(&ctl.cond, &ctl.lock);
            continue;
        }
        char *path = ctl.path;
        unsigned gen = ctl.gen;
        ctl.path = NULL;
        pthread_mutex_unlock(&ctl.lock);
        play_track(path, gen);
        g_free(path);
        pthread_mutex_lock(&ctl.lock);
    }
    pthread_mutex_unlock(&ctl.lock);
    return NULL;
}

/* Hand a new track (or NULL = stop) to the audio thread. */
static void audio_load(const char *path, int64_t start_us, gboolean paused)
{
    pthread_mutex_lock(&ctl.lock);
    g_free(ctl.path);
    ctl.path = g_strdup(path);
    app.gen = ++ctl.gen;
    ctl.seek_us = start_us > 0 ? start_us : -1;
    ctl.pos_us = MAX(start_us, 0);
    ctl.paused = paused;
    pthread_cond_broadcast(&ctl.cond);
    pthread_mutex_unlock(&ctl.lock);
}

static int64_t position_us(void)
{
    pthread_mutex_lock(&ctl.lock);
    int64_t v = ctl.pos_us;
    pthread_mutex_unlock(&ctl.lock);
    return app.length_us > 0 ? MIN(v, app.length_us) : v;
}

/* ================================================================ playlist */

static gboolean is_audio(const char *name)
{
    static const char *const ext[] = {
        "flac", "opus", "mp3", "ogg", "oga", "m4a", "m4b", "aac", "wav", "aif", "aiff",
        "ape", "wv", "wma", "mka", "mpc", "dsf", "tta", "alac", "caf", NULL };
    const char *dot = strrchr(name, '.');
    if (!dot || name[0] == '.')
        return FALSE;
    for (int i = 0; ext[i]; i++)
        if (g_ascii_strcasecmp(dot + 1, ext[i]) == 0)
            return TRUE;
    return FALSE;
}

/* Sort key: natural order ("2" before "10"); works for non-UTF-8 names too. */
static char *sort_key(const char *name)
{
    char *utf = g_filename_display_name(name);
    char *key = g_utf8_collate_key_for_filename(utf, -1);
    g_free(utf);
    return key;
}

static int key_cmp(const char *ka, const char *a, const char *kb, const char *b)
{
    int c = strcmp(ka, kb);
    return c ? c : strcmp(a, b);
}

/* Closest audio file after (dir=+1) or before (dir=-1) `file` in its folder. */
static char *neighbour(const char *file, int dir)
{
    char *folder = g_path_get_dirname(file);
    char *base = g_path_get_basename(file);
    char *base_key = sort_key(base), *best = NULL, *best_key = NULL, *result = NULL;
    GDir *d = g_dir_open(folder, 0, NULL);
    const char *name;

    while (d && (name = g_dir_read_name(d))) {
        if (!is_audio(name))
            continue;
        char *key = sort_key(name);
        if (key_cmp(key, name, base_key, base) * dir > 0 &&
            (!best || key_cmp(key, name, best_key, best) * dir < 0)) {
            g_free(best);
            g_free(best_key);
            best = g_strdup(name);
            best_key = key;
        } else {
            g_free(key);
        }
    }
    if (d)
        g_dir_close(d);
    if (best)
        result = g_build_filename(folder, best, NULL);
    g_free(best);
    g_free(best_key);
    g_free(base_key);
    g_free(base);
    g_free(folder);
    return result;
}

/* ================================================================ metadata */

static char *tag(AVFormatContext *fmt, int stream, const char *key)
{
    AVDictionaryEntry *e = (AVDictionaryEntry *)av_dict_get(fmt->metadata, key, NULL, 0);
    if (!e && stream >= 0)
        e = (AVDictionaryEntry *)av_dict_get(fmt->streams[stream]->metadata, key, NULL, 0);
    return e && *e->value ? g_utf8_make_valid(e->value, -1) : NULL;
}

static char *save_art(const void *data, size_t size)
{
    char *file = g_strdup_printf("%s/cover-%u", app.art_dir, ++app.serial);
    if (!g_file_set_contents(file, data, (gssize)size, NULL)) {
        g_free(file);
        return NULL;
    }
    return file;
}

static char *folder_art(const char *path)
{
    static const char *const names[] = { "cover", "folder", "front", "album" };
    static const char *const exts[] = { "jpg", "jpeg", "png", "webp" };
    char *folder = g_path_get_dirname(path), *found = NULL, *result = NULL;
    GDir *d = g_dir_open(folder, 0, NULL);
    const char *name;

    while (d && !found && (name = g_dir_read_name(d)))
        for (size_t i = 0; i < G_N_ELEMENTS(names) && !found; i++)
            for (size_t j = 0; j < G_N_ELEMENTS(exts) && !found; j++) {
                char *want = g_strdup_printf("%s.%s", names[i], exts[j]);
                if (g_ascii_strcasecmp(want, name) == 0)
                    found = g_build_filename(folder, name, NULL);
                g_free(want);
            }
    if (d)
        g_dir_close(d);
    if (found) {
        char *data = NULL;
        gsize len = 0;
        GStatBuf sb;
        if (g_stat(found, &sb) == 0 && sb.st_size < 32 * 1024 * 1024 &&
            g_file_get_contents(found, &data, &len, NULL))
            result = save_art(data, len);
        g_free(data);
    }
    g_free(found);
    g_free(folder);
    return result;
}

static void clear_meta(void)
{
    if (app.art_file)
        g_unlink(app.art_file);
    g_clear_pointer(&app.art_file, g_free);
    g_clear_pointer(&app.title, g_free);
    g_clear_pointer(&app.artist, g_free);
    app.length_us = 0;
}

static void read_meta(const char *path)
{
    AVFormatContext *fmt = NULL;
    char *url = g_strconcat("file:", path, NULL);

    clear_meta();
    if (avformat_open_input(&fmt, url, NULL, NULL) >= 0) {
        if (avformat_find_stream_info(fmt, NULL) >= 0) {
            int a = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
            app.title = tag(fmt, a, "title");
            app.artist = tag(fmt, a, "artist");
            if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
                app.length_us = fmt->duration;

            AVStream *pic = NULL;    /* prefer the "front cover" picture */
            for (unsigned i = 0; i < fmt->nb_streams; i++) {
                AVStream *s = fmt->streams[i];
                if (!(s->disposition & AV_DISPOSITION_ATTACHED_PIC) || s->attached_pic.size <= 0)
                    continue;
                const AVDictionaryEntry *c = av_dict_get(s->metadata, "comment", NULL, 0);
                if (!pic || (c && g_ascii_strcasecmp(c->value, "Cover (front)") == 0))
                    pic = s;
            }
            if (pic)
                app.art_file = save_art(pic->attached_pic.data, pic->attached_pic.size);
        }
        avformat_close_input(&fmt);
    }
    g_free(url);
    if (!app.art_file)
        app.art_file = folder_art(path);
    if (!app.title)
        app.title = g_filename_display_basename(path);
}

/* =================================================================== MPRIS */

static void clock_text(char *out, size_t n, int64_t us)
{
    long s = (long)(us / 1000000);
    if (s >= 3600)
        snprintf(out, n, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else
        snprintf(out, n, "%ld:%02ld", s / 60, s % 60);
}

/* "1:23 ━━━●──── 4:05" on one line - SwayNC shows xesam:album as the subtitle. */
static char *progress_line(void)
{
    char a[24], b[24];
    int64_t pos = position_us();
    GString *s = g_string_new(NULL);
    int knob = app.length_us > 0
                   ? (int)(pos * (BAR_CELLS - 1) / app.length_us) : 0;

    clock_text(a, sizeof a, pos);
    clock_text(b, sizeof b, app.length_us);
    g_string_append_printf(s, "%s ", a);
    for (int i = 0; i < BAR_CELLS; i++)
        g_string_append(s, i < knob ? "━" : i == knob ? "●" : "─");
    g_string_append_printf(s, " %s", b);
    return g_string_free(s, FALSE);
}

static GVariant *metadata_variant(void)
{
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    if (app.file) {
        char *id = g_strdup_printf("/org/swaymusic/track/%u", app.gen);
        g_variant_builder_add(&b, "{sv}", "mpris:trackid", g_variant_new_object_path(id));
        g_free(id);

        char *title = app.artist && app.text_bar
                          ? g_strdup_printf("%s · %s", app.title, app.artist)
                          : g_strdup(app.title);
        g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_take_string(title));
        /* SwayNC prints "artist - album": with the bar on, the artist is in the title */
        if (app.artist && !app.text_bar) {
            const char *list[] = { app.artist };
            g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_new_strv(list, 1));
        }
        if (app.text_bar) {
            g_free(app.last_line);
            app.last_line = progress_line();
            g_variant_builder_add(&b, "{sv}", "xesam:album",
                                  g_variant_new_string(app.last_line));
        }
        g_variant_builder_add(&b, "{sv}", "mpris:length",
                              g_variant_new_int64(app.length_us));
        if (app.art_file) {
            char *uri = g_filename_to_uri(app.art_file, NULL, NULL);
            if (uri)
                g_variant_builder_add(&b, "{sv}", "mpris:artUrl",
                                      g_variant_new_take_string(uri));
        }
        char *url = g_filename_to_uri(app.file, NULL, NULL);
        if (url)
            g_variant_builder_add(&b, "{sv}", "xesam:url", g_variant_new_take_string(url));
    }
    return g_variant_builder_end(&b);
}

static void emit_changed(gboolean metadata, gboolean status)
{
    GVariantBuilder b;
    if (!app.bus)
        return;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    if (metadata)
        g_variant_builder_add(&b, "{sv}", "Metadata", metadata_variant());
    if (status)
        g_variant_builder_add(&b, "{sv}", "PlaybackStatus", g_variant_new_string(app.status));
    g_dbus_connection_emit_signal(app.bus, NULL, OBJ_PATH,
                                  "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                  g_variant_new("(sa{sv}as)", IF_PLAYER, &b, NULL), NULL);
}

static void emit_seeked(int64_t us)
{
    g_dbus_connection_emit_signal(app.bus, NULL, OBJ_PATH, IF_PLAYER, "Seeked",
                                  g_variant_new("(x)", us), NULL);
}

static void set_status(const char *s)
{
    app.status = s;
    app.idle_ticks = 0;
}

static void load_file(const char *path, gboolean paused)
{
    char *copy = g_strdup(path);     /* `path` may be app.file itself */
    g_free(app.file);
    app.file = copy;
    read_meta(app.file);
    set_status(paused ? "Paused" : "Playing");
    audio_load(app.file, 0, paused);
    emit_changed(TRUE, TRUE);
}

static void stop_playback(void)
{
    audio_load(NULL, 0, FALSE);
    set_status("Stopped");
    emit_changed(TRUE, TRUE);
}

static void go(int dir)
{
    if (!app.file)
        return;
    gboolean paused = strcmp(app.status, "Paused") == 0;
    char *next = neighbour(app.file, dir);
    app.errors_in_row = 0;
    if (next)
        load_file(next, paused);
    else if (dir < 0)
        load_file(app.file, paused);             /* first song: restart it */
    else
        stop_playback();                         /* end of folder */
    g_free(next);
}

static gboolean on_track_end(gpointer data)
{
    const TrackEnd *e = data;
    if (e->gen != app.gen || !app.file)
        return G_SOURCE_REMOVE;                  /* stale: track already changed */
    app.errors_in_row = e->failed ? app.errors_in_row + 1 : 0;
    char *next = app.errors_in_row < 5 ? neighbour(app.file, 1) : NULL;
    if (e->failed)
        g_printerr(APP ": could not play '%s'\n", app.file);
    if (next)
        load_file(next, FALSE);
    else
        stop_playback();
    g_free(next);
    return G_SOURCE_REMOVE;
}

static void set_paused(gboolean paused)
{
    if (!app.file)
        return;
    if (strcmp(app.status, "Stopped") == 0) {
        if (!paused)
            load_file(app.file, FALSE);
        return;
    }
    pthread_mutex_lock(&ctl.lock);
    ctl.paused = paused;
    pthread_cond_broadcast(&ctl.cond);
    pthread_mutex_unlock(&ctl.lock);
    set_status(paused ? "Paused" : "Playing");
    emit_changed(TRUE, TRUE);
}

static void seek_to(int64_t us)
{
    if (!app.file || app.length_us <= 0)
        return;
    us = CLAMP(us, 0, MAX(app.length_us - 200000, 0));
    if (strcmp(app.status, "Stopped") == 0) {
        audio_load(app.file, us, TRUE);
        set_status("Paused");
    } else {
        pthread_mutex_lock(&ctl.lock);
        ctl.seek_us = us;
        ctl.pos_us = us;
        pthread_cond_broadcast(&ctl.cond);
        pthread_mutex_unlock(&ctl.lock);
    }
    emit_seeked(us);
    emit_changed(TRUE, TRUE);
}

static gboolean on_tick(gpointer data)
{
    (void)data;
    if (strcmp(app.status, "Playing") == 0) {
        if (app.text_bar) {
            char *line = progress_line();
            if (g_strcmp0(line, app.last_line) != 0)
                emit_changed(TRUE, FALSE);
            g_free(line);
        }
    } else if (strcmp(app.status, "Stopped") == 0 && ++app.idle_ticks > IDLE_QUIT_SECONDS) {
        g_main_loop_quit(app.loop);
    }
    return G_SOURCE_CONTINUE;
}

static const char introspection[] =
    "<node>"
    " <interface name='" IF_ROOT "'>"
    "  <method name='Raise'/><method name='Quit'/>"
    "  <property name='CanQuit' type='b' access='read'/>"
    "  <property name='CanRaise' type='b' access='read'/>"
    "  <property name='HasTrackList' type='b' access='read'/>"
    "  <property name='Identity' type='s' access='read'/>"
    "  <property name='DesktopEntry' type='s' access='read'/>"
    "  <property name='SupportedUriSchemes' type='as' access='read'/>"
    "  <property name='SupportedMimeTypes' type='as' access='read'/>"
    " </interface>"
    " <interface name='" IF_PLAYER "'>"
    "  <method name='Next'/><method name='Previous'/><method name='Pause'/>"
    "  <method name='PlayPause'/><method name='Stop'/><method name='Play'/>"
    "  <method name='Seek'><arg type='x' direction='in'/></method>"
    "  <method name='SetPosition'><arg type='o' direction='in'/><arg type='x' direction='in'/></method>"
    "  <method name='OpenUri'><arg type='s' direction='in'/></method>"
    "  <signal name='Seeked'><arg type='x'/></signal>"
    "  <property name='PlaybackStatus' type='s' access='read'/>"
    "  <property name='Rate' type='d' access='read'/>"
    "  <property name='Metadata' type='a{sv}' access='read'/>"
    "  <property name='Volume' type='d' access='read'/>"
    "  <property name='Shuffle' type='b' access='readwrite'/>"
    "  <property name='LoopStatus' type='s' access='readwrite'/>"
    "  <property name='Position' type='x' access='read'/>"
    "  <property name='MinimumRate' type='d' access='read'/>"
    "  <property name='MaximumRate' type='d' access='read'/>"
    "  <property name='CanGoNext' type='b' access='read'/>"
    "  <property name='CanGoPrevious' type='b' access='read'/>"
    "  <property name='CanPlay' type='b' access='read'/>"
    "  <property name='CanPause' type='b' access='read'/>"
    "  <property name='CanSeek' type='b' access='read'/>"
    "  <property name='CanControl' type='b' access='read'/>"
    " </interface>"
    "</node>";

static void on_method(GDBusConnection *c, const char *sender, const char *path,
                      const char *iface, const char *method, GVariant *args,
                      GDBusMethodInvocation *inv, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)data;

    if (!strcmp(method, "OpenUri")) {
        const char *uri;
        g_variant_get(args, "(&s)", &uri);
        char *file = g_filename_from_uri(uri, NULL, NULL);
        if (file && g_file_test(file, G_FILE_TEST_IS_REGULAR)) {
            app.errors_in_row = 0;
            load_file(file, FALSE);
        }
        g_free(file);
    } else if (!strcmp(method, "Next")) {
        go(1);
    } else if (!strcmp(method, "Previous")) {
        go(-1);
    } else if (!strcmp(method, "Play")) {
        set_paused(FALSE);
    } else if (!strcmp(method, "Pause")) {
        set_paused(TRUE);
    } else if (!strcmp(method, "PlayPause")) {
        set_paused(strcmp(app.status, "Playing") == 0);
    } else if (!strcmp(method, "Stop") || !strcmp(method, "Quit")) {
        g_main_loop_quit(app.loop);              /* removes the card */
    } else if (!strcmp(method, "Seek")) {
        int64_t off;
        g_variant_get(args, "(x)", &off);
        seek_to(position_us() + CLAMP(off, -INT64_MAX / 2, INT64_MAX / 2));
    } else if (!strcmp(method, "SetPosition")) {
        const char *id;
        int64_t pos;
        g_variant_get(args, "(&ox)", &id, &pos);
        if (pos >= 0 && pos <= app.length_us)
            seek_to(pos);
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *on_get(GDBusConnection *c, const char *sender, const char *path,
                        const char *iface, const char *p, GError **error, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)error; (void)data;
    static const char *const schemes[] = { "file", NULL };
    static const char *const mimes[] = { "audio/flac", "audio/ogg", "audio/mpeg", NULL };

    if (!strcmp(p, "Identity")) return g_variant_new_string("SwayMusic");
    if (!strcmp(p, "DesktopEntry")) return g_variant_new_string(APP);
    if (!strcmp(p, "SupportedUriSchemes")) return g_variant_new_strv(schemes, -1);
    if (!strcmp(p, "SupportedMimeTypes")) return g_variant_new_strv(mimes, -1);
    if (!strcmp(p, "PlaybackStatus")) return g_variant_new_string(app.status);
    if (!strcmp(p, "Metadata")) return metadata_variant();
    if (!strcmp(p, "Shuffle")) return g_variant_new_boolean(TRUE);
    if (!strcmp(p, "LoopStatus")) return g_variant_new_string("Playlist");
    if (!strcmp(p, "Position")) return g_variant_new_int64(position_us());
    if (!strcmp(p, "Volume") || !strcmp(p, "Rate") || !strcmp(p, "MinimumRate") ||
        !strcmp(p, "MaximumRate")) return g_variant_new_double(1.0);
    if (!strcmp(p, "CanRaise") || !strcmp(p, "HasTrackList"))
        return g_variant_new_boolean(FALSE);
    return g_variant_new_boolean(TRUE);
}

/*
 * SwayNC's card has no custom buttons, so its shuffle button (left of previous)
 * is used as -10 s and its repeat button (right of next) as +10 s. Clicking one
 * writes the property; we seek and announce the unchanged value again, which
 * also re-enables the button.
 */
static gboolean on_set(GDBusConnection *c, const char *sender, const char *path,
                       const char *iface, const char *p, GVariant *value,
                       GError **error, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)value; (void)error; (void)data;
    gboolean back = !strcmp(p, "Shuffle");
    GVariantBuilder b;

    seek_to(position_us() + (back ? -SKIP_US : SKIP_US));
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", p, back ? g_variant_new_boolean(TRUE)
                                              : g_variant_new_string("Playlist"));
    g_dbus_connection_emit_signal(app.bus, NULL, OBJ_PATH,
                                  "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                  g_variant_new("(sa{sv}as)", IF_PLAYER, &b, NULL), NULL);
    return TRUE;
}

static const GDBusInterfaceVTable vtable = { on_method, on_get, on_set, { 0 } };

/* ================================================================== client */

static GVariant *call(const char *iface, const char *method, GVariant *args)
{
    return g_dbus_connection_call_sync(app.bus, BUS_NAME, OBJ_PATH, iface, method, args,
                                       NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000,
                                       NULL, NULL);
}

static GVariant *remote_prop(const char *name)
{
    GVariant *r = call("org.freedesktop.DBus.Properties", "Get",
                       g_variant_new("(ss)", IF_PLAYER, name));
    GVariant *v = NULL;
    if (r) {
        g_variant_get(r, "(v)", &v);
        g_variant_unref(r);
    }
    return v;
}

/* Control commands for the slider and keybinds. Returns -1 if argv is not one. */
static int client_command(int argc, char **argv)
{
    static const struct { const char *cmd, *method; } simple[] = {
        { "toggle", "PlayPause" }, { "play", "Play" }, { "pause", "Pause" },
        { "next", "Next" }, { "prev", "Previous" }, { "quit", "Stop" } };
    const char *cmd = argv[1];

    for (size_t i = 0; i < G_N_ELEMENTS(simple); i++)
        if (argc == 2 && !strcmp(cmd, simple[i].cmd)) {
            GVariant *r = call(IF_PLAYER, simple[i].method, NULL);
            if (r) g_variant_unref(r);
            return r ? 0 : 1;
        }

    gboolean is_pos = argc == 2 && !strcmp(cmd, "pos");
    gboolean is_seek = argc == 3 && !strcmp(cmd, "seek");
    if (!is_pos && !is_seek)
        return -1;

    int64_t length = 0;
    const char *track = NULL;
    GVariant *meta = remote_prop("Metadata");
    if (meta) {
        g_variant_lookup(meta, "mpris:length", "x", &length);
        g_variant_lookup(meta, "mpris:trackid", "&o", &track);
    }
    if (is_pos) {                                /* 0..1000 for the slider */
        int64_t pos = 0;
        GVariant *v = length > 0 ? remote_prop("Position") : NULL;
        if (v) {
            pos = g_variant_get_int64(v);
            g_variant_unref(v);
        }
        printf("%d\n", length > 0 ? (int)CLAMP(pos * 1000 / length, 0, 1000) : 0);
    } else if (length > 0 && track) {
        double v = g_ascii_strtod(argv[2], NULL);
        if (!isfinite(v)) v = 0;
        int64_t target = (int64_t)(CLAMP(v, 0, 1000) / 1000.0 * (double)length);
        GVariant *r = call(IF_PLAYER, "SetPosition", g_variant_new("(ox)", track, target));
        if (r) g_variant_unref(r);
    }
    if (meta) g_variant_unref(meta);
    return 0;
}

/* ==================================================================== main */

static gboolean on_signal(gpointer data)
{
    (void)data;
    g_main_loop_quit(app.loop);
    return G_SOURCE_CONTINUE;
}

static void on_bus_closed(GDBusConnection *c, gboolean vanished, GError *e, gpointer data)
{
    (void)c; (void)vanished; (void)e; (void)data;
    g_main_loop_quit(app.loop);
}

static void quiet_log(const char *domain, GLogLevelFlags level, const char *msg, gpointer d)
{
    (void)domain; (void)level; (void)d;
    if (g_getenv("SWAYMUSIC_DEBUG"))
        g_printerr(APP ": %s\n", msg);
}

static void usage(void)
{
    puts("usage: " APP " FILE              play FILE, then the rest of its folder\n"
         "       " APP " toggle|play|pause|next|prev|quit\n"
         "       " APP " pos | seek 0-1000\n"
         "env:   SWAYMUSIC_DEVICE=hw:0,0   direct ALSA\n"
         "       SWAYMUSIC_NO_BAR=1        no text progress bar in the card\n"
         "       SWAYMUSIC_DEBUG=1         show the output format");
}

int main(int argc, char **argv)
{
    int status = 1;
    GDBusNodeInfo *node = NULL;
    guint reg_root = 0, reg_player = 0, tick = 0, sig_int = 0, sig_term = 0;
    char *path = NULL;
    pthread_t audio;

    setlocale(LC_ALL, "");
    if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
        usage();
        return argc < 2;
    }
    g_log_set_handler(NULL, G_LOG_LEVEL_MESSAGE, quiet_log, NULL);
    av_log_set_level(AV_LOG_QUIET);

    app.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!app.bus) {
        g_printerr(APP ": no D-Bus session bus\n");
        return 1;
    }
    g_dbus_connection_set_exit_on_close(app.bus, FALSE);

    int cmd = client_command(argc, argv);
    if (cmd >= 0) {
        status = cmd;
        goto out;
    }

    /* a path or a file:// URI */
    GFile *gf = g_file_new_for_commandline_arg(argv[1]);
    path = g_file_get_path(gf);
    g_object_unref(gf);
    if (!path || !g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        g_printerr(APP ": not a file: %s\n", argv[1]);
        goto out;
    }

    node = g_dbus_node_info_new_for_xml(introspection, NULL);
    if (!node)
        goto out;
    app.loop = g_main_loop_new(NULL, FALSE);
    reg_root = g_dbus_connection_register_object(app.bus, OBJ_PATH, node->interfaces[0],
                                                 &vtable, NULL, NULL, NULL);
    reg_player = g_dbus_connection_register_object(app.bus, OBJ_PATH, node->interfaces[1],
                                                   &vtable, NULL, NULL, NULL);
    if (!reg_root || !reg_player)
        goto out;

    /* single instance: whoever owns the name plays; everyone else forwards */
    GVariant *r = g_dbus_connection_call_sync(
        app.bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "RequestName", g_variant_new("(su)", BUS_NAME, 4u /* DO_NOT_QUEUE */),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    guint32 owner = 0;
    if (r) {
        g_variant_get(r, "(u)", &owner);
        g_variant_unref(r);
    }
    if (owner != 1) {
        char *uri = g_filename_to_uri(path, NULL, NULL);
        GVariant *o = uri ? call(IF_PLAYER, "OpenUri", g_variant_new("(s)", uri)) : NULL;
        status = o ? 0 : 1;
        if (o) g_variant_unref(o);
        g_free(uri);
        goto out;
    }

    const char *runtime = g_get_user_runtime_dir();
    app.art_dir = g_build_filename(runtime, APP, NULL);
    if (g_mkdir_with_parents(app.art_dir, 0700) != 0)
        goto out;
    app.text_bar = !g_getenv("SWAYMUSIC_NO_BAR");

    if (pthread_create(&audio, NULL, audio_main, NULL) != 0)
        goto out;
    sig_int = g_unix_signal_add(SIGINT, on_signal, NULL);
    sig_term = g_unix_signal_add(SIGTERM, on_signal, NULL);
    g_signal_connect(app.bus, "closed", G_CALLBACK(on_bus_closed), NULL);
    tick = g_timeout_add(500, on_tick, NULL);
    load_file(path, FALSE);
    g_main_loop_run(app.loop);
    status = 0;

    pthread_mutex_lock(&ctl.lock);
    ctl.quit = TRUE;
    pthread_cond_broadcast(&ctl.cond);
    pthread_mutex_unlock(&ctl.lock);
    pthread_join(audio, NULL);
    app.gen++;                              /* ignore late end-of-track events */
    g_dbus_connection_flush_sync(app.bus, NULL, NULL);

out:
    if (tick) g_source_remove(tick);
    if (sig_int) g_source_remove(sig_int);
    if (sig_term) g_source_remove(sig_term);
    while (g_main_context_iteration(NULL, FALSE))
        ;                                   /* run pending destroy notifies */
    if (reg_root) g_dbus_connection_unregister_object(app.bus, reg_root);
    if (reg_player) g_dbus_connection_unregister_object(app.bus, reg_player);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    if (node) g_dbus_node_info_unref(node);
    clear_meta();
    if (app.art_dir) g_rmdir(app.art_dir);
    g_free(app.art_dir);
    g_free(app.file);
    g_free(app.last_line);
    g_free(ctl.path);
    g_free(path);
    if (app.loop) g_main_loop_unref(app.loop);
    g_object_unref(app.bus);
    snd_config_update_free_global();
    return status;
}
