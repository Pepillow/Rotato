# Rotato — multiview por software, prototipo 0.1 (Windows + DeckLink Duo 2)

Toma varias entradas SDI, las compone en la GPU como quieras (side by side, quad, giradas 90° y apiladas…) y saca el resultado limpio por una salida SDI de la propia tarjeta. No usa las salidas de vídeo del ordenador.

## Qué hace esta versión

- Hasta 3 entradas + 1 salida con la Duo 2 (con tarjetas más grandes, más entradas).
- Detección automática del formato de cada entrada: 23,98 / 24 / 25 / 29,97 / 30 / 50 / 59,94 / 60, progresivo, PsF o entrelazado. Si una cámara cambia de formato, la entrada se readapta sola.
- Desentrelazado automático para fuentes 1080i.
- Layouts con posición, tamaño, recorte/zoom y rotación 0/90/180/270 por capa. Se cambian en vivo con las teclas 1-9.
- Escalado Lanczos-3 con anti-ringing: al reducir conserva el detalle fino sin aliasing y al ampliar no crea halos. Hay un modo "píxel exacto" para ampliaciones ×2 (1080→2160) sin ninguna interpolación. No se usan escaladores con IA a propósito: inventan detalle y pueden hacer que un plano desenfocado parezca enfocado.
- Pre-enfoque ajustable en vivo (+/-), para compensar el reescalador de un monitor 4K que recibe 1080.
- Timecode RP188 de cada entrada, mostrado en la consola.
- Contadores de fotogramas tardíos o perdidos, y tiempo de render por fotograma.

## Descargar el programa ya compilado

Cada vez que se sube código, GitHub lo compila para Windows automáticamente. En el repositorio, entra en **Actions** → la ejecución más reciente de "Compilar Windows" → **Artifacts** → `Rotato-windows`. Descomprime el zip: dentro están `multiview.exe` y `multiview.ini`. Solo necesitas tener instalados los drivers Desktop Video.

## 1. Preparación para compilar tú mismo (opcional)

1. **Drivers Desktop Video** de Blackmagic instalados (ya los tendrás).
2. **Desktop Video SDK**: no hace falta descargarlo, porque las cabeceras de la versión 16.6 están en `third_party/decklink-sdk` (con su licencia de Blackmagic, que permite redistribuirlas).
3. **Visual Studio Community (2022 o posterior)** (gratis) con la carga de trabajo "Desarrollo para el escritorio con C++". Ya incluye CMake.
4. **Configura la Duo 2**: abre *Blackmagic Desktop Video Setup* → Duo 2 → elige el perfil de **4 sub-dispositivos en half duplex**. Así cada conector SDI es un dispositivo independiente.

## 2. Compilar

Abre "Developer Command Prompt for VS", ve a esta carpeta y ejecuta:

```
compilar.bat
```

El ejecutable queda en `build\Release\multiview.exe`, con `multiview.ini` al lado.

## 3. Usar

1. Lista los dispositivos y anota los números:
   ```
   build\Release\multiview.exe --list
   ```
2. Edita `build\Release\multiview.ini`: qué dispositivo es cada entrada y cuál es la salida (por defecto, entradas 0, 1 y 2 y salida 3). Ahí están también los layouts, explicados.
3. Ejecuta `multiview.exe`.

| Tecla | Acción |
|---|---|
| 1-9 | Cambiar de layout |
| s | Alternar escalado Lanczos-3 / píxel exacto |
| f | Guardar un fotograma de cada entrada (`entrada_N.bmp`) para medir recortes |
| + / - | Más o menos pre-enfoque |
| r | Recargar `multiview.ini` sin parar la salida (recortes, zoom, layouts, pre-enfoque) |
| q | Salir |

**Monitor girado:** el layout 3 está pensado para girar el monitor 90° a la izquierda (la parte de arriba del panel queda a la izquierda). Si lo giras hacia el otro lado, cambia `rot=90` por `rot=270` e intercambia las dos celdas.

**Varias imágenes desde una sola entrada (por ejemplo, Livegrade):** si una salida de Livegrade (Library/multiview) trae dos cámaras en un mismo cuadro, ya con el look, conéctala a una entrada y crea una capa por cámara con su propio recorte (`croppx=x,y,w,h` en píxeles o `crop=` en fracciones). Cada capa se gira y se coloca por separado. Pulsa `f` para guardar `entrada_N.bmp` y medir los píxeles en cualquier editor de imagen. El layout 6 del `.ini` es un ejemplo. Ten en cuenta que esas imágenes ya vienen reducidas por Livegrade (960×540 en un side by side), así que en el layout girado se amplían un poco (×1,125), y que la latencia de Livegrade se suma a la de Rotato.

**Menús de cámara:** en cada `[input]`, `zoom = 1.08` recorta un 8 % centrado. Para un recorte exacto usa `crop = x y ancho alto`.

## 4. Medir la latencia

Pon un cronómetro con milésimas en una pantalla y apunta una cámara hacia él. Haz una foto que recoja a la vez el cronómetro real y el monitor de salida del multiview. La diferencia entre los dos es la latencia total: cámara + multiview + monitor. Compárala con la misma cámara conectada directamente al monitor; la diferencia es lo que añade el programa.

- `preroll = 2` es lo más bajo que suele funcionar estable. Si los contadores "tarde/perdidos" suben, prueba con 3.
- El tiempo de render que aparece en pantalla debería estar muy por debajo de 1 ms en cualquier gráfica moderna.

## Limitaciones conocidas de esta versión

- La salida usa la cadencia de la primera entrada (o la fija que pongas). Las entradas a otra cadencia repiten o descartan fotogramas, y la consola lo avisa.
- Trabaja en 8 bits YUV. El paso a 10 bits está previsto.
- No hay etiquetas ni timecode grabados sobre la imagen todavía, solo en la consola.
- No hay alineación por timecode. Ahora mismo el modo es de mínima latencia: cada entrada muestra su último fotograma.

## Siguientes pasos

1. LUT 3D .cube de 65 puntos por entrada.
2. Etiquetas y timecode sobre la imagen; marcos de tally.
3. Pipeline en 10 bits.
4. Modo "alineado por timecode".
5. Soporte AJA (SDK NTV2).
6. Interfaz gráfica para editar layouts arrastrando.
7. Versión nativa macOS: la configuración y la capa DeckLink se reutilizan; el compositor pasa de Direct3D a Metal.

## Estructura del código

- `src/Config.*`: lectura de la configuración y geometría de las capas. Es portable y se reutiliza en macOS.
- `src/DeckLinkIO.*`: captura y salida con la API DeckLink, que es casi idéntica en macOS.
- `src/Compositor.*` y `src/Shaders.h`: composición en GPU (Direct3D 11 y HLSL), la parte que se reescribe en Metal.
- `src/main.cpp`: arranque, consola y teclado.
