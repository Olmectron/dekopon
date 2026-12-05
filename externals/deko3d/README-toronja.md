# deko3d in Toronja

deko3d 0.5.0 (https://github.com/devkitPro/deko3d, tag v0.5.0 at `5cc144d`, zlib licence, see LICENSE), the
same version as devkitPro's `libdeko3d.a` 0.5.0-1, built from source by `CMakeLists.txt` into the Switch 1
NRO. This is the copy 3ds-nx uses (`third_party/deko3d`), taken from SwitchWaker / SwitchWakerHD with their
two fixes; every change to upstream is marked `SwitchWakerHD patch N`:

1. `source/maxwell/gpu_3d_state.cpp`, `dkCmdBufBindBlendStates`: upstream writes the colour's destination
   factor into the alpha's (`FuncAlphaDst`), so a blend with separate alpha factors blended alpha wrongly.
2. `source/dk_cmdbuf.cpp`, `CmdBuf::clear`: upstream linked only the newest control memory chunk back to
   the free list, leaking the older ones in every frame that needed more than one (hundreds of MiB over a
   long session).

Not fixed: after `dkCmdBufDrawIndexed` with a non-zero `vertexOffset`, the draw macro leaves the base vertex
wrong for later non-indexed draws. Toronja never passes a vertex offset (`dk_rasterizer.cpp` shifts each
vertex buffer's address instead).

`generated/` is what upstream's Makefile writes with devkitPro's dekotools (https://github.com/devkitPro/dekotools,
`c15523c`):

    for d in source/maxwell/*.def; do n=$(basename $d .def)
        if [[ $n == *_3d ]]; then dekodef -h generated/$n.h -m generated/$n.mme $d
        else dekodef -h generated/$n.h $d; fi; done
    dekomme -o generated/mme_macros.h generated/engine_3d.mme $(ls source/maxwell/*.mme | sort)
