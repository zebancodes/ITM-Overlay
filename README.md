# ITM-Overlay

**Give SDR games and apps rich, real-time HDR on your Windows HDR display — without touching the game.**

ITM-Overlay captures a windowed or borderless game, expands its highlights and colors for your monitor, and shows the HDR picture right on top. It works on Mini-LED, OLED, and standard HDR displays, while your mouse and keyboard keep going straight to the game as usual.

## External by Design

- **Runs outside the game.** No DLL injection, no hooks, no game-memory reads, and no game-file edits.
- **Stays out of your way.** The HDR layer ignores clicks, never steals focus, and never sends input to your game.
- **Instant off switch.** Press `Ctrl+Alt+Shift+Backspace` anytime to turn HDR off immediately.

> **Playing online?** Anti-cheat policies differ between games and can change. Check a game's terms of service before using any overlay.

## What You Need

- **Windows 11**, or **Windows 10 version 2004 or later**
- An HDR display with **Windows HDR turned ON** (Settings → System → Display)
- A DirectX 11 graphics card
- An **SDR** game or app in **Borderless Windowed** or **Windowed** mode, with **in-game HDR, Auto HDR, and RTX HDR turned OFF**

**Not supported:** exclusive fullscreen, always-on-top windows, duplicated displays (use **Extend**), and windows stretched across two monitors. Games running as Administrator may not work.

**One monitor or two?** One HDR monitor is enough — HDR hides while you're in the settings window and comes back when you click your game. A second monitor simply lets you see changes live as you adjust them.

## Quick Start

