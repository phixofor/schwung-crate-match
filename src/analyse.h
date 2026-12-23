/*
 * What is needed to put a sample to music: tempo, length in beats, where the first beat is,
 * how much there is of each of the twelve notes, and how loud it is.
 *
 * The tempo is a guess, so there are several, best first. Two things speak for a tempo:
 * that hits come back after a beat, and that the file is then a whole number of bars.
 */
#ifndef ANALYSE_H
#define ANALYSE_H
#include "audio.h"
#include "signalsmith-linear/fft.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <ctype.h>
#include <string>

struct Guess { float bpm, first; int beats; float score; };    /* first: seconds to the first beat */
struct Info {
    float seconds = 0, rms = 0, peak = 0, tonal = 0, note[12] = {};
    bool dies = false;
    std::vector<Guess> guess;
};

struct Spectrum {
    int n; signalsmith::linear::RealFFT<float> fft; std::vector<float> win, in; std::vector<std::complex<float>> out;
    explicit Spectrum(int size) : n(size), fft(size), win(size), in(size), out(size / 2) { for (int i = 0; i < n; i++) win[i] = .5f - .5f * cosf(2 * (float)M_PI * (i + .5f) / n); }
    void run(const float *x) { for (int i = 0; i < n; i++) in[i] = x[i] * win[i]; fft.fft(in.data(), out.data()); }
};

/* How much of each note, C first. Only peaks count, each at most a little more than the quiet ones,
 * so a loud bass doesn't decide alone. Returns how much of it all lies on notes rather than between. */
static float chroma(const float *x, int len, float rate, float note[12])
{
    int size = 1024;
    while (size < rate * .37f) size *= 2;
    for (int i = 0; i < 12; i++) note[i] = 0;
    if (len < size) return 0;
    Spectrum s(size);
    std::vector<float> mag(size / 2);
    float fine[120] = {}, all = 0, noise = 0;        /* ten steps to a semitone: the tuning may be off */
    for (int at = 0; at + size <= len; at += size / 4) {
        s.run(x + at);
        float top = 0, sum = 0;
        int k0 = 1, k1 = std::min(size / 2 - 2, (int)(2100 * size / rate));
        for (int k = 0; k <= k1 + 1; k++) { mag[k] = std::abs(s.out[k]); top = std::max(top, mag[k]); sum += mag[k]; }
        if (top < 1e-3f * size) continue;
        const float mean = sum / (k1 + 2);
        float hit = 0;
        for (int k = std::max(k0, (int)(60 * size / rate)); k <= k1; k++) {
            if (mag[k] <= mag[k - 1] || mag[k] < mag[k + 1] || mag[k] < 2 * mean) continue;
            const float a = logf(mag[k - 1] + 1e-9f), b = logf(mag[k]), c = logf(mag[k + 1] + 1e-9f);
            const float f = (k + .5f * (a - c) / (a - 2 * b + c)) * rate / size, w = sqrtf(mag[k] / top);
            float p = 12 * log2f(f / 440) + 69;
            int q = (int)lroundf(p * 10) % 120;
            if (q < 0) q += 120;
            fine[q] += w; hit += mag[k];
        }
        all += sum; noise += sum - std::min(sum, 3 * hit);
    }
    int tune = 0; float best = -1;
    for (int t = -5; t < 5; t++) { float v = 0; for (int i = 0; i < 12; i++) for (int d = -1; d <= 1; d++) v += fine[(i * 10 + t + d + 120) % 120]; if (v > best) { best = v; tune = t; } }
    float total = 0;
    for (int i = 0; i < 12; i++) { for (int d = -5; d < 5; d++) note[i] += fine[(i * 10 + tune + d + 120) % 120] * (d >= -2 && d <= 2 ? 1 : .3f); total += note[i]; }
    if (total > 0) for (int i = 0; i < 12; i++) note[i] /= total;
    return all > 0 ? 1 - noise / all : 0;
}

/* "Vox 124 Am", "drums_90bpm": 0 if there is none */
static float tempo_in_name(const char *path, bool *sure)
{
    const char *p = strrchr(path, '/');
    float plain = 0;
    *sure = false;
    for (p = p ? p + 1 : path; *p;) {
        if (!isdigit((unsigned char)*p)) { p++; continue; }
        const char *from = p;
        const float v = strtof(p, (char **)&p);
        const char *q = p;
        while (*q == ' ' || *q == '_' || *q == '-') q++;
        if (v < 50 || v > 220) continue;
        const bool before = from - 3 >= path && !strncasecmp(from - 3, "bpm", 3);
        if (!strncasecmp(q, "bpm", 3) || before) { *sure = true; return v; }
        if (v >= 60 && v <= 190 && !isalpha((unsigned char)*p) && (from == path || !isalpha((unsigned char)from[-1]))) plain = v;
    }
    return plain;
}

