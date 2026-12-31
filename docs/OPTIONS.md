# Options

There are two kinds. The settings in the **pause menu** can be changed while you play, and the game remembers them. **Launch options** have to
be there when the game starts.

- [How to set launch options](#how-to-set-launch-options)
- [Pause menu settings](#pause-menu-settings)
- [Launch options](#launch-options): [start and hardware](#start-and-hardware), [game](#game), [online](#online), [files](#files)
- [If something looks wrong or runs badly](#if-something-looks-wrong-or-runs-badly)

## How to set launch options

The easiest way is the launcher: start the game from your applications menu, or with `mnc-la-ps3recomp --launcher`. It has the pause menu's
settings and the launch options that most people need, and **More options** takes any other one from this page.

If you'd rather do it by hand: they all look like `NAME=value`, and there are three places for them.

1. **For every start:** a line in `~/.config/mnc-la-ps3recomp/launch.cfg`. The file is made on the first start, with a few common options in it
   that you only have to uncomment by taking the `#` away.
2. **For one start:** behind the command, for example `mnc-la-ps3recomp PS3RECOMP_FULLSCREEN=1`. It works the same way with the AppImage.
3. **In Steam:** in the launch options of the shortcut, for example `PS3RECOMP_FULLSCREEN=1 MNC_TRAFFIC=200`.

The command line wins over the file, and the file wins over the pause menu.

The start script has four options of its own: `--launcher` opens the launcher first, `--data <folder>` uses another folder for the game and your saves, `--log` shows the log in the
terminal while you play, and `--help` explains all this briefly.

## Pause menu settings

You'll find these in the pause menu under SETTINGS. They're kept in `~/.config/mnc-la-ps3recomp/graphics.cfg`, one per line, like
`resolution 200`. If you ever get stuck with a setting that doesn't work on your screen, delete that file and everything is back to
normal. Each setting also works as a launch option, with the name and the values in the last two columns.

### GRAPHICS

| Setting | What it does | Launch option | Values |
|---|---|---|---|
| QUALITY | Sets resolution, shadows, reflections, distance, anti-aliasing and texture filter together. PS3 looks like the console, PCMR has everything at its highest. | | |
| RESOLUTION | The size the game is drawn at: 720P, 1080P, 1440P or 2160P. This costs graphics card time, and hardly any CPU. | `PS3RECOMP_RES_SCALE` | `100`, `150`, `200`, `300` (percent of 720P) |
| SHADOWS | How fine shadows are. | `PS3RECOMP_SHADOW_SCALE` | `1` to `4` |
| REFLECTIONS | How fine reflections are. | `PS3RECOMP_REFLECTION_SCALE` | `1` to `4` |
| DISTANCE | How sharp the far city is. The game blurs it on purpose, with a small picture that looks coarse at high resolutions. PS3 leaves that as it is, PS4 and PS5 make the small picture finer (up to 2 and 3 times, but never finer than RESOLUTION allows, so at 720P they change nothing), and PCMR takes the blur away while you drive. Smoke gets finer too, which costs some graphics card time. | `MNC_DISTANCE` | `1` to `4` |
| ANTI-ALIASING | Smooths edges. SMAA is the better one, FXAA the cheaper one. It has no effect while FSR 3 is on, which does this itself. | `PS3RECOMP_ANTIALIAS` | `0` off, `1` FXAA, `2` SMAA |
| UPSCALING | Draws the game smaller and scales it up to the RESOLUTION. FSR 3 QUALITY and PERFORMANCE save more and more graphics card time, NATIVE only smooths. FAST is our own simple scaler for very slow graphics cards. | `PS3RECOMP_UPSCALING` | `0` off, `1` native, `2` quality, `3` performance, `4` fast |
| TEXTURE FILTER | Keeps roads and walls sharp in the distance. | `PS3RECOMP_ANISOTROPY` | `1`, `4`, `8`, `16` |

### DISPLAY

| Setting | What it does | Launch option | Values |
|---|---|---|---|
| FULLSCREEN | F11 and Alt+Enter do the same. | `PS3RECOMP_FULLSCREEN` | `0`, `1` |
| ASPECT | The shape of the picture. AUTO follows your window or screen. | `MNC_ASPECT` | `0` auto, `1` 16:9, `2` 16:10, `3` 21:9, `4` 32:9, `5` 4:3 |
| HUD | Keeps map and speedometer where the PS3 had them, or moves them to the corners. | `MNC_HUD_PLACE` | `0` center, `1` edges |
| HUD RATE | How often the HUD moves. 30 is what the PS3 did, and EVERY FRAME is smoothest but costs some speed. | `MNC_HUD_HZ` | `30`, `60`, `0` every frame |
| VSYNC | Stops tearing. | `PS3RECOMP_VSYNC` | `0`, `1` |
| FPS LIMIT | Keeps the machine cooler and quieter. | `PS3RECOMP_FPS_LIMIT` | `0` none, or a number |
| PAUSE ON FOCUS LOSS | Pauses when you switch to another window. | `MNC_FOCUS_PAUSE` | `0`, `1` |

### WORLD

| Setting | What it does | Launch option | Values |
|---|---|---|---|
| WEATHER | AUTO leaves it to the game. | `MNC_WEATHER` | `0` auto, `1` clear, `2` cloudy, `3` stormy, `4` foggy |
| TIME | Stops the clock at a time of day. AUTO leaves it to the game. | `MNC_TIME_OF_DAY` | minutes since midnight, so `720` is noon. `0` is auto |
| TRAFFIC | How many cars and people are around, in percent of the normal amount. More of them cost CPU time. | `MNC_TRAFFIC` | `0`, `50`, `100`, `150`, `200`, `300` |

### ONLINE ACCOUNT, VOICE CHAT

| Setting | What it does | Launch option | Values |
|---|---|---|---|
| VOICE CHAT | Lets you talk, and hear the others. | `MNC_VOICE_CHAT` | `0`, `1` |
| PUSH TO TALK | You're only heard while you hold the button. When it's off, you're heard whenever you speak. | `MNC_PUSH_TO_TALK` | `0`, `1` |
| TALK | The button for it. The V key always works too. | `MNC_TALK_BUTTON` | `0` D-pad down, `1` L3, `2` R3, `3` L1, `4` R1, `5` Select, `6` only the key |
| VOICE VOLUME | How loud the others are, in percent. | `MNC_VOICE_VOLUME` | `25` to `200` |

## Launch options

### Start and hardware

| Option | What it does | Without it |
|---|---|---|
| `PS3RECOMP_VK_DEVICE=<number>` | Which graphics card to use. The log lists them at the start: `device 0: ...`, `device 1: ...` | the fastest kind it finds |
| `PAD_NO_KEYBOARD=1` | Turns the keyboard controls off. | on, when no gamepad is there |
| `PS3RECOMP_VK_FPS=0` | Doesn't write the frame rate into the log. | once a second |
| `PS3_TITLE=<text>` | The window's title. | `mnc-la-ps3recomp` |
| `PS3_MUTE=1` | No sound. | sound |
| `SDL_VIDEODRIVER=x11` or `wayland` | Which of the two the window uses, if one gives you trouble. | SDL decides |
| `SDL_AUDIODRIVER=pipewire`, `pulseaudio` or `alsa` | The same for sound. | SDL decides |

### Game

| Option | What it does | Without it |
|---|---|---|
| `PS3_LANG=<language>` | The language the console is set to: `en`, `en-gb`, `fr`, `de`, `it`, `es` and others. What you get depends on the languages your copy has. | your system's language, or English |
| `MNC_FULL_REPAIR=0` | A quick repair leaves the scratches on the car, as in the original game. | repairs everything |
| `MNC_TROPHY_SECONDS=<n>` | How long the notice of a new trophy stays. `0` turns it off. | 5 seconds |
| `MNC_GRAPHICS_MENU=0` | The pause menu as it was, without our pages. | our pages |

### Online

Without these, the game doesn't use the network.

**Over the local network,** no server is needed. Start the game on each machine with the first two options, then look for LAN PLAY in the pause
menu under MODES. If the machines don't find each other, your firewall has to let UDP port 11111 through.

| Option | What it does |
|---|---|
| `PS3_NET_ONLINE=1` | Turns the network on. |
| `PS3_NP_ONLINE_ID=<name>` | Your name in the game, up to 16 letters and digits. Everybody needs a different one. |
| `MNC_LAN_MENU=0` | Hides the LAN page. |

**Over the internet,** you need a server. **There is no public one yet.** Once there is, its address goes into
`~/.config/mnc-la-ps3recomp/online.cfg`:

```
server 203.0.113.10
port 36200
key 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
```

These are made-up values. `key` is the fingerprint of the server's key, 64 characters long, and whoever runs the server will tell you. It makes
sure that you're talking to the real server: the connection is encrypted, and the game refuses any server with another key. After that you make
an account in the pause menu under SETTINGS, ONLINE ACCOUNT. `MNC_ONLINE_SERVER=<address>:<port>` and `MNC_ONLINE_KEY=<key>` do the same as the
file.

### Files

The start script sets all of these, so you only need them if you start the program without it.

| Option | What it is |
|---|---|
| `PS3_VFS_ROOT` | The folder that has `PS3_GAME` in it |
| `PS3_DEV_FLASH` | The firmware's folder |
| `PS3_HDD0_ROOT`, `PS3_HDD1_ROOT` | The console's hard disk |
| `PS3_GAMEDATA_ROOT` | Saves and trophies |

Translated shaders are kept in `~/.cache/mnc-la-ps3recomp`. You can delete that folder at any time; the next start is a little slower then.

## If something looks wrong or runs badly

Nearly every fast path of ours can be turned off, and then the original code of the game does the job again. The launcher has them all on its
Troubleshooting page. If one of these makes your problem
go away, **please tell us which one** in your bug report. That's half of the work of finding the cause.

| Option | Turns off |
|---|---|
| `MNC_GEOMETRY_SUBMIT=0` | Our way of starting geometry work. Try this one first for missing or broken cars, people and buildings. |
| `MNC_EDGE_CULL=0` | Our test for triangles nobody can see. For holes in things. |
| `MNC_RENDER_LOADERS=0`, `MNC_RENDER_COMMANDS=0` | Our version of the job that writes the drawing commands. For wrong colours and textures. |
| `MNC_OBJECT_VIEWS=0` | Our test for which objects are in the picture. For things that pop in and out. |
| `MNC_SHADOW_PACE=0` | Drawing far shadows less often. For shadows that jump. |
| `MNC_SHADOW_BIAS=0` | Our finer shadow offset at higher shadow settings. |
| `MNC_TRAFFIC_PACE=0` | Far traffic thinking less often. For traffic that moves oddly. |
| `MNC_COLLISION_MESH=0` | Our faster collision test. For cars falling through or getting stuck. |
| `MNC_INFLATE=0` | Our unpacking code. For things that never load. |
| `MNC_SOUND_OCCLUSION_HZ=0` | Checking less often what is between you and a sound. |
| `MNC_AUDIO_PACE=console` | Our timing of the sound engine. For crackling. |

All of them make the game slower, so don't leave them on without a reason.

There are many more variables, mostly for measuring and testing. Each one is explained at the top of the file in `port/` that uses it.
