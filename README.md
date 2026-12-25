# Game Center for FOS TV

Plays the games of classic consoles on the TV, with a controller or with the remote. The page looks like the first page of a console: the chosen game fills the screen, and one button starts it or goes on where it was left.

- Your own game files are found on USB drives, in network folders and on the device. This app brings no commercial games and no console software (BIOS).
- Two free games are included: [2048](https://github.com/libretro/libretro-2048) and [Mr.Boom](https://github.com/Javanaise/mrboom-libretro), a game for up to eight players.
- Leaving a game keeps it exactly as it is. A moment can also be kept by hand, for each profile.
- The boxes of the games, and scenes of those not played yet, come from [libretro-thumbnails](https://github.com/libretro-thumbnails). `covers.txt` lists their names, so games are looked up on the device, and only the pictures found for games in sight are fetched. The last tile switches this off.
- Controllers for Xbox, PlayStation and Nintendo and most others work by USB or Bluetooth. Select + Start, or the button in the middle, opens the menu.

## Games of a computer

*Cihazlarım* (My Devices) shows the games that run on a computer at home, with the protocol of [Moonlight](https://moonlight-stream.org).

1. Install [Sunshine](https://app.lizardbyte.dev) on the computer (Windows, Linux or macOS).
2. A computer in the same network appears by itself. Otherwise enter its address.
3. Choose it, and type the PIN of the TV in Sunshine, at `https://localhost:47990`.

The picture has 1080p with 60 pictures in a second, as H.264 with 20 Mbit/s, and stereo sound. A cable at both devices works best. The controller may also act as a mouse, or as keyboard and mouse: Sunshine on a Mac knows no controllers. Rumble, HDR, surround sound, and a keyboard or mouse at the TV are not supported yet.

## Consoles

| Console | Files | Engine | Licence |
| --- | --- | --- | --- |
| NES | `.nes` | [FCEUmm](https://github.com/libretro/libretro-fceumm) | GPL-2.0 |
| SNES | `.sfc` `.smc` | [Beetle Supafaust](https://github.com/libretro/supafaust) | GPL-2.0 |
| Game Boy, Color, Advance | `.gb` `.gbc` `.gba` | [mGBA](https://github.com/libretro/mgba) | MPL-2.0 |
| Master System, Game Gear | `.sms` `.gg` | [Gearsystem](https://github.com/drhelius/Gearsystem) | GPL-3.0 |
| Mega Drive | `.md` `.gen` `.smd` | [ClownMDEmu](https://github.com/Clownacy/clownmdemu-libretro) | AGPL-3.0 |
| PlayStation | `.cue` `.chd` `.pbp` | [PCSX ReARMed](https://github.com/libretro/pcsx_rearmed) | GPL-2.0 |

All but the discs may be in a `.zip`. PlayStation games run without the software of the console, so a few may not start. A game cannot change its disc while it runs.

An app for [FOS TV](https://github.com/ferdisahin/fos-tv) 0.9.17 or later, installed from *Uygulamalar* on the home screen. [How apps work](https://github.com/ferdisahin/fos-tv/blob/main/docs/apps.md). It runs in a box: it sees the one game that FOS hands to it and its own data. Only *My Devices* uses the network, and speaks to the computers at home alone.

## Build

It needs Docker on a machine with arm64, and the `sdk` folder of FOS TV, by default in `../fos-tv/sdk`.

```
docker build -t fos-games-build .
docker run --rm -v "$PWD:/a" -v "$PWD/../fos-tv/sdk:/sdk:ro" -w /a fos-games-build make SDK=/sdk
```

`engines.sh` names the exact source of every engine. Their licences are in the image under `/usr/share/doc/engines`, and their sources are attached to each release.

| File | |
| --- | --- |
| `main.c` | Loads an engine, runs the game at the pace of the TV, keeps what is saved |
| `play/` | The games of a computer: finds, pairs, shows and controls (GPL-3.0, with [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c)) |
| `libretro.h` | The interface of the engines, by the [libretro](https://www.libretro.com) team (MIT) |
| `engines.sh` | Fetches and builds the engines |
| `covers.py`, `covers.txt` | The names of the pictures, and what makes that list |
| `bundle.py` | Collects the system of the app |
| `own-*.shot` | The first scenes of the two free games, in the form of a kept moment |

## Not tested yet

Real controllers, commercial games, and *My Devices* with a real gaming computer. It was tested on a Raspberry Pi 4 with a simulated controller, small test programs for each console, and Sunshine in a container.

## Licence

The code of this repository is under the [MIT licence](LICENSE), except `play/`, which is under the [GPL-3.0](play/LICENSE) because it is linked with moonlight-common-c. Each engine is a separate file with a licence of its own, see the table above. Mr.Boom is under the MIT licence, 2048 is in the public domain. The names of consoles are trademarks of their owners, who have nothing to do with this project.
