<p align="center"><img src="docs/icon.png" width="128" alt="CacheSmith"></p>

# CacheSmith

Precompile the shaders of **Genshin Impact**, **Honkai: Star Rail** and **Zenless Zone Zero** into the NVIDIA driver's shader cache, so the games stop stuttering while they build shaders in the middle of play.

<img width="949" height="571" alt="Screenshot 2026-12-15 031509" src="https://github.com/user-attachments/assets/862845f3-5dc2-4e16-a26e-eeae139c796a" />

## How it works

NVIDIA's DirectX 11 driver compiles each shader the first time a game uses it and keeps the result in a cache. That first compile is what causes the stutter. CacheSmith does that work ahead of time:

1. It reads the game's asset files with [AnimeStudio](https://github.com/Escartem/AnimeStudio) and finds every shader.
2. It unpacks the DirectX 11 programs (each game stores them in a different format) and checks each one is intact.
3. It compiles them one by one through Direct3D 11, under the game's own executable name (the driver's cache is keyed by it).

The game itself is only **read**. CacheSmith does not modify game files, inject into the game or touch its memory.

Tested on an NVIDIA GPU:

| Game | Shaders | Time |
|---|---|---|
| Genshin Impact | 103,134 | ~8 min |
| Honkai: Star Rail | 18,927 | ~5 min |
| Zenless Zone Zero | 55,087 | ~11 min |

## Requirements

- Windows 10/11, 64-bit
- NVIDIA GPU with DirectX 11
- [.NET 10 Runtime](https://dotnet.microsoft.com/download/dotnet/10.0) (needed by AnimeStudio)
- The games installed with the HoYoPlay launcher

## Usage

1. Download the latest zip from **Releases** and extract the whole folder (keep `tools` next to `CacheSmith.exe`).
2. Close the game.
3. Open `CacheSmith.exe` and click **Game library** to find your installed games.
4. Click **Compile** on a game and wait until it says *Compiled*.

Recompile after a game update or a driver update. CacheSmith warns you when either changes. Small patches that do not change the game's version are not detected yet.

For Zenless Zone Zero, make sure the **DirectX 12** option under *Start Game* in HoYoPlay is unchecked: CacheSmith compiles DirectX 11 only.

Settings and the last result per game are kept in `data/` next to the app; logs are in `work/<game>/`. Rejected shaders are listed in `work/<game>/skipped.txt`.

## Building

Needs a C++17 compiler that targets Windows with the Direct3D 11 libraries, for example MinGW-w64:

```
windres src/app.rc -O coff -o app.res
g++ -std=c++17 -O2 -municode -mwindows src/main.cpp app.res -o CacheSmith.exe \
    -ld3d11 -ldxgi -ldxguid -lgdi32 -luser32 -lshell32 -lole32 -ladvapi32
```

Cross-compiling from Linux with Zig works too: `python3 -m ziglang c++ -target x86_64-windows-gnu ...` with the same flags.

Place a copy of AnimeStudio's command-line build in `tools/AnimeStudio/` to run it.

| File | Contents |
|---|---|
| `src/main.cpp` | Interface, scan and extraction, state, change detection |
| `src/worker.h` | The compile process (Direct3D 11) |
| `src/dxbc.h` | DXBC container reading and integrity check |
| `src/unity_blob.h` | LZ4 and the shader storage formats of each game |
| `src/app.rc`, `src/icon.ico` | App icon |

## Roadmap

- Detect small patches and rescan only what changed
- DirectX 12 and Vulkan
- More games

## Author

Made by Gabo ([@ChuletaFeroz1998](https://github.com/ChuletaFeroz1998)).

## License

CacheSmith is released under the [MIT License](LICENSE). AnimeStudio and its libraries keep their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
