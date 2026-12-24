#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>
#include <algorithm>
#include <string>
#include <vector>
#include "decklink_output.hpp"
#include "decklink_input.hpp"
#include "chroma_422.hpp"

// Windows doesn't have ssize_t, but pybind11/numpy uses it for strides
#ifdef _WIN32
    #include <BaseTsd.h>
    typedef SSIZE_T ssize_t;
#endif

namespace py = pybind11;

std::pair<const uint8_t*, size_t> numpy_to_raw(py::array_t<uint8_t> input) {
    py::buffer_info buf_info = input.request();
    return std::make_pair(static_cast<const uint8_t*>(buf_info.ptr), buf_info.size);
}

py::array_t<uint8_t> rgb_to_bgra(py::array_t<uint8_t> rgb_array, int width, int height) {
    auto buf = rgb_array.request();
    
    if (buf.ndim != 3 || buf.shape[2] != 3) {
        throw std::runtime_error("Input array must be HxWx3 RGB format");
    }
    
    if (buf.shape[0] != height || buf.shape[1] != width) {
        throw std::runtime_error("Array dimensions don't match specified width/height");
    }
    
    auto result = py::array_t<uint8_t>({height, width, 4});
    auto res_buf = result.request();
    
    const uint8_t* src = static_cast<const uint8_t*>(buf.ptr);
    uint8_t* dst = static_cast<uint8_t*>(res_buf.ptr);
    
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int src_idx = y * width * 3 + x * 3;
            int dst_idx = y * width * 4 + x * 4;
            
            // Convert RGB to BGRA
            dst[dst_idx + 0] = src[src_idx + 2];  // B
            dst[dst_idx + 1] = src[src_idx + 1];  // G
            dst[dst_idx + 2] = src[src_idx + 0];  // R
            dst[dst_idx + 3] = 255;               // A
        }
    }
    
    return result;
}

// Between the packed formats and R'G'B', Y' is normalised to 0..1 and Cb/Cr
// to -1..+1 ((1-Kr) form).
struct YCbCrCoefficients {
    double Kr;
    double Kb;
    double Kg;
};

static YCbCrCoefficients ycbcrCoefficients(DeckLinkOutput::Matrix matrix)
{
    double Kr, Kb;
    switch (matrix) {
        case DeckLinkOutput::Matrix::Rec601:  Kr = 0.299;  Kb = 0.114;  break;
        case DeckLinkOutput::Matrix::Rec2020: Kr = 0.2627; Kb = 0.0593; break;
        case DeckLinkOutput::Matrix::Rec709:
        default:                             Kr = 0.2126; Kb = 0.0722; break;
    }
    return {Kr, Kb, 1.0 - Kr - Kb};
}

// Narrow range is the 8-bit levels scaled up to the bit depth.
struct YCbCrCodeRange {
    double lumaBlack;
    double lumaSpan;
    double chromaMid;
    double chromaSpan;  // code distance from chromaMid to chroma of +1
    int maxCode;
};

static YCbCrCodeRange ycbcrCodeRange(int bitDepth, bool narrow)
{
    double scale = 1 << (bitDepth - 8);
    int maxCode = (1 << bitDepth) - 1;
    if (narrow) {
        return {16.0 * scale, 219.0 * scale, 128.0 * scale, 112.0 * scale, maxCode};
    }
    return {0.0, (double)maxCode, 128.0 * scale, maxCode / 2.0, maxCode};
}

static uint32_t quantizeCode(double value, double offset, double span, int maxCode)
{
    int code = (int)(value * span + offset + 0.5);
    return (uint32_t)std::clamp(code, 0, maxCode);
}

static uint32_t quantizeLuma(double luma, const YCbCrCodeRange& range)
{
    return quantizeCode(luma, range.lumaBlack, range.lumaSpan, range.maxCode);
}

static uint32_t quantizeChroma(double chroma, const YCbCrCodeRange& range)
{
    return quantizeCode(chroma, range.chromaMid, range.chromaSpan, range.maxCode);
}

static double normalizeLuma(uint32_t code, const YCbCrCodeRange& range)
{
    return (code - range.lumaBlack) / range.lumaSpan;
}

static double normalizeChroma(uint32_t code, const YCbCrCodeRange& range)
{
    return (code - range.chromaMid) / range.chromaSpan;
}

// v210: 6 pixels in 4 little-endian 32-bit words, each word holding three
// 10-bit components in bits [9:0] [19:10] [29:20], in the order
// Cb0 Y0 Cr0 | Y1 Cb1 Y2 | Cr1 Y3 Cb2 | Y4 Cr2 Y5.
// 2vuy: one byte per component, Cb Y0 Cr Y1 per pixel pair.
enum class YCbCr422Layout { V210, TwoVuy };

static int encodedRowBytes(YCbCr422Layout layout, int width)
{
    if (layout == YCbCr422Layout::V210) {
        return ((width + 5) / 6) * 16;
    }
    return chromaSampleCount422(width) * 4;
}

static int nativeRowBytes(YCbCr422Layout layout, int width)
{
    if (layout == YCbCr422Layout::V210) {
        return ((width + 47) / 48) * 128;
    }
    return width * 2;
}

static void packV210Row(const double* luma, const double* cbSited, const double* crSited,
                        int width, const YCbCrCodeRange& range, uint8_t* rowDst)
{
    uint32_t* words = reinterpret_cast<uint32_t*>(rowDst);
    int chromaCount = chromaSampleCount422(width);
    uint32_t blackLuma = (uint32_t)range.lumaBlack;
    uint32_t neutralChroma = (uint32_t)range.chromaMid;

    for (int x = 0; x < width; x += 6) {
        uint32_t y[6], cb[3], cr[3];
        for (int i = 0; i < 6; i++) {
            y[i] = (x + i < width) ? quantizeLuma(luma[x + i], range) : blackLuma;
        }
        for (int i = 0; i < 3; i++) {
            int k = x / 2 + i;
            cb[i] = (k < chromaCount) ? quantizeChroma(cbSited[k], range) : neutralChroma;
            cr[i] = (k < chromaCount) ? quantizeChroma(crSited[k], range) : neutralChroma;
        }

        uint32_t* group = words + (x / 6) * 4;
        group[0] = cb[0] | (y[0] << 10) | (cr[0] << 20);
        group[1] = y[1]  | (cb[1] << 10) | (y[2] << 20);
        group[2] = cr[1] | (y[3] << 10) | (cb[2] << 20);
        group[3] = y[4]  | (cr[2] << 10) | (y[5] << 20);
    }
}

static void unpackV210Row(const uint8_t* rowSrc, int width, const YCbCrCodeRange& range,
                          double* luma, double* cbSited, double* crSited)
{
    const uint32_t* words = reinterpret_cast<const uint32_t*>(rowSrc);
    int chromaCount = chromaSampleCount422(width);

    for (int x = 0; x < width; x += 6) {
        const uint32_t* group = words + (x / 6) * 4;
        const uint32_t y[6] = {
            (group[0] >> 10) & 0x3FF, group[1] & 0x3FF, (group[1] >> 20) & 0x3FF,
            (group[2] >> 10) & 0x3FF, group[3] & 0x3FF, (group[3] >> 20) & 0x3FF,
        };
        const uint32_t cb[3] = {group[0] & 0x3FF, (group[1] >> 10) & 0x3FF, (group[2] >> 20) & 0x3FF};
        const uint32_t cr[3] = {(group[0] >> 20) & 0x3FF, group[2] & 0x3FF, (group[3] >> 10) & 0x3FF};

        for (int i = 0; i < 6 && x + i < width; i++) {
            luma[x + i] = normalizeLuma(y[i], range);
        }
        for (int i = 0; i < 3 && x / 2 + i < chromaCount; i++) {
            cbSited[x / 2 + i] = normalizeChroma(cb[i], range);
            crSited[x / 2 + i] = normalizeChroma(cr[i], range);
        }
    }
}

static void pack2vuyRow(const double* luma, const double* cbSited, const double* crSited,
                        int width, const YCbCrCodeRange& range, uint8_t* rowDst)
{
    for (int k = 0; k < chromaSampleCount422(width); k++) {
        int x = 2 * k;
        uint8_t* pair = rowDst + 4 * k;
        pair[0] = (uint8_t)quantizeChroma(cbSited[k], range);
        pair[1] = (uint8_t)quantizeLuma(luma[x], range);
        pair[2] = (uint8_t)quantizeChroma(crSited[k], range);
        pair[3] = (x + 1 < width) ? (uint8_t)quantizeLuma(luma[x + 1], range) : (uint8_t)range.lumaBlack;
    }
}

static void unpack2vuyRow(const uint8_t* rowSrc, int width, const YCbCrCodeRange& range,
                          double* luma, double* cbSited, double* crSited)
{
    for (int k = 0; k < chromaSampleCount422(width); k++) {
        int x = 2 * k;
        const uint8_t* pair = rowSrc + 4 * k;
        cbSited[k] = normalizeChroma(pair[0], range);
        luma[x] = normalizeLuma(pair[1], range);
        crSited[k] = normalizeChroma(pair[2], range);
        if (x + 1 < width) {
            luma[x + 1] = normalizeLuma(pair[3], range);
        }
    }
}

static int layoutBitDepth(YCbCr422Layout layout)
{
    return layout == YCbCr422Layout::V210 ? 10 : 8;
}

// `normalize` maps one input component to 0..1.
template <typename T, typename Normalize>
static py::array_t<uint8_t> rgbToYCbCr422(py::array_t<T> rgb_array, int width, int height,
                                          DeckLinkOutput::Matrix matrix, bool output_narrow_range,
                                          ChromaFilter chroma_filter, YCbCr422Layout layout,
                                          Normalize normalize)
{
    auto buf = rgb_array.request();

    if (buf.ndim != 3 || buf.shape[2] != 3) {
        throw std::runtime_error("Input array must be HxWx3 RGB format");
    }

    if (buf.shape[0] != height || buf.shape[1] != width) {
        throw std::runtime_error("Array dimensions don't match specified width/height");
    }

    int row_bytes = encodedRowBytes(layout, width);
    auto result = py::array_t<uint8_t>((size_t)height * row_bytes);
    uint8_t* dst = static_cast<uint8_t*>(result.request().ptr);

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    ssize_t stride_y = buf.strides[0];
    ssize_t stride_x = buf.strides[1];

    const YCbCrCoefficients k = ycbcrCoefficients(matrix);
    const YCbCrCodeRange range = ycbcrCodeRange(layoutBitDepth(layout), output_narrow_range);

    int chromaCount = chromaSampleCount422(width);
    std::vector<double> luma(width), cb(width), cr(width);
    std::vector<double> cbSited(chromaCount), crSited(chromaCount);

    for (int row = 0; row < height; row++) {
        for (int x = 0; x < width; x++) {
            const T* pixel = reinterpret_cast<const T*>(src_base + row * stride_y + x * stride_x);
            double r = normalize(pixel[0]);
            double g = normalize(pixel[1]);
            double b = normalize(pixel[2]);

            luma[x] = k.Kr * r + k.Kg * g + k.Kb * b;
            cb[x] = (b - luma[x]) / (1.0 - k.Kb);
            cr[x] = (r - luma[x]) / (1.0 - k.Kr);
        }

        subsampleChroma422(cb.data(), width, chroma_filter, cbSited.data());
        subsampleChroma422(cr.data(), width, chroma_filter, crSited.data());

        uint8_t* rowDst = dst + (size_t)row * row_bytes;
        if (layout == YCbCr422Layout::V210) {
            packV210Row(luma.data(), cbSited.data(), crSited.data(), width, range, rowDst);
        } else {
            pack2vuyRow(luma.data(), cbSited.data(), crSited.data(), width, range, rowDst);
        }
    }

    return result;
}

