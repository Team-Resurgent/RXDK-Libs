"""Generate libgl's display-list dispatch layer.

Every GL entry point libgl implements is compiled under an internal name
(xgl_impl_glFoo, via gl_rename.h). The public glFoo symbols are generated
here: while a display list is being compiled they record the call into the
list (and run it too for GL_COMPILE_AND_EXECUTE); otherwise they just call
the implementation. Replaying a list calls the implementations directly.

Outputs (in libs/libgl/src):
  gl_rename.h    #define glFoo xgl_impl_glFoo for every implemented entry point
  gl_dispatch.h  op codes and the xgl_impl_* prototypes
  gl_dispatch.cpp  the public entry points and the replay switch

Commands GL never compiles into lists (GL 1.5 section 5.4) always run
immediately. Commands that take pointers record their data: fixed-size
vectors are handled here; images, maps and array draws have handwritten
record/replay code in gl_list.cpp (list_rec_*/list_play_*/list_expand_*).

Run from the repository root after adding or removing GL entry points:

    python libs/libgl/tools/gen_dispatch.py
"""
import pathlib
import re

root = pathlib.Path(__file__).resolve().parents[1]
src = root / "src"
inc = root.parents[1] / "shared" / "include" / "GL"

SKIP_FILES = {"gl_dispatch.cpp", "gl_list.cpp", "gl_procaddress.cpp"}

impl = set()
forwards = set()
for path in sorted(src.glob("*.cpp")):
    if path.name in SKIP_FILES:
        continue
    text = path.read_text(encoding="utf-8")
    impl.update(re.findall(r"APIENTRY\s+(gl[A-Z]\w*)\s*\(", text))
    # Entry points stamped out by macros, e.g. MTC(glMultiTexCoord2fv, ...)
    impl.update(re.findall(r"^(?:MTC|WEIGHTV|ATTRIBS)\((gl\w+),", text, re.M))
    # gl_aliases.cpp: forwards to public entry points, defined under their
    # internal names; never recorded themselves (what they call is)
    forwards.update(re.findall(r"APIENTRY\s+xgl_impl_(gl[A-Z]\w*)\s*\(", text))
impl |= forwards

protos = {}
for h in ("gl.h", "glext.h"):
    text = (inc / h).read_text(encoding="utf-8")
    for m in re.finditer(r"GLAPI[ \t]+([^;()#\n]+?)[ \t]*APIENTRY[ \t]+(gl\w+)[ \t]*\(([^;#]*?)\)[ \t]*;", text):
        ret, name, params = m.group(1).strip(), m.group(2), " ".join(m.group(3).split())
        protos.setdefault(name, (ret, params))

missing = sorted(n for n in impl if n not in protos)
if missing:
    raise SystemExit("no prototype for: " + ", ".join(missing))


def parse_params(params):
    if params.strip() in ("", "void"):
        return []
    out = []
    for i, p in enumerate(params.split(",")):
        p = p.strip()
        m = re.match(r"(.*?)(\w+)$", p)
        typ, nm = m.group(1).strip(), m.group(2)
        if not typ:            # unnamed parameter
            typ, nm = p, "a%d" % i
        out.append((typ, nm))
    return out


