/* A small model of Move around the real dsp, one call per 128 samples. Built to wasm; tests/test.mjs
 * runs the real ui.js against it, with real files. There are no threads here: work() does what is
 * waiting for them, when the test says so. */
#define _Static_assert(...) extern int sim_no_assert         /* the size check in the header is for 64-bit */
#include "../src/crate_match.cpp"
#undef _Static_assert
#define X extern "C" __attribute__((visibility("default")))

static double beat_, bpm_ = 120; static int playing;
static char buf[140000]; static plugin_api_v2_t *P; static int16_t audio[256]; static uint8_t mail[4096];
/* Schwung counts Move's clock, 24 a beat, so it is never ahead */
static double get_beat(void) { return playing ? (double)(long)(beat_ * 24) / 24 : -1; }
static host_api_v1_t H;

X void sim_open(const char *) { memset(&H, 0, sizeof H); H.get_beat_position = get_beat; H.mapped_memory = mail; H.audio_out_offset = 256; memset(mail, 0, sizeof mail); beat_ = 0; playing = 0; P = move_plugin_init_v2(&H); P->create_instance(buf, nullptr); }
X void sim_close(void) { P->destroy_instance(nullptr); }
/* how many times the clip that plays was moved */
static int moves, moving;
X int moved(void) { return moves; }
X double origin(void) { return S.cur ? S.cur->origin : -1; }
X int16_t *frame_step(void) { if (playing) beat_ += 128 * bpm_ / 60 / 44100; P->render_block(nullptr, audio, 128); const int m = S.old && S.old == S.cur; moves += m && !moving; moving = m; return audio; }
X void work(int reader) { if (reader) read_step(); else render_step(); }
X char *mem(void) { return buf; }
X int16_t *mix(void) { return (int16_t *)(mail + 256); }
X void param(void) { P->set_param(nullptr, buf, buf + strlen(buf) + 1); }
X int ask(void) { char key[32]; strncpy(key, buf, 31); key[31] = 0; return P->get_param(nullptr, key, buf, 4096); }
X double beat(void) { return beat_; }
X void put_(int play, double at, double tempo) { playing = play; beat_ = at; bpm_ = tempo; }
