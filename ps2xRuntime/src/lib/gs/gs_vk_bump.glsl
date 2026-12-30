// Bump shading (GS.tail[1], in percent; 0 leaves the game's own picture as it
// is). The textures are paintings with light and dark in them, so what is
// bright counts as raised. Slopes that face a soft light from the upper left
// get a little lighter and the others a little darker, in two sizes: brush
// strokes and larger forms. Only ever a gentle change of the painter's own
// colour, never a highlight.
float bumpHeight(vec2 uv, float centre) {
    vec2 at = uv - 0.5;
    ivec2 i = ivec2(floor(at));
    vec2 f = at - vec2(i);
    vec4 h;
    for (int k = 0; k < 4; ++k) {
        uvec4 t = loadTexel(i.x + (k & 1), i.y + (k >> 1));
        // Cut-out texels have no height of their own.
        h[k] = tcc == 1u && t.w < 64u ? centre : dot(vec3(t.xyz), vec3(0.299, 0.587, 0.114));
    }
    return mix(mix(h.x, h.y, f.x), mix(h.z, h.w, f.x), f.y);
}

// What to multiply the texture's colour with. dx and dy: texels per pixel.
float bumpShade(vec2 uv, vec2 dx, vec2 dy, uvec4 texel) {
    const vec2 light = vec2(-0.45, -0.89); // on the screen, y down
    float perPixel = max(length(dx), length(dy)) * float(gsScale);
    // Far away several texels share a pixel, and slopes would only flicker.
    float near = 1.0 - smoothstep(1.0, 3.0, perPixel);
    vec2 along = dx * light.x + dy * light.y;
    float size = length(along);
    if (near <= 0.0 || size < 1.0e-6)
        return 1.0;
    along /= size;
    float centre = dot(vec3(texel.xyz), vec3(0.299, 0.587, 0.114));
    float fine = bumpHeight(uv - along, centre) - bumpHeight(uv + along, centre);
    float broad = bumpHeight(uv - along * 3.0, centre) - bumpHeight(uv + along * 3.0, centre);
    // By contrast, not brightness: dark paintings have relief too.
    float slope = (fine * 0.6 + broad * 0.5) / (centre + 24.0);
    slope *= float(GS.tail[1]) * 0.01;
    slope /= 1.0 + abs(slope) * 3.0; // at most a third, without hard edges
    return 1.0 + slope * near;
}
