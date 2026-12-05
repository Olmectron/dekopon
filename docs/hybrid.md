# Toronja híbrido: el emulador con el comportamiento de los ports de 3ds-nx

Objetivo: que un juego en Toronja se sienta como un port de 3ds-nx (una entrada propia, una pantalla
antes del juego, los mismos controles, deko3d y nada de tirones por shaders), sin el riesgo de los
ports: un port se cae en el código que el recompilador no vio (`FATAL: no recompiled code at <addr>`),
y Toronja tiene la JIT (dynarmic) para todo.

## Base

Rama `transfer-nx-1.1.0` (Toronja Transfer 1.1.0, 2026-11-28) con `toronja/main` (0.9.41,
2026-11-23) fusionado encima: ninguna de las dos contenía a la otra. El `main` local (0.9.39) ya está
en ambas.

## Qué hay ahora

### Renderers

- **Switch 1:** deko3d es el renderer por defecto. Vulkan (NXVK) y software van en el mismo NRO y se
  eligen en Ajustes → Graphics API, en la pantalla de lanzamiento, o por juego. Antes, activar deko3d
  apagaba Vulkan y OpenGL; ahora conviven, y solo el elegido abre la GPU.
  - Una config vieja que diga `Vulkan` pasa a deko3d una sola vez
    (`hybrid_renderer_default = 1` en `config.ini`); después manda lo que elija el jugador.
- **Switch 2:** sin cambios. Vulkan por OunceVK es el default, porque deko3d no existe para esa GPU.
- **OpenGL:** sigue fuera de los dos builds. El backend GLES (libEGL de Mesa) choca al enlazar con el
  Mesa de NXVK, igual que antes. Seguía marcado "CURRENTLY BROKEN".

El build de Switch 1 (`docker/switch1/build.sh`) ahora baja uam (devkitPro/uam v1.1.0) a
`externals/uam` e instala bison y flex si faltan. deko3d nunca se había compilado en CI.

### El renderer deko3d de Toronja

Es el de upstream: estaba marcado como "never finished" y no compilaba con el caché de texturas
actual. Para que pueda ser el default, este cambio:

- Lo hace compilar (los ticks del recolector de basura del caché).
- Lo hace seguir el dock: las capas se calculan a 1080p en el dock, como su swapchain.
- Hace que dibuje los overlays. El menú rápido (R3), el FPS, los avisos y los toasts eran invisibles,
  y abrir el menú parecía un congelamiento.
  - La geometría pasó de `renderer_vulkan.cpp` a `video_core/overlay_geometry.cpp`, que comparten
    los dos renderers.
- Hace que atienda las capturas que pide Game Share. La primera petición lo dejaba atorado.
- Le agrega una caché de shaders en disco (ver abajo).

Lo que **no** tiene todavía, y por qué no es el deko3d de los ports:

| | deko3d de 3ds-nx (`dkgl`) | deko3d de Toronja |
|---|---|---|
| Presentación | imagen de la GPU | lee el framebuffer del 3DS de vuelta a la CPU y lo vuelve a subir (ruta LCD) |
| Resolución interna | 1x a 5x | 1x: la ruta LCD descarta el escalado |
| Sincronía | listas de comandos, envía en el siguiente draw | `dkQueueWaitIdle` después de **cada** draw y cada copia |
| Cubemaps, sombras | sí | no (slot nulo) |
| Texture packs | sí | no (`UploadCustom` es un stub) |
| Reinterpretación de formatos | sí | no (cae a la ruta lenta por memoria) |
| Geometry shaders | — | a la CPU |

Así que hoy deko3d en Toronja **no es más rápido que Vulkan**: es probable que sea más lento. Ya es
usable como default (compila, se ve el menú, sigue el dock), pero hay que medirlo en consola. Si un
juego falla o va lento, el cambio a Vulkan está a un botón en la pantalla de lanzamiento.

Para que llegue a 50-60 fps como los ports hace falta otra cosa. Hay dos caminos:

1. **Terminar este renderer:**
   - presentar desde la superficie de la GPU (`AccelerateDisplay`), lo que habilita la resolución
     interna;
   - quitar los `WaitIdle` con fences por frame;
   - `AccelerateDisplayTransfer/TextureCopy/Fill`;
   - cubemaps, sombras y texture packs.
2. **Llevar `dkgl.cpp` de 3ds-nx a Toronja**, como capa GL debajo del renderer OpenGL de Toronja. Ese
   renderer pide más GL que `gl_backend.cpp`: SSBO, texture views, program binaries. Hay que medir qué
   le falta a `dkgl`.

