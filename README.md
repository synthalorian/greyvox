<img src="greyvox.svg" width="112" alt="Greyvox icon: a horned mask with a sound wave for a mouth">

# Greyvox

Real-time character voices for Linux. Talk into your microphone and Discord, games, browsers and recorders hear an orc, a dragon, a ghost or a realistic woman instead. It runs on the CPU, needs no account, and nothing leaves your computer.

![The Greyvox window with its voice cards](docs/greyvox.png)

## Voices
- **Realistic women:** Tavern Keeper, Shieldmaiden, Priestess, Bard, Lady of the Court, Wise Woman. These learn how high your own voice is in the first second of talking and work out the shift from that.
- **Folk:** Nord Warrior, Orc Chieftain, Dunmer, High Elf, Argonian, Khajiit, Goblin, Giant
- **Things in the dark:** Werewolf, Vampire Lord, Draugr, Ghost, Daedric Prince, Dragon
- **Metal and noise:** Dwemer Automaton, Closed Helm, Thu'um

Shape any of them with sliders and save your own.

## Install
Needs PipeWire with WirePlumber, Rubber Band 4, RNNoise, GTK 4, libadwaita, PyGObject and a C++20 compiler. On Arch and CachyOS:

```bash
sudo pacman -S --needed base-devel pipewire pipewire-pulse wireplumber rubberband rnnoise gtk4 libadwaita python-gobject libpulse
```

```bash
./install.sh
```

It builds Greyvox and installs it for your user, without root. `./install.sh --remove` takes it out and keeps your saved voices.

## Use
1. Open Greyvox, press **Find my mic** and talk for 4 seconds. It picks the microphone that hears you.
2. Pick a voice. With **In every app** on, every app that uses the default microphone gets the character. Off, only Skyrim and its roleplay launchers do.
3. The line under the title names who can hear you. An app with its own microphone picked keeps it; choose **Default** or **Greyvox Microphone** in its settings.

Turn off noise suppression in Discord or in your game's voice chat. It can eat growls, whispers and echoes.

Closing the window keeps the voice on. **Stop Greyvox** turns it off and gives every app your real microphone back. If Greyvox ever crashes, apps also go back to your real microphone.

### Commands
Bind these to keys in your desktop's shortcut settings.

| Command | What it does |
|---|---|
| `greyvox use orc` | switch voice (`greyvox list` shows the names) |
| `greyvox next`, `greyvox prev` | step through the voices |
| `greyvox toggle` | character on, or your own voice |
| `greyvox shout 3` | Thu'um for 3 seconds, then back |
| `greyvox everywhere on` or `off` | every app, or only games |
| `greyvox findmic` | pick the microphone that hears you |
| `greyvox start`, `greyvox stop` | run without the window, or stop |

### Files
Your voices are in `~/.config/greyvox/presets.json`. To connect more games automatically, add `"apps": ["skyrim", "part of its name"]` to `~/.config/greyvox/settings.json`. That list replaces the built-in one.

## What to expect
- Delay from microphone to app: about 86 ms, or 106 ms with noise removal on. Under 5% of one CPU core. Measured on one desktop.
- The women's voices change pitch, throat size and breath. They do not change how you speak, so your delivery does half the work. This is signal processing, not AI voice cloning, and it copies no real person.
- Tested on CachyOS with KDE Plasma and PipeWire 1.6. Other setups are untested.

## Tests
`python3 test.py` checks every voice on recorded speech. `./live-test.sh` checks the live path on a fake microphone. Both need FFmpeg, NumPy and the sounds from `alsa-utils`.

## License
GPL-2.0-or-later, as Rubber Band requires.
