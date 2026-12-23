# Pad Mixer

Sixteen faders, one per pad

Generated from the [CrossPad app template](https://github.com/CrossPad/crosspad-apps).

## What is in here

| Path | Purpose |
|------|---------|
| `src/PadMixerApp.cpp` | Sixteen faders on the current kit's pad volumes, applied through `PlatformServices::padMix`; follows a kit swap; `REGISTER_APP_PL` |
| `src/PadMixerPadLogic.cpp` | Passes every pad call on to the base instrument and remembers the pad a finger hit, never the sequencer's playback |
| `CMakeLists.txt` | ESP-IDF component; the PC simulator globs `src/` itself |
| `crosspad-app.json` | Registry metadata (name, id, platforms, requirements) |

## Install into a project

```bash
# ESP-IDF
idf.py app-install --app pad-mixer --origin <this repo URL>
idf.py fullclean && idf.py build

# PC simulator
python3 scripts/app_manager.py install pad-mixer --origin <this repo URL>
```

New app directories are only discovered at configure time, so the clean build
is required once after installing.

## Making it yours

1. Rewrite `PadMixer_create()` — it is a plain LVGL widget tree.
2. Rewrite `PadMixerPadLogic` — `onPadPress` is the pad callback.
3. Keep the split: pad callbacks run on the pad thread and must not touch LVGL.
   Record what happened, let the LVGL timer draw it.

## Publishing

To list it in the public registry, add the repo to `external-apps.json` in
[CrossPad/crosspad-apps](https://github.com/CrossPad/crosspad-apps) and give the
repo the `crosspad-app` topic. A private repo works fine without that — it just
stays yours.

## License

GPL-3.0-or-later — see [LICENSE](LICENSE).

## Changelog

- **0.5.0**: `CrossPad --follow` on the computer shows this app where the CrossPad has it, also when it is opened late
- **0.4.0**: sharp at any window size on the PC simulator (`--hires`)
- **0.3.1**: fix: Back goes where the power click does
- **0.3.0**: a meter beside each fader
- **0.2.2**: maintenance
- **0.2.1**: fix: a fader in the encoder's hand keeps the focus
- **0.2.0**: sixteen pad faders that follow a kit swap
- **0.1.0**: first version
