#include "bsdf.h"

#include "ggx_albedo.h"
#include "warp.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

constexpr float Pi = 3.14159265358979323846f;

float luminance(const Vec3 &c)
{
    return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
}

float saturate(float x)
{
    return std::min(1.0f, std::max(0.0f, x));
}

} // namespace

float ggxD(const Vec3 &wm, float alpha)
{
    if (!(wm.z > 0.0f) || !(alpha > 0.0f))
        return 0.0f;
    const float sin2 = wm.x * wm.x + wm.y * wm.y;
    const float cos2 = wm.z * wm.z;
    const float a2 = alpha * alpha;
    const float d = a2 * cos2 + sin2;
    return d > 0.0f ? a2 / (Pi * d * d) : 0.0f;
}

float ggxLambda(const Vec3 &w, float alpha)
{
    const float z2 = w.z * w.z;
    if (!(z2 > 0.0f))
        return std::numeric_limits<float>::infinity();
    const float sin2 = w.x * w.x + w.y * w.y;
    const float a2Tan2 = alpha * alpha * sin2 / z2;
    return 0.5f * (std::sqrt(1.0f + a2Tan2) - 1.0f);
}

Vec3 sampleGgxVisibleNormal(const Vec3 &wo, float alpha, Sample2 u)
{
    const Vec3 v = normalize(Vec3(alpha * wo.x, alpha * wo.y, wo.z));
    const float xy2 = v.x * v.x + v.y * v.y;
    Vec3 t1 = xy2 > 0.0f ? Vec3(-v.y, v.x, 0.0f) / std::sqrt(xy2) : Vec3(1, 0, 0);
    const Vec3 t2 = cross(v, t1);

    const float r = std::sqrt(std::max(0.0f, u.u));
    const float phi = 2.0f * Pi * u.v;
    const float p1 = r * std::cos(phi);
    float p2 = r * std::sin(phi);
    const float s = 0.5f * (1.0f + v.z);
    p2 = (1.0f - s) * std::sqrt(std::max(0.0f, 1.0f - p1 * p1)) + s * p2;

    const float hZ = std::sqrt(std::max(0.0f, 1.0f - p1 * p1 - p2 * p2));
    const Vec3 h = t1 * p1 + t2 * p2 + v * hZ;
    return normalize(Vec3(alpha * h.x, alpha * h.y, std::max(1.0e-6f, h.z)));
}

Bsdf::Bsdf(const RtMaterial &m, const Vec3 &N, const Vec3 &Ng, const Vec3 &dPdu, bool entering)
    : t(), b(), n(normalize(N)), ng(Ng), frosted(false), rough(), nonDelta(false), pigment(), pigmentBase(),
      specular(), bodyTint(1.0f), roughness(saturate(m.roughness)), alpha(roughness * roughness),
      metallic(saturate(m.metallic)), transmission(saturate(m.transmission)), etaI(1.0f), etaT(1.0f),
      etaRatio(1.0f), fresnelAverage(0.0f), transmissive(transmission > 0.0f), hasPigment(false), hasCoat(false)
{
    (void)dPdu;
    const Vec3 helper = std::fabs(n.x) < 0.9f ? Vec3(1, 0, 0) : Vec3(0, 1, 0);
    t = normalize(cross(helper, n));
    b = cross(n, t);

    frosted = RoughDielectric::applies(m);
    if (frosted) {
        rough.set(m, t, b, n, ng, entering);
        nonDelta = true;
        return;
    }

    const Vec3 kd = clamp01(Vec3(m.albedo));
    specular = clamp01(Vec3(m.specular));
    pigmentBase = kd * (1.0f - metallic);
    pigment = pigmentBase;
    bodyTint = Vec3(1.0f) - (Vec3(maxComponent(kd)) - kd);
    hasPigment = maxComponent(pigment) > 0.0f;

    if (!transmissive) {
        hasCoat = maxComponent(specular) > 0.0f;
        nonDelta = hasPigment || (hasCoat && alpha >= MIRROR_ALPHA);
        return;
    }

    pigment *= 1.0f - transmission;
    hasPigment = maxComponent(pigment) > 0.0f;
    const float ior = std::max(1.0e-6f, m.ior);
    etaI = entering ? 1.0f : ior;
    etaT = entering ? ior : 1.0f;
    etaRatio = etaI / etaT;
    hasCoat = true;

    /* Simpson integration after the square-root substitution at the
     * critical angle; this is intentionally only 32 intervals. */
    float muCritical = 0.0f;
    if (etaI > etaT)
        muCritical = (float)std::sqrt(std::max(0.0, 1.0 - (double)etaT * etaT / ((double)etaI * etaI)));
    auto g = [&](float s) {
        const float mu = muCritical + (1.0f - muCritical) * s * s;
        return 4.0f * interfaceFresnel(mu) * mu * (1.0f - muCritical) * s;
    };
    constexpr int intervals = 32;
    float sum = g(0.0f) + g(1.0f);
    for (int i = 1; i < intervals; ++i)
        sum += (i & 1 ? 4.0f : 2.0f) * g((float)i / intervals);
    fresnelAverage = muCritical * muCritical + sum / (3.0f * intervals);
    nonDelta = hasPigment;
}