NOT_COMPILED = {
    "glIsList", "glGenLists", "glDeleteLists", "glFeedbackBuffer", "glSelectBuffer",
    "glRenderMode", "glColorPointer", "glEdgeFlagPointer", "glFogCoordPointer",
    "glFogCoordPointerEXT", "glIndexPointer", "glInterleavedArrays", "glNormalPointer",
    "glSecondaryColorPointer", "glSecondaryColorPointerEXT", "glTexCoordPointer",
    "glVertexPointer", "glClientActiveTexture", "glClientActiveTextureARB",
    "glDisableClientState", "glEnableClientState", "glPixelStoref", "glPixelStorei",
    "glReadPixels", "glGenTextures", "glDeleteTextures", "glAreTexturesResident",
    "glIsTexture", "glFinish", "glFlush", "glIsEnabled", "glPushClientAttrib",
    "glPopClientAttrib", "glGetError", "glGetString",
    # GL_EXT_vertex_array forwarders (the core calls they make do the work)
    "glVertexPointerEXT", "glNormalPointerEXT", "glColorPointerEXT", "glIndexPointerEXT",
    "glTexCoordPointerEXT", "glEdgeFlagPointerEXT", "glArrayElementEXT", "glDrawArraysEXT",
    # GL_EXT_compiled_vertex_array: client state
    "glLockArraysEXT", "glUnlockArraysEXT",
    # GL_ARB_vertex_program: not compiled (ARB_vertex_program, display lists)
    "glGenProgramsARB", "glDeleteProgramsARB", "glIsProgramARB", "glVertexAttribPointerARB",
    "glWeightPointerARB", "glVertexWeightPointerEXT", "glMatrixIndexPointerARB", "glGenFencesNV",
    "glDeleteFencesNV", "glIsFenceNV", "glTestFenceNV", "glFinishFenceNV", "glDeleteProgramsNV", "glGenProgramsNV", "glGenOcclusionQueriesNV", "glDeleteOcclusionQueriesNV", "glIsOcclusionQueryNV", "glIsProgramNV", "glAreProgramsResidentNV", "glVertexAttribPointerNV",
    "glEnableVertexAttribArrayARB", "glDisableVertexAttribArrayARB",
}
NOT_COMPILED_PREFIX = ("glGet", "glGenFramebuffers", "glDeleteFramebuffers", "glBindFramebuffer",
                       "glIsFramebuffer", "glCheckFramebufferStatus", "glFramebufferTexture",
                       "glFramebufferRenderbuffer", "glGenerateMipmap", "glGenRenderbuffers",
                       "glDeleteRenderbuffers", "glBindRenderbuffer", "glIsRenderbuffer",
                       "glRenderbufferStorage", "glGenBuffers", "glDeleteBuffers", "glBindBuffer", "glBufferData",
                       "glBufferSubData", "glMapBuffer", "glUnmapBuffer", "glIsBuffer",
                       "glGenQueries", "glDeleteQueries", "glIsQuery")

# Handwritten in gl_list.cpp: list_rec_X records (the call then runs too
# when compiling and executing), list_play_X replays.
SPECIAL = {
    "glPolygonStipple", "glBitmap", "glDrawPixels", "glTexImage1D", "glTexImage2D",
    "glTexImage3D", "glTexSubImage1D", "glTexSubImage2D", "glTexSubImage3D",
    "glCompressedTexImage1D", "glCompressedTexImage2D", "glCompressedTexImage3D",
    "glCompressedTexSubImage1D", "glCompressedTexSubImage2D", "glCompressedTexSubImage3D",
    "glMap1f", "glMap1d", "glMap2f", "glMap2d", "glPrioritizeTextures",
    "glPixelMapfv", "glPixelMapuiv", "glPixelMapusv", "glColorTableEXT", "glColorSubTableEXT",
    "glColorTable", "glColorSubTable", "glConvolutionFilter1D", "glConvolutionFilter2D", "glSeparableFilter2D",
}
# Handwritten list_expand_X: records the equivalent public calls, which also
# run them when compiling and executing.
EXPAND = {
    "glDrawArrays", "glDrawElements", "glDrawRangeElements", "glArrayElement",
    "glMultiDrawArrays", "glMultiDrawElements", "glRectfv", "glRectdv", "glRectiv", "glRectsv",
}

PNAME_VECTOR = re.compile(r"^gl(Light|Material|LightModel|TexParameter|TexEnv|TexGen|Fog|PointParameter|"
                          r"CombinerParameter|CombinerStageParameter|ColorTableParameter|ConvolutionParameter)[fid]v(ARB|EXT|NV)?$")
FIXED_VECTOR = re.compile(r"^gl(Color|SecondaryColor|Normal|Vertex|TexCoord|MultiTexCoord|RasterPos|WindowPos|EvalCoord)([1-4])(b|s|i|f|d|ub|us|ui)v(ARB|EXT)?$")
ONE_VECTOR = re.compile(r"^gl(Index(d|f|i|s|ub)v|EdgeFlagv|FogCoord[fd]v(EXT)?|VertexWeightfvEXT)$")
MATRIX = re.compile(r"^gl(Load|Mult)(Transpose)?Matrix[fd](ARB)?$")


VATTRIB_VECTOR = re.compile(r"^glVertexAttrib([1-4])N?(b|s|i|f|d|ub|us|ui)v(ARB|NV)$")
VATTRIBS_VECTOR = re.compile(r"^glVertexAttribs([1-4])(s|f|d|ub)vNV$")


