/* Descriptor and container helpers local to the media ELF. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { CLASS_VIDEO = 14, CLASS_AUDIO = 1, ISOCHRONOUS = 1, BULK = 2 };
enum { NO_VIDEO, MJPEG, YUY2 };

typedef struct {
    int interface, alternate, address, type, mps, interval;
} media_endpoint;

typedef struct {
    int kind, interface, format, frame, width, height, address, version;
    uint32_t interval;
} video_format;

typedef struct {
    media_endpoint ep;
    unsigned rate, channels, terminal;
    bool set_frequency, fixed_frequency;
} pcm_format;

typedef struct {
    int interface, unit, mute_channel, volume_channel;
} speaker_feature;

typedef struct {
    video_format video;
    pcm_format mic, speaker;
} media_formats;

static unsigned u16(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return u16(p) | ((uint32_t)u16(p + 2) << 16); }
static void put16(uint8_t *p, uint32_t n) { p[0] = n; p[1] = n >> 8; }
static void put32(uint8_t *p, uint32_t n) { put16(p, n); put16(p + 2, n >> 16); }

static unsigned rate_score(unsigned rate)
{
    return rate > 16000 ? rate - 16000 : 16000 - rate;
}

static unsigned pcm_rate(const uint8_t *d, unsigned n)
{
    if (n < 8 || d[3] != 1 || d[4] < 1 || d[4] > 2 || d[5] != 2 || d[6] != 16) return 0;
    unsigned count = d[7], best = 0;
    if (n < 8 + 3 * (count ? count : 2)) return 0;
    for (unsigned i = 0; i < (count ? count : 2); i++) {
        const uint8_t *p = d + 8 + 3 * i;
        unsigned rate = u16(p) | ((unsigned)p[2] << 16);
        if (!count && i == 1 && best && best <= 16000 && 16000 <= rate) return 16000;
        if (rate >= 8000 && rate <= 48000 && (!best || rate_score(rate) < rate_score(best))) best = rate;
    }
    return best;
}

static unsigned video_score(int kind, unsigned w, unsigned h)
{
    unsigned pixels = w * h;
    unsigned difference = pixels > 320 * 240 ? pixels - 320 * 240 : 320 * 240 - pixels;
    return difference + (kind == MJPEG ? 0 : 2000000);
}

static media_formats read_formats(const uint8_t *config, size_t length)
{
    media_formats f = {0};
    int cls = 0, sub = 0, protocol = 0, interface = 0, alternate = 0;
    int uv_kind = 0, uv_format = 0, video_ep = 0, version = 0x100;
    unsigned rate = 0, channels = 0, terminal = 0;
    bool pcm = false, fixed_frequency = false;
    pcm_format *current_audio = NULL;
    for (size_t i = 0; i + 2 <= length;) {
        const uint8_t *d = config + i;
        unsigned n = d[0];
        if (n < 2 || n > length - i) break;
        i += n;
        if (d[1] == 4 && n >= 9) {
            interface = d[2]; alternate = d[3]; cls = d[5]; sub = d[6]; protocol = d[7];
            rate = channels = terminal = 0;
            pcm = fixed_frequency = false; current_audio = NULL; uv_kind = 0;
        } else if (d[1] == 0x24 && n >= 3 && cls == CLASS_VIDEO) {
            if (sub == 1 && d[2] == 1 && n >= 5) version = u16(d + 3);
            if (sub != 2) continue;
            if (d[2] == 1 && n >= 7) video_ep = d[6];
            if (d[2] == 6 && n >= 5) { uv_kind = MJPEG; uv_format = d[3]; }
            if (d[2] == 4 && n >= 21) {
                uv_kind = !memcmp(d + 5, "YUY2", 4) ? YUY2 : NO_VIDEO; uv_format = d[3];
            }
            if (((d[2] == 7 && uv_kind == MJPEG) || (d[2] == 5 && uv_kind == YUY2)) && n >= 26) {
                unsigned w = u16(d + 5), h = u16(d + 7);
                if (!w || !h || w > 1920 || h > 1080 || (uv_kind == YUY2 && (w * h > 640*480 || w % 2))) continue;
                if (f.video.kind && video_score(f.video.kind, f.video.width, f.video.height)
                                    <= video_score(uv_kind, w, h)) continue;
                uint32_t interval = u32(d + 21);
                if (d[25] && n >= 26 + 4U*d[25]) {
                    for (unsigned j = 0; j < d[25]; j++) {
                        uint32_t candidate = u32(d + 26 + j*4);
                        if (candidate > interval && candidate <= 2000000) interval = candidate;
                    }
                }
                if (interval) f.video = (video_format){uv_kind, interface, uv_format, d[3],
                    (int)w, (int)h, video_ep, version, interval};
            }
        } else if (cls == CLASS_AUDIO && sub == 2 && protocol == 0) {
            if (d[1] == 0x24 && n >= 7 && d[2] == 1) {
                pcm = u16(d + 5) == 1; terminal = d[3];
            }
            if (d[1] == 0x24 && n >= 8 && d[2] == 2) {
                rate = pcm_rate(d, n); channels = d[4]; fixed_frequency = d[7] == 1;
            }
            if (d[1] == 5 && n >= 7) {
                current_audio = NULL;
                unsigned mps = u16(d + 4) & 0x7ff;
                if (!pcm || !rate || !alternate || (d[3] & 3) != ISOCHRONOUS ||
                    (d[3] & 0x30) || d[6] != 1 || mps < (rate + 999) / 1000 * 2 * channels) continue;
                pcm_format *mode = d[2] & 0x80 ? &f.mic : &f.speaker;
                if (mode->rate && rate_score(mode->rate) <= rate_score(rate)) continue;
                *mode = (pcm_format){{interface, alternate, d[2], ISOCHRONOUS, (int)mps, d[6]},
                                     rate, channels, terminal, false, fixed_frequency};
                current_audio = mode;
            }
            if (current_audio && d[1] == 0x25 && n >= 4 && d[2] == 1)
                current_audio->set_frequency = (d[3] & 1) != 0;
        }
    }
    return f;
}

/* Match the playback streaming terminal to its attached Feature Unit within
 * the AudioControl collection. A microphone can expose identical selectors. */
