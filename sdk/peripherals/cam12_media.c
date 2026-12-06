/* Agent-side UVC stills and UAC1 PCM. The Antenna worker owns USB unless a
 * background audio thread is running. Ownership transfers back after join. */
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include "antenna_host.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "usb/usb_host.h"
#include "cam12_formats.h"

enum { URBS = 3, ISO_PACKETS = 8, MAX_JPEG = 512*1024 };
enum action { IDLE, PHOTO, RECORD, PLAY };
typedef struct { usb_transfer_t *transfer; bool pending, done; unsigned frames; } slot;
static usb_host_client_handle_t client;
static usb_device_handle_t device;
static uint8_t waiting_address;
static bool installed, gone, claimed;
static int ep0_mps = 64;
static slot ctrl, slots[URBS];
static media_endpoint ep;
static media_formats formats;
static speaker_feature speaker_controls;
static enum action action;
static int64_t deadline;
static char problem[150];
static uint8_t *frame;
static unsigned capacity, used, sequence, played, out_frames, service_periods;
static unsigned drops;
static uint32_t bulk_payload, bulk_received;
static uint8_t bulk_flags;
static int fid = -1;
static bool lost, complete;
static pcm_input playback;
enum audio_state { NEVER_STARTED, RUNNING, FINISHED, FAILED, CANCELLED };
typedef struct {
    _Atomic unsigned state, frames, drops;
    unsigned total;
    char error[sizeof problem];
} audio_session;
static audio_session player, recorder, *background;
static pthread_t audio_thread;
static bool audio_joinable;  /* Only the Antenna worker reads/writes this. */
static _Atomic unsigned cancel_audio;
static uint8_t *player_pcm;
static uint8_t *recorded_wav;
static size_t recorded_size;

static int fail(const char *where, int error)
{
    if (!problem[0]) snprintf(problem, sizeof problem, "%s (%d)", where, error);
    return -1;
}

static void transfer_done(usb_transfer_t *t)
{
    slot *s = t->context;
    s->pending = false;
    s->done = true;
}

static void device_event(const usb_host_client_event_msg_t *e, void *unused)
{
    (void)unused;
    if (e->event == USB_HOST_CLIENT_EVENT_DEV_GONE && device == e->dev_gone.dev_hdl) {
        gone = true;
    } else if (e->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        /* The old handle can still be draining when re-enumeration arrives. */
        waiting_address = e->new_dev.address;
    }
}

static void pump(TickType_t ticks)
{
    uint32_t events = 0;
    if (installed) usb_host_lib_handle_events(0, &events);
    if (client) usb_host_client_handle_events(client, ticks);
}

static void tick(uint32_t ignored)
{
    (void)ignored;
    if (audio_joinable) {
        if (atomic_load(&background->state) == RUNNING || pthread_join(audio_thread, NULL)) return;
        audio_joinable = false;
        background = NULL;
    }
    pump(0);
    if (gone && !claimed && !ctrl.pending && device && usb_host_device_close(client, device) == ESP_OK) {
        device = NULL;
        formats = (media_formats){0};
        speaker_controls = (speaker_feature){0};
    }
    if (!device && waiting_address) {
        uint8_t address = waiting_address;
        waiting_address = 0;
        if (usb_host_device_open(client, address, &device) != ESP_OK) return;
        const usb_config_desc_t *cfg;
        const usb_device_desc_t *desc;
        gone = false;
        ep0_mps = 64;
        if (!usb_host_get_device_descriptor(device, &desc)) ep0_mps = desc->bMaxPacketSize0;
        if (!usb_host_get_active_config_descriptor(device, &cfg)) {
            formats = read_formats((const uint8_t *)cfg, cfg->wTotalLength);
            speaker_controls = find_speaker_feature((const uint8_t *)cfg, cfg->wTotalLength, formats.speaker);
        }
    }
}

