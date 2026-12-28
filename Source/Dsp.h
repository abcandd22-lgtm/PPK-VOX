#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

namespace ppk
{
using Buf = std::vector<float>;
enum Fx { Backverb, Stutter, Throw, Deep, High, TapeStop, Doubler, NumFx };
struct Region { int fx; double a, b; float amt, lvl; };
constexpr double pi = 3.14159265358979323846;

inline float at (const float* d, size_t n, double i)
{
    if (i < 0 || n < 2) return 0;
    const auto k = (size_t) i;
    if (k >= n - 1) return 0;
    return d[k] + (d[k + 1] - d[k]) * (float) (i - (double) k);
}

// overlapping grains: pitch changes, length stays the same
inline Buf pitch (const Buf& x, double ratio, double sr)
{
    const long n = (long) x.size(), size = std::max (4L, std::lround (sr * 0.05)), hop = size / 2;
    Buf y (x.size()), w (x.size());
    for (long s = -hop; s < n; s += hop)
        for (long i = 0; i < size; ++i)
        {
            const long o = s + i;
            if (o < 0 || o >= n) continue;
            const auto g = (float) (0.5 - 0.5 * std::cos (2 * pi * i / size));
            y[o] += g * at (x.data(), x.size(), s + i * ratio);
            w[o] += g;
        }
    for (long i = 0; i < n; ++i)
        if (w[i] > 1e-3f) y[i] /= w[i];
    return y;
}

inline Buf reverb (const Buf& x, double sr, float decay)
{
    Buf y (x.size() + (size_t) std::lround (sr * 1.5));
    for (double t : { 0.0297, 0.0371, 0.0411, 0.0437 })
    {
        const auto d = (size_t) std::lround (t * sr);
        Buf c (y.size());
        for (size_t i = d; i < y.size(); ++i)
        {
            c[i] = (i - d < x.size() ? x[i - d] : 0.0f) + c[i - d] * decay;
            y[i] += c[i] * 0.25f;
        }
    }
    return y;
}

// mix sig into out with 5 ms fades
inline void add (Buf& out, const Buf& sig, long start, float gain, double sr)
{
    const float f = (float) std::max (1L, std::lround (sr * 0.005));
    const long len = (long) sig.size();
    for (long i = 0; i < len; ++i)
    {
        const long o = start + i;
        if (o < 0 || o >= (long) out.size()) continue;
        out[o] += sig[i] * gain * std::min ({ 1.0f, i / f, (len - 1 - i) / f });
    }
}

inline Buf render (const Buf& dry, double sr, const std::vector<Region>& regions, double bpm)
{
    Buf out = dry;
    const long beat = std::lround (sr * 60.0 / bpm);
    for (const auto& r : regions)
    {
        const long a = std::max (0L, std::lround (r.a * sr)), b = std::min ((long) dry.size(), std::lround (r.b * sr));
        if (b - a < 2) continue;
        const Buf x (dry.begin() + a, dry.begin() + b);
        const long n = (long) x.size();
        const float m = r.amt, lv = r.lvl;

        if (r.fx == Stutter || r.fx == Deep || r.fx == High || r.fx == TapeStop)
            add (out, x, a, -1.0f, sr); // remove the original voice

        if (r.fx == Deep) add (out, pitch (x, std::pow (2.0, -(2 + m * 10) / 12.0), sr), a, lv, sr);
        if (r.fx == High) add (out, pitch (x, std::pow (2.0, (2 + m * 10) / 12.0), sr), a, lv, sr);
        if (r.fx == Stutter)
        {
            const long len = std::max (64L, std::lround ((double) beat / (m < 0.34f ? 2 : m < 0.67f ? 4 : 8)));
            for (long s = 0; s < n; s += len)
                add (out, Buf (x.begin(), x.begin() + std::min (len, n - s)), a + s, lv, sr);
        }
        if (r.fx == TapeStop)
        {
            Buf y (x.size());
            const double curve = 0.4 + m * 2.6;
            double pos = 0;
            for (long i = 0; i < n; ++i)
            {
                y[i] = at (x.data(), x.size(), pos);
                pos += std::pow (1.0 - (double) i / n, curve);
            }
            add (out, y, a, lv, sr);
        }
        if (r.fx == Throw)
        {
            float g = 0.7f;
            for (int k = 1; k <= 6; ++k, g *= 0.3f + m * 0.5f)
                add (out, x, a + k * beat, g * lv, sr);
        }
        if (r.fx == Doubler)
        {
            const long lag = std::lround (sr * (0.015 + m * 0.025));
            add (out, pitch (x, 1.008, sr), a + lag, 0.6f * lv, sr);
            add (out, pitch (x, 0.992, sr), a + lag * 2, 0.45f * lv, sr);
        }
        if (r.fx == Backverb)
        {
            Buf head (x.begin(), x.begin() + std::min (n, beat));
            std::reverse (head.begin(), head.end());
            Buf tail = reverb (head, sr, 0.75f + m * 0.2f);
            std::reverse (tail.begin(), tail.end());
            add (out, tail, a - (long) (tail.size() - head.size()), 0.8f * lv, sr);
        }
    }
    return out;
}
}
