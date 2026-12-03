# projectwolf

A native Windows port of the **Wolfenstein: The New Order** Xbox 360 prototype from
**February 23, 2013** (internal codename "Tungsten", map c03p3).

The PowerPC code in `Tungsten.xex` is statically recompiled to C++ with a modified
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and linked against our own runtime:
a replacement for the Xbox 360 kernel (threads, synchronisation, files, XAM), a Xenos GPU
front end with a Direct3D 12 renderer, input, and a debug overlay.

> [!IMPORTANT]
> **No game files are provided here, and none will be.**
> This repository contains no game code, no game data, no XEX, no ISO and no pre-built
> executables, and the Releases page will never contain any. Please do not ask for them.
> To build and play, you need your own copy of the Feb 23, 2013 prototype dump. The game code
> is generated on your PC from your own `Tungsten.xex` and never leaves your `build\` folder.

> [!NOTE]
> This is an unofficial fan and preservation project. It is not affiliated with, endorsed or
> sponsored by Bethesda Softworks, ZeniMax Media, MachineGames or id Software.
> Wolfenstein is a registered trademark of ZeniMax Media Inc. All game content belongs to its
> respective owners.

## Status

| Area | State |
| --- | --- |
| XEX loading (devkit encryption, basic compression) | ✅ |
| PowerPC → C++ (≈75,600 functions, 280 jump tables) | ✅ |
| Kernel / XAM replacement (≈260 imports) | ✅ first version |
| Boot to title screen, main menu, developer menu | ✅ |
| GPU front end (PM4 ring buffer, fences, interrupts, VdSwap) | ✅ stable 60 swaps/s |
| Xenos shader translation (microcode → HLSL SM 5.0) | ✅ |
| Direct3D 12 renderer | 🟡 first version (title screen and menus render) |
| Debug overlay (Dear ImGui) | ✅ |
| Audio (XMA decoding and output) | ❌ not yet |
| Megatexture / virtual textures | ❌ not yet |

Detailed hand-over notes (German): [`docs/STATUS.md`](docs/STATUS.md).

## Building (Windows)

1. Install **Visual Studio Build Tools 2026** (or Visual Studio 2026) with
   - the workload **"Desktop development with C++"**
   - the individual components **"C++ Clang Compiler for Windows"** and **"C++ CMake tools for Windows"**
2. Download this repository (`git clone` or "Code → Download ZIP").
3. Run `build.bat`. If your dump is not in the default Downloads location:
   `build.bat "D:\path\to\Tungsten.xex"`
4. The result is `build\projectwolf.exe`.

The first build takes 10–30 minutes. CMake downloads Dear ImGui during configuration.

<details>
<summary>Cross build on Linux (Clang + MinGW-w64)</summary>

```
sudo apt install clang lld ninja-build mingw-w64-x86-64-dev g++-mingw-w64-x86-64-posix
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-clang.cmake \
      -DWOLF_XEX_PATH=/path/to/Tungsten.xex
ninja -C build-win projectwolf
```
The result is a single static `projectwolf.exe` that only needs Windows system DLLs.
A Linux build (`--headless`, no renderer) exists for testing the runtime.
</details>

## Running

On first start `projectwolf.exe` asks for the folder that contains `Tungsten.xex`
(the folder with `base\` and `virtualtextures\`). The choice is stored in `projectwolf.ini`.
Writes by the game go to `wolfdata\` next to the executable; your dump is never modified.

| Option | Meaning |
| --- | --- |
| `--game <folder>` | game folder (skips the folder dialog) |
| `--data <folder>` | folder for saves and caches (default: `wolfdata` next to the exe) |
| `--args "<commands>"` | extra engine command line, e.g. `--args "+devmap game/wolf/c03/c03p3"` |
| `--no-overlay` | disable the debug overlay completely |
| `--no-d3d12` | no renderer, only a status window |
| `--dump-shaders` | write every shader the game loads to `wolfdata\shaders` |
| `--headless` | run without a window (tests) |
| `--trace` | verbose log |

`projectwolf.ini` also accepts `engine_args=...` with the same meaning as `--args`.
The log is written to `projectwolf.log` next to the executable; the game's own console output
(`qconsole.log`) is included with the prefix `[Spiel]`.

### Hotkeys

| Key | Action |
| --- | --- |
| **F1** | debug overlay on/off (while it is open, mouse and keyboard go to the overlay) |
| **F5** | load the map selected in the map loader (`devmap`, default `game/wolf/c03/c03p3`) |
| **^ / `** (key left of 1) | game developer console |
| **Tab + P** on the title screen | developer menu (Back held + Start) |

