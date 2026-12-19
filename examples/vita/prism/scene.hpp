#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace prism {
using Pixel = std::uint32_t;
constexpr unsigned width=960, height=544, pitch=1024, atlasHeight=672;
constexpr float pi=3.14159265f;
enum Tile { Sky, Facet, Halo, Beam, Star, Solid, Glass, Reflection, Count };
struct Vertex { float position[4], uv[2]; };
struct Mesh { Vertex vertices[4*Count]; std::uint16_t indices[6*Count]; };

inline void buildMesh(Mesh& m) {
    constexpr unsigned order[] = {0,1,2,0,2,3};
    for (unsigned q=0; q<Count; ++q) {
        for (int i=0; i<6; ++i) m.indices[6*q+i]=4*q+order[i];
        for (int i=0; i<4; ++i) {
            float x=i==1||i==2, y=i>=2;
            float u=q ? (q-1)*128+.5f+127*x : width*x;
            float v=q ? height+.5f+127*y : height*y;
            m.vertices[4*q+i]={{x,y,0,1},{u/pitch,v/atlasHeight}};
        }
    }
}

inline Pixel rgba(float r,float g,float b,float a=255) {
    auto byte=[](float x){ return unsigned(std::clamp(x,0.f,255.f)); };
    return byte(r)|(byte(g)<<8)|(byte(b)<<16)|(byte(a)<<24);
}

inline float sq(float x) { return x*x; }
inline float ridges(float x) {
    return .56f*std::sin(.021f*x)+.24f*std::sin(.079f*x)+.13f*std::sin(.174f*x)+.07f*std::sin(.47f*x);
}

// Generate one still environment and six small material tiles at startup.
inline void paint(Pixel* pixels) {
    unsigned seed=0x87162;
    auto noise=[&](){seed=1664525u*seed+1013904223u;return (seed>>8)/16777216.f;};
    for (unsigned y=0; y<height; ++y) {
        float ripple=std::sin(y*2.3f)*7+std::sin(y*.57f)*13;
        for (unsigned x=0; x<width; ++x) {
            float dx=float(x)-480, dy=float(y)-228;
            float distance=std::sqrt(dx*dx+dy*dy);
            float t=y/360.f, haze=1/(1+sq((float(y)-309)/55));
            float glow=1/(1+sq(distance/185));
            float pink=1/(1+sq((dx-260)/260));
            float dust=noise()*3;
            float r=4+19*t+pink*haze*87+glow*12+dust;
            float g=7+22*t+(1-pink)*haze*52+glow*44+dust;
            float b=23+43*t+haze*60+glow*77+dust;
            if (noise()>.9982f && y<280) {
                float star=noise()*158;
                r+=star; g+=star; b+=star;
            }
            // A thin astronomical dial frames the crystal.
            float rim=std::abs(distance-186);
            float line=115/(1+sq(rim*1.7f))+24/(1+sq(rim*.12f));
            if (std::abs(distance-198)<.65f) line+=38;
            if (distance>192 && distance<197 && std::cos(120*std::atan2(dy,dx))>.89f) line+=75;
            r+=line*.52f; g+=line*.85f; b+=line;
            if (y<355) {
                for (int i=0; i<3; ++i) {
                    float ridge=302+24*i-std::abs(dx)*.18f+36*ridges(x+138.f*i);
                    if (y>ridge) {
                        float fog=(y-ridge)*.12f;
                        r=31-11*i+fog+pink*12; g=48-17*i+fog; b=92-29*i+fog;
                    }
                }
            } else {
                float z=(y-355)/189.f;
                float reflection=1/(1+sq((dx+ripple*(1+3*z))/(70+145*z)));
                float wave=.55f+.45f*noise()+.15f*std::sin(ripple+.047f*dx);
                float level=(1-z)*wave;
                float streak=reflection*level;
                r=5+level*18+streak*(21+pink*93);
                g=7+level*22+streak*(82-55*pink);
                b=22+level*42+streak*109;
                if (y==355) {r+=60; g+=80; b+=90;}
            }
            float fade=1-.48f*sq(dx/480)-.2f*sq(dy/310);
            pixels[y*pitch+x]=rgba(r*fade,g*fade,b*fade);
        }
    }
    for (int y=0;y<128;++y) for (int x=0;x<128;++x) {
        float u=x/127.f,v=y/127.f, a=2*u-1,b=2*v-1,d=a*a+b*b;
        auto tile=[&](int id,Pixel p){pixels[(height+y)*pitch+(id-1)*128+x]=p;};
        float edge=std::min({1-u,v,std::abs(u-v)});
        float bevel=edge<.012f ? 88 : 0;
        float ray=1/(1+sq((u-.72f*v-.42f)*17));
        float shade=70+105*u+40*v+bevel+ray*50;
        tile(Facet,rgba(shade*.95f,shade,shade+24));
        tile(Glass,rgba(68+152*u+bevel,100+113*v+bevel+55*ray,220+bevel,210));
        tile(Halo,rgba(255,255,255,255*sq(std::max(0.f,1-d))));
        tile(Beam,rgba(255,255,255,255*std::max(0.f,1-std::abs(b))*(1-.38f*u)));
        float spike=std::max(0.f,1-std::min(std::abs(a),std::abs(b))*26);
        tile(Star,rgba(255,255,255,255*std::max(0.f,1-d)*(spike+1/(1+110*d))));
        float water=.54f+.26f*std::sin(94*v)+.18f*std::cos(160*v+u);
        tile(Reflection,rgba(185,208,255,255*water));
        tile(Solid,0xffffffffu);
    }
}