static speaker_feature find_speaker_feature(const uint8_t *config, size_t length, pcm_format speaker)
{
    speaker_feature result = {.mute_channel = -1, .volume_channel = -1};
    bool audio_control = false, in_collection = false;
    int interface = 0;
    for (size_t i = 0; speaker.terminal && i + 2 <= length;) {
        const uint8_t *d = config + i;
        unsigned n = d[0];
        if (n < 2 || n > length - i) break;
        i += n;
        if (d[1] == 4 && n >= 9) {
            interface = d[2];
            audio_control = d[5] == CLASS_AUDIO && d[6] == 1 && d[7] == 0;
            in_collection = false;
        } else if (audio_control && d[1] == 0x24 && n >= 8) {
            if (d[2] == 1 && n >= 8U + d[7])
                in_collection = memchr(d + 8, speaker.ep.interface, d[7]) != NULL;
            if (!in_collection || d[2] != 6 || d[4] != speaker.terminal || !d[5]) continue;
            unsigned fields = (n - 7) / d[5];
            if (!fields) continue;
            result.interface = interface; result.unit = d[3];
            /* Prefer master. For mono playback the sole physical channel
             * also controls the entire signal when master lacks a selector. */
            for (unsigned channel = 0; channel < fields && channel <= (speaker.channels == 1); channel++) {
                unsigned mask = d[6 + channel * d[5]];
                if ((mask & 1) && result.mute_channel < 0) result.mute_channel = channel;
                if ((mask & 2) && result.volume_channel < 0) result.volume_channel = channel;
            }
            break;
        }
    }
    return result;
}

static media_endpoint video_endpoint(const uint8_t *config, size_t length, video_format v, uint32_t payload)
{
    media_endpoint best = {0};
    bool video = false;
    unsigned alternate = 0;
    for (size_t i = 0; i + 2 <= length;) {
        const uint8_t *d = config + i;
        if (d[0] < 2 || d[0] > length - i) break;
        i += d[0];
        if (d[1] == 4 && d[0] >= 9) {
            video = d[2] == v.interface && d[5] == CLASS_VIDEO && d[6] == 2;
            alternate = d[3];
        } else if (video && d[1] == 5 && d[0] >= 7 && (d[2] & 0x80) && (!v.address || d[2] == v.address)) {
            int mps = u16(d + 4) & 0x7ff, type = d[3] & 3;
            if (!mps || (type != BULK && type != ISOCHRONOUS)) continue;
            if (type == ISOCHRONOUS && (uint32_t)mps < payload) continue;
            if (!best.mps || mps < best.mps)
                best = (media_endpoint){v.interface, (int)alternate, d[2], type, mps, d[6]};
        }
    }
    return best;
}

static void wav_header(uint8_t *w, unsigned bytes, unsigned rate, unsigned channels)
{
    memcpy(w, "RIFF", 4); put32(w + 4, bytes + 36); memcpy(w + 8, "WAVEfmt ", 8);
    put32(w + 16, 16); put16(w + 20, 1); put16(w + 22, channels); put32(w + 24, rate);
    put32(w + 28, rate * channels * 2); put16(w + 32, channels * 2); put16(w + 34, 16);
    memcpy(w + 36, "data", 4); put32(w + 40, bytes);
}

typedef struct { const uint8_t *data; unsigned frames, channels, rate; } pcm_input;

static bool parse_wav(const uint8_t *buf, size_t size, unsigned max_seconds, pcm_input *in)
{
    if (size < 44 || memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4) ||
        u32(buf + 4) < 36 || u32(buf + 4) > size - 8) return false;
    size = (size_t)u32(buf + 4) + 8;
    for (size_t i = 12; i + 8 <= size;) {
        const uint8_t *chunk = buf + i;
        unsigned n = u32(chunk + 4);
        i += 8;
        if (n > size - i) return false;
        if (!memcmp(chunk, "fmt ", 4) && n >= 16) {
            if (u16(buf+i) != 1 || u16(buf+i+14) != 16) return false;
            in->channels = u16(buf+i+2); in->rate = u32(buf+i+4);
            if (!in->channels || in->channels > 2 || in->rate < 8000 || in->rate > 48000) return false;
        } else if (!memcmp(chunk, "data", 4) && in->channels) {
            in->frames = n / (2 * in->channels);
            in->data = buf + i;
            return in->frames && in->frames <= in->rate * max_seconds && n == in->frames * 2 * in->channels;
        }
        i += n + (n & 1);
    }
    return false;
}