In the developer console, `devGui 1` / `devGui 2` open the DevGUI and
`devmap game/wolf/c03/c03p3` loads the level. Starting a new game from the main menu returns
to the title screen in this build, so levels are started from the developer menu or with `devmap`.

### Keyboard as controller (an Xbox/XInput controller works directly)

| Key | Controller |
| --- | --- |
| W A S D | left stick |
| I J K L | right stick (look) |
| Arrow keys | D-pad (menus, developer menu) |
| Enter / Space | A |
| Esc | B |
| E / R | X / Y |
| Tab / P | Back / Start |
| Q / F | LB / RB |
| Z or Page Up / X or Page Down | LT / RT |
| Shift / C | left / right stick click |

While the game console is open, the keyboard only types and does not move the virtual controller.

### Debug overlay (F1)

| Window | Contents |
| --- | --- |
| Performance | FPS, frame-time graph, draws / skipped draws / resolves per frame |
| Map loader | maps found in `base\*.resources`, load with `devmap` or `map` |
| Console | sends commands to the game console and shows its output |
| Renderer | wireframe, aspect ratio, GPU and VRAM info, D3D12 debug messages, shader cache |
| Log | the latest log lines with text and level filter |

Window positions are saved in `wolfdata\imgui.ini`. Start with the environment variable
`WOLF_D3D12_DEBUG=1` to enable the Direct3D 12 debug layer.

## Repository layout

```
config/                  recompiler configuration (addresses only)
cmake/                   MinGW cross toolchain
thirdparty/XenonRecomp   modified recompiler (devkit XEX decryption, extra instructions, jump tables)
src/core                 memory, logging, platform, crash handler
src/kernel               xboxkrnl / xam replacement: threads, sync, files, content, audio clock
src/gpu                  PM4 command processor, Xenos shader translator, texture conversion,
                         D3D12 renderer, debug overlay, window
src/input                XInput + keyboard
tools/                   helper scripts (jump table analysis, shader test)
```

## Credits

**The game**
- **MachineGames** – developer of Wolfenstein: The New Order
- **Bethesda Softworks** – publisher
- **id Software** – id Tech 5 engine

All rights to the game, its code and its content belong to them.

**Preservation**
- [**Hidden Palace**](https://hiddenpalace.org/Wolfenstein:_The_New_Order_(Feb_23,_2013_prototype))
  – preserved and documented this prototype. Dumped by **kabojnk**, released by **Dink**.
- **ErroneousClique** – video of the build:
  [Wolfenstein: The New Order - Feb 23 2013 Build](https://www.youtube.com/watch?v=HD816UmivSI)

**Tools and libraries**
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) by hedge-dev and contributors (MIT),
  with its bundled libraries: fmt, toml++, xxHash, TinySHA1, SIMDe, libmspack, tiny-AES-c and a
  PowerPC disassembler from GNU binutils (licenses in `thirdparty/XenonRecomp/thirdparty`)
- [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut (MIT) – debug overlay
- [Xenia](https://github.com/xenia-project/xenia) – the Xbox 360 emulator project, whose research
  and documentation of the Xenos GPU and the Xbox 360 kernel were an essential reference

**projectwolf** – runtime, renderer and port by 86rktn4bkn-bit, written with the help of
Claude (Anthropic).

Third-party components keep their own licenses.