// `store` writes one R'G'B' pixel from normalised values.
template <typename OutT, typename Store>
static py::array_t<OutT> yCbCr422ToRgb(py::array_t<uint8_t> yuv_array, int width, int height,
                                       DeckLinkOutput::Matrix matrix, bool input_narrow_range,
                                       int row_bytes, YCbCr422Layout layout, Store store)
{
    const std::string formatName = (layout == YCbCr422Layout::V210) ? "v210" : "2vuy";
    auto buf = yuv_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D " + formatName + " format");
    }

    if (row_bytes < 0) {
        row_bytes = nativeRowBytes(layout, width);
    }

    long expected_size = (long)row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for " + formatName + " format");
    }

    auto result = py::array_t<OutT>({height, width, 3});
    OutT* dst = static_cast<OutT*>(result.request().ptr);
    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);

    const YCbCrCoefficients k = ycbcrCoefficients(matrix);
    const YCbCrCodeRange range = ycbcrCodeRange(layoutBitDepth(layout), input_narrow_range);
    const double greenFromCr = k.Kr * (1.0 - k.Kr) / k.Kg;
    const double greenFromCb = k.Kb * (1.0 - k.Kb) / k.Kg;

    int chromaCount = chromaSampleCount422(width);
    std::vector<double> luma(width), cb(width), cr(width);
    std::vector<double> cbSited(chromaCount), crSited(chromaCount);

    for (int row = 0; row < height; row++) {
        const uint8_t* rowSrc = src_base + (size_t)row * row_bytes;
        if (layout == YCbCr422Layout::V210) {
            unpackV210Row(rowSrc, width, range, luma.data(), cbSited.data(), crSited.data());
        } else {
            unpack2vuyRow(rowSrc, width, range, luma.data(), cbSited.data(), crSited.data());
        }

        interpolateChroma422(cbSited.data(), width, cb.data());
        interpolateChroma422(crSited.data(), width, cr.data());

        for (int x = 0; x < width; x++) {
            double r = luma[x] + (1.0 - k.Kr) * cr[x];
            double b = luma[x] + (1.0 - k.Kb) * cb[x];
            double g = luma[x] - greenFromCr * cr[x] - greenFromCb * cb[x];
            store(r, g, b, dst + ((size_t)row * width + x) * 3);
        }
    }

    return result;
}

static auto uint8Normalizer(bool input_narrow_range)
{
    return [input_narrow_range](uint8_t value) {
        return input_narrow_range ? (value - 16) / 219.0 : value / 255.0;
    };
}

static auto uint16Normalizer(bool input_narrow_range)
{
    return [input_narrow_range](uint16_t value) {
        return input_narrow_range ? (value - (64 << 6)) / (double)(876 << 6) : value / 65535.0;
    };
}

static double normalizeFloat(float value)
{
    return value;
}

// Super-whites are allowed through; values are clamped only to the uint16 range.
static auto uint16Store(bool output_narrow_range)
{
    double outMin = output_narrow_range ? 64.0 * 64.0 : 0.0;
    double outRange = output_narrow_range ? 876.0 * 64.0 : 65535.0;
    return [outMin, outRange](double r, double g, double b, uint16_t* dst) {
        dst[0] = (uint16_t)std::max(0.0, std::min(65535.0, r * outRange + outMin));
        dst[1] = (uint16_t)std::max(0.0, std::min(65535.0, g * outRange + outMin));
        dst[2] = (uint16_t)std::max(0.0, std::min(65535.0, b * outRange + outMin));
    };
}

// Super-whites are allowed: values above 1.0 are kept.
static void storeFloat(double r, double g, double b, float* dst)
{
    dst[0] = static_cast<float>(r);
    dst[1] = static_cast<float>(g);
    dst[2] = static_cast<float>(b);
}

py::array_t<uint8_t> rgb_uint16_to_yuv10(py::array_t<uint16_t> rgb_array, int width, int height,
                                         DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                         bool input_narrow_range = false, bool output_narrow_range = true,
                                         ChromaFilter chroma_filter = ChromaFilter::Triangle) {
    return rgbToYCbCr422(rgb_array, width, height, matrix, output_narrow_range, chroma_filter,
                         YCbCr422Layout::V210, uint16Normalizer(input_narrow_range));
}

py::array_t<uint8_t> rgb_float_to_yuv10(py::array_t<float> rgb_array, int width, int height,
                                        DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                        bool output_narrow_range = true,
                                        ChromaFilter chroma_filter = ChromaFilter::Triangle) {
    return rgbToYCbCr422(rgb_array, width, height, matrix, output_narrow_range, chroma_filter,
                         YCbCr422Layout::V210, normalizeFloat);
}

py::array_t<uint8_t> rgb_uint16_to_rgb10(py::array_t<uint16_t> rgb_array, int width, int height, bool input_narrow_range = true, bool output_narrow_range = true) {
    auto buf = rgb_array.request();

    if (buf.ndim != 3 || buf.shape[2] != 3) {
        throw std::runtime_error("Input array must be HxWx3 RGB format");
    }

    if (buf.shape[0] != height || buf.shape[1] != width) {
        throw std::runtime_error("Array dimensions don't match specified width/height");
    }

    // bmdFormat10BitRGBXLE: 4 bytes per pixel (32-bit words)
    int row_bytes = width * 4;
    auto result = py::array_t<uint8_t>(height * row_bytes);
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint32_t* dst = static_cast<uint32_t*>(res_buf.ptr);

    // Get strides in bytes
    ssize_t stride_y = buf.strides[0];
    ssize_t stride_x = buf.strides[1];

    // Range constants (hoisted out of the per-pixel loop).
    // Input is 16-bit; output is 10-bit. Narrow 16-bit is the 10-bit narrow
    // range scaled up by 64, so 64<<6 .. 940<<6 = 4096 .. 60160.
    double in_min   = input_narrow_range  ? 64.0 * 64.0  : 0.0;        // 4096 or 0
    double in_range = input_narrow_range  ? 876.0 * 64.0 : 65535.0;    // 56064 or 65535
    double out_min   = output_narrow_range ? 64.0   : 0.0;             // 10-bit narrow black
    double out_range = output_narrow_range ? 876.0  : 1023.0;          // 10-bit narrow / full range

    bool use_bitshift = (input_narrow_range == output_narrow_range);

    for (int y = 0; y < height; y++) {
        uint32_t* row_dst = dst + (y * row_bytes / 4);
        for (int x = 0; x < width; x++) {
            const uint16_t* pixel = reinterpret_cast<const uint16_t*>(
                src_base + y * stride_y + x * stride_x);

            uint16_t r10, g10, b10;

            if (use_bitshift) {
                // Same range: 16-bit -> 10-bit by dropping bottom 6 bits
                r10 = pixel[0] >> 6;
                g10 = pixel[1] >> 6;
                b10 = pixel[2] >> 6;
            } else {
                // Different ranges: normalise input to 0..1, scale to output range
                double rf = (pixel[0] - in_min) / in_range;
                double gf = (pixel[1] - in_min) / in_range;
                double bf = (pixel[2] - in_min) / in_range;

                int r10_int = (int)(rf * out_range + out_min + 0.5);
                int g10_int = (int)(gf * out_range + out_min + 0.5);
                int b10_int = (int)(bf * out_range + out_min + 0.5);

                // Clamp to valid 10-bit code range before packing
                r10 = (uint16_t)(r10_int < 0 ? 0 : (r10_int > 1023 ? 1023 : r10_int));
                g10 = (uint16_t)(g10_int < 0 ? 0 : (g10_int > 1023 ? 1023 : g10_int));
                b10 = (uint16_t)(b10_int < 0 ? 0 : (b10_int > 1023 ? 1023 : b10_int));
            }

            // Pack as bmdFormat10BitRGBXLE (little-endian 10-bit RGB)
            // 32-bit word: R[9:0] at bits 31:22, G[9:0] at bits 21:12, B[9:0] at bits 11:2, padding at bits 1:0
            row_dst[x] = (r10 << 22) | (g10 << 12) | (b10 << 2);
        }
    }

    return result;
}

py::array_t<uint8_t> rgb_float_to_rgb10(py::array_t<float> rgb_array, int width, int height, bool output_narrow_range = true) {
    auto buf = rgb_array.request();

    if (buf.ndim != 3 || buf.shape[2] != 3) {
        throw std::runtime_error("Input array must be HxWx3 RGB format");
    }

    if (buf.shape[0] != height || buf.shape[1] != width) {
        throw std::runtime_error("Array dimensions don't match specified width/height");
    }

    // bmdFormat10BitRGBXLE: 4 bytes per pixel (32-bit words)
    int row_bytes = width * 4;
    auto result = py::array_t<uint8_t>(height * row_bytes);
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint32_t* dst = static_cast<uint32_t*>(res_buf.ptr);

    // Get strides in bytes
    ssize_t stride_y = buf.strides[0];
    ssize_t stride_x = buf.strides[1];

    // Output range constants. Float input is always 0..1 full range.
    // Narrow output: 0..1 maps to 64..940 (10-bit narrow).
    // Full output:   0..1 maps to 0..1023 (10-bit full).
    double out_min   = output_narrow_range ? 64.0  : 0.0;
    double out_range = output_narrow_range ? 876.0 : 1023.0;

    for (int y = 0; y < height; y++) {
        uint32_t* row_dst = dst + (y * row_bytes / 4);
        for (int x = 0; x < width; x++) {
            const float* pixel = reinterpret_cast<const float*>(
                src_base + y * stride_y + x * stride_x);

            // Convert float (0..1) to 10-bit with rounding
            int r10 = (int)(pixel[0] * out_range + out_min + 0.5);
            int g10 = (int)(pixel[1] * out_range + out_min + 0.5);
            int b10 = (int)(pixel[2] * out_range + out_min + 0.5);

            // Clamp to valid 10-bit code range
            r10 = r10 < 0 ? 0 : (r10 > 1023 ? 1023 : r10);
            g10 = g10 < 0 ? 0 : (g10 > 1023 ? 1023 : g10);
            b10 = b10 < 0 ? 0 : (b10 > 1023 ? 1023 : b10);

            // Pack as bmdFormat10BitRGBXLE (little-endian 10-bit RGB)
            row_dst[x] = (r10 << 22) | (g10 << 12) | (b10 << 2);
        }
    }

    return result;
}