Download the latest zip from [GitHub Releases](https://github.com/zebancodes/ITM-Overlay/releases) and extract the whole folder. Keep `WGC_HDR_ITM.exe`, `shaders.hlsl`, and `presets\Default.json` together as packaged. (You can also [build from source](#building-from-source).)

1. **Launch `WGC_HDR_ITM.exe`.** Control Studio opens and loads your saved `Default` preset if you have one. HDR stays off until you start it.
2. **Pick a Display Starter** on the **Basic** tab: **Mini-LED**, **OLED**, or **Reference**. (**Undo** sits right beside them if you change your mind.)
3. **Choose your game and start.** Use `<` and `>` to find a window tagged `[HDR display]`, then click **Start HDR** — or click **Focus in 5s** and switch to your game before the countdown finishes. (`[HDR display]` refers to the monitor; the game itself should stay in SDR.)
4. **Set your brightness.** Click **Match** beside **Peak Brightness** to use the peak your display reports, or adjust the slider by eye.
5. **Not sure what a setting does?** Hover over any control (or tab to it) for a plain-English tip at the bottom of the window.

## Everyday Controls

### Display Starters

| Starter | Best for | Dim Bright Scenes | Dim Screen Edges |
|---|---|---|---|
| **Mini-LED** | Cutting glare and bright halos | ON (`35%` floor) | ON (capped to your Normal White) |
| **OLED** | Displays where each pixel dims on its own | OFF | OFF |
| **Reference** | A clean, neutral look with no extra punch | OFF | OFF |

Starters keep your **Peak Brightness** and **Normal White**, reset the color and highlight sliders to that look, and turn on sharpening and gradient smoothing.

### Presets & Undo

- Use `<` / `>` to browse presets and **Load** to apply one.
- **Save** (or **Save\*** when you have unsaved edits) updates the *active* preset, even while you're browsing another one; **Save As** saves under a new name and asks before replacing an existing preset.
- **Defaults** returns to factory settings without touching your saved presets. Only the preset named `Default` loads automatically at launch.
- **Undo** is on the **Basic** tab beside Display Starters. It steps back one change after a Starter, **Defaults**, **Load**, or a Peak **Match** until you save.

### Brightness

Screen brightness is measured in **nits** (the standard unit for display brightness). Above the **Peak Brightness** slider, **Reported** shows what your monitor claims through Windows, and **Effective** shows the real peak the app will use.

- **Match** copies the reported peak to your slider if it falls between `400` and `4000` nits.
- Within `400–4000` nits, output stays at or below your display's reported peak. Values below `400` clamp to `400` nits; missing values or anything over `4000` let your slider run freely up to `4000` nits.
- **Generic number like `1499`?** That can be a placeholder. On Windows 11, run Microsoft's free **Windows HDR Calibration** app, then click **Match** again — or set it from your display's specs. Recalibrating updates live without a restart.
- *Slider tips:* start dragging on the track, hold **Shift** for fine steps, and press **Escape** while dragging to cancel (if lowering **Peak Brightness** also lowered **Edge Limit**, both restore together).

### Status & Main Buttons

- **HDR Active** (on screen), **Starting** (preparing frames), **Paused** (hidden by you — click **Resume**), **Waiting** (paused while a menu or another window is in the way — returns automatically), **Blocked** (check the message below the buttons), **Stopped** (off).
- **Pause / Resume** hides or shows HDR without letting go of your game. **Stop** turns it off completely. Closing Control Studio exits the app — minimize it to keep playing.
- **Screenshot** saves an HDR image. **Options v** beside it opens quick screenshot choices everywhere except **Advanced → Output & Shots**, where those settings are already on screen.

### Advanced Tab

You don't need this tab for everyday play, but it's there whenever you want deeper control.

| Page | What you can tune |
|---|---|
| **Tone & Color** | Contrast, how brightly highlights stand out, how much full-screen bright scenes dim down, and color richness. |
| **Filters** | Sharpening and smooth color blends. Lower **Grain Tolerance** keeps film grain intact; higher smooths through it. **Animate Pattern** refreshes the smoothing and subtle-grain patterns each frame so they stay invisible. |
| **Edge Dimming** | **Edge Limit** (max brightness near the edges), plus how soft and wide the dimmed border is. |
| **Analysis** | Split-screen SDR/HDR preview, inspection views, and live brightness and color meters. |
| **Output & Shots** | **Output Dither (10-bit)** (subtle grain for smooth dark fades), **Frame Pacing**, and screenshot settings. |
| **Diagnostics** | **Bypass HDR Conversion**, **Check Capture Path** (click **Stop** first), **Retry Shortcuts**, and live status details. |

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

> **Using one monitor?** Press `Ctrl+Alt+Shift+S` while you're in the game. Clicking over to Control Studio hides HDR, so its **Screenshot** button isn't available there.

- **Shot Mode:** `After HDR` saves one HDR image, `Before + After` saves two separate files, and `Side-by-Side` combines both into one wide image.
- **Shot Size:** `Compact (<10 MB)` is ready for Discord and may resize slightly to fit; `Lossless (16-bit)` keeps full resolution.
- **Include Preview & Meters:** Leave this OFF for a clean shot even when meters or preview views are showing.

Check shots before sharing — anything visible in the game window (including chat and player names) is captured.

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

`| Out-Host` makes PowerShell wait and print the results. `verify_itm.py` validates every check independently, verifies the embedded color profile and notices, and scans shipped files for private data without loading local presets.

<details>
<summary><strong>How It Works &amp; Known Limitations</strong></summary>

- **Capture & display:** Captures one window via Windows Graphics Capture with cursor capture disabled (requiring Windows 10 2004+), runs the HLSL shader pipeline loaded at runtime from `shaders.hlsl` next to the executable, and displays linear HDR output on a click-through, non-activating window in the normal window order (not always-on-top and not hidden from other capture tools).
- **Automatic hiding & stop:** Follows whichever monitor holds the target window — Control Studio and other windows on a separate monitor don't hide HDR. It automatically hides when another window covers the target or during Windows menus, resizing, or the lock screen. **Stop** and Emergency Stop share one cleanup path that hides the overlay, cancels pending countdowns or captures, and releases the target window.
- **HDR conflict checks:** On supported NVIDIA setups, queries driver status for active RTX HDR alongside a GPU pixel guard that watches captured frames for out-of-range or invalid pixels. On AMD, Intel, or unsupported drivers, HDR still runs and **Diagnostics** notes that the driver check is unavailable. Detected conflicts pause output until **Retry** (or **Resume SDR** if a live driver check stops mid-session).
- **Screenshots & presets:** Saves standard HDR PNGs with an embedded HDR color profile (`Before` renders the same captured frame at Normal White without HDR expansion). Compact mode scales in linear light to stay under 10 MB; Lossless keeps full-resolution 16-bit output. Captures require a real `screenshots\` folder (links and junctions are refused) and enforce a queue memory cap; stopping cancels uncopied frames while already-copied ones finish saving. Presets use version 3 JSON (versions 1 and 2 still load), reject invalid settings such as **Edge Limit** above **Peak Brightness**, and fall back to factory defaults if `Default.json` is missing or unreadable.
- **Not yet verified on real hardware:** Automated tests use small synthetic windows on an SDR display and do not verify real panel brightness or local dimming, fullscreen 4K HDR presentation or VRR behavior, end-to-end game latency, Windows capture-border hiding on every OS build, or live game input and cursor behavior.

For exact Win32, DirectX, shader, and PNG details, see the source in `src/`.

</details>

### Files

| Path | Purpose |
|---|---|
| `src/` | C++20 application and test source |
| `shaders.hlsl` | Runtime GPU shaders |
| `presets/Default.json` | Default preset |
| `build.ps1` | Build script |
| `verify_itm.py` | Automated verifier (Python standard library only) |
| `THIRD_PARTY_NOTICES.txt` | Third-party credits and licenses |
| `LICENSE` | MIT License |

### Credits

Built on open-source projects and published research — see [`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt) for full attributions.

### License

Released under the [MIT License](LICENSE).
