"""4:2:2 chroma subsampling on output and interpolation on capture.

Output filters are checked through the code values they produce; capture
interpolation through the R'G'B' it reconstructs. All frames are built so the
expected chroma values are exact, avoiding rounding ambiguity.
"""

import numpy as np
import pytest

from blackmagic_io import (
    ChromaFilter,
    Matrix,
    rgb_float_to_yuv8,
    rgb_float_to_yuv10,
    unpack_v210,
    yuv8_to_rgb_float,
    yuv10_to_rgb_float,
)


WIDTH = 48   # whole v210 groups, so the packed and native v210 strides agree
HEIGHT = 2
KB_REC709 = 0.0722
GREY = 0.5
# A blue offset on grey gives Cb equal to the offset (Cb = (B - Y') / (1 - Kb)).
IMPULSE_CB = 0.25
NARROW_CHROMA_MID = 512
NARROW_CHROMA_SPAN = 448


def _grey_frame():
    return np.full((HEIGHT, WIDTH, 3), GREY, dtype=np.float32)


def _with_cb_impulse(x):
    frame = _grey_frame()
    frame[:, x, 2] = GREY + IMPULSE_CB
    return frame


def _cb_samples(frame, chroma_filter):
    """Narrow-range 10-bit Cb code of each pixel pair, in line order."""
    v210 = rgb_float_to_yuv10(frame, WIDTH, HEIGHT, Matrix.Rec709, chroma_filter=chroma_filter)
    return unpack_v210(v210, WIDTH, HEIGHT)["cb"][0, ::2].astype(int)


def _cb_code(cb):
    return int(cb * NARROW_CHROMA_SPAN + NARROW_CHROMA_MID + 0.5)


def _expected_samples(weights_by_sample):
    expected = np.full(WIDTH // 2, NARROW_CHROMA_MID)
    for k, weight in weights_by_sample.items():
        expected[k] = _cb_code(IMPULSE_CB * weight)
    return expected


EVEN_PIXEL = 20
ODD_PIXEL = 21
SAMPLE = EVEN_PIXEL // 2


@pytest.mark.parametrize(
    "chroma_filter, pixel, weights",
    [
        # A co-sited filter centres sample k on pixel 2k: an even-pixel impulse
        # lands in sample k only, an odd one splits between k and k+1.
        (ChromaFilter.Point, EVEN_PIXEL, {SAMPLE: 1.0}),
        (ChromaFilter.Point, ODD_PIXEL, {}),
        (ChromaFilter.Triangle, EVEN_PIXEL, {SAMPLE: 0.5}),
        (ChromaFilter.Triangle, ODD_PIXEL, {SAMPLE: 0.25, SAMPLE + 1: 0.25}),
        (ChromaFilter.LeGall53, EVEN_PIXEL, {SAMPLE - 1: -0.125, SAMPLE: 0.75, SAMPLE + 1: -0.125}),
        (ChromaFilter.LeGall53, ODD_PIXEL, {SAMPLE: 0.25, SAMPLE + 1: 0.25}),
        # Box is centred between the pair, so an odd-pixel impulse stays in sample k.
        (ChromaFilter.Box, EVEN_PIXEL, {SAMPLE: 0.5}),
        (ChromaFilter.Box, ODD_PIXEL, {SAMPLE: 0.5}),
    ],
    ids=lambda v: v.name if isinstance(v, ChromaFilter) else None,
)
def test_filter_siting(chroma_filter, pixel, weights):
    samples = _cb_samples(_with_cb_impulse(pixel), chroma_filter)
    np.testing.assert_array_equal(samples, _expected_samples(weights))


@pytest.mark.parametrize("chroma_filter", list(ChromaFilter), ids=lambda f: f.name)
def test_flat_chroma_survives_line_ends(chroma_filter):
    """Reads past the line ends repeat the edge pixel, so flat chroma stays flat."""
    frame = _grey_frame()
    frame[:, :, 2] = GREY + IMPULSE_CB
    samples = _cb_samples(frame, chroma_filter)
    np.testing.assert_array_equal(samples, np.full(WIDTH // 2, _cb_code(IMPULSE_CB)))


def test_default_filter_is_triangle():
    frame = _with_cb_impulse(ODD_PIXEL)
    default = rgb_float_to_yuv10(frame, WIDTH, HEIGHT, Matrix.Rec709)
    triangle = rgb_float_to_yuv10(frame, WIDTH, HEIGHT, Matrix.Rec709, chroma_filter=ChromaFilter.Triangle)
    np.testing.assert_array_equal(default, triangle)


def _cb_from_rgb(rgb, kr=0.2126, kb=KB_REC709):
    kg = 1.0 - kr - kb
    luma = kr * rgb[..., 0] + kg * rgb[..., 1] + kb * rgb[..., 2]
    return (rgb[..., 2] - luma) / (1.0 - kb)


@pytest.mark.parametrize(
    "pixel, expected_by_pixel",
    [
        # Odd pixels take the mean of the samples either side.
        (EVEN_PIXEL, {EVEN_PIXEL - 1: 0.5, EVEN_PIXEL: 1.0, EVEN_PIXEL + 1: 0.5}),
        # The odd pixel at the end of the line has no sample to its right, so it holds.
        (WIDTH - 2, {WIDTH - 3: 0.5, WIDTH - 2: 1.0, WIDTH - 1: 1.0}),
    ],
    ids=["mid-line", "line end"],
)
def test_capture_interpolates_chroma(pixel, expected_by_pixel):
    v210 = rgb_float_to_yuv10(_with_cb_impulse(pixel), WIDTH, HEIGHT, Matrix.Rec709,
                              chroma_filter=ChromaFilter.Point)
    rgb = yuv10_to_rgb_float(v210, WIDTH, HEIGHT, Matrix.Rec709)

    expected = np.zeros(WIDTH)
    for x, weight in expected_by_pixel.items():
        expected[x] = IMPULSE_CB * weight
    np.testing.assert_allclose(_cb_from_rgb(rgb[0].astype(np.float64)), expected, atol=1e-6)


ROUND_TRIP_FORMATS = [
    (rgb_float_to_yuv10, yuv10_to_rgb_float),
    (rgb_float_to_yuv8, yuv8_to_rgb_float),
]


@pytest.mark.parametrize("chroma_filter", [ChromaFilter.Point, ChromaFilter.LeGall53], ids=lambda f: f.name)
@pytest.mark.parametrize("encode, decode", ROUND_TRIP_FORMATS, ids=["YUV10", "YUV8"])
def test_round_trip_through_capture_is_exact(encode, decode, chroma_filter):
    """Capture interpolation followed by Point or LeGall 5/3 output reproduces the wire frame."""
    rng = np.random.default_rng(0)
    source = rng.uniform(0.2, 0.8, size=(HEIGHT, WIDTH, 3)).astype(np.float32)

    wire = encode(source, WIDTH, HEIGHT, Matrix.Rec709, chroma_filter=chroma_filter)
    captured = decode(wire, WIDTH, HEIGHT, Matrix.Rec709)
    rewire = encode(captured, WIDTH, HEIGHT, Matrix.Rec709, chroma_filter=chroma_filter)

    np.testing.assert_array_equal(rewire, wire)
