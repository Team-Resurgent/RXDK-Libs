# libgl conformance report

An audit of libgl against the OpenGL 1.5 specification and the Khronos
specification of every extension in its `GL_EXTENSIONS` string
(`src/gl_context.cpp`). Started 2026-12-02. Each item gives the
requirement, what libgl does, and its status:

- **Verified (Xbox)**: fixed or confirmed and checked by a test on the
  devkit (a real Xbox), test named.
- **Conformant (code review)**: no discrepancy found reading the code
  against the spec; no dedicated hardware test beyond the suites.
- **Open**: a discrepancy not fixed yet (severity: rendering, count, error,
  query, state).
- **Hardware limit**: the NV2A cannot do it and no accurate fallback is
  practical; documented with its measured size.

An extension is only called conformant when every item under it is
Verified or Conformant; entry points existing or basic tests passing is
not enough.

## Summary

83 extensions advertised: 79 conformant, 4 with known deviations (hardware limits: `ARB_shadow`, `ARB_texture_non_power_of_two`, `NV_register_combiners`, `NV_register_combiners2`), 0 with open items. "Conformant" means every audited item is Verified (Xbox) or Conformant (code review); an extension with a known deviation is not called conformant, whatever the reason. GL 1.5 itself: one known deviation (smooth points while all four texture units are in use, below). The audit items are in the sections that follow.