struct Pulse {                                       /* how strongly something begins, 100 times a second or so */
    std::vector<float> v, acf; float rate = 0;
    void make(const float *x, int len, float sr)
    {
        const int size = 512, hop = std::max(1, (int)(sr / 100)), bands = 20;
        rate = sr / hop;
        Spectrum s(size);
        std::vector<float> was(bands * 2), now(bands);
        const int count = len / hop;
        v.assign(count, 0);
        std::vector<float> pad(len + size, 0.f);     /* centred, so that a hit is where it is heard */
        std::copy(x, x + len, pad.begin() + size / 2);
        for (int t = 0; t < count; t++) {
            s.run(pad.data() + t * hop);
            float up = 0;
            for (int b = 0; b < bands; b++) {
                const int a = 1 + (int)((size / 2 - 1) * powf((float)b / bands, 2)), z = std::max(a + 1, 1 + (int)((size / 2 - 1) * powf((b + 1.f) / bands, 2)));
                float e = 0;
                for (int k = a; k < z && k < size / 2; k++) e += std::norm(s.out[k]);
                now[b] = logf(1 + 30 * sqrtf(e / (z - a)) / 16);
                if (t >= 2) up += std::max(0.f, now[b] - was[(t & 1) * bands + b]);
                was[(t & 1) * bands + b] = now[b];
            }
            v[t] = up;
        }
        /* only what rises above its surroundings */
        const int w = (int)(rate * .4f);
        std::vector<float> sum(count + 1, 0.f);
        for (int t = 0; t < count; t++) sum[t + 1] = sum[t] + v[t];
        std::vector<float> y(count);
        for (int t = 0; t < count; t++) { const int a = std::max(0, t - w), z = std::min(count, t + w + 1); y[t] = std::max(0.f, v[t] - 1.1f * (sum[z] - sum[a]) / (z - a)); }
        v.swap(y);
        int n = 1;
        while (n < 2 * count + 2) n *= 2;
        signalsmith::linear::RealFFT<float> f(n);
        std::vector<float> in(n, 0.f); std::vector<std::complex<float>> c(n / 2);
        for (int t = 0; t < count; t++) in[t] = .25f * (t ? v[t - 1] : 0) + .5f * v[t] + .25f * (t + 1 < count ? v[t + 1] : 0);
        f.fft(in.data(), c.data());
        c[0] = { c[0].real() * c[0].real(), c[0].imag() * c[0].imag() };       /* the two ends share a bin */
        for (int i = 1; i < n / 2; i++) c[i] = std::norm(c[i]);
        f.ifft(c.data(), in.data());
        acf.assign(count, 0.f);
        if (in[0] > 0) for (int t = 0; t < count; t++) acf[t] = in[t] / in[0] * count / std::max(count / 4.f, (float)(count - t));
    }
    float at(float lag) const { const int i = (int)lag; return i >= 0 && i + 1 < (int)acf.size() ? acf[i] + (lag - i) * (acf[i + 1] - acf[i]) : 0; }
    float back(float lag) const { return std::max(at(lag), std::max(at(lag - 1), at(lag + 1))); }
    /* do things come back after one, two and four beats, and less so in between? */
    float beat(float bpm) const
    {
        const float b = rate * 60 / bpm, n = (float)acf.size();
        float s = 0, w = 0;
        for (float k : { 1.f, 2.f, 3.f, 4.f, 8.f }) if (k * b < n * .75f) { const float g = k == 3 ? .5f : 1; s += g * back(k * b); w += g; }
        for (float k : { 1.5f, 2.5f }) if (k * b < n * .75f) { s -= .3f * back(k * b); w += .3f; }
        return w > 0 ? s / w : 0;
    }
    /* where the beat falls, in seconds */
    float phase(float bpm) const
    {
        const float b = rate * 60 / bpm;
        float best = -1, where = 0;
        for (float p = 0; p < b; p += .5f) { float s = 0; for (float t = p; t < (float)v.size(); t += b) s += v[(int)t]; if (s > best) { best = s; where = p; } }
        return where / rate - .005f;                 /* a hit shows this much after it begins: measured on clicks */
    }
};

