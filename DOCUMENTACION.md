# CacheSmith v1.0 — Documentación (técnica, en español)

Aplicación para Windows que precompila los shaders de **Genshin Impact**, **Zenless Zone Zero** y **Honkai: Star Rail** con el driver de NVIDIA, para evitar tirones (stutter) al jugar.
Todo el código de la app (`src/`) es original. Usa AnimeStudio (MIT) como programa aparte para leer los archivos de los juegos.

---

## 1. Qué problema resuelve

Estos juegos usan DirectX 11. La primera vez que aparece un shader, el driver de NVIDIA lo compila durante el juego y eso causa un tirón. El driver guarda el resultado en su caché, así que la app compila **antes** todos los shaders del juego para llenar esa caché.

El caché de NVIDIA se identifica por el **nombre del ejecutable**. Por eso la app se copia a sí misma con el nombre del juego (`GenshinImpact.exe`, `StarRail.exe`, `ZenlessZoneZero.exe`) y compila desde esa copia.

## 2. Contenido de la carpeta

```
CacheSmith-v1.0\
  CacheSmith.exe        la app
  src\                  código fuente
  tools\AnimeStudio\    AnimeStudio completo (MIT), sin modificar
  data\                 lista de juegos y último resultado (se crea sola)
  work\<juego>\         registros de cada compilación (se crea sola)
  shader_files_<id>.txt lista temporal de archivos con shaders (se crea sola)
```

Requisitos: Windows 64 bits, GPU NVIDIA con DirectX 11 y **.NET 10 Runtime** (lo necesita AnimeStudio).

## 3. Flujo de una compilación

1. **Escaneo.** AnimeStudio recorre la carpeta de datos del juego (`--map_op AssetMap`) y la app anota qué archivos contienen shaders. Se hace siempre completo, porque los mini parches agregan archivos sin cambiar la versión del juego.
2. **Extracción.** Para cada archivo, AnimeStudio exporta los shaders en crudo (`--types Shader:Export --export_type Raw`). En Star Rail también exporta los objetos `UnknownType`.
3. **Descompresión.** La app lee cada shader exportado y saca los programas DirectX 11 (formato DXBC). Cada juego guarda sus shaders distinto (sección 4).
4. **Lista de trabajo.** Los programas únicos se guardan en `work\<juego>\shaders.bin`. Se descartan los de DirectX 12 (DXIL), los repetidos y los que no pasan la verificación de integridad.
5. **Compilación.** La app lanza su copia con el nombre del juego (`--warm`) y crea cada shader con Direct3D 11 (pixel, vertex, geometry, hull, domain y compute). Cada 256 shaders espera a la GPU. Si el proceso se cae con un shader, la app lo salta y sigue desde el siguiente.
6. **Limpieza.** Se borran `shaders.bin` y la copia del `.exe`. Quedan solo los registros.
7. **Resultado.** Se guarda en `data\state*.txt`: versión del juego, versión del driver, número de shaders, errores, MB de caché nuevo y tiempo.

## 4. Formatos de shader por juego

| Juego | Cómo guarda los shaders | Qué hace la app |
|---|---|---|
| Genshin Impact | Programas DXBC sin comprimir dentro del objeto Shader | Los busca directamente |
| Zenless Zone Zero | Bloques LZ4 con tablas de offsets y longitudes | `blob::unpack` |
| Star Rail | Tablas por plataforma con diccionario LZ4 y máscara de compresión; los shaders más grandes guardan sus programas en objetos sueltos | `blob::unpackStarRail` y `blob::unpackLoose` |

- Verificación: `dxbc::intact` comprueba el checksum interno (MD5 con variante de DirectX) de cada programa. Un fragmento que solo parece un shader se descarta.
- Star Rail, objetos sueltos: cada uno es `u32 tamaño + bloque LZ4 + pocos bytes`. No dicen qué diccionario usan, así que se prueba cada diccionario hasta que el resultado pase la verificación.

