<p align="center"><img src="docs/icon.png" width="128" alt="CacheSmith"></p>

# CacheSmith

Precompile the shaders of **Genshin Impact**, **Honkai: Star Rail**, **Zenless Zone Zero**, **unencrypted Unity games**, **Capcom's RE Engine games**, **Unreal Engine 4 and 5 games** and **DirectX 9 games** into the NVIDIA driver's shader cache, so the games stop stuttering while they build shaders in the middle of play.

<img width="949" height="571" alt="Screenshot 2026-12-15 031509" src="https://github.com/user-attachments/assets/862845f3-5dc2-4e16-a26e-eeae139c796a" />

## How it works

NVIDIA's DirectX 11 driver compiles each shader the first time a game uses it and keeps the result in a cache. That first compile is what causes the stutter. CacheSmith does that work ahead of time:

1. It reads the game's asset files with [AnimeStudio](https://github.com/Escartem/AnimeStudio) and finds every shader.
2. It unpacks the DirectX 11 programs (each game stores them in a different format) and checks each one is intact.
3. It compiles them one by one through Direct3D 11, under the game's own executable name (the driver's cache is keyed by it).

From driver 621.01 on, NVIDIA keeps DirectX 12 shaders in Windows' own shader cache (`%LOCALAPPDATA%\D3DSCache`), where each program is known by its full path. CacheSmith borrows the game's database while it compiles and gives it back when it finishes. If CacheSmith is closed in the middle, it does so the next time it starts.

The game itself is only **read**. CacheSmith does not modify game files, inject into the game or touch its memory. The one exception is DirectX 9 games, which need DXVK's file in their folder (see below).

### Other Unity games (new in 1.01)

CacheSmith also reads unencrypted Unity games by itself (Unity 5.5 to Unity 6), without AnimeStudio: loose `.assets` files and `UnityFS` bundles (LZ4 or LZMA). Encrypted games are not supported.

- **DirectX 11:** every shader of the game.
- **DirectX 12:** the shaders plus the pipelines the game builds with them, using the same root signature as Unity.
- Pick the API on the game's card to match the one the game starts with.

### Cyberpunk 2077 (new in 1.01, DirectX 12)

REDengine 4: CacheSmith reads `engine\shader_final.cache` and the other shader caches of the game (not encrypted, not compressed) and compiles its pipelines with the root signature the game uses.

### Enshrouded (new in 1.01, Vulkan)

Keen's own engine, Vulkan only: CacheSmith reads `enshrouded.kfc` and its resources and builds the game's Vulkan pipelines. NVIDIA keeps them in `%LOCALAPPDATA%\NVIDIA\GLCache`. *Delete its shader cache* is not offered for it.

### League of Legends (new in 1.01, DirectX 11)

CacheSmith reads `ShaderCache.dx11.wad.client` and compiles every DirectX 11 shader in it. It only reads the game's files: nothing is installed or changed, and Riot Vanguard is not touched. Recompile after each patch of the game.

### Unreal Engine 4.26 to 5.9 (new in 1.01, DirectX 11 and 12)

CacheSmith reads the game's `.pak` and IoStore (`.utoc`/`.ucas`) files, takes its shader libraries and its own list of pipelines, and builds them the way the engine does (same root signatures and device setup), including ray tracing in Unreal Engine 4.26 and 4.27 and, among Unreal Engine 5 games, in Silver Palace and Black Myth: Wukong.

- **Encrypted games:** CacheSmith asks for the game's AES key and tries it on every file. It ships no keys and does not look for them; you type your own.
- Some games need their shaders asked for in a particular way (for example, with an upscaler started first). The settings found for the tested games come built in.
- If the **Epic Online Services overlay** changes the keys the driver uses (seen in The Outlast Trials), CacheSmith takes it into account, and asks you to recompile if you turn the overlay on or off.
- Tested with Stellar Blade, Lords of the Fallen, WUCHANG: Fallen Feathers, Phantom Blade Zero, Wuthering Waves (with ray tracing), Neverness to Everness, Silver Palace (with ray tracing), Black Myth: Wukong (with ray tracing), Beast of Reincarnation, The First Descendant and The Outlast Trials (DirectX 11 and 12).
- **Fortnite (experimental):** the card has its modes, *Normal* and *Performance*, both in DirectX 12, each with its own result. Set the game to the same mode **before** compiling. It works without keys; some small packages are locked, and *AES keys...* in the `···` menu takes the ones you have. Every package and every loose file of the game's folder is looked at: `plan.txt` says how many, and `not_read.txt` lists each one that could not be read. What the game downloads while you play is not included: the game compiles that itself when it arrives. Nothing is put in the game's folder. Fortnite has Easy Anti-Cheat: close it before compiling.
- Compiling reads the game's files only: nothing is installed in its folder.

### RE Engine (new in 1.01)

CacheSmith reads the `.pak` files of Capcom's RE Engine games, finds their shader files and builds every pipeline the way the game does, with the same root signatures. Nothing is installed in the game's folder.