static bool analyse(const char *path, Info &o, const std::atomic<bool> *stop = nullptr)
{
    Reader r;
    if (!r.open(path)) return false;
    o.seconds = (float)((double)r.frames / r.rate);
    const int by = std::max(1, (int)lroundf(r.rate / 11025.f)), most = 90 * r.rate;
    const float sr = (float)r.rate / by;
    std::vector<float> x, buf(2 * 4096);
    double e = 0; float acc = 0; int k = 0; long long loud = 0; int skip = 0;
    for (int n = 0; n < most;) {
        const int got = r.read(buf.data(), 4096);
        if (got <= 0) break;
        if (stop && *stop) return false;
        for (int i = 0; i < got; i++) {
            const float a = buf[2 * i], b = buf[2 * i + 1];
            o.peak = std::max(o.peak, std::max(fabsf(a), fabsf(b)));
            if (a * a + b * b > 1e-5f) { e += (a * a + b * b) / 2; loud++; }
            acc += a + b;
            if (++k == by) { x.push_back(acc / (2 * by)); acc = 0; k = 0; }
        }
        n += got;
        if (x.empty() || (o.peak < .003f && (skip += got) < 60 * r.rate)) { x.clear(); n -= got; }       /* nothing yet: a long silence first */
    }
    if (o.peak < .003f || x.empty()) return false;
    /* one hit that dies away is no loop */
    if (o.seconds < 12) {
        const size_t q = x.size() / 4;
        double head = 0, tail = 0;
        for (size_t i = 0; i < 2 * q; i++) { head += x[i] * x[i] / 2; if (i < q) tail += x[3 * q + i] * x[3 * q + i]; }
        o.dies = tail < .02 * head;
    }
    o.rms = (float)sqrt(e / std::max(1ll, loud));
    const float late = skip / (float)r.rate;
    o.tonal = chroma(x.data(), (int)x.size(), sr, o.note);

    Pulse p;
    p.make(x.data(), (int)x.size(), sr);
    const float D = o.seconds;
    float strong = 0;
    for (float a : p.v) strong = std::max(strong, a);
    int hits = 0;
    for (size_t t = 1; t + 1 < p.v.size(); t++) hits += p.v[t] > .3f * strong && p.v[t] >= p.v[t - 1] && p.v[t] > p.v[t + 1];
    o.dies = o.dies && hits <= 3;
    bool sure = false;
    const float named = tempo_in_name(path, &sure);
    std::vector<Guess> all;
    auto liking = [](float bpm) { const float d = log2f(bpm / 118); return -.9f * d * d; };
    /* people make loops at 120, not at 118.3 */
    auto whole = [&](float bpm) { const float off = fabsf(bpm - roundf(bpm)), err = std::max(.03f, bpm * .0012f / D); return off > std::min(.12f, err) ? 0 : (int)roundf(bpm) % 5 ? .1f : .18f; };
    auto name = [&](float bpm) { return named > 0 && fabsf(bpm / named - 1) < .015f ? sure ? 9.f : .8f : 0; };
    /* a loop: a whole number of beats */
    if (D < 70) for (int n : { 1, 2, 3, 4, 6, 8, 12, 16, 20, 24, 28, 32, 40, 48, 56, 64, 80, 96, 128 }) {
        const float bpm = 60 * n / D;
        if (bpm < 58 || bpm > 196) continue;
        const bool pow2 = !(n & (n - 1));
        all.push_back({ bpm, 0, n, p.beat(bpm) + liking(bpm) + name(bpm) + whole(bpm) + (pow2 ? .2f : n % 4 ? -.3f : .08f) });
    }
    /* anything else */
    std::vector<Guess> free_;
    for (float bpm = 60; bpm < 190; bpm *= 1.005f) {
        const float s = p.beat(bpm);
        if (s > p.beat(bpm * 1.005f) && s >= p.beat(bpm / 1.005f)) free_.push_back({ bpm, 0, 0, s + liking(bpm) + name(bpm) });
    }
    if (named > 0) free_.push_back({ named, 0, 0, p.beat(named) + liking(named) + name(named) });
    std::sort(free_.begin(), free_.end(), [](const Guess &a, const Guess &b) { return a.score > b.score; });
    if (free_.size() > 6) free_.resize(6);
    if (free_.empty()) free_.push_back({ 120, 0, 0, -9 });
    for (Guess g : free_) {
        /* closer: the longest stretch it still holds for */
        if (!(named > 0 && fabsf(g.bpm - named) < .01f)) for (float beats : { 8.f, 16.f, 32.f, 64.f }) {
            const float lag = p.rate * 60 / g.bpm * beats;
            if (lag > p.acf.size() * .75f) break;
            float best = -1, at = lag;
            const float reach = std::max(1.5f, lag * .4f / beats / 2);
            for (float l = lag - reach; l <= lag + reach; l += .25f) if (p.at(l) > best) { best = p.at(l); at = l; }
            if (best > .1f) g.bpm = p.rate * 60 * beats / at;
        }
        if (fabsf(g.bpm - roundf(g.bpm)) < .12f) g.bpm = roundf(g.bpm);
        bool same = false;
        for (const Guess &h : all) same |= h.beats && fabsf(h.bpm / g.bpm - 1) < .012f;
        if (same) continue;
        const float b = 60 / g.bpm;
        g.first = late + p.phase(g.bpm);
        /* count from the beat where it first sounds */
        size_t t = 0;
        while (t < p.v.size() && p.v[t] < .15f * strong) t++;
        while (late + t / p.rate > g.first + b * .7f) g.first += b;
        g.beats = std::max(4, 4 * (int)ceilf((D - g.first) / b / 4 - .1f));
        all.push_back(g);
    }
    std::sort(all.begin(), all.end(), [](const Guess &a, const Guess &b) { return a.score > b.score; });
    if (all.size() > 6) all.resize(6);
    o.guess = all;
    return true;
}
#endif
