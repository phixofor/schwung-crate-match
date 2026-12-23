/* Reads WAV, AIFF, MP3 and FLAC as stereo floats, through dr_libs. */
#ifndef AUDIO_H
#define AUDIO_H
#define DR_WAV_IMPLEMENTATION
#define DR_MP3_IMPLEMENTATION
#define DR_FLAC_IMPLEMENTATION
#include "dr_wav.h"
#include "dr_mp3.h"
#include "dr_flac.h"
#include <strings.h>
#include <vector>

struct Reader {
    enum { NONE, WAV, MP3, FLAC } kind = NONE;
    drwav wav; drmp3 mp3; drflac *flac = nullptr;
    int rate = 0, channels = 0;
    long long frames = 0;                            /* 0: unknown */
    std::vector<float> raw;

    static bool knows(const char *path)
    {
        const char *dot = strrchr(path, '.');
        if (!dot) return false;
        for (const char *e : { ".wav", ".aif", ".aiff", ".mp3", ".flac" }) if (!strcasecmp(dot, e)) return true;
        return false;
    }
    bool open(const char *path)
    {
        const char *dot = strrchr(path, '.');
        if (!dot) return false;
        if (!strcasecmp(dot, ".mp3")) {
            if (!drmp3_init_file(&mp3, path, nullptr)) return false;
            kind = MP3; rate = (int)mp3.sampleRate; channels = (int)mp3.channels; frames = (long long)drmp3_get_pcm_frame_count(&mp3);
        } else if (!strcasecmp(dot, ".flac")) {
            if (!(flac = drflac_open_file(path, nullptr))) return false;
            kind = FLAC; rate = (int)flac->sampleRate; channels = flac->channels; frames = (long long)flac->totalPCMFrameCount;
        } else {
            if (!drwav_init_file(&wav, path, nullptr)) return false;
            kind = WAV; rate = (int)wav.sampleRate; channels = wav.channels; frames = (long long)wav.totalPCMFrameCount;
        }
        if (rate >= 8000 && rate <= 192000 && channels >= 1 && channels <= 32 && frames > 0) return true;
        close();
        return false;
    }
    /* how many frames there were; the rest of out is silence */
    int read(float *out, int n)
    {
        if ((int)raw.size() < n * channels) raw.resize((size_t)n * channels);
        long long got = kind == WAV ? (long long)drwav_read_pcm_frames_f32(&wav, n, raw.data())
                      : kind == MP3 ? (long long)drmp3_read_pcm_frames_f32(&mp3, n, raw.data())
                      : kind == FLAC ? (long long)drflac_read_pcm_frames_f32(flac, n, raw.data()) : 0;
        const int right = channels > 1;
        for (int i = 0; i < n; i++) {
            const float l = i < got ? raw[(size_t)i * channels] : 0, r = i < got ? raw[(size_t)i * channels + right] : 0;
            out[2 * i] = l > -8 && l < 8 ? l : 0;    /* float files can hold anything, NaN too */
            out[2 * i + 1] = r > -8 && r < 8 ? r : 0;
        }
        return (int)got;
    }
    bool seek(long long frame)
    {
        return kind == WAV ? drwav_seek_to_pcm_frame(&wav, frame) : kind == MP3 ? drmp3_seek_to_pcm_frame(&mp3, frame)
             : kind == FLAC && drflac_seek_to_pcm_frame(flac, frame);
    }
    void close()
    {
        if (kind == WAV) drwav_uninit(&wav);
        if (kind == MP3) drmp3_uninit(&mp3);
        if (kind == FLAC) drflac_close(flac);
        kind = NONE; flac = nullptr;
    }
    ~Reader() { close(); }
};
#endif