El camino 1 es más directo. El 2 reutiliza lo ya probado en consola, incluidos los dos defectos de
deko3d 0.5.0 que ya se conocen. El dibujo de overlays de este cambio ya los evita:
- **Vertex offset:** no pasa vertex offset en ningún draw indexado (deko3d 0.5.0 deja mal el base
  vertex).
- **Blend:** usa los mismos factores para color y alfa (deko3d 0.5.0 manda el factor de destino del
  color como el del alfa).

### Shaders preparados de antemano

Hay que separar dos cosas:

- **Shaders fijos** (presentación, overlay, ubershader). Ya vienen compilados en la romfs del NRO
  (uam en el build).
- **Shaders de cada juego.** Se generan del PICA y se compilan en la consola con uam embebido, en el
  hilo de la GPU: eso es el tirón. Ahora quedan en
  `<carpeta de Toronja>/shaders/deko3d/<title id>/<v|f>_<hash>.dksh`, y al crear el renderer se cargan
  todos antes del primer cuadro. Por eso el tirón pasa solo la primera vez que aparece cada shader.
  - Si uam falla con uno, deja su `.glsl` al lado.
  - `tools/hybrid/dk_shaders.py` los compila en la PC con el uam de devkitPro, como
    `tools/switch/dk_shaders.py` de 3ds-nx.
  - Una carpeta copiada de otra consola, o de otra SD, sirve igual: los nombres son hashes del
    código fuente.

Lo que no hay: una pasada en la PC que genere **todos** los shaders de un juego sin haberlo jugado.
3ds-nx tampoco la tiene, porque los shaders dependen de la configuración del PICA que el juego pone al
correr. Vulkan ya compilaba la caché antes del juego (`g_precompile_active`); eso no cambia.

### Una entrada por juego

`toronja-game-entry.nro` sale con cada build (los dos workflows lo suben junto a `toronja.nro`).
`tools/hybrid/make_game_entry.py` le escribe la ruta de la ROM, el título y el ícono, sin recompilar:

```
python tools/hybrid/make_game_entry.py toronja-game-entry.nro "sdmc:/roms/3ds/<archivo>.3ds" --title "<título>" --icon icono.png
```

Desde el Homebrew Menu:
1. La entrada abre `sdmc:/switch/toronja.nro` con la ROM como argumento.
2. Toronja muestra la pantalla de lanzamiento y abre el juego.
3. Al salir del juego, vuelve al Homebrew Menu sin pasar por la biblioteca.

Para tener la entrada en el HOME (título instalado, con la memoria de una aplicación), se apunta un
forwarder a ese NRO: `tools/switch/make_forwarder.py` de 3ds-nx sirve tal cual (cambia
`DEFAULT_NRO`).

### Pantalla de lanzamiento

Aparece antes del juego cuando Toronja se abre con una ROM (entrada por juego o forwarder). Tiene:
- renderer (deko3d / Vulkan / Software);
- resolución interna;
- disposición de pantallas;
- mostrar FPS;
- "mostrar esta pantalla al iniciar".

Lo que se elige queda como ajuste **de ese juego**, en el mismo `config/custom/<title id>.ini` que
usan los ajustes por juego del menú. La disposición es global, como ya lo era en Toronja. Si se elige
"No" en mostrarla, se puede ver otra vez manteniendo B al arrancar, como en 3ds-nx.

### Controles

| | antes | ahora (como los ports) |
|---|---|---|
| R3 | ciclar disposición | **menú del juego** |
| L3 | puntero en la pantalla inferior | igual |
| ZR en modo puntero | tocar | igual |
| + y − juntos | menú | igual |

El ciclo de disposición queda sin botón; se puede reasignar en Ajustes → Controles. En una config
vieja con R3 en "Cycle Screen Layout", R3 pasa al menú una sola vez.

## Estado de los builds

Las dos compilan completas en CI (workflows `toronja-switch1` y `toronja-switch2` con
`workflow_dispatch` sobre esta rama):

| Build | Run | Resultado | Artefacto |
|---|---|---|---|
| Switch 1 (deko3d por defecto, Vulkan/NXVK y software seleccionables) | 47452275916 | OK, 25 min | `toronja.nro` 39.7 MB + `toronja-game-entry.nro` 249 KB |
| Switch 2 (Vulkan/OunceVK por defecto) | 47449990761 | OK, 21 min | `toronja.nro` 33.5 MB + `toronja-game-entry.nro` 376 KB |

