# Rotato — multiview por software (Windows, tarjetas Blackmagic DeckLink y AJA)

Toma varias entradas SDI, o una sola señal multiview con varias cámaras dentro, y las compone en la GPU como quieras: side by side, quad, giradas 90° y apiladas para un monitor en vertical… El resultado sale limpio por una salida SDI de la propia tarjeta.

## Descargar

Cada vez que se sube código, GitHub compila Rotato automáticamente. En el repositorio, entra en **Actions**, abre la ejecución más reciente de "Compilar Windows" y descarga **Artifacts → Rotato-windows**. Descomprime el zip y abre `Rotato.exe`.

Solo necesitas los drivers de tu tarjeta:

- **Blackmagic** (DeckLink, UltraStudio): **Desktop Video** 14.3 o posterior. No hace falta configurar la tarjeta: Rotato lee el perfil que tenga activo.
- **AJA** (Kona, Corvid, Io por Thunderbolt...): **AJA Desktop Software** (el driver NTV2). Rotato usa el SDK 18.0, así que lo ideal es la versión 18.x del driver; con versiones anteriores suele funcionar, pero AJA no lo garantiza. Las tomas SDI bidireccionales (Kona 4, Kona 5, Corvid 44, Io 4K Plus...) aparecen una vez, como entrada o salida según las uses; las que son solo de entrada o solo de salida aparecen como "SDI In" y "SDI Out". Las entradas HDMI de los equipos que las tienen también se pueden usar.

Puedes tener tarjetas de las dos marcas a la vez. Cada entrada recuerda su conector aunque cambie el orden de las tarjetas o desconectes un equipo Thunderbolt.

## Probar sin tarjeta

Ejecuta `Rotato.exe --demo` (desde una ventana de comandos, o creando un acceso directo con ese argumento). Aparecen tres entradas de prueba generadas, así que puedes usar el editor, los layouts y los recortes sin hardware.

## Uso

- **Barra superior:** los layouts son pestañas (teclas 1-9). Doble clic para renombrar; clic derecho para renombrar, duplicar, guardar como plantilla o borrar; arrastra una pestaña para moverla de sitio (la tecla sigue la posición). Con **+** creas uno nuevo desde una plantilla, desde una rejilla de columnas × filas (horizontal, o vertical para un monitor girado) o vacío. Los botones **Entradas** y **Capas** muestran u ocultan los paneles laterales.
- **Panel izquierdo, Entradas:** con "+ Añadir entrada" creas una por cámara o señal y eliges su conector. Mientras eliges, ves un preview de la señal; al pulsar **Listo** queda en una línea con el conector y el formato. Las entradas son globales: la Entrada 1 es la misma en todos los layouts.
- **Panel izquierdo, Salida:** conector de salida (solo los libres) y formato.
- **Centro:** la salida en directo y el editor. Haz clic en una capa para seleccionarla, arrástrala o tira de sus bordes. **Supr** o **Retroceso** la borra. La imagen de cada capa siempre entra entera en su recuadro, sin deformarse; para llenarlo, recórtala.
- **Panel derecho, Layout:** nombre y, en la misma línea, guardar, restablecer y borrar. Cuando modificas un layout, la pestaña muestra un punto (•). **Guardar** fija esa versión como su punto de **Restablecer**, también en los layouts creados desde cero. Duplicar y Guardar como plantilla (aparece en **+ → Mis plantillas**) están en el clic derecho de la pestaña.
- **Panel derecho, Capas:** cada capa tiene número y color propios ("Capa 2 · Cam B"). La primera de la lista es la que queda delante; arrastra una capa arriba o abajo para cambiar el orden. Debajo, añadir, duplicar y borrar. La lista indica qué capas llevan LUT o escalado propio.
- **Panel derecho, Capa seleccionada:**
  - Entrada, rotación (girar 90° a la izquierda o a la derecha) y posición.
  - **Dividir multiview:** si la entrada es una señal multiview (2 lado a lado, con o sin bandas negras, 2 arriba y abajo, o quad), crea una capa por cámara con su recorte. Las cámaras que no quieras se borran sin más: solo se dibuja lo que recorta cada capa.
  - **Recortar:** recuadro sobre la imagen de la entrada. Con **Mantener proporción** (activado por defecto) conserva la forma de la imagen y funciona como un zoom sin deformar. Al desactivar "Recortar" el recuadro se recuerda. El icono junto a Mantener proporción vuelve a la imagen completa.
