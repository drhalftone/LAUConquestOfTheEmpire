#version 330 core
// Voxel game pieces standing on the flat map (see VoxelPieceRenderer).
layout(location = 0) in vec3 position;   // voxel units, relative to the bone pivot
layout(location = 1) in vec3 normal;
layout(location = 2) in vec3 color;      // sRGB, or a lightness multiplier for team voxels
layout(location = 3) in float flags;     // bit 0: glow (unlit), bit 1: team color
layout(location = 4) in float bone;

uniform mat4 mvp;          // map zoom/pan: map NDC -> screen NDC
uniform mat4 bones[8];     // bone pose, voxel units
uniform mat4 orient;       // model axes -> map axes (x east, y south, z up), in map pixels
uniform vec2 basePos;      // where the piece stands, map pixels
uniform float lift;        // how far above the ground it stands (a galley's deck), map pixels
uniform vec2 mapSize;      // map pixels
uniform float cosElev;     // camera elevation above the ground
uniform float sinElev;
uniform vec3 teamColor;
uniform float brightness;
uniform vec3 keyDir;       // toward the key light, map axes
uniform vec3 rimDir;       // toward the rim light, map axes

out vec3 vColor;

void main() {
    int b = int(bone + 0.5);
    vec4 local = bones[b] * vec4(position, 1.0);
    vec3 w = (orient * vec4(local.xyz, 1.0)).xyz;
    w.z += lift;
    vec3 n = normalize(mat3(orient) * mat3(bones[b]) * normal);

    // Tilted orthographic view from the south: ground depth is foreshortened by
    // sin(elevation) and height rises up the screen by cos(elevation).
    float sx = basePos.x + w.x;
    float sy = basePos.y + w.y * sinElev - w.z * cosElev;
    float nearness = (basePos.y + w.y) * cosElev + w.z * sinElev;

    vec2 ndc = vec2(sx / mapSize.x * 2.0 - 1.0, 1.0 - sy / mapSize.y * 2.0);
    vec4 p = mvp * vec4(ndc, 0.0, 1.0);
    p.z = (1.0 - 2.0 * (nearness + 1000.0) / (mapSize.y + 2000.0)) * p.w;
    gl_Position = p;

    int f = int(flags + 0.5);
    vec3 base = (f & 2) != 0 ? teamColor * color : color;
    if ((f & 1) != 0) {
        vColor = base * mix(1.0, brightness, 0.5);   // glow dims only a little
    } else {
        float key = max(dot(n, keyDir), 0.0);
        float rim = max(dot(n, rimDir), 0.0);
        vColor = base * (0.42 + 0.72 * key + 0.22 * rim) * brightness;
    }
}
