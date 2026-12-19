#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D surface;
layout(binding = 17) uniform FragmentUniforms { vec4 tint[8]; };
layout(location = 0) out vec4 color;
void main() {
    // tint[0] is base color and transmission. Negative selects a background tile.
    vec2 coords = tint[3].xy + uv * tint[3].zw;
    if (tint[0].w < 0.0) {
        color = texture(surface, coords) * tint[6];
    } else {
        // The normal maps contain signed screen-space XY and positive Z.
        // Material RGBA = metallic, perceptual roughness, specular, height.
        vec4 smoothN = texture(surface, tint[7].xy + uv * tint[7].zw);
        vec4 relief = texture(surface, coords);
        vec4 maps = texture(surface, tint[4].xy + uv * tint[4].zw);
        vec3 enc = smoothN.rgb + tint[5].x * (relief.rgb - smoothN.rgb);
        vec3 n = vec3(enc.xy * 2.0 - 1.0, enc.z);
        // One reciprocal square root refinement for nearly unit normals.
        n *= 1.5 - 0.5 * (n.x*n.x + n.y*n.y + n.z*n.z);
        float rough = maps.y + (1.0 - maps.y) * tint[5].y;
        vec3 f0 = vec3(0.08 * maps.z) * (1.0 - maps.x) + tint[0].rgb * maps.x;
        vec3 radiance = vec3(0.0);
        {
            // D_GGX, Smith-Schlick masking and Schlick Fresnel for the moving key.
            vec3 l = tint[1].xyz;
            vec3 h = tint[2].xyz;
            float nl = n.x*l.x + n.y*l.y + n.z*l.z;
            if (nl < 0.0) nl = 0.0;
            float nh = n.x*h.x + n.y*h.y + n.z*h.z;
            if (nh < 0.0) nh = 0.0;
            float a2 = rough*rough*rough*rough;
            float d = nh*nh * (a2 - 1.0) + 1.0;
            float k = (rough + 1.0) * (rough + 1.0) * 0.125;
            float g = (nl*(1.0-k)+k) * (n.z*(1.0-k)+k);
            float spec = a2 * 0.07957747 / (d*d*g + 0.0000001);
            vec3 f = f0 + (1.0-f0) * tint[2].w;
            vec3 diffuse = tint[0].rgb * (1.0-maps.x) * (1.0-tint[0].w) * 0.31831;
            radiance = (spec*f + diffuse*(1.0-f)) * nl * tint[1].w * tint[6].rgb;
        }
        {
            // Filter the studio reflection by roughness. For the glass path,
            // combine transmission through both interfaces with the front reflection.
            vec2 st = enc.xy * vec2(0.3740234375, 0.18701171875);
            vec3 sharp = texture(surface, st + vec2(0.00048828125,0.687744140625)).rgb;
            vec3 blurred = texture(surface, st + vec2(0.37548828125,0.687744140625)).rgb;
            vec3 env = sharp + (blurred-sharp) * rough;
            float x = 1.0 - n.z;
            vec3 fresnel = f0 + (1.0-f0) * (x*x*x*x*x);
            radiance += env*env * 5.0 * fresnel;
            vec3 through = texture(surface, st + vec2(0.37548828125,0.500244140625)).rgb;
            through *= 1.0-fresnel;
            radiance += through*through * 3.0 * tint[0].rgb * tint[0].w;
        }
        // Soft highlight rolloff followed by a display transfer approximation.
        vec3 rgb = radiance / (radiance + 0.35);
        if (tint[5].z > 0.5) rgb = vec3(maps.w);
        if (tint[5].z > 1.5) rgb = enc;
        if (tint[5].z > 2.5) rgb = vec3(maps.x);
        if (tint[5].z > 3.5) rgb = vec3(rough);
        if (tint[5].z > 4.5) rgb = vec3(maps.z);
        color = vec4(rgb, smoothN.a * tint[5].w);
    }
}