- **Escalado de cada capa** (panel derecho, en la capa): un preset elige el filtro, la nitidez y el anti-ringing. **Automático** usa *Neutro* cuando la capa sale 1:1, *Reducción* al reducir y *Ampliación* al ampliar; la capa muestra cuánto se escala ("ampliada ×2,00"). Los presets están enlazados: si cambias uno, cambian todas las capas que lo usan en todos los layouts. En **Ajustar...** se tocan los valores de una capa ("modificado"), se guardan en el preset o como preset nuevo. Los valores de serie están medidos: al ampliar, Lanczos pierde detalle solo en el tramo más fino (queda en 0,79 al 80 % del límite de la fuente) y una nitidez de 0,20 lo deja plano sin pasarse; al reducir basta 0,10; a 1:1 no se pierde nada y la nitidez va a 0. Por encima de eso la imagen sale con más definición que el original y puede engañar al juzgar el foco (Rotato lo avisa).
- **LUT de cada capa:** un .cube de 17, 33 o 65 puntos (también LUT 1D). Se aplica a la imagen de la entrada antes de escalar, con interpolación tetraédrica y sin retraso; varias capas de la misma entrada pueden llevar LUTs distintos (por ejemplo, un quad con cuatro looks). Los LUT cargados quedan en una lista para usarlos en otras capas.
- **Copiar y pegar capas:** Ctrl+C / Ctrl+V (Cmd en Mac) copian una capa con todo (entrada, posición, recorte, escalado, LUT). Pegada en el mismo layout aparece un poco desplazada; en otro layout, en la misma posición. Ctrl+D o el botón **Duplicar** la duplican.
- **Ajustes de la tarjeta** (panel izquierdo, bajo Salida): profundidad (10 bits por defecto, en entrada y salida) y preroll. La vista previa muestra la salida tal como sale, reducida. Si el ordenador no llega a componer a tiempo, la barra de abajo se pone en ámbar.

Todo se guarda solo en `%APPDATA%\Rotato\rotato.ini` (la carpeta de ajustes de tu usuario; para abrirla, escribe `%APPDATA%\Rotato` en la barra del Explorador). Si tenías un `rotato.ini` junto al programa de una versión anterior, se traslada allí automáticamente.

## Notas

- **Monitor girado:** las plantillas "apiladas" están pensadas para girar el monitor 90° a la izquierda. Si lo giras hacia el otro lado, usa 270° y cambia el orden de las capas.
- **Cadencias distintas:** una entrada a una cadencia distinta de la de la salida funciona repitiendo o descartando fotogramas. La lista lo avisa.
- **Interlazado:** las fuentes 1080i se desentrelazan automáticamente.
- **Latencia:** son unos 2 fotogramas con preroll 2. Si la barra inferior muestra fotogramas tardíos, sube a 3.
- **Sin IA en el escalado:** a propósito. Inventaría detalle y podría hacer que un plano desenfocado pareciera enfocado.
- **AJA:** Rotato comparte la tarjeta con otros programas, como en DeckLink: solo usa las tomas y los canales que nadie más está usando, y las tomas ocupadas aparecen "en uso por otro programa". Si otro programa reserva la tarjeta entera (algunos lo hacen), Rotato no la toca. Las salidas AJA se enganchan a la entrada de referencia si le llega señal (genlock).
- **4K en AJA:** por una sola toma 12G-SDI, en las tarjetas que lo permiten (Kona 5, Corvid 44 12G, Kona X...), tanto en entrada como en salida. En las tarjetas sin 12G (Kona 4, Corvid 88, Io 4K Plus...) el 4K necesita cuatro cables (quad link) y Rotato aún no lo hace: la salida 4K pasa a su 1080 equivalente. AJA tampoco tiene todavía salida HDMI en Rotato.

## Compilar tú mismo (opcional)

Necesitas Visual Studio Community (2022 o posterior) con "Desarrollo para el escritorio con C++". Abre "Developer Command Prompt for VS" en esta carpeta y ejecuta `compilar.bat`. Las cabeceras del Desktop Video SDK 16.6 están incluidas en `third_party/decklink-sdk`, con la licencia de Blackmagic que permite redistribuirlas. La interfaz (Dear ImGui) y el SDK de AJA (libajantv2, licencia MIT) se descargan solos al compilar.

## Siguientes pasos

1. Varias salidas con layouts distintos.
2. Etiquetas y timecode sobre la imagen; marcos de tally.
3. Modo "alineado por timecode".
4. AJA: 4K por cuatro cables (quad link) y salida HDMI.
5. Versión nativa macOS (Metal + SwiftUI).

## Código

- `src/main.cpp`: la interfaz y la gestión de dispositivos.
- `src/Config.*`: configuración y geometría de las capas. Es portable a macOS.
- `src/VideoIO.h`: conectores, captura y salida independientes del fabricante. El resto del programa solo usa esto.
- `src/DeckLinkIO.*`: Blackmagic DeckLink. La API es casi idéntica en macOS.
- `src/AjaIO.cpp`: AJA (Kona, Corvid, Io) con libajantv2, que también funciona en macOS.
- `src/Compositor.*` y `src/Shaders.h`: composición en GPU (Direct3D 11 y HLSL): escalado con nitidez integrada, LUTs. Es la parte que se reescribe en Metal.
- `src/Lut.*`: lector de .cube e interpolación tetraédrica (portable).