struct V {
    float x,y,z=0;
    V operator+(V p) const {return {x+p.x,y+p.y,z+p.z};}
    V operator-(V p) const {return {x-p.x,y-p.y,z-p.z};}
    V operator*(float s) const {return {x*s,y*s,z*s};}
};
inline V cross(V a,V b) {return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
inline float dot(V a,V b) {return a.x*b.x+a.y*b.y+a.z*b.z;}
inline V unit(V a) {return a*(1/std::sqrt(std::max(1e-12f,dot(a,a))));}
inline V hue(float t) {
    return {.53f+.47f*std::cos(t),.56f+.44f*std::cos(t-2.0944f),.64f+.36f*std::cos(t+2.0944f)};
}

struct Effects {
    bool spectrum=true, shadow=true;
    template<class Submit> bool draw(float time,Submit submit) const {
        bool ok=true;
        // The shader maps the unit tile onto a screen parallelogram. Its
        // first triangle also spans any three projected facet vertices.
        auto tile=[&](Tile id,V p,V u,V v,V color,float alpha=1,float shine=0,bool tri=false) {
            if (!ok) return;
            float m[]={u.x/480,v.x/480,0,p.x/480-1,
                       -u.y/272,-v.y/272,0,1-p.y/272, 0,0,0,0, 0,0,0,1};
            unsigned style=unsigned(std::clamp(alpha,0.f,1.f)*255+.5f) |
                           (unsigned(std::clamp(shine,0.f,1.f)*255+.5f)<<8);
            float tint[]={color.x,color.y,color.z,float(style)};
            ok=submit(unsigned(id),m,tint,tri?3:6);
        };
        auto sprite=[&](Tile id,V p,float x,float y,V color,float alpha,float shine=0) {
            tile(id,p-V{x,y},{2*x,0},{0,2*y},color,alpha,shine);
        };
        auto beam=[&](V p,V q,float radius,V color,float alpha,float shine=0) {
            V axis=q-p;
            V side=unit({-axis.y,axis.x})*radius;
            tile(Beam,p-side,axis,side*2,color,alpha,shine);
        };
        const V white{1,1,1};
        tile(Sky,{0,0},{960,0},{0,544},white);
        float t=time, lift=std::sin(3*t);
        V center{480,222+12*lift};
        V lamp{.67f*std::cos(t),-.65f,.35f+.24f*std::sin(t)};
        lamp=unit(lamp);
        sprite(Halo,center,222,220,{.06f,.6f,1},.22f);
        if (spectrum) {
            V origin=center+V{34,0};
            for (int i=0; i<7; ++i) {
                V color=hue(4.8f-.76f*i+.14f*std::sin(2*t));
                V end{990,76.f+35*i+24*std::sin(2*t+.25f*i)};
                beam(origin,end,31,color,.28f);
                beam(origin,end,13,color,.94f,.08f);
                beam(origin,end,2,color,1,.35f);
                sprite(Halo,{543.f+30*i,430.f+9*std::sin(t+i)},125,32,color,.28f);
            }
        }
        V source{-10,280+55*std::sin(t)};
        beam(source,center,29,{.23f,.8f,1},.28f);
        beam(source,center,8,{.33f,.9f,1},.8f);
        beam(source,center,2,white,1);
        if (shadow) {
            V foot{480-117*lamp.x,429+6*lift};
            sprite(Halo,foot,210-12*lift,43,{.004f,.009f,.03f},.98f);
            sprite(Halo,foot,143,22,{0,0,.02f},.96f);
        }
        float yaw=t*1.5f, roll=.22f*std::sin(t*2), pitchAngle=.19f+.26f*std::sin(t);
        auto rotate=[&](V v) {
            float x=v.x*std::cos(yaw)+v.z*std::sin(yaw);
            float z=v.z*std::cos(yaw)-v.x*std::sin(yaw);
            float y=v.y*std::cos(pitchAngle)-z*std::sin(pitchAngle);
            return V{x*std::cos(roll)-y*std::sin(roll),x*std::sin(roll)+y*std::cos(roll),
                     z*std::cos(pitchAngle)+v.y*std::sin(pitchAngle)};
        };
        auto project=[&](V p) {float s=850/(850-p.z); return center+V{p.x*s,p.y*s};};
        auto ring=[&](int i,int side) {
            float a=pi*i/3;
            return rotate({102*std::cos(a),side*80.f,102*std::sin(a)});
        };
        // Convex hexagonal prism with triangular crown and pavilion cuts.
        // Back-face rejection leaves a single front surface at each pixel.
        // Project light-facing faces along the light direction onto the
        // water plane. The projection compresses depth toward the horizon.
        auto ground=[&](V v) {
            V hit=v+lamp*((193-12*lift-v.y)/lamp.y);
            return V{480+hit.x,425+.22f*hit.z};
        };
        auto mirror=[&](V v) {
            V p=project(v);
            return V{p.x+4*std::sin(t*5+p.y),413+.32f*(390-p.y)};
        };
        auto facet=[&](V a,V b,V c,int index,bool water) {
            V n=unit(cross(b-a,c-a));
            if (dot(n,a)<0) n=n*(-1);
            if (water && shadow && dot(n,lamp)>0) {
                V p=ground(a),q=ground(b),r=ground(c);
                tile(Solid,p,q-p,r-q,{.004f,.009f,.035f},.58f,0,true);
            }
            if (dot(n,V{0,0,850}-a)<=0) return;
            float facing=std::max(0.f,dot(n,lamp));
            float spec=std::pow(std::max(0.f,dot(n,unit(lamp+V{0,0,1}))),18.f);
            V color=hue(3.6f+1.55f*n.x+1.15f*n.y+index*.28f+t*.5f);
            if (water) {
                V p=mirror(a),q=mirror(b),r=mirror(c);
                tile(Reflection,p,q-p,r-q,color,.36f,0,true);
                return;
            }
            float edge=1-std::max(0.f,n.z);
            V p=project(a),q=project(b),r=project(c);
            tile(index%3?Facet:Glass,p,q-p,r-q,color*(.68f+.68f*facing)+V{0,.035f,.1f},
                 .95f,.08f+.77f*spec+.23f*edge,true);
            beam(p,q,1.65f,{.69f,.96f,1},.62f);
            beam(q,r,1.35f,white,.68f);
            if (spec>.24f) sprite(Star,q,27,27,white,spec);
        };
        V top=rotate({0,-163,0}), bottom=rotate({0,168,0});
        for (bool water : {true,false}) for (int i=0;i<6;++i) {
            V a=ring(i,-1),b=ring(i+1,-1),c=ring(i,1),d=ring(i+1,1);
            facet(top,a,b,1,water);
            facet(a,b,c,2,water);
            facet(c,b,d,3,water);
            facet(bottom,d,c,4,water);
        }
        if (spectrum) {
            V entry=center+V{-94,7};
            beam(entry,center+V{85,-6},15,{.9f,.63f,1},.42f);
            beam(entry,center+V{85,-6},2,white,.82f);
            sprite(Star,entry,38,38,white,.9f);
            sprite(Halo,center+V{90,-7},50,48,{.97f,.74f,1},.4f);
        }
        sprite(Star,project(top),30,30,white,.95f);
        for (int i=0;i<22;++i) {
            float a=i*2.4f+t*(i%2?.5f:1.f);
            float x=std::cos(a)*(234+13*(i%7)), y=std::sin(a)*72+.25f*x;
            float r=2.4f+2.2f*std::sin(i+t*4);
            sprite(i%3?Halo:Star,center+V{x,y},r*2,r*2,hue(a+t),.8f,.28f);
        }
        return ok;
    }
};
} // namespace prism