def vector_count(name):
    m = VATTRIB_VECTOR.match(name)
    if m:
        return m.group(1)
    if re.match(r"^glProgram(Env|Local)Parameter4[fd]vARB$", name):
        return "4"
    m = VATTRIBS_VECTOR.match(name)
    if m:
        return "(size_t)(count > 0 ? count : 0) * %s" % m.group(1)
    if re.match(r"^glProgramParameter4[fd]vNV$", name):
        return "4"
    if re.match(r"^glProgramParameters4[fd]vNV$", name):
        return "(size_t)(count > 0 ? count : 0) * 4"
    if re.match(r"^glMatrixIndex(ub|us|ui)vARB$", name):
        return "(size_t)(size > 0 ? size : 0)"
    if re.match(r"^glWeight(b|s|i|f|d|ub|us|ui)vARB$", name):
        return "(size_t)(size > 0 ? size : 0)"
    if name == "glExecuteProgramNV":
        return "4"
    if name in ("glDeleteProgramsNV", "glRequestResidentProgramsNV"):
        return "(size_t)(n > 0 ? n : 0)"
    if name == "glLoadProgramNV":
        return "(size_t)(len > 0 ? len : 0)"
    if name == "glDeleteProgramsARB":
        return "(size_t)(n > 0 ? n : 0)"
    if name == "glProgramStringARB":
        return "(size_t)(len > 0 ? len : 0)"
    m = FIXED_VECTOR.match(name)
    if m:
        return m.group(2)
    if ONE_VECTOR.match(name):
        return "1"
    if MATRIX.match(name):
        return "16"
    if name == "glClipPlane":
        return "4"
    if PNAME_VECTOR.match(name):
        return "list_pname_count(pname)"
    return None


def kind(typ):
    t = typ.replace("const", "").strip()
    if "*" in t:
        return "ptr"
    if t in ("GLdouble", "GLclampd"):
        return "d"
    if t in ("GLfloat", "GLclampf"):
        return "f"
    return "i"


def slot(typ):
    return 8 if kind(typ) == "d" else 4


names = sorted(impl)
rename = ["/* Generated by libs/libgl/tools/gen_dispatch.py -- do not edit. */",
          "/* Internal names for libgl's GL implementations; the public gl* symbols are",
          "   the display-list dispatch in gl_dispatch.cpp. */",
          "#pragma once"]
for n in names:
    rename.append("#define %s xgl_impl_%s" % (n, n))
(src / "gl_rename.h").write_text("\n".join(rename) + "\n", encoding="utf-8")

compiled = [n for n in names if n not in NOT_COMPILED and n not in forwards and
            not n.startswith(NOT_COMPILED_PREFIX)]
hdr = ["/* Generated by libs/libgl/tools/gen_dispatch.py -- do not edit. */",
       "#pragma once",
       "",
       "namespace xgl {",
       "enum ListOp : uint16_t {",
       "    OP_END = 0,",
       "    OP_CallList,",
       "    OP_CallLists,",
       "    OP_ArrayDrawBegin,   /* a compiled array draw: an error inside glBegin/glEnd */",
       "    OP_ArrayDrawEnd,"]
for n in compiled:
    hdr.append("    OP_%s," % n)
hdr += ["    OP_COUNT",
        "};",
        "} // namespace xgl",
        "",
        'extern "C" {']
for n in names:
    ret, params = protos[n]
    hdr.append("%s APIENTRY xgl_impl_%s(%s);" % (ret, n, params))
hdr.append("}")
(src / "gl_dispatch.h").write_text("\n".join(hdr) + "\n", encoding="utf-8")

out = ["/* Generated by libs/libgl/tools/gen_dispatch.py -- do not edit. */",
       "/* Public GL entry points: record into the open display list, or run. */",
       "#define XGL_NO_RENAME 1",
       '#include "gl_internal.h"',
       '#include "gl_dispatch.h"',
       '#include "gl_list.h"',
       "",
       "using namespace xgl;",
       "",
       'extern "C" {',
       ""]
play = ["namespace xgl {", "", "void list_play_generated(uint16_t op, const uint8_t *p)", "{",
        "    switch (op) {"]

