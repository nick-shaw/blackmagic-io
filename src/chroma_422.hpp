#pragma once

#include <algorithm>

// Filters for reducing full-width chroma to 4:2:2. Every filter except Box is
// co-sited with the even pixel of each pair, as BT.709 and BT.2020 receivers
// expect; Box sits half a pixel to the right.
enum class ChromaFilter {
    Box,       // [1 1] / 2
    Triangle,  // [1 2 1] / 4
    LeGall53,  // [-1 2 6 2 -1] / 8
    Point,     // the even pixel's own chroma, unfiltered
};

inline int chromaSampleCount422(int width)
{
    return (width + 1) / 2;
}

// Reads past either end of the line repeat the edge pixel.
inline void subsampleChroma422(const double* full, int width, ChromaFilter filter, double* sited)
{
    auto at = [full, width](int x) { return full[std::clamp(x, 0, width - 1)]; };

    for (int k = 0; k < chromaSampleCount422(width); k++) {
        int x = 2 * k;
        switch (filter) {
            case ChromaFilter::Box:
                sited[k] = (at(x) + at(x + 1)) / 2.0;
                break;
            case ChromaFilter::Triangle:
                sited[k] = (at(x - 1) + 2.0 * at(x) + at(x + 1)) / 4.0;
                break;
            case ChromaFilter::LeGall53:
                sited[k] = (-at(x - 2) + 2.0 * at(x - 1) + 6.0 * at(x)
                            + 2.0 * at(x + 1) - at(x + 2)) / 8.0;
                break;
            case ChromaFilter::Point:
                sited[k] = at(x);
                break;
        }
    }
}

// Rebuilds full-width chroma from co-sited 4:2:2 samples by linear
// interpolation: an even pixel takes its own sample, an odd pixel the mean of
// the samples either side, and an odd pixel at the end of the line holds. This
// exactly inverts the Point and LeGall 5/3 filters, so chroma survives a
// Y'CbCr -> R'G'B' -> Y'CbCr round trip through either of them unchanged.
inline void interpolateChroma422(const double* sited, int width, double* full)
{
    int count = chromaSampleCount422(width);
    for (int x = 0; x < width; x++) {
        int k = x / 2;
        bool isEven = (x % 2) == 0;
        full[x] = (isEven || k + 1 >= count) ? sited[k] : (sited[k] + sited[k + 1]) / 2.0;
    }
}
