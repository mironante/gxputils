#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cube {
using Pixel = std::uint32_t;
constexpr unsigned width = 960, height = 544, pitch = 1024, tile = 128;
constexpr unsigned atlasHeight = height + tile;

struct Vertex {
    float position[4], uv[2];
};
struct Mesh {
    Vertex vertices[28];
    std::uint16_t indices[42];
};

inline Pixel rgb(int r, int g, int b) {
    return 0xff000000u | (b << 16) | (g << 8) | r;
}

// The first 544 rows hold the backdrop. The last row of tiles is a die net.
inline void paint(Pixel* pixels) {
    for (int y = 0; y < int(height); ++y) {
        for (int x = 0; x < int(width); ++x) {
            const int dx = x - 480, dy = y - 247;
            int glow = std::max(0, 40 - (dx*dx + dy*dy) / 5200);
            int grid = (dx % 48 == 0 || dy % 48 == 0) ? 5 : 0;
            int shadow = std::max(0, 20 - dx*dx/1500 - (y-476)*(y-476)/42);
            int light = glow + grid - shadow;
            pixels[y*pitch+x] = rgb(16 + light/2, 23 + light, 44 + light);
        }
    }
    constexpr int colors[][3] = {{238,77,75}, {28,191,181}, {251,177,40},
                                 {115,93,237}, {233,86,153}, {47,144,239}};
    // Nine bits per tile, left to right and top to bottom.
    constexpr int pips[] = {16, 257, 273, 325, 341, 365};
    for (int face = 0; face < 6; ++face) {
        for (int y = 0; y < int(tile); ++y) {
            for (int x = 0; x < int(tile); ++x) {
                int edge = std::min({x, y, 127-x, 127-y});
                int value = 9 - y/6 + (edge < 5 ? (y < 5 || x < 5 ? 13 : -13) : 0);
                const auto& c = colors[face];
                Pixel color = edge < 2 ? rgb(24,28,48) :
                              rgb(std::min(255, c[0]+value), c[1]+value, c[2]+value);
                for (int i = 0; i < 9; ++i) {
                    if (!(pips[face] & (1 << i))) continue;
                    int u = x - 29 - i%3*35, v = y - 29 - i/3*35;
                    int d = u*u + v*v;
                    if (d <= 169) {
                        int coverage = std::clamp(132-d, 0, 22);
                        color = rgb(51+204*coverage/22, 40+210*coverage/22, 64+162*coverage/22);
                    }
                }
                pixels[(height+y)*pitch + face*tile+x] = color;
            }
        }
    }
}

struct Face {
    int axis, sign, right, down, texture;
};
// Signed one-based axes for texture orientation. Opposite faces sum to seven.
constexpr Face faces[] = {{2,1,1,-2,0}, {0,-1,3,-2,1}, {1,1,1,3,2},
                          {1,-1,1,-3,3}, {0,1,-3,-2,4}, {2,-1,-1,-2,5}};

inline void buildMesh(Mesh& mesh) {
    for (int q = 0; q < 7; ++q) {
        constexpr int order[] = {0,1,2,0,2,3};
        for (int j = 0; j < 6; ++j) mesh.indices[q*6+j] = q*4 + order[j];
        for (int i = 0; i < 4; ++i) {
            const float u = i == 1 || i == 2 ? 1.f : 0.f, v = i >= 2 ? 1.f : 0.f;
            auto& vertex = mesh.vertices[q*4+i];
            vertex = {{2*u-1, 1-2*v, 0, 1}, {u*width/pitch, v*height/atlasHeight}};
            if (!q) continue;
            const auto& f = faces[q-1];
            vertex.position[f.axis] = float(f.sign);
            vertex.position[std::abs(f.right)-1] = (2*u-1)*(f.right > 0 ? 1 : -1);
            vertex.position[std::abs(f.down)-1] = (2*v-1)*(f.down > 0 ? 1 : -1);
            vertex.uv[0] = (f.texture*tile + 0.5f + u*(tile-1))/pitch;
            vertex.uv[1] = (height + 0.5f + v*(tile-1))/atlasHeight;
        }
    }
}

struct View {
    static constexpr float distance = 5.5f;
    float matrix[16];

    explicit View(float angle) {
        const float tilt = .45f + .18f*std::sin(angle*1.5f);
        const float c = std::cos(angle), s = std::sin(angle);
        const float a = std::cos(tilt), b = std::sin(tilt);
        // Cg mul(mvp, position) uses four row dot products. Clip W is
        // distance minus view Z. A convex cube needs no depth attachment.
        constexpr float fx = 1320.f / width, fy = 1320.f / height;
        const float rows[] = {fx*c, 0, fx*s, 0,
                              fy*b*s, fy*a, -fy*b*c, 0,
                              0, 0, 0, 0,
                              a*s, -b, -a*c, distance};
        std::copy_n(rows, 16, matrix);
    }

    float facing(const Face& face) const {
        return -matrix[12+face.axis]*face.sign;
    }
};
} // namespace cube
