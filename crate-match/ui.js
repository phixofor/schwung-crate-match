/*
 * Crate Match -- turn the wheel through the samples on Move, those that fit what is playing
 * first. Each is heard in time and in key. Click to keep one, made to fit.
 *
 *   Wheel          next sample
 *   Click, Record  save it, as it sounds, in Samples/Crate Match
 *   Knob 1         which samples: all, vocals, loops, or one folder
 *   Knobs 2, 3     the key to fit: note, major or minor
 *   Knob 4         pitch, by semitones
 *   Knob 5         tempo: the next best guess, if this one is wrong
 *   Knob 6         start, by beats; with Shift by 5 ms
 *   Knob 7         level
 *   Track, Play    Move's own
 *   Back           leave
 *
 * What knobs 4 to 7 change is remembered for each sample. Reading the files and making the
 * sound is in dsp.so (src/crate_match.cpp); which samples fit, and how, is decided here.
 *
 * One file on purpose: Schwung keeps imported modules in memory, so after an update a
 * second file could stay the old one until Move is restarted.
 */

import * as os from 'os';
import {
    MidiCC, MoveBack, MoveRec, MoveShift, MoveMainButton, MoveMainKnob, MoveKnob1
} from '/data/UserData/schwung/shared/constants.mjs';
import { decodeDelta } from '/data/UserData/schwung/shared/input_filter.mjs';
import { announce } from '/data/UserData/schwung/shared/screen_reader.mjs';

const HOME = '/data/UserData/schwung/modules/tools/crate-match/';
const LIBRARY = '/data/UserData/UserLibrary/';
const SAVED = LIBRARY + 'Samples/Crate Match';
const ROOTS = [LIBRARY + 'Samples', LIBRARY + 'Recordings', '/data/CoreLibrary/Samples'];
const INDEX = HOME + 'index.txt';                    /* dsp.so writes it, see describe() there */
const CONFIG = HOME + 'config.json';                 /* the name Schwung keeps when the module is updated */
/* Schwung writes what it reads of Move's set to MODEL while MODEL_ON exists: here, the beat a clip started on. */
const MODEL_ON = '/data/UserData/schwung/move_model_on';
const MODEL = '/data/UserData/schwung/move_model.json';
const MODEL_LOGS = ['/data/UserData/schwung/move_model.log', '/data/UserData/schwung/phase_model.log'];      /* it writes these too, and they only grow */

const KEYS = ['C', 'C#', 'D', 'Eb', 'E', 'F', 'F#', 'G', 'Ab', 'A', 'Bb', 'B'];
const PITCH = { C: 0, D: 2, E: 4, F: 5, G: 7, A: 9, B: 11 };
/* how much there is of each note, from the root up, in major and in minor */
const PROFILES = [[1, .1, .6, .1, .8, .6, .15, .9, .1, .6, .3, .5], [1, .1, .6, .8, .1, .6, .1, .9, .5, .2, .6, .3]];
const MINOR = /minor|dorian|phrygian|locrian|aeolian/i;
const VOCALS = /vocal|voice|vox|acap|a cap|singing|choir|spoken|(?:^|[^a-z])(?:voc|rap(?![a-z]))/i;
const DRUMS = /drum|beat|break|perc|\bhats?\b|kick|snare|clap|shaker|\btops?\b/i;
const PLAIN = /^(vocals|drums|bass|other|accompaniment|instrumental)$/i;       /* names that say too little alone */
const TONAL = .45;                                   /* less than this and it has no key */
const VIEWS = ['All', 'Vocals', 'Loops'];
const LONG = 64;                                     /* more beats than this is a song: it starts now, not in the middle */
const LONGEST = 400;                                 /* seconds; dsp.so stops at 420 */
const READ = 90;                                     /* seconds: dsp.so listens to no more of a file than this */
const POLL_MS = 60, DRAW_MS = 60, SETTLE_MS = 90, NOTE_MS = 3500, LEAVE_MS = 500, INDEX_MS = 1500, REST_MS = 2000;