- El primer intento de Switch 1 (47449986500) falló sólo porque la imagen de CI no traía el
  módulo `mako` de Python que uam usa para generar las tablas de mesa; `docker/switch1/build.sh`
  ahora lo instala (como bison y flex) si falta.
- `tools/hybrid/make_game_entry.py` se probó sobre el `toronja-game-entry.nro` que sale de CI:
  escribe la ruta del juego y de Toronja y el título en los assets.
- Pruebas en un Switch 1:
  - Vulkan corre a ~100 % de velocidad. El primer arranque compiló shaders durante 154 s, porque
    la caché estaba vacía.
  - deko3d dibujaba azul y negro a 10-40 fps.
  - Software terminaba en la pantalla de error del sistema.
- deko3d ya no es el de upstream: es el de 3ds-nx, en `externals/deko3d` (0.5.0 con sus
  parches), y se compila sin LTO. Se le aplicó el esquema de memoria de dkgl:
  - convenciones de GL para profundidad y origen;
  - anillos que escribe la CPU sin caché en la GPU;
  - barreras antes de copias y lecturas;
  - escala 1x;
  - sin desplazamiento de vértice en los draws indexados.
  Además deja en el log una traza de los primeros draws y el píxel central de la pantalla. Falta
  confirmarlo en consola.
- Abrir `toronja.nro` directo congeló una consola sin dibujar nada. Ahora el log se escribe al
  instante desde el arranque hasta que corre un juego, para ver dónde se queda.

## CPU híbrido: código recompilado donde existe, JIT donde falta

### El problema

En un port, `run_guest` / `rt_dispatch` (runtime `core.cpp`) buscan la dirección en la tabla
`guest_entries` (búsqueda binaria más una caché por hilo). Si no está, `dispatch_miss`:
1. la anota en `missing_functions.txt`;
2. en PC intenta la recompilación perezosa (un `.dll` o `.dylib` hecho al vuelo);
3. en Switch no puede, y termina en `FATAL`.

### Dos maneras de juntarlos

**A. dynarmic dentro del runtime de 3ds-nx (recomendada).** El port sigue siendo el port: su kernel
HLE, sus servicios, su memoria plana `g_mem` y sus hilos de host. Solo `dispatch_miss` cambia: en vez
de `FATAL`, ejecuta el código que falta con dynarmic hasta volver a una dirección que sí tiene código
recompilado.

- **Estado:**
  - `CPU` ↔ `Dynarmic::A32::Jit`: `r[16]` son los registros.
  - `nf/zf/cf/vf/qf/ge` ↔ CPSR. Se empaquetan al entrar y se desempaquetan al salir, junto con el bit
    T de `pc & 1`.
  - `s[32]` ↔ `ExtRegs`, `fpscr` ↔ FPSCR, `tls` ↔ el coprocesador 15 (`CP15 c13`, como Toronja ya lo
    expone).
- **Memoria:**
  - `g_mem` es un bloque plano de 512 MB, así que la `page_table` de dynarmic (2^20 punteros de 4 KB)
    apunta directo a `g_mem + página`. Es casi tan rápido como fastmem, y no hace falta la reserva de
    4 GiB que la Switch no da.
  - Las páginas fuera del mapa van a los callbacks `MemoryRead/Write`, con el mismo recorte que
    `gaddr()`.
  - Los MMIO no aplican (HLE).
- **SVC:** `CallSVC(imm)` → `kernel::svc_dispatch(c, imm)`, la misma función que llama el código
  generado. Antes, el estado de dynarmic se copia a `CPU` y luego de vuelta, porque el SVC puede
  bloquear este hilo de host. Eso es correcto: en 3ds-nx cada hilo del juego es un hilo del host.
- **Salir de la JIT:**
  - dynarmic corre bloque por bloque (`HaltReason` con un callback de "rama a dirección conocida").
  - En cada rama, si `lookup_cached(pc)` encuentra código recompilado, la JIT se detiene, copia el
    estado a `CPU` y devuelve `e`. `dispatch_miss` ya devuelve un `GuestEntry*`, así que el resto del
    runtime no cambia.
  - Para que esa consulta sea barata: un `std::unordered_set` de direcciones de entrada, o pedirle a
    dynarmic que termine el bloque en esas direcciones (`Optimization::BlockLinking` apagado solo en
    ellas).
