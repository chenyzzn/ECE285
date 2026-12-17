/*
 * Deterministic pixel samplers for HW3. Every dimension is a function of
 * the pixel, sample index, dimension, and seed, so scheduling never changes
 * the image.
 */
#include "sampler.h"

#include "hashing.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

struct IndependentSampler final : Sampler {
    explicit IndependentSampler(uint64_t s) : seed(s) {}
    uint64_t seed;
    Pcg32 rng;
    void startPixelSample(int x, int y, int index) override { startStream(rng, x, y, index, seed); }
    float next1D() override { return rng.uniform(); }
    Sample2 next2D() override
    {
        const float u = rng.uniform();
        const float v = rng.uniform();
        return {u, v};
    }
};

struct StratifiedSampler final : Sampler {
    StratifiedSampler(int count, uint64_t s) : spp(std::max(1, count)), seed(s)
    {
        gridOfCells(spp, m, n);
    }
    int spp, m = 1, n = 1, index = 0, dimension = 0;
    uint64_t seed = 0, pixelHash = 0;
    Pcg32 rng;
    void startPixelSample(int x, int y, int i) override
    {
        index = i; dimension = 0;
        pixelHash = hash3((uint64_t)(uint32_t)x, (uint64_t)(uint32_t)y, seed);
        startStream(rng, x, y, i, seed);
    }
    uint32_t cell(int d) const
    {
        return permutationElement((uint32_t)index, (uint32_t)spp,
                                  low32(hashDimension(pixelHash, d)));
    }
    float next1D() override
    {
        const uint32_t p = cell(dimension++);
        const float r = rng.uniform();
        return std::min(((float)p + r) / (float)spp, ONE_MINUS_EPSILON);
    }
    Sample2 next2D() override
    {
        const int d = dimension; dimension += 2;
        const uint32_t p = cell(d);
        const float r1 = rng.uniform();
        const float r2 = rng.uniform();
        return {std::min(((float)(p % (uint32_t)m) + r1) / (float)m, ONE_MINUS_EPSILON),
                std::min(((float)(p / (uint32_t)m) + r2) / (float)n, ONE_MINUS_EPSILON)};
    }
};

float owenScrambledRadicalInverse(uint32_t base, uint32_t index, uint64_t hash)
{
    const double invBase = 1.0 / (double)base;
    double invBaseM = 1.0;
    uint64_t reversed = 0;
    uint64_t state = mix64(hash);
    while (1.0f - (float)((base - 1) * invBaseM) < 1.0f) {
        const uint32_t next = index / base;
        const uint32_t digit = index - next * base;
        const uint64_t hi = high32(state), lo = low32(state);
        const uint32_t a = 1 + (uint32_t)((hi * (base - 1)) >> 32);
        const uint32_t c = (uint32_t)((lo * base) >> 32);
        const uint32_t scrambled = (a * digit + c) % base;
        reversed = reversed * base + scrambled;
        invBaseM *= invBase;
        index = next;
        state = mix64(state ^ (scrambled + 1));
    }
    return std::min((float)(invBaseM * (double)reversed), ONE_MINUS_EPSILON);
}

const std::vector<uint32_t> &primes()
{
    static const std::vector<uint32_t> p = [] {
        std::vector<uint32_t> out;
        for (uint32_t x = 2; out.size() < 1024; ++x) {
            bool prime = true;
            for (uint32_t q : out) {
                if ((uint64_t)q * q > x) break;
                if (x % q == 0) { prime = false; break; }
            }
            if (prime) out.push_back(x);
        }
        return out;
    }();
    return p;
}

struct HaltonSampler final : Sampler {
    explicit HaltonSampler(uint64_t s) : seed(s) {}
    uint64_t seed, pixelHash = 0;
    uint32_t index = 0;
    int dimension = 0;
    void startPixelSample(int x, int y, int i) override
    {
        index = (uint32_t)i; dimension = 0;
        pixelHash = hash3((uint64_t)(uint32_t)x, (uint64_t)(uint32_t)y, seed);
    }
    float at(int d) const
    {
        const uint64_t h = hashDimension(pixelHash, d);
        if (d == 0)
            return fixedToFloat(owenScramble(reverseBits32(index), low32(h)));
        return owenScrambledRadicalInverse(primes()[(size_t)d % primes().size()], index, h);
    }
    float next1D() override { return at(dimension++); }
    Sample2 next2D() override
    {
        const int d = dimension; dimension += 2;
        return {at(d), at(d + 1)};
    }
};

uint32_t sobol2(uint32_t index)
{
    uint32_t v = 0x80000000u, r = 0;
    for (; index; index >>= 1, v ^= v >> 1)
        if (index & 1) r ^= v;
    return r;
}

struct SobolSampler final : Sampler {
    explicit SobolSampler(uint64_t s) : seed(s) {}
    uint64_t seed, pixelHash = 0;
    uint32_t index = 0;
    int dimension = 0;
    void startPixelSample(int x, int y, int i) override
    {
        index = (uint32_t)i; dimension = 0;
        pixelHash = hash3((uint64_t)(uint32_t)x, (uint64_t)(uint32_t)y, seed);
    }
    Sample2 pair(int d) const
    {
        const uint64_t h = hashDimension(pixelHash, d);
        /* Burley's construction first gives this dimension pair a nested
         * uniform shuffle of the sequence index, then Owen-scrambles each
         * coordinate with its own key. */
        const uint32_t shuffled = owenScramble(index, low32(h));
        return {fixedToFloat(owenScramble(reverseBits32(shuffled), high32(h))),
                fixedToFloat(owenScramble(sobol2(shuffled), low32(mix64(h))))};
    }
    float next1D() override { return pair(dimension++).u; }
    Sample2 next2D() override
    {
        const int d = dimension; dimension += 2;
        return pair(d);
    }
};

} // namespace

std::unique_ptr<Sampler> makeSampler(const std::string &name, int spp, uint64_t seed)
{
    if (name == "stratified") return std::unique_ptr<Sampler>(new StratifiedSampler(spp, seed));
    if (name == "halton") return std::unique_ptr<Sampler>(new HaltonSampler(seed));
    if (name == "sobol") return std::unique_ptr<Sampler>(new SobolSampler(seed));
    return std::unique_ptr<Sampler>(new IndependentSampler(seed));
}

void gridOfCells(int count, int &m, int &n)
{
    count = std::max(1, count);
    m = (int)std::sqrt((double)count);
    while (count % m) --m;
    n = count / m;
}