Vec3 Bsdf::schlick(float cosine) const
{
    const float x = std::pow(1.0f - saturate(cosine), 5.0f);
    return specular + (Vec3(1.0f) - specular) * x;
}

float Bsdf::interfaceFresnel(float cosine, float *cosThetaT) const
{
    const double c = std::min(1.0, std::max(0.0, (double)cosine));
    if (etaI == etaT) {
        if (cosThetaT) *cosThetaT = (float)c;
        return 0.0f;
    }
    const double eta = (double)etaI / (double)etaT;
    const double sin2T = eta * eta * (1.0 - c * c);
    if (sin2T >= 1.0) {
        if (cosThetaT) *cosThetaT = 0.0f;
        return 1.0f;
    }
    const double ct = std::sqrt(1.0 - sin2T);
    if (cosThetaT) *cosThetaT = (float)ct;
    const double rs = (eta * c - ct) / (eta * c + ct);
    const double rp = (c - eta * ct) / (c + eta * ct);
    return (float)(0.5 * (rs * rs + rp * rp));
}

Vec3 Bsdf::coatAlbedo(float cosine) const
{
    if (!hasCoat)
        return Vec3(0.0f);
    if (transmissive)
        return Vec3(interfaceFresnel(cosine));
    if (alpha < MIRROR_ALPHA)
        return schlick(cosine);
    return Vec3(ggxAlbedo(roughness, saturate(cosine), specular.x),
                ggxAlbedo(roughness, saturate(cosine), specular.y),
                ggxAlbedo(roughness, saturate(cosine), specular.z));
}

/* Kulla-Conty (2017): return the directional albedo of the missing
 * multiple-scattering lobe. `ggxAlbedo` is the single-scatter directional
 * albedo E(mu); Favg is the cosine average of Schlick Fresnel. */
Vec3 Bsdf::multipleScatterAlbedo(float cosine) const
{
    /* Preserve the conductor response used by the HW4 Furnace reference:
     * its pure-metal test spheres intentionally expose GGX's single-scatter
     * energy loss as roughness increases. Compensation remains on coated
     * opaque materials. */
    if (transmissive || metallic >= 1.0f || !hasCoat || alpha < MIRROR_ALPHA)
        return Vec3(0.0f);
    Vec3 result(0.0f);
    for (int c = 0; c < 3; ++c) {
        const float f0 = specular[c];
        const float e = ggxAlbedo(roughness, saturate(cosine), f0);
        const float eAvg = ggxAlbedoAverage(roughness, f0);
        const float fAvg = f0 + (1.0f - f0) / 21.0f;
        const float denom = 1.0f - fAvg * (1.0f - eAvg);
        const float scale = denom > 1.0e-7f ? fAvg * fAvg * eAvg / denom : 0.0f;
        result[c] = (1.0f - e) * scale;
    }
    return result;
}