| Extension | Status | Notes |
|---|---|---|
| GL_ARB_depth_clamp | Conformant | TRANSFORM_BIT verified |
| GL_ARB_depth_texture | Conformant | depth modes verified; r clamped before the compare |
| GL_ARB_imaging | Conformant | on the CPU |
| GL_ARB_matrix_palette | Conformant | blended on the CPU |
| GL_ARB_multisample | Conformant | coverage mask, smooth primitives, round points (vertex programs' too), resolve verified |
| GL_ARB_multitexture | Conformant |  |
| GL_ARB_occlusion_query | Conformant | counts verified exact, multipass and libgl's own blits excluded |
| GL_ARB_point_parameters | Conformant | fade, vertex programs verified; attenuated sizes rounded, smooth ones covered exactly |
| GL_ARB_point_sprite | Conformant | several COORD_REPLACE units and multisampling (vertex programs' points too) drawn as CPU quads |
| GL_ARB_shadow | Known deviations (hardware) | every unit its own function (all 8 x 8 pairs verified); a function outside the first unit's pair differs only for texels of depth 0 or 1 with r outside [0, 1]; EQUAL/NOTEQUAL beside an ordered unit with no free stage compares one-sidedly |
| GL_ARB_texture_border_clamp | Conformant | far sampling and depth borders verified |
| GL_ARB_texture_compression | Conformant | images of another format kept until the levels agree |
| GL_ARB_texture_cube_map | Conformant | faces of differing formats kept until they agree |
| GL_ARB_texture_env_add | Conformant |  |
| GL_ARB_texture_env_combine | Conformant | ADD_SIGNED x4 verified within 8/255 of GL from the 8-bit inputs (2 input steps times 4) |
| GL_ARB_texture_env_crossbar | Conformant | disabled-unit reference verified |
| GL_ARB_texture_env_dot3 | Conformant |  |
| GL_ARB_texture_mirrored_repeat | Conformant |  |
| GL_ARB_texture_non_power_of_two | Known deviations (hardware) | wrap modes exact for all coordinates; bordered images keep their border; mipmap levels whose size is not w/2^l and cube maps are hardware limits |
| GL_ARB_texture_rectangle | Conformant |  |
| GL_ARB_transpose_matrix | Conformant |  |
| GL_ARB_vertex_blend | Conformant | free weights in the Xbox skin modes; CPU paths blended on the CPU |
| GL_ARB_vertex_buffer_object | Conformant | lifetime and synchronisation verified |
| GL_ARB_vertex_program | Conformant | execution, invariance, clip planes, feedback, modelview[n]/palette bindings, matrixindex, point size, CURRENT_BIT verified |
| GL_ARB_window_pos | Conformant |  |
| GL_EXT_bgra | Conformant |  |
| GL_EXT_blend_color | Conformant |  |
| GL_EXT_blend_equation_separate | Conformant | verified exact (two passes) |
| GL_EXT_blend_func_separate | Conformant | verified exact (two passes) |
| GL_EXT_blend_minmax | Conformant |  |
| GL_EXT_blend_subtract | Conformant |  |
| GL_EXT_color_subtable | Conformant | imaging subset on the CPU |
| GL_EXT_compiled_vertex_array | Conformant | the locked vertex array copied once a lock, verified |
| GL_EXT_copy_texture | Conformant |  |
| GL_EXT_draw_range_elements | Conformant |  |
| GL_EXT_fog_coord | Conformant |  |
| GL_EXT_framebuffer_object | Conformant | errors, completeness, attachment lifetime verified |
| GL_EXT_multi_draw_arrays | Conformant |  |
| GL_EXT_packed_depth_stencil | Conformant | |
| GL_EXT_packed_pixels | Conformant |  |
| GL_EXT_paletted_texture | Conformant |  |
| GL_EXT_point_parameters | Conformant | as ARB_point_parameters |
| GL_EXT_polygon_offset | Conformant | polygon offset r: see core |
| GL_EXT_rescale_normal | Conformant | normals normalized instead of rescaled, which the extension (and GL 1.5 2.11.3) allows; the CPU paths do the same |
| GL_EXT_secondary_color | Conformant | attribute groups verified |
| GL_EXT_separate_specular_color | Conformant |  |
| GL_EXT_shared_texture_palette | Conformant | TEXTURE_BIT verified |
| GL_EXT_stencil_two_side | Conformant | verified exact |
| GL_EXT_stencil_wrap | Conformant |  |
| GL_EXT_subtexture | Conformant |  |
| GL_EXT_texture3D | Conformant |  |
| GL_EXT_texture_compression_s3tc | Conformant |  |
| GL_EXT_texture_cube_map | Conformant | as ARB_texture_cube_map |
| GL_EXT_texture_edge_clamp | Conformant |  |
| GL_EXT_texture_env_add | Conformant |  |
| GL_EXT_texture_env_combine | Conformant | as ARB_texture_env_combine |
| GL_EXT_texture_env_dot3 | Conformant | verified (no scale) |
| GL_EXT_texture_filter_anisotropic | Conformant |  |
| GL_EXT_texture_lod_bias | Conformant |  |
| GL_EXT_texture_object | Conformant |  |
| GL_EXT_texture_rectangle | Conformant | as ARB_texture_rectangle |
| GL_EXT_vertex_array | Conformant |  |
| GL_EXT_vertex_weighting | Conformant | CPU paths blended on the CPU |
| GL_ATI_separate_stencil | Conformant | verified exact |
| GL_IBM_texture_mirrored_repeat | Conformant |  |
| GL_NV_blend_square | Conformant |  |
| GL_NV_depth_clamp | Conformant | TRANSFORM_BIT verified |
| GL_NV_fence | Conformant |  |
| GL_NV_fog_distance | Conformant | orthographic volumes straddling the eye plane: \|z_eye\| per vertex, verified |
| GL_NV_multisample_filter_hint | Conformant | HINT_BIT verified |
| GL_NV_occlusion_query | Conformant | as ARB_occlusion_query |
| GL_NV_register_combiners | Known deviations (hardware) | no application stage is ever dropped (libgl's fix-ups folded into the application's inputs, its own stages only where room is left); with all 8 stages used, a register needing one of libgl's stages is read without its fix-up |
| GL_NV_register_combiners2 | Known deviations (hardware) | as NV_register_combiners |
| GL_NV_texgen_reflection | Conformant |  |
| GL_NV_texture_env_combine4 | Conformant | ADD_SIGNED x4 takes an extra combiner stage |
| GL_NV_texture_rectangle | Conformant | as ARB_texture_rectangle |
| GL_NV_texture_shader | Conformant | DSDT_MAG_INTENSITY verified |
| GL_NV_texture_shader2 | Conformant | as NV_texture_shader |
| GL_NV_vertex_program | Conformant | errors, tracking, evaluator attribute maps verified |
| GL_NV_vertex_program1_1 | Conformant | RCC verified |
| GL_SGIS_generate_mipmap | Conformant |  |
| GL_SGIS_texture_edge_clamp | Conformant |  |
| GL_SGIS_texture_lod | Conformant | LOD clamps verified |

## Suite runs (2026-12-03, physical Xbox devkit)

| Suite | Result |
|---|---|
| Piglit (`RXDK-Libs-Tests/Piglit`, Release, under a 64 MB retail-console cap: `run_devkit.py --mem-cap 64`; `RXDK-Libs-Tests/build-out/final2-piglit`) | 268 runs: 260 pass, 2 fail (`copyteximage CUBE`, `ext_framebuffer_object/error-handling`: test assumptions, libgl is right), 6 skip (need GLSL, ARB_fragment_program or GL 2.0+; each has a passing GL 1.5 version in `local/gl15-*`). `user-clip-all-planes` passes. `local/texture-memory-probe` passes alone (three runs) and with the full suite's numbers (its check was made to allow one C-heap page coming and going between rounds; a leak still fails it) |
| GLTests (`RXDK-Libs-Tests/GLTests`, Release) | 81 of 81 scenes match a PC driver |
| XGSwizzle (`RXDK-Libs-Tests/XGSwizzle`) | 0 of 27,738 cases failed |
| HwProbe (`RXDK-Libs-Tests/HwProbe`) | swizzled depth and depth clamp probes as measured before |
| GL title suite (15 programs, Release) | all 15 run to the end; 1023 checks pass, 11 fail (`gl_framebuffers` 2, `gl_state` 3, `gl_textures` 3, `gl_vertex_program` 2, `gl_buffers` 1), each traced in README "The title suite's 11 remaining checks": the original driver's behaviour, heap counter, assembler or GL ES expectations, none a GL 1.5 requirement |

The piglit harness runs every test in one process; upstream piglit gives
each its own. `general/roundmode-getintegerv` and `roundmode-pixelstore`
leave the FPU rounding upward, which made later tests' depth conversions
(D3D's and the tests' own) round up: the harness now starts every test
from the process's floating-point state and reports a test that changes
it (`PIGLIT FPU` lines).

Resource lifetime and synchronisation, added this round: `local/vbo-lifetime`,
`local/tex-bind-upload-sync` (binding, texel uploads between draws, a
texture replaced while bound, framebuffer-object draws), `local/memory-budget`
(64 MB: context, game-sized load, running out and recovering).

## Core OpenGL 1.5

| Item | Requirement | libgl | Status |
|---|---|---|---|
| Pixel centres, multisampled windows | ARB_multisample / §3.2: centres at half-integers | D3D already moves the viewport half a sample while multisampling; libgl's own -0.5 is applied only when it does not | Verified (Xbox): `local/msaa-alignment` (2x, 4x: edges on and between pixel boundaries), `local/nv-fence` |
| Spotlights | §2.14.1: spot factor (-VP·s)^e inside the cone, 0 outside | the NV2A's spot function is (s + L) / (M s + N) of a linear s, 0 for s <= 0 and not clamped to 1 (measured); a minimax search over all its parameters finds at best ~2% error against c^e for e > ~3. Spotlights whose fit is more than 1/255 off are lit on the CPU (exact; drawn prelit, one draw per primitive batch); hard-edged cones (e = 0) are exact in hardware as s / s; directional spotlights are a constant factor. `XGL_FLAG_HARDWARE_SPOTLIGHTS` keeps the fit on the GPU | Verified (Xbox): `local/spot-exact` (e 0/2/5/20/64, glBegin, arrays, lists: within 2.5/255), piglit `lighting-state-updates` |
| User clip planes, ties | §2.12: p and -p complementary | the clip stage discards d < 0; a plane whose first non-zero coefficient is negative is negated and its stage discards d >= 0 instead, so a pixel on the plane goes to exactly one of p and -p | Verified (Xbox): `local/clip-plane-rules` (vertical and diagonal planes through pixel centres) |
| User clip planes, wide points/lines, LINE/POINT-mode polygons | §2.12 clips points whole, lines before widening, adds clip edges | these are clipped geometrically on the CPU (wide, smooth, sprite or attenuated points; wide or smooth lines; non-FILL polygon modes), the rest per fragment | Verified (Xbox): `local/clip-plane-rules` |
| User clip planes, edge pixels | §2.12/§3.5.1: the clipped polygon's new edge rasterised like any edge | clipped exactly on the CPU by default (the new edge is an ordinary edge to the rasteriser); per fragment on free texture stages only with `XGL_FLAG_FAST_CLIP_PLANES` (an edge exactly along the plane can then differ by a pixel) | Verified (Xbox): piglit `user-clip-all-planes`, `local/clip-plane-rules`, `local/user-clip-cpu-lit` |
| Viewports with no pixel in the window | §2.11.1: any position; what they map is clipped by the window | draws dropped (nothing can reach the window), D3D given a one-pixel viewport; pixel rectangles unaffected. Before, a viewport above or right of the window reached D3D with a wrapped coordinate and hung the GPU (found by `local/gl15-viewport-clamp`) | Verified (Xbox): `local/gl15-viewport-clamp` (wholly above, past each edge, larger than the window) |
| Texture borders, far outside | §3.8.7: CLAMP_TO_BORDER clamps to the border texel of the row/column | the fringe repeats each border texel 4 texels out; coordinates past it are held at the fringe on the CPU (primitives cut, as for NPOT repeat) | Verified (Xbox): `local/border-clamp` (-2..3, nearest; GL_CLAMP linear past 1) |
| Texture borders: depth images, NPOT images, cube map layout | border texels kept | depth images keep them (the fringed copy, read through a colour alias of it without compare); NPOT images are fringed around their padded storage, the padding of an axis that clamps holding the border texels, of one that repeats or mirrors the wrapped image; cube map faces laid out as the other images | Verified (Xbox): `local/border-more` (NPOT 12x16, 12x10, 6x6: CLAMP_TO_BORDER nearest over -2..3, REPEAT s with CLAMP_TO_BORDER t, GL_CLAMP linear past both ends; depth 16x16 and 12x12 compared and as luminance; cube map GL_CLAMP at a face's edge) |
| S3TC with a border | §3.8.3: replaced by the base format | stored uncompressed with the border | Verified (Xbox): `local/border-clamp` (DXT5 internal format) |
| Separate blend factors | §4.1.7 one blend | two passes: pass 0 writes one channel set with GL's tests and no depth/stencil writes, pass 1 the rest with GL's whole state; primitive by primitive whenever a pass's writes could reach a later primitive (depth/stencil writes, RGB reading destination alpha); occlusion counting only in pass 1 (`NV097_SET_ZPASS_PIXEL_COUNT_ENABLE`) | Verified (Xbox): `local/multipass-exact` |
| Point fade | §3.3: with multisampling, points below the threshold drawn at it with alpha scaled by (size/threshold)^2 | the NV2A's minimum size is raised to the threshold; the alpha is scaled per vertex on the CPU, array draws of such points go through the immediate path | Verified (Xbox): `local/point-fade-arrays` (4x: glBegin, glDrawArrays, display list all 0.063) |
| Histogram/minmax sink | §3.6.5: the pixel groups go no further | texture images and copies with a sink: counted, no texel written (a full image is defined without contents) | Verified (Xbox): `local/imaging-sink-tex` |
| Line stipple, LINE-mode polygons | §3.5.4 applies, counter reset per polygon | the polygons taken apart on the CPU: facing and culling per polygon; a LINE face's boundary edges cut into dashes (the counter running on along the edges), each dash a triangle in the polygon's plane drawn in LINE mode with only the dash's edge flagged, so the NV2A's polygon offset (the polygon's slope), width and smoothing still apply; FILL/POINT faces as edge-flagged fans | Verified (Xbox): `local/stipple-line-polygons` (glBegin, glDrawArrays, mixed front/back modes) |
| Line stipple count | the fragments the line makes (3.4.2); the line's fragments within GL's allowance of the diamond-exit rule (3.4.1) | the NV2A makes one fragment per major-axis column from the pixel holding the start up to the one before the pixel holding the end, the ends snapped to 1/16 (probed, `local/line-ends-probe`: within 3.4.1's allowance, one fragment more or less, each within a pixel); the counter counts those columns, and each dash is cut inside its first column where the snapped cut lies nearest the line | Verified (Xbox): `local/line-stipple-diamond` (ends off pixel centres, integer and near pixel edges, both majors and directions, GL_LINES and a strip: every set-bit column lit once and the others dark; a dash's fragment can sit a pixel across the line from the unstippled line's, 1 in about 690, as line stipple is not among appendix A's invariant state), `local/line-stipple-exact` |
| Wide lines/points | §3.3/§3.4.2 non-antialiased sizes rounded to the nearest integer (at least 1) | rounded before they reach the NV2A, except smooth and sprite points and while multisampling; attenuated sizes rounded per point on the CPU (below) | Verified (Xbox): `local/size-rounding` (2.6 and 3.4 -> 3x3, 1.2 -> 1; widths 2.4 -> 2 rows, 2.6 -> 3) |
| Attenuated points | derived size rounded too | the NV2A derives sizes per vertex (6.3 fixed point), unrounded: attenuated points are captured, each one's size derived, clamped and rounded on the CPU, and runs of one size drawn with the hardware's attenuation off | Verified (Xbox): `local/point-attenuation-rounding` (sizes either side of each half, glBegin and arrays) |
| Smooth points, attenuated or with unit 3 textured | antialiased by coverage | attenuated: sized on the CPU as above (not rounded), each run's sprite d + 2 wide with the coverage table of the nearest of 64 sizes a factor 1.05 apart (circle within 0.025 px; tables made once, 4 or 16 KB, only those used); unit 3 textured: the units packed onto stages 0-2 and the coverage on stage 3 while a stage is free | Verified (Xbox): `local/smooth-point-coverage` (attenuated sizes 1.25-47 and clamped, two sizes in one glBegin; unit 3 textured) |
| Smooth points, all four texture units in use (or texture shaders on) | antialiased by coverage | drawn square with every unit's texture: the coverage needs a texture stage, and the NV2A has four | Hardware limit: four texture stages |
| Size limits | POINT_SIZE_MAX starts at the reported maximum | ALIASED_POINT_SIZE_RANGE reports 63.875, the NV2A's largest point; SMOOTH_POINT_SIZE_RANGE (= POINT_SIZE_RANGE) 61.875, a smooth point's sprite being 2 px wider; POINT_SIZE_MAX starts at 63.875 | Verified (Xbox): `local/combine-scales`, `local/smooth-point-coverage` (a larger size clamped to 61.875) |
| Smooth points | coverage: the area of each fragment's square inside the circle | a sprite 2 px wider than the point; stage 3 reads a table of that area (64x64 A8, 128x128 over 32 px, made per size, 8 sizes cached), which scales the alpha; a texel next to a zero one is zero too, so filtering adds no coverage past the circle's reach; sizes clamped to POINT_SIZE_MIN/MAX, then 1..61.875 | Verified (Xbox): `local/smooth-point-coverage` (summed coverage within 5% of pi r^2 for sizes 1, 3, 8, 20.5, 47, 61.875, on and off pixel centres; nothing past the circle; partly covered edges) |
| `GL_POLYGON_SMOOTH` with pixel rectangles | not applied | set aside with the other polygon state while glDrawPixels, glBitmap and glCopyPixels draw their quads, back afterwards | Verified (Xbox): `local/rect-no-smooth` (edge and corner pixels full with SRC_ALPHA blending; polygons smoothed again after) |
| Polygon offset r | smallest resolvable step | per depth buffer: 1 step of a 16-bit buffer, 2 of a 24-bit one (fp32 depth cannot tell 1 step apart near the near plane); set again when the framebuffer changes | Verified (Xbox): `local/polygon-offset-steps` (200 depths, window z and perspective, window, D16 and D24 framebuffer objects: units 1 resolves everywhere, D16's smallest resolving units is 1), piglit `gl-1.4/polygon-offset` |
| Feedback and clipped LINE/POINT-mode polygons | clipped first, then the polygon mode; LINE/POINT modes return boundary edges and the vertices starting them (edge flags); edges introduced by clipping are boundary edges, the rest of a cut edge keeps its flag (2.12); strips and fans ignore edge flags; a polygon over 8 vertices (fanned) returns its outline only | the same in feedback and in the CPU clipper of GL_RENDER (user planes); the NV2A's own clipper draws no edge along a near or far cut, so LINE/POINT-mode polygons with a vertex past near or far are clipped on the CPU (a hair inside the plane, so the NV2A does not cut them again) | Verified (Xbox): `local/feedback-edges` (feedback edges and vertices of a clipped triangle, a cut edge whose flag is FALSE; a LINE-mode triangle cut by the near plane drawn with its edge along the cut) |
| `GL_CLAMP` (POT textures) | §3.8.7 | NV2A CLAMP_OGL | Conformant (code review) |

piglit failures: `copyteximage CUBE` (expects GL 3.0 depth cube maps: libgl is right), `ext_framebuffer_object/error-handling` (one attachment point: libgl is right). Skips (GLSL, ARB_fragment_program, ARB_framebuffer_object or GL 2.0+): each has a GL 1.5 version in `RXDK-Libs-Tests/Piglit/local/gl15-*.c`, all passing: `unused-attributes` (no fragment program), `polygon-mode-facing` (two-sided lighting instead of gl_FrontFacing), `viewport-clamp` (it found a GPU hang, below), `bitmap-heart-dance` (a CPU-made reference), `depth-clear-precision` (EXT framebuffer objects, read back and depth-tested), `occlusion-query-discard` (the alpha test discards).

## Extensions

### Textures

| Extension | Item | Status |
|---|---|---|
| ARB_texture_non_power_of_two | Repeat, mirrored repeat, clamp-to-edge, clamp-to-border, GL_CLAMP: exact for any coordinates (padding by wrap mode, CPU cuts past its reach) | Verified (Xbox): `local/npot-wrap`, `local/npot-textures` |
| | Padding refreshed after GPU writes (framebuffer objects, copies, mipmap generation, clears) | Verified (Xbox): `local/npot-wrap` |
| | Mipmap levels whose size is not w/2^l (e.g. 12 of 100) | Hardware limit: one coordinate scale for all levels; up to one texel off at the far edge (measured, `local/npot-wrap`) |
| | Vertex programs: the same coordinate scaling (appended to the program's microcode, a constant per unit per draw) | Verified (Xbox): `local/vp-texcoord-scale` |
| | NPOT cube maps: sampled from a copy resampled to the next power of two (nearest-filtered textures keep whole texels, linear ones are resampled bilinearly) | Hardware limit (cube coordinates address whole faces): exact at texel centres only; piglit `cubemap npot` passes |
| | Bordered NPOT images keep their border: fringed around the padded storage | Verified (Xbox): `local/border-more` |
| | `glCopyTexImage2D` into an S3TC format at NPOT sizes (or with a border): stored uncompressed as glTexImage does (it took compressed padded storage and scrambled the image) | Verified (Xbox): `local/copytex-s3tc-npot` (DXT1/3/5 at 12x12, 20x8, 36x28; copy and sub-copy) |
| | S3TC images stored uncompressed read as their base format (TEXTURE_INTERNAL_FORMAT GL_RGB/GL_RGBA, COMPRESSED false), as ARB_texture_compression 3.8.1 says | Verified (Xbox): `local/compression-queries` |
| ARB/NV/EXT_texture_rectangle | target precedence cube > 3D > rectangle > 2D > 1D (issue 10; rectangle ranked above 3D before); glGetTexLevelParameter on TEXTURE_RECTANGLE; glGetTexImage level != 0 INVALID_VALUE; the rectangle proxy not compiled into lists; mipmap filters, REPEAT, compressed images INVALID_ENUM | Verified (Xbox): `local/texrect-rules`, piglit `arb_texture_rectangle/*` |
| | TEXTURE_BASE_LEVEL != 0: INVALID_OPERATION (the extension says ENUM in 3.8.4 and VALUE in its errors; GL 3.1 and piglit OPERATION) | Verified (Xbox): piglit `texture-base-level-error` |
| SGIS_generate_mipmap | GENERATE_MIPMAP_HINT in HINT_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| | generation into storage made with one level (the levels are made first, as glGenerateMipmapEXT does; nothing was generated before); compressed uploads generate too | Verified (Xbox): `local/genmip-border-depth` |
| ARB_texture_compression | generic compressed formats (stored uncompressed) read as their base format; TEXTURE_COMPRESSED_IMAGE_SIZE of a proxy or an uncompressed image INVALID_OPERATION; glGetCompressedTexImage of an uncompressed image INVALID_OPERATION | Verified (Xbox): `local/compression-queries` |
| | a level whose format or size the storage can't hold (another format than level 0's, or given before a level 0 it doesn't fit) | Verified (Xbox): `local/texture-image-kept` (the image is kept in system memory beside the storage: level queries, glGetTexImage and glTexSubImage use it, the texture is incomplete until the levels agree, and it joins the storage when the storage changes to match; an S3TC level is kept decoded and compressed again when it joins S3TC storage) |
| EXT_texture_compression_s3tc | glCompressedTexImage2D border 1 INVALID_OPERATION; 1D/3D INVALID_ENUM; NPOT images stored uncompressed and reported so (glGetCompressedTexImage of them INVALID_OPERATION, as for any uncompressed image) | Verified (Xbox): `local/compression-queries`, `local/copytex-s3tc-npot` |
| ARB_shadow / ARB_depth_texture | compare function per unit: the NV2A has one (SHADOWFUNC). The hardware function is the first compare unit's pair (LEQUAL/GREATER or GEQUAL/LESS; EQUAL with only EQUAL/NOTEQUAL units); every unit's own function is made from it with an offset added to r in its texture matrix, complements as 1 - the result in a combiner pre-stage, ALWAYS and NEVER 1 and 0 | Verified (Xbox): `local/shadow-funcs-independent` (all 8 x 8 function pairs on two units at r one step below, on and above the texel, immediate and arrays; three units LEQUAL, EQUAL and GREATER), `local/shadow-funcs` |
| | EQUAL/NOTEQUAL on one unit with an ordered function on another | a second lookup of the same texture on a free stage: EQUAL = (q <= D) - (q < D), NOTEQUAL its complement, summed in a pre-stage | Verified (Xbox): `local/shadow-funcs-independent` (arrays and immediate, every ordered function beside each) |
| | functions outside the first unit's pair (LESS beside LEQUAL, GREATER beside GEQUAL, either beside the other pair), and the EQUAL/NOTEQUAL pair | made with an offset of one step, which the hardware's clamp of r does not move: they differ from GL only for a texel of depth 0 or 1 with r outside [0, 1] | Hardware limit (one clamp, one function): exact for every r inside [0, 1] and every texel inside (0, 1) |
| | EQUAL/NOTEQUAL beside an ordered unit when all four stages are taken (the second lookup has none) | compared with the hardware's own function (EQUAL as LEQUAL or GEQUAL, NOTEQUAL its complement): wrong on one side of the texel | Hardware limit: four texture stages |
| | DEPTH_TEXTURE_MODE (LUMINANCE alpha 1, ALPHA colour 0) for COMBINE, crossbar and register combiner operands (a pre-stage rewrites the register; the fixed functions had it already) | Verified (Xbox): `local/shadow-funcs` |
| | the env colour of a unit after a depth or shadow pre-stage (read the next stage's constant before) | Verified (Xbox): `local/shadow-funcs` |
| | r clamped to [0, 1] before the compare (3.8.14: a cleared shadow map's texels of depth 1 pass LEQUAL for r > 1) | Verified (Xbox): `local/shadow-r-clamp` (texels 0, 0.5 and 1, r from -1.5 to 2.5, four functions, every TEXTURE_WRAP_R, 16 and 24 bits, 4x4 and NPOT 6x6, r from the coordinate and through the texture matrix) |
| EXT_texture_env_dot3 | DOT3_RGB_EXT / DOT3_RGBA_EXT accepted, results not scaled by RGB_SCALE (ARB's are) | Verified (Xbox): `local/combine-scales` |
| ARB/EXT_texture_env_combine | ADD_SIGNED with scale 4: the -0.5 from Arg1's half-bias input mapping (no output mapping has x4 with bias) | Verified (Xbox): `local/combine-scales` (within 8/255 of GL computed from the stored 8-bit texel and colour: each input within 2/255 of its 8-bit value at the combiner, measured 1.5, times 4) |
| NV_texture_env_combine4 | ADD_SIGNED with scale 4 (four products leave no input to bias): the sum to R0 unscaled, then an extra stage makes (R0 - 0.5) * 4 | Verified (Xbox): `local/combine-scales` (as above) |
| ARB_texture_env_crossbar | a source naming a disabled unit: the unit passes the previous colour (read zero before) | Verified (Xbox): `local/shadow-funcs` |
| | base-format expansion of another unit's texture (hardware formats; depth textures through the DEPTH_TEXTURE_MODE pre-stage) | Verified (Xbox): `local/shadow-funcs` (depth), Conformant (code review) (colour formats) |
| EXT_texture_lod_bias | the bias sum clamped to +-MAX_TEXTURE_LOD_BIAS (15) | Conformant (code review) |
| EXT_paletted_texture | glGetTexImage(GL_COLOR_INDEX) returns the indices (INVALID_ENUM for other textures); sub-images COLOR_INDEX only, copies into paletted images INVALID_OPERATION; palette width a power of two >= 1 | Verified (Xbox): `local/paletted-rules` |
| | initial palette one white RGBA entry (3.8), COLOR_TABLE_WIDTH 0 (state table): the spec has both | Conformant (code review) |
| EXT_shared_texture_palette | enable in TEXTURE_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| ARB_texture_border_clamp | a depth texture's border: the border colour's first component as the depth (compare against it) | Verified (Xbox): `local/genmip-border-depth` (probed: the NV2A does it) |
| ARB/EXT_texture_cube_map | a face given another storage format than the others | Verified (Xbox): `local/texture-image-kept` (the storage starts over in the new format and the other faces' images are kept beside it in system memory until they are given in that format too; the cube map is incomplete until all six agree, then each face samples its own image) |
| ARB/EXT_texture_env_add, ARB/IBM_texture_mirrored_repeat, EXT/SGIS_texture_edge_clamp, EXT_texture_filter_anisotropic, EXT_texture_object, EXT_texture3D, ARB_texture_env_dot3, NV_texgen_reflection, SGIS_texture_lod | — | Conformant (code review) |
| SGIS_texture_lod | LOD clamps | Verified (Xbox): `local/tex-lod-clamp` |

### Vertex processing

| Extension | Item | Status |
|---|---|---|
| ARB_vertex_program, NV_vertex_program(1_1) | user clip planes: ignored unless position-invariant, applied then (on the CPU: the program's outputs clipped in GL's eye space) | Verified (Xbox): `local/vp-cpu-semantics` |
| | feedback, selection, raster position run the program (on the CPU); raster position with no valid program is INVALID_OPERATION | Verified (Xbox): `local/vp-cpu-semantics` |
| | texture coordinates for padded/linear/shadow textures | Verified (Xbox): `local/vp-texcoord-scale` (a program the scaling would take over the native limits is made without it and runs on the CPU while a unit needs the scale, through the pass-through program, which applies it: the longest such program draws a 100x60 texture 1:1) |
| | line stipple with a program: dash lengths from the program's outputs | Conformant (code review) |
| | ARB_vertex_program drawing with no valid program from vertex arrays: INVALID_OPERATION | Verified (Xbox): GL title suite `gl_vertex_program` |
| | state.matrix.modelview[1..3] (ARB_vertex_blend) and state.matrix.palette[n] (ARB_matrix_palette) | Verified (Xbox): `local/vp-state-bindings` |
| | vertex.matrixindex: the current matrix indices (glMatrixIndex*, the matrix index array), in the register of a generic attribute the program does not read; as a colour and as an ARL index, on the hardware and in feedback | Verified (Xbox): `local/vp-matrixindex` (the array case went to the hardware streams without the indices before) |
| | vertex.weight[n] and vertex.matrixindex[n]: n a multiple of four below MAX_VERTEX_UNITS_ARB (4), so only 0; others refused at load | Verified (Xbox): `local/vp-matrixindex` |
| | vertex.weight: the current weights (glWeight* sets generic attribute 1 too) | Verified (Xbox): `local/vp-matrixindex` |
| | point size (issue 42, 3.3): with VERTEX_PROGRAM_POINT_SIZE result.pointsize, which the NV2A reads from oPts only while its point params are enabled (the GL point size was used before); without it PointSize; neither attenuated nor clamped to POINT_SIZE_MIN/MAX | Verified (Xbox): `local/vp-point-size` (glBegin, glDrawArrays), `local/msaa-coverage` (in pixels while multisampling) |
| | CURRENT_MATRIX(_STACK_DEPTH) in colour, vertex blend and palette modes (read past an array before) | Verified (Xbox): `local/current-matrix-modes` |
| | generic attributes in CURRENT_BIT (saved, restored and sent to the GPU again) | Verified (Xbox): `local/vp-state-bindings` |
| | glDeleteProgramsARB not compiled into display lists | Verified (Xbox): `local/vp-state-bindings` |
| | generic attribute 1 aliases the vertex weights both ways (glVertexAttrib(1) sets CURRENT_WEIGHT and vertex.weight; glWeight sets vertex.attrib[1]) | Verified (Xbox): `local/vp-matrixindex` |
| | NV: TrackMatrixNV takes TEXTUREi_ARB and COLOR; LoadProgramNV id 0 / len < 0 INVALID_VALUE, bad target INVALID_ENUM, a name of the other target INVALID_OPERATION; BindProgramNV target INVALID_ENUM, a state program's name INVALID_OPERATION; AreProgramsResidentNV unknown names INVALID_VALUE; DeleteProgramsNV not compiled into lists | Verified (Xbox): `local/nv-vp-rules` |
| | NV: VP1.1 RCC on the NV2A's own clamped reciprocal (it was RCP: wrong for very large and small inputs), also on the CPU; ARB programs reject RCC | Verified (Xbox): `local/nv-vp-rules` |
| | NV: evaluator maps of vertex attributes (MAP1/2_VERTEX_ATTRIBi_4_NV): taken over the conventional map an attribute aliases with vertex program mode on, attribute 0 makes the vertex (they did not exist) | Verified (Xbox): `local/nv-vp-rules` (glEvalMesh2 from attribute maps) |
| | ARB_position_invariant positions bit-exact | Verified (Xbox): `local/vp-position-invariant`, GL title suite `gl_vertex_program` |
| ARB_vertex_buffer_object | deleting a buffer unbinds it from every array (generic, weight, vertex weight, matrix index too) and from bindings saved by glPushClientAttrib | Verified (Xbox): `local/vbo-lifetime` |
| | storage a pending draw may read is freed after a fence (glDeleteBuffers, glBufferData), so neither waits for the GPU; glBufferSubData/glMapBuffer wait only when a draw since the last wait fetched from that buffer | Verified (Xbox): `local/vbo-lifetime` (data, sub data after draws; 200 replacements in a row) |
| | ELEMENT_ARRAY_BUFFER_BINDING pushed/popped with the vertex array group | Verified (Xbox): `local/vbo-lifetime` |
| | WEIGHT_ARRAY_BUFFER_BINDING_ARB query | Conformant (code review) |
| ARB_vertex_blend | units without WEIGHT_SUM_UNITY: the Xbox's skin modes with as many weights as matrices (D3DVBF_2/3/4WEIGHTS2/3/4MATRICES, NV097_SET_SKIN_MODE 2/4/6), so up to four free weights blend on the NV2A (four were blended on the CPU before, with a fifth zero matrix); one unit with a free weight is two matrices, the second zero (it scales the vertex and normal) | Verified (Xbox): `local/vertex-blend-cpu` (glBegin, glDrawArrays, lit normal) |
| | feedback, selection and the CPU clipping/stipple paths see the blended positions (a primitive assembled on the CPU is blended there) | Verified (Xbox): `local/vertex-blend-cpu` (feedback, stippled line) |
| | MODELVIEW1..3 stacks as deep as MODELVIEW's (were 4), overflow/underflow errors; VERTEX_BLEND, WEIGHT_SUM_UNITY, ACTIVE_VERTEX_UNITS in TRANSFORM_BIT, weights in CURRENT_BIT | Verified (Xbox): `local/vertex-blend-cpu` |
| | glWeight/glWeightPointer size outside 1..MAX_VERTEX_UNITS, glVertexBlendARB count outside 1..4: INVALID_VALUE | Conformant (code review) |
| EXT_vertex_weighting | feedback/selection and CPU primitives with the weighted position (blended on the CPU for them) | Verified (Xbox): `local/vertex-blend-cpu` |
| | MODELVIEW1_EXT stack as deep as MODELVIEW's, its depth query and errors; VERTEX_WEIGHTING in TRANSFORM_BIT, the weight in CURRENT_BIT | Verified (Xbox): `local/vertex-blend-cpu` |
| ARB_matrix_palette | MATRIX_PALETTE and CURRENT_PALETTE_MATRIX in TRANSFORM_BIT, CURRENT_MATRIX_INDEX in CURRENT_BIT | Conformant (code review) |
| ARB_matrix_palette | OBJECT_LINEAR texgen from the object position (made on the CPU before the blend; the GPU saw the eye-space vertex) | Verified (Xbox): `local/palette-texgen` |
| ARB_point_sprite | COORD_REPLACE on several units: the NV2A makes sprite coordinates for stage 3 only, so such points are quads made on the CPU (s 0..1 left to right, t 0..1 top down on each replaced unit, the derived size, discarded whole when the centre is clipped) | Verified (Xbox): `local/sprite-multi-unit` (glBegin and glDrawArrays) |
| | a unit without COORD_REPLACE keeps the point's coordinate while another unit has stage 3 | Verified (Xbox): `local/sprite-multi-unit` (immediate and array) |
| | sprite state applies to points only: the NV2A's sprite enable also replaced stage 3's coordinates of triangles (read 0), so it and the stage-3 placement are set only while points are drawn | Verified (Xbox): `local/sprite-multi-unit` |
| | POINT_SMOOTH ignored and the size not rounded while sprites are enabled | Verified (Xbox): `local/sprite-multi-unit` (smooth) |
| | COORD_REPLACE on a unit whose texture is incomplete: no sprite stage | Conformant (code review) |
| ARB/EXT_point_parameters | with vertex programs: not applied (ARB_vertex_program): no attenuation, no POINT_SIZE_MIN/MAX clamp | Verified (Xbox): `local/vp-point-size` |
| ARB_point_sprite | COORD_REPLACE while multisampling: the NV2A makes no sprite coordinates then (its sprite enable is its point smooth enable), so sprites are CPU quads as for several units | Verified (Xbox): `local/msaa-coverage` (2x, 4x) |
| | COORD_REPLACE under a vertex program while multisampling | the program run on the CPU for the points, the quads made in clip space from its outputs (its point size when it writes one) and drawn through the pass-through program | Verified (Xbox): `local/msaa-coverage` (2x, 4x: a program's sprite square with s and t replaced) |
| ARB_window_pos | raster distance 0, or the current fog coordinate when FOG_COORDINATE_SOURCE is FOG_COORDINATE (glRasterPos too); a valid raster position is a selection hit (glWindowPos and glRasterPos; neither recorded one before) | Verified (Xbox): `local/windowpos-rules` |
| EXT_vertex_array | the count argument kept and queried (*_ARRAY_COUNT_EXT), negative INVALID_VALUE | Verified (Xbox): `local/ext-legacy-queries` |
| EXT_rescale_normal | rescaling or, as the extension allows, normalizing | normalized on the GPU (the NV2A has no rescale) and in the CPU paths (feedback, raster position, CPU lighting), so a vertex lights the same either way | Verified (Xbox): piglit `gl-1.2/rescale-normal` |
| | the GPU's fixed pipeline normalizes instead | Allowed: the extension and GL 1.5 2.11.3 let an implementation normalize instead of rescaling (equal for unit-length normals, what the extension is for) |
| EXT_polygon_offset | POLYGON_OFFSET_BIAS_EXT query | Verified (Xbox): `local/ext-legacy-queries` |
| EXT_multi_draw_arrays | mode, type and Begin/End errors even when primcount is 0 | Conformant (code review) |
| ARB_multitexture | immediate-mode coordinates of a unit on another stage (unit 0 off and unit 1 on; a point sprite unit on stage 3): D3D applies TEXCOORDINDEX to vertex streams only and the fixed function reads stage n's coordinates from register n, so libgl writes each unit's to its stage's register (glDrawPixels' image stage likewise) | Verified (Xbox): `local/sprite-multi-unit` (unit 1 alone read unit 0's coordinates before) |
| ARB_multitexture, ARB_transpose_matrix, EXT_compiled_vertex_array, EXT_draw_range_elements, EXT_copy_texture, EXT_subtexture | — | Conformant (code review) |
| EXT_compiled_vertex_array | locked draws as unlocked ones (the locked vertex array copied once a lock and drawn from: colours changed between draws of a lock, a new vertex pointer while locked, draws past the locked range, positions changed between locks, interleaved arrays) | Verified (Xbox): `local/locked-arrays-cache` (also with over 512 KB of other arrays drawn in one lock, the staging ring coming round to the copy) |

### Fragments and framebuffers

| Extension | Item | Status |
|---|---|---|
| EXT_framebuffer_object | INVALID_FRAMEBUFFER_OPERATION from glDrawPixels, glBitmap, glCopyPixels, glReadPixels, glCopyTex(Sub)Image, glRasterPos/glWindowPos and glAccum through an incomplete framebuffer object | Verified (Xbox): `local/fbo-semantics` |
| | depth and stencil from different images: FRAMEBUFFER_UNSUPPORTED (one depth/stencil surface); the same packed image: complete (two different textures were taken as one before) | Verified (Xbox): `local/fbo-semantics` |
| | a texture or renderbuffer deleted while attached to an unbound framebuffer object stays attached there, nameless, and is freed with its last attachment (it was detached everywhere before); detached from the bound one | Verified (Xbox): `local/fbo-semantics` (drawn into after deletion), `local/fbo-depth-swizzled` |
| | no accumulation or aux buffers with a framebuffer object: ACCUM_*_BITS and AUX_BUFFERS 0, glAccum INVALID_OPERATION, accumulation clears skipped | Verified (Xbox): `local/fbo-semantics` |
| | glGenerateMipmapEXT on a cube map that is not cube complete: INVALID_OPERATION; FramebufferTexture3D level limit (log2 512) | Verified (Xbox): `local/fbo-semantics` |
| | glPopAttrib keeps the current draw/read buffer when the saved one is not valid for the bound framebuffer | Verified (Xbox): `local/fbo-semantics` |
| | glRenderbufferStorageEXT copied an uninitialised structure over the renderbuffer (found by the above: random flags) | Verified (Xbox): fixed, `local/fbo-depth-swizzled` |
| EXT_packed_depth_stencil | TEXTURE_STENCIL_SIZE of DEPTH_STENCIL / DEPTH24_STENCIL8 textures: 8 | Verified (Xbox): `local/fbo-semantics`, piglit `ext_packed_depth_stencil/*` |
| ARB_multisample | pixel centres | Verified (Xbox): `local/msaa-alignment` |
| | SAMPLE_COVERAGE keeps that fraction of the samples with 2 and with 4 per pixel (the mask has a nibble per pixel of each 2x2 block; the value's share is spread over the block, GL allows the dithering); INVERT the exact complement (0.5 kept both of 2 samples before) | Verified (Xbox): `local/msaa-coverage` (2x, 4x: 0.25/0.5/0.75 and inverted within 0.005 over 4x4 pixels; a value and its inverse add up to every sample once) |
| | LINE_SMOOTH and POLYGON_SMOOTH ignored while multisampling (3.2.1): the NV2A still widened smooth lines (a 1-wide line lit the rows either side), so its smooth enables and the smooth-line offset are off then; stipple counts like non-smooth lines | Verified (Xbox): `local/msaa-coverage` |
| | points are circles while multisampling, POINT_SMOOTH or not (3.3.3): the NV2A's sprite (point smooth) enable does nothing while multisampling, so no hardware disc can work; points are drawn as discs on the CPU (a fan within 0.1 pixel of the circle, the derived size, the fade below the threshold), covering samples as GL's do | Verified (Xbox): `local/msaa-coverage` (corners empty, area pi/4 within 0.01), `local/point-fade-arrays` |
| | the multisampled back buffer is resolved by D3D through texture stage 0 with POINTSPRITEENABLE left as it was, which moves stage 0's texture to stage 3: a frame ending with point sprites on resolved to white; the sprite enable is off for the swap | Verified (Xbox): `local/msaa-coverage` (sprites, swapped with them enabled) |
| | points under a vertex program while multisampling: circles (3.3.3) | discs made on the CPU from the program's outputs, as for fixed-function points | Verified (Xbox): `local/msaa-coverage` (2x, 4x: a 16-pixel program point's centre, corner and area pi/4) |
| NV_multisample_filter_hint | in HINT_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| ARB/NV_occlusion_query | slots handed out so no two pending queries share one; names reserved by Gen are objects only once begun; Begin with an unused name creates one; Gen/Delete while active INVALID_OPERATION; libgl's own blits and the extra pass of multipass draws not counted | Verified (Xbox): `local/multipass-exact` (counts 1200/2000/0; 4100 queries pending at once) |
| EXT_blend_func_separate / blend_equation_separate | GL's single blend (see core) | Verified (Xbox): `local/multipass-exact` |
| EXT_stencil_two_side / ATI_separate_stencil | faces drawn primitive by primitive in submission order unless the result cannot depend on order (wrapping counts, no depth or colour writes: shadow volumes); occlusion counts once | Verified (Xbox): `local/multipass-exact`, `local/stencil-two-side-ext`, piglit `stencil-twoside` |
| ARB/NV_depth_clamp | in TRANSFORM_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| NV_register_combiners(2) | enable and all combiner state in TEXTURE_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| | libgl's changes to texture registers (DEPTH_TEXTURE_MODE, depth views read as colour, shadow compare functions taken as 1 - the hardware's, zeroed texture shader registers) folded into each application input reading the register before a stage writes it: the channel select (alpha replicated, blue in the alpha portion) and the input mapping (1 - x as the complementary mapping, constants 0 and 1 as the ZERO register's), so the application keeps all 8 general combiners | Verified (Xbox): `local/rc-stage-budget` (8 stages reading a LUMINANCE shadow texture's alpha, an ALPHA one's colour, a depth view's colour and alpha, a GREATER unit beside a LEQUAL one), `local/shadow-funcs`, `local/ts-dsdt-mag-intensity` |
| | libgl's own stages (complements read through SIGNED_NEGATE with a partner that cannot be negated; the EQUAL/NOTEQUAL sum) | merged two per stage, placed before the application's; the application's stages are never dropped. With all 8 stages used and no room left, the EQUAL/NOTEQUAL pairs fall back first (one-sided compare), then a register goes without its stage and is read as the hardware gives it | Verified (Xbox) up to 7 application stages: `local/rc-stage-budget` (the pre-stage made, exact). Hardware limit with all 8 used: every application stage kept, that register read without its fix-up (`local/rc-stage-budget` prints it) |
| | a complemented shadow unit read through SIGNED_NEGATE (-(1 - x) = x - 1, which no input mapping gives) | the product's other input negated instead (constants, colours, fog and other registers with a negated mapping), so no stage is needed | Verified (Xbox): `local/rc-stage-budget` (8 stages, constant partner) |
| NV_texture_shader(2) | DSDT_MAG_INTENSITY: colour result (I, I, I, I) (a pre-stage replicates the stored intensity) and INTENSITY environment base | Verified (Xbox): `local/ts-dsdt-mag-intensity` |
| | enable and shader state in TEXTURE_BIT | Verified (Xbox): `local/attrib-ext-groups` (enable), Conformant (code review) (shader operations, cull modes, offset matrices) |
| NV_fence | FinishFenceNV (and the other non-Set commands) not compiled into display lists; errors for unset fences | Verified (Xbox): `local/nv-vp-rules`, `local/nv-fence` |
| NV_fog_distance | in FOG_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| | EYE_PLANE_ABSOLUTE (the absolute eye z): the plane's sign follows the side of the eye the view volume is on | as described, for perspective volumes and orthographic ones on one side | Verified (Xbox): `local/fog-ortho-straddle` (one-sided orthographic, perspective) |
| | an orthographic volume reaching both sides of the eye plane | no plane sign gives \|z_eye\| (and the NV2A's absolute mode does not fog, measured): the primitives are captured and each vertex gets \|z_eye\| as its fog coordinate, interpolated (GL 1.5 3.10 allows per-vertex fog) | Verified (Xbox): `local/fog-ortho-straddle` (eye z -1.5..1.5, immediate, arrays and VBO; EYE_RADIAL) |
| EXT_secondary_color / separate_specular_color | COLOR_SUM in FOG_BIT and ENABLE_BIT | Verified (Xbox): `local/attrib-ext-groups` |
| ARB_imaging | sink with texture images (see core) | Verified (Xbox): `local/imaging-sink-tex` |
| EXT_blend_color, EXT_blend_minmax, EXT_blend_subtract, NV_blend_square, EXT_stencil_wrap, EXT_fog_coord, EXT_packed_pixels, EXT_bgra | — | Conformant (code review) |