static int control(unsigned type, unsigned request, unsigned value, unsigned index, uint8_t *data, unsigned len)
{
    if (!device || gone || ctrl.pending || ep0_mps <= 0) return fail("USB control unavailable", -1);
    if (!ctrl.transfer && usb_host_transfer_alloc(8 + 128, 0, &ctrl.transfer)) return fail("EP0 allocation", -1);
    usb_transfer_t *t = ctrl.transfer;
    usb_setup_packet_t *setup = (usb_setup_packet_t *)t->data_buffer;
    *setup = (usb_setup_packet_t){.bmRequestType=type, .bRequest=request, .wValue=value,
                                  .wIndex=index, .wLength=len};
    if (len > 64) return fail("USB control length", len);
    bool input = (type & 0x80) != 0;
    if (!input && len) memcpy(t->data_buffer + 8, data, len);
    t->device_handle = device; t->bEndpointAddress = 0; t->callback = transfer_done; t->context = &ctrl;
    t->num_bytes = 8 + (input ? (len + ep0_mps - 1) / ep0_mps * ep0_mps : len);
    ctrl.done = false;
    int err = usb_host_transfer_submit_control(client, t);
    if (err) return fail("EP0 submit", err);
    ctrl.pending = true;
    while (ctrl.pending && !gone && esp_timer_get_time() < deadline) pump(1);
    if (ctrl.pending) return fail("EP0 time limit", request);
    if (t->status != USB_TRANSFER_STATUS_COMPLETED) {
        if (!problem[0]) snprintf(problem, sizeof problem, "EP0 %02x:%02x value=%04x index=%04x status=%d",
                                  type, request, value, index, t->status);
        return t->status == USB_TRANSFER_STATUS_STALL ? 1 : -1;
    }
    if (input && len) {
        if (t->actual_num_bytes < (int)(8 + len)) return fail("Short EP0 response", t->actual_num_bytes);
        memcpy(data, t->data_buffer + 8, len);
    }
    return 0;
}

static int start_interface(media_endpoint endpoint)
{
    ep = endpoint;
    int rc = usb_host_interface_claim(client, device, ep.interface, ep.alternate);
    if (rc) return fail("USB interface claim", rc);
    claimed = true;
    if (ep.alternate && control(1, 11, ep.alternate, ep.interface, NULL, 0)) return -1;
    return 0;
}

static int negotiate_video(unsigned *bulk_len)
{
    video_format *v = &formats.video;
    if (!v->kind) return fail("No supported UVC MJPEG/YUY2 format", -1);
    unsigned len = v->version >= 0x150 ? 48 : v->version >= 0x110 ? 34 : 26;
    uint8_t probe[48] = {0};
    put16(probe, 1); probe[2] = v->format; probe[3] = v->frame; put32(probe + 4, v->interval);
    if (control(0x21, 1, 0x0100, v->interface, probe, len) ||
        control(0xa1, 0x81, 0x0100, v->interface, probe, len)) return -1;
    if (probe[2] != v->format || probe[3] != v->frame) return fail("Unexpected UVC format or frame index", probe[2]);
    const usb_config_desc_t *cfg;
    if (usb_host_get_active_config_descriptor(device, &cfg)) return fail("Missing USB configuration", -1);
    uint32_t payload = u32(probe + 22);
    media_endpoint endpoint = video_endpoint((const uint8_t *)cfg, cfg->wTotalLength, *v, payload);
    if (!endpoint.mps) return fail("No alternate setting fits negotiated UVC payload", (int)payload);
    if (endpoint.type == BULK && payload < (unsigned)endpoint.mps)
        return fail("Unsupported UVC bulk payload size", (int)payload);
    if (control(0x21, 1, 0x0200, v->interface, probe, len)) return -1;
    bulk_payload = payload;
    /* A UVC bulk payload may span many URBs. Bound the DMA buffers separately
     * from the device's negotiated payload and the complete image size. */
    unsigned slice = payload < 2048 ? payload : 2048;
    *bulk_len = endpoint.type == BULK ? (slice + endpoint.mps - 1) / endpoint.mps * endpoint.mps : 0;
    return start_interface(endpoint);
}

static int open_audio(pcm_format mode)
{
    if (!mode.rate) return fail("No matching UAC1 PCM16 interface", -1);
    if (start_interface(mode.ep)) return -1;
    if (mode.set_frequency) {
        uint8_t rate[3] = {mode.rate, mode.rate >> 8, mode.rate >> 16};
        if (control(0x22, 1, 0x0100, ep.address, rate, 3)) return -1;
        /* CAM12 accepts SET_CUR but stalls GET_CUR on both fixed-rate endpoints.
         * A variable-rate endpoint must report the selected clock. */
        if (!mode.fixed_frequency) {
            if (control(0xa2, 0x81, 0x0100, ep.address, rate, 3)) return -1;
            if ((u16(rate) | ((unsigned)rate[2] << 16)) != mode.rate)
                return fail("USB PCM rate readback mismatch", ep.address);
        }
    }
    return 0;
}

