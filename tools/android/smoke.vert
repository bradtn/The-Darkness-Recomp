#version 450
// Full-size triangle covering the centre; corners stay on the clear colour.
void main() {
    const vec2 p[3] = vec2[3](vec2(-0.6, -0.6), vec2(0.6, -0.6), vec2(0.0, 0.7));
    gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0);
}