py::array_t<uint8_t> rgb_uint16_to_rgb12(py::array_t<uint16_t> rgb_array, int width, int height,
                                         bool input_narrow_range = false, bool output_narrow_range = false) {
    auto buf = rgb_array.request();

    if (buf.ndim != 3 || buf.shape[2] != 3) {
        throw std::runtime_error("Input array must be HxWx3 RGB format");
    }

    if (buf.shape[0] != height || buf.shape[1] != width) {
        throw std::runtime_error("Array dimensions don't match specified width/height");
    }

    // bmdFormat12BitRGBLE: 36 bits per pixel, 8 pixels in 36 bytes (9 DWORDs)
    int row_bytes = ((width + 7) / 8) * 36;
    auto result = py::array_t<uint8_t>(height * row_bytes);
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint32_t* dst = static_cast<uint32_t*>(res_buf.ptr);

    // Get strides in bytes
    ssize_t stride_y = buf.strides[0];
    ssize_t stride_x = buf.strides[1];

    // Range constants (hoisted out of the per-pixel loop).
    // Input is 16-bit; output is 12-bit. Narrow 16-bit is the 12-bit narrow
    // range scaled up by 16, so 256<<4 .. 3760<<4 = 4096 .. 60160.
    double in_min   = input_narrow_range  ? 256.0 * 16.0  : 0.0;       // 4096 or 0
    double in_range = input_narrow_range  ? 3504.0 * 16.0 : 65535.0;   // 56064 or 65535
    double out_min   = output_narrow_range ? 256.0  : 0.0;             // 12-bit narrow black
    double out_range = output_narrow_range ? 3504.0 : 4095.0;          // 12-bit narrow / full range

    bool use_bitshift = (input_narrow_range == output_narrow_range);

    for (int y = 0; y < height; y++) {
        uint32_t* nextWord = dst + (y * row_bytes / 4);

        for (int x = 0; x < width; x += 8) {
            // Process 8 pixels at a time (or fewer at end of row)
            uint16_t r[8], g[8], b[8];

            for (int i = 0; i < 8; i++) {
                int pixel_x = x + i;
                if (pixel_x < width) {
                    const uint16_t* pixel = reinterpret_cast<const uint16_t*>(
                        src_base + y * stride_y + pixel_x * stride_x);

                    if (use_bitshift) {
                        // Same range: 16-bit -> 12-bit by dropping bottom 4 bits
                        r[i] = pixel[0] >> 4;
                        g[i] = pixel[1] >> 4;
                        b[i] = pixel[2] >> 4;
                    } else {
                        // Different ranges: normalise input to 0..1, scale to output range
                        double rf = (pixel[0] - in_min) / in_range;
                        double gf = (pixel[1] - in_min) / in_range;
                        double bf = (pixel[2] - in_min) / in_range;

                        int r12 = (int)(rf * out_range + out_min + 0.5);
                        int g12 = (int)(gf * out_range + out_min + 0.5);
                        int b12 = (int)(bf * out_range + out_min + 0.5);

                        // Clamp to valid 12-bit code range before packing
                        r[i] = (uint16_t)(r12 < 0 ? 0 : (r12 > 4095 ? 4095 : r12));
                        g[i] = (uint16_t)(g12 < 0 ? 0 : (g12 > 4095 ? 4095 : g12));
                        b[i] = (uint16_t)(b12 < 0 ? 0 : (b12 > 4095 ? 4095 : b12));
                    }
                } else {
                    // Padding for incomplete groups
                    r[i] = 0;
                    g[i] = 0;
                    b[i] = 0;
                }
            }

            // Pack 8 pixels into 9 DWORDs using SDK sample formula
            *nextWord++ = ((b[0] & 0x0FF) << 24) | ((g[0] & 0xFFF) << 12) | (r[0] & 0xFFF);
            *nextWord++ = ((b[1] & 0x00F) << 28) | ((g[1] & 0xFFF) << 16) | ((r[1] & 0xFFF) << 4) | ((b[0] & 0xF00) >> 8);
            *nextWord++ = ((g[2] & 0xFFF) << 20) | ((r[2] & 0xFFF) << 8) | ((b[1] & 0xFF0) >> 4);
            *nextWord++ = ((g[3] & 0x0FF) << 24) | ((r[3] & 0xFFF) << 12) | (b[2] & 0xFFF);
            *nextWord++ = ((g[4] & 0x00F) << 28) | ((r[4] & 0xFFF) << 16) | ((b[3] & 0xFFF) << 4) | ((g[3] & 0xF00) >> 8);
            *nextWord++ = ((r[5] & 0xFFF) << 20) | ((b[4] & 0xFFF) << 8) | ((g[4] & 0xFF0) >> 4);
            *nextWord++ = ((r[6] & 0x0FF) << 24) | ((b[5] & 0xFFF) << 12) | (g[5] & 0xFFF);
            *nextWord++ = ((r[7] & 0x00F) << 28) | ((b[6] & 0xFFF) << 16) | ((g[6] & 0xFFF) << 4) | ((r[6] & 0xF00) >> 8);
            *nextWord++ = ((b[7] & 0xFFF) << 20) | ((g[7] & 0xFFF) << 8) | ((r[7] & 0xFF0) >> 4);
        }
    }

    return result;
}

py::array_t<uint8_t> rgb_float_to_rgb12(py::array_t<float> rgb_array, int width, int height, bool output_narrow_range = false) {
    auto buf = rgb_array.request();

    if (buf.ndim != 3 || buf.shape[2] != 3) {
        throw std::runtime_error("Input array must be HxWx3 RGB format");
    }

    if (buf.shape[0] != height || buf.shape[1] != width) {
        throw std::runtime_error("Array dimensions don't match specified width/height");
    }

    // bmdFormat12BitRGBLE: 36 bits per pixel, 8 pixels in 36 bytes (9 DWORDs)
    int row_bytes = ((width + 7) / 8) * 36;
    auto result = py::array_t<uint8_t>(height * row_bytes);
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint32_t* dst = static_cast<uint32_t*>(res_buf.ptr);

    // Get strides in bytes
    ssize_t stride_y = buf.strides[0];
    ssize_t stride_x = buf.strides[1];

    // Output range constants. Float input is always 0..1 full range.
    // Narrow output: 0..1 maps to 256..3760 (12-bit narrow).
    // Full output:   0..1 maps to 0..4095 (12-bit full).
    double out_min   = output_narrow_range ? 256.0  : 0.0;
    double out_range = output_narrow_range ? 3504.0 : 4095.0;

    for (int y = 0; y < height; y++) {
        uint32_t* nextWord = dst + (y * row_bytes / 4);

        for (int x = 0; x < width; x += 8) {
            // Process 8 pixels at a time (or fewer at end of row)
            uint16_t r[8], g[8], b[8];

            for (int i = 0; i < 8; i++) {
                int pixel_x = x + i;
                if (pixel_x < width) {
                    const float* pixel = reinterpret_cast<const float*>(
                        src_base + y * stride_y + pixel_x * stride_x);

                    // Convert float (0..1) to 12-bit with rounding
                    int r12 = (int)(pixel[0] * out_range + out_min + 0.5);
                    int g12 = (int)(pixel[1] * out_range + out_min + 0.5);
                    int b12 = (int)(pixel[2] * out_range + out_min + 0.5);

                    // Clamp to valid 12-bit code range
                    r[i] = (uint16_t)(r12 < 0 ? 0 : (r12 > 4095 ? 4095 : r12));
                    g[i] = (uint16_t)(g12 < 0 ? 0 : (g12 > 4095 ? 4095 : g12));
                    b[i] = (uint16_t)(b12 < 0 ? 0 : (b12 > 4095 ? 4095 : b12));
                } else {
                    // Padding for incomplete groups
                    r[i] = 0;
                    g[i] = 0;
                    b[i] = 0;
                }
            }

            // Pack 8 pixels into 9 DWORDs using SDK sample formula
            *nextWord++ = ((b[0] & 0x0FF) << 24) | ((g[0] & 0xFFF) << 12) | (r[0] & 0xFFF);
            *nextWord++ = ((b[1] & 0x00F) << 28) | ((g[1] & 0xFFF) << 16) | ((r[1] & 0xFFF) << 4) | ((b[0] & 0xF00) >> 8);
            *nextWord++ = ((g[2] & 0xFFF) << 20) | ((r[2] & 0xFFF) << 8) | ((b[1] & 0xFF0) >> 4);
            *nextWord++ = ((g[3] & 0x0FF) << 24) | ((r[3] & 0xFFF) << 12) | (b[2] & 0xFFF);
            *nextWord++ = ((g[4] & 0x00F) << 28) | ((r[4] & 0xFFF) << 16) | ((b[3] & 0xFFF) << 4) | ((g[3] & 0xF00) >> 8);
            *nextWord++ = ((r[5] & 0xFFF) << 20) | ((b[4] & 0xFFF) << 8) | ((g[4] & 0xFF0) >> 4);
            *nextWord++ = ((r[6] & 0x0FF) << 24) | ((b[5] & 0xFFF) << 12) | (g[5] & 0xFFF);
            *nextWord++ = ((r[7] & 0x00F) << 28) | ((b[6] & 0xFFF) << 16) | ((g[6] & 0xFFF) << 4) | ((r[6] & 0xF00) >> 8);
            *nextWord++ = ((b[7] & 0xFFF) << 20) | ((g[7] & 0xFFF) << 8) | ((r[7] & 0xFF0) >> 4);
        }
    }

    return result;
}

py::array_t<uint16_t> yuv10_to_rgb_uint16(py::array_t<uint8_t> yuv_array, int width, int height,
                                          DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                          bool input_narrow_range = true, bool output_narrow_range = false,
                                          int row_bytes = -1) {
    return yCbCr422ToRgb<uint16_t>(yuv_array, width, height, matrix, input_narrow_range, row_bytes,
                                   YCbCr422Layout::V210, uint16Store(output_narrow_range));
}

py::array_t<float> yuv10_to_rgb_float(py::array_t<uint8_t> yuv_array, int width, int height,
                                      DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                      bool input_narrow_range = true, int row_bytes = -1) {
    return yCbCr422ToRgb<float>(yuv_array, width, height, matrix, input_narrow_range, row_bytes,
                                YCbCr422Layout::V210, storeFloat);
}

py::dict unpack_v210(py::array_t<uint8_t> yuv_array, int width, int height, int row_bytes = -1) {
    auto buf = yuv_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D v210 format");
    }

    if (row_bytes < 0) {
        row_bytes = ((width + 47) / 48) * 128;
    }

    long expected_size = (long)row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for v210 format");
    }

    auto y_array = py::array_t<uint16_t>({height, width});
    auto cb_array = py::array_t<uint16_t>({height, width});
    auto cr_array = py::array_t<uint16_t>({height, width});

    auto y_buf = y_array.request();
    auto cb_buf = cb_array.request();
    auto cr_buf = cr_array.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint16_t* y_dst = static_cast<uint16_t*>(y_buf.ptr);
    uint16_t* cb_dst = static_cast<uint16_t*>(cb_buf.ptr);
    uint16_t* cr_dst = static_cast<uint16_t*>(cr_buf.ptr);

    for (int y = 0; y < height; y++) {
        const uint32_t* row_src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);
        for (int x = 0; x < width; x += 6) {
            int groupIndex = (x / 6) * 4;
            const uint32_t* group = row_src + groupIndex;

            uint32_t d0 = group[0];
            uint32_t d1 = group[1];
            uint32_t d2 = group[2];
            uint32_t d3 = group[3];

            for (int i = 0; i < 6 && (x + i) < width; i++) {
                uint16_t y_val, cb_val, cr_val;

                switch (i) {
                    case 0:
                        y_val = (d0 >> 10) & 0x3FF;
                        cb_val = d0 & 0x3FF;
                        cr_val = (d0 >> 20) & 0x3FF;
                        break;
                    case 1:
                        y_val = d1 & 0x3FF;
                        cb_val = d0 & 0x3FF;
                        cr_val = (d0 >> 20) & 0x3FF;
                        break;
                    case 2:
                        y_val = (d1 >> 20) & 0x3FF;
                        cb_val = (d1 >> 10) & 0x3FF;
                        cr_val = d2 & 0x3FF;
                        break;
                    case 3:
                        y_val = (d2 >> 10) & 0x3FF;
                        cb_val = (d1 >> 10) & 0x3FF;
                        cr_val = d2 & 0x3FF;
                        break;
                    case 4:
                        y_val = d3 & 0x3FF;
                        cb_val = (d2 >> 20) & 0x3FF;
                        cr_val = (d3 >> 10) & 0x3FF;
                        break;
                    case 5:
                        y_val = (d3 >> 20) & 0x3FF;
                        cb_val = (d2 >> 20) & 0x3FF;
                        cr_val = (d3 >> 10) & 0x3FF;
                        break;
                }

                int pixel_idx = y * width + x + i;
                y_dst[pixel_idx] = y_val;
                cb_dst[pixel_idx] = cb_val;
                cr_dst[pixel_idx] = cr_val;
            }
        }
    }

    py::dict result;
    result["y"] = y_array;
    result["cb"] = cb_array;
    result["cr"] = cr_array;
    return result;
}