static bool whole_image(void)
{
    if (lost) return false;
    if (formats.video.kind == YUY2) return used == (unsigned)(formats.video.width * formats.video.height * 2);
    if (used < 4 || frame[0] != 0xff || frame[1] != 0xd8) return false;
    while (used > 4 && frame[used-1] == 0) used--;
    return frame[used-2] == 0xff && frame[used-1] == 0xd9;
}

static void begin_payload(uint8_t flags)
{
    int id = flags & 1;
    if (fid != id) {
        if (fid >= 0 && whole_image()) { complete = true; return; }
        if (used) drops++;
        fid = id; used = 0; lost = false;
    }
    if (flags & 0x40) lost = true;
}

static void pixel_bytes(const uint8_t *p, unsigned bytes)
{
    if (bytes > capacity - used) lost = true;
    if (!lost && !complete && bytes) { memcpy(frame + used, p, bytes); used += bytes; }
}

static void end_payload(uint8_t flags)
{
    if (!complete && (flags & 2)) {
        complete = whole_image();
        if (!complete) { drops++; used = 0; }
        lost = false;
    }
}

static void bulk_video(const uint8_t *p, unsigned n, bool short_packet)
{
    while (n && !complete) {
        unsigned part = bulk_payload - bulk_received;
        if (part > n) part = n;
        unsigned header_size = 0;
        if (!bulk_received) {
            if (part < 2 || p[0] < 2 || p[0] > part) { lost = true; bulk_flags = 0; }
            else { header_size = p[0]; bulk_flags = p[1]; begin_payload(bulk_flags); }
        }
        pixel_bytes(p + header_size, part - header_size);
        p += part; n -= part; bulk_received += part;
        if (bulk_received == bulk_payload) { end_payload(bulk_flags); bulk_received = 0; }
    }
    /* A short packet or a ZLP terminates a bulk payload before its maximum. */
    if (short_packet && bulk_received) { end_payload(bulk_flags); bulk_received = 0; }
}

static void receive_packet(const uint8_t *data, unsigned n)
{
    if (action == PHOTO) {
        if (n < 2 || data[0] < 2 || data[0] > n) { lost = true; return; }
        begin_payload(data[1]); pixel_bytes(data + data[0], n - data[0]); end_payload(data[1]);
    }
    if (action == RECORD) {
        unsigned alignment = formats.mic.channels * 2;
        n = n > capacity - used ? capacity - used : n;
        n -= n % alignment;
        memcpy(frame + 44 + used, data, n);
        used += n;
        complete = used == capacity;
    }
}

static int16_t sample_at(unsigned index, unsigned channel)
{
    const uint8_t *p = playback.data + 2 * (index * playback.channels);
    if (playback.channels == 1) return (int16_t)u16(p);
    if (formats.speaker.channels == 1) return ((int16_t)u16(p) + (int16_t)u16(p + 2)) / 2;
    return (int16_t)u16(p + 2 * channel);
}

static void fill_speaker(slot *s)
{
    usb_transfer_t *t = s->transfer;
    unsigned total = 0, rate = formats.speaker.rate, channels = formats.speaker.channels;
    s->frames = 0;
    for (int i = 0; i < t->num_isoc_packets; i++) {
        unsigned samples = (service_periods + 1) * rate / 1000 - service_periods * rate / 1000;
        service_periods++;
        t->isoc_packet_desc[i].num_bytes = samples * 2 * channels;
        uint8_t *p = t->data_buffer + total;
        for (unsigned j = 0; j < samples; j++) {
            for (unsigned c = 0; c < channels; c++) {
                int16_t value = 0;
                if (sequence < out_frames) {
                    unsigned index = playback.rate == rate ? sequence : (uint64_t)sequence * playback.rate / rate;
                    value = sample_at(index, c);
                }
                put16(p, (uint16_t)value); p += 2;
            }
            if (sequence < out_frames) { sequence++; s->frames++; }
        }
        total += samples * 2 * channels;
    }
    t->num_bytes = total;
}

static int submit(slot *s)
{
    if (action == PLAY) {
        if (sequence == out_frames) return 0;
        fill_speaker(s);
    }
    s->done = false;
    int err = usb_host_transfer_submit(s->transfer);
    if (err) return fail("USB stream submit", err);
    s->pending = true;
    return 0;
}

