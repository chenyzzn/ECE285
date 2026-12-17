/* Small worked-example check for the optional Sobol sampler. Run with:
 * c++ -std=c++17 -Isrc tools/sampler_test.cpp src/sampler.cpp -o /tmp/sampler_test
 * /tmp/sampler_test
 */
#include "sampler.h"

#include <cassert>
#include <cmath>
#include <memory>

int main()
{
    const float expected[4][2] = {
        {0.182183221f, 0.827739835f},
        {0.834863305f, 0.179580197f},
        {0.556520045f, 0.618239522f},
        {0.357120842f, 0.266228676f},
    };
    std::unique_ptr<Sampler> sampler = makeSampler("sobol", 4, 0);
    for (int i = 0; i < 4; ++i) {
        sampler->startPixelSample(0, 0, i);
        const Sample2 film = sampler->next2D();
        assert(std::fabs(film.u - expected[i][0]) < 1.0e-7f);
        assert(std::fabs(film.v - expected[i][1]) < 1.0e-7f);
    }
}
