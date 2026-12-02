# OS1-Keymapper v2.1 (Commercial-Grade Raw-Input Engine + Live HUD Overlay)

Ultra-low-latency Win32 Raw Input -> Phase 2 Emu-CORE UDP Multi-Touch Bridge (`127.0.0.1:28765`, `virtio_input_multi_touch_1` slots `0..9` + optional 500 Hz gyroscope).

## Key Improvements in v2.1
- **Seamless Fire-Aim Handoff (`F9` — Auto / FireDrag / Separate):**
  - On Free Fire MAX's **Right Fire Button** (`lmb_x >= 0.45`), pressing `LMB` cleanly lifts `Slot 1` and hands full 2D aim (`X` left/right + `Y` up/down + upward headshot boost + 360° edge recenter) directly to `Slot 2` — eliminating Free Fire MAX's right-side dual-finger aim freeze while firing + moving/pressing keys!
  - On `LMB` release, a clean 6 ms Unity commit gap guarantees `Slot 1` acquires a fresh `TouchPhase.Began` on open sky/camera space.
  - On **Left Fire Button** (`lmb_x < 0.45`) or **BGMI** (`"fire_mode": "separate"`), `Slot 2` stays strictly static so `Slot 1` aims uninterrupted.
- **Smart Active-Anchor Aim Engine:** `Slot 1` lands on mouse motion inside a clean HUD-free right-center safe zone (`X=0.445..0.795, Y=0.210..0.610`), stays continuous while moving, and cleanly lifts after `450 ms` of stillness so it never becomes a stale ghost pointer during multi-key combos or UI overlays.
- **Lock-free 1000 Hz Raw Input (`WM_INPUT`) + Zero-Stall Main Thread:** Atomic delta accumulation, versioned profile snapshots (zero per-tick mutex/heap allocs), cached emulator HWND tracking, and stuck-key-proof `Alt`/release handling.
- **Change-Only Dirty-Bit + Atomic `SYN_REPORT` Batching:** Zero stationary WASD packet spam; all changed slots in a tick emit one atomic multi-touch frame via `kTouchSkipSync`.
- **Transparent GDI+ HUD Overlay + `F8` Drag-to-Edit:** Automatically anchors to the `OS1_14` emulator window and saves edited positions straight to `profiles/*.json`.

## Hotkeys
| Key | Action |
| :--- | :--- |
| **`F1`** or **`` ` `` (Tilde)** | Toggle Shooting / Aim Mode (`ESC` = instant unlock) |
| **Hold `Left Alt`** | Temporarily free cursor (loot / map / menus) |
| **`F2` / `F3`** | Switch profile (**Free Fire MAX** / **BGMI**) |
| **`F4`** | Toggle 500 Hz Hybrid Gyro Aim |
| **`F5`** | Hot-reload active JSON profile |
| **`F6`** | Cycle orientation (`Native 0` / `Land 90` / `Land 270`) |
| **`F7`** | Cycle HUD overlay (`Subtle` / `Bright` / `Hidden`) |
| **`F8`** | Toggle **Visual HUD Drag-to-Edit** (drag icons, press `F8` again to save) |
| **`F9`** | Cycle **Fire-Aim Mode** (`Auto` / `FireDrag` / `Separate`) |
| **`[` / `]`** | Decrease / increase overall mouse sensitivity |
| **`Shift+[` / `Shift+]`** | Adjust Y-axis headshot sensitivity ratio |
| **Mouse Wheel** | Quick-tap Weapon 1 / Weapon 2 |

## Build (MSVC x64)
```cmd
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
cl /nologo /O2 /W3 /EHsc /std:c++17 os1_keymapper.cpp /Fe:os1_keymapper.exe user32.lib gdi32.lib gdiplus.lib ws2_32.lib winmm.lib
```
