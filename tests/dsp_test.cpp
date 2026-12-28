#include <cstdio>
#include "../Source/Dsp.h"
int main()
{
    const double sr = 44100;
    ppk::Buf d ((size_t) sr * 4);
    for (size_t i = 0; i < d.size(); ++i) d[i] = (float) (0.5 * std::sin (2 * ppk::pi * 220 * i / sr));
    int failed = 0;
    for (int fx = 0; fx < ppk::NumFx; ++fx)
    {
        const auto o = ppk::render (d, sr, { { fx, 1.0, 2.0, 0.6f, 1.0f } }, 120);
        double diff = 0; float peak = 0; bool bad = false;
        for (size_t i = 0; i < o.size(); ++i)
        {
            diff += std::abs (o[i] - d[i]);
            peak = std::max (peak, std::abs (o[i]));
            bad = bad || ! std::isfinite (o[i]);
        }
        std::printf ("%d diff=%.3f peak=%.2f\n", fx, diff / sr, peak);
        failed += bad || o.size() != d.size() || diff == 0;
    }
    return failed;
}
