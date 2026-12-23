/*
 * Crate Match -- the sound. Three things go on at once:
 *
 *   the reader     goes through the samples on Move and writes what it finds to index.txt
 *   the renderer   makes the chosen sample fit: right tempo, right pitch, whole bars
 *   render()       plays that, locked to Move's clock
 *
 * The first two are threads of their own. render(), set_param() and get_param() run on
 * Schwung's audio callback: no allocation, no files, no waiting. What passes between them
 * is a job (a string, to the renderer) and a Clip (from the renderer, given back when it
 * has been played). ui.js decides which sample, how fast and how high.
 */
#include "analyse.h"
#include "signalsmith-stretch.h"
extern "C" {
#include "host/plugin_api_v1.h"
}
#include <dirent.h>
#include <map>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef __wasm__                                     /* the tests have no threads: they call the steps themselves */
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#endif

#define RATE 44100
#define MOST (7 * 60 * RATE)                         /* no longer than seven minutes */
#define FADE 256
#define TEXT 1200
#define HEAR (8 * RATE / 4)                          /* this much of the mix tells its key */

static const host_api_v1_t *host;

struct Clip {
    int id, frames, begin; double beats, origin;     /* origin: the beat it starts on; -1, the bar we are in; -2, where the one before it did */
    std::atomic<int> ready { 0 };                    /* so many frames are made, from begin and round */
    std::atomic<char> wave[129];                     /* how loud, along its length: '0' to '9' */
    int16_t *pcm;
};

static struct {
    std::atomic<bool> quit;
    char dir[512];
    /* jobs: written on the callback, read by the renderer */
    char job[4][TEXT]; std::atomic<int> jobs;
    char save[2][TEXT]; std::atomic<int> saves; std::atomic<int> saved;      /* saved: the job number, minus if it failed */
    char roots[TEXT]; std::atomic<int> scans;
    std::atomic<Clip *> next, back;                  /* to and from the callback */
    std::atomic<int> made, bad;                      /* the last job begun, and one that could not be read */
    std::atomic<int> done, total, lines, scanning;
    std::atomic<double> now, base;                   /* the beat we are at, and the one the clip that plays starts on */
    /* the callback's own */
    Clip *cur, *old; long pos, oldpos; int fade, on, paused, seen;
    double beat, last, bpm, off; int ticks, bar, locked;
    /* what Move plays, to tell the key */
    float heard[HEAR]; std::atomic<int> got; int sub; float acc; std::atomic<int> ears; float ear[12];
} S;

static bool is(const char *a, const char *b) { return !strcmp(a, b); }
static bool saving() { return S.saves != abs(S.saved); }

/* ---------- the renderer ---------- */

/* A sample as a stream at our rate and speed, from anywhere in it, round and round if it is a loop. */
struct Source {
    Reader r;
    long long from = 0, len = 0, at = 0, k = 0;      /* at: the file's next frame, k: ours, counted from the start of the piece */
    bool wrap = false;
    double step = 1, frac = 0;
    float h[4][2] = {}, block[1024]; int have = 0, used = 0;

    void fetch(float *f)
    {
        if (used == have) {
            long long i = wrap ? ((k % len) + len) % len : k, file = from + i;
            int n = 512;
            if (wrap) n = (int)std::min<long long>(n, len - i);
            used = 0;
            if (file < 0 || file >= r.frames) {      /* before or after the file */
                if (file < 0) n = (int)std::min<long long>(n, -file);
                memset(block, 0, sizeof block);
            } else {
                n = (int)std::min<long long>(n, r.frames - file);
                if (file != at) r.seek(file);
                r.read(block, n);
                at = file + n;
            }
            have = n; k += n;
        }
        f[0] = block[2 * used]; f[1] = block[2 * used + 1]; used++;
    }
    void start(double pos)
    {
        const double whole = floor(pos);
        k = (long long)whole - 1; frac = pos - whole; have = used = 0; at = -1;
        for (auto &f : h) fetch(f);
    }
    /* shortcut: no filter when it goes faster than the file, so 96 kHz files fold what is above 22 kHz; add one if that is heard */
    void pull(float *l, float *r_, int n)
    {
        for (int i = 0; i < n; i++) {
            const float t = (float)frac;
            float *out[2] = { l + i, r_ + i };
            for (int c = 0; c < 2; c++) {
                const float a = h[0][c], b = h[1][c], d = h[2][c], e = h[3][c];
                *out[c] = t == 0 ? b : b + .5f * t * (d - a + t * (2 * a - 5 * b + 4 * d - e + t * (3 * (b - d) + e - a)));
            }
            for (frac += step; frac >= 1; frac -= 1) { memmove(h, h[1], sizeof h[0] * 3); fetch(h[3]); }
        }
    }
};

