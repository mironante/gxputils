# Vita triangle test

These are paired inputs for the planned GXM example. The renderer and shader compiler are still on the [roadmap](../../../ROADMAP.md).

| Stage | GLSL | Cg |
| --- | --- | --- |
| Vertex | [triangle.vert](triangle.vert) | [triangle_v.cg](triangle_v.cg) |
| Fragment | [triangle.frag](triangle.frag) | [triangle_f.cg](triangle_f.cg) |

Both vertex shaders expand the same two floats into a clip-space position. Both fragment shaders return a constant cyan-blue color.

## Planned device check

1. Compile each pair to GXP on the desktop. Bundle both pairs with a VitaSDK application.
2. Load the binaries into aligned buffers. Inspect them with libgxp, call `sceGxmProgramCheck` and register each program with the shader patcher. Keep the buffers alive until unregistration.
3. Bind the position attribute using the reflected resource index. Draw a triangle with vertices (-0.75, -0.75), (0.75, -0.75) and (0, 0.75) against black with culling disabled.
4. Toggle GLSL and Cg with Cross. Display the active path and any GXM error. The triangle should stay centered with identical coverage and color. Compare the center and corner pixels before drawing the label.
5. Repeat using on-device compilation when each frontend is available. Report compilation time and cache hits separately from rendering.
