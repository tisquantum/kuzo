#version 450
struct GsCb {
    vec4 pos0, pos1, pos2;
    vec4 col0, col1, col2;
    vec4 stq0, stq1, stq2;
    vec4 zf0, zf1, zf2;
    uvec4 box;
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
    uint tail[36];
};
layout(std430, set = 0, binding = 0) readonly buffer GsPrims { GsCb prims[]; };

layout(location = 0) noperspective out vec4 vColor;
layout(location = 1) noperspective out vec4 vStq;
layout(location = 2) noperspective out vec2 vZf;
layout(location = 3) flat out uint vPrim;

void main() {
    uint id = uint(gl_VertexIndex) / 3u;
    uint i = uint(gl_VertexIndex) - id * 3u;
    vPrim = id;
    vec4 pos = i == 0u ? prims[id].pos0 : (i == 1u ? prims[id].pos1 : prims[id].pos2);
    vColor = i == 0u ? prims[id].col0 : (i == 1u ? prims[id].col1 : prims[id].col2);
    vStq = i == 0u ? prims[id].stq0 : (i == 1u ? prims[id].stq1 : prims[id].stq2);
    vZf = (i == 0u ? prims[id].zf0 : (i == 1u ? prims[id].zf1 : prims[id].zf2)).xy;
    float w = max(float(prims[id].targetW), 1.0);
    float h = max(float(prims[id].targetH), 1.0);
    gl_Position = vec4(pos.x / w * 2.0 - 1.0, pos.y / h * 2.0 - 1.0, clamp(vZf.x / 16777215.0, 0.0, 1.0), 1.0);
}
