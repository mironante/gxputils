#include "../examples/vita/prism/scene.hpp"
#include <memory>

int main() {
    using namespace prism;
    auto mesh=std::make_unique<Mesh>();
    buildMesh(*mesh);
    if (mesh->nv>18000 || mesh->ni>90000) return 1;
    for (unsigned i=0;i<mesh->ni;++i)
        if (mesh->indices[i]>=mesh->nv) return 2;
    for (auto range:mesh->ranges)
        if (!range.count || range.count%3 || range.first+range.count>mesh->ni) return 3;
    Camera camera;
    camera.orbit(130,122,.5f);
    if (camera.yaw!=Camera{}.yaw || camera.elevation!=Camera{}.elevation) return 4;
    camera.orbit(255,0,2,0);
    if (camera.elevation!=1.46f || camera.distance!=4) return 5;
    Effects effects;
    if (effects.needsGlass(.69f) || mesh->lens.count!=24 || mesh->screen.count!=6) return 8;
    effects.focusGlass(true);
    if (!effects.needsGlass(.69f)) return 9;
    effects.transmission=false;
    bool fallback=false;
    if (effects.needsGlass(.69f) || !effects.draw(.69f,[&](Shape s,const float*,const float*){
        fallback |= s==Glass;
        return true;
    }) || !fallback) return 11;
    effects.transmission=true;
    effects.focusGlass(false);
    for (int i=0;i<32;++i) {
        effects.camera.orbit(255,100,.13f);
        bool seen[Shapes]{};
        if (!effects.draw(.1f*i,[&](Shape s,const float* m,const float* p) {
            seen[s]=true;
            for (int j=0;j<16;++j) if (!std::isfinite(m[j])) return false;
            for (unsigned j=0;j<uniformWords;++j) if (!std::isfinite(p[j])) return false;
            return true;
        })) return 6;
        if (seen[Glass]!=effects.needsGlass(.1f*i)) return 10;
        seen[Glass]=true;
        for (bool submitted:seen) if (!submitted) return 7;
    }
    return 0;
}