py::array_t<uint16_t> yuv8_to_rgb_uint16(py::array_t<uint8_t> yuv_array, int width, int height,
                                          DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                          bool input_narrow_range = true, bool output_narrow_range = false,
                                          int row_bytes = -1) {
    return yCbCr422ToRgb<uint16_t>(yuv_array, width, height, matrix, input_narrow_range, row_bytes,
                                   YCbCr422Layout::TwoVuy, uint16Store(output_narrow_range));
}

py::array_t<float> yuv8_to_rgb_float(py::array_t<uint8_t> yuv_array, int width, int height,
                                     DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                     bool input_narrow_range = true, int row_bytes = -1) {
    return yCbCr422ToRgb<float>(yuv_array, width, height, matrix, input_narrow_range, row_bytes,
                                YCbCr422Layout::TwoVuy, storeFloat);
}

py::array_t<uint8_t> rgb_uint8_to_yuv8(py::array_t<uint8_t> rgb_array, int width, int height,
                                       DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                       bool input_narrow_range = false, bool output_narrow_range = true,
                                       ChromaFilter chroma_filter = ChromaFilter::Triangle) {
    return rgbToYCbCr422(rgb_array, width, height, matrix, output_narrow_range, chroma_filter,
                         YCbCr422Layout::TwoVuy, uint8Normalizer(input_narrow_range));
}

py::array_t<uint8_t> rgb_uint16_to_yuv8(py::array_t<uint16_t> rgb_array, int width, int height,
                                        DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                        bool input_narrow_range = false, bool output_narrow_range = true,
                                        ChromaFilter chroma_filter = ChromaFilter::Triangle) {
    return rgbToYCbCr422(rgb_array, width, height, matrix, output_narrow_range, chroma_filter,
                         YCbCr422Layout::TwoVuy, uint16Normalizer(input_narrow_range));
}

py::array_t<uint8_t> rgb_float_to_yuv8(py::array_t<float> rgb_array, int width, int height,
                                       DeckLinkOutput::Matrix matrix = DeckLinkOutput::Matrix::Rec709,
                                       bool output_narrow_range = true,
                                       ChromaFilter chroma_filter = ChromaFilter::Triangle) {
    return rgbToYCbCr422(rgb_array, width, height, matrix, output_narrow_range, chroma_filter,
                         YCbCr422Layout::TwoVuy, normalizeFloat);
}

py::dict unpack_2vuy(py::array_t<uint8_t> yuv_array, int width, int height, int row_bytes = -1) {
    auto buf = yuv_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D 2vuy format");
    }

    if (row_bytes < 0) {
        row_bytes = width * 2;
    }

    long expected_size = (long)row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for 2vuy format");
    }

    auto y_array = py::array_t<uint8_t>({height, width});
    auto cb_array = py::array_t<uint8_t>({height, width});
    auto cr_array = py::array_t<uint8_t>({height, width});

    auto y_buf = y_array.request();
    auto cb_buf = cb_array.request();
    auto cr_buf = cr_array.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint8_t* y_dst = static_cast<uint8_t*>(y_buf.ptr);
    uint8_t* cb_dst = static_cast<uint8_t*>(cb_buf.ptr);
    uint8_t* cr_dst = static_cast<uint8_t*>(cr_buf.ptr);

    for (int y = 0; y < height; y++) {
        const uint8_t* src = src_base + y * row_bytes;
        for (int x = 0; x < width; x += 2) {
            int src_idx = x * 2;

            uint8_t u_val = src[src_idx];
            uint8_t y0_val = src[src_idx + 1];
            uint8_t v_val = src[src_idx + 2];
            uint8_t y1_val = src[src_idx + 3];

            int pixel0_idx = y * width + x;
            y_dst[pixel0_idx] = y0_val;
            cb_dst[pixel0_idx] = u_val;
            cr_dst[pixel0_idx] = v_val;

            if (x + 1 < width) {
                int pixel1_idx = y * width + x + 1;
                y_dst[pixel1_idx] = y1_val;
                cb_dst[pixel1_idx] = u_val;
                cr_dst[pixel1_idx] = v_val;
            }
        }
    }

    py::dict result;
    result["y"] = y_array;
    result["cb"] = cb_array;
    result["cr"] = cr_array;
    return result;
}

// RGB10 unpacking functions
py::array_t<uint16_t> rgb10_to_uint16(py::array_t<uint8_t> rgb_array, int width, int height,
                                       bool input_narrow_range = true, bool output_narrow_range = false, int row_bytes = -1) {
    auto buf = rgb_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D RGB10 format");
    }

    // Calculate row bytes if not provided (for backwards compatibility)
    if (row_bytes < 0) {
        row_bytes = width * 4;
    }

    long expected_size = row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for RGB10 format");
    }

    auto result = py::array_t<uint16_t>({height, width, 3});
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint16_t* dst = static_cast<uint16_t*>(res_buf.ptr);

    // Range constants (hoisted out of the per-pixel loop).
    // Input is 10-bit; output is 16-bit. Narrow 16-bit is the 10-bit narrow
    // range scaled up by 64, so 64<<6 .. 940<<6 = 4096 .. 60160.
    double in_min   = input_narrow_range  ? 64.0   : 0.0;              // 10-bit narrow black
    double in_range = input_narrow_range  ? 876.0  : 1023.0;           // 10-bit narrow / full range
    double out_min   = output_narrow_range ? 64.0 * 64.0  : 0.0;       // 4096 or 0
    double out_range = output_narrow_range ? 876.0 * 64.0 : 65535.0;   // 56064 or 65535

    bool use_bitshift     = ( input_narrow_range &&  output_narrow_range);
    bool use_bitreplicate = (!input_narrow_range && !output_narrow_range);

    for (int y = 0; y < height; y++) {
        const uint32_t* src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);
        for (int x = 0; x < width; x++) {
            uint32_t word = src[x];

            // Unpack: R bits 22-31, G bits 12-21, B bits 2-11
            uint16_t r10 = (word >> 22) & 0x3FF;
            uint16_t g10 = (word >> 12) & 0x3FF;
            uint16_t b10 = (word >> 2) & 0x3FF;

            int pixel_idx = (y * width + x) * 3;

            if (use_bitshift) {
                // Both narrow: 10-bit narrow -> 16-bit narrow by shifting up 6 bits (exact inverse of packing)
                dst[pixel_idx]     = r10 << 6;
                dst[pixel_idx + 1] = g10 << 6;
                dst[pixel_idx + 2] = b10 << 6;
            } else if (use_bitreplicate) {
                // Both full: 10-bit full -> 16-bit full by bit-replication of
                // the top 6 bits into the bottom 6. Maps 1023 -> 65535 exactly,
                // bounded in [0, 65535] by construction so no clamp needed.
                dst[pixel_idx]     = (r10 << 6) | (r10 >> 4);
                dst[pixel_idx + 1] = (g10 << 6) | (g10 >> 4);
                dst[pixel_idx + 2] = (b10 << 6) | (b10 >> 4);
            } else {
                // Cross-range: normalise input to 0..1, scale to output range.
                // Allow super-whites, clamp after scaling to prevent uint16_t overflow.
                double rf = (r10 - in_min) / in_range;
                double gf = (g10 - in_min) / in_range;
                double bf = (b10 - in_min) / in_range;

                dst[pixel_idx]     = static_cast<uint16_t>(std::max(0.0, std::min(65535.0, rf * out_range + out_min)));
                dst[pixel_idx + 1] = static_cast<uint16_t>(std::max(0.0, std::min(65535.0, gf * out_range + out_min)));
                dst[pixel_idx + 2] = static_cast<uint16_t>(std::max(0.0, std::min(65535.0, bf * out_range + out_min)));
            }
        }
    }

    return result;
}

py::array_t<float> rgb10_to_float(py::array_t<uint8_t> rgb_array, int width, int height,
                                    bool input_narrow_range = true, int row_bytes = -1) {
    auto buf = rgb_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D RGB10 format");
    }

    // Calculate row bytes if not provided (for backwards compatibility)
    if (row_bytes < 0) {
        row_bytes = width * 4;
    }

    long expected_size = row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for RGB10 format");
    }

    auto result = py::array_t<float>({height, width, 3});
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    float* dst = static_cast<float*>(res_buf.ptr);

    // Input range constants. Output is always 0..1 full-range float.
    double in_min   = input_narrow_range ? 64.0  : 0.0;
    double in_range = input_narrow_range ? 876.0 : 1023.0;

    for (int y = 0; y < height; y++) {
        const uint32_t* src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);
        for (int x = 0; x < width; x++) {
            uint32_t word = src[x];

            // Unpack: R bits 22-31, G bits 12-21, B bits 2-11
            uint16_t r10 = (word >> 22) & 0x3FF;
            uint16_t g10 = (word >> 12) & 0x3FF;
            uint16_t b10 = (word >> 2) & 0x3FF;

            // Normalise 10-bit to 0..1 (allow super-whites > 1.0 to pass through)
            double rf = (r10 - in_min) / in_range;
            double gf = (g10 - in_min) / in_range;
            double bf = (b10 - in_min) / in_range;

            int pixel_idx = (y * width + x) * 3;
            dst[pixel_idx]     = static_cast<float>(rf);
            dst[pixel_idx + 1] = static_cast<float>(gf);
            dst[pixel_idx + 2] = static_cast<float>(bf);
        }
    }

    return result;
}

py::dict unpack_rgb10(py::array_t<uint8_t> rgb_array, int width, int height, int row_bytes = -1) {
    auto buf = rgb_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D RGB10 format");
    }

    if (row_bytes < 0) {
        row_bytes = width * 4;
    }

    long expected_size = (long)row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for RGB10 format");
    }

    auto r_array = py::array_t<uint16_t>({height, width});
    auto g_array = py::array_t<uint16_t>({height, width});
    auto b_array = py::array_t<uint16_t>({height, width});

    auto r_buf = r_array.request();
    auto g_buf = g_array.request();
    auto b_buf = b_array.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint16_t* r_dst = static_cast<uint16_t*>(r_buf.ptr);
    uint16_t* g_dst = static_cast<uint16_t*>(g_buf.ptr);
    uint16_t* b_dst = static_cast<uint16_t*>(b_buf.ptr);

    for (int y = 0; y < height; y++) {
        const uint32_t* src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);
        for (int x = 0; x < width; x++) {
            uint32_t word = src[x];
            int pixel_idx = y * width + x;

            // Unpack: R bits 22-31, G bits 12-21, B bits 2-11
            r_dst[pixel_idx] = (word >> 22) & 0x3FF;
            g_dst[pixel_idx] = (word >> 12) & 0x3FF;
            b_dst[pixel_idx] = (word >> 2) & 0x3FF;
        }
    }

    py::dict result;
    result["r"] = r_array;
    result["g"] = g_array;
    result["b"] = b_array;
    return result;
}

