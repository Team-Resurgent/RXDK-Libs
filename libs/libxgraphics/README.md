# libxgraphics

The XDK's XGraphics, built for RXDK: texture swizzling (`XGSwizzleRect`,
`XGSwizzleBox` and their unswizzle versions), S3TC compression, the shader
assembler, `xgmath`, and XFONT (packed into the same `libxgraphics.lib`).

## Fixes against the XDK code

The swizzle functions had bugs that only show up on partial updates. A
whole-level swizzle (`pRect`, `pPoint` and `Pitch` all NULL/0) was always
right.

| Function | What was wrong |
|----------|----------------|
| `XGSwizzleRect`, `XGUnswizzleRect` | The SSE/MMX block loops stepped through the linear buffer by `Width * BytesPerPixel` instead of `Pitch`. Inside each block, rows came from (or went to) the wrong buffer rows whenever the pitch was not the texture width, and reads or writes ran past the end of small buffers. Seen on the devkit as garbage rows when writing a 32x32 level in 16x16 quadrants. |
| `XGSwizzleRect`, `XGUnswizzleRect` | Levels with width <= 2 or height <= 1 were copied whole with `memcpy`, ignoring the rectangle, point and pitch. They now copy only the rectangle. |
| `XGSwizzleBox`, `XGUnswizzleBox` | `pBox->Left` (or `pPoint->u` when unswizzling) was added to the linear pointer as a byte offset, not a texel offset. Wrong for 2 and 4 bytes per pixel. |
