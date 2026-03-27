# Bloodborne Mouse & FOV Control for shadPS4

A standalone DLL + injector that adds mouse camera control, FOV adjustment, and Elden Ring-style lock-on target switching to Bloodborne running on the [shadPS4](https://github.com/shadps4-emu/shadPS4) emulator. No Cheat Engine required.

Based on the Cheat Engine script *shadPS4BBMouseandFOV v1.03* by **imedved**.

## Features

- **Mouse camera control** -- move the camera with your mouse instead of the right analog stick
- **FOV override** -- adjust field of view in real time
- **Lock-on target switching** -- while locked on (Tab), flick the mouse in any direction to switch targets, similar to Elden Ring
- **Cursor management** -- cursor is hidden when mouse control is active, restored when disabled or on exit
- **Persistent settings** -- all settings saved to an INI file and loaded on startup
- **Version-agnostic** -- uses runtime signature scanning, so it works across shadPS4 versions without hardcoded offsets

## Requirements

- **shadPS4 0.15.0** (other versions may work via signature scanning)
- **Windows 10/11 x64**
- **CMake 3.15+** and **MSVC** (Visual Studio 2019+ or Build Tools)

## Building

```bash
cmake -B build -A x64
cmake --build build --config Release
```

Output files are placed in `build/bin/Release/`:
- `BBMouseAndFOV.dll` -- the DLL injected into shadPS4
- `BBMouseInjector.exe` -- the injector that loads the DLL

Both files must be in the same folder when running.

## Usage

1. Start **shadPS4** and load **Bloodborne**.
2. Run `BBMouseInjector.exe` (it will wait for shadPS4 if it isn't running yet).
3. Press **F1** in-game to enable mouse camera control.
4. Press **F2** to enable FOV override (optional).

## Controls

| Key | Action |
|---|---|
| F1 | Toggle mouse camera control |
| F2 | Toggle FOV override |
| +/- | Adjust mouse sensitivity (by 100) |
| Numpad +/- | Adjust FOV (by 0.05) |
| Mouse flick (while locked on) | Switch lock-on target in flick direction |

## Configuration

Settings are stored in `shadPS4BBMouseandFOV.ini`, created automatically next to the DLL on first run. Delete the file to regenerate defaults.

```ini
[Settings]
sensitivity = 1200
fov = 0.8
flick_threshold = 105
flick_key_hold_ms = 80
flick_pause_ms = 200
flick_left_key = J
flick_right_key = L
flick_up_key = I
flick_down_key = K
```

| Setting | Default | Range | Description |
|---|---|---|---|
| `sensitivity` | 1200 | 100-2000 | Mouse camera sensitivity (higher = faster) |
| `fov` | 0.8 | 0.2-2.0 | Field of view multiplier |
| `flick_threshold` | 105 | 1-500 | Accumulated mouse pixels over 150ms window to trigger a target switch |
| `flick_key_hold_ms` | 80 | 10-500 | How long the simulated key press is held (ms) |
| `flick_pause_ms` | 200 | 0-2000 | Camera write pause after a flick to allow smooth transition |
| `flick_left_key` | J | A-Z, 0-9, or 0xNN | Key sent for left flick (must match shadPS4 right-stick-left binding) |
| `flick_right_key` | L | A-Z, 0-9, or 0xNN | Key sent for right flick |
| `flick_up_key` | I | A-Z, 0-9, or 0xNN | Key sent for up flick |
| `flick_down_key` | K | A-Z, 0-9, or 0xNN | Key sent for down flick |

The flick keys should match whatever keys you have mapped to right-stick directions in shadPS4's input settings.

## How It Works

The injector uses `CreateRemoteThread` + `LoadLibraryA` to load the DLL into the shadPS4 process. Once loaded, the DLL:

1. **Scans for code patterns** in the emulated game memory (base address `0x800000000`) to find the camera and FOV update routines.
2. **Installs code caves** via absolute jumps that capture the camera struct pointer (`r13`) and FOV struct pointer (`rsi`).
3. **NOPs out game instructions** that write to camera angles, so the DLL can write its own values computed from mouse input.
4. **Manages lock-on state** dynamically: when lock-on activates, NOP patches are restored so the game can track the target. When lock-on ends, patches are re-applied for mouse control.
5. **Detects mouse flicks** during lock-on using a sliding-window delta accumulator (150ms window). When the accumulated delta exceeds the threshold, a key press is simulated via `SendInput`.

## Project Structure

```
bloodborne_mouse/
  src/
    main.cpp          -- DLL source (camera hook, FOV hook, mouse control, settings)
    injector.cpp      -- Injector EXE source
  CMakeLists.txt      -- Build configuration
```

## Credits

- **imedved** -- original Cheat Engine script (*shadPS4BBMouseandFOV v1.03*)
- **shadPS4 team** -- the emulator that makes this possible