static int stream(unsigned bulk_len)
{
    for (unsigned i = 0; i < URBS; i++) {
        slot *s = &slots[i];
        int packets = ep.type == BULK ? 0 : background == &recorder ? 24 : ISO_PACKETS;
        unsigned bytes = packets ? (unsigned)(ep.mps * packets) : bulk_len;
        if (usb_host_transfer_alloc(bytes, packets, &s->transfer)) return fail("USB stream DMA allocation", bytes);
        usb_transfer_t *t = s->transfer;
        t->device_handle = device; t->bEndpointAddress = ep.address; t->callback = transfer_done; t->context = s;
        t->num_bytes = bytes;
        for (int p = 0; p < packets; p++) t->isoc_packet_desc[p].num_bytes = ep.mps;
        if (submit(s)) return -1;
    }
    unsigned next = 0;
    while (!complete && !gone && !atomic_load(&cancel_audio) && esp_timer_get_time() < deadline) {
        pump(1);
        for (unsigned queued = 0; queued < URBS && !complete; queued++) {
            slot *s = &slots[next];
            if (!s->done) break;
            s->done = false;
            usb_transfer_t *t = s->transfer;
            if (t->status != USB_TRANSFER_STATUS_COMPLETED) return fail("USB streaming status", t->status);
            if (!t->num_isoc_packets) bulk_video(t->data_buffer, t->actual_num_bytes, t->actual_num_bytes < t->num_bytes);
            unsigned offset = 0;
            for (int i = 0; i < t->num_isoc_packets && !complete; i++) {
                usb_isoc_packet_desc_t packet = t->isoc_packet_desc[i];
                if (packet.status != USB_TRANSFER_STATUS_COMPLETED) {
                    drops++;
                    if (action == PLAY) return fail("USB speaker did not accept an isochronous packet", packet.status);
                    if (background == &recorder) return fail("USB microphone skipped an isochronous packet", packet.status);
                    lost = true;
                } else if (action == PLAY && packet.actual_num_bytes != packet.num_bytes) {
                    drops++;
                    return fail("Short USB speaker packet", packet.actual_num_bytes);
                } else if (action == RECORD && packet.actual_num_bytes % (2 * formats.mic.channels)) {
                    drops++;
                    return fail("Misaligned USB microphone packet", packet.actual_num_bytes);
                } else if (action != PLAY && packet.actual_num_bytes)
                    receive_packet(t->data_buffer + offset, packet.actual_num_bytes);
                offset += packet.num_bytes;
            }
            if (action == PLAY) {
                played += s->frames; complete = played == out_frames;
            }
            if (background) atomic_store(&background->frames, action == PLAY ? played : used / (2 * formats.mic.channels));
            if (!complete && submit(s)) return -1;
            next = (next + 1) % URBS;
        }
    }
    return complete ? 0 : fail(gone ? "USB media device disconnected" : "USB media acquisition time limit", drops);
}

static int release_stream(void)
{
    if (claimed) {
        bool pending = false;
        for (unsigned i = 0; i < URBS; i++) pending |= slots[i].pending;
        if (pending && !gone) {
            int err = usb_host_endpoint_halt(device, ep.address);
            if (!err) err = usb_host_endpoint_flush(device, ep.address);
            if (err) return fail("USB endpoint drain", err);
        }
    }
    deadline = esp_timer_get_time() + 400000;
    for (;;) {
        bool pending = ctrl.pending;
        for (unsigned i = 0; i < URBS; i++) pending |= slots[i].pending;
        if (!pending) break;
        if (esp_timer_get_time() >= deadline) return fail("USB transfer still in flight", -1);
        pump(1);
    }
    for (unsigned i = 0; i < URBS; i++) {
        if (slots[i].transfer && usb_host_transfer_free(slots[i].transfer)) return fail("USB transfer release", -1);
        slots[i] = (slot){0};
    }
    if (claimed) {
        if (!gone && ep.alternate && control(1, 11, 0, ep.interface, NULL, 0)) return -1;
        if (usb_host_interface_release(client, device, ep.interface)) return fail("USB interface release", ep.interface);
        claimed = false;
    }
    if (ctrl.transfer && usb_host_transfer_free(ctrl.transfer)) return fail("EP0 release", -1);
    ctrl = (slot){0};
    return 0;
}

