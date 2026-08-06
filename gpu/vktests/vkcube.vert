/*
 * vkcube.vert -- cube geometry, generated entirely from gl_VertexIndex.
 *
 * There is no vertex buffer and no vertex input state: the 8 corners and 36
 * indices live in the shader as constants. That removes buffer allocation,
 * binding descriptions and attribute descriptions from the graphics path, so a
 * failure in this program points at the pipeline/renderpass/WSI path rather
 * than at vertex plumbing.
 *
 * Winding: every face is listed counter-clockwise as seen from OUTSIDE the
 * cube, in a right-handed, Y-up model space. The projection matrix built by
 * the host negates Y (Vulkan's framebuffer Y points down), and the framebuffer
 * coordinate system itself is Y-down; the two flips cancel, so the correct
 * pipeline setting is frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE with
 * cullMode = VK_CULL_MODE_BACK_BIT. The cube is convex, so back-face culling
 * alone yields a correct image and NO DEPTH BUFFER IS NEEDED.
 *
 * Regenerate with:
 *   glslangValidator -V --vn vkcube_vert_spv -o vkcube_vert.h vkcube.vert
 */
#version 450

layout(push_constant) uniform PC { mat4 mvp; } pc;

layout(location = 0) out vec3 vColor;
layout(location = 1) out vec3 vNormal;

const vec3 CORNER[8] = vec3[8](
    vec3(-1.0, -1.0, -1.0),   /* 0 */
    vec3( 1.0, -1.0, -1.0),   /* 1 */
    vec3( 1.0,  1.0, -1.0),   /* 2 */
    vec3(-1.0,  1.0, -1.0),   /* 3 */
    vec3(-1.0, -1.0,  1.0),   /* 4 */
    vec3( 1.0, -1.0,  1.0),   /* 5 */
    vec3( 1.0,  1.0,  1.0),   /* 6 */
    vec3(-1.0,  1.0,  1.0)    /* 7 */
);

const int IDX[36] = int[36](
    4, 5, 6,  4, 6, 7,   /* +Z */
    0, 3, 2,  0, 2, 1,   /* -Z */
    1, 2, 6,  1, 6, 5,   /* +X */
    0, 4, 7,  0, 7, 3,   /* -X */
    3, 7, 6,  3, 6, 2,   /* +Y */
    0, 1, 5,  0, 5, 4    /* -Y */
);

const vec3 FACE_COLOR[6] = vec3[6](
    vec3(0.90, 0.20, 0.20),   /* +Z red     */
    vec3(0.20, 0.80, 0.30),   /* -Z green   */
    vec3(0.25, 0.45, 0.95),   /* +X blue    */
    vec3(0.95, 0.80, 0.15),   /* -X yellow  */
    vec3(0.85, 0.30, 0.85),   /* +Y magenta */
    vec3(0.20, 0.85, 0.90)    /* -Y cyan    */
);

const vec3 FACE_NORMAL[6] = vec3[6](
    vec3(0, 0, 1), vec3(0, 0, -1),
    vec3(1, 0, 0), vec3(-1, 0, 0),
    vec3(0, 1, 0), vec3(0, -1, 0)
);

void main()
{
    int vi   = gl_VertexIndex;
    int face = vi / 6;

    gl_Position = pc.mvp * vec4(CORNER[IDX[vi]], 1.0);
    vColor  = FACE_COLOR[face];
    vNormal = FACE_NORMAL[face];
}
