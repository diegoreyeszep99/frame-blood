// SPDX-License-Identifier: GPL-3.0-only
// WASAPI shared-mode audio renderer for the Media Foundation playback thread.
// One event-driven render client at the default console endpoint, fed 16-bit
// PCM decoded by the source reader and converted to float32 when the device
// mix format asks for it. The playback thread owns pacing and alignment: it
// passes the wall clock of the first frame since open or flush, and starts the
// client at that time so device position 0 lines up with the first audio pts.

#include "fb_internal.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <string.h>

// Manual interface ids: this is plain C, so __uuidof is unavailable.
static const GUID FB_CLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static const GUID FB_IID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static const GUID FB_IID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 }
};
static const GUID FB_IID_IAudioRenderClient = {
    0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 }
};
static const GUID FB_IID_ISimpleAudioVolume = {
    0x87CE5498, 0x68D6, 0x44E5, { 0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8 }
};

#define FB_AUDIO_REL(p) \
    do { \
        if (p) { \
            (p)->lpVtbl->Release(p); \
            (p) = NULL; \
        } \
    } while (0)

// 150 ms shared-mode buffer: enough prefill to absorb a decode hiccup; the
// T10 probe measured a flat device clock against the playback wall clock.
#define FB_AUDIO_BUFFER_100NS 1500000LL

struct FbAudio {
    IMMDeviceEnumerator *enumerator;
    IMMDevice *device;
    IAudioClient *client;
    IAudioRenderClient *render;
    ISimpleAudioVolume *volume;
    HANDLE event;
    WAVEFORMATEX *mix;
    UINT32 rate;
    UINT32 channels;
    uint32_t tag;
    UINT32 buf_frames;
    int started;
    int have_zero;
    double zero_wall;
    int dead;
    char error[192];
};

static void fb_audio_fail(FbAudio *a, const char *call, HRESULT hr) {
    a->dead = 1;
    fb_err_set_hresult((uint8_t *)a->error, sizeof(a->error), call, hr);
}

static uint32_t fb_audio_wave_tag(const WAVEFORMATEX *mix) {
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)mix;
        static const GUID pcm = { 0x00000001, 0x0000, 0x0010,
                                  { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
        static const GUID ieee = { 0x00000003, 0x0000, 0x0010,
                                   { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
        if (IsEqualGUID(&ext->SubFormat, &ieee)) {
            return WAVE_FORMAT_IEEE_FLOAT;
        }
        if (IsEqualGUID(&ext->SubFormat, &pcm)) {
            return WAVE_FORMAT_PCM;
        }
        return 0xFFFFu;
    }
    return mix->wFormatTag;
}

void fb_audio_close(FbAudio *a) {
    if (!a) {
        return;
    }
    if (a->client && a->started) {
        (void)a->client->lpVtbl->Stop(a->client);
    }
    FB_AUDIO_REL(a->render);
    FB_AUDIO_REL(a->volume);
    FB_AUDIO_REL(a->client);
    FB_AUDIO_REL(a->device);
    FB_AUDIO_REL(a->enumerator);
    if (a->mix) {
        CoTaskMemFree(a->mix);
        a->mix = NULL;
    }
    if (a->event) {
        CloseHandle(a->event);
        a->event = NULL;
    }
    HeapFree(GetProcessHeap(), 0, a);
}

FbAudio *fb_audio_open(uint32_t volume, FbAudioFormat *fmt, uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    FbAudio *a = (FbAudio *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(FbAudio));
    if (!a) {
        fb_err_set(err, err_len, "could not allocate the audio renderer");
        return NULL;
    }
    HRESULT hr = CoCreateInstance(&FB_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &FB_IID_IMMDeviceEnumerator, (void **)&a->enumerator);
    if (FAILED(hr) || !a->enumerator) {
        fb_err_set_hresult(err, err_len, "CoCreateInstance(MMDeviceEnumerator)", hr);
        goto fail;
    }
    hr = a->enumerator->lpVtbl->GetDefaultAudioEndpoint(a->enumerator, eRender, eConsole,
                                                         &a->device);
    if (FAILED(hr) || !a->device) {
        fb_err_set_hresult(err, err_len, "IMMDeviceEnumerator::GetDefaultAudioEndpoint", hr);
        goto fail;
    }
    hr = a->device->lpVtbl->Activate(a->device, &FB_IID_IAudioClient, CLSCTX_ALL, NULL,
                                      (void **)&a->client);
    if (FAILED(hr) || !a->client) {
        fb_err_set_hresult(err, err_len, "IMMDevice::Activate(IAudioClient)", hr);
        goto fail;
    }
    hr = a->client->lpVtbl->GetMixFormat(a->client, &a->mix);
    if (FAILED(hr) || !a->mix) {
        fb_err_set_hresult(err, err_len, "IAudioClient::GetMixFormat", hr);
        goto fail;
    }
    a->rate = a->mix->nSamplesPerSec;
    a->channels = a->mix->nChannels;
    a->tag = fb_audio_wave_tag(a->mix);
    if (a->rate == 0 || a->channels == 0 ||
        !((a->tag == WAVE_FORMAT_IEEE_FLOAT && a->mix->wBitsPerSample == 32) ||
          (a->tag == WAVE_FORMAT_PCM && a->mix->wBitsPerSample == 16))) {
        fb_err_set(err, err_len,
                   "unsupported WASAPI mix format (expected 32-bit float or 16-bit PCM)");
        goto fail;
    }
    a->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!a->event) {
        fb_err_set_win32(err, err_len, "CreateEventW", GetLastError());
        goto fail;
    }
    hr = a->client->lpVtbl->Initialize(a->client, AUDCLNT_SHAREMODE_SHARED,
                                       AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                       FB_AUDIO_BUFFER_100NS, 0, a->mix, NULL);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IAudioClient::Initialize", hr);
        goto fail;
    }
    hr = a->client->lpVtbl->SetEventHandle(a->client, a->event);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IAudioClient::SetEventHandle", hr);
        goto fail;
    }
    hr = a->client->lpVtbl->GetBufferSize(a->client, &a->buf_frames);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IAudioClient::GetBufferSize", hr);
        goto fail;
    }
    if (a->buf_frames == 0) {
        fb_err_set(err, err_len, "IAudioClient::GetBufferSize returned an empty buffer");
        goto fail;
    }
    hr = a->client->lpVtbl->GetService(a->client, &FB_IID_IAudioRenderClient,
                                       (void **)&a->render);
    if (FAILED(hr) || !a->render) {
        fb_err_set_hresult(err, err_len, "IAudioClient::GetService(IAudioRenderClient)", hr);
        goto fail;
    }
    hr = a->client->lpVtbl->GetService(a->client, &FB_IID_ISimpleAudioVolume,
                                       (void **)&a->volume);
    if (FAILED(hr) || !a->volume) {
        fb_err_set_hresult(err, err_len, "IAudioClient::GetService(ISimpleAudioVolume)", hr);
        goto fail;
    }
    float gain = (float)volume / 100.0f;
    if (gain > 1.0f) {
        gain = 1.0f;
    }
    hr = a->volume->lpVtbl->SetMasterVolume(a->volume, gain, NULL);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "ISimpleAudioVolume::SetMasterVolume", hr);
        goto fail;
    }
    (void)a->volume->lpVtbl->SetMute(a->volume, FALSE, NULL);
    if (fmt) {
        fmt->rate = (uint32_t)a->rate;
        fmt->channels = (uint32_t)a->channels;
    }
    return a;

