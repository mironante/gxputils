#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D surface;
layout(binding = 17) uniform FragmentUniforms { vec4 tint[21]; };
layout(location = 0) out vec4 color;
void main() {
    // The backdrop, floor and light footprints share an unlit path.
    if (tint[0].w < 0.0) {
        if (tint[0].w < -1.5) {
            color = tint[1];
        } else {
            color = texture(surface, uv) * tint[1];
        }
    } else {
        vec4 bump = texture(surface, uv);
        vec4 paint = texture(surface, uv + vec2(0.0,0.25));
        vec4 flatN = texture(surface, uv + vec2(0.0,0.5));
        vec3 enc = flatN.rgb + (bump.rgb-flatN.rgb)*tint[5].x;
        vec3 n = enc*2.0-1.0;
        n *= 1.5-0.5*(n.x*n.x+n.y*n.y+n.z*n.z);
        float rough = paint.w+(1.0-paint.w)*tint[5].y;
        vec3 base = tint[0].rgb*paint.rgb;
        vec3 f0 = vec3(0.045)*(1.0-bump.w)+base*bump.w;
        float nv = n.x*tint[3].x+n.y*tint[3].y+n.z*tint[3].z;
        if (nv < 0.0) nv = 0.0;
        vec3 radiance = tint[6].rgb;
        {
            // GGX distribution, Smith masking and Schlick Fresnel.
            float nl = n.x*tint[1].x+n.y*tint[1].y+n.z*tint[1].z;
            float nh = n.x*tint[2].x+n.y*tint[2].y+n.z*tint[2].z;
            if (nl < 0.0) nl = 0.0;
            if (nh < 0.0) nh = 0.0;
            float a2 = rough*rough*rough*rough;
            float d = nh*nh*(a2-1.0)+1.0;
            float k = (rough+1.0)*(rough+1.0)*0.125;
            float g = (nl*(1.0-k)+k)*(nv*(1.0-k)+k);
            float spec = a2*0.07957747/(d*d*g+0.0000001);
            vec3 f = f0+(1.0-f0)*tint[2].w;
            radiance += f*spec*nl*tint[7].rgb;
            vec3 diffuse = tint[7].rgb*nl + vec3(0.46);
            {
                float v = n.x*tint[9].x+n.y*tint[9].y+n.z*tint[9].z;
                if (v < 0.0) v = 0.0;
                diffuse += tint[10].rgb*v;
            }
            {
                float v = n.x*tint[11].x+n.y*tint[11].y+n.z*tint[11].z;
                if (v < 0.0) v = 0.0;
                diffuse += tint[12].rgb*v;
                float h = n.x*tint[19].x+n.y*tint[19].y+n.z*tint[19].z;
                if (h < 0.0) h = 0.0;
                float q = h*h*(a2-1.0)+1.0;
                float mask = (v*(1.0-k)+k)*(nv*(1.0-k)+k);
                float gloss = a2*0.07957747/(q*q*mask+0.0000001);
                radiance += f0*tint[12].rgb*(v*gloss);
            }
            {
                float v = n.x*tint[13].x+n.y*tint[13].y+n.z*tint[13].z;
                if (v < 0.0) v = 0.0;
                diffuse += tint[14].rgb*v;
                float h = n.x*tint[20].x+n.y*tint[20].y+n.z*tint[20].z;
                if (h < 0.0) h = 0.0;
                float q = h*h*(a2-1.0)+1.0;
                float mask = (v*(1.0-k)+k)*(nv*(1.0-k)+k);
                float gloss = a2*0.07957747/(q*q*mask+0.0000001);
                radiance += f0*tint[14].rgb*(v*gloss);
            }
            {
                float v = n.x*tint[15].x+n.y*tint[15].y+n.z*tint[15].z;
                if (v < 0.0) v = 0.0;
                diffuse += tint[16].rgb*v;
            }
            {
                float v = n.x*tint[17].x+n.y*tint[17].y+n.z*tint[17].z;
                if (v < 0.0) v = 0.0;
                diffuse += tint[18].rgb*v;
            }
            radiance += diffuse*base*(1.0-bump.w)*0.31831;
        }
        {
            float sx = n.x*tint[4].x+n.y*tint[4].y+n.z*tint[4].z;
            float sy = n.x*tint[8].x+n.y*tint[8].y+n.z*tint[8].z;
            vec2 st = vec2(sx,sy)*0.124+vec2(0.125,0.875);
            vec3 sharp = texture(surface, st).rgb;
            vec3 soft = texture(surface, st+vec2(0.25,0.0)).rgb;
            vec3 env = sharp+(soft-sharp)*rough;
            float x = 1.0-nv;
            vec3 fresnel = f0+(1.0-f0)*(x*x*x*x*x);
            radiance += env*env*fresnel*6.0;
        }
        vec3 rgb = radiance/(radiance+0.39);
        if (tint[5].z > 0.5) rgb = vec3(flatN.w);
        if (tint[5].z > 1.5) rgb = enc;
        if (tint[5].z > 2.5) rgb = vec3(bump.w);
        if (tint[5].z > 3.5) rgb = vec3(rough);
        if (tint[5].z > 4.5) rgb = f0;
        color = vec4(rgb,tint[0].w);
    }
}
