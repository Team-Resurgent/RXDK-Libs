# libgl — OpenGL for the original Xbox

`libgl.lib` implements OpenGL on top of the Xbox Direct3D 8 driver (`libd3d8`),
as an ordinary client of it: libgl never changes libd3d8, and links the stock
build.
D3D8 on Xbox is a thin layer over NV2A push buffers, so transform, lighting,
rasterisation, texturing, fog and blending all run on the GPU. Where D3D does
not expose an NV2A feature GL needs, libgl writes the NV2A register itself
(see [How GL maps onto the NV2A](#how-gl-maps-onto-the-nv2a)).

It reports **OpenGL 1.5**, which is what the NV2A (a GeForce3-class chip)
can do in hardware. See [Status](#status) for what is done and what is not.

## Using it

```c
#include <xtl.h>
#include <GL/gl.h>
#include <GL/xgl.h>

int main(void)
{
    xglInit(NULL);              /* the console's video mode, 32-bit colour, D24S8, vsync */
    for (;;) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        /* ... draw ... */
        xglSwapBuffers();
    }
}
```

Link `libgl.lib` (Debug: `libgld.lib`) with `libd3d8.lib` and
`libxgraphics.lib`, plus the usual xapi/libc set.

- GLU 1.3 (`gluPerspective`, `gluBuild2DMipmaps`, quadrics, the tessellator,
  NURBS, ...) is its own library on top of libgl: `<GL/glu.h>` and
  `libglu.lib` (see [libs/libglu/README.md](../libglu/README.md)).
- `<GL/xgl.h>` replaces WGL/GLX: `xglInit` (or `xglInitWithDevice` to share a
  D3D device the title made), `xglSwapBuffers`, `xglSwapInterval`,
  `xglGetProcAddress`, `xglInvalidateState` (call it after drawing with D3D
  directly), `xglGetDrawableSize`.
- `xglInit(NULL)` picks the mode the console's video settings ask for: 720p,
  then 480p on the HDTV pack, 720x480 when widescreen is on, else 640x480.
- `XGL_FLAG_PREFER_16BIT_TEXTURES` stores unsized `GL_RGB`/`GL_RGBA`
  textures in 16 bits to save memory on a 64 MB console.
- `xglSetWindowSize(w, h)` makes GL's window smaller than the back buffer
  (a window in the top-left corner): nothing is drawn, cleared, read or
  copied outside it.
- Entry points are `__stdcall`, like Windows' opengl32 and the `APIENTRY`
  from `<windef.h>`. Every function is exported under its own name, so
  code can call it directly or look it up with `xglGetProcAddress`; the
  ARB/EXT names of functions that became core (`glActiveTextureARB`,
  `glBindBufferARB`, `glBlendEquationEXT`, ...) are there too
  (`src/gl_aliases.cpp`).

## How GL maps onto the NV2A

| GL | Xbox |
|---|---|
| Matrices | GL's column-major matrix is D3D's row-major one; the modelview goes in WORLD, the projection gets z' = (z + w) / 2 |
| Pixel centres | `SetScreenSpaceOffset(-0.5, -0.5)` (the XDK's documented GL fill convention) |
| `glBegin`/`glEnd` | The Xbox Begin/End path: `glColor` & co. write the NV2A's persistent vertex attributes, `glVertex` emits a vertex — GL's current-value model in hardware |
| Vertex arrays, VBOs | `GL_ARRAY_BUFFER` data lives in contiguous write-combined memory: when every array of a draw is in a buffer object in a format the NV2A reads (`GL_FLOAT`; `GL_UNSIGNED_BYTE` where GL normalizes it, as for colours; `GL_SHORT`, normalized for normals), 4-byte aligned, the NV2A fetches them itself (one vertex stream per array, `DrawVertices` / `DrawIndexedVertices`), under the fixed pipeline or a vertex program. Arrays in client memory in those formats are copied (only the vertex range the draw reads, interleaved arrays once) into a 512 KB staging ring of write-combined memory and fetched from there the same way, with the indices rebased to the copied range, under the fixed pipeline or a vertex program; long draws of separate primitives are staged in pieces; the ring's four segments are fenced. While the arrays are locked (`EXT_compiled_vertex_array`), the locked range of a client-memory vertex array is copied once and the lock's later draws read that copy (colours and texture coordinates are still copied per draw, as engines change them between passes): 3 passes over 1000 locked vertices 120 → 85 us (`local/locked-arrays-cache`). Other arrays (`GL_BYTE`/`GL_INT`/`GL_DOUBLE`, a vertex range over 65536, draws larger than a segment) are packed into one stream by the CPU and drawn with `DrawVerticesUP`. The NV2A draws at most 65535 vertices from a start vertex below 65536: non-indexed draws start at vertex 0 of streams moved to their first vertex, and longer ones go in runs (whole primitives for lists, overlapping strips; fans, polygons and line loops through the packed path). Attributes without an array come from the persistent values |
| All 10 primitive types | Native (`D3DPT_*` is the GL mode + 1, quads and polygons included) |
| Blend factors/equations, compare, stencil, fill, shade, logic-op enums | Identical values on Xbox, passed straight through |
| Lighting | The NV2A's lighting, with GL's half vectors, eye direction, spotlight fit and `GL_SINGLE_COLOR` written to its registers after D3D |
| Texgen | The NV2A's texgen unit, which has GL's own modes and planes (D3D only reaches it through its texcoord-index modes) |
| Texture environment, `GL_COMBINE`, colour sum, fog | One NV2A register-combiner program per state: each unit is a general combiner with its own `GL_TEXTURE_ENV_COLOR`, the final combiner adds the secondary colour and fogs |
| User clip planes | Spare texture stages in `CLIPPLANE` mode, with texgen producing the eye-space plane distances; when the textures leave too few stages, primitives are clipped on the CPU and the pieces drawn as native polygons. GL clips after lighting, so there the original vertices are lit (both faces) and their texture coordinates generated on the CPU, and the pieces carry interpolated lit colours and coordinates (drawn with lighting and texgen off, the colour sum adding the specular colour); each polygon takes the face its clipped winding shows |
| Rectangle textures | The NV2A's linear textures, which take texel coordinates (one level, clamp modes) |
| Paletted textures | NV2A `P8` textures with a 256-entry D3D palette per texture |
| Back-face polygon mode | `NV097_SET_BACK_POLYGON_MODE` (D3D only allows it with two-sided lighting) |
| Flat shading | GL's last-vertex rule, `NV097_SET_FLAT_SHADE_OP` |
| Fog | `PLANAR` with the fog plane (0,0,-1,0), i.e. -z_eye (`ABS_PLANAR` does not fog on hardware), or the GL 1.4 fog coordinate (`FOG_X`) |
| Polygon stipple, line/polygon smoothing | The NV2A's own (`SetStipple`, rows as GL stores them, counted from the tile's bottom; separate line and polygon smooth enables, with multisampling off as edge antialiasing needs). The NV2A draws smooth lines 1/8 pixel to the right of GL's (measured: horizontal and vertical lines, either direction; nothing in y), so while smooth lines are drawn the screen-space offset is (-0.625, -0.5) |
| Separate blend factors/equations | Two passes, alpha-only and RGB-only (the NV2A has one blend function) |
| Fences (`NV_fence`) | D3D fences (`InsertFence`); waits spin on `IsFencePending` after kicking the push buffer (D3D's own `BlockOnFence` can miss its wake-up) |
| Multisample filter hint (`NV_multisample_filter_hint`) | `D3DRS_SWAPFILTER`: `GL_NICEST` resolves with the NV2A's quincunx (2 samples) or 3x3 gaussian (4 samples) kernel, which reads neighbouring pixels' samples; otherwise a box filter |
| Two-sided stencil (`EXT_stencil_two_side`, `ATI_separate_stencil`) | Two passes: front faces with the back ones culled and the front stencil state, then back faces with the back state (the NV097 class has one set of stencil methods); one pass when the states match or culling leaves one face. Points, lines and pixel rectangles use the front state |
| Depth clamp (`NV_depth_clamp`, `ARB_depth_clamp`) | The NV2A's `ZMIN_MAX_CONTROL` clamp (`D3DRS_DEPTHCLIPCONTROL` = `D3DDCC_CLAMP`, re-sent after every `ZENABLE`, which resets it), measured on the console. libgl programs the clip range itself (`CLIP_MIN`/`MAX` = min..max of `glDepthRange`): D3D sends a reversed range backwards and 0..1 under vertex programs. Feedback, selection and CPU clipping drop near/far clipping and clamp window z |
| Vertex weighting (`EXT_vertex_weighting`) | `ARB_vertex_blend` with two units summing to one (`MODELVIEW1_EXT` is `MODELVIEW1_ARB`) |
| Matrix palette (`ARB_matrix_palette`) | The NV2A has no indexed matrices: each vertex is blended on the CPU (position by the palette matrices its indices pick, normal by their inverse transposes) and drawn in eye space through an identity modelview, so lighting, fog, eye-linear texgen and clip planes still run on the GPU. 32 matrices |
| Aux buffers | Four offscreen colour surfaces of the window's size and format, made when first drawn to or read, sharing the window's depth/stencil buffer |
| Imaging subset (`ARB_imaging`) | On the CPU (`gl_imaging.cpp`): `glDrawPixels`, `glReadPixels`, `glCopyPixels`, `glTexImage*`, `glTexSubImage*` and `glCopyTex*` turn the image into float RGBA, run colour table, convolution (1D, 2D, separable; reduce, constant and replicate borders), post-convolution scale/bias and table, colour matrix (a 2-deep stack) with its scale/bias, the post-colour-matrix table, histogram and minmax, then continue on the result with pixel transfer bypassed (the GPU paths included). Tables up to 256 entries, filters up to 7x7 |
| Point sprites | The `GL_COORD_REPLACE` unit goes to texture stage 3, the only one the NV2A generates sprite coordinates for |
| `GL_CLAMP` | The NV2A's real GL clamp (`CLAMP_OGL`), not clamp-to-edge |
| Textures | 1D (as Nx1), 2D, 3D and cube maps, swizzled; S3TC as is; depth textures are NV2A shadow maps (PROJECT3D lookup, texel-first compare); uploads go through GL's pixel pipeline straight into the locked level |
| Non-power-of-two textures (`ARB_texture_non_power_of_two`) | The NV2A samples swizzled textures of power-of-two sides only. Each level is stored swizzled at the next power of two up, GL's image in its corner and the rest filled with the image's last column and row; texture coordinates are scaled to the corner (s × w/W, t × h/H, r × d/D), so filtering, mipmaps (GL's own chain, the LOD worked out from the scaled coordinates as GL does), `glGetTexImage`, sub-images and framebuffer objects (which draw into the storage levels, renderbuffers padded the same way) are exact. Cube maps, whose coordinates address whole faces, sample a copy resampled to the storage size (bilinear; made again when the texels change). S3TC formats on such sizes are stored uncompressed |
| Texture LOD | `BASE_LEVEL`/`MIN_LOD`/`MAX_LOD`/`MAX_LEVEL` as the NV2A's LOD clamps (`NV097_SET_TEXTURE_CONTROL0`, 4.8 fixed point): D3D's `MAXMIPLEVEL` holds the lowest level when it is whole; a fractional minimum or a maximum below the last level is written into the register after D3D's own texture flush, before every draw that follows a texture change |
| Occlusion queries | The NV2A visibility test |
| Pixel rectangles (`glDrawPixels`, `glCopyPixels`, `glBitmap`) | Window-space quads through the whole fragment pipeline; the image is a linear texture standing in for the primary colour. `glCopyPixels` of colour fills that texture on the GPU from the read buffer (the same blit as `glCopyTexSubImage2D`), so overlapping copies read the whole source first as GL says; with pixel transfer, a multisampled read buffer or pixels outside the window it reads back on the CPU, as depth and stencil copies do |
| Mipmap generation (`GL_GENERATE_MIPMAP`, `glGenerateMipmapEXT`) | On the GPU while the level can be drawn into (A8R8G8B8, X8R8G8B8, R5G6B5; a swizzled row of 64 bytes or more, so down to 16 texels wide in 32-bit storage): each level drawn from the one above with one bilinear sample at the shared corner of each 2x2 block, the box average. The smaller levels, and other storage, 3D textures and bordered images, are box-filtered on the CPU |
| `glCopyTexImage2D`, `glCopyTexSubImage2D` | On the GPU: the read buffer becomes a linear texture over its own memory and a point-sampled quad draws the rectangle into the texture level (2D, cube faces, rectangles; A8R8G8B8, X8R8G8B8 and R5G6B5 storage). The CPU path (read back, convert, swizzle) stays for other storage, pixel transfer, multisampled or swizzled read buffers, rectangles outside the window, border texels and while an occlusion query counts |
| Raster position, feedback, selection, line stipple, evaluators | The GL vertex pipeline on the CPU (`gl_cputnl.cpp`) where GL needs its results back; stippled lines are cut into dashes and drawn by the GPU: one stipple bit per pixel along the major axis, or, for smooth lines, per unit of length from the line's exact start (GL 1.5 section 3.4.4) |
| Accumulation buffer | 16 bits per channel in main memory, run on the CPU |
| Display lists | Every command records into the list while one is open (generated dispatch, `tools/gen_dispatch.py`); replay calls the implementations. A `glBegin`/`glEnd` block of float or unsigned-byte vertex attributes (each set before its first vertex) is compiled at `glEndList` into a vertex buffer in GPU memory and replayed as one hardware array draw |
| Framebuffer objects | The colour and depth/stencil surfaces are both swizzled or both linear, with pixels of one size when swizzled (the NV2A's rule; swizzled depth measured on the console, `RXDK-Libs-Tests/HwProbe`). Levels of power-of-two colour and depth textures (including mipmap levels, and packed depth/stencil textures) are drawn into directly as swizzled pairs and keep their mipmaps, normalized coordinates and wrap modes; renderbuffers are swizzled when their size allows and converted when a pairing needs the other layout; rectangles and a one-level 2D depth texture paired with one are linear. Anything else gets a stand-in surface in the pair's layout (on the side with fewer bits per pixel) copied back when the framebuffer is left. While one is bound, GL row 0 is the surface's first row. The window keeps its own depth buffer |
| Multisampling | `XGL_FLAG_MULTISAMPLE_2/4`: the NV2A's 2x/4x multisampled back buffer (`GL_SAMPLE_BUFFERS` 1); CPU reads average the samples |
| Texture borders | NV2A border textures: each level padded with a four-texel fringe holding the GL border texels, built when a `GL_CLAMP`/`GL_CLAMP_TO_BORDER` wrap reads them |
| `GL_NV_register_combiners(2)` | The NV2A's combiners are that extension's hardware: the application's setup is the combiner program; constants go straight to the factor registers |
| `GL_NV_texture_shader(2)` | The NV2A's texture shader stages (stage i = unit i): offset/dependent/dot-product modes, `PSInputTexture`, `PSDotMapping`, cull modes; signed formats are the sampler's per-channel sign bits, DSDT the bump formats, HILO `V16U16` |
| `GL_ARB_vertex_program` | Compiled to NV2A vertex microcode (most instructions map 1:1; EX2/LG2/POW are range-reduced polynomials around EXP/LOG); parameters are uploaded per draw; the viewport registers get GL's depth range. A program over the NV2A's native limits (136 instruction slots, 12 temporaries counting the spares POW/EX2/LG2/XPD/FRC/FLR need) still loads, as the extension guarantees (`GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB` is false), and runs on the CPU per vertex; a built-in pass-through program draws the results. `OPTION ARB_position_invariant` positions are the fixed pipeline's bit for bit: the program reads the composite matrix (modelview × projection × viewport) D3D keeps for the fixed pipeline in c-96..c-93 of the transform engine, which libgl has D3D write before each such draw (one fixed-function bracket), and the epilogue divides by w and adds the fixed pipeline's viewport offset |

## Status

libgl reports **OpenGL 1.5**. Every function of GL 1.0, 1.1, 1.2, 1.3, 1.4
and 1.5 is implemented (336 + 4 + 46 + 47 + 19 entry points, and the
optional GL 1.2 imaging subset, `GL_ARB_imaging`, on the CPU), and every
function of each extension below, 828 entry points in all (with GL 2.0's
`glStencilFuncSeparate`/`glStencilOpSeparate`/`glStencilMaskSeparate`). Verified on the console
(2026-12-03, release build, every suite run whole on the devkit with only a
retail console's 64 MB): piglit's GL 1.0–1.5 tests and libgl's own in
`RXDK-Libs-Tests/Piglit`, 268 runs, 260 pass, 6 skip (GL 2.0+ or extensions libgl
does not have; each has a GL 1.5 version among libgl's tests, all
passing), 2 fail; GLTests, 81 of 81 scenes matching a PC driver;
XGSwizzle, 27,738 swizzle cases; HwProbe's probes as before; the GL
title suite's 15 programs all run to the end, 1023 checks pass and 11
fail (each traced below: none is a GL 1.5 requirement). The 2 piglit failures are test
assumptions (`ext_framebuffer_object/error-handling` needs two colour
attachment points; `copyteximage CUBE` expects GL 3.0's depth cube maps).
Every advertised extension, its requirements and how each was verified:
[CONFORMANCE.md](CONFORMANCE.md).

| Version | What it brings |
|---|---|
| 1.0 / 1.1 | Everything in RGBA mode: immediate mode, vertex arrays, lighting and materials, texgen, clip planes, texture environment, fog, all fragment operations, polygon/line stipple, raster position, `glBitmap`/`glDrawPixels`/`glCopyPixels`, pixel transfer and maps, `glReadPixels` of colour, depth and stencil, accumulation buffer, feedback and selection, evaluators, attribute stacks, display lists, texture objects, polygon offset |
| 1.2 | 3D textures, BGRA and packed pixel formats, `glDrawRangeElements`, rescale normal, separate specular colour, texture LOD and base/max level, clamp to edge |
| 1.3 | Cube maps, compressed textures (S3TC/DXT1-5), multitexture (4 units), `GL_COMBINE`/`ADD`/`DOT3`, border clamp, multisampling, transpose matrices |
| 1.4 | Mipmap generation, depth textures and shadow comparison, secondary colour, fog coordinate, point parameters, blend colour/equation/separate functions, `glMultiDraw*`, `glWindowPos`, mirrored repeat, stencil wrap, LOD bias, crossbar texture environment |
| 1.5 | Vertex buffer objects, occlusion queries |

Extensions (the `GL_EXTENSIONS` string):

- ARB: `depth_clamp`, `depth_texture`, `imaging`, `matrix_palette`,
  `multisample`, `multitexture`, `occlusion_query`,
  `point_parameters`, `point_sprite`, `shadow`, `texture_border_clamp`,
  `texture_compression`, `texture_cube_map`, `texture_env_add`,
  `texture_env_combine`, `texture_env_crossbar`, `texture_env_dot3`,
  `texture_mirrored_repeat`, `texture_non_power_of_two`, `texture_rectangle`, `transpose_matrix`,
  `vertex_blend` (the NV2A's matrix blending), `vertex_buffer_object`,
  `vertex_program`, `window_pos`.
- EXT: `bgra`, `blend_color`, `blend_equation_separate`, `blend_func_separate`,
  `blend_minmax`, `blend_subtract`, `color_subtable`, `compiled_vertex_array`,
  `copy_texture`, `draw_range_elements`, `fog_coord`, `framebuffer_object`,
  `multi_draw_arrays`, `packed_depth_stencil`, `packed_pixels`,
  `paletted_texture`, `point_parameters`, `polygon_offset`, `rescale_normal`,
  `secondary_color`, `separate_specular_color`, `shared_texture_palette`,
  `stencil_two_side`, `stencil_wrap`, `subtexture`, `texture3D`,
  `texture_compression_s3tc`,
  `texture_cube_map`, `texture_edge_clamp`, `texture_env_add`,
  `texture_env_combine`, `texture_env_dot3`, `texture_filter_anisotropic`,
  `texture_lod_bias`, `texture_object`, `texture_rectangle`, `vertex_array`,
  `vertex_weighting`.
- NV: `blend_square`, `depth_clamp`, `fence`, `fog_distance` (the NV2A's radial fog),
  `multisample_filter_hint`,
  `occlusion_query`, `register_combiners` and `2`, `texgen_reflection`,
  `texture_env_combine4`, `texture_rectangle`, `texture_shader` and `2`,
  `vertex_program` and `1_1` (rewritten into the ARB language; tracked
  matrices).
- Others: `GL_ATI_separate_stencil`, `GL_IBM_texture_mirrored_repeat`, `GL_SGIS_generate_mipmap`,
  `GL_SGIS_texture_edge_clamp`, `GL_SGIS_texture_lod`.

Where the work runs: transform, lighting, clipping, rasterisation,
texturing, the fragment operations, vertex programs, combiners, texture
shaders, multisampling, occlusion queries and render-to-texture are the
NV2A's. The CPU does what the NV2A has no hardware for, or what GL needs
back in main memory: feedback, selection and the raster position; line
stipple (the dashes are drawn by the GPU); evaluators (the XDK's own
patches are tessellated on the CPU too); the accumulation buffer (the
NV2A has no wider-than-8-bit targets); `glReadPixels`; texture uploads
(swizzling); the small mipmap levels; the imaging subset; and matrix-palette
blending. `glCopyTexImage2D`,
`glCopyTexSubImage2D`, colour `glCopyPixels` and mipmap generation run on
the GPU (above). For speed, keep vertex data in buffer objects in the formats
listed under [How GL maps onto the NV2A](#how-gl-maps-onto-the-nv2a), and
put immediate-mode geometry in display lists.

Not available:

| Feature | Why | Could be added |
|---|---|---|
| OpenGL 2.0+ (GLSL), `GL_ARB_fragment_program` | The NV2A's pixel pipeline is fixed-function plus register combiners and texture shaders, not programmable; no multiple render targets | No |
| Colour-index mode, stereo | No index framebuffer; no stereo output | No |

Everything else in GL 1.0–1.5, the imaging subset included, is in. Two-sided
stencil, depth clamp, vertex weighting, the matrix palette, aux buffers and
the imaging subset were added on 2026-12-02 (see [Added](#added-2026-12-02)).

Known limits. The full list, per extension, with the specification's
requirement, what libgl does and how it was verified, is in
[CONFORMANCE.md](CONFORMANCE.md). What remains:

- Hardware limits (no accurate fallback). Each is a row of its own in
  CONFORMANCE.md, with the measurement. Four extensions have one and are
  not called conformant there (`ARB_shadow`,
  `ARB_texture_non_power_of_two`, `NV_register_combiners(2)`); GL 1.5
  itself has one:
  - Non-power-of-two mipmap levels whose size is not w/2^l (e.g. 12 of
    100) share one coordinate scale with level 0: up to one texel off at
    the far edge. NPOT cube maps are sampled from a copy resampled to the
    next power of two (exact at texel centres).
  - Shadow compare: the NV2A has one compare function and one clamp of r.
    Every unit gets its own function (made from the hardware's with an
    offset to r, complements in a combiner stage, EQUAL/NOTEQUAL beside an
    ordered function from a second lookup on a free stage), exact for
    every r in [0, 1]; a function outside the first compare unit's pair
    differs for texels of depth 0 or 1 with r outside [0, 1], and
    EQUAL/NOTEQUAL beside an ordered unit with all four stages taken
    compares one-sidedly.
  - Smooth points while all four texture units are in use (or texture
    shaders are on) are drawn square: the coverage needs a stage.
  - `NV_register_combiners`: no application stage is ever dropped. libgl's
    fix-ups are folded into the application's inputs; the few that need a
    combiner stage of libgl's (a complement read through `SIGNED_NEGATE`
    with a partner that cannot be negated, the EQUAL/NOTEQUAL sum) get one
    while fewer than 8 are used, and with all 8 that register is read
    without its fix-up.
- Software fallbacks (exact, slower):
  - Spotlights whose exponent the NV2A's spot function cannot follow within
    1/255 are lit on the CPU (`XGL_FLAG_HARDWARE_SPOTLIGHTS` keeps them on
    the GPU, up to about 2% off).
  - User clip planes are clipped on the CPU (exact);
    `XGL_FLAG_FAST_CLIP_PLANES` clips per fragment on free texture stages
    instead, where an edge exactly along a plane can differ by a pixel.
  - Attenuated points are sized on the CPU (rounded, or for smooth points
    covered exactly); points and sprites while multisampling, a vertex
    program's included, are made on the CPU; an orthographic volume on
    both sides of the eye plane gets its |z_eye| fog distance per vertex
    on the CPU.
  - NPOT texture coordinates beyond the padding's reach (and
    `GL_CLAMP_TO_BORDER` far outside) cut the primitive on the CPU.
  - Separate blend functions/equations draw twice (one channel set per
    pass), primitive by primitive when a pass could see the other's writes.
  - Vertex programs over the native limits, feedback, selection and the
    raster position under a program run the program on the CPU.
  - The matrix palette blends on the CPU; the imaging subset runs per pixel
    on the CPU.
- Other limits:
  - Framebuffer objects are not multisampled; aux buffers are not
    available on a multisampled window.
  - Framebuffer objects: swizzled targets need rows of at least 64 bytes;
    smaller levels and pairs whose layouts cannot agree go through
    stand-ins copied back on the CPU (slow).
  - `glClear` of part of a swizzled framebuffer-object surface runs on the
    CPU.
  - NPOT storage takes up to four times the image's memory (2D; eight for
    3D), e.g. 129x129 is stored 256x256.
  - Texture images the NV2A storage can't hold (a mipmap level or cube
    face in another format than the rest, or a level off the chain) are
    kept in system memory until the images agree; the texture is
    incomplete meanwhile, as in GL.
  - Lines are rasterized by the NV2A's rule, which GL 1.5 3.4.1 allows in
    place of diamond-exit (the pixel holding the start up to the one
    before the pixel holding the end); the line stipple counter counts
    those fragments.
  - No item is open in CONFORMANCE.md.

## Review fixes (2026-12-02)

Each item below was checked on a real Xbox (the devkit) unless it says
otherwise. "piglit" means the upstream test; `local/...` tests are libgl's
own, in piglit's style (`RXDK-Libs-Tests/Piglit/local`).

| Item | What was wrong / found | Result | Tested on a real Xbox |
|---|---|---|---|
| FBO error handling | `ext_framebuffer_object/error-handling` attaches its second image to `COLOR_ATTACHMENT0 + MAX_COLOR_ATTACHMENTS - 1`, which with libgl's one attachment point is `COLOR_ATTACHMENT0` again: the image is replaced and the framebuffer is complete, so its size and format checks need two attachment points (a test assumption). Fixed in libgl: `glDrawBuffer`/`glReadBuffer` with `COLOR_ATTACHMENT1` and up gave `INVALID_VALUE`; the extension says `INVALID_OPERATION` | `local/fbo-one-attachment` passes: `MAX_COLOR_ATTACHMENTS` 1, attachment 1 rejected (`INVALID_ENUM`) with attachment 0 kept, `INVALID_OPERATION` for draw/read buffers, `INCOMPLETE_DIMENSIONS` from a colour and a depth image of different sizes, draw/read buffer incompleteness. The upstream test still fails (its assumption) | Yes |
| `copy-pixels` | No power-of-two assumption in `glCopyPixels`: it reads back and draws through the linear scratch texture, any size. The upstream test draws its 60x60 source from a 60x60 `GL_TEXTURE_2D` (GL 2.0 NPOT), which GL 1.5 rejected, so the source was white | `local/copy-pixels-gl15` (the same copies, source drawn with `glDrawPixels`) passes; upstream passes since non-power-of-two textures were added | Yes |
| `lighting-state-updates` | Traced: `glLightfv` → `DIRTY_LIGHTING` → `SetLight` → `light_overrides` pushes `SET_LIGHT_SPOT_FALLOFF`/`DIRECTION`; the update reaches the GPU. The 3.3% difference is the NV2A's spot falloff (see Known limits) | Hardware approximation; upstream still fails | Yes |
| CPU user clipping | Clipped vertices were relit at their own (interpolated) position and normal; GL interpolates the original vertices' lit colours. Now lit on the CPU (both faces, colour material, separate specular), texgen too, then clipped and drawn prelit; flat-shaded stipple dashes take the segment's colour. Feedback/raster-position lighting now uses each vertex's colour-material colour | `local/user-clip-cpu-lit` (6 planes, all 4 texture units occupied, lit and two-sided) passes. Upstream `user-clip-all-planes` ran the per-fragment path and found its one edge pixel (it passes since exact CPU clipping became the default, see [Correctness round](#correctness-round-2026-12-03)) | Yes |
| `line-smooth-stipple` | Phase and dash ends were right (`local/line-stipple-exact`, non-smooth, exact). Measured (`local/line-smooth-measure`): the NV2A's smooth lines sit 1/8 pixel right of GL's; and smooth dashes were counted in whole pixels, so dash ends drifted along lines with a fractional start. Fixed both (screen-space offset; unit-length stipple pieces for smooth lines) | Upstream passes; every row within 0.002 of piglit's values | Yes |
| ARB vertex programs | A program over the native limits loaded and then drew with the fixed pipeline; one out of spare temporaries failed to load. ARB_vertex_program 2.14.3.7: programs within the `MAX_PROGRAM_*` limits (128 instructions, 12 temporaries, 96 parameters minimum) "are guaranteed to load", so they now load and run on the CPU | `local/vp-over-native` passes: 100-POW (2110 native slots), 12-temporary and generic-attribute programs, immediate and arrays | Yes |
| Extension aliases | 96 ARB/EXT/NV names added as forwards (`gl_aliases.cpp`); `glDrawArraysEXT`/`glArrayElementEXT` ran during `GL_COMPILE`. Found by the new test: the generated display-list recorder named its buffer `q`, shadowing a parameter `q`, so `glTexCoord4*`/`glMultiTexCoord4*` recorded a garbage q (fixed in `gen_dispatch.py`) | `local/ext-aliases` passes (proc lookup, `GL_COMPILE` records without effect, `glCallList` applies, `EXT_polygon_offset` units) | Yes |
| Interleaved VBOs, byte colours | The hardware fetch now takes `GL_UNSIGNED_BYTE` colours and `GL_SHORT` data | GLTests `vbo_types` (float positions with byte colours, short positions, short normals lit, a `GL_COMPILE` list with `glDrawArraysEXT`) matches the PC | Yes |
| GPU `glCopyPixels` and mipmap generation | New (`gpu_blit` in `gl_texture.cpp` shared with the GPU copy). Found while testing: GL's logic op, still set in D3D, applied to the blit into the image texture (piglit `xor-copypixels`); the blit now turns off every fragment state libgl keeps in D3D that changes what is written | `local/mipmap-generate` passes (every level against a box filter of the level above: RGBA8, RGB8 with alpha 1, RGB5, 256x32, a cube face, after `glCopyTexSubImage2D`; traced: levels down to 16 wide drawn by the GPU). `xor-copypixels`, `scissor-copypixels`, the copy-pixels sync tests, `local/copy-pixels-gl15`, `ext_framebuffer_object/mipmap` pass | Yes |
| `glCopyTexSubImage` | Found by piglit `copytexsubimage`: `XGSwizzleRect` (libxgraphics) misplaces rows when writing a sub-rectangle of a swizzled level, so partial `glTexSubImage2D`/`glCopyTexSubImage2D` updates were wrong; libgl now writes sub-rectangles itself. `glCopyTexImage` gave `INVALID_VALUE` for internal formats 1-4 (now `INVALID_ENUM`) and accepted depth formats on cube maps (now `INVALID_OPERATION`, GL 1.5 section 3.8.1). New: the GPU copy | `copytexsubimage`, `copyteximage` 1D/2D/3D/RECT, `-border`, `-clipping`, `local/copytexsub-diag` pass. `copyteximage CUBE` fails only on depth formats (it expects GL 3.0 depth cube maps) | Yes |

## Added (2026-12-02)

| Item | What | Test | Tested on a real Xbox |
|---|---|---|---|
| Depth clamp | `NV_depth_clamp`, `ARB_depth_clamp`. The hardware switch was probed first (`RXDK-Libs-Tests/HwProbe`): with `ZMIN_MAX_CONTROL` = `ZCLAMP_CLAMP` a quad at z 1.5 and one at z -0.5 draw at depth 1 and 0; D3D's value culls both. Found while testing: with a reversed `glDepthRange` (near > far) D3D programs the hardware clip range backwards; libgl now sets it | piglit `depth_clamp`, `depth-clamp-range`, `depthrange-clear` pass | Yes |
| Two-sided stencil | `EXT_stencil_two_side`, `ATI_separate_stencil` (two passes) | piglit `stencil-twoside`; `local/stencil-two-side-ext` (both faces, culling, immediate and arrays, with `glBlendFuncSeparate`, points, queries) | Yes |
| Vertex weighting | `EXT_vertex_weighting` | `local/vertex-weighting` (weights 1, 0, 0.5, 0.25; immediate and weight arrays; queries) | Yes |
| Matrix palette | `ARB_matrix_palette`, blended on the CPU | `local/matrix-palette` (indices and weights, immediate and arrays, `WEIGHT_SUM_UNITY`, lit normals through the palette, queries, errors) | Yes |
| Aux buffers | `GL_AUX0`..`GL_AUX3` | `local/aux-buffers` (drawing, reading, `glCopyPixels` and `glCopyTexSubImage2D` from them, the shared depth buffer) | Yes |
| Imaging subset | `ARB_imaging` on the CPU | `local/arb-imaging` (colour tables RGBA/luminance with scale and bias; 2D convolution with reduce, constant and replicate borders; separable and 1D (texture) convolution; post-convolution and post-colour-matrix scale/bias; colour matrix through `glDrawPixels`, `glReadPixels`, `glCopyPixels`, `glTexImage2D`; histogram and minmax with and without sink; a table from a display list; errors and proxies) | Yes |
| `glGetTexImage` of 3D textures | Crashed: `XGUnswizzleBox` was given NULL box and point with non-zero pitches (the XDK wants all four given or all zero) and dereferenced the point; the 3D border copy had the same call. Found by `local/texsubimage-sweep` | 3D readback in `local/texsubimage-sweep` | Yes |
| `GL_UNPACK_IMAGE_HEIGHT`, `GL_UNPACK_SKIP_IMAGES` (and the pack ones) | `glPixelStorei` accepted them and stored nothing, so 3D uploads ignored them. Found by `local/texsubimage-sweep` | `local/texsubimage-sweep`: 276 levels (every 2D size 1x1..256x256 in 7 formats, mipmap levels, cube faces, rectangles, 3D sub-boxes; random unpack state; read back and, for RGBA8, drawn 1:1) | Yes |
| Swizzled depth buffers | Not a libgl change: measured that the NV2A renders into a swizzled D24S8 buffer (see Known limits) | `RXDK-Libs-Tests/HwProbe` | Yes |

## Added (2026-12-02, evening)

| Item | What | Test | Tested on a real Xbox |
|---|---|---|---|
| Swizzled depth render targets | Framebuffer objects draw into swizzled pairs (above): power-of-two depth textures keep their storage, mipmaps, normalized coordinates and wrap modes; matched swizzled colour and depth (Z16 with R5G6B5, Z24S8 with 32-bit colour); the linear and stand-in paths stay for everything else | `local/fbo-depth-swizzled`: 20 configurations (Z24 and Z16 at levels 0-2, mixed pixel sizes both ways, packed depth/stencil texture, depth only, depth and colour renderbuffers, rectangles with a linearized depth texture and with a renderbuffer made linear, and the old paths forced) each checking depth test, scissored depth clear, stencil, colour and depth read back, `glGetTexImage`, shadow comparison, REPEAT on normalized coordinates and that the mipmaps stay. `local/fbo-depth-bench`: identical depth texels and images on all paths; a 256x256 shadow pass takes 0.52 ms (Z24) / 0.33 ms (Z16) swizzled, 42.6 / 34.9 ms linear direct, 238 / 226 ms through stand-ins; sampling the same either way | Yes |
| Packed depth/stencil textures had no stencil | A `GL_DEPTH24_STENCIL8` texture attached as depth and stencil gave the framebuffer 0 stencil bits, so the stencil test was off | `local/fbo-depth-swizzled` (stencil cases) | Yes |
| `GL_TEXTURE_BASE_LEVEL` with a non-mipmapped filter | The NV2A samples the texture's first level when mip filtering is off, whatever the LOD clamps say, so `BASE_LEVEL` was ignored with `GL_NEAREST`/`GL_LINEAR`; now point mip filtering clamped to the base level | `local/depth-tex-levels` (every level of Z16 and Z24 textures, by shadow comparison) | Yes |
| `NV_fence`, `NV_multisample_filter_hint` | See the table above. The filter hint used to be stored and ignored | `local/nv-fence`: fence semantics, errors, display lists; on a 4x multisampled window the box and gaussian resolves of a hard edge differ as they should | Yes |
| Staging ring for client arrays | Client-memory arrays are copied to GPU memory and fetched by the hardware instead of being converted vertex by vertex | `local/perf-bench`: `glDrawElements` from client arrays 3.67 → 0.34 ms a frame (12,000 indices, 11x), a vertex program drawing from client arrays 7.7 → 0.34 ms (23x); the full piglit suite and GLTests pass | Yes |
| `XGL_FLAG_NO_ALPHA`, `GL_*_BITS` | A window without alpha (GL's RGB visual). The bit-depth queries describe a bound framebuffer object's colour image instead of always the window's | piglit `rgba-mipmap-texture-with-rgb-visual` | Yes |

## Correctness round (2026-12-03)

| Item | What was wrong / found | Test | Tested on a real Xbox |
|---|---|---|---|
| User clip planes | Clipped per fragment by default, so a pixel exactly on a plane could differ (piglit `user-clip-all-planes` failed). Now clipped exactly on the CPU; `XGL_FLAG_FAST_CLIP_PLANES` keeps the per-fragment path | piglit `user-clip-all-planes` passes; `local/clip-plane-rules`, `local/user-clip-planes-count`, `local/clip-planes-bench` | Yes |
| Shadow compare per unit | Units shared the NV2A's one compare function. Each unit now gets its own (offset r, complement, second lookup for EQUAL/NOTEQUAL); what is left is in Known limits | `local/shadow-funcs-independent`, `local/shadow-funcs`, `local/shadow-r-clamp` | Yes |
| Register combiners never drop a stage | libgl's fix-up stages could push an 8-stage application program out. Fix-ups are folded into the application's inputs; a complemented unit read through `SIGNED_NEGATE` negates its partner instead | `local/rc-stage-budget` | Yes |
| Smooth attenuated points | Drawn square (the coverage table was for one size). Sized per point on the CPU and covered from a table of 64 sizes (radius within 0.025 px); 128-texel tables above 30 px, cleared next to empty texels so filtering cannot leak outside the disc | `local/smooth-point-coverage` (1.25 to 100 px, two sizes in one `glBegin`) | Yes |
| Attenuated point sizes | The NV2A derives sizes unrounded; they are now derived, clamped and rounded per point on the CPU | `local/point-attenuation-rounding` | Yes |
| Points and sprites from a vertex program while multisampling | Drawn by the hardware's square points. Made on the CPU from the program's outputs (circle coverage, sprite coordinates) | `local/msaa-coverage` | Yes |
| Fog in an orthographic volume on both sides of the eye | The NV2A's fog distance is signed z; GL's `EYE_PLANE_ABSOLUTE` is \|z\|. Per vertex on the CPU when the volume straddles z = 0 | `local/fog-ortho-straddle` (immediate, arrays, VBO, radial) | Yes |
| Viewport with no pixel in the window hung the GPU | A viewport above or right of the window reached D3D with a wrapped coordinate (the console needed a power cycle). Its draws are now dropped and D3D gets a one-pixel viewport | `local/gl15-viewport-clamp` | Yes |
| `ARB_vertex_blend` free weights | Four free weights were blended on the CPU; now the Xbox skin modes with as many weights as matrices blend them on the NV2A | `local/vertex-blend-cpu` | Yes |
| `GL_COMBINE` scale 4 | Measured against GL from the 8-bit inputs: within 8/255 (2 input steps × 4) | `local/combine-scales` | Yes |
| Piglit harness: floating-point state | Not libgl: the harness runs every test in one process (upstream gives each its own), and `general/roundmode-getintegerv`/`roundmode-pixelstore` leave the FPU rounding upward, so later depth conversions (D3D's and the tests') rounded up: `local/gl15-depth-clear-precision` read 24-bit depths 1.5 steps off in the full run only. Every test now starts from the process's x87 control word and MXCSR; a test that changes them is reported (`PIGLIT FPU`) | full suite: `gl15-depth-clear-precision` 0 of 198 depths wrong | Yes |
| `local/texture-memory-probe` check | It measures the whole console's memory in use; between rounds one page of the C heap (the conversions' buffers) comes and goes (0, +4 KB, 0, measured), which failed its exact-equality check though every texture gives back what it held. Now: rounds must come back to the same level and stay within a page, so something kept per texture or per cycle still fails | three runs alone and the full suite's numbers pass | Yes |
| GL 1.5 equivalents of piglit's 6 skips | New tests for what the skipped tests check, in GL 1.5 terms | `local/gl15-unused-attributes`, `gl15-polygon-mode-facing`, `gl15-viewport-clamp`, `gl15-bitmap-heart-dance`, `gl15-depth-clear-precision`, `gl15-occlusion-query-discard` | Yes |

## Found by the GL title suite (2026-12-02)

A suite of 15 OpenGL test programs written for another NV2A driver,
ported to libgl, found these. Each fix was checked on the devkit.

| Item | What was wrong | Test | Tested on a real Xbox |
|---|---|---|---|
| Buffer-object draws from vertex 65536 or of more than 65535 vertices | Both hung the GPU (the console needed a power cycle): the hardware's start vertex and count are 16 bits. Now drawn in runs from moved streams (see the mapping table) | title suite `gl_buffers` "index limit" and "large draw": from vertex 65534 and 65536, vertices 65000-66199, 70000-vertex triangles, strips, fans and line loops, against immediate mode | Yes |
| Client arrays drew stale vertices | The staging ring reuses addresses; the NV2A's vertex cache kept old vertices. The cache is now invalidated after each copy (as buffer objects already did). And the ring took its segment from the position, so an allocation ending exactly on a segment's end skipped the fence, and at the ring's end handed out memory past it (draws of 64 bytes filled it exactly: piglit `draw-sync` failed at draw 8192); the segment is now tracked | the full piglit suite (10 tests had regressed), GLTests `arrays_basic`, `interleaved` | Yes |
| `MAX_LEVEL`, `MIN_LOD`, `MAX_LOD` had no effect | libgl wrote its LOD clamps only while D3D's texture state was marked dirty, but any `D3DDevice_BeginPush` (texgen, texture matrices) makes D3D flush first and clears the mark, so they were never written (0 writes, measured); a whole `MIN_LOD` never reached D3D's own clamp. The same gating could drop libgl's lighting registers (spotlights, half vector, `GL_SINGLE_COLOR`); both are now written after every flush of their state | `local/tex-lod-clamp`: 11 cases (`MAX_LEVEL` 0 and 2, `MAX_LOD`, `MIN_LOD`, `BASE_LEVEL` with each, `MIN_LOD` 0.5 with linear mip filtering = half of each level), with the NV2A's texture control register read back | Yes |
| Scissored `glClear` in a swizzled framebuffer object | D3D clears a rectangle of a swizzled surface as if it were linear (wrong texels). Now cleared on the CPU. Also: libgl's CPU pixel writes (`glDrawPixels` fallbacks, stencil with a partial write mask) addressed swizzled surfaces as linear, and a partial-mask stencil clear ignored the scissor box | `local/fbo-swizzled-clear` (colour, depth, stencil and a masked stencil clear of one quadrant of a 64x64 pair, then the depth test and the texture's texels) | Yes |
| `GL_COMPRESSED_RGB_S3TC_DXT1` compressed on upload | The source's alpha went into the DXT1 blocks, so texels with alpha below 0.5 became transparent black (an RGB format has no alpha) | title suite `gl_textures` "compressed memory" | Yes |
| S3TC sub-images off the 4x4 blocks | Accepted; `GL_INVALID_OPERATION` now (`glTexSubImage2D`, `glCopyTexSubImage2D`) | title suite `gl_textures` | Yes |
| Drawing with an unloaded vertex program | `glDrawArrays`/`glDrawElements` drew with the fixed pipeline (and into an incomplete framebuffer object); both are `GL_INVALID_OPERATION` / `GL_INVALID_FRAMEBUFFER_OPERATION` now, as `glBegin` already was | title suite `gl_vertex_program` "loading" | Yes |
| ARB program parser | A bare number as a scalar operand (`RCP t.x, 2.0;`, `EX2 t.y, -1.0;`) was rejected; the grammar allows it. Error messages now name an undeclared identifier | title suite `gl_vertex_program` "instructions" | Yes |
| `GL_VERTEX_PROGRAM_BINDING_NV` | Not queryable (`GL_INVALID_ENUM`) | title suite `gl_vertex_program` | Yes |
| `glReadPixels` of colour with `glReadBuffer(GL_NONE)` | No error; `GL_INVALID_OPERATION` now | title suite `gl_framebuffers` | Yes |
| `ARB_position_invariant` | The position was computed with the same matrices but other arithmetic than the fixed pipeline's (D3D folds the viewport into one composite matrix; programs went through the viewport registers): a `GL_EQUAL` pass over a fixed-function one covered 2 of 1567 pixels. Now the fixed pipeline's own composite matrix (see the mapping table) | title suite `gl_vertex_program` "modes" (1567 of 1567); `local/vp-position-invariant`: window, offset viewport, alternating with fixed-function draws, a framebuffer object, every pixel equal | Yes |
| GL 2.0 separate stencil | `glStencilFuncSeparate`, `glStencilOpSeparate`, `glStencilMaskSeparate` and the `GL_STENCIL_BACK_*` queries, on the `ATI_separate_stencil` state | title suite `gl_state` | Yes |
| Non-power-of-two textures | Rejected with `GL_INVALID_VALUE` (as GL 1.5 says); most of the title suite's remaining failures followed from it. Now `ARB_texture_non_power_of_two` (see the mapping table and Known limits) | `local/npot-textures`: 100x60 drawn 1:1 with repeat and clamp, linear filtering at the edges, `glGetTexImage`, sub-images at odd places and at the corner, mipmap levels at their LOD and `GL_GENERATE_MIPMAP`, 1D (100) and 3D (6x5x3) at texel centres, a cube map of 6x6 faces, a framebuffer object of a 100x60 texture and depth renderbuffer (depth test, scissored and whole clears, read back three ways), a 96x64 shadow map, S3TC formats at 12x12 from both upload calls; piglit `tex3d-npot`, `fbo-generatemipmap-npot`, `cubemap npot`, `copy-pixels` | Yes |

Not changed: GLES fixed-point entry points and `GL_FIXED` arrays are not
GL 1.5.

### The title suite's 11 remaining checks (devkit, 2026-12-03)

All 15 titles run to the end; 11 of their checks still fail on the
console. Each was traced: none is a GL 1.5 requirement libgl misses, so
none is changed in libgl. "Driver-specific" means the check tests the
suite's original NV2A driver (its raw push-buffer API, its GPU heap, its
microcode assembler) or GL ES behaviour, not GL.

| Title: check | The check expects | libgl gives (devkit) | What the specification says | Driver-specific | Fix needed |
|---|---|---|---|---|---|
| `gl_framebuffers`: 16-bit depth with a swizzled 32-bit colour | `FRAMEBUFFER_UNSUPPORTED` (0x8CDD) | `FRAMEBUFFER_COMPLETE` (0x8CD5), and it draws | `EXT_framebuffer_object` 4.4.4.2 lets an implementation report `UNSUPPORTED` for any combination it cannot draw; it never requires it. libgl draws this pair (a 32-bit stand-in depth, converted back) | Yes: the original driver cannot draw the pair | No. Verified drawn correctly by `local/fbo-depth-swizzled` |
| `gl_framebuffers`: linear rectangle texture with a swizzled depth-stencil renderbuffer | `FRAMEBUFFER_UNSUPPORTED` | `FRAMEBUFFER_COMPLETE`, and it draws | As above (the renderbuffer is made linear) | Yes | No. `local/fbo-depth-swizzled` (rectangle with a renderbuffer made linear) |
| `gl_state`: colour material takes emission from `glColor` | (255, 0, 128): the red diffuse material back once `GL_EMISSION` is tracked | (0, 255, 128) | GL 1.5 2.14.3: while `COLOR_MATERIAL` is on, the tracked parameters are set from the current colour, so ambient and diffuse hold the green they tracked when the mode moves to `GL_EMISSION`. Green diffuse plus (0, 0, 0.5) emission is (0, 255, 128). The original driver selects the colour as a source in hardware instead of writing it into the material | Yes | No |
| `gl_state`: sprite on unit 3, s near its left / right (2 checks) | stage 3's sprite coordinate shown as red (48, 207) | black | The checks program the pixel shader with the original driver's raw push-buffer packets (`ShowCoordinates`: a stage enabled with no texture), which the test port's shim cannot reproduce through libgl. GL's sprite coordinates on unit 3 are not what is measured | Yes | No. GL behaviour verified by `local/sprite-multi-unit` and `local/msaa-coverage` |
| `gl_textures`: `glTexImage2D` DXT1 256x256 takes 32 KB | 32768 bytes more in use | 4096 | The shim's `gpu::GetMemoryStatistics` is the whole console's physical memory in use (`GlobalMemoryStatus`), in 4 KB pages: the 32 KB DXT1 texture deleted just before is reused. GL says nothing about memory accounting | Yes (the original driver's GPU-heap counter) | No |
| `gl_textures`: DXT5 256x256 with its mipmaps compressed on upload | 87424 bytes | 139264 | The same counter, which includes the C heap grown for the compression's transient RGBA buffers | Yes | No |
| `gl_textures`: the deleted textures give the GPU heap back after running out | used bytes equal before and after | 11096064 → 11165696 (+68 KB) | The same counter: the C heap the test itself filled and freed (`FillCHeap`) stays committed. libgl gives back every byte it held: `local/texture-memory-probe` and `local/memory-budget` (36 textures made until 2 MB were left, all deleted, every byte back) | Yes | No |
| `gl_vertex_program`: the program limits | 134 native instructions | 136 | `ARB_vertex_program`: the native limits are implementation-dependent; 136 is the NV2A's instruction slots (the original driver keeps 2 back for its own epilogue) | Yes | No |
| `gl_vertex_program`: the microcode assembles | the original driver's microcode assembler and its entry point | not available | Driver extensions, not part of GL | Yes | No (not part of the port) |
| `gl_buffers`: `glDrawArrays` from vertex 65534 | no error | the image matches; `GL_INVALID_ENUM` (0x0500) pending | The title called `glVertexPointer(3, GL_FIXED, …)` earlier, a GL ES 1.1 type: GL 1.5 2.8 makes that `INVALID_ENUM` (the pointer is not changed), and the error waits until this check's `glGetError` | Yes (GL ES) | No |

The two `DEVIATION` lines of `gl_state` (sprite t near its top and bottom)
are the same raw-push-buffer probe, marked by the suite itself as differing on
xemu.

### Performance (release libgl and D3D, `local/perf-bench`, 20-frame averages, 2026-12-03)

Built with `python RXDK-Libs-Tests/GLTests/build.py --lib-config Release --project Piglit`
(libgl at -Os, the release D3D). The 2026-12-02 column is the same
benchmark before this round's changes.

| Case | CPU per frame | Frame | 2026-12-02 frame |
|---|---|---|---|
| Immediate mode, 8000 textured coloured vertices | 3.21 ms | 3.29 ms | 3.31 ms |
| Client arrays, `glDrawArrays` (same) | 2.74 ms (waiting on the GPU) | 3.07 ms | 3.07 ms |
| Client arrays, `glDrawElements`, 12,000 indices | 0.28 ms | 0.33 ms | 0.34 ms |
| Buffer objects, `glDrawElements` | 0.13 ms | 0.31 ms | 0.32 ms |
| Display list (the 8000 vertices) | 0.01 ms | 3.04 ms | 3.03 ms |
| Vertex program, client arrays, indexed | 0.28 ms | 0.34 ms | 0.34 ms |
| 500 four-vertex draws | 0.98 ms (2.0 µs a draw) | 0.99 ms | 0.88 ms |
| 500 four-vertex draws, a texture bind between each | 2.20 ms (4.4 µs a draw) | 2.20 ms | 4.08 ms |
| 20 `glTexSubImage2D` 64x64 between draws | 1.60 ms (80 µs an upload) | 1.60 ms | 4.83 ms |
| 30 full-window quads (fill) | 0.02 ms | 3.74 ms | 3.74 ms |

What changed:

- Texture binding: when a newly bound texture sets its stage up as the one
  before it did (same format, filters, wrap modes, LOD settings), only the
  storage pointer changes; a bind no longer rebuilds all four stages and
  the combiner program (`flush_texture_bindings`).
- Upload synchronisation: a texel upload waits only for draws that may use
  that texture's storage (on a stage, or drawn into through a framebuffer
  object), through fences shared by up to 16 stage changes, instead of for
  the whole GPU. A sub-image upload no longer marks every texture stage for
  rebuilding.
- Upload conversion: RGBA, BGRA and RGB bytes go straight into 32-bit
  storage (the general per-texel path was 180 µs of a 240 µs 64x64 upload;
  libgl builds with `-fno-builtin`, so small `memcpy`s in hot loops are
  calls: `__builtin_memcpy` there).
- Buffer objects: `glBufferData` on a buffer a pending draw reads, and
  `glDeleteBuffers`, free the old storage after a fence instead of waiting
  for the GPU; `glBufferSubData`/`glMapBuffer` wait only when a draw since
  the last wait fetched from that buffer.

Per-draw cost of immediate mode rose from about 1.4 to 2.0 µs: `glBegin`
now decides per primitive whether the CPU must clip (wide points and lines,
line-mode polygons), light (spotlights), cut (NPOT coordinates) or fade
(point fade). Batching consecutive `glBegin`/`glEnd` blocks into one
hardware primitive would take most of that back; not done yet.

The 3 ms frames of the 8000-vertex cases are the GPU sampling a 64x64
texture without mipmaps onto 12-pixel quads (texture cache misses: the
same quads untextured take 0.8 ms).

Profiling: a libgl built with `-DXGL_PROFILE` keeps cycle counters per
path (`xgl_prof`, gl_internal.h), which perf-bench prints.

The final regression run (end of the correctness round, under the 64 MB
cap) measured the same within 0.12 ms a frame: immediate 3.30, client
arrays 3.07, elements 0.34, buffer-object elements 0.32, display list
3.04, vertex program 0.33, 500 draws 0.88 ms and 2.07 ms with a bind
between each, 20 sub-image uploads 1.65 ms, fill 3.73 ms.

#### CPU overhead round (2026-12-03, later)

Measured in the full regression run under the 64 MB cap (every suite
unchanged: piglit 260/2/6, GLTests 81 of 81, XGSwizzle 27,738 cases,
the GL title suite 1023/11). CPU time a frame, before → after:

| Case | Before | After |
|---|---|---|
| Client arrays, `glDrawElements`, 12,000 indices | 0.27 ms | 0.18 ms |
| Vertex program, client arrays, indexed | 0.28 ms | 0.18 ms |
| Buffer objects, `glDrawElements` | 0.15 ms | 0.10 ms |
| Immediate mode, lit 64x64 grid (24,576 `glNormal3fv` + `glVertex3fv`), frame | 5.36 ms | 3.74 ms |

The rest of perf-bench is unchanged (the 8000-vertex textured cases wait
on the GPU, see above).

- `glVertex`: whether a vertex needs anything but its position sent
  (captured for the CPU, blended on the CPU, faded, lit on the CPU) is
  decided once at `glBegin`; the common case is the position written
  inline. The vertices a connected primitive or a `glMaterial` between
  `glBegin` and `glEnd` needs again are kept in a ring written in place,
  where each vertex of a strip, fan or polygon used to copy two 420-byte
  records.
- Vertex data goes into the push buffer through D3D's own inline push
  (`D3DDevice_BeginState`/`EndState`): the five dwords of
  `D3DDevice_SetVertexData4f` without the call.
- `fabsf` and `sqrtf` are the processor's instructions (`andps`,
  `sqrtss`): under `-fno-builtin` they were calls into the C library,
  returning through the x87 stack, four of them a vertex in the clip
  plane test.
- Index lists: the range scan and the 16-bit copy look at the index type
  once a draw instead of once an index, and 16-bit indices from 0 go to
  the GPU as they are.

User clip planes (`local/clip-planes-bench`, a lit 64x64 grid, 8,192
triangles, one plane): exact CPU clipping is the default, the
per-fragment path is `XGL_FLAG_FAST_CLIP_PLANES`. Full regression run,
2026-12-03:

| Drawn from | No plane | Per fragment (fast flag) | Exact, default: plane outside the grid / through the middle |
|---|---|---|---|
| Client arrays | 0.36 ms | 0.40–0.42 ms | 0.71 / 6.5 ms |
| Buffer object | 0.28 ms | 0.39 ms | 0.52 / 7.2 ms |
| Immediate mode | 3.74 ms | 3.71 ms | 9.1 / 11.2 ms |

The default path tests every vertex against the plane on the CPU; the
primitives inside every plane go to the GPU as drawn, those a plane
crosses are cut and lit on the CPU in batches. A plane through the middle
of a lit draw costs most: each batch switches the hardware's lighting off
and back on.

Framebuffer-object depth (`local/fbo-depth-bench`, 256x256 shadow pass):
swizzled 0.51 ms (D24) / 0.33 ms (D16), linear direct 42.0 / 24.9 ms,
through stand-ins 239 / 221 ms; every path's depth texels identical.

### Memory on a 64 MB console (`local/memory-budget`, final run 2026-12-03)

Measured on the devkit with `run_devkit.py --mem-cap 64`, which keeps the
upper 64 MB of its 128 MB locked away so a test runs in the physical memory
a retail console has (49.7 MB free at the start, the debug monitor and the
piglit title's image, now holding all 268 tests, included):

| What | Memory |
|---|---|
| `xglInit`, 640x480: the D3D device (frame buffers, push buffer) | 4.1 MB |
| ... libgl's context | 72 KB |
| ... 2x multisampled window | 6.4 MB |
| Staging ring for client-array draws (first use) | 512 KB |
| 64 mipmapped 256x256 RGBA textures | 21.8 MB |
| A 20,000-vertex display list (compiled to a vertex buffer) | 1.5 MB |

With the device, the textures, 4 MB of buffer objects and the list, 16.6 MB
were still free; deleting them gave back all but 780 KB (the staging ring
and the C heap's one-time growth, the same as on 2026-12-02). Textures made
until 1.7 MB were left (31 of 1 MB) all drew; deleting them gave every byte
back and GL kept working. `local/texture-memory-probe`: compressed uploads
hold exactly their blocks in pages, and five rounds of textures made until
`GL_OUT_OF_MEMORY` and deleted end at the same level. The whole piglit run
(268 tests) runs under the cap; the largest test used 33 MB
(`local/msaa-coverage`, 4x multisampled).

## Tests

The tests live in their own folder, `RXDK-Libs-Tests`, next to this
checkout (its scripts find RXDK-Libs there, or wherever `RXDK_LIBS` points).

- `RXDK-Libs-Tests/Piglit`: piglit's OpenGL 1.0–1.5 tests, run on the console, and
  libgl's own in piglit's style (`RXDK-Libs-Tests/Piglit/local`). The harness makes
  each test's window from its config (no alpha for an RGB visual), honours
  `-subtest`, and draws into a framebuffer object when the window does not
  fit the screen (as piglit's `-fbo` mode).
- `RXDK-Libs-Tests/HwProbe`: probes of the NV2A's undocumented behaviour (swizzled
  depth buffers, depth clamp), run on the console.
- `RXDK-Libs-Tests/XGSwizzle`: libxgraphics' swizzle helpers, 27738 cases, on the PC
  and on the console.
- `RXDK-Libs-Tests/GLTests` renders the same scenes with libgl and with the PC's OpenGL
  driver and compares them pixel by pixel — see its README.

Running piglit on the devkit (from the folder holding both):

    python RXDK-Libs-Tests/GLTests/build.py --project Piglit
    python RXDK-Libs-Tests/Piglit/run_devkit.py <console-ip> <out_dir> --mem-cap 64 [--quick] [--only FRAGMENT...]

The title reports each test's time; the runner prints the slowest, writes
`<out_dir>/times.txt` and keeps the last time of every test in
`RXDK-Libs-Tests/build-out/piglit_times.json`. `--quick [SECONDS]` leaves out the tests that
took longer than that (default 20 s) last time: on 2026-12-03 nine tests
(`gl-1.0/blend` 220 s, `tex3d-npot` 134 s, `local/fbo-depth-bench` 42 s, ...)
took 560 of the 632 s, and the other 231 run in about 1.5 minutes including
deploying and launching, against 11 minutes for everything. Routine checks
use `--quick`; full runs at milestones. `--only` runs the tests whose names
contain a fragment (`--only local/` for libgl's own).