static int stop(void)
{
    if (audio_joinable) {
        atomic_store(&cancel_audio, 1);
        if (pthread_join(audio_thread, NULL)) return -1;
        audio_joinable = false;
        background = NULL;
    }
    if (release_stream()) return -1;
    if (device && usb_host_device_close(client, device)) return -1;
    device = NULL;
    if (client && usb_host_client_deregister(client)) return -1;
    client = NULL;
    if (installed) {
        uint32_t events = 0;
        int err = usb_host_device_free_all();
        if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED) return -1;
        deadline = esp_timer_get_time() + 800000;
        while (err == ESP_ERR_NOT_FINISHED && !(events & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE)) {
            if (esp_timer_get_time() >= deadline) return -1;
            usb_host_lib_handle_events(1, &events);
        }
        if (usb_host_uninstall()) return -1;
        installed = false;
    }
    free(frame); frame = NULL;
    free(recorded_wav); recorded_wav = NULL; recorded_size = 0;
    return 0;
}

static int publish_photo(void)
{
    if (formats.video.kind == MJPEG) return antenna_output("image/jpeg", frame, used);
    /* 8-bit grayscale BMP from YUY2's real luminance samples. */
    unsigned w = formats.video.width, h = formats.video.height, stride = (w + 3) & ~3U;
    unsigned pixels = stride * h, base = 14 + 40 + 1024, size = base + pixels;
    uint8_t *bmp = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bmp) return fail("BMP allocation", size);
    memcpy(bmp, "BM", 2); put32(bmp + 2, size); put32(bmp + 10, base);
    put32(bmp + 14, 40); put32(bmp + 18, w); put32(bmp + 22, h);
    put16(bmp + 26, 1); put16(bmp + 28, 8); put32(bmp + 34, pixels); put32(bmp + 46, 256);
    for (unsigned i = 0; i < 256; i++) memset(bmp + 54 + i*4, i, 3);
    for (unsigned y = 0; y < h; y++) for (unsigned x = 0; x < w; x++)
        bmp[base + (h-1-y)*stride + x] = frame[2*(y*w+x)];
    int rc = antenna_output("image/bmp", bmp, size);
    free(bmp); return rc;
}

static int media_info(void)
{
    char json[240];
    snprintf(json, sizeof json, "{\"connected\":%s,\"video\":\"%s\",\"width\":%d,\"height\":%d,"
             "\"mic_hz\":%u,\"mic_channels\":%u,\"speaker_hz\":%u,\"speaker_channels\":%u}",
             device && !gone ? "true" : "false", formats.video.kind == MJPEG ? "MJPEG" :
             formats.video.kind == YUY2 ? "YUY2" : "none", formats.video.width, formats.video.height,
             formats.mic.rate, formats.mic.channels, formats.speaker.rate, formats.speaker.channels);
    return antenna_return_json(json);
}

enum { UNKNOWN_LEVEL = INT32_MIN, MUTE_CONTROL = 1, VOLUME_CONTROL = 2 };

static int read_feature(unsigned request, unsigned selector, int channel)
{
    if (channel < 0 || problem[0]) return UNKNOWN_LEVEL;
    uint8_t bytes[2];
    unsigned len = selector == MUTE_CONTROL ? 1 : 2;
    unsigned index = (speaker_controls.unit << 8) | speaker_controls.interface;
    int rc = control(0xa1, request, (selector << 8) | channel, index, bytes, len);
    if (rc == 1) problem[0] = 0;  /* Optional GET stalled. Its value is unknown. */
    if (rc) return UNKNOWN_LEVEL;
    return len == 1 ? bytes[0] : (int16_t)u16(bytes);
}

static const char *level_json(int value, char *out)
{
    if (value == UNKNOWN_LEVEL) return "null";
    snprintf(out, 16, "%d", value);
    return out;
}