fail:
    fb_audio_close(a);
    return NULL;
}

int fb_audio_alive(const FbAudio *a) {
    return a && !a->dead ? 1 : 0;
}

const char *fb_audio_error(const FbAudio *a) {
    return a ? a->error : "";
}

HANDLE fb_audio_event(const FbAudio *a) {
    return a ? a->event : NULL;
}

static void fb_audio_convert(FbAudio *a, uint8_t *dst, const uint8_t *src, UINT32 frames,
                             UINT32 src_ch) {
    const int16_t *in = (const int16_t *)src;
    if (a->tag == WAVE_FORMAT_IEEE_FLOAT) {
        float *out = (float *)dst;
        for (UINT32 f = 0; f < frames; f++) {
            for (UINT32 c = 0; c < a->channels; c++) {
                int16_t v = c < src_ch ? in[(size_t)f * src_ch + c] : 0;
                out[(size_t)f * a->channels + c] = (float)v / 32768.0f;
            }
        }
    } else {
        int16_t *out = (int16_t *)dst;
        for (UINT32 f = 0; f < frames; f++) {
            for (UINT32 c = 0; c < a->channels; c++) {
                out[(size_t)f * a->channels + c] = c < src_ch ? in[(size_t)f * src_ch + c] : 0;
            }
        }
    }
}

uint32_t fb_audio_feed(FbAudio *a, const uint8_t *pcm, uint32_t frames, uint32_t src_channels,
                       double first_wall) {
    if (!a || a->dead || !pcm || frames == 0 || src_channels == 0) {
        return 0;
    }
    UINT32 padding = 0;
    HRESULT hr = a->client->lpVtbl->GetCurrentPadding(a->client, &padding);
    if (FAILED(hr)) {
        fb_audio_fail(a, "IAudioClient::GetCurrentPadding", hr);
        return 0;
    }
    if (padding >= a->buf_frames) {
        return 0;
    }
    UINT32 take = a->buf_frames - padding;
    if (take > frames) {
        take = frames;
    }
    BYTE *dst = NULL;
    hr = a->render->lpVtbl->GetBuffer(a->render, take, &dst);
    if (FAILED(hr) || !dst) {
        fb_audio_fail(a, "IAudioRenderClient::GetBuffer", hr);
        return 0;
    }
    if (!a->have_zero) {
        a->zero_wall = first_wall;
        a->have_zero = 1;
    }
    fb_audio_convert(a, dst, pcm, take, src_channels);
    hr = a->render->lpVtbl->ReleaseBuffer(a->render, take, 0);
    if (FAILED(hr)) {
        fb_audio_fail(a, "IAudioRenderClient::ReleaseBuffer", hr);
        return 0;
    }
    return (uint32_t)take;
}

int fb_audio_start_pending(const FbAudio *a, double *at_wall) {
    if (!a || a->dead || a->started || !a->have_zero) {
        return 0;
    }
    if (at_wall) {
        *at_wall = a->zero_wall;
    }
    return 1;
}

int fb_audio_start_due(FbAudio *a, double now) {
    if (!a || a->dead) {
        return 0;
    }
    if (a->started) {
        return 1;
    }
    if (!a->have_zero || now < a->zero_wall) {
        return 1;
    }
    HRESULT hr = a->client->lpVtbl->Start(a->client);
    if (FAILED(hr)) {
        fb_audio_fail(a, "IAudioClient::Start", hr);
        return 0;
    }
    a->started = 1;
    return 1;
}

// Pause-stop and loop seam: drop buffered audio immediately and clear the
// alignment so the next fed frame sets a new zero wall clock.
void fb_audio_flush(FbAudio *a) {
    if (!a || a->dead) {
        return;
    }
    (void)a->client->lpVtbl->Stop(a->client);
    (void)a->client->lpVtbl->Reset(a->client);
    a->started = 0;
    a->have_zero = 0;
}
