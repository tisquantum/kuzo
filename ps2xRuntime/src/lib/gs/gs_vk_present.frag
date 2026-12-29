#version 450
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D gSrc;
layout(push_constant) uniform PC {
    ivec2 offset;
    ivec2 srcSize;
    float scale;
    int mergeOffsetY;
    float mergeAlpha;
    float scaleY; // display aspect: pixels are stretched, not square
} pc;
void main() {
    vec2 local = (gl_FragCoord.xy - vec2(pc.offset)) / vec2(max(pc.scale, 0.001), max(pc.scaleY, 0.001));
    if (local.x < 0.0 || local.y < 0.0 || local.x >= float(pc.srcSize.x) || local.y >= float(pc.srcSize.y)) {
        outColor = vec4(0.0);
        return;
    }
    // Filtered: the frame is scaled to the window by a non-integer factor.
    vec2 size = vec2(textureSize(gSrc, 0));
    vec3 c1 = textureLod(gSrc, local / size, 0.0).rgb;
    if (pc.mergeAlpha < 1.0) {
        // PMODE merge: circuit 2 reads the same buffer mergeOffsetY rows lower
        // (the PS2 anti-flicker blend) and sits under circuit 1.
        vec2 at = vec2(local.x, clamp(local.y + float(pc.mergeOffsetY), 0.0, float(pc.srcSize.y) - 0.5));
        c1 = c1 * pc.mergeAlpha + textureLod(gSrc, at / size, 0.0).rgb * (1.0 - pc.mergeAlpha);
    }
    outColor = vec4(c1, 1.0);
}