static int speaker_level(bool update)
{
    speaker_feature f = speaker_controls;
    if (!f.unit) return update ? antenna_fail("No playback Feature Unit on the active USB audio path") :
                                 antenna_return_json("{\"supported\":false}");
    int low = read_feature(0x82, VOLUME_CONTROL, f.volume_channel);
    int high = read_feature(0x83, VOLUME_CONTROL, f.volume_channel);
    int step = read_feature(0x84, VOLUME_CONTROL, f.volume_channel);
    if (update && !problem[0]) {
        int32_t mute = 0, volume = 0;
        bool has_mute = antenna_arg_i32("muted", &mute) == 0;
        bool has_volume = antenna_arg_i32("volume_db256", &volume) == 0;
        if (has_mute == has_volume) fail("Supply exactly one of muted or volume_db256", -1);
        else if (has_mute && (f.mute_channel < 0 || (mute != 0 && mute != 1))) fail("Unsupported mute setting", mute);
        else if (has_volume && (f.volume_channel < 0 || low == UNKNOWN_LEVEL || high == UNKNOWN_LEVEL ||
                 volume < low || volume > high || volume < -96 * 256 || volume > 0 ||
                 (step > 0 && (volume - low) % step))) fail("Volume outside device limits or step", volume);
        else {
            uint8_t bytes[2];
            put16(bytes, has_mute ? mute : volume);
            unsigned selector = has_mute ? (MUTE_CONTROL << 8) | f.mute_channel :
                                           (VOLUME_CONTROL << 8) | f.volume_channel;
            control(0x21, 1, selector, (f.unit << 8) | f.interface, bytes, has_mute ? 1 : 2);
        }
    }
    int mute = read_feature(0x81, MUTE_CONTROL, f.mute_channel);
    int volume = read_feature(0x81, VOLUME_CONTROL, f.volume_channel);
    if (release_stream() || problem[0]) return antenna_fail(problem);
    char json[320], values[4][16];
    snprintf(json, sizeof json, "{\"supported\":true,\"control_interface\":%d,\"feature_unit\":%d,"
             "\"mute_channel\":%d,\"volume_channel\":%d,\"muted\":%s,\"volume_db256\":%s,"
             "\"min_db256\":%s,\"max_db256\":%s,\"step_db256\":%s}",
             f.interface, f.unit, f.mute_channel, f.volume_channel, mute == 0 ? "false" : mute == 1 ? "true" : "null",
             level_json(volume, values[0]), level_json(low, values[1]), level_json(high, values[2]), level_json(step, values[3]));
    return antenna_return_json(json);
}

static int audio_status(const audio_session *session)
{
    static const char *const states[] = {"idle", "", "completed", "failed", "cancelled"};
    unsigned state = atomic_load(&session->state);
    bool recording = session == &recorder;
    const char *label = state == RUNNING ? (recording ? "recording" : "playing") : states[state];
    char json[360];
    /* USB diagnostic text is generated locally from fixed messages and integers. */
    snprintf(json, sizeof json, "{\"state\":\"%s\",\"%s\":%u,\"total_frames\":%u,"
             "\"dropped_packets\":%u,\"error\":\"%s\"}", label, recording ? "recorded_frames" : "playback_frames",
             atomic_load(&session->frames), session->total, atomic_load(&session->drops), state == FAILED ? session->error : "");
    return antenna_return_json(json);
}

static void *stream_in_background(void *unused)
{
    (void)unused;
    bool recording = background == &recorder;
    pcm_format mode = recording ? formats.mic : formats.speaker;
    deadline = esp_timer_get_time() + 2000000;
    int rc = open_audio(mode);
    if (!rc) {
        deadline = esp_timer_get_time() + 2000000 + (int64_t)background->total * 1000000 / mode.rate;
        rc = stream(0);
    }
    if (release_stream()) rc = -1;
    if (recording && !rc && !atomic_load(&cancel_audio)) {
        wav_header(frame, used, mode.rate, mode.channels);
        recorded_wav = frame; recorded_size = used + 44; frame = NULL;
    }
    free(frame); frame = NULL;
    free(player_pcm); player_pcm = NULL;
    playback = (pcm_input){0}; action = IDLE;
    atomic_store(&background->drops, drops);
    snprintf(background->error, sizeof background->error, "%s", problem);
    atomic_store(&background->state, atomic_load(&cancel_audio) ? CANCELLED : rc ? FAILED : FINISHED);
    return NULL;
}