- Tested with **Resident Evil 2**, **Resident Evil 3**, **Resident Evil 4**, **Resident Evil 7**, **Resident Evil Requiem**, **Monster Hunter Wilds**, **Onimusha: Way of the Sword** and **PRAGMATA**. Other RE Engine games are recognised by `re_chunk_000.pak`, but are untested (Dragon's Dogma 2 is being tested).
- Resident Evil 2, 3 and 7 come in two versions on Steam: the current one, with ray tracing, is compiled for DirectX 12; the older "non-RT" one only for DirectX 11 (its own DirectX 12 mode draws wrong, so CacheSmith leaves it out).
- Shader files are read whether they are compressed with zstd or deflate (Resident Evil 3 and 7 keep theirs with deflate), or not compressed. Only file tables that are not encrypted are read; nothing is decrypted.
- Monster Hunter Wilds: its patches leave older copies of the shaders in the `.pak` files. Only the newest are compiled.
- A few pipelines are always rejected by DirectX (the game gets the same answer for them). Up to 5 % of the plan, they are not counted as errors.

### DirectX 9 games (new in 1.01, through DXVK)

NVIDIA's DirectX 9 driver keeps no compiled shaders on disk, but its Vulkan driver does. CacheSmith puts [DXVK](https://github.com/doitsujin/dxvk) 3.2.1's `d3d9.dll` where the game loads it from, so the game runs on Vulkan, and compiles every DirectX 9 shader of the game through it. It asks first, and *Remove DXVK* in the `···` menu takes it away.

- **Any engine, 32 and 64 bits:** every file of the game is read. Shaders are found as they are or inside compressed data (zip, zlib, Unreal Engine 3 chunks, Valve's LZMA, XNA, Evolution Engine packs). Engines it recognises include Unreal Engine 2, 2.5 and 3, Source, Gamebryo, Unity 5, XNA, MT Framework, CryEngine 2, RAGE and Evolution Engine. Games that build their shaders while they run have none to find.
- 32-bit games that can also use DirectX 10 or 11 are compiled for their DirectX 9 mode: turn the other one off.
- A `d3d9.dll` from a mod is never replaced. A DXVK that was already there is used as it is, and never removed.
- **The 4 GB limit:** NVIDIA's cache for a game loses what is past 4 GB. When a Source game has more shaders than fit, CacheSmith asks: compile up to about 3 GB (1 GB is left for what the game compiles itself), or skip the files with more than 1,000 combinations.
- Played with it (in the test version this comes from): Borderlands 2, Grand Theft Auto IV, Black Mesa, ClusterTruck, Terraria and Garry's Mod. The reader for any other engine is new and has not been tried with many games yet.

### DirectX 9 games with anti-cheat

Before compiling a DirectX 9 game with anti-cheat (or VAC, by Steam's own list), CacheSmith says which one it is and asks whether to continue. DXVK is a file in the game's folder, **an anti-cheat may ban your account for it**, and nobody can say that it is safe. Other games are not asked about: compiling them puts nothing in their folder.

Tested on an NVIDIA GPU (RTX 5060 Ti):

| Game | Shaders | Time | Used by the game / compiled by itself |
|---|---|---|---|
| Genshin Impact | 103,134 | ~8 min | |
| Honkai: Star Rail | 18,927 | ~5 min | |
| Zenless Zone Zero | 55,087 | ~11 min | |
| Sons of the Forest (DX11) | 5,326 | 17 s | 975 / 1 |
| Phasmophobia (DX11) | 99,304 | 6 min 26 s | 471 / 3 |
| Resident Evil 4 | 27,991 | 3 min 40 s | 7,598 / 7 |
| Resident Evil Requiem | 44,462 | 14 min 9 s | 3,518 / 19 |
| Monster Hunter Wilds | 51,895 | 7 min 49 s | 6,920 / 15 |
| Resident Evil 2 (ray tracing) | 12,025 | 1 min 13 s | 2,821 / 8 |
| Resident Evil 3 (ray tracing) | 12,280 | 1 min 22 s | 2,610 / 8 |
| Resident Evil 7 (ray tracing) | 15,227 | 1 min 58 s | 2,482 / 8 |
| Resident Evil 2 (non-RT, DX11) | 5,308 | 15 s | 184 / 0 |
| Resident Evil 3 (non-RT, DX11) | 6,533 | 20 s | 662 / 0 |
| Resident Evil 7 (non-RT, DX11) | 3,818 | 17 s | 1,653 / 8 |
| Onimusha: Way of the Sword | 126,461 | 39 min 35 s | 7,343 / 10 |
| PRAGMATA | 30,135 | 7 min 53 s | 2,675 / 24 |
| Cyberpunk 2077 | 18,094 pipelines | 17 s | 2,286 / 16 |
| Enshrouded (Vulkan) | 4,333 pipelines | 33 s | 4,333 of 4,341 |
| League of Legends (DX11) | 73,571 | 4 min 46 s | 493 / 0 |
| Wuthering Waves (DX12, ray tracing) | — | 24 min | 16,248 / 78 |
| Silver Palace (DX12, ray tracing) | 96,012 | 9 min 49 s | 20,318 / 16; ray tracing: 1,598 / 0 |
| Black Myth: Wukong (DX12, ray tracing) | 187,509 | 17 min 55 s | 44,222 / 16; ray tracing: 557 / 0 |
| Ghostrunner (DX12, ray tracing) | 38,622 | 2 min 7 s | 821 / 11; ray tracing: 313 / 0 |
| Fortnite (Normal mode, LEGO and Battle Royale) | 170,127 | 15 min 6 s | 13,692 / 417 |
| Beast of Reincarnation | 142,236 | 21 min 37 s | 15,456 / 40 |
| The Outlast Trials (DX11) | 29,831 | 42 s | — / ~23 |

After playing, **Check after playing** (in the `···` menu) shows how many of CacheSmith's shaders the game used and how many it still had to compile itself.

## Requirements

- Windows 10/11, 64-bit
- NVIDIA GPU with DirectX 11
- [.NET 10 Runtime](https://dotnet.microsoft.com/download/dotnet/10.0) (needed by AnimeStudio)
- The HoYoverse games installed with the HoYoPlay launcher; other Unity games from Steam, Epic or any folder

## Usage

1. Download the latest zip from **Releases** and extract the whole folder (keep `tools` next to `CacheSmith.exe`).
2. Close the game.
3. Open `CacheSmith.exe` and click **Game library** to find your installed games.
4. Click **Compile** on a game and wait until it says *Compiled*.

Recompile after a game update or a driver update. CacheSmith warns you when either changes: it reads the version from Steam, Epic Games or HoYoPlay, and for other Unreal, RE Engine and Unity games compares the list of their packages. It also notices the patches that some games, such as Silver Palace, download on their own. **Refresh** checks again right away.

Closing the window leaves CacheSmith next to the clock, so a compile goes on. To close it, right-click its icon and choose **Exit**.

For Zenless Zone Zero, make sure the **DirectX 12** option under *Start Game* in HoYoPlay is unchecked: CacheSmith compiles DirectX 11 only.

Settings and the last result per game are kept in `data/` next to the app; logs are in `work/<game>/`. Rejected shaders are listed in `work/<game>/skipped.txt`.

## Building

Needs a C++17 compiler that targets Windows with the Direct3D 11 libraries, for example MinGW-w64:

```
windres src/app.rc -O coff -o app.res
g++ -std=c++17 -O2 -municode -mwindows -static -Isrc/vulkan/include src/main.cpp app.res -o CacheSmith.exe \
    -ld3d11 -ldxgi -ldxguid -lgdi32 -luser32 -lshell32 -lole32 -ladvapi32 -lversion -lcomdlg32
```

Cross-compiling from Linux with Zig works too: `python3 -m ziglang c++ -target x86_64-windows-gnu ...` with the same flags.

Place a copy of AnimeStudio's command-line build in `tools/AnimeStudio/` to run it.

| File | Contents |
|---|---|
| `src/main.cpp` | Interface, scan and extraction, state, change detection |
| `src/worker.h` | The compile process (Direct3D 11) |
| `src/dxbc.h` | DXBC container reading and integrity check |
| `src/unity_blob.h` | LZ4 and the shader storage formats of each game |
| `src/unity_files.h`, `src/unity_plan.h` | Reader for Unity games, and the DirectX 12 plan |
| `src/worker12.h` | The DirectX 12 compile process |
| `src/re_plan.h`, `src/zstd.h` | RE Engine: `.pak` files, shader files and the plan |
| `src/unreal_*.h`, `src/aes.h`, `src/oodle.h` | Unreal Engine: `.pak` and IoStore files, AES, Oodle, the plan and ray tracing |
| `src/dx9.h`, `src/dx9_any.h`, `src/source.h`, `src/xnb.h`, `src/dx9_helper.cpp` | DirectX 9: the reader for any engine, Source's shaders, XNA's files and the compile process |
| `src/xna/loader.cs` | Loads DXVK in XNA games |
| `src/vac.h` | Whether Steam says that a game uses VAC |
| `src/app.rc`, `src/icon.ico` | App icon |

## Roadmap

- Detect small patches and rescan only what changed
- More engines

## Author

Made by Gabo ([@ChuletaFeroz1998](https://github.com/ChuletaFeroz1998)).

## License

Since 1.01, CacheSmith is released under the [GNU General Public License, version 3 or later](LICENSE). Version 1.0 was released under the MIT License, and stays so.

The DirectX 9 support is a port of [SCSKiller's pull request #425](https://github.com/BlueHeisenberg/SCSKiller/pull/425) (GPL-3.0), by the same author.

The change is because of `src/oodle.h`, the decompressor for the Oodle formats that Unreal Engine games use: it was written after oozextract, a port of Powzix's ooz, which is GPL-3.0. CacheSmith contains no code or library from Oodle itself.

AnimeStudio and its libraries keep their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
