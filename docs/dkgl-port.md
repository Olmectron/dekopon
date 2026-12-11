# dkgl bajo el renderer OpenGL de Toronja: plan

Objetivo: correr `src/video_core/renderer_opengl` en Switch 1 sobre `dkgl.cpp` de 3ds-nx (OpenGL
escrito directo sobre deko3d, sin Mesa), en lugar del renderer deko3d de upstream, que en consola
dejó el 3D en negro y lento (ver `docs/hybrid.md`).

Estado: **solo plan**. Nada de esto está en el build todavía. Vulkan (NXVK) es el default.

## De dónde sale cada cosa

- `dkgl.cpp`: `3ds-nx/port/switch/dkgl.cpp` (EUPL 1.2, mismo autor; compatible con GPL). 2969 líneas.
- deko3d con parches: Toronja ya lo compila de fuente con los dos arreglos (`4a1a03006`).
- uam en consola: Toronja ya lo trae (`renderer_deko3d/uam_bridge.cpp`, `dk_shader_compiler.cpp`,
  con caché en disco). Sustituye toda la sección de shaders de dkgl (pack, autoprueba, hilo propio).

## Ruta elegida en el renderer

Escritorio (`#version 430 core`, programas separables): cada etapa lleva `layout(location)` y
`layout(binding)` explícitos, que es lo que uam exige (no enlaza, no acepta uniforms sueltos). La ruta
GLES enlaza por nombre y no sirve. dkgl ya contesta `GL_VERSION = "4.6 dkgl"`.

## Lo que dkgl ya da y Toronja usa tal cual

Estado (blend, depth, stencil, cull, scissor, viewport, máscaras, logic op), FBO con un color y un
depth-stencil, `glBlitFramebuffer` de color, `glCopyImageSubData` de color, sampler objects, VAO con
16 atributos, UBO por rango (4 puntos, Toronja usa 3), `glBufferStorage` + `glMapBufferRange`
persistente, pipelines de programa, fences, draws indexados con base vertex (corrido en las
direcciones, por el defecto de deko3d), listas de comandos en 6 tramos con fences.

## Lo que falta, por fases

Cada fase termina en un build de CI y una prueba en consola.

### Fase 1: que compile, enlace y presente (pantalla del emulador, sin juego)

1. Copiar `dkgl.cpp` a `src/video_core/renderer_opengl/dkgl/`, quitar lsfg, trazas, packs de juego y
   los ganchos de `gl_backend.cpp`; `LOG` a `LOG_INFO(Render_OpenGL)`.
2. Shaders: `glCompileShader` llama a `ShaderCompiler::CompileShader` (síncrono, con su caché). Fuera
   la autoprueba y `shader_text.h`; los shaders propios de dkgl (pases de depth-stencil) se compilan
   igual.
3. CMake: `ENABLE_OPENGL` ON en Switch 1 con `DKGL`, sin `find_library` de EGL/GLESv2/glapi/
   drm_nouveau; `glad.c` fuera, dkgl define los punteros `glad_gl*` y los `GLAD_GL_*`.
4. `emu_window.cpp`: la rama EGL pasa a las funciones de dkgl; `CreateSharedContext` devuelve un
   contexto vacío; `strict_context_required = true`.
5. Punteros que el renderer referencia y dkgl no define (40): no-ops o mínimos para enlazar
   (`glObjectLabel`, debug, renderbuffers, `glFlush`, `glWaitSync`, `glDetachShader`,
   `glProgramParameteri`, `glDeleteVertexArrays`, `glUnmapBuffer`, `glFlushMappedBufferRange`,
   `glBufferSubData`, `glVertexAttrib4f`, `glDrawRangeElementsBaseVertex`, `glGetAttribLocation`...).
6. Shaders del host con uniforms sueltos (`opengl_present.frag`, `full_screen_triangle.vert`, xBRZ):
   variante con bloque uniforme bajo `#ifdef DKGL`; `glUniform*`/`glProgramUniform*` escriben en ese
   bloque.
7. `glGetIntegerv`: `MAX_TEXTURE_BUFFER_SIZE`, `NUM_PROGRAM_BINARY_FORMATS = 0`; `glGetStringi` con la
   lista real (`GL_ARB_buffer_storage`).

### Fase 2: 2D de un juego (menús, HUD)

1. Formatos: RGB8 (como RGBA8, convertido en CPU), RGB5A1, RGB565, RGBA4, D16, D24; conversión de
   `format`/`type` en subidas y `GL_UNPACK_ROW_LENGTH`.
2. Texturas buffer (`glTexBuffer` RG32F y RGBA32F sobre un buffer de stream, dos vistas del mismo):
   `DkImageType_Buffer`, como hace `dk_rasterizer.cpp`.
3. Unidades 0..7 con `samplerBuffer` en 3..5; `GL_TEXTURE_BORDER_COLOR` y `CLAMP_TO_BORDER`;
   `GL_TEXTURE_MAX_LEVEL`.
4. `glClearBufferfv(GL_DEPTH)`, `glBindImageTexture` y `glMemoryBarrier` como registro sin efecto.
5. `glReadPixels` con los formatos del runtime (descargas).

### Fase 3: 3D

1. Sin geometry shader: `has_geometry_shader = false` en el perfil (el generador ya lo soporta: lo
   usa el renderer deko3d). dkgl no tiene esa etapa.
2. `gl_ClipDistance[2]` (deko3d: `clipDistance` en el estado de rasterizado) o perfil sin planos.
3. Blit de depth-stencil por rectángulo y máscara (hoy copia la imagen entera con 9 draws).
4. Mips como destino de render; `glFramebufferTexture2D` con nivel.
5. `glCopyImageSubData` de depth-stencil.

### Fase 4: lo que usan pocos juegos

Cubemaps (destino `TEXTURE_CUBE_MAP`, copia a una cara), sombras (imagen R32UI sobre RGBA8),
reinterpretación D24S8 a RGBA8 (`glTextureView` o copia), texture packs (formatos comprimidos,
`glGenerateMipmap`), 1080p en dock (hoy 1280x720 fijo), resolución interna.

## Riesgos

- **No está medido que vaya a ser más rápido que Vulkan.** Los ports corren a 30/60 fps sobre todo
  porque su código de CPU está recompilado, no por dkgl. Antes de la fase 2 conviene el desglose de
  tiempos de un juego en Vulkan (línea `Perf:` del log): si casi todo es CPU, dkgl no lo sube.
- uam: división entera con divisor no constante pasa a flotante; los shaders generados deben
  revisarse (los del renderer deko3d ya pasan por el mismo compilador).
- Un solo hilo: dkgl no tiene contexto ni candados. El renderer solo usa GL desde el hilo de
  emulación en Switch, salvo la caché de shaders en disco con contextos compartidos (se apaga con
  `strict_context_required`).
- `glBufferData` en dkgl es memoria de un anillo que se pierde al dar la vuelta: el VBO de
  presentación (64 bytes, `glBufferSubData` por pantalla) necesita memoria propia.