static int start_audio_thread(audio_session *session)
{
    background = session;
    atomic_store(&session->frames, 0); atomic_store(&session->drops, 0);
    atomic_store(&cancel_audio, 0); atomic_store(&session->state, RUNNING);
    /* Both the native USB library and its client callback run on this stack. */
    const pthread_attr_t attr = {.detachstate = PTHREAD_CREATE_JOINABLE, .stacksize = 6144};
    if (pthread_create(&audio_thread, &attr, stream_in_background, NULL)) {
        free(player_pcm); player_pcm = NULL;
        free(frame); frame = NULL;
        background = NULL; action = IDLE;
        snprintf(session->error, sizeof session->error, "USB worker creation failed");
        atomic_store(&session->state, FAILED);
        return antenna_fail(session->error);
    }
    audio_joinable = true;
    return audio_status(session);
}

static int start_recording(void)
{
    int32_t duration = 10000;
    if (antenna_arg_i32("duration_ms", &duration)) duration = 10000;
    if (duration < 100 || duration > 12000) return antenna_fail("duration_ms must be 100..12000");
    pcm_format mode = formats.mic;
    if (!mode.rate || !mode.channels) return antenna_fail("No USB microphone available");
    unsigned frames = (mode.rate * duration) / 1000;
    capacity = frames * mode.channels * 2;
    if (capacity + 44 > 1024 * 1024) return antenna_fail("WAV exceeds the 1 MiB output limit");
    frame = heap_caps_malloc(capacity + 44, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame) return antenna_fail("Cannot allocate private recording buffer");
    free(recorded_wav); recorded_wav = NULL; recorded_size = 0;
    recorder.total = frames; action = RECORD;
    return start_audio_thread(&recorder);
}

static int start_playback(const antenna_buffer_t *input)
{
    if (!parse_wav(input->data, input->size, 30, &playback))
        return antenna_fail("Supply up to 30 seconds of PCM16 LE WAV at 8 to 48 kHz, mono or stereo");
    if (!formats.speaker.rate) return antenna_fail("No USB speaker available");
    unsigned frames = (uint64_t)playback.frames * formats.speaker.rate / playback.rate;
    if (!frames) return antenna_fail("WAV is too short");
    size_t bytes = playback.frames * playback.channels * 2;
    player_pcm = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!player_pcm) return antenna_fail("Cannot allocate private playback PCM");
    /* Antenna frees the input as soon as this invocation returns. */
    memcpy(player_pcm, playback.data, bytes); playback.data = player_pcm;
    action = PLAY; out_frames = player.total = frames;
    return start_audio_thread(&player);
}

