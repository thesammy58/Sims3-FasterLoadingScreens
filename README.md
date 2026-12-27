# Faster Loading Screens

An ASI mod for The Sims 3 that stops the game's startup loading screens from pausing the *actual* loading work to play their animations, **resulting in significantly faster loading times in my own tests**. No animations are cut out, and they stay smooth while the game is busy.

This is currently still a prototype. If something looks off, see [Reporting a problem](#reporting-a-problem).

**Made with AI:** the code was written with Claude, Anthropic's AI model, which also helped with the reverse-engineering. This README is my own write-up (albeit with cleaned up formatting), as I find value in actually understanding and being able to express each step of the pipeline.

## The problem

As it turns out, many of the game's startup screens (especially, for example, Seasons and University Life) contain fun little animations that in reality pause all loading work in the background while they play.

The startup loading screens are all run through one long list of loading "steps", with 25 `StartupYield` checkpoints in between. At each checkpoint, the game starts the next bit of the loading screen (an animation, a text scroll, the progress bar) and then stops loading until that piece of animation's timer runs out.

EA probably(?) did this because the same thread does the loading and updates the UI, so it can't do both at once. While it's busy loading, the animations all stop, so pausing the loading work was the easy way to let them play.

## Results

I recorded the game starting up with and without the mod, using eight different loading screens on my PC. These were done with no packs and limited CC, timed from beginning to end (the instant the main menu appears).

| Loading screen | Without the mod | With the mod | Less time |
|---|---:|---:|---:|
| Seasons | 35.7 s | 18.1 s | 49% |
| University Life | 33.1 s | 18.3 s | 45% |
| Showtime | 31.7 s | 18.4 s | 42% |
| Pets | 33.8 s | 20.7 s | 39% |
| Late Night | 28.8 s | 18.2 s | 37% |
| Supernatural | 27.3 s | 17.8 s | 35% |
| Island Paradise | 26.0 s | 18.2 s | 30% |
| Base Game | 25.2 s | 17.8 s | 30% |
| **Average** | **30.2 s** | **18.4 s** | **39%** |

I also tested two heavier situations:

| Test | Without the mod | With the mod | Less time |
|---|---:|---:|---:|
| University Life, with every pack and many mods | 36.8 s | about 21 s | 43% |
| Seasons, with my CPU throttled to act like a slower PC | 72.3 s | 50.2 s | 31% |

In that University Life test, 15.8 of the 36.8 seconds without the mod were spent simply waiting on animations.

Not *every* pack's screen has that many animations, but this still improves ALL startup loading screens to some degree, as even each change of the lower text or thumbnails above the loading bar pause the game's background work for seconds at a time.

## How it works

- **Loading no longer waits.** Each `StartupYield` checkpoint puts its animation in a queue, and the actual loading carries on independently. This is where the time savings come from.
- **Animations run on the render thread.** They keep moving while the main thread is busy loading. This is what keeps them smooth.
- **"How fast is this PC?"** This check runs continuously during loading. It compares how quickly loading reaches each checkpoint against my own profiling metrics.
- **"How far behind are the animations?"** This check runs alongside it, and adds up the seconds of animation still in the queue.
- **Animations speed up only when they need to.** If more than about 5 seconds of animation is waiting, they speed up until they've caught up. Speed = seconds behind ÷ time allowed, and slower PCs are allowed more time. By default they never play below normal speed or above 3x, so as to avoid animation whiplash.
- **Nothing gets skipped.** If any animations are left when loading is done, they finish before the main menu is displayed.

**Slower PCs will benefit too.** The animations play at or near normal speed there, but loading still doesn't wait for them. You can see this in the heavier "stress-test" results above.

### Side effect bonuses

- If you don't normally use Smooth Patch, the animations will also run at a higher FPS. The game's default 30 ticks per second normally limits all UI animations to 30 FPS. With this mod, they're only limited by your frame rate and the occasional bit of intense work on the main thread.
- Ah, Island Paradise and its glitchy looking goodness. Instead of jankily pausing and unpausing, its continuous light rays effect plays smoothly throughout the entire loading screen.

## Install

1. Install an ASI loader if you don't have one, such as the 32-bit `wininet.dll` version of [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader).
2. Download the mod from this repo's [Releases](../../releases) page.
3. Copy `FasterLoadingScreen.asi` and `FasterLoadingScreen.ini` to `The Sims 3\Game\Bin`.

To uninstall, delete both files.

## Compatibility

What's been tested:

- The EA app & Steam versions of the game.
- Running alongside Apex Radiance, Sims 3 Mono Modder, Sims 3 Performance Patch and Sims 3 Settings Setter, with Smooth Patch both on and off.
- Reducing my maximum CPU power to 5%, and separately limiting my CPU to 4 threads at reduced power, to make sure animations still run like they would on a slower PC.
- System with an SSD and system with a slower hard disk drive.
- Extended gameplay sessions with the mod installed, to ensure nothing beyond the loading screen is affected.

The mod changes no game code (only pointers), and it finds everything by name/signature instead of fixed addresses. If something doesn't match your game version, it can fall back at multiple points: animations updated from the loading steps, then the game's own waits, then nothing at all. The log will show which one and why.

## Settings

These go under `[Settings]` in `FasterLoadingScreen.ini`. Anything missing will use the default value.

| Setting | Default | What it does |
|---|---|---|
| `Enabled` | 1 | 0 = change nothing, only measure |
| `DontWait` | 1 | 0 = keep the game's waits |
| `Smooth` | 1 | 0 = don't use the render thread |
| `CatchUp` | 5 | Animations speed up when they are more than this many seconds behind (1 to 60). Lower = faster |
| `Adapt` | 1 | Gives animations more time than `CatchUp` on slower PCs. 0 = the same on every PC |
| `MaxSpeed` | 3 | The fastest animations may ever play (1 to 10). 1 = always normal speed |
| `FrameMs` | 16 | Milliseconds between updates when the loading steps update the screen (5 to 200) |
| `Log` | 1 | Write `FasterLoadingScreen.log`, and keep the one before it |

## Does it affect the rest of the game?

No. Once the main menu appears, the mod turns itself off until the next time you launch the game. Saves, worlds and trips back to the main menu don't use it.

<details>
<summary>Technical details</summary>

- The game's drawing, UI update and script host functions get their original pointers back.
- The script functions the mod redirected still pass through it, because the script engine has copied their addresses by then. That is also why the mod can't unload itself (like other ASI mods). Each call compares one number and carries on to the original, which takes about half a nanosecond.
- If for whatever reason the game never removes the loading screen, for example because of a script error, a backup turns the mod off after the game has run normally for 30 seconds without loading anything more, or after world loading has begun as a secondary fail safe. Time spent inside a loading step doesn't count, so a slow PC doesn't set it off. The log then says `Turned off early`.

</details>

## Reporting a problem

Open an issue with `FasterLoadingScreen.log` from `Game\Bin` attached, and say what you saw and roughly when. If the game crashed and you have started it again since, the log you need is `FasterLoadingScreen.previous.log`.

The log has the timings of that launch, the mod's settings, which loading screen it was and whether another window was in front of the game. It also lists your game version, ticks per second, processor, memory, drive type, Windows version, and the file names of other ASI mods loaded from the `Game\Bin` folder. It doesn't contain any personal information.

## Build

Open `FasterLoadingScreen.slnx` in Visual Studio 2026 and build Release x86. The result is `Release\FasterLoadingScreen.asi`.
