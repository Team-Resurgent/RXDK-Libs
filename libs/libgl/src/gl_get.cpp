/*
 * libgl: glGet{Boolean,Integer,Float,Double}v and glGetPointerv.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#include "gl_internal.h"

namespace xgl {

enum ValueKind { V_INT, V_FLOAT, V_BOOL, V_ENUM, V_COLOR, V_MATRIX };

struct Value {
    ValueKind kind;
    int n;
    double v[16];
};

static void put_bool(Value &r, bool b) { r.kind = V_BOOL; r.n = 1; r.v[0] = b ? 1 : 0; }
static void put_int(Value &r, double i) { r.kind = V_INT; r.n = 1; r.v[0] = i; }
static void put_enum(Value &r, GLenum e) { r.kind = V_ENUM; r.n = 1; r.v[0] = e; }
static void put_float(Value &r, double f) { r.kind = V_FLOAT; r.n = 1; r.v[0] = f; }
static void put_floats(Value &r, const GLfloat *f, int n, ValueKind k)
{
    r.kind = k; r.n = n;
    for (int i = 0; i < n; i++)
        r.v[i] = f[i];
}
static void put_ints(Value &r, const GLint *p, int n)
{
    r.kind = V_INT; r.n = n;
    for (int i = 0; i < n; i++)
        r.v[i] = p[i];
}

static GLuint array_binding(const ClientArray &a) { return buffer_name(a.buffer); }

// The rest of GL 1.1's state and GL 1.2-1.5's.
static bool query_more(GLenum pname, Value &r)
{
    Context *c = g_ctx;
    const TexUnit &tu = c->unit[c->activeUnit];
    switch (pname) {
    // Enables
    case GL_TEXTURE_1D: put_bool(r, tu.enabled[TEX_1D]); return true;
    case GL_TEXTURE_3D: put_bool(r, tu.enabled[TEX_3D]); return true;
    case GL_TEXTURE_CUBE_MAP: put_bool(r, tu.enabled[TEX_CUBE]); return true;
    case GL_SHARED_TEXTURE_PALETTE_EXT: put_bool(r, c->sharedPaletteEnabled); return true;
    case GL_TEXTURE_RECTANGLE_ARB: put_bool(r, tu.enabled[TEX_RECT]); return true;
    case GL_LINE_SMOOTH: put_bool(r, c->lineSmooth); return true;
    case GL_POINT_SMOOTH: put_bool(r, c->pointSmooth); return true;
    case GL_POLYGON_SMOOTH: put_bool(r, c->polygonSmooth); return true;
    case GL_LINE_STIPPLE: put_bool(r, c->lineStipple); return true;
    case GL_POLYGON_STIPPLE: put_bool(r, c->polygonStipple); return true;
    case GL_AUTO_NORMAL: put_bool(r, c->autoNormal); return true;
    case GL_MULTISAMPLE: put_bool(r, c->multisample); return true;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: put_bool(r, c->sampleAlphaToCoverage); return true;
    case GL_SAMPLE_ALPHA_TO_ONE: put_bool(r, c->sampleAlphaToOne); return true;
    case GL_SAMPLE_COVERAGE: put_bool(r, c->sampleCoverage); return true;
    case GL_COLOR_SUM: put_bool(r, c->colorSum); return true;
    case GL_REGISTER_COMBINERS_NV: put_bool(r, c->regCombiners); return true;
    case GL_TEXTURE_SHADER_NV: put_bool(r, c->textureShader); return true;
    case GL_VERTEX_BLEND_ARB: put_bool(r, c->vertexBlend); return true;
    case GL_WEIGHT_SUM_UNITY_ARB: put_bool(r, c->weightSumUnity); return true;
    case GL_MAX_VERTEX_UNITS_ARB: put_int(r, 4); return true;
    case GL_ACTIVE_VERTEX_UNITS_ARB: put_int(r, c->activeUnits ? c->activeUnits : 1); return true;
    case GL_CURRENT_WEIGHT_ARB: put_floats(r, c->weight, 4, V_FLOAT); return true;
    case GL_WEIGHT_ARRAY_ARB: put_bool(r, c->weightArray.enabled); return true;
    case GL_VERTEX_WEIGHTING_EXT: put_bool(r, c->vertexWeighting); return true;
    case GL_MATRIX_PALETTE_ARB: put_bool(r, c->matrixPalette); return true;
    case GL_MAX_MATRIX_PALETTE_STACK_DEPTH_ARB: put_int(r, 1); return true;
    case GL_MAX_PALETTE_MATRICES_ARB: put_int(r, kPaletteMatrices); return true;
    case GL_CURRENT_PALETTE_MATRIX_ARB: put_int(r, c->currentPalette); return true;
    case GL_CURRENT_MATRIX_INDEX_ARB: {
        GLint m[4];
        for (int i = 0; i < 4; i++) m[i] = (GLint)c->matrixIndex[i];
        put_ints(r, m, c->activeUnits ? c->activeUnits : 1);
        return true;
    }
    case GL_MATRIX_INDEX_ARRAY_ARB: put_bool(r, c->matrixIndexArray.enabled); return true;
    case GL_MATRIX_INDEX_ARRAY_SIZE_ARB: put_int(r, c->matrixIndexArray.size ? c->matrixIndexArray.size : 0); return true;
    case GL_MATRIX_INDEX_ARRAY_TYPE_ARB:
        put_enum(r, c->matrixIndexArray.type ? c->matrixIndexArray.type : GL_UNSIGNED_BYTE); return true;
    case GL_MATRIX_INDEX_ARRAY_STRIDE_ARB: put_int(r, c->matrixIndexArray.stride); return true;
    case GL_CURRENT_VERTEX_WEIGHT_EXT: put_floats(r, c->weight, 1, V_FLOAT); return true;
    case GL_VERTEX_WEIGHT_ARRAY_EXT: put_bool(r, c->vtxWeightArray.enabled); return true;
    case GL_VERTEX_WEIGHT_ARRAY_SIZE_EXT: put_int(r, 1); return true;
    case GL_VERTEX_WEIGHT_ARRAY_TYPE_EXT: put_enum(r, GL_FLOAT); return true;
    case GL_VERTEX_WEIGHT_ARRAY_STRIDE_EXT: put_int(r, c->vtxWeightArray.stride); return true;
    case GL_MODELVIEW1_MATRIX_EXT: put_floats(r, c->mvBlend[0][c->mvBlendDepth[0]].m, 16, V_MATRIX); return true;
    case GL_MODELVIEW1_STACK_DEPTH_EXT: put_int(r, c->mvBlendDepth[0] + 1); return true;
    case GL_WEIGHT_ARRAY_SIZE_ARB: put_int(r, c->weightArray.size ? c->weightArray.size : 1); return true;
    case GL_WEIGHT_ARRAY_TYPE_ARB: put_enum(r, c->weightArray.type ? c->weightArray.type : GL_FLOAT); return true;
    case GL_WEIGHT_ARRAY_STRIDE_ARB: put_int(r, c->weightArray.stride); return true;
    case GL_MODELVIEW1_ARB: put_floats(r, c->mvBlend[0][c->mvBlendDepth[0]].m, 16, V_MATRIX); return true;
    case GL_MODELVIEW2_ARB: put_floats(r, c->mvBlend[1][c->mvBlendDepth[1]].m, 16, V_MATRIX); return true;
    case GL_MODELVIEW3_ARB: put_floats(r, c->mvBlend[2][c->mvBlendDepth[2]].m, 16, V_MATRIX); return true;
    case GL_HI_SCALE_NV: case GL_LO_SCALE_NV: case GL_DS_SCALE_NV: case GL_DT_SCALE_NV:
    case GL_MAGNITUDE_SCALE_NV: case GL_VIBRANCE_SCALE_NV:
        put_float(r, c->nvTransferScale[pname - GL_HI_SCALE_NV]); return true;
    case GL_HI_BIAS_NV: case GL_LO_BIAS_NV: case GL_DS_BIAS_NV: case GL_DT_BIAS_NV:
    case GL_MAGNITUDE_BIAS_NV: case GL_VIBRANCE_BIAS_NV:
        put_float(r, c->nvTransferBias[pname - GL_HI_BIAS_NV]); return true;
    case GL_PER_STAGE_CONSTANTS_NV: put_bool(r, c->perStageConstants); return true;
    case GL_MAX_GENERAL_COMBINERS_NV: put_int(r, 8); return true;
    case GL_NUM_GENERAL_COMBINERS_NV: put_int(r, c->rc.numGeneral); return true;
    case GL_COLOR_SUM_CLAMP_NV: put_bool(r, c->rc.colorSumClamp); return true;
    case GL_CONSTANT_COLOR0_NV: put_floats(r, c->rc.constColor[0], 4, V_COLOR); return true;
    case GL_CONSTANT_COLOR1_NV: put_floats(r, c->rc.constColor[1], 4, V_COLOR); return true;
    case GL_POINT_SPRITE: put_bool(r, c->pointSprite); return true;
    case GL_INDEX_LOGIC_OP: put_bool(r, false); return true;
    case GL_SECONDARY_COLOR_ARRAY: put_bool(r, c->secondaryColorArray.enabled); return true;
    case GL_FOG_COORDINATE_ARRAY: put_bool(r, c->fogCoordArray.enabled); return true;
    case GL_INDEX_ARRAY: put_bool(r, c->indexArray.enabled); return true;
    case GL_EDGE_FLAG_ARRAY: put_bool(r, c->edgeFlagArray.enabled); return true;
    case GL_CLIP_PLANE0: case GL_CLIP_PLANE1: case GL_CLIP_PLANE2:
    case GL_CLIP_PLANE3: case GL_CLIP_PLANE4: case GL_CLIP_PLANE5:
        put_bool(r, c->clipPlane[pname - GL_CLIP_PLANE0]); return true;

    // Current values and the raster position
    case GL_CURRENT_INDEX: put_float(r, c->currentIndex); return true;
    case GL_CURRENT_SECONDARY_COLOR: put_floats(r, c->secondaryColor, 4, V_COLOR); return true;
    case GL_CURRENT_FOG_COORDINATE: put_float(r, c->fogCoord); return true;
    case GL_EDGE_FLAG: put_bool(r, c->edgeFlag); return true;
    case GL_CURRENT_RASTER_POSITION: put_floats(r, c->rasterPos, 4, V_FLOAT); return true;
    case GL_CURRENT_RASTER_POSITION_VALID: put_bool(r, c->rasterValid); return true;
    case GL_CURRENT_RASTER_DISTANCE: put_float(r, c->rasterDistance); return true;
    case GL_CURRENT_RASTER_COLOR: put_floats(r, c->rasterColor, 4, V_COLOR); return true;
    case GL_CURRENT_RASTER_INDEX: put_float(r, c->rasterIndex); return true;
    case GL_CURRENT_RASTER_TEXTURE_COORDS: put_floats(r, c->rasterTex[c->activeUnit], 4, V_FLOAT); return true;

    // Transpose matrices (GL 1.3)
    case GL_TRANSPOSE_MODELVIEW_MATRIX: case GL_TRANSPOSE_PROJECTION_MATRIX: case GL_TRANSPOSE_TEXTURE_MATRIX: {
        const Mat4 &m = pname == GL_TRANSPOSE_MODELVIEW_MATRIX ? c->modelview[c->modelviewDepth]
                      : pname == GL_TRANSPOSE_PROJECTION_MATRIX ? c->projection[c->projectionDepth]
                      : tu.stack[tu.depth];
        GLfloat t[16];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                t[i * 4 + j] = m.m[j * 4 + i];
        put_floats(r, t, 16, V_MATRIX);
        return true;
    }

    // Lines and points
    case GL_LINE_STIPPLE_PATTERN: put_int(r, c->lineStipplePattern); return true;
    case GL_LINE_STIPPLE_REPEAT: put_int(r, c->lineStippleFactor); return true;
    case GL_POINT_SIZE_MIN: put_float(r, c->pointSizeMin); return true;
    case GL_POINT_SIZE_MAX: put_float(r, c->pointSizeMax); return true;
    case GL_POINT_FADE_THRESHOLD_SIZE: put_float(r, c->pointFadeThreshold); return true;
    case GL_POINT_DISTANCE_ATTENUATION: put_floats(r, c->pointAttenuation, 3, V_FLOAT); return true;
    case GL_SMOOTH_POINT_SIZE_RANGE: {
        GLfloat d[2] = { 1.0f, kSmoothPointMax }; put_floats(r, d, 2, V_FLOAT); return true;
    }
    case GL_SMOOTH_LINE_WIDTH_RANGE: {
        GLfloat d[2] = { 1.0f, 64.0f }; put_floats(r, d, 2, V_FLOAT); return true;
    }

    // Blending, masks, clear values, multisample
    case GL_BLEND_EQUATION: put_enum(r, c->blendEquation); return true;   // also _RGB
    case GL_BLEND_EQUATION_ALPHA_EXT: put_enum(r, c->blendEquationAlpha); return true;
    case GL_BLEND_COLOR: put_floats(r, c->blendColor, 4, V_COLOR); return true;
    case GL_BLEND_SRC_RGB: put_enum(r, c->blendSrc); return true;
    case GL_BLEND_DST_RGB: put_enum(r, c->blendDst); return true;
    case GL_BLEND_SRC_ALPHA: put_enum(r, c->blendSrcAlpha); return true;
    case GL_BLEND_DST_ALPHA: put_enum(r, c->blendDstAlpha); return true;
    case GL_INDEX_WRITEMASK: put_int(r, (double)c->indexMask); return true;
    case GL_INDEX_CLEAR_VALUE: put_float(r, c->clearIndex); return true;
    case GL_ACCUM_CLEAR_VALUE: put_floats(r, c->clearAccum, 4, V_COLOR); return true;
    case GL_SAMPLE_COVERAGE_VALUE: put_float(r, c->sampleCoverageValue); return true;
    case GL_SAMPLE_COVERAGE_INVERT: put_bool(r, c->sampleCoverageInvert); return true;
    case GL_SAMPLE_BUFFERS: put_int(r, c->samples > 0 && !c->fbo ? 1 : 0); return true;
    case GL_SAMPLES: put_int(r, c->fbo ? 0 : c->samples); return true;
    case GL_ACCUM_RED_BITS: case GL_ACCUM_GREEN_BITS: case GL_ACCUM_BLUE_BITS: case GL_ACCUM_ALPHA_BITS:
        // kept in main memory (gl_raster.cpp); framebuffer objects have none
        put_int(r, c->fbo ? 0 : 16); return true;

    // Fog
    case GL_FOG_INDEX: put_float(r, 0); return true;
    case GL_FOG_COORDINATE_SOURCE: put_enum(r, c->fogCoordSource); return true;
    case GL_FOG_DISTANCE_MODE_NV:
        put_enum(r, c->fogDistanceMode ? c->fogDistanceMode : GL_EYE_PLANE_ABSOLUTE_NV); return true;
    case GL_CURRENT_OCCLUSION_QUERY_ID_NV: {
        GLint v = 0;
        glGetQueryiv(GL_SAMPLES_PASSED, GL_CURRENT_QUERY, &v);
        put_int(r, v); return true;
    }
    case GL_PIXEL_COUNTER_BITS_NV: {
        GLint v = 0;
        glGetQueryiv(GL_SAMPLES_PASSED, GL_QUERY_COUNTER_BITS, &v);
        put_int(r, v); return true;
    }

    // Pixel transfer and store
    case GL_MAP_COLOR: put_bool(r, c->mapColor); return true;
    case GL_MAP_STENCIL: put_bool(r, c->mapStencil); return true;
    case GL_INDEX_SHIFT: put_int(r, c->indexShift); return true;
    case GL_INDEX_OFFSET: put_int(r, c->indexOffset); return true;
    case GL_RED_SCALE: put_float(r, c->transferScale[0]); return true;
    case GL_GREEN_SCALE: put_float(r, c->transferScale[1]); return true;
    case GL_BLUE_SCALE: put_float(r, c->transferScale[2]); return true;
    case GL_ALPHA_SCALE: put_float(r, c->transferScale[3]); return true;
    case GL_RED_BIAS: put_float(r, c->transferBias[0]); return true;
    case GL_GREEN_BIAS: put_float(r, c->transferBias[1]); return true;
    case GL_BLUE_BIAS: put_float(r, c->transferBias[2]); return true;
    case GL_ALPHA_BIAS: put_float(r, c->transferBias[3]); return true;
    case GL_DEPTH_SCALE: put_float(r, c->depthScale); return true;
    case GL_DEPTH_BIAS: put_float(r, c->depthBias); return true;
    case GL_ZOOM_X: put_float(r, c->zoomX); return true;
    case GL_ZOOM_Y: put_float(r, c->zoomY); return true;
    case GL_UNPACK_IMAGE_HEIGHT: put_int(r, c->unpackImageHeight); return true;
    case GL_UNPACK_SKIP_IMAGES: put_int(r, c->unpackSkipImages); return true;
    case GL_PACK_IMAGE_HEIGHT: put_int(r, c->packImageHeight); return true;
    case GL_PACK_SKIP_IMAGES: put_int(r, c->packSkipImages); return true;

    // Arrays and buffer objects
    case GL_SECONDARY_COLOR_ARRAY_SIZE: put_int(r, c->secondaryColorArray.size); return true;
    case GL_SECONDARY_COLOR_ARRAY_TYPE: put_enum(r, c->secondaryColorArray.type); return true;
    case GL_SECONDARY_COLOR_ARRAY_STRIDE: put_int(r, c->secondaryColorArray.stride); return true;
    case GL_FOG_COORDINATE_ARRAY_TYPE: put_enum(r, c->fogCoordArray.type); return true;
    case GL_FOG_COORDINATE_ARRAY_STRIDE: put_int(r, c->fogCoordArray.stride); return true;
    case GL_INDEX_ARRAY_TYPE: put_enum(r, c->indexArray.type); return true;
    case GL_INDEX_ARRAY_STRIDE: put_int(r, c->indexArray.stride); return true;
    case GL_EDGE_FLAG_ARRAY_STRIDE: put_int(r, c->edgeFlagArray.stride); return true;
    case GL_ARRAY_BUFFER_BINDING: put_int(r, buffer_name(c->arrayBuffer)); return true;
    case GL_ELEMENT_ARRAY_BUFFER_BINDING: put_int(r, buffer_name(c->elementBuffer)); return true;
    case GL_VERTEX_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->vertexArray)); return true;
    case GL_NORMAL_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->normalArray)); return true;
    case GL_COLOR_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->colorArray)); return true;
    case GL_INDEX_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->indexArray)); return true;
    case GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->texArray[c->clientActiveUnit])); return true;
    case GL_EDGE_FLAG_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->edgeFlagArray)); return true;
    case GL_SECONDARY_COLOR_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->secondaryColorArray)); return true;
    case GL_FOG_COORDINATE_ARRAY_BUFFER_BINDING: put_int(r, array_binding(c->fogCoordArray)); return true;
    case GL_WEIGHT_ARRAY_BUFFER_BINDING_ARB: put_int(r, array_binding(c->weightArray)); return true;

    // Textures
    case GL_TEXTURE_BINDING_1D: put_int(r, tu.bound[TEX_1D]->name); return true;
    case GL_TEXTURE_BINDING_3D: put_int(r, tu.bound[TEX_3D]->name); return true;
    case GL_TEXTURE_BINDING_CUBE_MAP: put_int(r, tu.bound[TEX_CUBE]->name); return true;
    case GL_TEXTURE_BINDING_RECTANGLE_ARB: put_int(r, tu.bound[TEX_RECT]->name); return true;
    case GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB: put_int(r, kMaxTextureSize); return true;
    case GL_FRAMEBUFFER_BINDING_EXT: put_int(r, fbo_binding()); return true;
    case GL_RENDERBUFFER_BINDING_EXT: put_int(r, renderbuffer_binding()); return true;
    case GL_MAX_COLOR_ATTACHMENTS_EXT: put_int(r, 1); return true;
    case GL_MAX_RENDERBUFFER_SIZE_EXT: put_int(r, kMaxTextureSize); return true;
    case GL_MAX_3D_TEXTURE_SIZE: put_int(r, 512); return true;
    case GL_MAX_CUBE_MAP_TEXTURE_SIZE: put_int(r, kMaxTextureSize); return true;
    case GL_MAX_TEXTURE_LOD_BIAS: put_float(r, 15.0); return true;
    case GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT: put_float(r, 4.0); return true;
    case GL_NUM_COMPRESSED_TEXTURE_FORMATS: put_int(r, 4); return true;
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint f[4] = { GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,
                       GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT };
        put_ints(r, f, 4);
        r.kind = V_ENUM;
        return true;
    }
    case GL_TEXTURE_COMPRESSION_HINT: put_enum(r, c->hintTextureCompression); return true;
    case GL_GENERATE_MIPMAP_HINT: put_enum(r, c->hintGenerateMipmap); return true;

    // Render modes, lists, attribute stacks
    case GL_NAME_STACK_DEPTH: put_int(r, c->nameDepth); return true;
    case GL_SELECTION_BUFFER_SIZE: put_int(r, c->selectSize); return true;
    case GL_FEEDBACK_BUFFER_SIZE: put_int(r, c->feedbackSize); return true;
    case GL_FEEDBACK_BUFFER_TYPE: put_enum(r, c->feedbackType ? c->feedbackType : GL_2D); return true;
    case GL_LIST_BASE: put_int(r, c->listBase); return true;
    case GL_LIST_INDEX: put_int(r, list_current_index()); return true;
    case GL_LIST_MODE: put_enum(r, list_current_mode()); return true;
    case GL_ATTRIB_STACK_DEPTH: put_int(r, c->attribDepth); return true;
    case GL_CLIENT_ATTRIB_STACK_DEPTH: put_int(r, c->clientAttribDepth); return true;
    case GL_PIXEL_MAP_I_TO_I_SIZE: case GL_PIXEL_MAP_S_TO_S_SIZE: case GL_PIXEL_MAP_I_TO_R_SIZE:
    case GL_PIXEL_MAP_I_TO_G_SIZE: case GL_PIXEL_MAP_I_TO_B_SIZE: case GL_PIXEL_MAP_I_TO_A_SIZE:
    case GL_PIXEL_MAP_R_TO_R_SIZE: case GL_PIXEL_MAP_G_TO_G_SIZE: case GL_PIXEL_MAP_B_TO_B_SIZE:
    case GL_PIXEL_MAP_A_TO_A_SIZE:
        put_int(r, c->pixelMapSize[pname - GL_PIXEL_MAP_I_TO_I_SIZE]); return true;
    }
    // Evaluator state (map enables, grids)
    GLfloat ev[4];
    int n = 0;
    if (eval_get(pname, ev, &n)) {
        put_floats(r, ev, n, V_FLOAT);
        if (pname >= GL_MAP1_COLOR_4 && pname <= GL_MAP2_VERTEX_4)
            r.kind = V_BOOL;
        if (pname == GL_MAP1_GRID_SEGMENTS || pname == GL_MAP2_GRID_SEGMENTS || pname == GL_MAX_EVAL_ORDER)
            r.kind = V_INT;
        return true;
    }
    return false;
}

static bool query(GLenum pname, Value &r)
{
    {
        GLfloat v[16];
        int n = 0;
        if (vp_get(pname, v, &n)) {
            if (pname == GL_VERTEX_PROGRAM_ARB || pname == GL_VERTEX_PROGRAM_POINT_SIZE_ARB ||
                pname == GL_VERTEX_PROGRAM_TWO_SIDE_ARB)
                put_bool(r, v[0] != 0.0f);
            else if (n == 16)
                put_floats(r, v, 16, V_MATRIX);
            else
                put_int(r, v[0]);
            return true;
        }
    }
    Context *c = g_ctx;
    const TexUnit &tu = c->unit[c->activeUnit];
    switch (pname) {
    // Enables
    case GL_ALPHA_TEST: put_bool(r, c->alphaTest); return true;
    case GL_BLEND: put_bool(r, c->blend); return true;
    case GL_COLOR_LOGIC_OP: put_bool(r, c->logicOpEnabled); return true;
    case GL_CULL_FACE: put_bool(r, c->cullEnabled); return true;
    case GL_DEPTH_TEST: put_bool(r, c->depthTest); return true;
    case GL_DITHER: put_bool(r, c->dither); return true;
    case GL_FOG: put_bool(r, c->fog); return true;
    case GL_LIGHTING: put_bool(r, c->lighting); return true;
    case GL_NORMALIZE: put_bool(r, c->normalize); return true;
    case GL_SCISSOR_TEST: put_bool(r, c->scissorTest); return true;
    case GL_STENCIL_TEST: put_bool(r, c->stencilTest); return true;
    case GL_TEXTURE_2D: put_bool(r, tu.enabled[TEX_2D]); return true;
    case GL_POLYGON_OFFSET_FILL: put_bool(r, c->offsetFill); return true;
    case GL_POLYGON_OFFSET_LINE: put_bool(r, c->offsetLine); return true;
    case GL_POLYGON_OFFSET_POINT: put_bool(r, c->offsetPoint); return true;
    case GL_VERTEX_ARRAY: put_bool(r, c->vertexArray.enabled); return true;
    case GL_NORMAL_ARRAY: put_bool(r, c->normalArray.enabled); return true;
    case GL_COLOR_ARRAY: put_bool(r, c->colorArray.enabled); return true;
    case GL_TEXTURE_COORD_ARRAY: put_bool(r, c->texArray[c->clientActiveUnit].enabled); return true;

    case GL_RESCALE_NORMAL: put_bool(r, c->rescaleNormal); return true;
    case GL_TEXTURE_GEN_S: case GL_TEXTURE_GEN_T: case GL_TEXTURE_GEN_R: case GL_TEXTURE_GEN_Q:
        put_bool(r, tu.genEnabled[pname - GL_TEXTURE_GEN_S]); return true;
    case GL_COLOR_MATERIAL: put_bool(r, c->colorMaterial); return true;
    case GL_LIGHT0: case GL_LIGHT1: case GL_LIGHT2: case GL_LIGHT3:
    case GL_LIGHT4: case GL_LIGHT5: case GL_LIGHT6: case GL_LIGHT7:
        put_bool(r, c->lightEnabled[pname - GL_LIGHT0]); return true;

    // Lighting
    case GL_LIGHT_MODEL_AMBIENT: put_floats(r, c->lightModelAmbient, 4, V_COLOR); return true;
    case GL_LIGHT_MODEL_LOCAL_VIEWER: put_bool(r, c->localViewer); return true;
    case GL_LIGHT_MODEL_TWO_SIDE: put_bool(r, c->twoSide); return true;
    case GL_LIGHT_MODEL_COLOR_CONTROL: put_enum(r, c->colorControl); return true;
    case GL_COLOR_MATERIAL_FACE: put_enum(r, c->colorMaterialFace); return true;
    case GL_COLOR_MATERIAL_PARAMETER: put_enum(r, c->colorMaterialMode); return true;

    // Current values
    case GL_CURRENT_COLOR: put_floats(r, c->color, 4, V_COLOR); return true;
    case GL_CURRENT_NORMAL: put_floats(r, c->normal, 3, V_FLOAT); return true;
    case GL_CURRENT_TEXTURE_COORDS: put_floats(r, tu.current, 4, V_FLOAT); return true;

    // Transform
    case GL_MATRIX_MODE: put_enum(r, c->matrixMode); return true;
    case GL_MODELVIEW_MATRIX: put_floats(r, c->modelview[c->modelviewDepth].m, 16, V_MATRIX); return true;
    case GL_PROJECTION_MATRIX: put_floats(r, c->projection[c->projectionDepth].m, 16, V_MATRIX); return true;
    case GL_TEXTURE_MATRIX: put_floats(r, tu.stack[tu.depth].m, 16, V_MATRIX); return true;
    case GL_MODELVIEW_STACK_DEPTH: put_int(r, c->modelviewDepth + 1); return true;
    case GL_PROJECTION_STACK_DEPTH: put_int(r, c->projectionDepth + 1); return true;
    case GL_TEXTURE_STACK_DEPTH: put_int(r, tu.depth + 1); return true;
    case GL_VIEWPORT: put_ints(r, c->viewport, 4); return true;
    case GL_DEPTH_RANGE: {
        GLfloat d[2] = { c->depthNear, c->depthFar };
        put_floats(r, d, 2, V_COLOR);
        return true;
    }

    // Rasterisation
    case GL_POINT_SIZE: put_float(r, c->pointSize); return true;
    case GL_LINE_WIDTH: put_float(r, c->lineWidth); return true;
    case GL_CULL_FACE_MODE: put_enum(r, c->cullMode); return true;
    case GL_FRONT_FACE: put_enum(r, c->frontFace); return true;
    case GL_POLYGON_MODE: r.kind = V_ENUM; r.n = 2; r.v[0] = c->polyModeFront; r.v[1] = c->polyModeBack; return true;
    case GL_POLYGON_OFFSET_FACTOR: put_float(r, c->offsetFactor); return true;
    case GL_POLYGON_OFFSET_UNITS: put_float(r, c->offsetUnits); return true;
    case GL_POLYGON_OFFSET_BIAS_EXT: {   // EXT_polygon_offset: units back to a depth-range fraction
        int bits = c->depthBits > 0 ? c->depthBits : 24;
        put_float(r, c->offsetUnits / ((GLfloat)((1u << bits) - 1u) * 0.5f));
        return true;
    }
    case GL_SHADE_MODEL: put_enum(r, c->shadeModel); return true;

    // Fragment
    case GL_SCISSOR_BOX: put_ints(r, c->scissor, 4); return true;
    case GL_ALPHA_TEST_FUNC: put_enum(r, c->alphaFunc); return true;
    case GL_ALPHA_TEST_REF: put_float(r, c->alphaRef); r.kind = V_COLOR; return true;
    // EXT_stencil_two_side: the active face's state.
    case GL_STENCIL_FUNC:
        put_enum(r, c->activeStencilFace == GL_BACK ? c->stencilBackExt.func : c->stencilFunc); return true;
    case GL_STENCIL_REF:
        put_int(r, c->activeStencilFace == GL_BACK ? c->stencilBackExt.ref : c->stencilRef); return true;
    case GL_STENCIL_VALUE_MASK:
        put_int(r, (c->activeStencilFace == GL_BACK ? c->stencilBackExt.valueMask : c->stencilValueMask) & 0xFF);
        return true;
    case GL_STENCIL_WRITEMASK:
        put_int(r, (c->activeStencilFace == GL_BACK ? c->stencilBackExt.writeMask : c->stencilWriteMask) & 0xFF);
        return true;
    case GL_STENCIL_FAIL:
        put_enum(r, c->activeStencilFace == GL_BACK ? c->stencilBackExt.fail : c->stencilFail); return true;
    case GL_STENCIL_PASS_DEPTH_FAIL:
        put_enum(r, c->activeStencilFace == GL_BACK ? c->stencilBackExt.zfail : c->stencilZFail); return true;
    case GL_STENCIL_PASS_DEPTH_PASS:
        put_enum(r, c->activeStencilFace == GL_BACK ? c->stencilBackExt.zpass : c->stencilZPass); return true;
    // ATI_separate_stencil: the back state.
    case GL_STENCIL_BACK_FUNC_ATI: put_enum(r, c->stencilBack.func); return true;
    case GL_STENCIL_BACK_FAIL_ATI: put_enum(r, c->stencilBack.fail); return true;
    case GL_STENCIL_BACK_PASS_DEPTH_FAIL_ATI: put_enum(r, c->stencilBack.zfail); return true;
    case GL_STENCIL_BACK_PASS_DEPTH_PASS_ATI: put_enum(r, c->stencilBack.zpass); return true;
    // GL 2.0's names for the rest of it (glStencilFuncSeparate)
    case GL_STENCIL_BACK_REF: put_int(r, c->stencilBack.ref); return true;
    case GL_STENCIL_BACK_VALUE_MASK: put_int(r, c->stencilBack.valueMask & 0xFF); return true;
    case GL_STENCIL_BACK_WRITEMASK: put_int(r, c->stencilBack.writeMask & 0xFF); return true;
    case GL_STENCIL_TEST_TWO_SIDE_EXT: put_bool(r, c->stencilTwoSide); return true;
    case GL_DEPTH_CLAMP_NV: put_bool(r, c->depthClamp); return true;
    // GL_ARB_imaging
    case GL_COLOR_TABLE: put_bool(r, c->img.tableOn[0]); return true;
    case GL_POST_CONVOLUTION_COLOR_TABLE: put_bool(r, c->img.tableOn[1]); return true;
    case GL_POST_COLOR_MATRIX_COLOR_TABLE: put_bool(r, c->img.tableOn[2]); return true;
    case GL_CONVOLUTION_1D: put_bool(r, c->img.convOn[0]); return true;
    case GL_CONVOLUTION_2D: put_bool(r, c->img.convOn[1]); return true;
    case GL_SEPARABLE_2D: put_bool(r, c->img.convOn[2]); return true;
    case GL_HISTOGRAM: put_bool(r, c->img.histOn); return true;
    case GL_MINMAX: put_bool(r, c->img.minmaxOn); return true;
    case GL_POST_CONVOLUTION_RED_SCALE: case GL_POST_CONVOLUTION_GREEN_SCALE:
    case GL_POST_CONVOLUTION_BLUE_SCALE: case GL_POST_CONVOLUTION_ALPHA_SCALE:
        put_float(r, c->img.postConvScale[pname - GL_POST_CONVOLUTION_RED_SCALE]); return true;
    case GL_POST_CONVOLUTION_RED_BIAS: case GL_POST_CONVOLUTION_GREEN_BIAS:
    case GL_POST_CONVOLUTION_BLUE_BIAS: case GL_POST_CONVOLUTION_ALPHA_BIAS:
        put_float(r, c->img.postConvBias[pname - GL_POST_CONVOLUTION_RED_BIAS]); return true;
    case GL_POST_COLOR_MATRIX_RED_SCALE: case GL_POST_COLOR_MATRIX_GREEN_SCALE:
    case GL_POST_COLOR_MATRIX_BLUE_SCALE: case GL_POST_COLOR_MATRIX_ALPHA_SCALE:
        put_float(r, c->img.postCMScale[pname - GL_POST_COLOR_MATRIX_RED_SCALE]); return true;
    case GL_POST_COLOR_MATRIX_RED_BIAS: case GL_POST_COLOR_MATRIX_GREEN_BIAS:
    case GL_POST_COLOR_MATRIX_BLUE_BIAS: case GL_POST_COLOR_MATRIX_ALPHA_BIAS:
        put_float(r, c->img.postCMBias[pname - GL_POST_COLOR_MATRIX_RED_BIAS]); return true;
    case GL_COLOR_MATRIX:
        put_floats(r, c->img.colorMatrix[c->img.colorMatrixDepth].m, 16, V_MATRIX); return true;
    case GL_COLOR_MATRIX_STACK_DEPTH: put_int(r, c->img.colorMatrixDepth + 1); return true;
    case GL_MAX_COLOR_MATRIX_STACK_DEPTH: put_int(r, kColorMatrixDepth); return true;
    case GL_ACTIVE_STENCIL_FACE_EXT: put_enum(r, c->activeStencilFace); return true;
    case GL_DEPTH_FUNC: put_enum(r, c->depthFunc); return true;
    case GL_DEPTH_WRITEMASK: put_bool(r, c->depthWrite); return true;
    case GL_BLEND_SRC: put_enum(r, c->blendSrc); return true;
    case GL_BLEND_DST: put_enum(r, c->blendDst); return true;
    case GL_LOGIC_OP_MODE: put_enum(r, c->logicOp); return true;
    case GL_COLOR_WRITEMASK:
        r.kind = V_BOOL; r.n = 4;
        for (int i = 0; i < 4; i++) r.v[i] = c->colorMask[i];
        return true;
    case GL_FOG_MODE: put_enum(r, c->fogMode); return true;
    case GL_FOG_DENSITY: put_float(r, c->fogDensity); return true;
    case GL_FOG_START: put_float(r, c->fogStart); return true;
    case GL_FOG_END: put_float(r, c->fogEnd); return true;
    case GL_FOG_COLOR: put_floats(r, c->fogColor, 4, V_COLOR); return true;

    // Clear values
    case GL_COLOR_CLEAR_VALUE: put_floats(r, c->clearColor, 4, V_COLOR); return true;
    case GL_DEPTH_CLEAR_VALUE: put_float(r, c->clearDepth); r.kind = V_COLOR; return true;
    case GL_STENCIL_CLEAR_VALUE: put_int(r, c->clearStencil); return true;

    // Textures
    case GL_TEXTURE_BINDING_2D: put_int(r, tu.bound[TEX_2D]->name); return true;
    case GL_ACTIVE_TEXTURE: put_enum(r, GL_TEXTURE0 + c->activeUnit); return true;
    case GL_CLIENT_ACTIVE_TEXTURE: put_enum(r, GL_TEXTURE0 + c->clientActiveUnit); return true;

    // Hints
    case GL_PERSPECTIVE_CORRECTION_HINT: put_enum(r, c->hintPerspective); return true;
    case GL_POINT_SMOOTH_HINT: put_enum(r, c->hintPointSmooth); return true;
    case GL_LINE_SMOOTH_HINT: put_enum(r, c->hintLineSmooth); return true;
    case GL_POLYGON_SMOOTH_HINT: put_enum(r, c->hintPolygonSmooth); return true;
    case GL_FOG_HINT: put_enum(r, c->hintFog); return true;
    case GL_MULTISAMPLE_FILTER_HINT_NV: put_enum(r, c->hintMultisampleFilter); return true;

    // Pixel store
    case GL_UNPACK_ALIGNMENT: put_int(r, c->unpackAlignment); return true;
    case GL_UNPACK_ROW_LENGTH: put_int(r, c->unpackRowLength); return true;
    case GL_UNPACK_SKIP_ROWS: put_int(r, c->unpackSkipRows); return true;
    case GL_UNPACK_SKIP_PIXELS: put_int(r, c->unpackSkipPixels); return true;
    case GL_UNPACK_SWAP_BYTES: put_bool(r, c->unpackSwapBytes); return true;
    case GL_UNPACK_LSB_FIRST: put_bool(r, c->unpackLsbFirst); return true;
    case GL_PACK_ALIGNMENT: put_int(r, c->packAlignment); return true;
    case GL_PACK_ROW_LENGTH: put_int(r, c->packRowLength); return true;
    case GL_PACK_SKIP_ROWS: put_int(r, c->packSkipRows); return true;
    case GL_PACK_SKIP_PIXELS: put_int(r, c->packSkipPixels); return true;
    case GL_PACK_SWAP_BYTES: put_bool(r, c->packSwapBytes); return true;
    case GL_PACK_LSB_FIRST: put_bool(r, c->packLsbFirst); return true;

    // Vertex arrays
    case GL_VERTEX_ARRAY_SIZE: put_int(r, c->vertexArray.size); return true;
    case GL_ARRAY_ELEMENT_LOCK_FIRST_EXT: put_int(r, c->lockFirst); return true;
    case GL_ARRAY_ELEMENT_LOCK_COUNT_EXT: put_int(r, c->lockCount); return true;
    // EXT_vertex_array: the counts given with the pointers
    case GL_VERTEX_ARRAY_COUNT_EXT: put_int(r, c->vertexArray.count); return true;
    case GL_NORMAL_ARRAY_COUNT_EXT: put_int(r, c->normalArray.count); return true;
    case GL_COLOR_ARRAY_COUNT_EXT: put_int(r, c->colorArray.count); return true;
    case GL_INDEX_ARRAY_COUNT_EXT: put_int(r, c->indexArray.count); return true;
    case GL_TEXTURE_COORD_ARRAY_COUNT_EXT: put_int(r, c->texArray[c->clientActiveUnit].count); return true;
    case GL_EDGE_FLAG_ARRAY_COUNT_EXT: put_int(r, c->edgeFlagArray.count); return true;
    case GL_VERTEX_ARRAY_TYPE: put_enum(r, c->vertexArray.type); return true;
    case GL_VERTEX_ARRAY_STRIDE: put_int(r, c->vertexArray.stride); return true;
    case GL_NORMAL_ARRAY_TYPE: put_enum(r, c->normalArray.type); return true;
    case GL_NORMAL_ARRAY_STRIDE: put_int(r, c->normalArray.stride); return true;
    case GL_COLOR_ARRAY_SIZE: put_int(r, c->colorArray.size); return true;
    case GL_COLOR_ARRAY_TYPE: put_enum(r, c->colorArray.type); return true;
    case GL_COLOR_ARRAY_STRIDE: put_int(r, c->colorArray.stride); return true;
    case GL_TEXTURE_COORD_ARRAY_SIZE: put_int(r, c->texArray[c->clientActiveUnit].size); return true;
    case GL_TEXTURE_COORD_ARRAY_TYPE: put_enum(r, c->texArray[c->clientActiveUnit].type); return true;
    case GL_TEXTURE_COORD_ARRAY_STRIDE: put_int(r, c->texArray[c->clientActiveUnit].stride); return true;

    // Framebuffer and limits
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: {
        // The bound framebuffer object's colour image, else the window's.
        D3DFORMAT f = c->fbo ? fbo_color_format() : c->colorFormat;
        bool six = f == D3DFMT_R5G6B5 || f == D3DFMT_LIN_R5G6B5;
        bool five = f == D3DFMT_A1R5G5B5 || f == D3DFMT_LIN_A1R5G5B5;
        bool four = f == D3DFMT_A4R4G4B4 || f == D3DFMT_LIN_A4R4G4B4;
        put_int(r, f == D3DFMT_UNKNOWN ? 0 : six ? (pname == GL_GREEN_BITS ? 6 : 5) : five ? 5 : four ? 4 : 8);
        return true;
    }
    case GL_ALPHA_BITS:
    {
        D3DFORMAT f = c->fbo ? fbo_color_format() : c->colorFormat;
        put_int(r, (f == D3DFMT_A8R8G8B8 || f == D3DFMT_LIN_A8R8G8B8) ? 8
                   : (f == D3DFMT_A4R4G4B4 || f == D3DFMT_LIN_A4R4G4B4) ? 4
                   : (f == D3DFMT_A1R5G5B5 || f == D3DFMT_LIN_A1R5G5B5) ? 1 : 0);
    }
        return true;
    case GL_DEPTH_BITS: put_int(r, c->depthBits); return true;
    case GL_STENCIL_BITS: put_int(r, c->stencilBits); return true;
    case GL_INDEX_BITS: put_int(r, 0); return true;
    case GL_AUX_BUFFERS: put_int(r, c->fbo ? 0 : aux_buffer_count()); return true;   // per framebuffer
    case GL_SUBPIXEL_BITS: put_int(r, 4); return true;
    case GL_DOUBLEBUFFER: put_bool(r, true); return true;
    case GL_STEREO: put_bool(r, false); return true;
    case GL_RGBA_MODE: put_bool(r, true); return true;
    case GL_INDEX_MODE: put_bool(r, false); return true;
    case GL_RENDER_MODE: put_enum(r, c->renderMode); return true;
    case GL_DRAW_BUFFER: put_enum(r, c->drawBuffer); return true;
    case GL_READ_BUFFER: put_enum(r, c->readBuffer); return true;
    case GL_MAX_TEXTURE_SIZE: put_int(r, kMaxTextureSize); return true;
    case GL_MAX_TEXTURE_UNITS: put_int(r, kMaxUnits); return true;
    case GL_MAX_LIGHTS: put_int(r, 8); return true;
    case GL_MAX_CLIP_PLANES: put_int(r, 6); return true;
    case GL_MAX_TEXTURE_COORDS_ARB: case GL_MAX_TEXTURE_IMAGE_UNITS_ARB: put_int(r, kMaxUnits); return true;
    case GL_MAX_MODELVIEW_STACK_DEPTH: put_int(r, kModelviewDepth); return true;
    case GL_MAX_PROJECTION_STACK_DEPTH: put_int(r, kProjectionDepth); return true;
    case GL_MAX_TEXTURE_STACK_DEPTH: put_int(r, kTextureDepth); return true;
    case GL_MAX_ATTRIB_STACK_DEPTH: put_int(r, 16); return true;
    case GL_MAX_CLIENT_ATTRIB_STACK_DEPTH: put_int(r, 16); return true;
    case GL_MAX_LIST_NESTING: put_int(r, 64); return true;
    case GL_MAX_NAME_STACK_DEPTH: put_int(r, 64); return true;
    case GL_MAX_PIXEL_MAP_TABLE: put_int(r, 256); return true;
    case GL_MAX_VIEWPORT_DIMS: { GLint d[2] = { 4096, 4096 }; put_ints(r, d, 2); return true; }
    case GL_MAX_ELEMENTS_VERTICES: put_int(r, 65536); return true;
    case GL_MAX_ELEMENTS_INDICES: put_int(r, 65536); return true;
    case GL_ALIASED_POINT_SIZE_RANGE: {   // GL_POINT_SIZE_RANGE is the smooth range
        // POINT_SIZE_MAX starts at this maximum (ARB_point_parameters).
        GLfloat d[2] = { 1.0f, 63.875f }; put_floats(r, d, 2, V_FLOAT); return true;
    }
    case GL_LINE_WIDTH_RANGE: case GL_ALIASED_LINE_WIDTH_RANGE: {
        GLfloat d[2] = { 1.0f, 64.0f }; put_floats(r, d, 2, V_FLOAT); return true;
    }
    case GL_POINT_SIZE_GRANULARITY: case GL_LINE_WIDTH_GRANULARITY: put_float(r, 0.125); return true;
    }
    return query_more(pname, r);
}

static void get(GLenum pname, ValueKind want, void *out)
{
    if (g_ctx->inBegin)
        GL_ERROR_RETURN(GL_INVALID_OPERATION);
    Value r;
    if (!query(pname, r))
        GL_ERROR_RETURN(GL_INVALID_ENUM);
    for (int i = 0; i < r.n; i++) {
        double v = r.v[i];
        switch (want) {
        case V_BOOL:
            ((GLboolean *)out)[i] = v != 0.0 ? GL_TRUE : GL_FALSE;
            break;
        case V_INT:
            if (r.kind == V_COLOR)          // normalised values map to the int range
                ((GLint *)out)[i] = (GLint)(v * 2147483647.0);
            else if (r.kind == V_FLOAT || r.kind == V_MATRIX)
                ((GLint *)out)[i] = (GLint)(v >= 0 ? v + 0.5 : v - 0.5);
            else
                ((GLint *)out)[i] = (GLint)v;
            break;
        case V_FLOAT:
            ((GLfloat *)out)[i] = (GLfloat)v;
            break;
        default:
            ((GLdouble *)out)[i] = v;
            break;
        }
    }
}

} // namespace xgl

using namespace xgl;

extern "C" {

void APIENTRY glGetBooleanv(GLenum pname, GLboolean *params) { get(pname, V_BOOL, params); }
void APIENTRY glGetIntegerv(GLenum pname, GLint *params) { get(pname, V_INT, params); }
void APIENTRY glGetFloatv(GLenum pname, GLfloat *params) { get(pname, V_FLOAT, params); }
void APIENTRY glGetDoublev(GLenum pname, GLdouble *params) { get(pname, V_MATRIX, params); }

void APIENTRY glGetPointerv(GLenum pname, GLvoid **params)
{
    Context *c = g_ctx;
    CHECK_NOT_IN_BEGIN();
    switch (pname) {
    case GL_VERTEX_ARRAY_POINTER: *params = (GLvoid *)c->vertexArray.ptr; break;
    case GL_NORMAL_ARRAY_POINTER: *params = (GLvoid *)c->normalArray.ptr; break;
    case GL_COLOR_ARRAY_POINTER: *params = (GLvoid *)c->colorArray.ptr; break;
    case GL_TEXTURE_COORD_ARRAY_POINTER: *params = (GLvoid *)c->texArray[c->clientActiveUnit].ptr; break;
    case GL_SECONDARY_COLOR_ARRAY_POINTER: *params = (GLvoid *)c->secondaryColorArray.ptr; break;
    case GL_FOG_COORDINATE_ARRAY_POINTER: *params = (GLvoid *)c->fogCoordArray.ptr; break;
    case GL_INDEX_ARRAY_POINTER: *params = (GLvoid *)c->indexArray.ptr; break;
    case GL_EDGE_FLAG_ARRAY_POINTER: *params = (GLvoid *)c->edgeFlagArray.ptr; break;
    case GL_WEIGHT_ARRAY_POINTER_ARB: *params = (GLvoid *)c->weightArray.ptr; break;
    case GL_VERTEX_WEIGHT_ARRAY_POINTER_EXT: *params = (GLvoid *)c->vtxWeightArray.ptr; break;
    case GL_MATRIX_INDEX_ARRAY_POINTER_ARB: *params = (GLvoid *)c->matrixIndexArray.ptr; break;
    case GL_FEEDBACK_BUFFER_POINTER: *params = c->feedbackBuf; break;
    case GL_SELECTION_BUFFER_POINTER: *params = c->selectBuf; break;
    default: GL_ERROR_RETURN(GL_INVALID_ENUM);
    }
}

} // extern "C"