// RGB12 unpacking functions
py::array_t<uint16_t> rgb12_to_uint16(py::array_t<uint8_t> rgb_array, int width, int height,
                                       bool input_narrow_range = false, bool output_narrow_range = false, int row_bytes = -1) {
    auto buf = rgb_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D RGB12 format");
    }

    // Calculate row bytes if not provided (for backwards compatibility)
    if (row_bytes < 0) {
        row_bytes = ((width + 7) / 8) * 36;
    }

    long expected_size = row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for RGB12 format");
    }

    auto result = py::array_t<uint16_t>({height, width, 3});
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint16_t* dst = static_cast<uint16_t*>(res_buf.ptr);

    // Range constants (hoisted out of the per-pixel loop).
    // Input is 12-bit; output is 16-bit. Narrow 16-bit is the 12-bit narrow
    // range scaled up by 16, so 256<<4 .. 3760<<4 = 4096 .. 60160.
    double in_min   = input_narrow_range  ? 256.0  : 0.0;              // 12-bit narrow black
    double in_range = input_narrow_range  ? 3504.0 : 4095.0;           // 12-bit narrow / full range
    double out_min   = output_narrow_range ? 256.0 * 16.0  : 0.0;      // 4096 or 0
    double out_range = output_narrow_range ? 3504.0 * 16.0 : 65535.0;  // 56064 or 65535

    bool use_bitshift     = ( input_narrow_range &&  output_narrow_range);
    bool use_bitreplicate = (!input_narrow_range && !output_narrow_range);

    for (int y = 0; y < height; y++) {
        const uint32_t* row_src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);

        for (int x = 0; x < width; x += 8) {
            int group_idx = x / 8;
            const uint32_t* group = row_src + (group_idx * 9);

            uint16_t r[8], g[8], b[8];

            // Unpack 8 pixels from 9 DWORDs (reverse of packing)
            r[0] = group[0] & 0xFFF;
            g[0] = (group[0] >> 12) & 0xFFF;
            b[0] = ((group[0] >> 24) & 0xFF) | ((group[1] & 0xF) << 8);

            r[1] = (group[1] >> 4) & 0xFFF;
            g[1] = (group[1] >> 16) & 0xFFF;
            b[1] = ((group[1] >> 28) & 0xF) | ((group[2] & 0xFF) << 4);

            r[2] = (group[2] >> 8) & 0xFFF;
            g[2] = (group[2] >> 20) & 0xFFF;
            b[2] = group[3] & 0xFFF;

            r[3] = (group[3] >> 12) & 0xFFF;
            g[3] = ((group[3] >> 24) & 0xFF) | ((group[4] & 0xF) << 8);
            b[3] = (group[4] >> 4) & 0xFFF;

            r[4] = (group[4] >> 16) & 0xFFF;
            g[4] = ((group[4] >> 28) & 0xF) | ((group[5] & 0xFF) << 4);
            b[4] = (group[5] >> 8) & 0xFFF;

            r[5] = (group[5] >> 20) & 0xFFF;
            g[5] = group[6] & 0xFFF;
            b[5] = (group[6] >> 12) & 0xFFF;

            r[6] = ((group[6] >> 24) & 0xFF) | ((group[7] & 0xF) << 8);
            g[6] = (group[7] >> 4) & 0xFFF;
            b[6] = (group[7] >> 16) & 0xFFF;

            r[7] = ((group[7] >> 28) & 0xF) | ((group[8] & 0xFF) << 4);
            g[7] = (group[8] >> 8) & 0xFFF;
            b[7] = (group[8] >> 20) & 0xFFF;

            for (int i = 0; i < 8 && (x + i) < width; i++) {
                int pixel_idx = (y * width + x + i) * 3;

                if (use_bitshift) {
                    // Both narrow: 12-bit narrow -> 16-bit narrow by shifting up 4 bits (exact inverse of packing)
                    dst[pixel_idx]     = r[i] << 4;
                    dst[pixel_idx + 1] = g[i] << 4;
                    dst[pixel_idx + 2] = b[i] << 4;
                } else if (use_bitreplicate) {
                    // Both full: 12-bit full -> 16-bit full by bit-replication of
                    // the top 4 bits into the bottom 4. Maps 4095 -> 65535 exactly,
                    // bounded in [0, 65535] by construction so no clamp needed.
                    dst[pixel_idx]     = (r[i] << 4) | (r[i] >> 8);
                    dst[pixel_idx + 1] = (g[i] << 4) | (g[i] >> 8);
                    dst[pixel_idx + 2] = (b[i] << 4) | (b[i] >> 8);
                } else {
                    // Cross-range: normalise input to 0..1, scale to output range.
                    // Allow super-whites, clamp after scaling to prevent uint16_t overflow.
                    double rf = (r[i] - in_min) / in_range;
                    double gf = (g[i] - in_min) / in_range;
                    double bf = (b[i] - in_min) / in_range;

                    dst[pixel_idx]     = static_cast<uint16_t>(std::max(0.0, std::min(65535.0, rf * out_range + out_min)));
                    dst[pixel_idx + 1] = static_cast<uint16_t>(std::max(0.0, std::min(65535.0, gf * out_range + out_min)));
                    dst[pixel_idx + 2] = static_cast<uint16_t>(std::max(0.0, std::min(65535.0, bf * out_range + out_min)));
                }
            }
        }
    }

    return result;
}

py::array_t<float> rgb12_to_float(py::array_t<uint8_t> rgb_array, int width, int height,
                                    bool input_narrow_range = false, int row_bytes = -1) {
    auto buf = rgb_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D RGB12 format");
    }

    // Calculate row bytes if not provided (for backwards compatibility)
    if (row_bytes < 0) {
        row_bytes = ((width + 7) / 8) * 36;
    }

    long expected_size = row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for RGB12 format");
    }

    auto result = py::array_t<float>({height, width, 3});
    auto res_buf = result.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    float* dst = static_cast<float*>(res_buf.ptr);

    // Input range constants. Output is always 0..1 full-range float.
    double in_min   = input_narrow_range ? 256.0  : 0.0;
    double in_range = input_narrow_range ? 3504.0 : 4095.0;

    for (int y = 0; y < height; y++) {
        const uint32_t* row_src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);

        for (int x = 0; x < width; x += 8) {
            int group_idx = x / 8;
            const uint32_t* group = row_src + (group_idx * 9);

            uint16_t r[8], g[8], b[8];

            // Unpack 8 pixels from 9 DWORDs
            r[0] = group[0] & 0xFFF;
            g[0] = (group[0] >> 12) & 0xFFF;
            b[0] = ((group[0] >> 24) & 0xFF) | ((group[1] & 0xF) << 8);

            r[1] = (group[1] >> 4) & 0xFFF;
            g[1] = (group[1] >> 16) & 0xFFF;
            b[1] = ((group[1] >> 28) & 0xF) | ((group[2] & 0xFF) << 4);

            r[2] = (group[2] >> 8) & 0xFFF;
            g[2] = (group[2] >> 20) & 0xFFF;
            b[2] = group[3] & 0xFFF;

            r[3] = (group[3] >> 12) & 0xFFF;
            g[3] = ((group[3] >> 24) & 0xFF) | ((group[4] & 0xF) << 8);
            b[3] = (group[4] >> 4) & 0xFFF;

            r[4] = (group[4] >> 16) & 0xFFF;
            g[4] = ((group[4] >> 28) & 0xF) | ((group[5] & 0xFF) << 4);
            b[4] = (group[5] >> 8) & 0xFFF;

            r[5] = (group[5] >> 20) & 0xFFF;
            g[5] = group[6] & 0xFFF;
            b[5] = (group[6] >> 12) & 0xFFF;

            r[6] = ((group[6] >> 24) & 0xFF) | ((group[7] & 0xF) << 8);
            g[6] = (group[7] >> 4) & 0xFFF;
            b[6] = (group[7] >> 16) & 0xFFF;

            r[7] = ((group[7] >> 28) & 0xF) | ((group[8] & 0xFF) << 4);
            g[7] = (group[8] >> 8) & 0xFFF;
            b[7] = (group[8] >> 20) & 0xFFF;

            for (int i = 0; i < 8 && (x + i) < width; i++) {
                // Normalise 12-bit to 0..1 (allow super-whites > 1.0 to pass through)
                double rf = (r[i] - in_min) / in_range;
                double gf = (g[i] - in_min) / in_range;
                double bf = (b[i] - in_min) / in_range;

                int pixel_idx = (y * width + x + i) * 3;
                dst[pixel_idx]     = static_cast<float>(rf);
                dst[pixel_idx + 1] = static_cast<float>(gf);
                dst[pixel_idx + 2] = static_cast<float>(bf);
            }
        }
    }

    return result;
}

py::dict unpack_rgb12(py::array_t<uint8_t> rgb_array, int width, int height, int row_bytes = -1) {
    auto buf = rgb_array.request();

    if (buf.ndim != 1) {
        throw std::runtime_error("Input array must be 1D RGB12 format");
    }

    if (row_bytes < 0) {
        row_bytes = ((width + 7) / 8) * 36;
    }

    long expected_size = (long)row_bytes * height;
    if (buf.size < expected_size) {
        throw std::runtime_error("Input array size too small for RGB12 format");
    }

    auto r_array = py::array_t<uint16_t>({height, width});
    auto g_array = py::array_t<uint16_t>({height, width});
    auto b_array = py::array_t<uint16_t>({height, width});

    auto r_buf = r_array.request();
    auto g_buf = g_array.request();
    auto b_buf = b_array.request();

    const uint8_t* src_base = static_cast<const uint8_t*>(buf.ptr);
    uint16_t* r_dst = static_cast<uint16_t*>(r_buf.ptr);
    uint16_t* g_dst = static_cast<uint16_t*>(g_buf.ptr);
    uint16_t* b_dst = static_cast<uint16_t*>(b_buf.ptr);

    for (int y = 0; y < height; y++) {
        const uint32_t* row_src = reinterpret_cast<const uint32_t*>(src_base + y * row_bytes);

        for (int x = 0; x < width; x += 8) {
            int group_idx = x / 8;
            const uint32_t* group = row_src + (group_idx * 9);

            uint16_t r[8], g[8], b[8];

            // Unpack 8 pixels from 9 DWORDs
            r[0] = group[0] & 0xFFF;
            g[0] = (group[0] >> 12) & 0xFFF;
            b[0] = ((group[0] >> 24) & 0xFF) | ((group[1] & 0xF) << 8);

            r[1] = (group[1] >> 4) & 0xFFF;
            g[1] = (group[1] >> 16) & 0xFFF;
            b[1] = ((group[1] >> 28) & 0xF) | ((group[2] & 0xFF) << 4);

            r[2] = (group[2] >> 8) & 0xFFF;
            g[2] = (group[2] >> 20) & 0xFFF;
            b[2] = group[3] & 0xFFF;

            r[3] = (group[3] >> 12) & 0xFFF;
            g[3] = ((group[3] >> 24) & 0xFF) | ((group[4] & 0xF) << 8);
            b[3] = (group[4] >> 4) & 0xFFF;

            r[4] = (group[4] >> 16) & 0xFFF;
            g[4] = ((group[4] >> 28) & 0xF) | ((group[5] & 0xFF) << 4);
            b[4] = (group[5] >> 8) & 0xFFF;

            r[5] = (group[5] >> 20) & 0xFFF;
            g[5] = group[6] & 0xFFF;
            b[5] = (group[6] >> 12) & 0xFFF;

            r[6] = ((group[6] >> 24) & 0xFF) | ((group[7] & 0xF) << 8);
            g[6] = (group[7] >> 4) & 0xFFF;
            b[6] = (group[7] >> 16) & 0xFFF;

            r[7] = ((group[7] >> 28) & 0xF) | ((group[8] & 0xFF) << 4);
            g[7] = (group[8] >> 8) & 0xFFF;
            b[7] = (group[8] >> 20) & 0xFFF;

            for (int i = 0; i < 8 && (x + i) < width; i++) {
                int pixel_idx = y * width + x + i;
                r_dst[pixel_idx] = r[i];
                g_dst[pixel_idx] = g[i];
                b_dst[pixel_idx] = b[i];
            }
        }
    }

    py::dict result;
    result["r"] = r_array;
    result["g"] = g_array;
    result["b"] = b_array;
    return result;
}

