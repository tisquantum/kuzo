#version 450
// x, y and z in target pixels and GS units; see PrimVertex in gs_vk.cpp.
struct GsVertex {
    vec4 xyst;
    float q, z, fog;
    uint rgba;
};
layout(std430, set = 0, binding = 3) readonly buffer GsVertices { GsVertex verts[]; };
layout(std140, set = 0, binding = 0) uniform GsState {
    uint targetW, targetH, texW, texH;
    uint wrapU, wrapV, minU, maxU;
    uint minV, maxV, tfx, tcc;
    uint abe, pabe, fge, fba;
    uint asel, bsel, csel, dsel;
    uint fix, ztest, zwrite, ate;
    uint atst, aref, afail, date;
    uint datm, bilinear, fst, ct24;
    uint fbmsk, fogR, fogG, fogB;
    uint tme, sprite, iip, padMode;
    uint scale, bump;
} GS;

layout(location = 0) noperspective out vec4 vColor;
layout(location = 1) noperspective out vec4 vStq;
layout(location = 2) noperspective out vec2 vZf;

void main() {
    GsVertex v = verts[gl_VertexIndex];
    vColor = vec4(v.rgba & 255u, (v.rgba >> 8) & 255u, (v.rgba >> 16) & 255u, v.rgba >> 24);
    vStq = vec4(v.xyst.zw, v.q, 0.0);
    vZf = vec2(v.z, v.fog);
    float w = max(float(GS.targetW), 1.0);
    float h = max(float(GS.targetH), 1.0);
    // For the 16-bit depth buffer, which rounds to whole numbers like the GS.
    // Deeper values share its last step, and the shader compares those.
    gl_Position = vec4(v.xyst.x / w * 2.0 - 1.0, v.xyst.y / h * 2.0 - 1.0, clamp(v.z / 65535.0, 0.0, 1.0), 1.0);
}