## 5. Detección de cambios

- **Actualización del juego:** compara `game_version` de `config.ini` con la versión compilada. Si cambia, la tarjeta muestra "Game updated: recompile needed".
- **Driver:** si cambia la versión del driver NVIDIA, avisa que hay que recompilar (la caché se invalida con el driver).
- **Mini parches** que no cambian la versión **no se detectan** todavía (pendiente).

## 6. Interfaz

- Ventana redimensionable, con una tarjeta por juego.
- **+ (retirado)
- **Game library:** detecta los juegos instalados con HoYoPlay (registro de Windows y carpetas hermanas) y permite agregarlos. Es la única forma de agregar juegos.
- Cada tarjeta: icono del juego (tomado de su `.exe`), selector de API (DirectX 11 activo; DirectX 12 y Vulkan aparecen como "soon"), Compile/Recompile/Cancel, número de shaders, progreso, tiempo, caché nuevo y errores.
- Menú "···": abrir la carpeta del juego, quitar el juego de la app.
- Los shaders rechazados por el driver se cuentan como **Skipped** y no como error, salvo que sean muchos (más de 1 por mil + 1). Se anotan en `work\<juego>\skipped.txt`.

## 7. Código fuente

| Archivo | Contenido |
|---|---|
| `main.cpp` | Interfaz, hilos de trabajo, escaneo, extracción, estado, detección de cambios |
| `worker.h` | Proceso `--warm`: crea el dispositivo D3D11 y compila los shaders |
| `dxbc.h` | Lectura de contenedores DXBC, verificación de checksum, shader auxiliar para pixel shaders |
| `unity_blob.h` | Decodificador LZ4 y lectores de los formatos de Zenless y Star Rail |
| `app.rc`, `icon.ico` | Icono de la app |

Compilar (desde Linux, con Zig):
```
python3 -m ziglang c++ -target x86_64-windows-gnu -std=c++17 -O2 -municode \
  -Wl,--subsystem,windows src/main.cpp src/app.rc -o CacheSmith.exe \
  -ld3d11 -ldxgi -ldxguid -lgdi32 -luser32 -lshell32 -lole32 -ladvapi32
```
En Windows sirve cualquier MinGW-w64 con los mismos parámetros.

## 8. Datos que guarda la app

- `data\games.txt`: líneas `id=carpeta` (gi, sr, zzz).
- `data\state.txt`, `state_sr.txt`, `state_zzz.txt`: último resultado de cada juego. La primera vez copia lo que haya en `%LOCALAPPDATA%\ShaderWarm` de versiones anteriores.
- No modifica nada dentro de las carpetas de los juegos: solo las lee.

## 9. Resultados de prueba (equipo del autor)

| Juego | Shaders | Tiempo | Errores |
|---|---|---|---|
| Genshin Impact | 103.134 | 7m 55s | 0 |
| Star Rail | 18.927 | 5m 11s | 0 |
| Zenless Zone Zero | 55.087 | 10m 57s | 0 |

El juego se probó con la caché llena en los tres y se notó fluido. Genshin y Zenless muestran 1024 MB de caché nuevo: parece el límite del driver. Si vuelven los tirones, conviene revisar ese límite.

## 10. Pendientes e ideas

- Detectar mini parches comparando tamaño y fecha de los archivos, y escanear solo los nuevos.
- Guardar una lista de archivos tras el primer análisis para recompilar más rápido (se pospuso hasta resolver lo de los mini parches).
- DirectX 12 y Vulkan (aparecen como "soon").
- Para compartirla: archivo de créditos y licencias, y revisar las librerías de terceros de AnimeStudio (por ejemplo FMOD) antes de redistribuirla.

## 11. Licencias

- Código de `src/`: original, sin código de SCSKiller ni de AnimeStudio.
- AnimeStudio: licencia MIT. Su aviso está en `tools\AnimeStudio\LICENSE` y debe acompañar cualquier redistribución.
