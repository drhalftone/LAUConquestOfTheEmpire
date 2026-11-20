#version 330 core
// A soft elliptical shadow under a voxel piece.
layout(location = 0) in vec2 corner;   // -1..1

uniform mat4 mvp;
uniform vec2 center;    // map pixels
uniform vec2 radius;    // map pixels
uniform vec2 mapSize;

out vec2 vUv;

void main() {
    vUv = corner;
    vec2 m = center + corner * radius;
    vec2 ndc = vec2(m.x / mapSize.x * 2.0 - 1.0, 1.0 - m.y / mapSize.y * 2.0);
    gl_Position = mvp * vec4(ndc, 0.0, 1.0);
}
