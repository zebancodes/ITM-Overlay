# ITM-Overlay

**Give SDR games real-time HDR on your Windows HDR display without touching the game.**

ITM-Overlay captures a windowed or borderless game, expands its highlights and colors for your monitor, and shows the HDR picture right on top. 

## Runs Externally

- **Runs outside the game.** No DLL injection, no hooks, no game-memory reads, and no game-file edits.
- **Stays out of your way.** The HDR layer ignores clicks, never steals focus, and never sends input to your game.
- **Instant off switch.** Press `Ctrl+Alt+Shift+Backspace` anytime to turn HDR off immediately.

> **Playing online?** Anti-cheat policies differ between games and can change. Check a game's terms of service before using any overlay.

## What You Need

- **Windows 11**, or **Windows 10 version 2004 or later**
- An HDR display with **Windows HDR turned ON** (Settings → System → Display)
- An **SDR** game or app in **Borderless Windowed** or **Windowed** mode, with **in-game HDR, Auto HDR, and RTX HDR turned OFF**

**Not supported:** exclusive fullscreen, always-on-top windows, duplicated displays (use **Extend**), and windows stretched across two monitors. Games running as Administrator may not work.

## Quick Start

Download the latest zip from [GitHub Releases](https://github.com/zebancodes/ITM-Overlay/releases) and extract the whole folder. Keep `WGC_HDR_ITM.exe`, `shaders.hlsl`, and `presets\Default.json` together as packaged. (You can also [build from source](#building-from-source).)

1. **Launch `WGC_HDR_ITM.exe`.** Control Studio opens and loads your saved `Default` preset if you have one. HDR stays off until you start it.
2. **Pick a Display Starter** on the **Basic** tab: **Mini-LED**, **OLED**, or **Reference**.
3. **Choose your game and start.** Use `<` and `>` to find a window tagged `[HDR display]`, then click **Start HDR** — or click **Focus in 5s** and switch to your game before the countdown finishes.
4. **Set your brightness.** Click **Match** beside **Peak Brightness** to use the peak your display reports, or adjust the slider by eye.
5. **Not sure what a setting does?** Hover over any control (or tab to it) for a plain-English tip at the bottom of the window.

##  Controls

### Display 

| Starter | Best for | Dim Bright Scenes | Dim Screen Edges |
|---|---|---|---|
| **Mini-LED** | Cutting glare and bright halos | ON (`35%` floor) | ON (capped to your Normal White) |
| **OLED** | Displays where each pixel dims on its own | OFF | OFF |
| **Reference** | A clean, neutral look with no extra punch | OFF | OFF |

Starters keep your **Peak Brightness**, **Normal White**, and [UI mask](#custom-ui-mask), reset the color and highlight sliders to that look, and turn on sharpening and gradient smoothing. If a UI mask is selected, **Mini-LED** also keeps the **Limit** you set for it.

### Presets & Undo

- Use `<` / `>` to browse presets and **Load** to apply one.
- **Save** (or **Save\*** when you have unsaved edits) updates the *active* preset, even while you're browsing another one; **Save As** saves under a new name and asks before replacing an existing preset.
- **Defaults** returns to factory settings, including no UI mask, without touching your saved presets or PNGs. Only the preset named `Default` loads automatically at launch.
- Saving `Default` writes your own private copy (`presets\Default.local.json`). The shipped `Default.json` is never changed; delete your copy to go back to it.
- **Undo** is on the **Basic** tab beside Display Starters. It steps back one change after a Starter, **Defaults**, **Load**, or a Peak **Match** until you save.

### Brightness

Screen brightness is measured in **nits** (the standard unit for display brightness). Above the **Peak Brightness** slider, **Reported** shows what your monitor claims through Windows, and **Effective** shows the real peak the app will use.

- **Match** copies the reported peak to your slider if it falls between `400` and `4000` nits.
- Within `400–4000` nits, output stays at or below your display's reported peak. Values below `400` clamp to `400` nits; missing values or anything over `4000` let your slider run freely up to `4000` nits.
- **Generic number like `1499`?** That can be a placeholder. On Windows 11, run Microsoft's free **Windows HDR Calibration** app, then click **Match** again — or set it from your display's specs. Recalibrating updates live without a restart.
- *Slider tips:* start dragging on the track, hold **Shift** for fine steps, and press **Escape** while dragging to cancel (if lowering **Peak Brightness** also lowered **Limit**, both restore together).

### Status & Main Buttons

- **HDR Active** (on screen), **Starting** (preparing frames), **Paused** (hidden by you — click **Resume**), **Waiting** (paused while a menu or another window is in the way — returns automatically), **Blocked** (check the message below the buttons), **Stopped** (off).
- **Pause / Resume** hides or shows HDR without letting go of your game. **Stop** turns it off completely. Closing Control Studio exits the app — minimize it to keep playing.
- **Screenshot** saves an HDR image. **Options v** beside it opens quick screenshot choices everywhere except **Advanced → Output & Shots**, where those settings are already on screen.

### Advanced Tab

| Page | What you can tune |
|---|---|
| **Tone & Color** | Contrast, the [highlight curve](#hdr-highlight-curve), how much full-screen bright scenes dim down, and color richness. |
| **Filters** | Sharpening and smooth color blends. Lower **Grain Tolerance** keeps film grain intact; higher smooths through it. **Animate Pattern** refreshes the smoothing and subtle-grain patterns each frame so they stay invisible. |
| **UI & Edges** | Your own [UI mask](#custom-ui-mask), made for you by [Learn HUD](#learn-hud) or by hand, the dimmed screen edges (how soft and wide they are), and the **Limit** (max brightness) they share. |
| **Analysis** | Split-screen SDR/HDR preview, inspection views, and live brightness and color meters. |
| **Output & Shots** | **Output Dither (10-bit)** (subtle grain for smooth dark fades), **Frame Pacing**, and screenshot settings. |
| **Diagnostics** | **Bypass HDR Conversion**, **Check Capture Path** (click **Stop** first), **Retry Shortcuts**, and live status details. |

### HDR Highlight Curve

**Advanced → Tone & Color → HDR Highlight Curve** decides how the SDR picture is stretched into HDR. Each curve keeps its own sliders, so you can switch back and forth without losing your settings; sliders that belong to another curve are grayed out.

| Curve | What it looks like | Its sliders |
|---|---|---|
| **PQ Quartic** (default) | Keeps darker tones and midtones as the game made them and lifts highlights. The natural choice for most games. | **Boost Start**, **Colored Light Pop** |
| **Classic** | Also brightens upper midtones, for a brighter picture overall. | **Classic Shape**, **Colored Light Pop** |
| **RenoFX ITM** | The punchiest: starts sooner and makes colored lights such as fire, neon, and spells brighter and richer. | **RenoFX Start**, **RenoFX Ramp**, **RenoFX Color Boost** |

With **RenoFX ITM**, **Color Range** also affects how bright pure colors get: **Standard (sRGB)** holds them back the most, **Wide (BT.2020)** the least. If the picture feels too bright, raise **RenoFX Start**.

Display Starters and **Defaults** go back to **PQ Quartic**.

### Custom UI Mask

Bright menus, health bars, and chat boxes can glare or cause halos anywhere on screen, not just at the edges. A UI mask is a PNG picture that marks those spots so only they are held to a comfortable brightness.

#### Learn HUD

The easy way: the app watches what stays put on screen while you look around, and makes the mask for you.

1. Start HDR on your game and open everything you want covered: action bars, minimap, chat, quest list, party frames.
2. Open **Advanced → UI & Edges** and click **Learn HUD**.
3. Click back into your game. After a short countdown, **look left, right, up, and down** for about 5 seconds. Use wide, steady sweeps in both directions: small wobbles can make a sharp horizon look like part of the HUD, and walking straight ahead isn't enough. In third-person games, swing the camera around your character. A place with plenty of scenery works better than a plain wall, a dark cave, or open sky.
4. When the HUD turns cyan, go back to **UI & Edges** to check the result. **Click an area to remove it**, such as your character or a weapon that stays in the middle of the screen. Click again to bring it back. (Keyboard: **Tab** to the picture, **Left** / **Right** to choose, **Space** to switch.)
5. Click **Save Mask** and wait a moment for it to finish. It is saved as `learned_hud_01.png` (then `02`, `03`, and so on) in the `masks` folder and used right away. Existing PNGs are never replaced. To keep using it next time, click **Save** to store it in your preset.

**Something missing?** Show it on screen (target a monster, join a raid, open your bags), click **Add to Mask**, and look around again. New areas are added, and everything already covered stays covered.

- **What it can't do:** nameplates, floating combat text, and markers that move through the 3D world aren't covered. A mask stays in one place, and those don't. Lower **Peak Brightness** or use the game's own nameplate settings for them. Windows that were closed while learning aren't covered either.
- **Nothing changes until you save.** Before that, **Cancel** brings back the mask you had, **Retry** records again, and clean screenshots never show the cyan preview.
- **"Not enough camera movement"** or **"Only sideways camera movement was seen"** means it couldn't tell the HUD from the scenery. Turn the camera further, in both directions.
- It stops by itself if you stop HDR, switch games, or resize the window. Stopping HDR while a save is in progress leaves it running; keep the app open until saving finishes, and if it succeeds, the new mask is selected. It records only while you use it and adds no work during normal play.

#### Make One by Hand

1. Take a screenshot of the game at the resolution you play in, and paint over it in any image editor: **white** where the UI should be limited, **black** everywhere else. Gray limits partly, so soft gray borders blend in nicely.
2. Save it as a PNG in the `masks` folder next to the app.
3. Open **Advanced → UI & Edges**, click **Refresh**, and use `<` or `>` to pick it. It applies right away. **None** turns it off.
4. Turn on **Mask Overlay** to check the fit: cyan shows where the PNG applies. Turn it off when you're done.
5. Set **Limit (nits)**, or click **Match** to use your Normal White.

Good to know:

- **Dark areas never change.** The mask only limits bright pixels, with the same smooth roll-off as **Dim Screen Edges**. The two work separately and share one **Limit**; where they overlap, the stronger one counts.
- **Invert Mask** swaps black and white, for pictures where black marks the UI.
- **Transparency counts as black.** For a mask you plan to invert, use a picture without transparency.
- **The picture is stretched to fill the game window.** Use the same shape (such as 16:9), UI size, and layout as your game, and make or learn a new mask if you move UI around.
- **File rules:** names use up to 48 plain letters, numbers, spaces, `_`, or `-`, followed by `.png`. No spaces at the start or end, and no names Windows reserves (`CON`, `NUL`, and so on). Up to 32 MB and 8192 pixels per side. Animated PNGs, shortcuts, and links are refused. The list shows the first 256 files.
- **Edited the picture?** Click **Refresh**. If a file is missing or damaged, HDR simply continues without the mask and the page tells you why.
- **With one monitor,** the overlay is hidden while you're in the settings window. Click your game to see the result.

## Keyboard Shortcuts

| Shortcut | Action |
|---|---|
| `Ctrl+Alt+Shift+O` | Pause or resume HDR |
| `Ctrl+Alt+Shift+B` | Compare SDR and HDR side by side |
| `Ctrl+Alt+Shift+S` | Take an HDR screenshot |
| `Ctrl+Alt+Shift+A` | Show or hide the live HDR meters |
| `Ctrl+Alt+Shift+Backspace` | **Emergency Stop:** turn HDR off immediately |

**Emergency Stop must be free or HDR won't start.** If another app already uses it, close that app and click **Retry Shortcuts** in **Advanced → Diagnostics**.

## Discord-Ready HDR Screenshots

Screenshots are saved as HDR PNGs in `screenshots\` next to the app and never overwrite older shots.

- **Shot Mode:** `After HDR` saves one HDR image, `Before + After` saves two separate files, and `Side-by-Side` combines both into one wide image.
- **Shot Size:** `Compact (<10 MB)` is ready for Discord and may resize slightly to fit; `Lossless (16-bit)` keeps full resolution.
- **Include Preview & Meters:** Leave this OFF for a clean shot even when meters, preview views, or **Mask Overlay** are showing. The dimming itself is part of the HDR picture and stays in.

## Troubleshooting

### Common App Messages

| Message | What to do |
|---|---|
| `"Click your game window to view HDR..."` | Normal on one monitor. Click your game and HDR returns. |
| `"Hidden while Windows menus are open..."` / `"Another window is covering the game."` | Close the menu, widget, or other overlay and return to your game. |
| `"Driver HDR is active..."` / `"Input looks like HDR or invalid pixels..."` | Turn off RTX HDR, Auto HDR, and in-game HDR for the game, then click **Retry**. |
| `"Driver HDR check stopped..."` | Confirm RTX HDR is off, then click **Resume SDR**. |
| `"HDR conversion is turned off in Advanced -> Diagnostics."` | Turn off **Bypass HDR Conversion**. |
| `"Emergency Stop shortcut ... unavailable"` | Close the app using that shortcut, then click **Retry Shortcuts** in **Advanced → Diagnostics**. |

### Quick Answers

- **Start HDR or Match is grayed out:** Turn on Windows HDR for your game's monitor, click **Refresh**, and pick a window marked `[HDR display]`. If **Match** stays gray, your monitor isn't reporting a usable peak — run **Windows HDR Calibration** or set the slider by eye.
- **Game isn't listed or won't start:** Make sure it isn't minimized, switch to Borderless Windowed or Windowed mode, turn off any "always on top" option, and try running the game without Administrator rights.
- **Will it always catch other HDR features left on?** No. It catches many cases, but dark HDR scenes can look like SDR and RTX HDR detection isn't available on every system — turn other HDR options off yourself.
- **Yellow border around the game:** Windows can draw a capture border. The app asks Windows to hide it where allowed, though some systems (especially older Windows builds) still show it.
- **My UI mask doesn't line up:** Turn on **Mask Overlay** and compare. The mask must match the shape of the game window and the UI size it was made with. If you changed either, use **Learn HUD** again.
- **Input lag or G-SYNC / FreeSync:** Neither has been formally measured yet, so test it in your own games before competitive play.

---

## For Developers

### Building from Source

Requires Visual Studio with the MSVC x64 C++20 tools (under `Program Files`) and a Windows SDK with C++/WinRT headers (`10.0.26100.0` recommended):

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

This builds `WGC_HDR_ITM.exe` in the repository root beside `shaders.hlsl` and `presets\`.

### Running the Tests

Automated tests require Python 3 and a **second, non-primary SDR display** (where small test windows briefly appear; normal app use only needs one HDR display). Slower GPUs may miss self-test timing budgets.

```powershell
python -B .\verify_itm.py
.\WGC_HDR_ITM.exe --selftest | Out-Host
.\WGC_HDR_ITM.exe --smoke-ms 3000 | Out-Host
```

`| Out-Host` makes PowerShell wait and print the results. `verify_itm.py` validates every check independently, verifies the embedded color profile and notices, and scans shipped files for private data without opening your presets, masks, or screenshots.

<details>
<summary><strong>How It Works &amp; Known Limitations</strong></summary>

- **Capture & display:** Captures one window via Windows Graphics Capture with cursor capture disabled (requiring Windows 10 2004+), runs the HLSL shader pipeline loaded at runtime from `shaders.hlsl` next to the executable, and displays linear HDR output on a click-through, non-activating window in the normal window order (not always-on-top and not hidden from other capture tools).
- **Automatic hiding & stop:** Follows whichever monitor holds the target window — Control Studio and other windows on a separate monitor don't hide HDR. It automatically hides when another window covers the target or during Windows menus, resizing, or the lock screen. **Stop** and Emergency Stop share one cleanup path that hides the overlay, cancels pending countdowns or captures, and releases the target window.
- **HDR conflict checks:** On supported NVIDIA setups, queries driver status for active RTX HDR alongside a GPU pixel guard that watches captured frames for out-of-range or invalid pixels. On AMD, Intel, or unsupported drivers, HDR still runs and **Diagnostics** notes that the driver check is unavailable. Detected conflicts pause output until **Retry** (or **Resume SDR** if a live driver check stops mid-session).
- **Screenshots & presets:** Saves standard HDR PNGs with an embedded HDR color profile (`Before` renders the same captured frame at Normal White without HDR expansion). Compact mode scales in linear light to stay under 10 MB; Lossless keeps full-resolution 16-bit output. Captures require a real `screenshots\` folder (links and junctions are refused) and enforce a queue memory cap; stopping cancels uncopied frames while already-copied ones finish saving. Presets are saved as version 4 JSON (versions 1 to 3 still load, but older app versions cannot open version 4), reject invalid settings such as **Limit** above **Peak Brightness**, and fall back to factory defaults if your `Default` is missing or unreadable.
- **UI masks:** A preset stores only the PNG's file name and the invert switch, so copy the PNG along when you share one. PNGs are read on a background thread from a plain `masks\` folder (links, junctions, and hard links are refused), turned into one 8-bit coverage value per pixel (Rec. 709 weights times opacity, with no color management), and applied before the live meters measure the picture.
- **Learn HUD:** While recording, the unfiltered capture is reduced to quarter-size brightness about 15 times a second and copied back without ever waiting for the GPU. A picture is used only after the HDR conflict check has passed it. Pictures count only if the scenery really moved (not just flashed, faded, or cut), and movement is needed in both directions. An edge belongs to the HUD if it keeps its place and direction in most pictures of at least three of four parts of the recording. Outlines are then closed and filled, so changing cooldowns, health bars, and minimaps are covered whole. All of this runs on a background thread, the recorded pictures are released as soon as they have been analyzed, and only the finished mask is ever written to disk.
- **Not yet verified on real hardware:** Automated tests use small synthetic windows on an SDR display and do not verify real panel brightness, local dimming, or how much a UI mask reduces halos, fullscreen 4K HDR presentation or VRR behavior, end-to-end game latency, Windows capture-border hiding on every OS build, or live game input and cursor behavior.

For exact Win32, DirectX, shader, and PNG details, see the source in `src/`.

</details>

### Files

| Path | Purpose |
|---|---|
| `src/` | C++20 application and test source |
| `shaders.hlsl` | Runtime GPU shaders |
| `presets/Default.json` | Shipped default preset |
| `masks/` | Your UI mask PNGs, including learned ones (created on first launch, never shipped) |
| `build.ps1` | Build script |
| `verify_itm.py` | Automated verifier (Python standard library only) |
| `THIRD_PARTY_NOTICES.txt` | Third-party credits and licenses |
| `LICENSE` | MIT License |

### Credits

Built on open-source projects and published research — see [`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt) for full attributions.

### License

Released under the [MIT License](LICENSE).
