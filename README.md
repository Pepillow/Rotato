# Rotato — multiview por software (Windows, tarjetas Blackmagic DeckLink)

Toma varias entradas SDI, o una sola con varias cámaras dentro (por ejemplo, una salida multiview de Livegrade), y las compone en la GPU como quieras: side by side, quad, giradas 90° y apiladas para un monitor en vertical… El resultado sale limpio por una salida SDI de la propia tarjeta.

## Descargar

Cada vez que se sube código, GitHub compila Rotato automáticamente. En el repositorio, entra en **Actions**, abre la ejecución más reciente de "Compilar Windows" y descarga **Artifacts → Rotato-windows**. Descomprime el zip y abre `rotato.exe`.

Solo necesitas los drivers **Desktop Video** de Blackmagic. No hace falta configurar la tarjeta: Rotato lee el perfil que tenga activo.

## Probar sin tarjeta

Ejecuta `rotato.exe --demo` (desde una ventana de comandos, o creando un acceso directo con ese argumento). Aparecen tres entradas de prueba generadas, así que puedes usar el editor, los layouts y los recortes sin hardware.

## Uso

La ventana tiene tres zonas.

**Izquierda: entradas y salida** (como en Livegrade).
- **Entradas:** con "Añadir entrada" creas una entrada por cámara o señal. Cada entrada tiene un nombre (Cam A…), un selector de conector y un recuadro de preview.
  - El selector solo deja elegir los conectores disponibles. Los que usa otro programa o ya son otra entrada aparecen desactivados, con el motivo.
  - Al elegir un conector, el recuadro muestra su imagen, el formato y el timecode, para que sepas qué señal estás metiendo.
- **Las entradas son globales:** la Entrada 1 es la misma en todos los layouts.
- **Salida:** eliges el conector de salida (solo los libres) y el formato. El recuadro muestra lo que sale.
- **Sin señal:** si una entrada pierde la señal, se ve en negro con el aviso, nunca congelada. Si la captura se queda colgada (por ejemplo, cuando otro programa acaba de soltar el conector), Rotato la vuelve a abrir solo.

**Centro: la salida en directo, que es también el editor.**
- Haz clic en una capa para seleccionarla, arrástrala para moverla o tira de sus bordes y esquinas para cambiar su tamaño.
- Las capas no pueden salir del lienzo.
- "Imantar a rejilla" ajusta a mitades, tercios, cuartos y sextos.
- Las teclas **1-9** cambian de layout en vivo.

**Derecha: layouts, capas y salida.**
- **Layouts:** "Nuevo..." parte de una plantilla (side by side, quad, 2 o 3 apiladas en vertical, pantalla completa) o de un layout vacío. "Restablecer" devuelve posición, tamaño y rotación a los de la plantilla, sin tocar entradas, recortes ni salida.
- **Capa seleccionada:**
  - **Entrada:** qué entrada muestra.
  - **Rotación:** 0, 90, 180 o 270°.
  - **Encaje:** entera, llenar o estirar.
  - **Recortar una zona de la entrada:** aparece la imagen de esa entrada con un recuadro que puedes mover y redimensionar. Así se separan las cámaras de un multiview de Livegrade o se quitan los menús de cámara.
- **Salida:**
  - **Conector:** solo ofrece los conectores con salida que no están en uso.
  - **Formato:** automático (sigue a la primera entrada con señal) o fijo.
  - **Escalado:** Lanczos-3 o píxel exacto.
  - **Pre-enfoque.**
  - **Preroll:** latencia de la salida.

Todo se guarda solo en `rotato.ini`, junto al programa.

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
