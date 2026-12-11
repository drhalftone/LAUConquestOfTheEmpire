#version 330 core
// Loose voxel cubes from a destroyed piece (see VoxelDebris / VoxelPieceRenderer).
// One instanced unit cube per debris voxel, projected exactly like voxel.vert so the
// debris shares the pieces' tilted view and depth.
layout(location = 0) in vec3 corner;       // unit cube corner, -0.5..0.5
layout(location = 1) in vec3 normal;
layout(location = 2) in vec3 center;       // map pixels: x east, y south, z up
layout(location = 3) in vec4 rotation;     // quaternion (x, y, z, w)
layout(location = 4) in float size;        // cube edge, map pixels
layout(location = 5) in vec3 color;        // sRGB, already team-tinted
layout(location = 6) in vec2 glowBright;   // x: 1 = unlit (glow), y: brightness
layout(location = 7) in vec3 stretch;      // per-axis scale before rotation (paving slabs)

uniform mat4 mvp;          // map zoom/pan: map NDC -> screen NDC
uniform vec2 mapSize;      // map pixels
uniform float cosElev;
uniform float sinElev;
uniform vec3 keyDir;
uniform vec3 rimDir;

out vec3 vColor;

vec3 rotate(vec4 q, vec3 v) {
    return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);
}

void main() {
    vec3 w = center + rotate(rotation, corner * size * stretch);
    vec3 n = normalize(rotate(rotation, normal));   // stretch is axis-aligned: box normals are unchanged

    float sx = w.x;
    // Ground positions are map pixels and land where the flat map shows them (only
    // height is tilted onto the screen); voxel.vert foreshortens only within a piece,
    // relative to the spot it stands on.
    float sy = w.y - w.z * cosElev;
    float nearness = w.y * cosElev + w.z * sinElev;

    vec2 ndc = vec2(sx / mapSize.x * 2.0 - 1.0, 1.0 - sy / mapSize.y * 2.0);
    vec4 p = mvp * vec4(ndc, 0.0, 1.0);
    p.z = (1.0 - 2.0 * (nearness + 1000.0) / (mapSize.y + 2000.0)) * p.w;
    gl_Position = p;

    float brightness = glowBright.y;
    if (glowBright.x > 0.5) {
        vColor = color * mix(1.0, brightness, 0.5);
    } else {
        float key = max(dot(n, keyDir), 0.0);
        float rim = max(dot(n, rimDir), 0.0);
        vColor = color * (0.42 + 0.72 * key + 0.22 * rim) * brightness;
    }
}
