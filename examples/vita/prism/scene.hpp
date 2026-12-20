#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace prism {
using Pixel = std::uint32_t;
constexpr unsigned width=960, height=544, pitch=1024, atlasWidth=2048, atlasHeight=2048;
constexpr unsigned uniformWords=84;
constexpr float pi=3.14159265f;
struct V {
    float x,y,z;
    V operator+(V b) const { return {x+b.x,y+b.y,z+b.z}; }
    V operator-(V b) const { return {x-b.x,y-b.y,z-b.z}; }
    V operator*(float a) const { return {x*a,y*a,z*a}; }
};
constexpr V white{1,1,1}, up{0,1,0};
inline float dot(V a,V b) {return a.x*b.x+a.y*b.y+a.z*b.z;}
inline V cross(V a,V b) {return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
inline V unit(V a) {return a*(1/std::sqrt(std::max(1e-10f,dot(a,a))));}
inline float sq(float x) {return x*x;}
inline float sat(float x) {return std::clamp(x,0.f,1.f);}
inline float frac(float x) {return x-std::floor(x);}
inline Pixel rgba(V c,float a=1) {
    auto byte=[](float v){return unsigned(255*sat(v)+.5f);};
    return byte(c.x)|(byte(c.y)<<8)|(byte(c.z)<<16)|(byte(a)<<24);
}
inline V color(unsigned rgb) {
    return {float(rgb>>16)/255,float((rgb>>8)&255)/255,float(rgb&255)/255};
}
inline float noise(int x,int y) {
    unsigned h=unsigned(x)*374761393u+unsigned(y)*668265263u;
    h=(h^(h>>13))*1274126177u;
    return float(h&65535)/65535;
}

struct Camera {
    float yaw=.6287963f, elevation=.33927f, distance=15.65f;
    static float axis(int input) {
        float v=input-127.5f;
        return std::copysign(sat((std::abs(v)-20)/107.5f),v);
    }
    void orbit(int x,int y,float seconds,int zoom=128) {
        yaw=std::remainder(yaw+axis(x)*seconds*1.8f,2*pi);
        elevation=std::clamp(elevation-axis(y)*seconds,.09f,1.46f);
        distance=std::clamp(distance+axis(zoom)*seconds*10,4.f,38.f);
    }
};

struct Basis {
    V x{1,0,0},y{0,1,0},z{0,0,1};
    V local(V v) const { return {dot(v,x),dot(v,y),dot(v,z)}; }
    V world(V v) const { return x*v.x+y*v.y+z*v.z; }
};
inline Basis turn(float yaw,float tilt) {
    float c=std::cos(yaw),s=std::sin(yaw),a=std::cos(tilt),b=std::sin(tilt);
    return {{c,0,-s},{s*b,a,c*b},{s*a,-b,c*a}};
}

enum Shape { Sky, Floor, Glow, Shadow, Ball, Plinth, Chrome, Copper, Knot, Capsule,
             Glass, Jade, Brick, Crate, Stucco, Shapes };
struct Vertex { float position[4], uv[2]; };
struct Range { unsigned first,count; };
struct Mesh {
    Vertex vertices[18000];
    std::uint16_t indices[90000];
    Range ranges[Shapes],screen,lens;
    unsigned nv=0,ni=0;
    void start(Shape s) { ranges[s]={ni,0}; }
    void finish(Shape s) { ranges[s].count=ni-ranges[s].first; }
    void vertex(V p,float x,float y) {
        vertices[nv++]={{p.x,p.y,p.z,1},{(x+.5f)/atlasWidth,(y+.5f)/atlasHeight}};
    }
    void tri(unsigned a,unsigned b,unsigned c) {
        indices[ni++]=a; indices[ni++]=b; indices[ni++]=c;
    }
    template<class F> void grid(int nx,int ny,int x,int y,int w,int h,F fn) {
        unsigned first=nv;
        for (int j=0;j<=ny;++j) for (int i=0;i<=nx;++i) {
            float u=float(i)/nx,v=float(j)/ny;
            vertex(fn(u,v),x+u*(w-1),y+v*(h-1));
            if (i && j) {
                unsigned a=first+(j-1)*(nx+1)+i-1,b=a+nx+1;
                tri(a,a+1,b); tri(b,a+1,b+1);
            }
        }
    }
};

inline V radial(float u) {return {std::cos(u*2*pi),0,std::sin(u*2*pi)};}
inline V sphere(float u,float v) {
    return radial(u)*std::sin(pi*v)+up*std::cos(pi*v);
}
inline V curve(float t) {
    float r=.275f*(2+std::cos(3*t));
    return {r*std::cos(2*t),r*std::sin(2*t),.275f*std::sin(3*t)};
}
inline V tube(float u,float v) {
    float t=2*pi*u;
    V p=curve(t),d=unit(curve(t+.001f)-curve(t-.001f));
    V b=unit(cross(d,p)),a=cross(b,d);
    return a*std::cos(2*pi*v)+b*std::sin(2*pi*v);
}

// UV patches share the same orientation as the height-map tangent frames.
constexpr Basis faces[]={
    {{1,0,0},{0,-1,0},{0,0,1}},{{-1,0,0},{0,-1,0},{0,0,-1}},
    {{0,0,-1},{0,-1,0},{1,0,0}},{{0,0,1},{0,-1,0},{-1,0,0}},
    {{1,0,0},{0,0,1},{0,1,0}},{{1,0,0},{0,0,-1},{0,-1,0}}
};
inline void box(Mesh& m,Shape s,int tile,V size) {
    m.start(s);
    int w=s==Chrome?80:256;
    for (int k=0;k<6;++k) {
        m.grid(1,1,tile%8*256+(k%3)*w,tile/8*256+k/3*128,w,128,[&](float u,float v){
            V p=faces[k].world({u-.5f,v-.5f,.5f});
            return V{p.x*size.x,p.y*size.y,p.z*size.z};
        });
    }
    m.finish(s);
}

// Build the icosahedron from equal edges. Its face centers are the vertices
// of the dual dodecahedron. A constant UV within each face gives flat shading.
struct Poly {
    V corners[12]{},centers[20]{},normals[40]{};
    unsigned ids[20][3]{};
    Poly() {
        unsigned n=0;
        for (float a:{-1.f,1.f}) for (float b:{-1.f,1.f}) {
            float t=b*1.618034f;
            corners[n++]={0,a,t}; corners[n++]={a,t,0}; corners[n++]={t,0,a};
        }
        n=0;
        auto edge=[&](int a,int b){V d=corners[a]-corners[b];return dot(d,d)<4.01f;};
        for (unsigned i=0;i<12;++i) for (unsigned j=i+1;j<12;++j) for (unsigned k=j+1;k<12;++k)
            if (edge(i,j)&&edge(i,k)&&edge(j,k)) {
                ids[n][0]=i; ids[n][1]=j; ids[n][2]=k;
                normals[n]=centers[n]=unit(corners[i]+corners[j]+corners[k]); ++n;
            }
        for (int i=0;i<12;++i) normals[20+i]=unit(corners[i]);
        for (int i=0;i<8;++i) normals[32+i]=unit({i&1?1.f:-1.f,i&2?1.f:-1.f,i&4?1.f:-1.f});
    }
    void build(Mesh& m) const {
        auto pt=[&](V p,int id){m.vertex(p,768+id*4+1,1);};
        m.start(Copper);
        for (int i=0;i<20;++i) {
            for (int j=0;j<3;++j) pt(unit(corners[ids[i][j]])*.85f,i);
            m.tri(m.nv-3,m.nv-2,m.nv-1);
        }
        m.finish(Copper);
        m.start(Jade);
        for (unsigned i=0;i<12;++i) {
            V points[5]; unsigned n=0;
            for (unsigned j=0;j<20;++j) for (unsigned id:ids[j])
                if (id==i) points[n++]=centers[j];
            V a=unit(cross(corners[i],up)),b=cross(corners[i],a);
            auto angle=[&](V p){return std::atan2(dot(p,b),dot(p,a));};
            std::sort(points,points+5,[&](V p,V q){return angle(p)<angle(q);});
            unsigned start=m.nv;
            for (V p:points) pt(p*.8f,i+20);
            for (unsigned j=1;j<4;++j) m.tri(start,start+j,start+j+1);
        }
        m.finish(Jade);
        m.start(Glass);
        for (int i=0;i<8;++i) {
            pt({i&1?.9f:-.9f,0,0},32+i); pt({0,i&2?.9f:-.9f,0},32+i);
            pt({0,0,i&4?.9f:-.9f},32+i); m.tri(m.nv-3,m.nv-2,m.nv-1);
        }
        m.finish(Glass);
        // Reuse the debug mesh positions with barycentric texture coordinates.
        m.lens={m.ni,24};
        for (unsigned i=0;i<24;++i) {
            Vertex v=m.vertices[m.indices[m.ranges[Glass].first+i]];
            v.uv[0]=float(i%3==1);
            v.uv[1]=float(i%3==2);
            m.indices[m.ni++]=m.nv;
            m.vertices[m.nv++]=v;
        }
        m.screen={m.ni,6};
        m.grid(1,1,0,0,1,1,[](float u,float v){return V{2*u-1,1-2*v,0};});
        for (unsigned i=0;i<4;++i) {
            auto& v=m.vertices[m.nv-4+i];
            v.uv[0]=float(i%2);
            v.uv[1]=float(i/2);
        }
    }
};

inline void buildMesh(Mesh& m) {
    m.nv=m.ni=0;
    m.start(Sky);
    m.grid(1,1,2047,2047,1,1,[](float u,float v){return V{2*u-1,2*v-1,.9999f};});
    m.finish(Sky);
    m.start(Floor);
    for (int i=-5;i<5;++i) for (int j=-5;j<5;++j)
        m.grid(6,6,1024,1536,512,512,[&](float u,float v){
            V p={(i+u)*8,0,(j+v)*8};
            return dot(p,p)>1600 ? unit(p)*40 : p;
        });
    m.finish(Floor);
    for (Shape s:{Shadow,Glow}) {
        m.start(s);
        m.grid(1,1,s==Shadow?1536:1792,1536,256,256,[](float u,float v){return V{2*u-1,0,2*v-1};});
        m.finish(s);
    }
    for (Shape s:{Ball,Stucco}) {
        m.start(s);
        m.grid(48,28,s==Ball?0:1536,s==Ball?0:256,256,256,sphere);
        m.finish(s);
    }
    m.start(Plinth);
    m.grid(40,1,256,0,256,128,[](float u,float v){return radial(u)*(1-.2f*v)+up*(v-.5f);});
    m.grid(40,1,256,160,256,1,[](float u,float v){return radial(u)*(.8f*v)+up*.5f;});
    m.finish(Plinth);
    box(m,Chrome,2,{1.2f,1.2f,1.2f});
    box(m,Brick,8,{2.8f,1.9f,.35f});
    box(m,Crate,11,{1.7f,1.7f,1.7f});
    Poly{}.build(m);
    m.start(Knot);
    m.grid(128,18,1024,0,256,256,[](float u,float v){return curve(2*pi*u)+tube(u,v)*.2f;});
    m.finish(Knot);
    m.start(Capsule);
    for (int i=0;i<2;++i)
        m.grid(32,10,1280,i*128,256,128,[&](float u,float v){
            return sphere(u,(i+v)*.5f)*.5f+up*(i?-.4f:.4f);
        });
    m.grid(32,1,1280,127,256,1,[](float u,float v){return radial(u)*.5f+up*(.4f-.8f*v);});
    m.finish(Capsule);
}

// Three rows of matching UV patches store perturbed normals and metalness,
// base color and roughness, and smooth normals and height, respectively.
inline void paint(Pixel* dst) {
    Poly poly;
    auto write=[&](int x,int y,V normal,float metal,V base,float rough,V smooth,float h) {
        auto encode=[](V n){return n*.5f+white*.5f;};
        int k=y*atlasWidth+x;
        dst[k]=rgba(encode(normal),metal);
        dst[k+512*atlasWidth]=rgba(base,rough);
        dst[k+1024*atlasWidth]=rgba(encode(smooth),h);
    };
    for (int y=0;y<256;++y) for (int x=0;x<256;++x) {
        float u=x/255.f,v=y/255.f;
        auto simple=[&](int tile,V n,float metal,float rough) {
            write(tile*256+x,y,n,metal,white,rough,n,.5f);
        };
        V sn=sphere(u,v);
        simple(0,sn,1,.25f);
        simple(1,y<128?unit(radial(u)+up*.35f):up,.55f,.48f);
        simple(2,faces[std::min(x/80,2)+3*(y/128)].z,1,.055f);
        int id=std::min(x/4,39);
        simple(3,poly.normals[id],id<20?1:id<32?.2f:0,id<20?.35f:id<32?.5f:.04f);
        simple(4,tube(u,v),0,.15f);
        simple(5,sn,0,.9f);
        auto stucco=[](int x,int y){return .5f*noise(x,y)+.3f*noise(x/3,y/3)+.2f*noise(x/7,y/7);};
        float h=stucco(x,y);
        V tangent=radial(u+.25f);
        V bump=unit(sn+tangent*((h-stucco(x+1,y))*.75f)+cross(sn,tangent)*((h-stucco(x,y+1))*.75f));
        write(1536+x,256+y,bump,0,white*(.6f+.4f*h),.76f+.22f*h,sn,h);
    }
    for (int k=0;k<6;++k) for (int y=0;y<128;++y) for (int x=0;x<256;++x) {
        auto brick=[](int x,int y) {
            int py=y%16,px=(x+((y/16)&1)*16)%32;
            return sat(.48f*(std::min({px,31-px,py,15-py})-.4f));
        };
        auto panel=[](int x,int y) {
            int i=x%128;
            float edge=float(std::min({i,127-i,y,127-y}));
            float d=sq((std::abs(i-63.5f)-53)*.27f)+sq((std::abs(y-63.5f)-53)*.5f);
            return .25f+.48f*sat(std::abs(edge-2)*.75f)+.27f*sat(1-d);
        };
        float grain=noise(x,y), streak=noise(0,y);
        int col=x+(k%3)*256,row=256+y+(k/3)*128;
        auto normal=[&](auto height,float amount) {
            float dx=height(x+1,y)-height(x-1,y);
            float dy=height(x,y+1)-height(x,y-1);
            return unit(faces[k].world({-amount*dx,-amount*dy,1}));
        };
        float h=brick(x,y);
        float shade=noise((x+((y/16)&1)*16)/32,y/16);
        V clay=V{.54f,.135f,.063f}*(.65f+.65f*shade);
        V albedo=(clay*h+V{.38f,.32f,.27f}*(1-h))*(.8f+.3f*grain);
        write(col,row,normal(brick,.85f),0,albedo,.91f-.28f*h+.07f*grain,faces[k].z,h);
        h=panel(x,y);
        V steel=V{.41f,.49f,.6f}*(h+.08f+.12f*grain+.1f*streak);
        write(col+768,row,normal(panel,1.4f),.68f+.32f*h,steel,.23f+.27f*streak+.07f*grain,faces[k].z,h);
    }
    // Prefiltered studio highlights indexed by camera-space normal.
    for (int y=0;y<512;++y) for (int x=0;x<512;++x) {
        float u=(x-255.5f)/254,v=(y-255.5f)/254;
        float z=std::sqrt(sat(1-u*u-v*v));
        V r={2*u*z,2*v*z,2*z*z-1};
        for (int layer=0;layer<2;++layer) {
            float blur=layer?.38f:.025f;
            auto box=[&](float a,float b,float w,float h) {
                return sat(.5f+(w-std::abs(a))/blur)*sat(.5f+(h-std::abs(b))/blur);
            };
            V c=V{.055f,.067f,.09f}+V{.19f,.23f,.29f}*sat(.5f+r.y);
            if (r.y<-.06f) c=V{.06f,.078f,.12f};
            c=c+V{1,.92f,.81f}*(box(r.x+.27f,r.y-.63f,.48f,.12f)*4.6f*sat(r.z*5));
            c=c+V{.78f,.89f,1}*(box(r.z-.33f,r.y-.18f,.21f,.51f)*3.1f*sat(std::abs(r.x)*4));
            c=c+V{.4f,.55f,.9f}*(box(r.y-.12f,0,.035f,1)*sat(-r.z*6));
            if (layer) c=c*.47f+V{.1f,.12f,.15f};
            dst[(1536+y)*atlasWidth+x+512*layer]=rgba({std::sqrt(c.x/6),std::sqrt(c.y/6),std::sqrt(c.z/6)});
        }
        float edge=std::max(std::abs(x%64-31.5f),std::abs(y%64-31.5f));
        float grid=1-.25f*sat(edge-29.95f);
        dst[(1536+y)*atlasWidth+1024+x]=rgba(V{.154f,.169f,.204f}*(grid*(.96f+.05f*noise(x,y))));
    }
    for (int y=0;y<256;++y) for (int x=0;x<256;++x) {
        float r=sq(x/127.5f-1)+sq(y/127.5f-1);
        dst[(1536+y)*atlasWidth+1536+x]=rgba(white,sq(sat(1-r)));
        dst[(1536+y)*atlasWidth+1792+x]=rgba(white,sq(sat(1-r))/(1+6*r));
    }
    dst[atlasWidth*atlasHeight-1]=rgba(white);
}

struct Effects {
    Camera camera;
    float relief=1,roughness=0;
    int view=0;
    bool metal=false, focus=false, bend=true, transmission=true;
    void focusGlass(bool enabled) {
        focus=enabled;
        camera=focus ? Camera{-1.89f,.12f,4.f} : Camera{};
        view=0;
        bend=true;
    }

    V originFor(Basis eye) const {
        V target=focus ? radial(4/6.f)*4.2f+up : V{0,.97f,0};
        return target+eye.z*camera.distance;
    }
    static V heroCenter(float t) { return {0,1.7f+.08f*std::sin(t*1.2f),0}; }
    bool needsGlass(float t) const {
        if (view || !transmission) return false;
        // The hero contains a radius 1.55 disk perpendicular to the sightline.
        // If the whole lens lies behind that disk's cone, skip the second pass.
        V eye=originFor(turn(camera.yaw,-camera.elevation));
        V axis=heroCenter(t)-eye, lens=radial(4/6.f)*4.2f+up-eye;
        float distance=std::sqrt(dot(axis,axis));
        if (distance<1.6f) return true;
        V dir=axis*(1/distance);
        float z=dot(lens,dir);
        V offset=lens-dir*z;
        return z-.9f<=distance || std::sqrt(dot(offset,offset))+.9f>=1.55f*(z-.9f)/distance;
    }
    template<class Submit> bool draw(float t,Submit submit) const {
        Basis eye=turn(camera.yaw,-camera.elevation);
        V origin=originFor(eye);
        float p[uniformWords]{};
        auto set=[&](unsigned i,V v,float w=0){p[4*i]=v.x;p[4*i+1]=v.y;p[4*i+2]=v.z;p[4*i+3]=w;};
        constexpr float identity[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        set(0,{},-1); set(1,color(0x0a0d12),1);
        if (!submit(Sky,identity,p)) return false;
        auto project=[&](Shape s,V pos,Basis basis,V scale) {
            // GXM clip coordinates, vertical FOV 50 degrees, near 0.1, far 100.
            float m[16];
            auto row=[&](int i,V axis,float gain) {
                m[i]=dot(axis,basis.x)*gain*scale.x;
                m[i+1]=dot(axis,basis.y)*gain*scale.y;
                m[i+2]=dot(axis,basis.z)*gain*scale.z;
                m[i+3]=dot(axis,pos-origin)*gain;
            };
            row(0,eye.x,2.144507f*height/width); row(4,eye.y,2.144507f);
            row(8,eye.z,-1.001001f); m[11]-=.1001001f; row(12,eye.z,-1);
            return submit(s,m,p);
        };
        set(1,white,1);
        if (!project(Floor,{},{},white)) return false;
        V warm=radial(t*.7f/(2*pi))*7+up*(2.2f+.5f*std::sin(t*1.3f));
        V cool={-warm.x,2.2f+.5f*std::cos(t*1.1f),-warm.z};
        V key=unit({10,14,6}), fill=unit({-8,6,-6});
        V spot={-6,10,8}, rim={4,8,-10};
        V hero=heroCenter(t);
        V samples[6];
        for (int i=0;i<6;++i) samples[i]=radial(i/6.f)*4.2f+up;
        // Translucent floor passes keep depth testing but disable depth writes.
        auto decal=[&](Shape s,V pos,float w,float h,float yaw,V c,float alpha) {
            set(1,c,alpha);
            return project(s,{pos.x,.005f,pos.z},turn(yaw,0),{w,1,h});
        };
        if (!decal(Glow,warm,6,6,0,{1,.29f,.055f},.46f) ||
            !decal(Glow,cool,6,6,0,{.06f,.52f,1},.5f) ||
            !decal(Glow,hero,7,7,0,{.57f,.16f,.83f},.21f) ||
            !decal(Glow,samples[5],2,2,0,{0,.85f,.43f},.35f)) return false;
        auto shadow=[&](V pos,float r) {
            if (!decal(Shadow,pos,r*1.4f,r*1.4f,0,{},.95f) ||
                !decal(Shadow,pos-key*pos.y,r*2.2f,r*1.3f,-.54f,{},.43f)) return false;
            for (auto source:{warm,cool}) {
                V delta={pos.x-source.x,0,pos.z-source.z};
                float d=std::sqrt(dot(delta,delta));
                float length=r*(1.4f+std::min(2.f,d*.28f));
                if (!decal(Shadow,pos+unit(delta)*(.58f*length),length,r*1.18f,
                           -std::atan2(delta.z,delta.x),{},.72f/(1+.055f*d*d))) return false;
            }
            return true;
        };
        V wall={-3.4f,.95f,6.6f},crate={.2f,.85f,7.8f},stone={3.6f,1.05f,6.6f};
        if (!shadow(hero,1.55f) || !shadow(crate,1.12f) || !shadow(stone,1.02f) ||
            !shadow(wall,1.18f)) return false;
        for (auto v:samples) if (!shadow(v,.94f)) return false;

        auto drawObject=[&](Shape s,V pos,Basis basis,V scale,V base,V emission=V{},float alpha=1) {
            // Project the actual mesh onto y=0 along the key light. The
            // stencil limits each pixel to one layer of shadow attenuation.
            if (s!=Plinth && s!=Glass && (s!=Ball || scale.x>1)) {
                auto flatten=[&](V v){return v-key*(v.y/key.y);};
                Basis silhouette{flatten(basis.x),flatten(basis.y),flatten(basis.z)};
                set(0,{},-2); set(1,{.01f,.018f,.038f},.42f);
                if (!project(s,flatten(pos)+up*.009f,silhouette,scale)) return false;
            }
            V viewDir=unit(origin-pos),half=unit(viewDir+key);
            float f=1-dot(half,viewDir);
            set(0,base,alpha); set(1,basis.local(key)); set(2,basis.local(half),sq(sq(f))*f);
            set(3,basis.local(viewDir)); set(4,basis.local(eye.x)); set(5,{relief,roughness,float(view)});
            set(6,emission); set(7,{2.2f,1.96f,1.7f}); set(8,basis.local(eye.y));
            set(9,basis.local(fill)); set(10,{.18f,.32f,.55f});
            auto localLight=[&](int i,V source,V color,float power,float cutoff=0) {
                V delta=source-pos;
                V direction=unit(delta);
                float gain=power/(1+dot(delta,delta));
                if (cutoff) gain*=sat((dot(direction,unit(source-hero))-cutoff)*28);
                set(i,basis.local(direction)); set(i+1,color*gain);
            };
            localLight(11,warm,{1,.22f,.042f},40);
            localLight(13,cool,{.04f,.42f,1},35);
            localLight(15,spot,{.64f,.09f,1},120,.901f);
            localLight(17,rim,{.06f,1,.27f},80,.866f);
            set(19,basis.local(unit(viewDir+unit(warm-pos))));
            set(20,basis.local(unit(viewDir+unit(cool-pos))));
            return project(s,pos,basis,scale);
        };
        if (!drawObject(Plinth,{0,.175f,0},{},{1.4f,.35f,1.4f},{.21f,.24f,.31f}) ||
            !drawObject(Ball,hero,turn(t*.25f,0),white*1.6f,metal?V{.67f,.76f,.89f}:V{.75f,.095f,.078f}) ||
            !drawObject(Brick,wall,turn(.5f,0),white,white) ||
            !drawObject(Crate,crate,turn(-.35f,0),white,white) ||
            !drawObject(Stucco,stone,{},white*1.05f,{.59f,.54f,.47f})) return false;
        const Shape ring[]={Chrome,Copper,Knot,Capsule,Glass,Jade};
        const V palette[]={{.77f,.84f,.95f},{.72f,.29f,.065f},{.028f,.22f,.72f},
                           {.88f,.88f,.88f},{.1f,.24f,.33f},{.014f,.13f,.062f}};
        for (int i=0;i<6;++i) {
            V pos=samples[i];
            if (!drawObject(Plinth,{pos.x,.2f,pos.z},{},{.9f,.4f,.9f},{.15f,.18f,.24f})) return false;
            if (i==4) continue;
            float spin=t*(.3f+i*.08f);
            if (!drawObject(ring[i],pos,turn(spin,.4f*spin),white,palette[i],
                            i==5?V{.005f,.72f,.245f}:V{})) return false;
        }
        if (!drawObject(Ball,warm,{},white*.14f,{},V{8,.67f,.19f}) ||
            !drawObject(Ball,cool,{},white*.14f,{},V{.18f,.91f,8})) return false;
        if (transmission && !view && !needsGlass(t)) return true;
        return drawObject(Glass,samples[4],turn(.62f*t,.248f*t),white,palette[4],{.03f,.06f,.09f},.47f);
    }
};
} // namespace prism