static int invoke(const char *name, const antenna_buffer_t *inputs, size_t count)
{
    if (!strcmp(name, "playback_status") && !count) return audio_status(&player);
    if (!strcmp(name, "recording_status") && !count) return audio_status(&recorder);
    if (audio_joinable) {
        if (atomic_load(&background->state) == RUNNING) return antenna_fail("USB audio transfer is in progress");
        if (pthread_join(audio_thread, NULL)) return antenna_fail("USB worker join failed");
        audio_joinable = false;
        background = NULL;
    }
    if (!strcmp(name, "read_recording") && !count) {
        if (!recorded_wav || atomic_load(&recorder.state) != FINISHED)
            return antenna_fail("No completed microphone recording");
        if (antenna_output("audio/wav", recorded_wav, recorded_size)) return antenna_fail("Cannot publish recording");
        return audio_status(&recorder);
    }
    if (!strcmp(name, "media_info")) return media_info();
    if (!device || gone) return antenna_fail("No USB camera enumerated");
    if (claimed || ctrl.pending) return antenna_fail("Previous USB resources require stop/recovery");
    unsigned bulk = 0;
    int rc = 0;
    problem[0] = 0; used = played = sequence = out_frames = service_periods = drops = 0;
    bulk_received = bulk_payload = 0;
    fid = -1; lost = complete = false; playback = (pcm_input){0};
    deadline = esp_timer_get_time() + 3200000;
    if (!strcmp(name, "start_recording") && !count) return start_recording();
    if (!strcmp(name, "start_playback") && count == 1) return start_playback(inputs);
    if (!count && !strcmp(name, "get_speaker_level")) return speaker_level(false);
    if (!count && !strcmp(name, "set_speaker_level")) return speaker_level(true);
    if (!strcmp(name, "capture_photo") && !count) {
        action = PHOTO;
        capacity = formats.video.kind == YUY2 ? formats.video.width * formats.video.height * 2U : MAX_JPEG;
        frame = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        rc = frame ? negotiate_video(&bulk) : fail("Image buffer allocation", capacity);
    } else if (!strcmp(name, "record_audio") && !count) {
        int32_t millis = 500;
        if (antenna_arg_i32("duration_ms", &millis)) millis = 500;
        if (millis < 100 || millis > 1500) return antenna_fail("duration_ms must be 100..1500");
        action = RECORD;
        capacity = formats.mic.rate * (unsigned)millis / 1000 * formats.mic.channels * 2;
        frame = heap_caps_malloc(44 + capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        rc = frame ? open_audio(formats.mic) : fail("Audio buffer allocation", capacity);
    } else if (!strcmp(name, "play_audio") && count == 1) {
        if (!parse_wav(inputs[0].data, inputs[0].size, 2, &playback))
            return antenna_fail("Supply up to two seconds of PCM16 LE WAV, 8–48 kHz, mono or stereo");
        action = PLAY;
        out_frames = (uint64_t)playback.frames * formats.speaker.rate / playback.rate;
        rc = open_audio(formats.speaker);
        if (!rc && !out_frames) rc = fail("WAV is too short", 0);
    } else return antenna_fail("Unsupported operation or input count");
    if (!rc) rc = stream(bulk);
    if (release_stream()) rc = -1;
    if (!rc && action == PHOTO) rc = publish_photo();
    if (!rc && action == RECORD) {
        wav_header(frame, used, formats.mic.rate, formats.mic.channels);
        rc = antenna_output("audio/wav", frame, used + 44);
    }
    char result[150];
    snprintf(result, sizeof result, "{\"captured_bytes\":%u,\"playback_frames\":%u,\"dropped_packets\":%u}",
             used, played, drops);
    free(frame); frame = NULL; action = IDLE;
    if (rc) return antenna_fail(problem[0] ? problem : "Media result publication failed");
    return antenna_return_json(result);
}

#define OBJECT "{\"type\":\"object\"}"
#define OP(n, desc, args) "{\"name\":\"" n "\",\"description\":\"" desc "\",\"input_schema\":" args ",\"output_schema\":" OBJECT "}"
#define NONE "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}"
int app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    static const char manifest[] = "{\"operations\":["
        OP("media_info", "Read actual supported USB media modes", NONE) ","
        OP("capture_photo", "Capture one UVC MJPEG or YUY2 still", NONE) ","
        OP("get_speaker_level", "Read playback mute and volume in 1/256 dB; null means unavailable", NONE) ","
        OP("set_speaker_level", "Set playback mute or bounded device volume and read back available controls",
           "{\"type\":\"object\",\"minProperties\":1,\"maxProperties\":1,\"properties\":{"
           "\"muted\":{\"type\":\"integer\",\"enum\":[0,1]},\"volume_db256\":{\"type\":\"integer\",\"minimum\":-24576,\"maximum\":0}},"
           "\"additionalProperties\":false}") ","
        OP("record_audio", "Capture PCM16 WAV from the USB microphone",
           "{\"type\":\"object\",\"properties\":{\"duration_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":1500}},\"additionalProperties\":false}") ","
        OP("start_recording", "Start a continuous PCM16 microphone recording, default ten seconds",
           "{\"type\":\"object\",\"properties\":{\"duration_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":12000}},\"additionalProperties\":false}") ","
        OP("recording_status", "Read the microphone recording state and frame count", NONE) ","
        OP("read_recording", "Return the last completed recording as WAV", NONE) ","
        OP("play_audio", "Send a PCM16 WAV input to the USB speaker", NONE) ","
        OP("start_playback", "Start one continuous PCM16 WAV up to 30 seconds; takes one binary input", NONE) ","
        OP("playback_status", "Read the USB playback state and completed frame count", NONE) "],\"channels\":[]}";
    const antenna_module_t module = {.abi_version = ANTENNA_ABI_VERSION, .struct_size=sizeof module,
        .manifest_json=manifest, .invoke=invoke, .tick=tick, .stop=stop};
    int rc = antenna_register(&module);
    if (rc) return rc;
    const usb_host_config_t host = {.intr_flags=ESP_INTR_FLAG_LEVEL1};
    rc = usb_host_install(&host);
    if (rc) return rc;
    installed = true;
    const usb_host_client_config_t cfg = {.is_synchronous=false,.max_num_event_msg=8,
                                           .async={.client_event_callback=device_event}};
    return usb_host_client_register(&cfg, &client);
}
