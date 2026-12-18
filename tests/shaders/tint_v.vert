#version 450
layout(binding = 16) uniform VertexUniforms {
    vec4 dye;
};
layout(location = 0) in vec4 coord;
layout(location = 0) out vec4 paint;

void main() {
    gl_Position = coord;
    paint = dye;
}