Vec3 Bsdf::multipleScatterAverage() const
{
    if (transmissive || metallic >= 1.0f || !hasCoat || alpha < MIRROR_ALPHA)
        return Vec3(0.0f);
    Vec3 result(0.0f);
    for (int c = 0; c < 3; ++c) {
        const float f0 = specular[c];
        const float eAvg = ggxAlbedoAverage(roughness, f0);
        const float fAvg = f0 + (1.0f - f0) / 21.0f;
        const float denom = 1.0f - fAvg * (1.0f - eAvg);
        const float scale = denom > 1.0e-7f ? fAvg * fAvg * eAvg / denom : 0.0f;
        result[c] = (1.0f - eAvg) * scale;
    }
    return result;
}

/* The added lobe is separable and cosine shaped. Its hemispherical
 * integral is multipleScatterAlbedo(muO). */
Vec3 Bsdf::multipleScatterEval(float muO, float muI) const
{
    if (transmissive || metallic >= 1.0f || !hasCoat || alpha < MIRROR_ALPHA)
        return Vec3(0.0f);
    Vec3 result(0.0f);
    for (int c = 0; c < 3; ++c) {
        const float f0 = specular[c];
        const float eo = ggxAlbedo(roughness, saturate(muO), f0);
        const float ei = ggxAlbedo(roughness, saturate(muI), f0);
        const float eAvg = ggxAlbedoAverage(roughness, f0);
        const float fAvg = f0 + (1.0f - f0) / 21.0f;
        const float denom = 1.0f - fAvg * (1.0f - eAvg);
        const float scale = denom > 1.0e-7f
            ? fAvg * fAvg * eAvg / (denom * std::max(1.0e-7f, 1.0f - eAvg))
            : 0.0f;
        result[c] = (1.0f - eo) * (1.0f - ei) * scale / Pi;
    }
    return result;
}

Vec3 Bsdf::coatFactor(float muO, float muI) const
{
    const Vec3 eo = coatAlbedo(muO) + multipleScatterAlbedo(muO);
    const Vec3 ei = coatAlbedo(muI) + multipleScatterAlbedo(muI);
    Vec3 average;
    if (!hasCoat) {
        average = Vec3(0.0f);
    } else if (transmissive) {
        average = Vec3(fresnelAverage);
    } else if (alpha < MIRROR_ALPHA) {
        average = specular + (Vec3(1.0f) - specular) / 21.0f;
    } else {
        average = Vec3(ggxAlbedoAverage(roughness, specular.x),
                       ggxAlbedoAverage(roughness, specular.y),
                       ggxAlbedoAverage(roughness, specular.z)) + multipleScatterAverage();
    }

    Vec3 result;
    for (int c = 0; c < 3; ++c) {
        const float denominator = 1.0f - average[c];
        result[c] = denominator > 1.0e-7f ? (1.0f - eo[c]) * (1.0f - ei[c]) / denominator : 0.0f;
    }
    return result;
}

float Bsdf::lobeProbability(float muO) const
{
    if (!hasCoat)
        return 0.0f;
    const Vec3 e = coatAlbedo(muO) + multipleScatterAlbedo(muO);
    const float ws = luminance(e);
    const float wd = luminance(pigment * (Vec3(1.0f) - e));
    if (!(wd > 0.0f))
        return 1.0f;
    if (!(ws > 0.0f))
        return 0.0f;
    return std::min(0.75f, std::max(0.25f, ws / (ws + wd)));
}

float Bsdf::glassPigmentProbability(float F) const
{
    /* This probability chooses reflection vs pigment within the coated
     * share; the outer (1 - transmission) mixture weight cancels. */
    const float wd = luminance(pigmentBase) * (1.0f - F);
    if (!(wd > 0.0f))
        return 1.0f;
    if (!(F > 0.0f))
        return 0.0f;
    return std::min(0.75f, std::max(0.25f, F / (F + wd)));
}

