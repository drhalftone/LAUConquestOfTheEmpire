#version 330 core
in vec2 vUv;
out vec4 fragColor;

void main() {
    float d = length(vUv);
    float a = 0.38 * (1.0 - smoothstep(0.35, 1.0, d));
    fragColor = vec4(0.0, 0.0, 0.0, a);
}
