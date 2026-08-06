/*
 * vkcube.frag -- flat per-face colour with one fixed directional light.
 *
 * The lighting term exists so that adjacent faces of the same hue are still
 * distinguishable when the cube rotates; it is not physically meaningful.
 *
 * Regenerate with:
 *   glslangValidator -V --vn vkcube_frag_spv -o vkcube_frag.h vkcube.frag
 */
#version 450

layout(location = 0) in vec3 vColor;
layout(location = 1) in vec3 vNormal;

layout(location = 0) out vec4 outColor;

void main()
{
    const vec3 L = normalize(vec3(0.4, 0.7, 0.6));
    float diff = max(dot(normalize(vNormal), L), 0.0);
    outColor = vec4(vColor * (0.35 + 0.65 * diff), 1.0);
}
