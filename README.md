# Rotato — multiview por software (Windows, tarjetas Blackmagic DeckLink)

Toma varias entradas SDI, o una sola con varias cámaras dentro (por ejemplo, una salida multiview de Livegrade), y las compone en la GPU como quieras: side by side, quad, giradas 90° y apiladas para un monitor en vertical… El resultado sale limpio por una salida SDI de la propia tarjeta.

## Descargar

Cada vez que se sube código, GitHub compila Rotato automáticamente. En el repositorio, entra en **Actions**, abre la ejecución más reciente de "Compilar Windows" y descarga **Artifacts → Rotato-windows**. Descomprime el zip y abre `rotato.exe`.

Solo necesitas los drivers **Desktop Video** de Blackmagic. No hace falta configurar la tarjeta: Rotato lee el perfil que tenga activo.

## Probar sin tarjeta

Ejecuta `rotato.exe --demo` (desde una ventana de comandos, o creando un acceso directo con ese argumento). Aparecen tres entradas de prueba generadas, así que puedes usar el editor, los layouts y los recortes sin hardware.

## Uso

La ventana tiene tres zonas.

**Izquierda: tarjetas y conectores.** Aparecen todos los conectores DeckLink con su estado:
- *Libre*, y si la tarjeta lo informa, si hay señal y en qué formato.
- *En uso por otro programa* (por ejemplo, Livegrade capturando o sacando señal).
- *Entrada* con su formato, timecode y una miniatura en directo.
- *Salida* con el formato de salida.

Marca **Entrada** o **Salida** en cada conector. Rotato solo usa los que marques; el resto queda libre para otros programas. A cada entrada puedes ponerle un nombre.

**Centro: la salida en directo, que es también el editor.**
- Haz clic en una capa para seleccionarla, arrástrala para moverla o tira de sus bordes y esquinas para cambiar su tamaño.
- "Imantar a rejilla" ajusta a mitades, tercios, cuartos y sextos.
- Las teclas **1-9** cambian de layout en vivo.

**Derecha: layouts, capas y salida.**
- **Layouts:** crea, duplica o borra layouts, o parte de una plantilla (side by side, quad, 2 o 3 apiladas en vertical, pantalla completa).
- **Capa seleccionada:**
  - **Entrada:** qué entrada muestra.
  - **Rotación:** 0, 90, 180 o 270°.
  - **Encaje:** entera, llenar o estirar.
  - **Recortar una zona de la entrada:** aparece la imagen de la entrada con un recuadro que puedes mover y redimensionar. Así se separan las cámaras de un multiview de Livegrade o se quitan los menús de cámara. Puedes sacar varias capas de la misma entrada.
- **Salida:**
  - **Formato:** automático (sigue a la primera entrada) o fijo, de 23,98 a 60, en 1080 o 2160.
  - **Escalado:** Lanczos-3 con anti-ringing, o píxel exacto, ideal para ×2 de 1080 a 2160.
  - **Pre-enfoque:** para monitores 4K que reciben 1080.
  - **Preroll:** latencia de la salida.

Todo se guarda solo en `rotato.ini`, junto al programa. Al volver a abrir Rotato, reabre las mismas entradas y la misma salida.

## Notas

- **Monitor girado:** las plantillas "apiladas" están pensadas para girar el monitor 90° a la izquierda. Si lo giras hacia el otro lado, usa 270° y cambia el orden de las capas.
- **Cadencias distintas:** una entrada a una cadencia distinta de la de la salida funciona repitiendo o descartando fotogramas. La lista lo avisa.
- **Interlazado:** las fuentes 1080i se desentrelazan automáticamente.
- **Latencia:** son unos 2 fotogramas con preroll 2. Si la barra inferior muestra fotogramas tardíos, sube a 3.
- **Sin IA en el escalado:** a propósito. Inventaría detalle y podría hacer que un plano desenfocado pareciera enfocado.

## Compilar tú mismo (opcional)

Necesitas Visual Studio Community (2022 o posterior) con "Desarrollo para el escritorio con C++". Abre "Developer Command Prompt for VS" en esta carpeta y ejecuta `compilar.bat`. Las cabeceras del Desktop Video SDK 16.6 están incluidas en `third_party/decklink-sdk`, con la licencia de Blackmagic que permite redistribuirlas. La interfaz (Dear ImGui) se descarga sola al compilar.

## Siguientes pasos

1. LUT 3D .cube de 65 puntos por entrada.
2. Etiquetas y timecode sobre la imagen; marcos de tally.
3. Pipeline en 10 bits.
4. Modo "alineado por timecode".
5. Soporte AJA (SDK NTV2).
6. Varias salidas con layouts distintos.
7. Versión nativa macOS (Metal + SwiftUI).

## Código

- `src/main.cpp`: la interfaz y la gestión de dispositivos.
- `src/Config.*`: configuración y geometría de las capas. Es portable a macOS.
- `src/DeckLinkIO.*`: captura, salida y estado de los dispositivos DeckLink. La API es casi idéntica en macOS.
- `src/Compositor.*` y `src/Shaders.h`: composición en GPU (Direct3D 11 y HLSL). Es la parte que se reescribe en Metal.
