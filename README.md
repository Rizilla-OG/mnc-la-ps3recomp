<h1><img src="docs/banner.png" alt="mnc-la-ps3recomp"></h1>

<sub>Temporary logo for now.</sub>

**The PS3 version of Midnight Club: Los Angeles, as a native Linux program.**

This isn't an emulator. The game's PS3 program is translated into C++ once, on your own machine and from your own copy, and then
built into a normal Linux program that draws with Vulkan. A growing part of that translated code has already been replaced with
code we wrote ourselves, which is where most of the speed and all of the new options come from.

There are no game files in here, and there never will be. You need your own copy of the game.

**Want to talk about it or ask something?** Come and join us [on Discord](https://discord.gg/rqu2KRssBP).

## Please read this first

**This is a young project.** You can start it, drive around the city, race, watch the cutscenes and save your career, but you
will find bugs. Telling us about them is the most useful thing you can do right now.

**The PS3 version is a heavy one.** The PS3 did much of its work on small helper processors called SPUs, and this game keeps them
very busy. All of that has to be done by your CPU now, on top of the game itself. The Xbox 360 version is much easier to bring to
a PC, and it needs a lot less hardware for the same picture.

**Do you own the Xbox 360 version?** Then have a look at [LARecomp](https://github.com/mzzvxm/LARecomp) first. It's a separate
project by other people, it runs on Windows as well as Linux, and it will most likely run better on your machine than this one.

## What you need

| | |
|---|---|
| Game | Your own copy of Midnight Club: Los Angeles **Complete Edition** for PS3 (BLUS30442), as a folder with `PS3_GAME` in it. Other releases won't work: the port is made for this exact program. |
| Firmware | The official PS3 firmware, installed in [RPCS3](https://rpcs3.net). The game needs a file from it for its music and speech. RPCS3 also decrypts the game's program for you. |
| System | 64-bit Linux with a recent Vulkan driver. |
| CPU | One with AVX2, so Intel Haswell, AMD Zen or anything newer. More and faster cores help a lot. |
| Graphics card | Any with good Vulkan support. We've only been able to test on AMD so far. |
| Memory | 8 GB to play. 16 GB or more is a good idea for the build. |
| Disk space | About 2 GB for the build, which you can delete afterwards, and about 8 GB for the game and what it copies. |

For reference: on a Ryzen 9 5900X with a Radeon RX 6750 XT, our test race runs at somewhere between 200 and 300 fps at 720p. A Steam Deck gets
about 60 fps at 720p with FSR set to performance, measured with a build that had a [profile](#squeezing-out-a-bit-more). Those are the only two
machines we have numbers for. If you try it on something else, we'd love to hear how it goes.

## Installing

```sh
git clone https://github.com/Rizilla-OG/mnc-la-ps3recomp.git
cd mnc-la-ps3recomp
./install.sh /path/to/your/game
```

`/path/to/your/game` is the folder that has `PS3_GAME` in it. If you'd rather not type a path, put your `PS3_GAME` folder into a
folder called `game` inside this one, and run `./install.sh` without anything behind it.

The script does the rest:

1. It checks that all the tools it needs are installed. If something is missing, it tells you what, and the command that gets it on
   Arch, Fedora, Debian and Ubuntu.
2. It checks that your copy is complete and the right version, and has RPCS3 decrypt the game's program.
3. It translates that program to C++. This takes a minute or two.
4. It builds everything. That takes about two minutes on our 12-core PC, and maybe ten to twenty on a small machine.
5. It installs the game for your user, with an entry in your applications menu. It never needs root.

After that, the game is in your applications menu. It opens a small [launcher](#the-launcher), where you can look through the settings
before you press Play. In a terminal, `mnc-la-ps3recomp` starts the game right away, if `~/.local/bin` is in your path. The first start
takes a little longer, because the game copies 1.9 GB to its "hard disk" just like it did on the console.

`./install.sh --help` lists all of its options, and `./install.sh --check` only checks whether you have everything. After an update,
`git pull` and `./install.sh` are enough, because it remembers where your game is. If you want to do it by hand or know what happens
in detail, the wiki has a page on [building](https://github.com/Rizilla-OG/mnc-la-ps3recomp/wiki/Building-from-a-Dump).

### Squeezing out a bit more

```sh
./install.sh --profile
```

This one is optional. The compiler can do a better job when it knows which code runs all the time, and only real driving can tell it. So the script
builds a slower version first and starts it. You drive one race and cruise around for a few minutes, then quit, and it builds the game again with
what it has learned.

Don't expect wonders. In our last test races the gain was anywhere from nothing to 18 percent, and two runs of the very same build can differ by
about as much. If the game runs fine for you already, you can skip this.

You only have to do it once: later builds use your profile again. You need Clang 20 or newer for this. Please keep the profile to
yourself, because it has names and counts of the game's own functions in it.

## Where everything goes

The game lives in `~/.local/share/mnc-la-ps3recomp`:

| | |
|---|---|
| `game/` | Your copy of the game, with `PS3_GAME` inside. The installer makes a link to your folder, so don't move or delete the original. With `--copy` it makes a real copy instead. |
| `EBOOT.elf` | The game's decrypted program. The installer puts it here. |
| `dev_flash/` | The firmware's sound files. The installer puts these here too. |
| `saves/` | Your saves and trophies. This is the folder to back up. |
| `hdd0/`, `hdd1/` | The console's hard disk. The game fills it by itself, and you can delete it at any time. |
| `logs/` | One log for each of the last ten starts. |

Your settings are in `~/.config/mnc-la-ps3recomp`. If you want the game somewhere else, use `./install.sh --data /some/folder`.

## The AppImage

`./install.sh --appimage` also packs the game into a single file that runs on your other Linux machines, a Steam Deck for example.
You'll find it at `build/Midnight_Club_LA-x86_64.AppImage`. Put it into a folder together with the game's files, like this:

```
Midnight Club/
├── Midnight_Club_LA-x86_64.AppImage
├── game/
│   └── PS3_GAME/
├── EBOOT.elf
└── dev_flash/
```

`EBOOT.elf` and `dev_flash` come from `~/.local/share/mnc-la-ps3recomp` on the machine you built it on. Then start the AppImage. On a
Steam Deck you can add it to Steam as a non-Steam game. If you want to see the launcher first, put `--launcher` behind it, which goes
into the launch options in Steam.

**Why isn't there an AppImage to download?** Because a finished build has the translated game inside, so giving you one would be the
same as giving you the game. That goes for yours too: please keep it to your own machines.

## What's new compared to the PS3

If you leave everything alone, the game looks and plays like it did on the PS3, only with a higher frame rate. All of this is there when
you want it:

- Any frame rate your machine can do, at the right game speed
- Resolutions up to 4K, finer shadows and reflections, a far city that isn't blurred, anti-aliasing and sharper textures
- FSR 3.1 for slower graphics cards
- 16:10, ultrawide and 4:3 pictures, and the HUD in the corners or where it used to be
- Your choice of weather, time of day and traffic
- A repair that also takes the scratches off your car. This one is on from the start.
- A list of your trophies, and a notice when you get a new one
- The LAN mode that was hidden in the PS3 version
- Our own online play, with accounts, friends, invitations and voice chat
- An EXIT GAME entry, and a game that pauses when you switch to another window

## The launcher

![The launcher's graphics page](docs/launcher.png)

The entry in your applications menu opens it, and so does `mnc-la-ps3recomp --launcher`. You can go through everything that's in the
pause menu, and also choose your graphics card, the language, and a server or LAN play. It works with a mouse, a keyboard or a gamepad.
What you pick is saved at once, into the same files that are described below.

**Troubleshooting** turns our own fast paths off one at a time, which is a good way to find out where a glitch comes from. **Folders and
reset** opens your saves and the newest log, and puts all settings back if something went wrong.

If you'd rather go straight into the game, right-click the menu entry and pick "Play without the launcher".

## Options

Most of what you'll want to change is also in the game's own pause menu, under SETTINGS:

- **GRAPHICS** has quality presets (PS3, PS4, PS5 and PCMR), resolution from 720p to 4K, shadows, reflections, how sharp the
  distance is, anti-aliasing, FSR 3.1 upscaling and texture filtering.
- **DISPLAY**, which you'll find inside GRAPHICS, has fullscreen, the shape of the picture (16:9, 16:10, 21:9, 32:9 and 4:3), where the
  HUD sits, VSync, a frame rate limit, and whether the game pauses when you switch to another window.
- **WORLD** has the weather, the time of day, and how much traffic is on the road.
- **TROPHIES** lists the game's trophies and shows which ones you have.
- **ONLINE ACCOUNT** is for playing online. More about that below.

Then there are launch options, for things that have to be set before the game starts. The launcher has the useful ones. You can also put
them into `~/.config/mnc-la-ps3recomp/launch.cfg` yourself to use them every time, or behind the command to try one once:

```sh
mnc-la-ps3recomp PS3RECOMP_FULLSCREEN=1 MNC_TRAFFIC=200
```

These are the ones most people will care about:

| Option | What it does |
|---|---|
| `PS3RECOMP_FULLSCREEN=1` | Starts in fullscreen. F11 switches while you play. |
| `PS3RECOMP_VK_DEVICE=1` | Uses the second graphics card. The log lists them with their numbers, starting at 0. |
| `PS3RECOMP_UPSCALING=3` | FSR 3.1 in performance mode, which helps a lot on slow graphics cards. |
| `PS3RECOMP_FPS_LIMIT=60` | Limits the frame rate. |
| `PS3_LANG=fr` | The language of the game. Normally it's the one of your system. |
| `PAD_NO_KEYBOARD=1` | Turns the keyboard controls off. |

The full list, with every setting of the menu and what its values mean, is in [docs/OPTIONS.md](docs/OPTIONS.md).

## Controls

Use a gamepad. Any that SDL knows will do, and it works the way it did on the PS3. With the game's default controls that means the right
stick is your gas and brake: push it forward to accelerate.

The keyboard is only good for the menus so far. There's no key for the right stick, so you can't really drive with it yet.

| Key | Button | Key | Button |
|---|---|---|---|
| Arrow keys | D-pad and left stick | Q, W | L1, R1 |
| Z | Cross | 1, 2 | L2, R2 |
| X | Circle | Enter | Start |
| A | Square | Tab | Select |
| S | Triangle | V | Talk, when you play online |

F11 or Alt+Enter switches fullscreen, and Shift+Esc quits. There's also EXIT GAME in the pause menu.

## Playing online

The original servers are long gone, so we wrote our own. Accounts, match lists, races, leaderboards, voice chat, friends and
invitations all work in our tests, on two machines so far. **There is no public server yet**, though. The part that connects to a
server is in this repository, the server itself isn't.

You can already play over a local network without any server. The game has a LAN page that was hidden on the PS3, and the port brings it
back. How to use it, and how to set a server once there is one, is in [docs/OPTIONS.md](docs/OPTIONS.md#online). As long as you haven't
set a server or turned LAN play on, the game doesn't use the network at all.

## What works, and what needs work

Working:

- The whole way from the first logo into the career: free roam, races, cutscenes, music, speech and saving
- The right speed at any frame rate
- Car damage, including dents and scratches
- Trophies, with a notice when you get one
- Widescreen and ultrawide, with the HUD in the middle or at the edges
- Playing over a local network, with up to four copies of the game so far
- The launcher, and all of the settings in the pause menu

Needs work:

- Entering a race can stutter for a moment, and very busy races drop well below the average frame rate.
- The sound can still crackle when a lot is going on, mostly on CPUs with few cores.
- Shadow edges have a visible dither pattern.
- Some small things may still go by frames instead of by time. The camera probably turns a bit faster at very high frame rates, for example.
- Large parts of the career haven't been played through on the port yet.
- Online races with more than four players, or over a bad connection, are barely tested.
- We've only tested on AMD graphics and on Arch-based systems. Nvidia, Intel and other distributions are untested.

Still to come:

- A public server
- Skipping cutscenes, and watching them again whenever you like
- Driving with the keyboard
- More cars on the road at once than the PS3's limit of 98
- Ambient occlusion, HDR and volumetric light, and later ray traced shadows and reflections
- Frame generation, and other upscalers besides FSR
- Replacing the rest of the translated code with our own, one system at a time
- Support for mods, in the long run
- A PS5 homebrew version, once the PC version is in good shape

## Why the sound was such a fight

If you're wondering why sound gets its own section: it has cost us more time than almost anything else in this port.

On the PS3, all of the game's sound goes through a mixer from Sony that runs on one of those SPU helper processors. It isn't one
program, either. While you play, it keeps loading more code into itself: an MP3 decoder for the music and speech, a reverb, and
several kinds of filters. For every engine, tire, siren and voice it reads the samples at the right pitch, sends them through those
effects and adds them all up. It has to be done with each block of sound before the last one has finished playing, because the
moment it's late, you hear a gap.

When we first got sound out of the port, only about one block in seven had anything in it, and the rest was silence. The mixer kept
a whole core of a fast desktop CPU busy and still got less than half of the sound done in time. It also held up the rest of the
game: the main thread often had to wait for the sound engine, so bad sound meant a bad frame rate too.

There wasn't one big fix. We taught the translator about the way the SPU rounds its numbers, so the CPU could do that math directly.
We changed when the game and its sound engine wait for each other. After that we replaced the slowest parts with our own code, one
at a time, and checked each of them against the original until the results were the same. The MP3 decoder came first, then the
filters, the reverb, and the part that reads and mixes the voices.

It's in good shape now, but it's still one of the busiest parts of the game, and you'll notice that most on machines with few cores.
If you hear crackling, please report it and tell us what CPU you have.

## Reporting a bug

Please open an [issue](https://github.com/Rizilla-OG/mnc-la-ps3recomp/issues) and tell us:

1. What you were doing, and what happened instead of what you expected
2. Your CPU, graphics card, driver version and distribution
3. The settings you changed in the pause menu or in `launch.cfg`
4. The log of that start, from `~/.local/share/mnc-la-ps3recomp/logs`, and a screenshot if it's something you can see. The launcher opens
   the newest log for you, under Folders and reset.

If the game hangs, run this **while it's still hanging**, then add the file it makes:

```sh
echo dump > ~/.local/share/mnc-la-ps3recomp/logs/threads.txt     # makes threads.txt.out next to it
```

Not sure if it's a bug? Ask [on Discord](https://discord.gg/rqu2KRssBP) first. An issue is still the best place for the report itself, because it doesn't get
lost in the chat.

Logs have the paths of your folders in them, so your user name may be in there. Please don't attach any files from the game, your
firmware or your keys. We can't use them, and we'd have to delete the issue.

## Questions you might have

**Can you send me the game, or a build that's ready to run?** No, see [the AppImage](#the-appimage).

**Is there a Windows version?** Not yet. Nothing about the project rules it out, but Linux comes first.

**Will my saves survive an update?** Yes, updates don't touch them. It's still a good idea to keep a copy of the `saves` folder.

**Can I use a save from RPCS3 or from my console?** We haven't tried that yet. One from RPCS3 should work: copy the save's folder from RPCS3's
`dev_hdd0/home/00000001/savedata` to the same place in our `saves/dev_hdd0`. A console encrypts its saves, so you'd have to decrypt yours
first. [Apollo Save Tool](https://github.com/bucanero/apollo-ps3) can do that, and the RPCS3 forum has
[a guide](https://forums.rpcs3.net/thread-204696.html) for doing it inside RPCS3, without a modded console. Either way, keep a copy of the save
you have now.

**How do I uninstall it?** Delete `~/.local/share/mnc-la-ps3recomp` (your saves are in there!), `~/.config/mnc-la-ps3recomp`,
`~/.cache/mnc-la-ps3recomp`, `~/.local/bin/mnc-la-ps3recomp` and `~/.local/share/applications/mnc-la-ps3recomp.desktop`.

**Can I help?** Yes, please. Good bug reports are worth a lot right now, especially from hardware we don't have. If you want to write
code, have a look at the [wiki](https://github.com/Rizilla-OG/mnc-la-ps3recomp/wiki) first. It has everything we've found out about how
the game works inside. Please open an issue before starting on something big, so that nobody does the same work twice.

## What's in here

| | |
|---|---|
| `install.sh`, `packaging/` | The installer, the start script and the AppImage |
| `launcher/` | The window with the settings |
| `port/` | Our own code for this game: the fast paths, the fixes, the pause menu pages, online play |
| `tools/` | Turns your copy of the game into the C++ that gets built |
| `ps3recomp/` | The translator and the runtime that stands in for the PS3. It's our version of [ps3recomp](https://github.com/sp00nznet/ps3recomp). |
| `docs/` | The list of options |

## Thanks to

- [ps3recomp](https://github.com/sp00nznet/ps3recomp) by sp00nznet and contributors, the translator and runtime that this port is built on
- [LARecomp](https://github.com/mzzvxm/LARecomp), the port of the Xbox 360 version, for showing that this game can be brought to the PC.
  We don't use any code from it.
- [RPCS3](https://rpcs3.net), for years of work on understanding the PS3

## License

Our own code is under the GNU General Public License, version 2 or any later version, see [LICENSE](LICENSE). What's in `ps3recomp/` is
under the MIT license. [THIRD_PARTY.md](THIRD_PARTY.md) lists everything that comes from others.

This project has nothing to do with Rockstar Games, Take-Two Interactive or Sony, and none of them have approved it. All trademarks
belong to their owners.
