/*
 * libgl: attribute stacks (glPushAttrib/glPopAttrib,
 * glPushClientAttrib/glPopClientAttrib) -- GL 1.5 section 6.1.14 and its
 * state tables, which say which state each group holds.
 *
 * A push saves a copy of the whole context; a pop copies back only the
 * fields of the groups that were pushed and then re-sends all render state
 * to the hardware. GL_TEXTURE_BIT also saves the parameters of the bound
 * texture objects (restored into them if they still exist).
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

struct TexParams {
    GLuint name;
    GLenum minFilter, magFilter, wrapS, wrapT, wrapR;
    GLfloat borderColor[4], priority, minLod, maxLod, lodBias, maxAnisotropy;
    GLint baseLevel, maxLevel;
    bool generateMipmap;
    GLenum compareMode, compareFunc, depthMode;
};

struct AttribFrame {
    GLbitfield mask;
    Context saved;
    TexParams tex[kMaxUnits][TEX_TARGETS];
    EvalAttrib eval;
};

struct ClientAttribFrame {
    GLbitfield mask;
    Context saved;
};

static void save_tex(TexParams &p, const Texture *t)
{
    p.name = t->name;
    p.minFilter = t->minFilter; p.magFilter = t->magFilter;
    p.wrapS = t->wrapS; p.wrapT = t->wrapT; p.wrapR = t->wrapR;
    memcpy(p.borderColor, t->borderColor, sizeof(p.borderColor));
    p.priority = t->priority; p.minLod = t->minLod; p.maxLod = t->maxLod;
    p.lodBias = t->lodBias; p.maxAnisotropy = t->maxAnisotropy;
    p.baseLevel = t->baseLevel; p.maxLevel = t->maxLevel;
    p.generateMipmap = t->generateMipmap;
    p.compareMode = t->compareMode; p.compareFunc = t->compareFunc; p.depthMode = t->depthMode;
}

static void load_tex(Texture *t, const TexParams &p)
{
    t->minFilter = p.minFilter; t->magFilter = p.magFilter;
    t->wrapS = p.wrapS; t->wrapT = p.wrapT; t->wrapR = p.wrapR;
    memcpy(t->borderColor, p.borderColor, sizeof(p.borderColor));
    t->priority = p.priority; t->minLod = p.minLod; t->maxLod = p.maxLod;
    t->lodBias = p.lodBias; t->maxAnisotropy = p.maxAnisotropy;
    t->baseLevel = p.baseLevel; t->maxLevel = p.maxLevel;
    t->generateMipmap = p.generateMipmap;
    t->compareMode = p.compareMode; t->compareFunc = p.compareFunc; t->depthMode = p.depthMode;
}

// The draw and read buffers are per framebuffer (EXT_framebuffer_object):
// a value saved with another framebuffer bound that is not valid for the one
// bound now (GL_BACK with a framebuffer object, an attachment with the
// window) leaves the current buffer as it is.
static bool buffer_valid_here(const Context *c, GLenum b)
{
    if (b == GL_NONE)
        return true;
    bool attachment = b == GL_COLOR_ATTACHMENT0_EXT;
    return c->fbo ? attachment : !attachment;
}

#define R(f) (c->f = s.f)
#define RA(f) memcpy(&c->f, &s.f, sizeof(c->f))

static void restore(Context *c, const Context &s, GLbitfield m, const AttribFrame *frame)
{
    if (m & GL_CURRENT_BIT) {
        RA(color); RA(normal); RA(secondaryColor); R(fogCoord); R(edgeFlag); R(currentIndex);
        for (int u = 0; u < kMaxUnits; u++) RA(unit[u].current);
        R(rasterValid); RA(rasterPos); R(rasterDistance); RA(rasterColor); R(rasterIndex);
        RA(rasterTex);
        // ARB_vertex_program: the generic attributes; ARB_vertex_blend and
        // EXT_vertex_weighting: the current weights (current group).
        RA(vattrib); RA(weight);
        RA(matrixIndex);              // ARB_matrix_palette: CURRENT_MATRIX_INDEX_ARB (current group)
        if (c->colorMaterial)
            track_color_material(c->color);
    }
    if (m & GL_POINT_BIT) {
        R(pointSize); R(pointSmooth); R(pointSizeMin); R(pointSizeMax); R(pointFadeThreshold);
        RA(pointAttenuation); R(pointSprite); RA(coordReplace);
    }
    if (m & GL_LINE_BIT) {
        R(lineWidth); R(lineSmooth); R(lineStipple); R(lineStippleFactor); R(lineStipplePattern);
    }
    if (m & GL_POLYGON_BIT) {
        R(cullEnabled); R(cullMode); R(frontFace); R(polyModeFront); R(polyModeBack);
        R(polygonSmooth); R(polygonStipple); R(offsetFactor); R(offsetUnits);
        R(offsetFill); R(offsetLine); R(offsetPoint);
    }
    if (m & GL_POLYGON_STIPPLE_BIT)
        RA(polygonStippleMask);
    if (m & GL_PIXEL_MODE_BIT) {
        R(mapColor); R(mapStencil); R(indexShift); R(indexOffset);
        RA(transferScale); RA(transferBias); R(depthScale); R(depthBias); R(zoomX); R(zoomY);
        if (buffer_valid_here(c, s.readBuffer))
            R(readBuffer);
        // GL_ARB_imaging (the tables and filters themselves are not attributes)
        RA(img.tableOn); RA(img.convOn); R(img.histOn); R(img.minmaxOn);
        RA(img.postConvScale); RA(img.postConvBias); RA(img.postCMScale); RA(img.postCMBias);
        for (int t = 0; t < 3; t++) {
            RA(img.table[t].scale); RA(img.table[t].bias);
            R(img.conv[t].borderMode); RA(img.conv[t].borderColor);
            RA(img.conv[t].scale); RA(img.conv[t].bias);
        }
    }
    if (m & GL_LIGHTING_BIT) {
        R(colorMaterial); R(colorMaterialFace); R(colorMaterialMode); R(shadeModel);
        R(lighting); RA(lightEnabled); RA(lights); RA(material); RA(lightModelAmbient);
        R(localViewer); R(twoSide); R(colorControl); R(backColorNeeded);
    }
    if (m & GL_FOG_BIT) {
        R(fog); RA(fogColor); R(fogDensity); R(fogStart); R(fogEnd); R(fogMode); R(fogCoordSource);
        R(fogDistanceMode);           // NV_fog_distance
        R(colorSum);                  // EXT_secondary_color: fog/enable
    }
    if (m & GL_DEPTH_BUFFER_BIT) {
        R(depthTest); R(depthFunc); R(clearDepth); R(depthWrite);
    }
    if (m & GL_ACCUM_BUFFER_BIT)
        RA(clearAccum);
    if (m & GL_STENCIL_BUFFER_BIT) {
        R(stencilTest); R(stencilFunc); R(stencilRef); R(stencilValueMask);
        R(stencilFail); R(stencilZFail); R(stencilZPass); R(clearStencil); R(stencilWriteMask);
        R(stencilBack); R(stencilBackExt); R(stencilTwoSide); R(activeStencilFace);
    }
    if (m & GL_VIEWPORT_BIT) {
        RA(viewport); R(depthNear); R(depthFar);
    }
    if (m & GL_TRANSFORM_BIT) {
        R(matrixMode); R(normalize); R(rescaleNormal); RA(clipPlane); RA(clipEq);
        R(depthClamp);                // NV_depth_clamp: transform/enable
        // ARB_vertex_blend, EXT_vertex_weighting, ARB_matrix_palette: their
        // enables and ACTIVE_VERTEX_UNITS_ARB, CURRENT_PALETTE_MATRIX_ARB
        // are transform state.
        R(vertexBlend); R(weightSumUnity); R(activeUnits); R(vertexWeighting); R(matrixPalette);
        R(currentPalette);
    }
    if (m & GL_ENABLE_BIT) {
        R(alphaTest); R(autoNormal); R(blend); R(sharedPaletteEnabled); RA(clipPlane); R(colorMaterial); R(cullEnabled);
        R(depthTest); R(dither); R(fog); RA(lightEnabled); R(lighting); R(lineSmooth);
        R(lineStipple); R(logicOpEnabled); R(normalize); R(rescaleNormal); R(pointSmooth);
        R(offsetFill); R(offsetLine); R(offsetPoint); R(polygonSmooth); R(polygonStipple);
        R(scissorTest); R(stencilTest); R(stencilTwoSide); R(depthClamp); R(multisample); R(sampleAlphaToCoverage);
        R(sampleAlphaToOne); R(sampleCoverage); R(colorSum); R(pointSprite);
        R(regCombiners); R(perStageConstants); R(textureShader);
        R(vertexProgram); R(vpPointSize); R(vpTwoSide); R(vertexBlend); R(weightSumUnity); R(vertexWeighting); R(matrixPalette);
        for (int u = 0; u < kMaxUnits; u++) {
            RA(unit[u].enabled);
            RA(unit[u].genEnabled);
        }
    }
    if (m & GL_COLOR_BUFFER_BIT) {
        R(alphaTest); R(alphaFunc); R(alphaRef); R(blend); R(blendSrc); R(blendDst);
        R(blendSrcAlpha); R(blendDstAlpha); R(blendEquation); R(blendEquationAlpha); RA(blendColor);
        R(dither); R(logicOpEnabled); R(logicOp); RA(clearColor); R(clearIndex);
        if (buffer_valid_here(c, s.drawBuffer))
            R(drawBuffer);
        RA(colorMask); R(indexMask);
    }
    if (m & GL_HINT_BIT) {
        R(hintPerspective); R(hintPointSmooth); R(hintLineSmooth); R(hintPolygonSmooth); R(hintFog);
        R(hintGenerateMipmap); R(hintTextureCompression); R(hintMultisampleFilter);
    }
    if (m & GL_SCISSOR_BIT) {
        R(scissorTest); RA(scissor);
    }
    if (m & GL_MULTISAMPLE_BIT) {
        R(multisample); R(sampleAlphaToCoverage); R(sampleAlphaToOne); R(sampleCoverage);
        R(sampleCoverageValue); R(sampleCoverageInvert);
    }
    if (m & GL_TEXTURE_BIT) {
        R(activeUnit);
        // texture/enable: EXT_shared_texture_palette, NV_texture_shader,
        // NV_register_combiners (whose whole state is in the texture group)
        R(sharedPaletteEnabled); R(textureShader); R(regCombiners); R(perStageConstants); R(rc);
        for (int u = 0; u < kMaxUnits; u++) {
            TexUnit &d = c->unit[u];
            const TexUnit &o = s.unit[u];
            memcpy(d.enabled, o.enabled, sizeof(d.enabled));
            d.lodBias = o.lodBias;
            d.envMode = o.envMode;
            memcpy(d.envColor, o.envColor, sizeof(d.envColor));
            d.combineRGB = o.combineRGB; d.combineAlpha = o.combineAlpha;
            memcpy(d.combineSrcRGB, o.combineSrcRGB, sizeof(d.combineSrcRGB));
            memcpy(d.combineSrcAlpha, o.combineSrcAlpha, sizeof(d.combineSrcAlpha));
            memcpy(d.combineOpRGB, o.combineOpRGB, sizeof(d.combineOpRGB));
            memcpy(d.combineOpAlpha, o.combineOpAlpha, sizeof(d.combineOpAlpha));
            d.rgbScale = o.rgbScale; d.alphaScale = o.alphaScale;
            memcpy(d.genEnabled, o.genEnabled, sizeof(d.genEnabled));
            memcpy(d.genMode, o.genMode, sizeof(d.genMode));
            memcpy(d.objectPlane, o.objectPlane, sizeof(d.objectPlane));
            memcpy(d.eyePlane, o.eyePlane, sizeof(d.eyePlane));
            d.shaderOp = o.shaderOp; d.prevInput = o.prevInput; d.dotMapping = o.dotMapping;
            memcpy(d.cullModes, o.cullModes, sizeof(d.cullModes));
            memcpy(d.offsetMatrix, o.offsetMatrix, sizeof(d.offsetMatrix));
            d.offsetScale = o.offsetScale; d.offsetBias = o.offsetBias;
            memcpy(d.constEye, o.constEye, sizeof(d.constEye));
            // Bindings come back if the objects still exist; their
            // parameters are restored into them.
            for (int ti = 0; ti < TEX_TARGETS; ti++) {
                const TexParams &p = frame->tex[u][ti];
                Texture *t = p.name ? lookup_texture(p.name) : &c->defaultTex[ti];
                if (!t)
                    t = &c->defaultTex[ti];
                d.bound[ti] = t;
                if (t->name == p.name)
                    load_tex(t, p);
            }
        }
    }
    if (m & GL_EVAL_BIT) {
        R(autoNormal);
        eval_restore_attrib(frame->eval);
    } else if (m & GL_ENABLE_BIT) {
        // The evaluator map enables are in the enable group too.
        EvalAttrib now;
        eval_save_attrib(now);
        memcpy(now.enabled1, frame->eval.enabled1, sizeof(now.enabled1));
        memcpy(now.enabled2, frame->eval.enabled2, sizeof(now.enabled2));
        eval_restore_attrib(now);
    }
}

static void restore_client(Context *c, const Context &s, GLbitfield m)
{
    if (m & GL_CLIENT_PIXEL_STORE_BIT) {
        R(unpackAlignment); R(unpackRowLength); R(unpackSkipRows); R(unpackSkipPixels);
        R(packAlignment); R(packRowLength); R(packSkipRows); R(packSkipPixels);
        R(unpackSwapBytes); R(packSwapBytes); R(unpackLsbFirst); R(packLsbFirst);
        R(unpackImageHeight); R(unpackSkipImages); R(packImageHeight); R(packSkipImages);
    }
    if (m & GL_CLIENT_VERTEX_ARRAY_BIT) {
        R(vertexArray); R(normalArray); R(colorArray); RA(texArray);
        R(secondaryColorArray); R(fogCoordArray); R(indexArray); R(edgeFlagArray);
        R(clientActiveUnit); R(arrayBuffer); R(elementBuffer);
        RA(vattribArray); RA(vattribNormalized); R(weightArray); R(vtxWeightArray); R(matrixIndexArray);
    }
}

#undef R
#undef RA

void attrib_each_client_saved(void (*fn)(Context &, void *), void *arg)
{
    Context *c = g_ctx;
    for (int i = 0; i < c->clientAttribDepth; i++)
        fn(c->clientAttribStack[i]->saved, arg);
}

void attrib_shutdown()
{
    Context *c = g_ctx;
    for (int i = 0; i < c->attribDepth; i++)
        free(c->attribStack[i]);
    for (int i = 0; i < c->clientAttribDepth; i++)
        free(c->clientAttribStack[i]);
    c->attribDepth = c->clientAttribDepth = 0;
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glPushAttrib(GLbitfield mask)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->attribDepth >= kAttribDepth)
        GL_ERROR_RETURN(GL_STACK_OVERFLOW);
    AttribFrame *f = (AttribFrame *)malloc(sizeof(AttribFrame));
    if (!f)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    f->mask = mask;
    memcpy(&f->saved, c, sizeof(Context));
    for (int u = 0; u < kMaxUnits; u++)
        for (int ti = 0; ti < TEX_TARGETS; ti++)
            save_tex(f->tex[u][ti], c->unit[u].bound[ti]);
    eval_save_attrib(f->eval);
    c->attribStack[c->attribDepth++] = f;
}

void APIENTRY glPopAttrib(void)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->attribDepth == 0)
        GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
    AttribFrame *f = c->attribStack[--c->attribDepth];
    restore(c, f->saved, f->mask, f);
    free(f);
    // Re-send everything: cheaper to reason about than tracking each group.
    apply_draw_buffer();
    apply_all_state();
    c->dirty = DIRTY_ALL;
    send_current_attributes();
    vp_send_attributes();             // the generic attributes (CURRENT_BIT)
}

void APIENTRY glPushClientAttrib(GLbitfield mask)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->clientAttribDepth >= kAttribDepth)
        GL_ERROR_RETURN(GL_STACK_OVERFLOW);
    ClientAttribFrame *f = (ClientAttribFrame *)malloc(sizeof(ClientAttribFrame));
    if (!f)
        GL_ERROR_RETURN(GL_OUT_OF_MEMORY);
    f->mask = mask;
    memcpy(&f->saved, c, sizeof(Context));
    c->clientAttribStack[c->clientAttribDepth++] = f;
}

void APIENTRY glPopClientAttrib(void)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    if (c->clientAttribDepth == 0)
        GL_ERROR_RETURN(GL_STACK_UNDERFLOW);
    ClientAttribFrame *f = c->clientAttribStack[--c->clientAttribDepth];
    restore_client(c, f->saved, f->mask);
    free(f);
}

} // extern "C"