- **Llamadas anidadas:**
  - Una función recompilada que llama a una que falta: entra por `rt_dispatch` → miss → JIT. La JIT
    corre hasta que `pc` vuelve a la dirección de retorno, y entonces regresa a C.
  - La JIT que llama a una función que sí existe: se detiene en el `BL` y el bucle de `run_guest`
    llama al C. No hace falta recursión: el bucle `while (pc != ...)` ya lo resuelve.
- **Un JIT por hilo de guest:** el estado de dynarmic no es compartible entre hilos de host, así que
  va un `Jit` perezoso en el `kernel::Thread`. La caché de bloques sí es compartible: dynarmic-nx ya
  la tiene por instancia, y basta con un pool de memoria JIT común.
- **Memoria ejecutable en Switch:** dynarmic-nx (el que usa Toronja) ya trae su asignador JIT para
  Horizon (`jitCreate`, código RW/RX doble mapeado). El mismo `externals/dynarmic` de Toronja sirve
  en 3ds-nx; se enlaza con oaknut.
- **Invalidación:**
  - Las CRO que `ldr:ro` carga en sus slots fijos tienen código recompilado.
  - Una CRO cargada fuera de su slot, o código que el juego escribe en memoria, cae a la JIT
    completa. Esto ya es mejor que hoy, que es un `FATAL`.
  - `ldr:ro` llama a `InvalidateCacheRange` al mapear y desmapear.
- **Costo:**
  - Código: unas 600 a 900 líneas en el runtime: `runtime/jit_fallback.cpp`, el gancho en
    `dispatch_miss`, los callbacks de memoria/SVC/CP15 y la conversión de estado.
  - Build: dynarmic, oaknut, fmt, boost-headers (mcl) y robin-map, que 3ds-nx no trae. El NRO crece
    unos 2-3 MB.
  - El juego no se vuelve más lento: el camino recompilado no cambia, solo deja de morir en un miss.
- **Bonus:** cada dirección que pasa por la JIT se sigue anotando en `missing_functions.txt`, así que
  el flujo actual (jugar → agregar a `functions.txt` → recompilar) sigue igual, pero ya sin caídas.

**B. El código recompilado dentro de Toronja (no recomendada por ahora).** Toronja sería el
emulador completo y los `GuestFn` de 3ds-nx un acelerador: antes de que dynarmic compile un bloque en
una dirección con código recompilado, se llama al C. Choca en cuatro lugares:

1. **Hilos.** En Toronja los hilos del 3DS los programa el kernel HLE sobre un hilo de host por
   núcleo, y un cambio de hilo dentro de un SVC cambia registros, no pilas de C. El C recompilado
   vive en la pila del host: un SVC que bloquea a mitad de una función recompilada necesita fibras
   por hilo de guest (Toronja no las tiene) o un hilo de host por hilo de guest, como 3ds-nx.
2. **Tiempo.** CoreTiming avanza por ciclos que dynarmic cuenta. Una función recompilada que corre un
   bucle largo no avanza el reloj, así que no llegan vblank, timers ni interrupciones. El código
   generado tendría que descontar ciclos.
3. **Memoria.** El código generado usa `MEMBASE + va` plano. Toronja tendría que dar una arena plana
   de toda la memoria virtual del proceso (fastmem). En Switch eso son las mismas restricciones que
   llevaron a 3ds-nx a 512 MB.
4. **Servicios.** `rt_svc` iría al kernel de Toronja, que espera el contexto de `ARM_Interface`, no
   un `CPU*`. Se puede adaptar, pero cada SVC pagaría la conversión.

B tiene sentido más adelante, si se quiere un solo programa para todos los juegos (un emulador con
"paquetes de aceleración" por juego). A es lo que quita las caídas de los ports ya.

### Prototipo

No se hizo en esta rama (es el repo de Toronja, y el cambio va en el runtime de 3ds-nx). Los pasos
para A, en orden:

1. Enlazar `externals/dynarmic` (dynarmic-nx) de Toronja en el build de Switch de 3ds-nx.
2. Agregar `runtime/jit_fallback.cpp` con `const GuestEntry* jit_run_until_known(CPU*)` y llamarlo en
   `dispatch_miss` antes del `FATAL`.
3. Probarlo en PC con `RECOMP_TEST_LAZY=<addr>`, que ya existe para fingir un miss, comparando
   registros contra el camino recompilado.
4. En consola, con un juego y una dirección que hoy se cae.
