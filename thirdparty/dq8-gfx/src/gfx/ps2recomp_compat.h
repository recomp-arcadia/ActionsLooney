#pragma once

// Compatibility definitions bridging dq8-gfx (originally written against
// Sinan-Karakaya/PS2Recomp) to ran-j/PS2Recomp without modifying external/PS2Recomp.

#include "runtime/gs/gs_types.h"
#include "runtime/gs/gs_backend.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

struct GSPreparedPresentation
{
    virtual ~GSPreparedPresentation() = default;
    uint64_t sourceVsyncTick = 0u;
};

using GSPresentationTicket = std::shared_ptr<GSPreparedPresentation>;

struct GSNativeMesh
{
    struct Vertex
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float u = 0.0f, v = 0.0f;
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
        float depth = -1.0f;
    };
    struct Header
    {
        float matrix[4][4] = {};
        float fog[4] = {};
        float depthScale = 1.0f;
        float depthMax = std::numeric_limits<float>::max();
        float colorMax[4] = {};
        float bandScale[4] = {};
        float bandOffset[4] = {};
        float winding = 1.0f;
        uint32_t guardBand = 0u;
        uint32_t backface = 0u;
        uint32_t vertexCount = 0u;
        uint32_t triangleList = 0u;
        uint32_t clips = 0u;
        float clipPlanes[2][4] = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    };
    Header header{};
    std::vector<Vertex> vertices;
};

struct GSNativeMeshPoint
{
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    int32_t x16 = 0, y16 = 0, z16 = 0, f16 = 0;
    float pf = 0.0f;
    int32_t rgba[4] = {};
    float s = 0.0f, t = 0.0f, q = 1.0f;
    bool outside = false;
};

inline float gsNativeReciprocal(float x)
{
    if (x != 0.0f)
        return 1.0f / x;
    return std::signbit(x) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
}

inline int32_t gsNativeFtoi(float value, float scale)
{
    const double scaled = static_cast<double>(value) * scale;
    if (!(scaled > -2147483648.0))
        return std::numeric_limits<int32_t>::min();
    if (scaled >= 2147483647.0)
        return std::numeric_limits<int32_t>::max();
    return static_cast<int32_t>(scaled);
}

inline GSNativeMeshPoint gsNativeMeshPoint(const GSNativeMesh::Header &h, const GSNativeMesh::Vertex &v)
{
    const auto &m = h.matrix;
    float clip[4];
    for (int i = 0; i < 4; ++i)
        clip[i] = v.x * m[0][i] + v.y * m[1][i] + v.z * m[2][i] + m[3][i];
    GSNativeMeshPoint p;
    p.q = gsNativeReciprocal(clip[3]);
    p.px = clip[0] * p.q;
    p.py = clip[1] * p.q;
    const float z = clip[2] * p.q;
    p.pz = std::fmin(z * h.depthScale, h.depthMax);
    const float f = std::fmax(std::fmin(h.fog[0] + h.fog[3] * clip[3], h.fog[1]), h.fog[2]);
    p.pf = f;
    p.x16 = gsNativeFtoi(p.px, 16.0f);
    p.y16 = gsNativeFtoi(p.py, 16.0f);
    p.z16 = gsNativeFtoi(p.pz, 16.0f);
    p.f16 = gsNativeFtoi(f, 16.0f);
    const float color[4] = {v.r, v.g, v.b, v.a};
    for (int i = 0; i < 4; ++i)
        p.rgba[i] = gsNativeFtoi(std::fmin(color[i], h.colorMax[i]), 1.0f);
    p.s = v.u * p.q;
    p.t = v.v * p.q;
    const float projected[3] = {p.px, p.py, z};
    for (int i = 0; i < 3; ++i)
    {
        const float g = projected[i] * h.bandScale[i] + h.bandOffset[i] * h.bandScale[i];
        p.outside = p.outside || g > 1.0f || g < -1.0f;
    }
    return p;
}

inline bool gsNativeMeshSkips(const GSNativeMesh::Header &h, const GSNativeMeshPoint *points, uint32_t k,
                              float winding)
{
    const GSNativeMeshPoint origin{};
    const GSNativeMeshPoint &a = k >= 2u ? points[k - 2u] : origin;
    const GSNativeMeshPoint &b = points[k - 1u];
    const GSNativeMeshPoint &c = points[k];
    bool skip = h.guardBand && ((k >= 2u && a.outside) || b.outside || c.outside);
    if (h.backface)
    {
        const float facing = ((c.px - b.px) * (b.py - a.py) - (b.px - a.px) * (c.py - b.py)) * winding;
        skip = skip || facing < 0.0f;
    }
    return skip;
}

inline GSVertex gsNativeMeshVertex(const GSNativeMeshPoint &p)
{
    GSVertex out;
    out.x = static_cast<float>(static_cast<uint16_t>(p.x16)) / 16.0f;
    out.y = static_cast<float>(static_cast<uint16_t>(p.y16)) / 16.0f;
    out.z = static_cast<float>((static_cast<uint32_t>(p.z16) >> 4) & 0xFFFFFFu);
    out.r = static_cast<uint8_t>(p.rgba[0]);
    out.g = static_cast<uint8_t>(p.rgba[1]);
    out.b = static_cast<uint8_t>(p.rgba[2]);
    out.a = static_cast<uint8_t>(p.rgba[3]);
    out.q = p.q == 0.0f ? 1.0f : p.q;
    out.s = p.s;
    out.t = p.t;
    out.fog = static_cast<uint8_t>((static_cast<uint32_t>(p.f16) >> 4) & 0xFFu);
    return out;
}

template <typename Emit>
void gsExpandNativeMesh(const GSNativeMesh &mesh, Emit &&emit)
{
    const uint32_t count = static_cast<uint32_t>(mesh.vertices.size());
    std::vector<GSNativeMeshPoint> points(count);
    std::vector<uint8_t> clipped(mesh.header.clips ? count : 0u);
    for (uint32_t k = 0; k < count; ++k)
    {
        points[k] = gsNativeMeshPoint(mesh.header, mesh.vertices[k]);
        if (mesh.header.clips)
        {
            const GSNativeMesh::Vertex &v = mesh.vertices[k];
            for (const auto &plane : mesh.header.clipPlanes)
                clipped[k] |= v.x * plane[0] + v.y * plane[1] + v.z * plane[2] + plane[3] < 0.0f ? 1u : 0u;
        }
    }
    const bool lists = mesh.header.triangleList && mesh.header.backface;
    float winding = lists ? -mesh.header.winding : mesh.header.winding;
    for (uint32_t k = 1; k < count; ++k)
    {
        bool skip = gsNativeMeshSkips(mesh.header, points.data(), k, winding);
        if (mesh.header.clips && k >= 2u)
            skip = skip || clipped[k - 2u] || clipped[k - 1u] || clipped[k];
        if (!lists)
            winding = -winding;
        const bool kicks = mesh.header.triangleList ? k % 3u == 2u : k >= 2u;
        if (kicks && !skip)
        {
            GSVertex tri[3] = {
                gsNativeMeshVertex(points[k - 2u]),
                gsNativeMeshVertex(points[k - 1u]),
                gsNativeMeshVertex(points[k]),
            };
            emit(tri);
        }
    }
}

namespace ps2_gs_detail
{
struct SceneCamera
{
    float projection[16] = {};
    float view[16] = {};
    float viewport[16] = {};
};
struct CameraRegistry
{
    static bool get(uint32_t, SceneCamera &) { return false; }
};
} // namespace ps2_gs_detail
