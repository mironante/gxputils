#version 450
layout(row_major, binding = 16) uniform VertexUniforms {
    mat4 projection;
};
layout(location = 0) in vec4 coord;

void main() {
    gl_Position = projection * coord;
}
