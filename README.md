# Crate Match

A [Schwung](https://github.com/charlesvestal/schwung) tool for Ableton Move. Play a loop, turn the wheel, and go through the samples on your Move that fit it: best fit first, each one in time and in key. Click to keep one.

It changes the tempo and pitch of every sample to match your set, and plays it on top of what Move is playing. What you keep is saved as a new WAV file, whole bars long, ready to load into a track.

> **Not yet tried on a real Move.** It is tested against a simulated one. Back up sets you care about first.

## Install

In Schwung Manager (`http://move.local:7700`), choose **Install Custom Module → From GitHub URL** and paste this repository's address. Then open Crate Match from Schwung's Tools menu.

Needs Schwung 1.11.0 or newer.

## Controls

| Do this | What happens |
| --- | --- |
| Turn the wheel | Next sample |
| Click the wheel, or Record | Save it as it sounds |
| Knob 1 | Which samples: all, vocals, loops, or one folder |
| Knob 2 | Key to fit |
| Knob 3 | Major or minor |
| Knob 4 | Pitch, in semitones |
| Knob 5 | Another guess at the sample's tempo |
| Knob 6 | Start earlier or later, by beats. With Shift: by 5 ms |
| Knob 7 | Level |
| Track buttons, Play | Move's own |
| Back | Leave |

What you change with knobs 4 to 7 is remembered for each sample.

## Good to know

- **The first time, it reads your whole library.** That goes on in the background, newest files first, and you can start turning the wheel at once. Later it reads only what is new.
- **It reads** WAV, AIFF, MP3 and FLAC in `Samples` and `Recordings`. Single hits and files shorter than 1.2 seconds are left out.
- **Loops** play in step with the loop on Move. **Whole songs** start when you turn to them, and go on playing while you turn the knobs.
- **In a very large library** only the newest 12,000 files or so are listed.
- **Saved samples** are in `Samples/Crate Match`. Your own files are never changed.
- **The key** is the one of your set. If that is C major, which is what Move starts with, it listens to your loop for 8 seconds and makes a guess, shown with a question mark.
- **Tempo and key are guesses**, and sometimes wrong. If a sample runs away from the beat, turn knob 5. If it starts on the wrong beat, knob 6. If it is out of tune, knob 4 or 2.
- **Names help.** With `Hook 90 Cm.wav` it doesn't have to guess.
- **Leave with Back.** Shift + volume + Back puts a tool aside without telling it, and then the sample plays on until you open Crate Match again.
- **Drum loops** follow the tempo like a record does, so they keep their punch. Changes of more than about 15 % are stretched instead.

## How good are the guesses?

Measured on 200 loops from the [Freesound Loop Dataset](https://zenodo.org/records/3967852), without help from the file names:

| | |
| --- | --- |
| Tempo right at the first guess, or half or double of it | 90 % |
| Tempo right somewhere among the guesses on knob 5 | 94 % |
| Key with the right notes, of the 83 loops that have one | about 6 in 10 |

## Build it yourself

You need Node, Python, git and Schwung's sources.

```sh
pip install ziglang==0.14.1
git clone --depth 1 --branch v1.11.0 https://github.com/charlesvestal/schwung ../schwung
./build.sh ../schwung/src/
```

`build.sh` runs the real module against a simulated Move and real audio files, then packs `crate-match-module.tar.gz`.

To release, set `version` in `crate-match/module.json` and push a tag with the same number, such as `v0.1.0`. GitHub builds, tests, attaches the package and updates `release.json`.

## How it works

- `crate-match/ui.js`: the screen, the controls, and which samples fit.
- `src/analyse.h`: tempo, first beat and notes of a file.
- `src/crate_match.cpp`: reads the library and makes the sound, each in a thread of its own, and plays it locked to Move's clock.
- `tests/`: a model of Move, the tests, and a run of the real threads.

## Credits

Tempo and pitch are changed by [Signalsmith Stretch](https://github.com/Signalsmith-Audio/signalsmith-stretch) by Geraint Luff, and files are read by [dr_libs](https://github.com/mackron/dr_libs) by David Reid. Their licences are in `crate-match/LICENSES.txt`. The header in `src/host/` is from Schwung, © Charles Vestal, MIT (see `src/host/LICENSE-schwung`).

MIT license.