PYBIND11_MODULE(_decklink, m) {
    m.doc() = "Antler IO DeckLink backend: Python bindings for Blackmagic Design DeckLink video I/O";

    // Enums
    py::enum_<DeckLinkOutput::PixelFormat>(m, "PixelFormat")
        .value("BGRA", DeckLinkOutput::PixelFormat::Format8BitBGRA)
        .value("YUV8", DeckLinkOutput::PixelFormat::Format8BitYUV)
        .value("YUV10", DeckLinkOutput::PixelFormat::Format10BitYUV)
        .value("RGB10", DeckLinkOutput::PixelFormat::Format10BitRGB)
        .value("RGB12", DeckLinkOutput::PixelFormat::Format12BitRGB);

    py::enum_<DeckLinkOutput::DisplayMode>(m, "DisplayMode")
        // SD Modes
        .value("NTSC", DeckLinkOutput::DisplayMode::NTSC)
        .value("NTSC2398", DeckLinkOutput::DisplayMode::NTSC2398)
        .value("PAL", DeckLinkOutput::DisplayMode::PAL)
        .value("NTSCp", DeckLinkOutput::DisplayMode::NTSCp)
        .value("PALp", DeckLinkOutput::DisplayMode::PALp)

        // HD 1080 Progressive
        .value("HD1080p2398", DeckLinkOutput::DisplayMode::HD1080p2398)
        .value("HD1080p24", DeckLinkOutput::DisplayMode::HD1080p24)
        .value("HD1080p25", DeckLinkOutput::DisplayMode::HD1080p25)
        .value("HD1080p2997", DeckLinkOutput::DisplayMode::HD1080p2997)
        .value("HD1080p30", DeckLinkOutput::DisplayMode::HD1080p30)
        .value("HD1080p4795", DeckLinkOutput::DisplayMode::HD1080p4795)
        .value("HD1080p48", DeckLinkOutput::DisplayMode::HD1080p48)
        .value("HD1080p50", DeckLinkOutput::DisplayMode::HD1080p50)
        .value("HD1080p5994", DeckLinkOutput::DisplayMode::HD1080p5994)
        .value("HD1080p60", DeckLinkOutput::DisplayMode::HD1080p60)
        .value("HD1080p9590", DeckLinkOutput::DisplayMode::HD1080p9590)
        .value("HD1080p96", DeckLinkOutput::DisplayMode::HD1080p96)
        .value("HD1080p100", DeckLinkOutput::DisplayMode::HD1080p100)
        .value("HD1080p11988", DeckLinkOutput::DisplayMode::HD1080p11988)
        .value("HD1080p120", DeckLinkOutput::DisplayMode::HD1080p120)

        // HD 1080 Interlaced
        .value("HD1080i50", DeckLinkOutput::DisplayMode::HD1080i50)
        .value("HD1080i5994", DeckLinkOutput::DisplayMode::HD1080i5994)
        .value("HD1080i60", DeckLinkOutput::DisplayMode::HD1080i60)

        // HD 720
        .value("HD720p50", DeckLinkOutput::DisplayMode::HD720p50)
        .value("HD720p5994", DeckLinkOutput::DisplayMode::HD720p5994)
        .value("HD720p60", DeckLinkOutput::DisplayMode::HD720p60)

        // 2K
        .value("Mode2k2398", DeckLinkOutput::DisplayMode::Mode2k2398)
        .value("Mode2k24", DeckLinkOutput::DisplayMode::Mode2k24)
        .value("Mode2k25", DeckLinkOutput::DisplayMode::Mode2k25)

        // 2K DCI
        .value("Mode2kDCI2398", DeckLinkOutput::DisplayMode::Mode2kDCI2398)
        .value("Mode2kDCI24", DeckLinkOutput::DisplayMode::Mode2kDCI24)
        .value("Mode2kDCI25", DeckLinkOutput::DisplayMode::Mode2kDCI25)
        .value("Mode2kDCI2997", DeckLinkOutput::DisplayMode::Mode2kDCI2997)
        .value("Mode2kDCI30", DeckLinkOutput::DisplayMode::Mode2kDCI30)
        .value("Mode2kDCI4795", DeckLinkOutput::DisplayMode::Mode2kDCI4795)
        .value("Mode2kDCI48", DeckLinkOutput::DisplayMode::Mode2kDCI48)
        .value("Mode2kDCI50", DeckLinkOutput::DisplayMode::Mode2kDCI50)
        .value("Mode2kDCI5994", DeckLinkOutput::DisplayMode::Mode2kDCI5994)
        .value("Mode2kDCI60", DeckLinkOutput::DisplayMode::Mode2kDCI60)
        .value("Mode2kDCI9590", DeckLinkOutput::DisplayMode::Mode2kDCI9590)
        .value("Mode2kDCI96", DeckLinkOutput::DisplayMode::Mode2kDCI96)
        .value("Mode2kDCI100", DeckLinkOutput::DisplayMode::Mode2kDCI100)
        .value("Mode2kDCI11988", DeckLinkOutput::DisplayMode::Mode2kDCI11988)
        .value("Mode2kDCI120", DeckLinkOutput::DisplayMode::Mode2kDCI120)

        // 4K UHD
        .value("Mode4K2160p2398", DeckLinkOutput::DisplayMode::Mode4K2160p2398)
        .value("Mode4K2160p24", DeckLinkOutput::DisplayMode::Mode4K2160p24)
        .value("Mode4K2160p25", DeckLinkOutput::DisplayMode::Mode4K2160p25)
        .value("Mode4K2160p2997", DeckLinkOutput::DisplayMode::Mode4K2160p2997)
        .value("Mode4K2160p30", DeckLinkOutput::DisplayMode::Mode4K2160p30)
        .value("Mode4K2160p4795", DeckLinkOutput::DisplayMode::Mode4K2160p4795)
        .value("Mode4K2160p48", DeckLinkOutput::DisplayMode::Mode4K2160p48)
        .value("Mode4K2160p50", DeckLinkOutput::DisplayMode::Mode4K2160p50)
        .value("Mode4K2160p5994", DeckLinkOutput::DisplayMode::Mode4K2160p5994)
        .value("Mode4K2160p60", DeckLinkOutput::DisplayMode::Mode4K2160p60)
        .value("Mode4K2160p9590", DeckLinkOutput::DisplayMode::Mode4K2160p9590)
        .value("Mode4K2160p96", DeckLinkOutput::DisplayMode::Mode4K2160p96)
        .value("Mode4K2160p100", DeckLinkOutput::DisplayMode::Mode4K2160p100)
        .value("Mode4K2160p11988", DeckLinkOutput::DisplayMode::Mode4K2160p11988)
        .value("Mode4K2160p120", DeckLinkOutput::DisplayMode::Mode4K2160p120)

        // 4K DCI
        .value("Mode4kDCI2398", DeckLinkOutput::DisplayMode::Mode4kDCI2398)
        .value("Mode4kDCI24", DeckLinkOutput::DisplayMode::Mode4kDCI24)
        .value("Mode4kDCI25", DeckLinkOutput::DisplayMode::Mode4kDCI25)
        .value("Mode4kDCI2997", DeckLinkOutput::DisplayMode::Mode4kDCI2997)
        .value("Mode4kDCI30", DeckLinkOutput::DisplayMode::Mode4kDCI30)
        .value("Mode4kDCI4795", DeckLinkOutput::DisplayMode::Mode4kDCI4795)
        .value("Mode4kDCI48", DeckLinkOutput::DisplayMode::Mode4kDCI48)
        .value("Mode4kDCI50", DeckLinkOutput::DisplayMode::Mode4kDCI50)
        .value("Mode4kDCI5994", DeckLinkOutput::DisplayMode::Mode4kDCI5994)
        .value("Mode4kDCI60", DeckLinkOutput::DisplayMode::Mode4kDCI60)
        .value("Mode4kDCI9590", DeckLinkOutput::DisplayMode::Mode4kDCI9590)
        .value("Mode4kDCI96", DeckLinkOutput::DisplayMode::Mode4kDCI96)
        .value("Mode4kDCI100", DeckLinkOutput::DisplayMode::Mode4kDCI100)
        .value("Mode4kDCI11988", DeckLinkOutput::DisplayMode::Mode4kDCI11988)
        .value("Mode4kDCI120", DeckLinkOutput::DisplayMode::Mode4kDCI120)

        // 8K UHD
        .value("Mode8K4320p2398", DeckLinkOutput::DisplayMode::Mode8K4320p2398)
        .value("Mode8K4320p24", DeckLinkOutput::DisplayMode::Mode8K4320p24)
        .value("Mode8K4320p25", DeckLinkOutput::DisplayMode::Mode8K4320p25)
        .value("Mode8K4320p2997", DeckLinkOutput::DisplayMode::Mode8K4320p2997)
        .value("Mode8K4320p30", DeckLinkOutput::DisplayMode::Mode8K4320p30)
        .value("Mode8K4320p4795", DeckLinkOutput::DisplayMode::Mode8K4320p4795)
        .value("Mode8K4320p48", DeckLinkOutput::DisplayMode::Mode8K4320p48)
        .value("Mode8K4320p50", DeckLinkOutput::DisplayMode::Mode8K4320p50)
        .value("Mode8K4320p5994", DeckLinkOutput::DisplayMode::Mode8K4320p5994)
        .value("Mode8K4320p60", DeckLinkOutput::DisplayMode::Mode8K4320p60)

        // 8K DCI
        .value("Mode8kDCI2398", DeckLinkOutput::DisplayMode::Mode8kDCI2398)
        .value("Mode8kDCI24", DeckLinkOutput::DisplayMode::Mode8kDCI24)
        .value("Mode8kDCI25", DeckLinkOutput::DisplayMode::Mode8kDCI25)
        .value("Mode8kDCI2997", DeckLinkOutput::DisplayMode::Mode8kDCI2997)
        .value("Mode8kDCI30", DeckLinkOutput::DisplayMode::Mode8kDCI30)
        .value("Mode8kDCI4795", DeckLinkOutput::DisplayMode::Mode8kDCI4795)
        .value("Mode8kDCI48", DeckLinkOutput::DisplayMode::Mode8kDCI48)
        .value("Mode8kDCI50", DeckLinkOutput::DisplayMode::Mode8kDCI50)
        .value("Mode8kDCI5994", DeckLinkOutput::DisplayMode::Mode8kDCI5994)
        .value("Mode8kDCI60", DeckLinkOutput::DisplayMode::Mode8kDCI60)

        // PC Modes
        .value("Mode640x480p60", DeckLinkOutput::DisplayMode::Mode640x480p60)
        .value("Mode800x600p60", DeckLinkOutput::DisplayMode::Mode800x600p60)
        .value("Mode1440x900p50", DeckLinkOutput::DisplayMode::Mode1440x900p50)
        .value("Mode1440x900p60", DeckLinkOutput::DisplayMode::Mode1440x900p60)
        .value("Mode1440x1080p50", DeckLinkOutput::DisplayMode::Mode1440x1080p50)
        .value("Mode1440x1080p60", DeckLinkOutput::DisplayMode::Mode1440x1080p60)
        .value("Mode1600x1200p50", DeckLinkOutput::DisplayMode::Mode1600x1200p50)
        .value("Mode1600x1200p60", DeckLinkOutput::DisplayMode::Mode1600x1200p60)
        .value("Mode1920x1200p50", DeckLinkOutput::DisplayMode::Mode1920x1200p50)
        .value("Mode1920x1200p60", DeckLinkOutput::DisplayMode::Mode1920x1200p60)
        .value("Mode1920x1440p50", DeckLinkOutput::DisplayMode::Mode1920x1440p50)
        .value("Mode1920x1440p60", DeckLinkOutput::DisplayMode::Mode1920x1440p60)
        .value("Mode2560x1440p50", DeckLinkOutput::DisplayMode::Mode2560x1440p50)
        .value("Mode2560x1440p60", DeckLinkOutput::DisplayMode::Mode2560x1440p60)
        .value("Mode2560x1600p50", DeckLinkOutput::DisplayMode::Mode2560x1600p50)
        .value("Mode2560x1600p60", DeckLinkOutput::DisplayMode::Mode2560x1600p60);

    py::enum_<DeckLinkOutput::Matrix>(m, "Matrix")
        .value("Rec601", DeckLinkOutput::Matrix::Rec601)
        .value("Rec709", DeckLinkOutput::Matrix::Rec709)
        .value("Rec2020", DeckLinkOutput::Matrix::Rec2020);

    py::enum_<DeckLinkOutput::Gamut>(m, "Gamut")
        .value("Rec601", DeckLinkOutput::Gamut::Rec601)
        .value("Rec709", DeckLinkOutput::Gamut::Rec709)
        .value("Rec2020", DeckLinkOutput::Gamut::Rec2020);

    py::enum_<DeckLinkOutput::Eotf>(m, "Eotf")
        .value("SDR", DeckLinkOutput::Eotf::SDR)
        .value("HDR_Traditional", DeckLinkOutput::Eotf::HDR_Traditional)
        .value("PQ", DeckLinkOutput::Eotf::PQ)
        .value("HLG", DeckLinkOutput::Eotf::HLG);

    py::enum_<ChromaFilter>(m, "ChromaFilter")
        .value("Box", ChromaFilter::Box)
        .value("Triangle", ChromaFilter::Triangle)
        .value("LeGall53", ChromaFilter::LeGall53)
        .value("Point", ChromaFilter::Point);

    py::enum_<DeckLinkInput::InputConnection>(m, "InputConnection")
        .value("SDI", DeckLinkInput::InputConnection::SDI)
        .value("HDMI", DeckLinkInput::InputConnection::HDMI)
        .value("OpticalSDI", DeckLinkInput::InputConnection::OpticalSDI)
        .value("Component", DeckLinkInput::InputConnection::Component)
        .value("Composite", DeckLinkInput::InputConnection::Composite)
        .value("SVideo", DeckLinkInput::InputConnection::SVideo);

    // HdrStaticMetadata struct
    py::class_<DeckLinkOutput::HdrStaticMetadata>(m, "HdrStaticMetadata")
        .def(py::init<>())
        .def_readwrite("display_primaries_red_x", &DeckLinkOutput::HdrStaticMetadata::displayPrimariesRedX)
        .def_readwrite("display_primaries_red_y", &DeckLinkOutput::HdrStaticMetadata::displayPrimariesRedY)
        .def_readwrite("display_primaries_green_x", &DeckLinkOutput::HdrStaticMetadata::displayPrimariesGreenX)
        .def_readwrite("display_primaries_green_y", &DeckLinkOutput::HdrStaticMetadata::displayPrimariesGreenY)
        .def_readwrite("display_primaries_blue_x", &DeckLinkOutput::HdrStaticMetadata::displayPrimariesBlueX)
        .def_readwrite("display_primaries_blue_y", &DeckLinkOutput::HdrStaticMetadata::displayPrimariesBlueY)
        .def_readwrite("white_point_x", &DeckLinkOutput::HdrStaticMetadata::whitePointX)
        .def_readwrite("white_point_y", &DeckLinkOutput::HdrStaticMetadata::whitePointY)
        .def_readwrite("max_display_mastering_luminance", &DeckLinkOutput::HdrStaticMetadata::maxMasteringLuminance)
        .def_readwrite("min_display_mastering_luminance", &DeckLinkOutput::HdrStaticMetadata::minMasteringLuminance)
        .def_readwrite("max_content_light_level", &DeckLinkOutput::HdrStaticMetadata::maxContentLightLevel)
        .def_readwrite("max_frame_average_light_level", &DeckLinkOutput::HdrStaticMetadata::maxFrameAverageLightLevel);

    // VideoSettings struct
    py::class_<DeckLinkOutput::VideoSettings>(m, "VideoSettings")
        .def(py::init<>())
        .def_readwrite("mode", &DeckLinkOutput::VideoSettings::mode)
        .def_readwrite("format", &DeckLinkOutput::VideoSettings::format)
        .def_readwrite("width", &DeckLinkOutput::VideoSettings::width)
        .def_readwrite("height", &DeckLinkOutput::VideoSettings::height)
        .def_readwrite("framerate", &DeckLinkOutput::VideoSettings::framerate)
        .def_readwrite("matrix", &DeckLinkOutput::VideoSettings::matrix)
        .def_readwrite("eotf", &DeckLinkOutput::VideoSettings::eotf);

    // OutputInfo struct
    py::class_<DeckLinkOutput::OutputInfo>(m, "OutputInfo")
        .def(py::init<>())
        .def_readwrite("display_mode", &DeckLinkOutput::OutputInfo::displayMode)
        .def_readwrite("pixel_format", &DeckLinkOutput::OutputInfo::pixelFormat)
        .def_readwrite("width", &DeckLinkOutput::OutputInfo::width)
        .def_readwrite("height", &DeckLinkOutput::OutputInfo::height)
        .def_readwrite("framerate", &DeckLinkOutput::OutputInfo::framerate)
        .def_readwrite("rgb444_mode_enabled", &DeckLinkOutput::OutputInfo::rgb444ModeEnabled)
        .def_readwrite("display_mode_name", &DeckLinkOutput::OutputInfo::displayModeName)
        .def_readwrite("pixel_format_name", &DeckLinkOutput::OutputInfo::pixelFormatName);

    // DisplayModeInfo struct
    py::class_<DeckLinkOutput::DisplayModeInfo>(m, "DisplayModeInfo")
        .def(py::init<>())
        .def_readwrite("display_mode", &DeckLinkOutput::DisplayModeInfo::displayMode)
        .def_readwrite("name", &DeckLinkOutput::DisplayModeInfo::name)
        .def_readwrite("width", &DeckLinkOutput::DisplayModeInfo::width)
        .def_readwrite("height", &DeckLinkOutput::DisplayModeInfo::height)
        .def_readwrite("framerate", &DeckLinkOutput::DisplayModeInfo::framerate);

    // DeviceCapabilities struct
    py::class_<DeckLink::DeviceCapabilities>(m, "DeviceCapabilities")
        .def(py::init<>())
        .def_readwrite("name", &DeckLink::DeviceCapabilities::name)
        .def_readwrite("supports_input", &DeckLink::DeviceCapabilities::supports_input)
        .def_readwrite("supports_output", &DeckLink::DeviceCapabilities::supports_output);

    // Main DeckLinkOutput class
    py::class_<DeckLinkOutput>(m, "DeckLinkOutput")
        .def(py::init<>())
        .def("initialize", &DeckLinkOutput::initialize,
             "Initialize DeckLink device", py::arg("device_index") = 0)
        .def("setup_output", &DeckLinkOutput::setupOutput,
             "Setup video output with specified settings")
        .def("set_frame_data", [](DeckLinkOutput& self, py::array_t<uint8_t> data) {
            auto [ptr, size] = numpy_to_raw(data);
            return self.setFrameData(ptr, size);
        }, "Set frame data from numpy array")
        .def("display_frame", &DeckLinkOutput::displayFrame, "Display the current frame synchronously")
        .def("stop_output", &DeckLinkOutput::stopOutput, "Stop video output")
        .def("cleanup", &DeckLinkOutput::cleanup, "Cleanup resources")
        .def("get_device_list", &DeckLinkOutput::getDeviceList, "Get list of available devices")
        .def("get_video_settings", &DeckLinkOutput::getVideoSettings, "Get video settings for display mode")
        .def("is_pixel_format_supported", &DeckLinkOutput::isPixelFormatSupported,
             "Check if pixel format is supported for given display mode",
             py::arg("mode"), py::arg("format"))
        .def("set_matrix", &DeckLinkOutput::setMatrix,
             "Set the Y'CbCr matrix (Rec.601/709/2020) used for encoding and "
             "signalled on the wire (VPID for SDI, AVI InfoFrame for HDMI). Also "
             "default-fills HDR Static Metadata primaries / white point / mastering "
             "luminance from the matrix name; only meaningful for PQ output (the "
             "SDK suppresses HDR static metadata for HLG and SDR). Call "
             "set_static_metadata afterwards to override the defaults.",
             py::arg("matrix"))
        .def("set_eotf", &DeckLinkOutput::setEotf,
             "Set the EOTF. Setting to non-SDR enables HDR Static Metadata "
             "transmission; setting back to SDR suppresses it. Metadata is "
             "committed to the wire atomically with the video buffer at "
             "display_frame() time — every wire-frame carries the metadata "
             "from the last committed frame, so changing the EOTF mid-stream "
             "requires a subsequent display_frame() to push the new state. "
             "Applies to both SDI and HDMI.",
             py::arg("eotf"))
        .def("set_static_metadata", &DeckLinkOutput::setStaticMetadata,
             "Set HDR Static Metadata (per SMPTE ST 2086 / CEA-861.3 Type 1) with "
             "explicit display primaries, white point, mastering display luminance, "
             "and content light level fields. Overrides the defaults set by "
             "set_matrix. Only meaningful for PQ output.",
             py::arg("static_metadata"))
        .def("get_current_output_info", &DeckLinkOutput::getCurrentOutputInfo, "Get current output configuration info")
        .def("get_supported_display_modes", &DeckLinkOutput::getSupportedDisplayModes, "Get list of supported display modes");

    // Utility functions
    m.def("get_device_capabilities", &DeckLink::getDeviceCapabilities,
          "Get device capabilities (name and supported input/output)",
          py::arg("device_index") = 0);

    m.def("rgb_to_bgra", &rgb_to_bgra,
          "Convert RGB numpy array to BGRA format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"));

    m.def("rgb_uint16_to_yuv10", &rgb_uint16_to_yuv10,
          "Convert R'G'B' uint16 numpy array to 10-bit Y'CbCr v210 format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = false,
          py::arg("output_narrow_range") = true,
          py::arg("chroma_filter") = ChromaFilter::Triangle);

    m.def("rgb_float_to_yuv10", &rgb_float_to_yuv10,
          "Convert R'G'B' float numpy array to 10-bit Y'CbCr v210 format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("output_narrow_range") = true,
          py::arg("chroma_filter") = ChromaFilter::Triangle);

    m.def("rgb_uint16_to_rgb10", &rgb_uint16_to_rgb10,
          "Convert R'G'B' uint16 numpy array to 10-bit R'G'B' r210 format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("input_narrow_range") = true,
          py::arg("output_narrow_range") = true);

    m.def("rgb_float_to_rgb10", &rgb_float_to_rgb10,
          "Convert R'G'B' float numpy array to 10-bit R'G'B' r210 format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("output_narrow_range") = true);

    m.def("rgb_uint16_to_rgb12", &rgb_uint16_to_rgb12,
          "Convert R'G'B' uint16 numpy array to 12-bit R'G'B' format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("input_narrow_range") = false, py::arg("output_narrow_range") = false);

    m.def("rgb_float_to_rgb12", &rgb_float_to_rgb12,
          "Convert R'G'B' float numpy array to 12-bit R'G'B' format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("output_narrow_range") = false);

    m.def("yuv10_to_rgb_uint16", &yuv10_to_rgb_uint16,
          "Convert 10-bit Y'CbCr v210 format to R'G'B' uint16 numpy array",
          py::arg("yuv_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = true,
          py::arg("output_narrow_range") = false,
          py::arg("row_bytes") = -1);

    m.def("yuv10_to_rgb_float", &yuv10_to_rgb_float,
          "Convert 10-bit Y'CbCr v210 format to R'G'B' float numpy array",
          py::arg("yuv_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = true,
          py::arg("row_bytes") = -1);

    m.def("unpack_v210", &unpack_v210,
          "Unpack 10-bit Y'CbCr v210 format to separate Y', Cb, Cr arrays (returns dict with 'y', 'cb', 'cr' keys)",
          py::arg("yuv_array"), py::arg("width"), py::arg("height"),
          py::arg("row_bytes") = -1);

    m.def("yuv8_to_rgb_uint16", &yuv8_to_rgb_uint16,
          "Convert 8-bit Y'CbCr 2vuy format to R'G'B' uint16 numpy array",
          py::arg("yuv_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = true,
          py::arg("output_narrow_range") = false,
          py::arg("row_bytes") = -1);

    m.def("yuv8_to_rgb_float", &yuv8_to_rgb_float,
          "Convert 8-bit Y'CbCr 2vuy format to R'G'B' float numpy array",
          py::arg("yuv_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = true,
          py::arg("row_bytes") = -1);

    m.def("rgb_uint8_to_yuv8", &rgb_uint8_to_yuv8,
          "Convert R'G'B' uint8 numpy array to 8-bit Y'CbCr 2vuy format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = false,
          py::arg("output_narrow_range") = true,
          py::arg("chroma_filter") = ChromaFilter::Triangle);

    m.def("rgb_uint16_to_yuv8", &rgb_uint16_to_yuv8,
          "Convert R'G'B' uint16 numpy array to 8-bit Y'CbCr 2vuy format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("input_narrow_range") = false,
          py::arg("output_narrow_range") = true,
          py::arg("chroma_filter") = ChromaFilter::Triangle);

    m.def("rgb_float_to_yuv8", &rgb_float_to_yuv8,
          "Convert R'G'B' float numpy array to 8-bit Y'CbCr 2vuy format",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("matrix") = DeckLinkOutput::Matrix::Rec709,
          py::arg("output_narrow_range") = true,
          py::arg("chroma_filter") = ChromaFilter::Triangle);

    m.def("unpack_2vuy", &unpack_2vuy,
          "Unpack 8-bit Y'CbCr 2vuy format to separate Y', Cb, Cr arrays (returns dict with 'y', 'cb', 'cr' keys)",
          py::arg("yuv_array"), py::arg("width"), py::arg("height"),
          py::arg("row_bytes") = -1);

    m.def("rgb10_to_uint16", &rgb10_to_uint16,
          "Convert 10-bit R'G'B' (R10l) format to R'G'B' uint16 numpy array",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("input_narrow_range") = true,
          py::arg("output_narrow_range") = false,
          py::arg("row_bytes") = -1);

    m.def("rgb10_to_float", &rgb10_to_float,
          "Convert 10-bit R'G'B' (R10l) format to R'G'B' float numpy array",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("input_narrow_range") = true,
          py::arg("row_bytes") = -1);

    m.def("unpack_rgb10", &unpack_rgb10,
          "Unpack 10-bit R'G'B' (R10l) format to separate R', G', B' arrays (returns dict with 'r', 'g', 'b' keys)",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("row_bytes") = -1);

    m.def("rgb12_to_uint16", &rgb12_to_uint16,
          "Convert 12-bit R'G'B' (R12L) format to R'G'B' uint16 numpy array",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("input_narrow_range") = false,
          py::arg("output_narrow_range") = false,
          py::arg("row_bytes") = -1);

    m.def("rgb12_to_float", &rgb12_to_float,
          "Convert 12-bit R'G'B' (R12L) format to R'G'B' float numpy array",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("input_narrow_range") = false,
          py::arg("row_bytes") = -1);

    m.def("unpack_rgb12", &unpack_rgb12,
          "Unpack 12-bit R'G'B' (R12L) format to separate R', G', B' arrays (returns dict with 'r', 'g', 'b' keys)",
          py::arg("rgb_array"), py::arg("width"), py::arg("height"),
          py::arg("row_bytes") = -1);

    // Input - CapturedFrame struct
    py::class_<DeckLinkInput::CapturedFrame>(m, "CapturedFrame")
        .def(py::init<>())
        .def_property_readonly("data", [](DeckLinkInput::CapturedFrame& frame) {
            return py::memoryview::from_memory(
                frame.data.data(),
                frame.data.size(),
                true  // read-only
            );
        })
        .def_readonly("width", &DeckLinkInput::CapturedFrame::width)
        .def_readonly("height", &DeckLinkInput::CapturedFrame::height)
        .def_readonly("row_bytes", &DeckLinkInput::CapturedFrame::rowBytes)
        .def_readonly("format", &DeckLinkInput::CapturedFrame::format)
        .def_readonly("mode", &DeckLinkInput::CapturedFrame::mode)
        .def_readonly("matrix", &DeckLinkInput::CapturedFrame::matrix)
        .def_readonly("eotf", &DeckLinkInput::CapturedFrame::eotf)
        .def_readonly("has_metadata", &DeckLinkInput::CapturedFrame::hasMetadata)
        .def_readonly("valid", &DeckLinkInput::CapturedFrame::valid)
        .def_readonly("display_primaries_red_x", &DeckLinkInput::CapturedFrame::displayPrimariesRedX)
        .def_readonly("display_primaries_red_y", &DeckLinkInput::CapturedFrame::displayPrimariesRedY)
        .def_readonly("display_primaries_green_x", &DeckLinkInput::CapturedFrame::displayPrimariesGreenX)
        .def_readonly("display_primaries_green_y", &DeckLinkInput::CapturedFrame::displayPrimariesGreenY)
        .def_readonly("display_primaries_blue_x", &DeckLinkInput::CapturedFrame::displayPrimariesBlueX)
        .def_readonly("display_primaries_blue_y", &DeckLinkInput::CapturedFrame::displayPrimariesBlueY)
        .def_readonly("has_display_primaries", &DeckLinkInput::CapturedFrame::hasDisplayPrimaries)
        .def_readonly("white_point_x", &DeckLinkInput::CapturedFrame::whitePointX)
        .def_readonly("white_point_y", &DeckLinkInput::CapturedFrame::whitePointY)
        .def_readonly("has_white_point", &DeckLinkInput::CapturedFrame::hasWhitePoint)
        .def_readonly("max_display_mastering_luminance", &DeckLinkInput::CapturedFrame::maxMasteringLuminance)
        .def_readonly("min_display_mastering_luminance", &DeckLinkInput::CapturedFrame::minMasteringLuminance)
        .def_readonly("has_mastering_luminance", &DeckLinkInput::CapturedFrame::hasMasteringLuminance)
        .def_readonly("max_content_light_level", &DeckLinkInput::CapturedFrame::maxContentLightLevel)
        .def_readonly("has_max_cll", &DeckLinkInput::CapturedFrame::hasMaxCLL)
        .def_readonly("max_frame_average_light_level", &DeckLinkInput::CapturedFrame::maxFrameAverageLightLevel)
        .def_readonly("has_max_fall", &DeckLinkInput::CapturedFrame::hasMaxFALL)
        .def_readonly("has_timecode", &DeckLinkInput::CapturedFrame::hasTimecode)
        .def_readonly("timecode_hours", &DeckLinkInput::CapturedFrame::timecodeHours)
        .def_readonly("timecode_minutes", &DeckLinkInput::CapturedFrame::timecodeMinutes)
        .def_readonly("timecode_seconds", &DeckLinkInput::CapturedFrame::timecodeSeconds)
        .def_readonly("timecode_frames", &DeckLinkInput::CapturedFrame::timecodeFrames)
        .def_readonly("timecode_is_drop_frame", &DeckLinkInput::CapturedFrame::timecodeIsDropFrame);

    // Input - DeckLinkInput class
    py::class_<DeckLinkInput>(m, "DeckLinkInput")
        .def(py::init<>())
        .def("initialize",
             [](DeckLinkInput& self, int device_index, py::object input_connection) {
                 if (input_connection.is_none()) {
                     return self.initialize(device_index, nullptr);
                 }
                 auto conn = input_connection.cast<DeckLinkInput::InputConnection>();
                 return self.initialize(device_index, &conn);
             },
             "Initialize DeckLink device for input",
             py::arg("device_index") = 0, py::arg("input_connection") = py::none())
        .def("start_capture", &DeckLinkInput::startCapture, "Start capturing with specified or auto-detected format",
             py::arg("format") = DeckLink::PixelFormat::Format10BitYUV)
        .def("capture_frame", &DeckLinkInput::captureFrame,
             "Capture the next frame to arrive after this call. A frame that arrived earlier, "
             "while the caller was busy, is discarded, so a capture loop slower than the frame "
             "rate skips frames.",
             py::arg("frame"), py::arg("timeout_ms") = 5000)
        .def("stop_capture", &DeckLinkInput::stopCapture, "Stop video capture")
        .def("cleanup", &DeckLinkInput::cleanup, "Cleanup and release resources")
        .def("get_detected_format", &DeckLinkInput::getDetectedFormat, "Get the detected video format")
        .def("get_detected_pixel_format", &DeckLinkInput::getDetectedPixelFormat, "Get the detected pixel format")
        .def("get_device_list", &DeckLinkInput::getDeviceList, "Get list of DeckLink devices")
        .def("get_available_input_connections", &DeckLinkInput::getAvailableInputConnections,
             "Get available input connections for a device", py::arg("device_index") = 0)
        .def("get_video_settings", &DeckLinkInput::getVideoSettings, "Get video settings for display mode")
        .def("get_supported_display_modes", &DeckLinkInput::getSupportedDisplayModes, "Get list of supported display modes")
        .def("set_hdmi_input_dynamic_ranges", &DeckLinkInput::setHDMIInputDynamicRanges,
             "Set HDMI EDID advertised BMDDynamicRange bitmask. Default is "
             "SDR | HDR Static PQ | HDR Static HLG. Pass any combination of "
             "BMDDynamicRange bits as int64. May be called before or after "
             "initialize(); no effect on non-HDMI connections or hardware "
             "lacking IDeckLinkHDMIInputEDID.",
             py::arg("dynamic_range_mask"));

    // Version info
    m.attr("__version__") = "0.19.0b0";
}
