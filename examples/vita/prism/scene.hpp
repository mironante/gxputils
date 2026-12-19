#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

// Orthographic studio. X points right, Y down, Z toward the viewer.
// Bake the static optical paths once. GXM evaluates the moving GGX key
// light and filters the reflected and transmitted probes per fragment.
namespace prism {
using Pixel = std::uint32_t;
constexpr unsigned width=960, height=544, pitch=1024, atlasHeight=2048;
constexpr float radius=174, centerY=216, slope=.28f, floorY=180.7f;
constexpr unsigned uniformWords=32;
struct Vertex { float position[4], uv[2]; };
struct Mesh { Vertex vertices[4]; std::uint16_t indices[6]; };

inline void buildMesh(Mesh& m) {
    m={{{{0,0,0,1},{0,0}},{{1,0,0,1},{1,0}},{{1,1,0,1},{1,1}},{{0,1,0,1},{0,1}}},
       {0,1,2,0,2,3}};
}

struct V {
    float x,y,z;
    V operator+(V b) const {return {x+b.x,y+b.y,z+b.z};}
    V operator-(V b) const {return {x-b.x,y-b.y,z-b.z};}
    V operator*(float s) const {return {x*s,y*s,z*s};}
};
inline float dot(V a,V b) {return a.x*b.x+a.y*b.y+a.z*b.z;}
inline V unit(V a) {return a*(1/std::sqrt(std::max(1e-12f,dot(a,a))));}
inline float sq(float x) {return x*x;}
inline float sat(float x) {return std::clamp(x,0.f,1.f);}
inline float frac(float x) {return x-std::floor(x);}
inline float bell(float x) {return 1/(1+x*x);}
inline Pixel rgba(V c,float a=1) {
    auto byte=[](float v){return unsigned(255*sat(v)+.5f);};
    return byte(c.x)|(byte(c.y)<<8)|(byte(c.z)<<16)|(byte(a)<<24);
}
inline V displayColor(V c) {return {c.x/(c.x+.35f),c.y/(c.y+.35f),c.z/(c.z+.35f)};}
inline Pixel encode(V c,float scale) {
    return rgba({std::sqrt(c.x/scale),std::sqrt(c.y/scale),std::sqrt(c.z/scale)});
}

constexpr V cool{.24f,.72f,1}, warm{1,.46f,.18f}, white{1,1,1};
inline V panels(float x,float y) {
    float v=bell((y+60)/185);
    V light=cool*(v*bell((x+344)/98)*.31f)+warm*(v*bell((x-353)/127)*.285f);
    light=light+V{.054f,.076f,.1f}*(.26f+v*bell(x/255));
    float ribs=frac((x+14)/30);
    if (ribs<.11f) light=light*.56f;
    if (ribs>.965f) light=light*1.19f;
    for (float strip : {-404.f,-363.f,301.f,422.f}) {
        float dx=std::abs(x-strip);
        light=light+(strip<0?cool:warm)*(v*(.42f*bell(dx/18)+3.2f*bell(dx/3)));
    }
    return light;
}

inline V ground(float x,float z) {
    float u=(x+56)/112, v=(z+25)/112;
    int tile=int(std::floor(u))+int(std::floor(v));
    float grout=std::min(std::abs(frac(u)-.5f),std::abs(frac(v)-.5f));
    float edge=std::max(std::abs(frac(u)-.5f),std::abs(frac(v)-.5f));
    float seam=edge>.493f?.48f:edge>.483f?1.25f:1;
    float level=((tile&1)?.105f:.038f)*seam;
    V c=V{.76f,.86f,1}*(level*(.42f+bell(z/440))*(.68f+.32f*bell(x/370)));
    float light=.04f+.075f*bell((z+320)/550);
    c=c+cool*(light*bell((x+372)/72))+warm*(light*bell((x-357)/86));
    c=c+white*(.01f*bell(grout*5));
    // Contact shadows. Keep refracted light visible below the glass.
    for (float cx : {-316.f,0.f,316.f}) {
        float size=cx==0?radius:98;
        float d=sq((x-cx)/size)+sq((z+size*slope)/(size*1.25f));
        c=c*(1-.96f*bell(2.7f*d));
        if (!cx) c=c+V{.32f,.83f,1}*(.19f*bell((d-.61f)*9)*bell((x+63)/54));
    }
    return c;
}

// Intersect the ray with the tilted tiled floor or a studio wall. Broad
// softboxes outside the camera frustum are visible in the glass and metals.
inline V studio(V o,V d) {
    float t=1e6f;
    int plane=0;
    auto hit=[&](float dist,float dir,int id) {
        if (dir>1e-5f && dist<t*dir) { t=dist/dir; plane=id; }
    };
    hit(floorY-o.y+slope*o.z,d.y-slope*d.z,1);
    hit(820+o.z,-d.z,2);
    hit(870-o.z,d.z,3);
    hit(490+o.y,-d.y,4);
    hit(685-o.x,d.x,5);
    hit(685+o.x,-d.x,6);
    V p=o+d*t;
    if (plane==1) return ground(p.x,p.z);
    if (plane==2) return panels(p.x,p.y);
    if (plane==4) {
        float soft=sat((410-std::abs(p.x))/14)*sat((155-std::abs(p.z-180))/14);
        return V{.053f,.072f,.13f}+V{.77f,.9f,1}*(4.7f*soft);
    }
    if (plane==3) {
        float strip=sat((52-std::abs(p.y+245))/15)*sat((430-std::abs(p.x))/25);
        return V{.015f,.025f,.05f}+white*(2.9f*strip);
    }
    float box=sat((195-std::abs(p.z-306))/22)*sat((240-std::abs(p.y+147))/19);
    float bar=sat((37-std::abs(p.z+292))/14);
    return (plane==5?warm:cool)*(.057f+2.85f*box+1.95f*bar)+white*(1.6f*box);
}

inline V transmission(V n) {
    // Snell refraction at the front surface, exact chord length and a
    // second refraction at the exit. The exit cosine in air equals n.z.
    constexpr float ior=1.52f, eta=1/ior;
    float ct=std::sqrt(1-eta*eta*(1-n.z*n.z));
    V inside=V{0,0,-eta}+n*(eta*n.z-ct);
    V exit=n+inside*(2*ct);
    V ray=inside*ior+exit*(n.z-ior*ct);
    V c=studio(exit*radius,ray);
    // Beer-Lambert extinction per unit radius, stronger in red.
    return {c.x*std::exp(-.42f*ct),c.y*std::exp(-.085f*ct),c.z*std::exp(-.048f*ct)};
}

inline V normal(float x,float y) {
    float q=x*x+y*y;
    if (q>1) return unit({x,y,.001f});
    return {x,y,std::sqrt(1-q)};
}
inline Pixel packNormal(V n,float coverage=1) {
    return rgba({.5f+.5f*n.x,.5f+.5f*n.y,n.z},coverage);
}

// Height is sampled in the sphere's projected coordinates. Neighboring
// texels drive the tangent-plane gradient used for the bump normal.
inline void material(Pixel* atlas,int offset,int size,bool glass) {
    auto at=[&](int x,int y)->Pixel& {return atlas[(1024+y)*pitch+(glass?768:0)+x];};
    for (int y=0;y<size;++y) for (int x=0;x<size;++x) {
        float u=2.f*x/(size-1)-1,v=2.f*y/(size-1)-1;
        float r=std::sqrt(u*u+v*v);
        float grain=std::sin(420*r+2*std::sin(28*u)+.9f*std::cos(y*4.f));
        if (glass) {
            float ripple=std::sin(13*u+7*v)*std::sin(12*v-7*u);
            at(x,y)=rgba({0,.14f+.038f*ripple,.53f+.035f*ripple},.5f+.16f*ripple);
        } else {
            float ring=bell((r-.685f)*82)+bell((r-.73f)*95);
            float engraving=ring+.37f*bell((r-.47f)*86);
            float brush=.5f+.5f*grain;
            float ribs=std::sin(38*u+13*std::sin(3*v));
            float etched=sat((r-.71f)*12)*(.5f+.5f*ribs);
            float h=.54f-.30f*engraving+.06f*etched+.009f*grain;
            at(x,y)=rgba({.99f-.68f*engraving,.19f+.12f*brush+.26f*etched+.23f*engraving,
                          .74f-.36f*engraving+.05f*grain},h);
        }
    }
    auto h=[&](int x,int y) {
        return (at(std::clamp(x,0,size-1),std::clamp(y,0,size-1))>>24)/255.f;
    };
    for (int y=0;y<size;++y) for (int x=0;x<size;++x) {
        V n=normal(2.f*x/(size-1)-1,2.f*y/(size-1)-1);
        V g={h(x+1,y)-h(x-1,y),h(x,y+1)-h(x,y-1),0};
        V perturbed=n-(g-n*dot(n,g))*(glass?.48f:1.12f);
        perturbed.z=std::max(.001f,perturbed.z);
        atlas[(640+y)*pitch+offset+x]=packNormal(unit(perturbed));
    }
}

inline void paint(Pixel* atlas) {
    for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
        V c=studio({x-480.f,y-centerY,1200},{0,0,-1});
        float vignette=1-.33f*sq((x-480.f)/480)-.23f*sq((y-centerY)/330);
        atlas[y*pitch+x]=rgba(displayColor(c*vignette));
    }
    material(atlas,384,384,false);
    material(atlas,768,256,true);
    for (int y=0;y<384;++y) for (int x=0;x<384;++x) {
        float u=2.f*x/383-1,v=2.f*y/383-1;
        V n=normal(u,v);
        atlas[(640+y)*pitch+x]=packNormal(n,sat(.5f+(1-u*u-v*v)*80));
        atlas[(1024+y)*pitch+384+x]=encode(transmission(n),3);
        atlas[(1408+y)*pitch+x]=encode(studio(n*radius,n*(2*n.z)-V{0,0,1}),5);
    }
    // Separable running box filter for the second reflection level.
    // The temporary line keeps the vertical pass safe in place.
    for (int pass=0;pass<2;++pass) for (int row=0;row<384;++row) {
        Pixel line[384];
        auto sample=[&](int i) {
            i=std::clamp(i,0,383);
            return pass ? atlas[(1408+i)*pitch+384+row] : atlas[(1408+row)*pitch+i];
        };
        int r=0,g=0,b=0;
        auto add=[&](Pixel c,int s){r+=int(c&255)*s;g+=int((c>>8)&255)*s;b+=int((c>>16)&255)*s;};
        for (int i=-24;i<=24;++i) add(sample(i),1);
        for (int i=0;i<384;++i) {
            line[i]=0xff000000u|unsigned(r/49)|unsigned(g/49)<<8|unsigned(b/49)<<16;
            add(sample(i-24),-1);
            add(sample(i+25),1);
        }
        for (int i=0;i<384;++i)
            atlas[pass?(1408+i)*pitch+384+row:(1408+row)*pitch+384+i]=line[i];
    }
    for (int y=0;y<128;++y) for (int x=0;x<128;++x) {
        float dx=2.f*x/127-1,dy=2.f*y/127-1,d=dx*dx+dy*dy;
        atlas[(1408+y)*pitch+768+x]=rgba(white,sq(sat(1-d)));
        atlas[(1408+y)*pitch+896+x]=rgba(white,sat(1-d)*(.22f+.78f*bell((d-.44f)*19)));
    }
}