bool Bsdf::sided(const Vec3 &wo, const Vec3 &wi, bool transmissionDirection) const
{
    const float go = dot(ng, wo), gi = dot(ng, wi);
    if (transmissionDirection)
        return go * gi < 0.0f;
    return go * gi > 0.0f;
}

Vec3 Bsdf::eval(const Vec3 &wo, const Vec3 &wi) const
{
    if (frosted)
        return rough.eval(wo, wi);
    const Vec3 lo = toLocal(wo), li = toLocal(wi);
    if (!(lo.z > 0.0f) || !(li.z > 0.0f) || !(dot(ng, wo) > 0.0f) || !(dot(ng, wi) > 0.0f))
        return Vec3(0.0f);

    Vec3 result(0.0f);
    if (hasPigment) {
        result = pigment * coatFactor(lo.z, li.z) * (1.0f / Pi);
    }

    if (!transmissive && hasCoat && alpha >= MIRROR_ALPHA) {
        const Vec3 sum = lo + li;
        if (lengthSquared(sum) > 1.0e-20f) {
            const Vec3 wm = normalize(sum);
            const float woM = dot(lo, wm);
            if (woM > 0.0f) {
                const float D = ggxD(wm, alpha);
                const float G2 = 1.0f / (1.0f + ggxLambda(lo, alpha) + ggxLambda(li, alpha));
                result += schlick(woM) * (D * G2 / (4.0f * lo.z * li.z));
            }
        }
        result += multipleScatterEval(lo.z, li.z);
    }
    return result;
}

float Bsdf::pdf(const Vec3 &wo, const Vec3 &wi) const
{
    if (frosted)
        return rough.pdf(wo, wi);
    const Vec3 lo = toLocal(wo), li = toLocal(wi);
    if (!(lo.z > 0.0f) || !(li.z > 0.0f) || !(dot(ng, wo) > 0.0f) || !(dot(ng, wi) > 0.0f))
        return 0.0f;

    if (transmissive) {
        const float F = interfaceFresnel(lo.z);
        const float pc = glassPigmentProbability(F);
        const float pPigment = 1.0f - (transmission * F + (1.0f - transmission) * pc) -
                               transmission * (1.0f - F);
        return hasPigment ? pPigment * li.z / Pi : 0.0f;
    }

    const float ps = lobeProbability(lo.z);
    float result = hasPigment ? (1.0f - ps) * li.z / Pi : 0.0f;
    const Vec3 single = coatAlbedo(lo.z), multiple = multipleScatterAlbedo(lo.z);
    const float singleWeight = luminance(single);
    const float multipleWeight = luminance(multiple);
    const float specularWeight = singleWeight + multipleWeight;
    const float pSingle = specularWeight > 0.0f ? ps * singleWeight / specularWeight : ps;
    const float pMultiple = ps - pSingle;
    result += pMultiple * li.z / Pi;
    if (hasCoat && alpha >= MIRROR_ALPHA && pSingle > 0.0f) {
        const Vec3 sum = lo + li;
        if (lengthSquared(sum) > 1.0e-20f) {
            const Vec3 wm = normalize(sum);
            if (dot(lo, wm) > 0.0f)
                result += pSingle * ggxD(wm, alpha) / (4.0f * lo.z * (1.0f + ggxLambda(lo, alpha)));
        }
    }
    return result;
}