for n in names:
    ret, params = protos[n]
    plist = parse_params(params)
    args = ", ".join(nm for _, nm in plist)
    sig = "%s APIENTRY %s(%s)" % (ret, n, params if params.strip() else "void")
    is_void = ret == "void"
    call = "xgl_impl_%s(%s)" % (n, args)
    out.append(sig)
    out.append("{")
    if n not in compiled:
        out.append("    %s%s;" % ("" if is_void else "return ", call))
        out.append("}")
        out.append("")
        continue
    if n in EXPAND:
        out.append("    if (g_listRecording) {")
        out.append("        list_expand_%s(%s);" % (n, args))
        out.append("        return;")
        out.append("    }")
        out.append("    %s;" % call)
        out.append("}")
        out.append("")
        continue
    if n in SPECIAL:
        out.append("    if (g_listRecording) {")
        out.append("        list_rec_%s(%s);" % (n, args))
        out.append("        if (!g_listExecute)")
        out.append("            return;")
        out.append("    }")
        out.append("    %s;" % call)
        out.append("}")
        out.append("")
        play.append("    case OP_%s: list_play_%s(p); break;" % (n, n))
        continue
    scalars = [(t, nm) for t, nm in plist if kind(t) != "ptr"]
    ptrs = [(t, nm) for t, nm in plist if kind(t) == "ptr"]
    vcount = None
    if ptrs:
        vcount = vector_count(n)
        if vcount is None or len(ptrs) != 1 or plist[-1][1] != ptrs[0][1]:
            raise SystemExit("needs handwritten list code: %s(%s)" % (n, params))
    fixed = sum(slot(t) for t, _ in scalars)
    out.append("    if (g_listRecording) {")
    if ptrs:
        et = ptrs[0][0].replace("const", "").replace("*", "").strip()
        if et in ("void", "GLvoid"):
            et = "GLubyte"
        out.append("        size_t rec_n = %s;" % vcount.replace("cnt", "rec_n"))
        out.append("        uint8_t *rec_ = list_alloc(OP_%s, %d + rec_n * sizeof(%s));" % (n, fixed, et))
    else:
        out.append("        uint8_t *rec_ = list_alloc(OP_%s, %d);" % (n, fixed))
    # The temporaries' names (rec_, rec_n, rec_i) are no GL parameter's: a
    # parameter named q (glTexCoord4f's) once shadowed the buffer pointer.
    out.append("        if (rec_) {")
    off = 0
    for t, nm in scalars:
        k = kind(t)
        if k == "i":
            out.append("            { int32_t rec_i = (int32_t)%s; memcpy(rec_ + %d, &rec_i, 4); }" % (nm, off))
        else:
            out.append("            memcpy(rec_ + %d, &%s, %d);" % (off, nm, slot(t)))
        off += slot(t)
    if ptrs:
        et = ptrs[0][0].replace("const", "").replace("*", "").strip()
        if et in ("void", "GLvoid"):
            et = "GLubyte"
        out.append("            if (%s)" % ptrs[0][1])
        out.append("                memcpy(rec_ + %d, %s, rec_n * sizeof(%s));" % (fixed, ptrs[0][1], et))
    out.append("        }")
    out.append("        if (!g_listExecute)")
    out.append("            return;")
    out.append("    }")
    out.append("    %s;" % call)
    out.append("}")
    out.append("")
    # replay
    lines = ["    case OP_%s: {" % n]
    off = 0
    pargs = []
    for t, nm in plist:
        k = kind(t)
        if k == "ptr":
            et = t.replace("const", "").replace("*", "").strip()
            if et in ("void", "GLvoid"):
                et = "GLubyte"
            pargs.append("(const %s *)(p + %d)" % (et, fixed))
            continue
        tt = t.replace("const", "").strip()
        if k == "i":
            lines.append("        int32_t v%d; memcpy(&v%d, p + %d, 4);" % (off, off, off))
            pargs.append("(%s)v%d" % (tt, off))
        else:
            lines.append("        %s v%d; memcpy(&v%d, p + %d, %d);" % (tt, off, off, off, slot(t)))
            pargs.append("v%d" % off)
        off += slot(t)
    lines.append("        xgl_impl_%s(%s);" % (n, ", ".join(pargs)))
    lines.append("        break;")
    lines.append("    }")
    play += lines

out.append("} // extern \"C\"")
out.append("")
play += ["    default:", "        break;", "    }", "}", "", "} // namespace xgl", ""]
(src / "gl_dispatch.cpp").write_text("\n".join(out + play), encoding="utf-8")
print("%d entry points, %d compiled into lists" % (len(names), len(compiled)))