struct Effects {
    float relief=1, roughness=0;
    int view=0;
    bool metal=false;
    template<class Submit> bool draw(float time,Submit submit) const {
        float params[uniformWords]{};
        auto set=[&](int i,V v,float w){
            params[4*i]=v.x;params[4*i+1]=v.y;params[4*i+2]=v.z;params[4*i+3]=w;
        };
        auto region=[&](int i,float x,float y,float w,float h){
            set(i,{(x+.5f)/pitch,(y+.5f)/atlasHeight,(w-1)/pitch},(h-1)/atlasHeight);
        };
        bool ok=true;
        auto quad=[&](float x,float y,float w,float h) {
            float m[]={w/480,0,0,(x-w*.5f)/480-1,
                       0,-h/272,0,1-(y-h*.5f)/272, 0,0,0,0, 0,0,0,1};
            if (ok) ok=submit(0,m,params,6);
        };
        set(0,white,-1);
        set(6,white,1);
        region(3,0,0,width,height);
        quad(480,272,width,height);
        V light=unit({1.25f*std::sin(time*2-2.35f),-.77f+.31f*std::cos(time*3),.62f});
        V half=unit(light+V{0,0,1});
        auto sphere=[&](int object,bool mirror) {
            bool glass=object==0 && !metal;
            float x=480+316*object, r=object==0?radius:98;
            float y=centerY+floorY-r*1.03846f;
            if (mirror) y+=2*r/1.03846f;
            V base=glass?V{.89f,1,1}:object<0?V{.95f,.39f,.16f}:V{.66f,.78f,.93f};
            set(0,base,glass?1:0);
            set(1,light,1.45f);
            set(2,half,std::pow(1-half.z,5.f));
            region(3,glass?768:384,640,glass?256:384,glass?256:384);
            region(4,glass?768:0,1024,glass?256:384,glass?256:384);
            set(5,{relief,mirror?.62f:roughness,float(view)},mirror?.21f:1);
            set(6,{1,.94f,.84f},1);
            region(7,0,640,384,384);
            quad(x,y,2*r,mirror?-2*r:2*r);
        };
        if (!view) {
            for (int i=-1;i<=1;++i) {
                region(3,768,1408,128,128);
                set(6,{0,.008f,.025f},i==0 && !metal?.44f:.76f);
                quad(480+316*i-91*light.x,387,i?310:445,i?66:90);
            }
            if (!metal) {
                region(3,896,1408,128,128);
                set(6,{.59f,.96f,1},.86f);
                quad(480-120*light.x,410,175,45);
            }
            for (int i=-1;i<=1;++i) sphere(i,true);
        }
        for (int i=-1;i<=1;++i) sphere(i,false);
        return ok;
    }
};
} // namespace prism
