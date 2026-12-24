# Third-party notices

## AnimeStudio
CacheSmith runs [AnimeStudio](https://github.com/Escartem/AnimeStudio) (`AnimeStudio.CLI`) as a separate program to read the games' asset files. No AnimeStudio code is part of `src/`.
The release zip includes an unmodified build of AnimeStudio's command-line tool and the libraries it needs, under `tools/AnimeStudio`. Its license (MIT) is in `tools/AnimeStudio/LICENSE`:

> Copyright (c) 2016 Radu
> Copyright (c) 2016-2020 Perfare
> Copyright (c) 2022-2024 Razmoth
> Copyright (c) 2024-2026 Escartem

AnimeStudio depends on its own third-party libraries (for example ZstdSharp, MessagePack, Newtonsoft.Json, SkiaSharp, Mono.Cecil), each under its own license. The graphical interface and the audio, FBX and HLSL-decompiler libraries are not included, because CacheSmith does not use them.

## ooz and oozextract (Oodle decompression)
`src/oodle.h` is CacheSmith's own C++ code, written after [oozextract](https://github.com/lvlvllvlvllvlvl/oozextract) (its `Cargo.toml` says MIT), which is a Rust port of [ooz](https://github.com/powzix/ooz):

> Copyright (C) 2016, Powzix. Licensed under the GNU General Public License, version 3 or later.

It is treated as derived from ooz, which is why CacheSmith is GPL-3.0 since 1.01. No code or library from Oodle (Epic Games Tools / RAD Game Tools) is included or downloaded.

## DXVK
The release zip includes the unchanged `d3d9.dll` (32 and 64 bits) of [DXVK](https://github.com/doitsujin/dxvk) 3.2.1, under `tools/dx9`. With the person's permission it is copied to the folder of a DirectX 9 game. Its licence (zlib) is in `tools/dx9/LICENSE-DXVK.txt`:

> Copyright (c) 2017 Philip Rebohle, Copyright (c) 2019 Joshua Ashton, Copyright (c) 2019 Robin Kertels, Copyright (c) 2023 Jeffrey Ellison

## SCSKiller, pull request #425
`src/dx9_any.h` and `src/vac.h` are ports to C++ of the DirectX 9 support that CacheSmith's author wrote for [SCSKiller](https://github.com/BlueHeisenberg/SCSKiller) (GPL-3.0-or-later) in [pull request #425](https://github.com/BlueHeisenberg/SCSKiller/pull/425), used with the agreement of SCSKiller's owner.

## Unreal Engine
The rules CacheSmith uses to build root signatures were written for it after reading how Unreal Engine 4.26 to 5.9 does it; no code from Epic Games is included.

## Trademarks
Genshin Impact, Honkai: Star Rail and Zenless Zone Zero are trademarks of HoYoverse (Cognosphere / miHoYo). Unity is a trademark of Unity Technologies. Resident Evil, Monster Hunter, Onimusha, Dragon's Dogma, PRAGMATA and RE Engine are trademarks of Capcom. League of Legends and Riot Vanguard are trademarks of Riot Games. Cyberpunk 2077 and REDengine are trademarks of CD PROJEKT. Enshrouded is a trademark of Keen Games. Unreal Engine is a trademark of Epic Games. Other game names belong to their owners. Source, Steam and Valve Anti-Cheat are trademarks of Valve. NVIDIA is a trademark of NVIDIA Corporation. CacheSmith is an independent project and is not affiliated with or endorsed by them.
