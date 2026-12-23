/* Runs the real thing with its threads: ./native dsp.so folder-with-samples folder-to-work-in
 * Loads the module as Schwung does, lets it read the folder, plays, changes its mind often, saves, closes. */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>
extern "C" {
#include "host/plugin_api_v1.h"
}
#define CHECK(x) do { if (!(x)) { printf("failed, line %d: %s\n", __LINE__, #x); exit(1); } } while (0)       /* not assert: some compilers leave that out */
static double beat = -1; static double beats() { return beat < 0 ? -1 : floor(beat * 24) / 24; }
static plugin_api_v2_t *P; static void *I;
static int st[10];
static void state() { char b[512]; int n = P->get_param(I, "state", b, sizeof b); CHECK(n > 0); CHECK(sscanf(b, "%d %d %d %d %d %d %d %d %d %d", st, st+1, st+2, st+3, st+4, st+5, st+6, st+7, st+8, st+9) == 10); }
static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long loudest; static double slowest;
static void frame(int wait) { int16_t o[256]; const double a = now(); P->render_block(I, o, 128); const double d = now() - a; if (d > slowest) slowest = d; loudest = 0; for (int v : o) if (labs(v) > loudest) loudest = labs(v); if (beat >= 0) beat += 128 * 120. / 60 / 44100; if (wait) usleep(wait); }
template <class F> static void until(F f, double s, const char *what) { const double e = now() + s; do { frame(500); state(); if (now() > e) { printf("too slow: %s, state", what); for (int x : st) printf(" %d", x); puts(""); exit(1); } } while (!f()); }
int main(int, char **v)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    for (int round = 0; round < 3; round++) {
        void *so = dlopen(v[1], RTLD_NOW | RTLD_LOCAL); if (!so) { puts(dlerror()); return 1; }
        host_api_v1_t h; memset(&h, 0, sizeof h); static uint8_t mail[8192]; h.api_version = 2; h.mapped_memory = mail; h.audio_out_offset = 256; h.get_beat_position = beats;
        P = ((move_plugin_init_v2_fn)dlsym(so, "move_plugin_init_v2"))(&h);
        const std::string home = v[3], wav = home + "/saved.wav"; mkdir(home.c_str(), 0755);
        if (!round) unlink((home + "/index.txt").c_str());
        I = P->create_instance(home.c_str(), nullptr); CHECK(I);
        P->set_param(I, "tempo", "120 4");
        const double t0 = now();
        P->set_param(I, "scan", (home + "\n" + v[2]).c_str());
        until([] { return st[7] > 0 && st[6] == st[7]; }, 60, "reading");
        printf("round %d: %d files read in %.2f s\n", round, st[6], now() - t0);
        std::vector<std::string> file; FILE *f = fopen((home + "/index.txt").c_str(), "r"); char line[4096]; while (fgets(line, sizeof line, f)) { double s = 0; char *t = strchr(line, '\t'); CHECK(t); sscanf(t, "\t%*d\t%*d\t%lf", &s); if (s > 0) file.push_back(std::string(line, t - line)); } fclose(f); CHECK(!file.empty());
        beat = 0; int id = 100 * round; char job[2048];
        /* turn the wheel faster than it can keep up, at every stage of the work */
        srand(round + 1);
        for (int i = 0; i < 60; i++) { snprintf(job, sizeof job, "%d %d 0 4 0.25 8 120 %.4f %d %d 1 0.7 %s", ++id, i % 4 - 2, 1.0 + (i % 5) * .04, i % 7 - 3, i % 4 == 0, file[i % file.size()].c_str()); P->set_param(I, "play", job); for (int k = rand() % 40; k--;) frame(300); }
        const double t1 = now(); until([&] { return st[0] == id && st[1] == 100; }, 30, "rendering"); printf("  rendered in %.2f s\n", now() - t1);
        long top = 0; for (int k = 0; k < 1400; k++) { frame(0); if (loudest > top) top = loudest; } CHECK(top > 100);
        P->set_param(I, "save", (std::to_string(id) + " " + wav).c_str()); state(); until([] { return abs(st[5]) == st[4]; }, 20, "saving"); CHECK(st[5] > 0);
        struct stat q; CHECK(!stat(wav.c_str(), &q)); printf("  saved %ld bytes\n", (long)q.st_size); CHECK(q.st_size == 44 + 4 * 44100 * 4);
        /* late in something long: heard long before all of it is made */
        snprintf(job, sizeof job, "%d 0 0 4 0 400 120 1.1 2 0 1 0.7 %s", ++id, file[0].c_str()); P->set_param(I, "play", job); int tick = 0; until([&] { beat = 380 + (++tick & 1) / 24.; return st[0] == id; }, 30, "the end of something long"); printf("  heard with %d %% made\n", st[1]); CHECK(st[1] < 80);
        P->set_param(I, "play", "9999 0 0 4 0 8 120 1 0 0 1 1 /not/there.wav"); until([] { return st[3] == 9999; }, 5, "bad file");
        P->set_param(I, "quiet", "1"); for (int k = 0; k < 8; k++) frame(100); CHECK(!loudest); beat = -1; for (int k = 0; k < 8; k++) frame(100);
        if (round == 2) { snprintf(job, sizeof job, "%d -1 0 4 0 8 120 1.1 2 0 1 0.7 %s", ++id, file[0].c_str()); P->set_param(I, "play", job); frame(3000); }     /* close in the middle of it */
        P->destroy_instance(I); dlclose(so);
    }
    printf("slowest callback %.2f ms\nok\n", slowest * 1e3);
}
