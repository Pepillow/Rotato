# Rotato — multiview por software (Windows y macOS, tarjetas Blackmagic DeckLink y AJA)

Toma varias entradas SDI, o una sola señal multiview con varias cámaras dentro, y las compone en la GPU como quieras: side by side, quad, giradas 90° y apiladas para un monitor en vertical… El resultado sale limpio por una salida SDI de la propia tarjeta.

## Descargar

Cada vez que se sube código, GitHub compila Rotato automáticamente para las dos plataformas. En el repositorio, entra en **Actions**:

- **Windows:** abre la ejecución más reciente de "Compilar Windows" y descarga **Artifacts → Rotato-windows**. Descomprime el zip y abre `Rotato.exe`.
- **macOS:** abre la más reciente de "Compilar macOS" y descarga **Artifacts → Rotato-macos**. Dentro está `Rotato-macos.zip`; descomprímelo y arrastra `Rotato.app` a Aplicaciones. Es una sola app para Mac con Apple Silicon e Intel (macOS 11 o posterior). Como no está firmada por un desarrollador de Apple, la primera vez macOS no la deja abrir: ve a **Ajustes del Sistema → Privacidad y seguridad**, baja hasta el aviso de Rotato y pulsa **Abrir igualmente**.

Solo necesitas los drivers de tu tarjeta:

- **Blackmagic** (DeckLink, UltraStudio): **Desktop Video** 14.3 o posterior. No hace falta configurar la tarjeta: Rotato lee el perfil que tenga activo.
- **AJA** (Kona, Corvid, Io por Thunderbolt...): **AJA Desktop Software** (el driver NTV2). Rotato usa el SDK 18.0, así que lo ideal es la versión 18.x del driver; con versiones anteriores suele funcionar, pero AJA no lo garantiza. Las tomas SDI bidireccionales (Kona 4, Kona 5, Corvid 44, Io 4K Plus...) aparecen una vez, como entrada o salida según las uses; las que son solo de entrada o solo de salida aparecen como "SDI In" y "SDI Out". Las entradas HDMI de los equipos que las tienen también se pueden usar.

En Mac, las tarjetas PCIe dentro de una caja Thunderbolt (Sonnet Echo y similares) funcionan igual que en un PC; los drivers de macOS de Blackmagic y AJA pueden pedir permiso la primera vez en Privacidad y seguridad.

Puedes tener tarjetas de las dos marcas a la vez. Cada entrada recuerda su conector aunque cambie el orden de las tarjetas o desconectes un equipo Thunderbolt.

## Probar sin tarjeta

Ejecuta `Rotato.exe --demo` (desde una ventana de comandos, o creando un acceso directo con ese argumento). En Mac, desde Terminal: `/Applications/Rotato.app/Contents/MacOS/Rotato --demo`. Aparecen tres entradas de prueba generadas, así que puedes usar el editor, los layouts y los recortes sin hardware.

## Uso

- **Barra superior:** los layouts son pestañas (teclas 1-9). Doble clic para renombrar; clic derecho para renombrar, duplicar, guardar como plantilla o borrar; arrastra una pestaña para moverla de sitio (la tecla sigue la posición). Con **+** creas uno nuevo desde una plantilla, desde una rejilla de columnas × filas (horizontal, o vertical para un monitor girado) o vacío. Los botones **Entradas** y **Capas** muestran u ocultan los paneles laterales.
- **Panel izquierdo, Entradas:** con "+ Añadir entrada" creas una por cámara o señal y eliges su conector. Mientras eliges, ves un preview de la señal; al pulsar **Listo** queda en una línea con el conector y el formato. Las entradas son globales: la Entrada 1 es la misma en todos los layouts.
- **Panel izquierdo, Salida:** conector de salida (solo los libres) y formato.
- **Centro:** la salida en directo y el editor. Haz clic en una capa para seleccionarla, arrástrala o tira de sus bordes. **Supr** o **Retroceso** la borra (en Mac, la tecla **Borrar**). La imagen de cada capa siempre entra entera en su recuadro, sin deformarse; para llenarlo, recórtala.
- **Panel derecho, Layout:** nombre y, en la misma línea, guardar, restablecer y borrar. Cuando modificas un layout, la pestaña muestra un punto (•). **Guardar** fija esa versión como su punto de **Restablecer**, también en los layouts creados desde cero. Duplicar y Guardar como plantilla (aparece en **+ → Mis plantillas**) están en el clic derecho de la pestaña.
- **Panel derecho, Capas:** cada capa tiene número y color propios ("Capa 2 · Cam B"). La primera de la lista es la que queda delante; arrastra una capa arriba o abajo para cambiar el orden. Debajo, añadir, duplicar y borrar. La lista indica qué capas llevan LUT o escalado propio.
- **Panel derecho, Capa seleccionada:**
  - Entrada, rotación (girar 90° a la izquierda o a la derecha) y posición.
  - **Dividir multiview:** si la entrada es una señal multiview (2 lado a lado, con o sin bandas negras, 2 arriba y abajo, o quad), crea una capa por cámara con su recorte. Las cámaras que no quieras se borran sin más: solo se dibuja lo que recorta cada capa.
  - **Recortar:** recuadro sobre la imagen de la entrada. Con **Mantener proporción** (activado por defecto) conserva la forma de la imagen y funciona como un zoom sin deformar. Al desactivar "Recortar" el recuadro se recuerda. El icono junto a Mantener proporción vuelve a la imagen completa.
