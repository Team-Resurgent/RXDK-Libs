# libglu — GLU 1.3 for the original Xbox

`libglu.lib` is the OpenGL Utility Library on top of [libgl](../libgl/README.md).
It is the SGI reference GLU, as shipped in Mesa's libGLU 9.0.3, built for
RXDK with two small changes (see [Changes from upstream](#changes-from-upstream)).
GLU only calls GL, so everything it draws goes through libgl to the NV2A.

It reports **GLU 1.3** (`gluGetString(GLU_VERSION)`), with the extensions
`GLU_EXT_nurbs_tessellator` and `GLU_EXT_object_space_tess`.

## Using it

```c
#include <xtl.h>
#include <GL/gl.h>
#include <GL/glu.h>
#include <GL/xgl.h>

int main(void)
{
    xglInit(NULL);
    GLUquadric *q = gluNewQuadric();
    for (;;) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        gluPerspective(45.0, 640.0 / 480.0, 1.0, 100.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        gluLookAt(0, 0, 5, 0, 0, 0, 0, 1, 0);
        gluSphere(q, 1.0, 32, 16);
        xglSwapBuffers();
    }
}
```

Link `libglu.lib` (Debug: `libglud.lib`) next to `libgl.lib`, with
`libcpp.lib` (the NURBS code is C++) and the usual xapi/libc set.

- Entry points are `__stdcall` (`GLAPIENTRY`, which `<GL/gl.h>` defines as
  `APIENTRY`), like libgl's and like Windows' glu32. So are the callbacks GLU
  calls: declare tessellator, quadric and NURBS callbacks `APIENTRY` (Windows
  code already declares them `CALLBACK`, the same thing), and pass them as
  `_GLUfuncptr` or `(void (APIENTRY *)())`.
- It is a static library; there is no `glu32.dll` to look functions up in.

## What is in it

| Area | Functions |
|---|---|
| Matrices | `gluPerspective`, `gluOrtho2D`, `gluLookAt`, `gluPickMatrix` |
| Projection | `gluProject`, `gluUnProject`, `gluUnProject4` |
| Mipmaps and images | `gluBuild1DMipmaps`, `gluBuild2DMipmaps`, `gluBuild3DMipmaps`, `gluBuild1D/2D/3DMipmapLevels`, `gluScaleImage` — every GL 1.2 packed pixel type and BGR/BGRA |
| Quadrics | `gluNewQuadric`, `gluSphere`, `gluCylinder`, `gluDisk`, `gluPartialDisk`, draw style, normals, orientation, texture coordinates, error callback |
| Tessellator | `gluNewTess`, `gluTessBeginPolygon`/`Contour`/`Vertex`/`End*`, every callback (with and without polygon data), winding rules, boundary-only mode, `gluTessNormal`, `gluTessProperty`; the GLU 1.0 `gluBeginPolygon`/`gluNextContour`/`gluEndPolygon` |
| NURBS | `gluNewNurbsRenderer`, curves, surfaces, trimming (`gluPwlCurve`, NURBS trims), every property, sampling methods, `gluLoadSamplingMatrices`, the GLU 1.3 tessellator callbacks (`GLU_NURBS_MODE` `GLU_NURBS_TESSELLATOR`) |
| Strings | `gluErrorString`, `gluGetString`, `gluCheckExtension` |

Notes for the Xbox:

- libgl has no non-power-of-two textures with mipmaps, so
  `gluBuild*Mipmaps` scales images to the nearest power of two, as GLU does
  on any GL without `GL_ARB_texture_non_power_of_two`. It picks the size with
  proxy textures, which libgl answers with the NV2A's limits (4096 for 2D).
  `gluScaleImage` and the mipmap filtering run on the CPU (GLU always did),
  so build mipmaps at load time, not per frame.
- NURBS surfaces in the default `GLU_NURBS_RENDERER` mode draw with GL
  evaluators (`glMap2f`, `glEvalMesh2`), which libgl runs on the CPU; for
  geometry that does not change, put it in a display list, which libgl
  compiles to a vertex buffer.
- Stack: the largest GLU frames are `gluSphere` (12 KB) and, in the NURBS
  code, `Patch::getstepsize` calling `Mapdesc::calcPartialVelocity` (26 KB
  together). They fit the XDK's default 64 KB title stack; a title that
  calls GLU from a thread with a smaller stack should give it at least 48 KB.
- The tessellator and NURBS code allocate with `malloc`/`new`; mind the
  64 MB budget when tessellating very large outlines.
- A few internal error paths in the NURBS code call `exit`/`abort`, as
  upstream.

## Layout

```
shared/include/GL/glu.h      public header (shipped in dist/include/GL)
libs/libglu/src/include/     gluos.h (platform shim)
libs/libglu/src/libutil/     matrices, projection, mipmaps, quadrics, strings (C)
libs/libglu/src/libtess/     polygon tessellator (C)
libs/libglu/src/libnurbs/    NURBS: interface/, internals/, nurbtess/ (C++)
build/sdk/libglu.json        build manifest (lists every source)
```

Build it alone with:

```
rxdk build-sdk-lib --repo-root . --manifest build\sdk\libglu.json --config Release
```

It is part of `build/sdk/sdk.json` and `build.ps1`'s distribution like the
other libraries. The C sources build with `-DGL_GLEXT_PROTOTYPES` (GLU calls
`glTexImage3D` directly) and `-Werror=implicit-function-declaration`, so a
missing prototype cannot turn a `__stdcall` GL call into a `cdecl` one.

## Changes from upstream

The sources are Mesa's libGLU 9.0.3 (`glu-9.0.3.tar.xz` from
https://archive.mesa3d.org/glu/), unchanged except:

- `shared/include/GL/glu.h`: the calling-convention block. `GLAPIENTRY` comes
  from libgl's `<GL/gl.h>` (`__stdcall`) instead of depending on `_MSC_VER`,
  and the DLL import/export branches are gone (libglu is static).
- `src/include/gluos.h`: an `RXDK_GLU` branch (defined by the manifest) that
  includes only the C headers, since RXDK has no `_WIN32` and no
  `<windows.h>`, and leaves `GLAPIENTRY` to `<GL/gl.h>` (upstream's
  non-Windows branch defines it empty, which would make GLU's functions and
  callbacks `cdecl`).
- `src/libnurbs/internals/patch.cc`: `Patch::Patch` allocates the halves it
  splits off instead of keeping them on the stack. A `Patch` is about 35 KB,
  and the four temporaries overflowed a title's 64 KB stack (seen on the
  devkit as an access violation in the stack probe).
- Mesa's `meson.build` files are not included.

## Tests

`RXDK-Libs-Tests/GLTests` has GLU scenes (`glu_quadrics`, `glu_quadric_styles`,
`glu_tess`, `glu_mipmaps`, `glu_project`, `glu_nurbs`). The Xbox title links
libglu; the PC reference (`RXDK-Libs-Tests/GLTests/pc/build_and_run.bat`) links
Windows' glu32 (GLU 1.2), so the scenes use only GLU 1.2 functions and the
comparison checks libglu against an independent GLU. On the devkit
(2026-12-02) all six pass, the most differing pixels being 0.97 per
thousand (`glu_tess`). `glu_nurbs` takes about 73 ms a frame in the Debug
build: the evaluators run on the CPU.

What glu32 cannot be compared against (GLU 1.3, and the GLU 1.2 calls the
scenes do not make) is checked by `RXDK-Libs-Tests/Piglit/local/glu13.c` against
computed values: `gluCheckExtension`, `gluGetString`, `gluErrorString`,
`gluUnProject4` (the GLU 1.3 definition: P M obj = (NDC, clipW)),
`gluProject`/`gluUnProject` round trips, `gluPickMatrix` with selection,
`gluBuild1DMipmaps`, `gluBuild2DMipmapLevels` (only the base..max levels
loaded), `gluBuild3DMipmaps`, `gluScaleImage` with packed types, the quadric
error callback, the GLU 1.0 polygon calls, the tessellator `*_DATA`
callbacks and error reporting, `gluGetTessProperty`, `gluGetNurbsProperty`,
`gluNurbsCallbackData` with the NURBS tessellator mode (curves and a
surface) and `gluLoadSamplingMatrices`. It passes on the console
(2026-12-02).

## Licence

libglu is not under RXDK-Libs' GPLv3: the GLU sources keep their own licence,
the SGI Free Software License B, Version 2.0, which is MIT/X11-style and
compatible with the GPL. Every source file carries the notice:

```
SGI FREE SOFTWARE LICENSE B (Version 2.0, Sept. 18, 2008)
Copyright (C) 1991-2000 Silicon Graphics, Inc. All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice including the dates of first publication and
either this permission notice or a reference to
http://oss.sgi.com/projects/FreeB/
shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
SILICON GRAPHICS, INC. BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

Except as contained in this notice, the name of Silicon Graphics, Inc.
shall not be used in advertising or otherwise to promote the sale, use or
other dealings in this Software without prior written authorization from
Silicon Graphics, Inc.
```

