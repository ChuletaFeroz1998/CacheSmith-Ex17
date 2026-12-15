# Third-party notices

## AnimeStudio
CacheSmith runs [AnimeStudio](https://github.com/Escartem/AnimeStudio) (`AnimeStudio.CLI`) as a separate program to read the games' asset files. No AnimeStudio code is part of `src/`.
The release zip includes an unmodified build of AnimeStudio's command-line tool and the libraries it needs, under `tools/AnimeStudio`. Its license (MIT) is in `tools/AnimeStudio/LICENSE`:

> Copyright (c) 2016 Radu
> Copyright (c) 2016-2020 Perfare
> Copyright (c) 2022-2024 Razmoth
> Copyright (c) 2024-2026 Escartem

AnimeStudio depends on its own third-party libraries (for example ZstdSharp, MessagePack, Newtonsoft.Json, SkiaSharp, Mono.Cecil), each under its own license. The graphical interface and the audio, FBX and HLSL-decompiler libraries are not included, because CacheSmith does not use them.

## Trademarks
Genshin Impact, Honkai: Star Rail and Zenless Zone Zero are trademarks of HoYoverse (Cognosphere / miHoYo). NVIDIA is a trademark of NVIDIA Corporation. CacheSmith is an independent project and is not affiliated with or endorsed by them.
