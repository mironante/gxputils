#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D surface;
layout(binding = 17) uniform FragmentUniforms { vec4 tint[4]; };
layout(location = 0) out vec4 color;
void main() {
    if (tint[0].w < 0.0) {
        color = texture(surface, uv);
    } else {
        // Perspective-correct barycentrics reconstruct the incident ray.
        vec3 p = tint[0].xyz + tint[1].xyz*uv.x + tint[2].xyz*uv.y;
        vec3 n = tint[3].xyz;
        vec3 i = p*inversesqrt(p.x*p.x + p.y*p.y + p.z*p.z);
        float c = 0.0 - (n.x*i.x + n.y*i.y + n.z*i.z);
        float eta = tint[0].w;
        float k = 1.0 - eta*eta*(1.0-c*c);
        vec3 ray = i*eta + n*(eta*c-k*inversesqrt(k));
        // Project a fixed path through the glass onto the opaque image.
        vec3 hit = p + ray*tint[1].w;
        float x = 0.5 + 0.60761*hit.x/hit.z;
        float y = 0.5 - 1.0722535*hit.y/hit.z;
        if (x < 0.001) x = 0.001;
        if (x > 0.999) x = 0.999;
        if (y < 0.001) y = 0.001;
        if (y > 0.999) y = 0.999;
        vec4 scene = texture(surface, vec2(x*0.9375,y));
        vec4 original = texture(surface,vec2((0.5+0.60761*p.x/p.z)*0.9375,0.5-1.0722535*p.y/p.z));
        float f = 1.0-c;
        float fresnel = 0.04 + 0.96*f*f*f*f*f;
        float sky = 0.5 + 0.5*(i.y+2.0*c*n.y);
        vec3 reflection = vec3(0.18,0.22,0.28) + sky*sky*vec3(1.1,1.2,1.3);
        vec3 transmitted = scene.xyz*vec3(0.94,0.98,1.0);
        color = vec4(original.xyz+(transmitted+(reflection-transmitted)*fresnel-original.xyz)*(1.0-original.w),1.0);
    }
}