static signalsmith::stretch::SignalsmithStretch<float> *st;

static void give_up(Clip *c) { if (c) { free(c->pcm); delete c; } }
/* The seam of a loop is written while its beginning may be playing. Old or new, both will do, but never half of each. */
static void put(int16_t *p, int16_t v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
static int get(const int16_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static int16_t loud(float v) { v *= 32767; return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lroundf(v)); }

/* "id origin from len shift beats bpm speed semis way wrap gain path": from, len and shift in seconds of the file,
 * where shift is how far into the piece to begin; way 0 to stretch and 1 to let pitch follow speed. Leaves off when a newer job has come. */
static Clip *make(const char *job, int number)
{
    int id, way, wrap, n = 0; double origin, from, len, shift, beats, bpm, speed, semis, gain;
    if (sscanf(job, "%d %lf %lf %lf %lf %lf %lf %lf %lf %d %d %lf %n", &id, &origin, &from, &len, &shift, &beats, &bpm, &speed, &semis, &way, &wrap, &gain, &n) != 12 || !n) return nullptr;
    const double size = beats * 60 / bpm * RATE;
    Source s;
    if (!(size >= 64 && size <= MOST && speed > .1 && speed < 10 && len > 0) || !s.r.open(job + n)) { S.bad = id; return nullptr; }
    Clip *c = new Clip;
    c->id = id; c->frames = (int)lround(size); c->beats = beats; c->origin = origin;
    /* begin where Move is, so that it is soon heard, however long it is */
    const double turn = origin == -1 ? 0 : (S.now - (origin < 0 ? S.base.load() : origin)) / beats;
    c->begin = std::min(c->frames - 1, (int)((turn - floor(turn)) * c->frames));
    for (int i = 0; i < 128; i++) c->wave[i] = '0';
    c->wave[128] = 0;
    if (!(c->pcm = (int16_t *)calloc((size_t)c->frames, 4))) { delete c; S.bad = id; return nullptr; }

    s.from = llround(from * s.r.rate); s.len = std::max(1ll, llround(len * s.r.rate)); s.wrap = wrap;
    const bool plain = way == 1 || (fabs(speed - 1) < 1e-4 && semis == 0);
    /* the length is what counts: exactly this many frames of ours for the piece */
    s.step = (double)s.r.rate / RATE * (plain ? speed : 1);
    if (wrap) { const double turns = std::max(1., round(size * speed / RATE / len)); s.step = plain ? turns * s.len / c->frames : s.step; speed = turns * len * RATE / size; }
    if (plain && fabs(s.step - 1) * c->frames < .5) s.step = 1;           /* then it is copied as it is */

    enum { N = 1024 };
    int late = 0, warm = 0;
    if (!plain) {
        if (!st) st = new signalsmith::stretch::SignalsmithStretch<float>(1);
        st->presetDefault(2, RATE);
        st->reset();
        st->setTransposeSemitones((float)semis, 8000.f / RATE);
        /* what comes out now went in this long ago; begin that much earlier, and a little more to warm up */
        late = (int)lround(st->inputLatency() / speed) + st->outputLatency(); warm = st->blockSamples();
    }
    int hush = 0;                                    /* so much of what comes out is from before that */
    double owed = 0;
    auto aim = [&](int f) {                          /* what comes next is frame f of ours */
        const double step = plain ? s.step : speed * s.r.rate / RATE;
        if (!plain) { st->reset(); hush = late + warm; owed = 0; }
        s.start(shift * s.r.rate + (f - warm) * step);
    };
    aim(c->begin);

    const int seam = !plain && (wrap || c->begin) ? std::min(RATE / 50, c->frames / 4) : 0, end = c->frames + seam;
    std::vector<float> in[2], out[2];
    for (int e = 0; e < 2; e++) { out[e].resize(N); in[e].resize((size_t)(N * speed) + 8); }
    float peak[128] = {};
    int published = 0;
    for (int at = 0; at < end;) {
        if (S.quit || S.jobs != number) break;
        const int was = at;
        int f = (c->begin + at) % c->frames;
        const int m = std::min((int)N, hush + (wrap ? end - at : std::min(end - at, c->frames - f)));
        if (plain) s.pull(out[0].data(), out[1].data(), m);
        else {
            owed += m * speed;
            const int k = (int)owed;
            owed -= k;
            s.pull(in[0].data(), in[1].data(), k);
            float *ip[2] = { in[0].data(), in[1].data() }, *op[2] = { out[0].data(), out[1].data() };
            st->process(ip, k, op, m);
        }
        for (int i = hush; i < m; i++, at++, f = f + 1 < c->frames ? f + 1 : 0) {
            float l = out[0][i] * (float)gain, r = out[1][i] * (float)gain;
            if (at < c->frames) {
                if (!wrap) { const float e = std::min(1.f, std::min(f, c->frames - 1 - f) / 220.f); l *= e; r *= e; }
                put(c->pcm + 2 * f, loud(l)); put(c->pcm + 2 * f + 1, loud(r));
                const int b = (int)((long long)f * 128 / c->frames); const float v = std::max(fabsf(l), fabsf(r));
                if (v > peak[b]) { peak[b] = v; c->wave[b] = (char)('0' + std::min(9, (int)(v * 9.99f))); }
            } else {                                 /* once round and on a little, into what was made first: no click there */
                const float w = (float)(at - c->frames) / seam, a = cosf(w * (float)M_PI_2), b = sinf(w * (float)M_PI_2);
                put(c->pcm + 2 * f, loud(l * a + c->pcm[2 * f] / 32768.f * b)); put(c->pcm + 2 * f + 1, loud(r * a + c->pcm[2 * f + 1] / 32768.f * b));
            }
        }
        hush = std::max(0, hush - m);
        c->ready = std::min(at, c->frames);
        if (!wrap && !f && at > was && at < end) aim(0);          /* past the end of a song, and on from its beginning */
        if (!published && (at >= RATE / 4 || at >= end)) { published = 1; give_up(S.next.exchange(c)); }
    }
    if (!published) { give_up(c); return nullptr; }
    return c;
}

static bool write_wav(const Clip *c, const char *path)
{
    const std::string part = std::string(path) + ".part";
    drwav_data_format f = { drwav_container_riff, DR_WAVE_FORMAT_PCM, 2, RATE, 16 };
    drwav w;
    if (!drwav_init_file_write(&w, part.c_str(), &f, nullptr)) return false;
    const bool ok = (long long)drwav_write_pcm_frames(&w, c->frames, c->pcm) == c->frames;
    const bool shut = drwav_uninit(&w) == DRWAV_SUCCESS;
    struct stat st;
    if (ok && shut && !stat(part.c_str(), &st) && st.st_size >= 4ll * c->frames && !rename(part.c_str(), path)) return true;
    remove(part.c_str());
    return false;
}

/* One look at what there is to do. The clip made last is kept in mind, to be saved: the callback only
 * hands it back once it has another, and only this thread frees. */
static Clip *latest;
static void render_step()
{
    if (Clip *c = S.back.exchange(nullptr)) { if (c == latest) latest = nullptr; give_up(c); }
    const int j = S.jobs;
    if (j != S.made) {
        char job[TEXT];
        memcpy(job, S.job[j & 3], TEXT);
        std::atomic_thread_fence(std::memory_order_acquire);         /* it is whole if no newer one has come since */
        if (S.jobs != j) return;
        S.made = j;
        latest = make(job, j);
    }
    if (saving()) {                                  /* "id path" */
        char path[TEXT];
        const int v = S.saves;
        memcpy(path, S.save[v & 1], TEXT);
        const char *to = strchr(path, ' ');
        S.saved = to && latest && latest->id == atoi(path) && latest->ready == latest->frames && write_wav(latest, to + 1) ? v : -v;
    }
}

/* ---------- the reader ---------- */
struct File { std::string path; long long size, time; };

static void walk(const std::string &dir, std::vector<File> &to, int deep)
{
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> dirs;
    while (dirent *e = readdir(d)) {
        if (e->d_name[0] == '.' || S.quit) continue;
        const std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (lstat(p.c_str(), &st)) continue;
        if (S_ISDIR(st.st_mode)) { if (p != to[0].path) dirs.push_back(p); }
        else if (S_ISREG(st.st_mode) && Reader::knows(e->d_name) && !strpbrk(e->d_name, "\t\n")) to.push_back({ p, (long long)st.st_size, (long long)st.st_mtime });
    }
    closedir(d);
    if (deep < 12) for (const auto &p : dirs) walk(p, to, deep + 1);
}

/* Which notes there are in what Move plays. */
static void listen()
{
    if (S.got < HEAR) return;
    float top = 0, note[12];
    for (float v : S.heard) top = std::max(top, fabsf(v));
    if (top > .002f) {
        for (float &v : S.heard) v /= top;
        if (chroma(S.heard, HEAR, RATE / 4.f, note) > .3f) { memcpy(S.ear, note, sizeof note); S.ears++; }
    }
    S.got = 0;                                       /* the callback may write again */
}

/* path, size, time, seconds, loudness, peak, how much of it is notes, the twelve notes, the guesses. Seconds are 0 for what is no use. */
static std::string describe(const File &f)
{
    char head[160];
    Info o;
    bool ok = false;
    { Reader r; ok = r.open(f.path.c_str()) && r.frames >= 1.2 * r.rate && r.frames <= 20ll * 60 * r.rate; }
    ok = ok && analyse(f.path.c_str(), o, &S.quit) && !o.dies;
    std::string s = f.path;
    snprintf(head, sizeof head, "\t%lld\t%lld\t%.4f\t%.4f\t%.3f\t%.2f\t", f.size, f.time, ok ? o.seconds : 0., o.rms, o.peak, o.tonal);
    s += head;
    for (int i = 0; i < 12; i++) { snprintf(head, sizeof head, i ? " %d" : "%d", (int)lroundf(o.note[i] * 1000)); s += head; }
    s += '\t';
    if (ok) for (size_t i = 0; i < o.guess.size(); i++) { snprintf(head, sizeof head, "%s%.4f:%d:%.3f", i ? " " : "", o.guess[i].bpm, o.guess[i].beats, o.guess[i].first); s += head; }
    return s + '\n';
}

/* The first line of what ui.js sends is where we save, which is not read; the others are read. */
static void scan()
{
    char roots[TEXT];
    memcpy(roots, S.roots, TEXT);
    std::vector<File> found;
    for (char *p = roots, *q; *p; p = q) {
        for (q = p; *q && *q != '\n'; q++);
        if (*q) *q++ = 0;
        if (found.empty()) found.push_back({ p, 0, 0 });
        else walk(p, found, 0);
    }
    if (found.empty() || S.quit) return;
    found.erase(found.begin());
    std::sort(found.begin(), found.end(), [](const File &a, const File &b) { return a.time != b.time ? a.time > b.time : a.path < b.path; });    /* the newest first */

    /* Schwung gives ui.js no file above 4 MB. A line is a path and at most 250 more; the oldest are left out. */
    size_t room = 4 << 20, fit = 0;
    while (fit < found.size() && found[fit].path.size() + 250 < room) room -= found[fit++].path.size() + 250;
    found.resize(fit);

    const std::string name = std::string(S.dir) + "/index.txt", part = name + ".part";
    std::map<std::string, std::string> known;        /* "path\tsize\ttime\t" -> its line */
    if (FILE *f = fopen(name.c_str(), "r")) {
        std::string line;
        for (int c; (c = getc(f)) != EOF;) {
            if (c != '\n') { line += (char)c; continue; }
            size_t at = 0;
            for (int t = 0; t < 3 && at != std::string::npos; t++) at = line.find('\t', at + (t > 0));
            if (at != std::string::npos) known[line.substr(0, at + 1)] = line + '\n';
            line.clear();
        }
        fclose(f);
    }
    /* begin with what is known and still there, then add the rest one by one */
    std::vector<const File *> rest;
    FILE *f = fopen(part.c_str(), "w");
    if (!f) return;
    int lines = 0;
    for (const File &x : found) {
        const auto k = known.find(x.path + '\t' + std::to_string(x.size) + '\t' + std::to_string(x.time) + '\t');
        if (k == known.end()) rest.push_back(&x);
        else { fputs(k->second.c_str(), f); lines++; }
    }
    const bool ok = !ferror(f);
    if (fclose(f) || !ok || rename(part.c_str(), name.c_str())) { remove(part.c_str()); return; }
    S.total = (int)found.size(); S.done = lines; S.lines = lines;
    if (!(f = fopen(name.c_str(), "a"))) return;
    for (const File *x : rest) {
        listen();
        const std::string s = describe(*x);
        if (S.quit) break;
        if (fputs(s.c_str(), f) < 0 || fflush(f)) break;
        S.done++; S.lines++;
    }
    fclose(f);
}

static int scanned;
static void read_step()
{
    listen();
    if (S.scans != scanned) { scanned = S.scans; S.scanning = 1; scan(); S.scanning = 0; }
}

/* ---------- on the audio callback ---------- */

/* Move's clock comes 24 times a beat and is never ahead. Ours runs smoothly and is moved only when it
 * has been off by more than 2 ms for a whole beat. */
static void follow(int frames)
{
    const double now = host && host->get_beat_position ? host->get_beat_position() : -1, step = frames * S.bpm / 60 / RATE;
    if (now < 0) {
        if (S.last >= 0) { S.paused = 1; S.beat = 0; S.locked = 0; if (S.cur) S.cur->origin = 0; }          /* Move was stopped, and so are we */
        else if (!S.paused) S.beat += step;
        S.last = -1;
        return;
    }
    if (S.last < 0) { S.paused = 0; S.locked = 0; if (S.cur) S.cur->origin = 0; }      /* every loop starts at 0 when Move does */
    S.beat += step;
    if (now != S.last) {
        const double err = now + step / 2 - S.beat;
        if (!S.locked || fabs(err) > .15) { S.beat += err; S.locked = 1; S.off = 0; S.ticks = 0; }
        else {
            S.off += err;
            if (++S.ticks == 24) { if (fabs(S.off / 24) > .002 * S.bpm / 60) S.beat += S.off / 24; S.off = 0; S.ticks = 0; }
        }
    }
    S.last = now;
}

/* Where in the clip we should be. What we render now is heard in the next block, and S.beat is where that begins. */
static long place(const Clip *c)
{
    double p = fmod((S.beat - c->origin) / c->beats, 1);
    if (p < 0) p += 1;
    const long f = (long)(p * c->frames);
    return f < c->frames ? f : 0;
}

static void add(const Clip *c, long &pos, int16_t *out, int frames, int from, int to)      /* from and to: 0 to FADE */
{
    const int ready = c->ready;
    for (int i = 0; i < frames; i++) {
        const long made = pos - c->begin + (pos < c->begin ? c->frames : 0);
        const int g = from < to ? std::min(from + i, to) : std::max(from - i, to);
        if (made < ready) for (int e = 0; e < 2; e++) { const int v = out[2 * i + e] + get(c->pcm + 2 * pos + e) * g / FADE; out[2 * i + e] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
        if (++pos >= c->frames) pos = 0;
    }
}

static Clip *fading, *coming;                        /* what old is, when it has to be handed back; and what is not ready yet */
static void render(void *, int16_t *out, int frames)
{
    memset(out, 0, (size_t)frames * 4);
    follow(frames);
    const bool idle = !S.old;
    const bool want = S.on && !S.paused;
    if (idle && fading && !S.back.load()) { S.back = fading; fading = nullptr; }

    /* a new clip, once there is sound where we are in it */
    if (S.next.load() && !S.back.load()) { S.back = coming; coming = S.next.exchange(nullptr); }     /* taken before it is looked at: the renderer may throw away what is in next */
    if (idle && !fading) if (Clip *n = coming) {
        if (n->origin < 0) n->origin = n->origin < -1 && S.cur ? S.cur->origin : S.last >= 0 ? S.bar * floor(S.beat / S.bar) : S.beat;
        const long p = place(n);
        if (n->ready >= std::min((long)n->frames, (p - n->begin + n->frames) % n->frames + RATE / 8)) {
            coming = nullptr;
            S.old = fading = S.cur; S.oldpos = S.pos; S.fade = S.seen;
            S.cur = n; S.pos = p; S.seen = 0;
        }
    }
    /* the same clip, but somewhere else: Move jumped, or we drifted */
    if (S.cur && !S.old && want && S.seen) {
        long d = labs(place(S.cur) - S.pos);
        d = std::min(d, S.cur->frames - d);
        /* one made for another tempo can't keep up: let it slip a little, until the new one is ready */
        const bool fits = fabs(S.cur->beats * 60 / S.bpm * RATE - S.cur->frames) < 1;
        if (d > (fits ? RATE / 330 : RATE / 30)) { S.old = S.cur; S.oldpos = S.pos; S.pos = place(S.cur); S.fade = S.seen; S.seen = 0; }
    }
    if (S.old) {
        if (S.fade > 0) add(S.old, S.oldpos, out, frames, S.fade, std::max(0, S.fade - frames));
        S.fade -= frames;
        if (S.fade <= 0) S.old = nullptr;
    }
    if (S.cur) {
        const int to = want ? std::min(FADE, S.seen + frames) : std::max(0, S.seen - frames);
        if (!S.seen && want) S.pos = place(S.cur);
        if (S.seen || to) add(S.cur, S.pos, out, frames, S.seen, to);
        S.seen = to;
    }
    S.now = S.beat; S.base = S.cur ? S.cur->origin : 0;
    /* listen while we are silent and Move is not */
    if (S.last >= 0 && !S.seen && !S.old && host->mapped_memory && host->audio_out_offset) {
        const int16_t *mix = (const int16_t *)(host->mapped_memory + host->audio_out_offset);
        for (int i = 0; i < frames && S.got < HEAR; i++) {
            S.acc += mix[2 * i] + mix[2 * i + 1];
            if (++S.sub == 4) { S.heard[S.got] = S.acc / 262144; S.got++; S.sub = 0; S.acc = 0; }
        }
    } else if (S.got < HEAR) S.got = 0;
}

static void copy(char *to, const char *from) { strncpy(to, from, TEXT - 1); to[TEXT - 1] = 0; }
static void set_param(void *, const char *key, const char *val)
{
    if (is(key, "tempo")) { double b; int bar; if (sscanf(val, "%lf %d", &b, &bar) == 2 && b > 10 && b < 1000 && bar > 0) { S.bpm = b; S.bar = bar; } }
    const bool play = is(key, "play");               /* "remake" is the same, but stays silent if Move was stopped */
    if (play || is(key, "remake")) { copy(S.job[(S.jobs + 1) & 3], val); S.jobs++; S.on = 1; if (play && S.last < 0) S.paused = 0; }
    if (is(key, "quiet")) S.on = 0;
    if (is(key, "save") && !saving()) { copy(S.save[(S.saves + 1) & 1], val); S.saves++; }
    if (is(key, "scan") && !S.scanning) { copy(S.roots, val); S.scans++; }
}

/* "state": clip playing, how much of it is ready in percent, where we are in it (0 to 127, -1 silent), last job
 * that failed, save asked for, save done, files read, files in all (-1 before it has looked), lines in the index, times listened */
static int get_param(void *, const char *key, char *buf, int len)
{
    const Clip *c = S.cur;
    if (len < 160) return -1;
    if (is(key, "state")) {
        const bool sounds = c && S.seen;
        return snprintf(buf, (size_t)len, "%d %d %d %d %d %d %d %d %d %d", c ? c->id : 0, c ? (int)((long long)c->ready * 100 / c->frames) : 0, sounds ? (int)((long long)S.pos * 128 / c->frames) : -1,
            (int)S.bad, (int)S.saves, (int)S.saved, (int)S.done, (int)S.total, (int)S.lines, (int)S.ears);
    }
    if (is(key, "wave")) { int n = 0; if (c) while (c->wave[n]) { buf[n] = c->wave[n]; n++; } buf[n] = 0; return n; }
    if (is(key, "ear")) { int o = 0; for (float v : S.ear) o += snprintf(buf + o, (size_t)(len - o), "%s%d", o ? " " : "", (int)lroundf(v * 1000)); return o; }
    return -1;
}

/* ---------- starting and stopping ---------- */
#ifndef __wasm__
static pthread_t threads[2];
static void *worker(void *arg)
{
    const bool reader = arg != nullptr;
    sched_param none = {};
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &none);               /* never with the priority of the callback */
    setpriority(PRIO_PROCESS, 0, reader ? 15 : 5);
    cpu_set_t cores;
    CPU_ZERO(&cores);
    for (int i = 0; i < 3; i++) CPU_SET(i, &cores);                          /* the fourth is the callback's */
    sched_setaffinity(0, sizeof cores, &cores);
    while (!S.quit) { if (reader) read_step(); else render_step(); usleep(reader ? 100000 : 5000); }
    return nullptr;
}
static int running;
#endif

static void *create(const char *dir, const char *)
{
    snprintf(S.dir, sizeof S.dir, "%s", dir);
    S.quit = false; S.bpm = 120; S.bar = 4; S.last = -1; S.got = 0;
    S.on = S.paused = S.seen = 0; S.beat = 0; S.now = S.base = 0; S.bad = 0; S.made = (int)S.jobs; S.saves = S.saved = 0; S.done = S.lines = S.ears = 0; S.total = -1;
#ifndef __wasm__
    running = 0;
    for (long i = 0; i < 2; i++) { if (pthread_create(&threads[i], nullptr, worker, (void *)i)) break; running++; }
#endif
    return &S;
}
static void destroy(void *)
{
    S.quit = true;
#ifndef __wasm__
    while (running) pthread_join(threads[--running], nullptr);
#endif
    Clip *all[] = { S.next.exchange(nullptr), S.back.exchange(nullptr), S.cur, fading, coming };
    for (Clip *c : all) give_up(c);
    S.cur = S.old = fading = coming = latest = nullptr;
    delete st;
    st = nullptr;
}
static void on_midi(void *, const uint8_t *, int, int) {}
static int get_error(void *, char *, int) { return 0; }

extern "C" __attribute__((visibility("default"))) plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *h)
{
    static plugin_api_v2_t api = { MOVE_PLUGIN_API_VERSION_2, create, destroy, on_midi, set_param, get_param, get_error, render };
    host = h;
    return &api;
}