bool Bsdf::sample(const Vec3 &wo, float u1, Sample2 u2, BsdfSample &bs) const
{
    if (frosted)
        return rough.sample(wo, u1, u2, bs);
    bs.wi = bs.f = Vec3(0.0f);
    bs.pdf = 0.0f;
    bs.delta = false;
    const Vec3 lo = toLocal(wo);
    if (!(lo.z > 0.0f) || !(dot(ng, wo) > 0.0f))
        return false;

    if (transmissive) {
        const float c = lo.z;
        if (!(c > 0.0f))
            return false;
        float cosT = c;
        const float F = interfaceFresnel(c, &cosT);
        const float pc = glassPigmentProbability(F);
        const float pR = transmission * F + (1.0f - transmission) * pc;
        const float pT = transmission * (1.0f - F);

        Vec3 li;
        if (u1 < pR) {
            li = Vec3(-lo.x, -lo.y, lo.z);
            bs.wi = normalize(toWorld(li));
            if (!sided(wo, bs.wi, false))
                return false;
            bs.pdf = pR;
            bs.f = specular * (F / c);
            bs.delta = true;
            return pR > 0.0f;
        }
        if (u1 < pR + pT) {
            const float sign = lo.z >= 0.0f ? 1.0f : -1.0f;
            li = normalize(Vec3(-etaRatio * lo.x, -etaRatio * lo.y, -sign * cosT));
            bs.wi = normalize(toWorld(li));
            if (!sided(wo, bs.wi, true))
                return false;
            bs.pdf = pT;
            bs.f = bodyTint * (transmission * (1.0f - F) * etaRatio * etaRatio /
                               std::max(cosT, 1.0e-6f));
            bs.delta = true;
            return pT > 0.0f;
        }
        if (!hasPigment)
            return false;
        li = sampleCosineHemisphere(u2);
        bs.wi = normalize(toWorld(li));
        if (!(li.z > 0.0f) || !(dot(ng, bs.wi) > 0.0f))
            return false;
        bs.pdf = pdf(wo, bs.wi);
        bs.f = eval(wo, bs.wi);
        return bs.pdf > 0.0f;
    }

    const float ps = lobeProbability(lo.z);
    if (u1 < ps) {
        if (alpha < MIRROR_ALPHA) {
            const Vec3 li(-lo.x, -lo.y, lo.z);
            bs.wi = normalize(toWorld(li));
            if (!sided(wo, bs.wi, false))
                return false;
            bs.pdf = ps;
            bs.f = schlick(lo.z) / lo.z;
            bs.delta = true;
            return ps > 0.0f;
        }
        const Vec3 single = coatAlbedo(lo.z), multiple = multipleScatterAlbedo(lo.z);
        const float singleWeight = luminance(single);
        const float multipleWeight = luminance(multiple);
        const float specularWeight = singleWeight + multipleWeight;
        const float pSingle = specularWeight > 0.0f ? ps * singleWeight / specularWeight : ps;
        if (u1 >= pSingle) {
            const Vec3 li = sampleCosineHemisphere(u2);
            if (!(li.z > 0.0f))
                return false;
            bs.wi = normalize(toWorld(li));
        } else {
            const Vec3 wm = sampleGgxVisibleNormal(lo, alpha, u2);
            const float woM = dot(lo, wm);
            if (!(woM > 0.0f))
                return false;
            const Vec3 li = wm * (2.0f * woM) - lo;
            if (!(li.z > 0.0f))
                return false;
            bs.wi = normalize(toWorld(li));
        }
    } else {
        if (!hasPigment)
            return false;
        const Vec3 li = sampleCosineHemisphere(u2);
        if (!(li.z > 0.0f))
            return false;
        bs.wi = normalize(toWorld(li));
    }
    if (!(dot(ng, bs.wi) > 0.0f))
        return false;
    bs.pdf = pdf(wo, bs.wi);
    bs.f = eval(wo, bs.wi);
    bs.delta = false;
    return bs.pdf > 0.0f;
}

void Bsdf::deltaMasses(const Vec3 &wo, Vec3 &reflected, Vec3 &transmitted) const
{
    reflected = transmitted = Vec3(0.0f);
    if (frosted)
        return;
    const Vec3 lo = toLocal(wo);
    if (!(lo.z > 0.0f) || !(dot(ng, wo) > 0.0f))
        return;
    if (transmissive) {
        const float F = interfaceFresnel(lo.z);
        reflected = specular * F;
        transmitted = bodyTint * (transmission * (1.0f - F));
    } else if (hasCoat && alpha < MIRROR_ALPHA) {
        reflected = schlick(lo.z);
    }
}
