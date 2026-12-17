/* The six unit-domain warps from the HW3 Warps handout. */
#include "warp.h"

#include <algorithm>
#include <cmath>

namespace {
constexpr float Pi = 3.14159265358979323846f;
}

Vec3 sampleConcentricDisk(Sample2 u)
{
    const float sx = 2.0f * u.u - 1.0f;
    const float sy = 2.0f * u.v - 1.0f;
    if (sx == 0.0f && sy == 0.0f) return Vec3(0, 0, 0);
    float r, theta;
    if (std::fabs(sx) > std::fabs(sy)) {
        r = sx;
        theta = (Pi / 4.0f) * (sy / sx);
    } else {
        r = sy;
        theta = Pi / 2.0f - (Pi / 4.0f) * (sx / sy);
    }
    return Vec3(r * std::cos(theta), r * std::sin(theta), 0.0f);
}

float concentricDiskPdf() { return 1.0f / Pi; }

Vec3 sampleCosineHemisphere(Sample2 u)
{
    const Vec3 p = sampleConcentricDisk(u);
    return Vec3(p.x, p.y, std::sqrt(std::max(0.0f, 1.0f - p.x * p.x - p.y * p.y)));
}

float cosineHemispherePdf(float cosTheta) { return std::max(0.0f, cosTheta) / Pi; }

Vec3 sampleUniformSphere(Sample2 u)
{
    const float z = 1.0f - 2.0f * u.u;
    const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
    const float phi = 2.0f * Pi * u.v;
    return Vec3(r * std::cos(phi), r * std::sin(phi), z);
}

float uniformSpherePdf() { return 1.0f / (4.0f * Pi); }

Vec3 sampleUniformCone(Sample2 u, float cosThetaMax)
{
    const float z = 1.0f - u.u * (1.0f - cosThetaMax);
    const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
    const float phi = 2.0f * Pi * u.v;
    return Vec3(r * std::cos(phi), r * std::sin(phi), z);
}

float uniformConePdf(float cosThetaMax) { return 1.0f / (2.0f * Pi * (1.0f - cosThetaMax)); }

Vec3 sampleUniformTriangle(Sample2 u)
{
    const float root = std::sqrt(u.u);
    const float b0 = 1.0f - root;
    const float b1 = u.v * root;
    return Vec3(b0, b1, 1.0f - b0 - b1);
}

float uniformTrianglePdf() { return 2.0f; }

Vec3 samplePhongLobe(Sample2 u, float n)
{
    const float z = std::pow(u.u, 1.0f / (n + 1.0f));
    const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
    const float phi = 2.0f * Pi * u.v;
    return Vec3(r * std::cos(phi), r * std::sin(phi), z);
}

float phongLobePdf(float cosTheta, float n)
{
    return cosTheta > 0.0f ? (n + 1.0f) / (2.0f * Pi) * std::pow(cosTheta, n) : 0.0f;
}