/* Twelve numbers around zero, so that two such, multiplied, tell how alike they are: 1 is the same, -1 the opposite. */
function level12(a) {
    let mean = 0, size = 0;
    for (let i = 0; i < 12; i++) mean += a[i] / 12;
    for (let i = 0; i < 12; i++) size += (a[i] - mean) * (a[i] - mean);
    return a.map(v => size > 0 ? (v - mean) / Math.sqrt(size) : 0);
}
const SCALES = PROFILES.map(level12);
/* How like C major, then C minor, these notes are when moved up by 0 to 11. Good for every key. */
function likeness(note) {
    const a = level12(note), out = [];
    for (const p of SCALES) for (let up = 0; up < 12; up++) { let v = 0; for (let i = 0; i < 12; i++) v += a[i] * p[(i + up) % 12]; out.push(v); }
    return out;
}

const wrap = (v, n) => ((v % n) + n) % n;
const clamp = (v, a, b) => Math.max(a, Math.min(b, v));

/* ---------- what is known of each sample ---------- */
let items = new Map(), fresh = items, rows = [], lines = 0, stale = true;

/* "Vox 124 Am.wav", "bass_F#min", "C maj": 0 to 11, and 12 more for minor. A letter alone says nothing. */
function keyInName(name) {
    const m = [...name.replace(/\.\w+$/, '').matchAll(/(?:^|[^A-Za-z#])([A-G])(#|b|♯|♭)?[ _-]?(minor|major|min|maj|m)?(?![A-Za-z#])/g)].find(m => m[2] || m[3]);
    if (!m) return -1;
    const sharp = m[2] === '#' || m[2] === '♯' ? 1 : m[2] ? 11 : 0;
    return (PITCH[m[1]] + sharp) % 12 + (/^mi|^m$/.test(m[3] || '') ? 12 : 0);
}
const profile = key => { const p = PROFILES[key < 12 ? 0 : 1]; return p.map((_, i) => p[wrap(i - key, 12)]); };

function parse(line) {
    const f = line.split('\t');
    if (f.length !== 9) return null;
    const seconds = +f[3], guess = f[8].split(' ').map(g => g.split(':').map(Number)).filter(g => g.length === 3 && g[0] > 0 && g[1] > 0);
    const parts = f[0].split('/'), file = parts.pop(), name = file.replace(/\.\w+$/, ''), folder = parts[parts.length - 1];
    if (!(seconds > 0) || !guess.length) return { path: f[0] };
    /* "Beat It (Acapella)" is no drum loop */
    const key = keyInName(file), sung = VOCALS.test(f[0].slice(LIBRARY.length)), tonal = key >= 0 || (+f[6] >= TONAL && (sung || !DRUMS.test(name)));
    return {
        path: f[0], folder, seconds, rms: +f[4], peak: +f[5], tonal, sung, guess,
        name: PLAIN.test(name) ? folder + ' ' + name : name,
        like: tonal ? likeness(key >= 0 ? profile(key) : f[7].split(' ').map(Number)) : null
    };
}
/* dsp.so adds lines as it reads; when it begins it writes the file anew. */
function readIndex(all) {
    rows = (host_read_file(INDEX) || '').split('\n');
    rows.pop();                                      /* what is after the last newline isn't all there yet */
    if (all || rows.length < lines) { fresh = new Map(); lines = 0; }
}
/* A hundred at a time, so that the screen doesn't stand still in a large library. */
function readSome() {
    if (lines >= rows.length && fresh === items) return;
    for (let n = 0; n < 100 && lines < rows.length; n++, lines++) { const x = parse(rows[lines]); if (x && x.guess) fresh.set(x.path, x); }
    if (lines >= rows.length) { items = fresh; stale = true; }
}

/* ---------- does it fit? ---------- */
let tempo = 120, key = 0, keyFrom = '', config = {};

const edit = x => config.edits[x.path] || {};

/* How to play it so that it fits: { speed, semis, total beats, ..., score }. Half and double tempo are as good. */
function fit(x) {
    const e = edit(x), [bpm, beats, first] = x.guess[(e.tempo || 0) % x.guess.length];
    let speed = 0, times = 1;
    for (const m of [1, .5, 2]) { const s = tempo / (bpm * m); if (!speed || Math.abs(Math.log2(s)) < Math.abs(Math.log2(speed)) - 1e-6) { speed = s; times = m; } }
    let semis = 0, best = .6;
    if (x.tonal) {
        best = -9;
        for (let s = -6; s < 6; s++) {
            const v = x.like[wrap(s - key, 12) + (key < 12 ? 0 : 12)] - .03 * Math.abs(s);
            if (v > best + 1e-9) { best = v; semis = s; }
        }
    }
    const len = beats * 60 / bpm, loop = !first && Math.abs(len / x.seconds - 1) < .005;
    return { bpm, first, len, loop, speed, times, beats: beats * times, semis: e.semis === undefined ? semis : e.semis, score: best - 2 * Math.abs(Math.log2(speed)) };
}

/* ---------- the list ---------- */
let list = [], chosen = null, views = VIEWS, how = null;

function sort() {
    stale = false;
    const folders = {};
    let all = [...items.values()];
    all.forEach(x => { folders[x.folder] = 1; });
    views = [...VIEWS, ...Object.keys(folders).sort().map(f => f + '/')];          /* a folder may be called Loops too */
    if (!views.includes(config.view)) config.view = VIEWS[0];
    if (config.view === 'Vocals') all = all.filter(x => x.sung);
    else if (config.view !== 'All' && config.view !== 'Loops') all = all.filter(x => x.folder + '/' === config.view);
    list = all.map(x => [x, fit(x)]);
    if (config.view === 'Loops') list = list.filter(([, f]) => f.loop && f.beats <= LONG);
    list.sort((a, b) => b[1].score - a[1].score || (a[0].path < b[0].path ? -1 : 1));
    list = list.map(l => l[0]);
    dirty = true;
}
const place = () => chosen ? list.findIndex(x => x.path === chosen.path) : -1;

/* ---------- playing it ---------- */
let id = 0, soundAt = 0, state = {}, wave = '', waveOf = '';
let saving = 0;
let asked = false, sounding = '', since = 0;         /* asked: somebody turned something; since: the first id that was this file */

function tell(k, v) { return host_module_set_param_blocking(k, String(v), 100); }

/* Where the loop that plays begins, in beats: the longest one decides. */
function origin() {
    let at = 0, longest = 0;
    try {
        const m = JSON.parse(host_read_file(MODEL).replace(/-?\b(inf|nan)\b/g, 'null'));      /* a fader all the way down isn't JSON */
        if (m.valid) for (const t of m.tracks) {
            const c = t.mode === 1 && t.slots.find(s => s.slot === t.playing_slot);
            if (!c) continue;
            const [a, b] = c.loop_on ? c.loop : c.region;
            if (b - a > longest && t.start_beats >= 0) { longest = b - a; at = t.start_beats; }
        }
    } catch (e) { /* not there: count from Play */ }
    return Math.round(at);
}

function sound() {
    const x = chosen, e = edit(x), f = how = fit(x), beat = f.len / f.beats;       /* one of Move's beats, in seconds of the file */
    let total = f.beats;
    if (f.loop) while (total % 4) total *= 2;
    else total = Math.max(4, Math.ceil(total / 4) * 4);
    total = Math.min(total, Math.floor(LONGEST * tempo / 240) * 4);
    const song = !f.loop && total > LONG, plain = !x.tonal && !f.semis && Math.abs(Math.log2(f.speed)) < .2;
    const gain = Math.min(.98 / (x.seconds > READ ? 1 : x.peak), Math.min(.16 / x.rms, .9 / x.peak) * Math.pow(10, (e.level || 0) / 20));
    const shift = -(e.start || 0) * beat - (e.fine || 0) / 1000;
    const from = host_get_move_info(), playing = from && from.playing;
    if (x.path !== sounding) { sounding = x.path; since = id + 1; }
    const start = !song && playing ? origin() : state.clip >= since ? -2 : -1;      /* -2: go on from where we are in it */
    if (tell(asked ? 'play' : 'remake', [++id, start, f.first, f.len, shift.toFixed(5), total, tempo, f.speed.toFixed(7), f.semis, plain ? 1 : 0, f.loop ? 1 : 0, gain.toFixed(4), x.path].join(' '))) { soundAt = 0; wave = ''; waveOf = ''; asked = false; }
}
const soon = () => { soundAt = Date.now() + SETTLE_MS; dirty = true; };

function poll() {
    const s = String(host_module_get_param('state') || '').split(' ').map(Number);
    if (s.length !== 10) return false;
    const was = state;
    state = { clip: s[0], ready: s[1], at: s[2], bad: s[3], saves: s[4], saved: s[5], done: s[6], total: s[7], lines: s[8], ears: s[9] };
    if (Object.keys(state).some(k => state[k] !== was[k])) dirty = true;
    if (state.clip === id && id && waveOf !== id + ':' + state.ready) { wave = String(host_module_get_param('wave') || ''); waveOf = id + ':' + state.ready; }
    return true;
}

/* ---------- the key ---------- */
/* Move's own if somebody has set it, else what we hear, else C major as Move says. */
function findKey() {
    if (keyFrom === 'you') return;
    const m = host_get_move_info(), root = m && m.valid && m.rootNote >= 0 ? m.rootNote : 0, minor = !!(m && MINOR.test(m.scale));
    let k = root + (minor ? 12 : 0), from = 'set';
    if (!k && state.ears) {
        if (keyFrom === 'heard' && (chosen || state.ears === earsAt)) return;        /* not under somebody's fingers */
        earsAt = state.ears;
        const ear = String(host_module_get_param('ear') || '').split(' ').map(Number);
        if (ear.length === 12) { from = 'heard'; let best = -9; const like = likeness(ear); for (let i = 0; i < 24; i++) { const v = like[wrap(-i, 12) + (i < 12 ? 0 : 12)]; if (v > best) { best = v; k = i; } } }
    }
    if (k !== key || from !== keyFrom) { key = k; keyFrom = from; stale = true; if (chosen) soon(); }
}
let earsAt = 0;
const keyName = k => KEYS[k % 12] + (k < 12 ? ' major' : ' minor');

/* ---------- turning and clicking ---------- */
let note = '', noteAt = 0, dirty = true, shift = false;
function say(text) { note = text; noteAt = Date.now(); dirty = true; announce(text); }
let unsaved = false;
/* by way of another file, so that a power loss leaves the old one or the new one */
function save() { unsaved = false; if (host_write_file(CONFIG + '.part', JSON.stringify(config))) os.rename(CONFIG + '.part', CONFIG); }

/* Remembered for the sample, unless it is what it would be anyway. */
function change(what, v, usual) {
    const e = { ...edit(chosen) };
    if (v === usual) delete e[what]; else e[what] = v;
    if (Object.keys(e).length) config.edits[chosen.path] = e; else delete config.edits[chosen.path];
    unsaved = true;
}

function turn(knob, d) {
    if (saving) return;
    asked = true;
    if (knob < 0) {
        if (!list.length) return;
        const at = place();
        chosen = list[at < 0 ? 0 : wrap(at + d, list.length)];
        note = '';
        soon();
        return announce(chosen.name);
    }
    if (knob === 0) {
        config.view = views[wrap(views.indexOf(config.view) + d, views.length)];
        unsaved = true;
        sort();
        return say(config.view + ': ' + list.length);
    }
    if (knob === 1 || knob === 2) {
        key = knob === 1 ? wrap(key % 12 + d, 12) + (key < 12 ? 0 : 12) : wrap(key + 12, 24);
        keyFrom = 'you';
        sort();
        if (chosen) soon();
        return say('Key: ' + keyName(key));
    }
    if (!chosen) return;
    const e = edit(chosen);
    if (knob === 3) {
        const own = { ...e }; delete own.semis;
        config.edits[chosen.path] = own;             /* what it would be without */
        const usual = fit(chosen).semis, v = clamp((e.semis === undefined ? usual : e.semis) + d, -12, 12);
        change('semis', v, usual);
        say('Pitch: ' + (v > 0 ? '+' : '') + v);
    } else if (knob === 4) {
        change('tempo', wrap((e.tempo || 0) + d, chosen.guess.length), 0);
        say('It is ' + Math.round(fit(chosen).bpm * 10) / 10 + ' BPM');
    } else if (knob === 5 && shift) {
        const v = clamp((e.fine || 0) + 5 * d, -500, 500);
        change('fine', v, 0);
        say('Start: ' + (v > 0 ? '+' : '') + v + ' ms');
    } else if (knob === 5) {
        const v = (e.start || 0) + d;
        change('start', v, 0);
        say('Start: ' + (v > 0 ? '+' : '') + v + (Math.abs(v) === 1 ? ' beat' : ' beats'));
    } else if (knob === 6) {
        const v = clamp((e.level || 0) + d, -24, 12);
        change('level', v, 0);
        say('Level: ' + (v > 0 ? '+' : '') + v + ' dB');
    } else return;
    stale = true;
    soon();
}

function keep() {
    if (saving) return;
    if (!chosen) return say(list.length ? 'Turn the wheel first' : 'No samples yet');
    if (soundAt || !id) sound();
    if (soundAt) return say('Try again');
    const base = (chosen.name + ' ' + Math.round(tempo) + (chosen.tonal ? ' ' + KEYS[key % 12] + (key < 12 ? '' : 'm') : '')).replace(/\//g, ' ').slice(0, 100);
    let path = SAVED + '/' + base + '.wav';
    for (let i = 2; host_file_exists(path); i++) path = SAVED + '/' + base + ' ' + i + '.wav';
    host_ensure_dir(SAVED);
    if (!tell('save', id + ' ' + path)) return say('Try again');
    saving = state.saves + 1;
    say('Saving...');
}
function watchSave() {
    if (!saving || Math.abs(state.saved) !== saving) return;
    const ok = state.saved > 0;
    saving = 0;
    say(ok ? 'Saved: Crate Match' : "Couldn't save it");
}

/* ---------- the screen ---------- */
let drawnAt = 0;
/* the font has plain letters only */
const plainText = s => (s.normalize ? s.normalize('NFD') : s).replace(/[^\x20-\x7e]/g, '');
const cut = (s, w) => { while (text_width(s) > w) s = s.slice(0, -1); return s; };
const right = (s, y) => print(127 - text_width(s), y, s, 1);
const signed = v => (v > 0 ? '+' : '') + v;

function draw() {
    clear_screen();
    print(0, 0, keyName(key) + (keyFrom === 'heard' ? '?' : ''), 1);
    right(String(Math.round(tempo * 10) / 10), 0);
    const low = 55, looking = !(state.total >= 0), reading = state.total > state.done;
    if (!chosen) {
        print(0, 12, list.length ? 'Turn the wheel' : reading || looking ? 'Looking for samples' : 'No samples found', 1);
        print(0, 24, list.length ? list.length + (config.view === 'All' ? ' samples' : ' in ' + cut(plainText(config.view), 60)) : reading || looking ? '' : 'Put some on Move', 1);
    } else {
        print(0, 10, cut(plainText(chosen.name) || '?', 128), 1);
        const top = 21, high = 31;
        if (state.clip === id && wave.length === 128) {
            const most = Math.max(1, ...[...wave].map(Number));
            for (let i = 0; i < 128; i++) { const h = Math.max(1, Math.round(wave[i] * high / most)); fill_rect(i, top + Math.floor((high - h) / 2), 1, h, 1); }
            if (state.at >= 0) { fill_rect(state.at, top - 1, 1, high + 2, 0); if (state.at < 127) fill_rect(state.at + 1, top - 1, 1, high + 2, 1); }
        } else print(0, 32, state.bad === id && id ? "Can't read this file" : '...', 1);
    }
    if (note) return print(0, low, cut(plainText(note), 128), 1);
    if (reading) return print(0, low, 'Reading ' + state.done + '/' + state.total, 1);
    if (chosen && how) {
        const pct = Math.round((how.speed - 1) * 100);
        print(0, low, signed(pct) + '%' + (how.semis ? ' ' + signed(how.semis) + ' st' : ''), 1);
        const at = place();
        right((at < 0 ? '-' : at + 1) + '/' + list.length, low);
    }
}

/* ---------- Schwung's hooks ---------- */
let ready = false, polledAt = 0, indexAt = 0, leaving = 0, left = false, turned = [], heardTempo = 0, tempoAt = 0, bar = 4, scanTotal = -1;
function forget(path) { try { os.remove(path); } catch (e) { /* not there */ } }

globalThis.init = function () {
    items = fresh = new Map(); rows = []; lines = 0; stale = true; list = []; chosen = null; how = null; id = 0; soundAt = 0; state = {}; wave = ''; waveOf = ''; saving = 0;
    key = 0; keyFrom = ''; note = ''; shift = false; ready = false; polledAt = 0; indexAt = 0; leaving = 0; left = false; turned = []; heardTempo = 0; bar = 4; scanTotal = -1; drawnAt = 0; dirty = true; unsaved = false; asked = false; sounding = ''; since = 0;
    try { config = JSON.parse(host_read_file(CONFIG)) || {}; } catch (e) { config = {}; }
    if (!config.edits || typeof config.edits !== 'object') config.edits = {};
    forget(MODEL);                                   /* an old one would be out of date */
    host_write_file(MODEL_ON, '');
    readIndex(true);                                 /* what was there last time, until dsp.so has looked */
};

function watchTempo(t) {
    const m = host_get_move_info(), v = m && m.tempo > 0 ? m.tempo : 0, b = m && m.tsUpper === 3 ? 3 : 4;
    if (!v) return;
    if (v !== heardTempo) { heardTempo = v; tempoAt = t; }       /* wait until the knob rests */
    if ((v === tempo && b === bar) || (t - tempoAt < 300 && chosen)) return;
    if (!tell('tempo', v + ' ' + b)) return;
    bar = b;
    if (v === tempo) return;
    tempo = v; stale = true;
    if (chosen) soon();
}

globalThis.tick = function () {
    const t = Date.now();
    if (!ready) {                                    /* dsp.so is loaded in the background */
        ready = poll() && tell('tempo', tempo + ' 4') && tell('scan', [SAVED, ...ROOTS].join('\n'));      /* until it has heard it all */
    }
    if (leaving) {
        if (left || (t - leaving < LEAVE_MS && (state.at >= 0 || t - leaving < 60))) { if (!left) poll(); return; }
        left = true;
        host_exit_module();                          /* ends in Schwung's Tools menu... */
        if (typeof shadow_request_exit === 'function') shadow_request_exit();      /* ...so go on to Move */
        return;
    }
    if (ready && t - polledAt >= POLL_MS) {
        polledAt = t;
        poll();
        watchSave();
        watchTempo(t);
        findKey();
        if (state.total >= 0 && (state.total !== scanTotal || state.lines > lines) && t - indexAt >= Math.max(INDEX_MS, 2 * items.size)) { indexAt = t; readIndex(state.total !== scanTotal); scanTotal = state.total; }
    }
    readSome();
    if (stale) sort();
    if (soundAt && t >= soundAt && ready && !saving) sound();
    if (note && !saving && t - noteAt > NOTE_MS) { note = ''; dirty = true; }
    if (unsaved && t - noteAt > REST_MS) save();
    if (dirty && t - drawnAt >= DRAW_MS) { drawnAt = t; dirty = false; draw(); }
};

globalThis.onMidiMessageInternal = function (data) {
    if (!data || leaving || (data[0] & 0xF0) !== MidiCC) return;
    const cc = data[1], v = data[2];
    if (cc === MoveShift) shift = v > 0;
    else if (cc === MoveBack) {
        if (!v) return;
        leaving = Date.now();
        save();
        tell('quiet', 1);
    } else if (cc === MoveMainButton || cc === MoveRec) { if (v) keep(); }
    else if (cc === MoveMainKnob) { const d = decodeDelta(v); if (d) turn(-1, d); }
    else if (cc >= MoveKnob1 && cc < MoveKnob1 + 7) {
        const k = cc - MoveKnob1;
        turned[k] = (turned[k] || 0) + Math.sign(decodeDelta(v));
        if (Math.abs(turned[k]) >= 2) { turn(k, Math.sign(turned[k])); turned[k] = 0; }       /* two clicks a step: calmer */
    }
};
globalThis.onMidiMessageExternal = function () {};

globalThis.onUnload = function () {
    if (!left && ready) save();                      /* closed from outside */
    forget(MODEL_ON);
    MODEL_LOGS.forEach(forget);
};
