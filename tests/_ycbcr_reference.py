"""Reference values for Y'CbCr 4:2:2 loopback tests.

4:2:2 cannot carry chroma edges at full resolution, so a captured frame
differs from its R'G'B' source by up to ~0.4 at the pixels beside a bar edge.
A loopback that reproduces the wire code values exactly instead matches the
sent frame decoded in software, which is what these helpers provide.
"""

from enum import Enum

from antler_io import _decklink
import numpy as np

from antler_io import (
    rgb_float_to_yuv8,
    rgb_float_to_yuv10,
    yuv8_to_rgb_float,
    yuv10_to_rgb_float,
)


# Float32 rounding noise between two decodes of identical code values.
YCBCR_LOOPBACK_TOLERANCE = 1e-5


def _raw_pixel_format(pixel_format):
    return pixel_format.value if isinstance(pixel_format, Enum) else pixel_format


def decode_ycbcr(wire, pixel_format, width, height, matrix):
    """Narrow-range YUV8 / YUV10 wire data decoded to float R'G'B'."""
    pixel_format = _raw_pixel_format(pixel_format)
    row_bytes = len(wire) // height
    if pixel_format == _decklink.PixelFormat.YUV10:
        return yuv10_to_rgb_float(wire, width, height, matrix, row_bytes=row_bytes)
    if pixel_format == _decklink.PixelFormat.YUV8:
        return yuv8_to_rgb_float(wire, width, height, matrix, row_bytes=row_bytes)
    raise ValueError(f"Not a Y'CbCr pixel format: {pixel_format}")


def ycbcr_round_trip(rgb_float, pixel_format, matrix):
    """Float R'G'B' as it arrives after narrow-range 4:2:2 output with the library defaults."""
    height, width = rgb_float.shape[:2]
    rgb_float = np.ascontiguousarray(rgb_float, dtype=np.float32)
    raw_format = _raw_pixel_format(pixel_format)
    if raw_format == _decklink.PixelFormat.YUV10:
        wire = rgb_float_to_yuv10(rgb_float, width, height, matrix)
    elif raw_format == _decklink.PixelFormat.YUV8:
        wire = rgb_float_to_yuv8(rgb_float, width, height, matrix)
    else:
        raise ValueError(f"Not a Y'CbCr pixel format: {pixel_format}")
    return decode_ycbcr(wire, raw_format, width, height, matrix)


def away_from_horizontal_edges(rgb, margin):
    """Mask of pixels whose horizontal neighbours within `margin` all match them."""
    mask = np.ones(rgb.shape[:2], dtype=bool)
    for offset in range(1, margin + 1):
        differs = np.any(rgb[:, offset:] != rgb[:, :-offset], axis=-1)
        mask[:, offset:] &= ~differs
        mask[:, :-offset] &= ~differs
    return mask