- **Escalado de cada capa** (panel derecho, en la capa): un preset elige el filtro, la nitidez y el anti-ringing. **Automático** usa *Neutro* cuando la capa sale 1:1, *Reducción* al reducir y *Ampliación* al ampliar; la capa muestra cuánto se escala ("ampliada ×2,00"). Los presets están enlazados: si cambias uno, cambian todas las capas que lo usan en todos los layouts. En **Ajustar...** se tocan los valores de una capa ("modificado"), se guardan en el preset o como preset nuevo. Los valores de serie están medidos: al ampliar, Lanczos pierde detalle solo en el tramo más fino (queda en 0,79 al 80 % del límite de la fuente) y una nitidez de 0,20 lo deja plano sin pasarse; al reducir basta 0,10; a 1:1 no se pierde nada y la nitidez va a 0. Por encima de eso la imagen sale con más definición que el original y puede engañar al juzgar el foco (Rotato lo avisa).
- **LUT de cada capa:** un .cube de 17, 33 o 65 puntos (también LUT 1D). Se aplica a la imagen de la entrada antes de escalar, con interpolación tetraédrica y sin retraso; varias capas de la misma entrada pueden llevar LUTs distintos (por ejemplo, un quad con cuatro looks). Los LUT cargados quedan en una lista para usarlos en otras capas.
- **False Color:** en la capa, marca **False Color**. En la entrada eliges su **curva** (ARRI LogC3 y LogC4, Sony S-Log3, Panasonic V-Log, Canon Log 2 y 3, RED Log3G10, Apple Log, DJI D-Log, Blackmagic Film Gen 5, Leica L-Log, Fujifilm F-Log y F-Log2, GoPro GP-Log2, y GP-Log y Protune Flat de las HERO (curvas reconstruidas por la comunidad), o Rec 709), la **cámara** y el **EI** (las ISO nativas de cada cámara salen marcadas). Con una curva log se puede medir en **Stops** respecto al gris medio o en **IRE** (% de la señal log, con el aviso en el quemado del sensor); con Rec 709, solo en IRE (el aviso empieza en el 100 % menos el margen). Si una entrada pasa a Rec 709, sus capas en Stops pasan solas a la escala IRE por defecto. Se calcula píxel a píxel, sin LUT intermedio, sobre la misma señal que recibe el LUT, leída con el **rango de la señal** de la entrada (Legal o Full). Con **Editar** se abre la ventana **False Color**, que manda sobre la capa que la abrió: la escala que elijas allí es la de la capa. La barra viene separada por Stops: cambia el color de cada tramo, únelos, divídelos en mitades o tercios, o arrastra sus bordes blancos (pasos de 1/10 de Stop o 1 IRE). Cada tramo puede llevar un color, la imagen en gris o un **degradado** hacia el siguiente, con su ancho ajustable. Un tramo puede ir **anclado al quemado**: conserva su sitio y su anchura con la entrada de referencia y, con otra cámara, se mueve con su quemado (un amarillo de 1 a 2/3 de Stop antes del quemado cae ahí en cada cámara); **Copiar altas luces a...** los pasa a otras escalas. El **aviso de quemado** va pegado al quemado del sensor y además pinta cualquier píxel con un canal R, G o B quemado. El quemado viene publicado por el fabricante para ARRI (según el EI; en la ALEXA 35 también el ruido de fondo hasta EI 3200) y para las DJI Zenmuse X9-6K y X9-8K (Ronin 4D 8K e Inspire 3; esta, con **DR Expansion / Boost**, que solo aparece en las cámaras que lo tienen; en la ALEXA 35 está **Enhanced Sensitivity**, que no cambia el quemado y deja el ruido sin dato publicado). Para lo demás, pon el EI de la cámara y pulsa **Medir saturación** con algo quemado en cuadro, y **Medir umbral** con la tapa puesta: cada medida se guarda para su EI y modo (en un EI sin medir se usa la de la ISO nativa, o la del EI más cercano, con un aviso), y se apunta en `Mediciones False Color.csv` en la carpeta de ajustes. Importa escalas **.tfc4 de Nobe OmniScope** y exporta a .tfc4 o a .cube (33 o 65 puntos). Trae también las escalas IRE de ARRI y RED para señales Rec 709, y cualquier escala puede ser la **de por defecto**. Las escalas del usuario se guardan además como archivos en la carpeta `False Color` de los ajustes, para copiarlas a otro ordenador.
- **Leyenda:** con False Color activo, marca **Leyenda** en la capa: añade la barra (colores y Stops o IRE) como una capa más, que se mueve y escala como las demás y sigue a su capa.
- **Ocultar capas:** el ojo junto a cada capa la oculta sin borrarla.
- **Ventanas virtuales:** debajo del lienzo, **+** crea una ventana (hasta 4), cada una con el layout que elijas, para llevarla a otro monitor del ordenador. Doble clic (o F) la pone a pantalla completa y Esc la devuelve a ventana; el lienzo toma el tamaño de la ventana. La salida SDI sigue con su layout.
- **Botón derecho en el lienzo:** copiar, pegar, duplicar, ocultar y borrar la capa que hay debajo.
- **LUTs:** las LUTs de fabricante de log a Rec 709 (ARRI, Sony, Panasonic, Canon, RED, Apple, Blackmagic, DJI, Leica y Fujifilm, y GoPro: GP-Log y GP-Log2 de GoPro, y Protune Flat con +2 EV generada desde [protune-transforms](https://github.com/xtremestuff/protune-transforms), licencia MIT) vienen con Rotato y se copian al arrancar a la carpeta `LUTs` de los ajustes (`%APPDATA%\Rotato\LUTs` en Windows, `~/Library/Application Support/Rotato/LUTs` en Mac); si una versión nueva trae LUTs nuevas o cambiadas, se actualizan solas, y las que ya no trae se quitan si no las has cambiado; las tuyas no se tocan. En el LUT de cada capa, **Carpeta de LUTs** lo muestra todo, agrupado por subcarpetas.
- **Copiar y pegar capas:** Ctrl+C / Ctrl+V (Cmd en Mac) copian una capa con todo (entrada, posición, recorte, escalado, LUT). Pegada en el mismo layout aparece un poco desplazada; en otro layout, en la misma posición. Ctrl+D o el botón **Duplicar** la duplican.
- **Ajustes de la tarjeta** (panel izquierdo, bajo Salida): profundidad (10 bits por defecto, en entrada y salida) y preroll. La vista previa muestra la salida tal como sale, reducida. Si el ordenador no llega a componer a tiempo, la barra de abajo se pone en ámbar.

Todo se guarda solo. En Windows, en `%APPDATA%\Rotato\rotato.ini` (para abrir la carpeta, escribe `%APPDATA%\Rotato` en la barra del Explorador); si tenías un `rotato.ini` junto al programa de una versión anterior, se traslada allí automáticamente. En Mac, en `~/Library/Application Support/Rotato/rotato.ini` (en el Finder: Ir → Ir a la carpeta…).

## Notas

- **Monitor girado:** las plantillas "apiladas" están pensadas para girar el monitor 90° a la izquierda. Si lo giras hacia el otro lado, usa 270° y cambia el orden de las capas.
- **Cadencias distintas:** una entrada a una cadencia distinta de la de la salida funciona repitiendo o descartando fotogramas. La lista lo avisa.
- **Interlazado:** las fuentes 1080i se desentrelazan automáticamente.
- **Latencia:** son unos 2 fotogramas con preroll 2. Si la barra inferior muestra fotogramas tardíos, sube a 3.
- **Sin IA en el escalado:** a propósito. Inventaría detalle y podría hacer que un plano desenfocado pareciera enfocado.
- **AJA:** Rotato comparte la tarjeta con otros programas, como en DeckLink: solo usa las tomas y los canales que nadie más está usando, y las tomas ocupadas aparecen "en uso por otro programa". Si otro programa reserva la tarjeta entera (algunos lo hacen), Rotato no la toca. Las salidas AJA se enganchan a la entrada de referencia si le llega señal (genlock).
- **Si Rotato se cierra a la fuerza** (Administrador de tareas, Forzar salida, un fallo): una segunda copia invisible, el vigilante, pone la salida en negro en vez de dejar el último fotograma congelado. Al volver a abrir Rotato, los canales de AJA que quedaron en marcha sin nadie que los use se liberan solos.
- **4K en AJA:** por una sola toma 12G-SDI, en las tarjetas que lo permiten (Kona 5, Corvid 44 12G, Kona X...), tanto en entrada como en salida. **Kona 5:** con su firmware "4K" no hay 4K por un cable en cualquier toma; carga el firmware **"KONA 5 (8K)"** en AJA Control Panel → Firmware (el cambio es rápido) y el 4K sale por cualquier SDI, manteniendo las entradas HD. Rotato avisa del motivo si no puede sacar 4K. En las tarjetas sin 12G (Kona 4, Corvid 88, Io 4K Plus...) el 4K necesita cuatro cables (quad link) y Rotato aún no lo hace: la salida 4K pasa a su 1080 equivalente. AJA tampoco tiene todavía salida HDMI en Rotato.

## Compilar tú mismo (opcional)

- **Windows:** necesitas Visual Studio Community (2022 o posterior) con "Desarrollo para el escritorio con C++". Abre "Developer Command Prompt for VS" en esta carpeta y ejecuta `compilar.bat`.
- **macOS:** con Xcode (o sus herramientas de línea de comandos) y CMake: `cmake -B build -DCMAKE_BUILD_TYPE=Release` y `cmake --build build`. Sale `build/Rotato.app`.

 Las cabeceras del Desktop Video SDK 16.6 (Windows y Mac) están incluidas en `third_party/decklink-sdk`, con la licencia de Blackmagic que permite redistribuirlas. La interfaz (Dear ImGui), la ventana en Mac (GLFW) y el SDK de AJA (libajantv2, licencia MIT) se descargan solos al compilar. En Mac la interfaz usa la fuente Inter (licencia OFL) e iconos de Lucide (licencia ISC), incluidos en `resources`.

## Siguientes pasos

1. Varias salidas con layouts distintos.
2. Etiquetas y timecode sobre la imagen; marcos de tally.
3. Modo "alineado por timecode".
4. AJA: 4K por cuatro cables (quad link) y salida HDMI.

## Código

- `src/App.cpp`: la interfaz y la gestión de dispositivos, igual en las dos plataformas.
- `src/Platform.h`: lo que depende del sistema (ventana, diálogos, rutas, vigilante): `PlatformWin.cpp` (Win32 + Direct3D 11) y `PlatformMac.mm` (GLFW + Metal).
- `src/Config.*`: configuración y geometría de las capas.
- `src/VideoIO.h`: conectores, captura y salida independientes del fabricante. El resto del programa solo usa esto.
- `src/DeckLinkIO.*`: Blackmagic DeckLink, el mismo código en las dos plataformas; lo poco que cambia está en `DeckLinkCompat.h`.
- `src/AjaIO.cpp`: AJA (Kona, Corvid, Io) con libajantv2, en las dos plataformas.
- `src/Compositor.h`: composición en GPU (escalado con nitidez integrada, LUTs, codificación para la tarjeta). Dos implementaciones con los mismos algoritmos: `CompositorD3D11.cpp` + `Shaders.h` (HLSL) en Windows y `CompositorMetal.mm` + `ShadersMetal.h` (Metal) en Mac. Las autopruebas comprueban en las dos que dan los mismos resultados.
- `src/Lut.*`: lector de .cube e interpolación tetraédrica (portable).
