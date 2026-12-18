#version 450
layout(row_major, binding = 16) uniform VertexUniforms {
    mat4 transform;
};
layout(location = 0) in vec4 coord;

void main() {
    if (coord.x < coord.z) {
        gl_Position = transform * coord;
    } else {
        gl_Position = coord;
    }
}
